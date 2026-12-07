#include "engine/runpod_log.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QUrlQuery>

#include <algorithm>
#include <utility>

#include "engine/pack_secrets.h"
#include "engine/remote_request.h"
#include "engine/runpod.h"

namespace fugue {

namespace {
constexpr int kMaxLineBytes = 1 << 20;  // a line longer than this in the wire format is dropped (it would only grow memory)
constexpr int kMaxLineChars = 4000;     // one log line, cut for display
}

// --- the wire format ----------------------------------------------------------------

QList<SseEvent> SseParser::feed(const QByteArray &chunk) {
    QList<SseEvent> out;
    for (const char c : chunk) {
        if (c == '\n' && m_lastWasCr) { // the LF of a CRLF
            m_lastWasCr = false;
            continue;
        }
        m_lastWasCr = c == '\r';
        if (c == '\r' || c == '\n') {
            line(m_pending, out);
            m_pending.clear();
        } else if (m_pending.size() < kMaxLineBytes) {
            m_pending.append(c);
        }
    }
    return out;
}

void SseParser::line(const QByteArray &text, QList<SseEvent> &out) {
    if (text.isEmpty()) { // a blank line dispatches
        if (m_hasData)
            out.append({m_id, m_data});
        m_data.clear();
        m_hasData = false;
        return;
    }
    if (text.startsWith(':'))
        return; // a comment (a keep-alive)
    const int colon = text.indexOf(':');
    const QByteArray field = colon < 0 ? text : text.left(colon);
    QByteArray value = colon < 0 ? QByteArray() : text.mid(colon + 1);
    if (value.startsWith(' '))
        value.remove(0, 1);
    if (field == "data") {
        if (m_hasData)
            m_data.append('\n');
        m_data.append(value);
        m_hasData = true;
    } else if (field == "id" && !value.contains('\0')) {
        m_id = value;
    }
}

// --- the Qt transport ---------------------------------------------------------------

namespace {
class QtSseTransport : public QObject, public RunPodSseTransport {
public:
    ~QtSseTransport() override { cancel(); }

    void open(const QUrl &url, const QByteArray &bearer, const QByteArray &lastEventId, Callbacks callbacks) override {
        cancel();
        if (!remote::keyTransportOk(url)) {
            QMetaObject::invokeMethod(this, [callbacks, text = url.toString()] { callbacks.finished(QStringLiteral("%1 is not https").arg(text)); }, Qt::QueuedConnection);
            return;
        }
        QNetworkRequest request(url);
        request.setTransferTimeout(0); // a stream with no line for an hour is fine
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        request.setRawHeader("Accept", "text/event-stream");
        request.setRawHeader("Cache-Control", "no-cache");
        if (!bearer.isEmpty())
            request.setRawHeader("Authorization", "Bearer " + bearer);
        if (!lastEventId.isEmpty())
            request.setRawHeader("Last-Event-ID", lastEventId);
        m_reply = m_network.get(request);
        QNetworkReply *reply = m_reply;
        auto announced = std::make_shared<bool>(false);
        auto failure = std::make_shared<QByteArray>(); // the body of a non-200 answer: it is small, and says why
        const auto announce = [reply, callbacks, announced, failure](bool finished = false) {
            if (*announced)
                return;
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (status == 0 || (status != 200 && !finished)) // a refusal waits for its body
                return;
            *announced = true;
            if (status != 200 && callbacks.errorBody)
                callbacks.errorBody(*failure + reply->readAll());
            callbacks.head(status, reply->rawHeader("Retry-After"));
        };
        connect(reply, &QNetworkReply::metaDataChanged, this, announce);
        connect(reply, &QNetworkReply::readyRead, this, [reply, callbacks, announce, announced, failure] {
            announce();
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200) {
                if (!*announced && failure->size() < 4096)
                    failure->append(reply->readAll().left(4096));
                return;
            }
            const QByteArray bytes = reply->readAll();
            if (*announced && !bytes.isEmpty())
                callbacks.data(bytes);
        });
        connect(reply, &QNetworkReply::finished, this, [this, reply, callbacks, announce] {
            // Everything read from the reply first: announce() reports to the owner, which may cancel or let this transport go.
            const bool ours = reply == m_reply;
            const QString error = reply->error() == QNetworkReply::NoError ? QString() : reply->errorString();
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (ours)
                m_reply = nullptr;
            reply->deleteLater();
            announce(true);
            if (ours && status == 200)
                callbacks.finished(error);
            else if (ours && status == 0)
                callbacks.finished(error.isEmpty() ? QStringLiteral("no answer") : error);
            // a non-200 head was already reported; its body is not a stream
        });
    }

    void cancel() override {
        if (!m_reply)
            return;
        QNetworkReply *reply = m_reply;
        m_reply = nullptr;
        reply->disconnect(this);
        reply->abort();
        reply->deleteLater();
    }

private:
    QNetworkAccessManager m_network{this};
    QNetworkReply *m_reply = nullptr;
    bool m_direct = (remote::noProxyForClearText(m_network), true);
};
} // namespace

std::unique_ptr<RunPodSseTransport> makeRunPodSseTransport() { return std::make_unique<QtSseTransport>(); }

// --- the kept-alive stream ----------------------------------------------------------

RunPodLog::RunPodLog(Options options, TransportFactory factory, QObject *parent)
    : QObject(parent), m_options(std::move(options)), m_factory(factory ? std::move(factory) : TransportFactory(makeRunPodSseTransport)) {
    qRegisterMetaType<fugue::RunPodLogLine>();
    m_retry.setSingleShot(true);
    connect(&m_retry, &QTimer::timeout, this, [this] { connectNow(); });
}

RunPodLog::~RunPodLog() { stop(); }

void RunPodLog::start(const QString &podId) {
    stop();
    m_podId = podId;
    m_lastId.clear();
    m_parser = SseParser();
    m_attempt = 0;
    m_running = true;
    connectNow();
}

// The transport is released after the event that is running, never at once: a refusal is reported from inside the reply's own
// `finished`, and destroying the transport there (with its network manager and the reply) crashed the next line of that handler.
void RunPodLog::releaseTransport() {
    if (!m_transport)
        return;
    std::shared_ptr<RunPodSseTransport> old(std::move(m_transport));
    QTimer::singleShot(0, this, [old] {});
}

void RunPodLog::stop() {
    ++m_generation;
    m_retry.stop();
    if (m_transport)
        m_transport->cancel();
    releaseTransport();
    const bool was = m_running;
    m_running = false;
    if (was || !m_state.isEmpty())
        setState({});
}

void RunPodLog::setState(const QString &state, const QString &problem) {
    if (state == m_state && problem == m_problem)
        return;
    m_state = state;
    m_problem = problem;
    emit stateChanged();
}

void RunPodLog::connectNow() {
    const QString key = m_options.apiKey ? m_options.apiKey() : runPodKeyFor(ProviderInstance{}, m_options.secretsPath);
    if (key.isEmpty()) {
        refuse(QStringLiteral("No RunPod API key is set, so the pod's log cannot be read."));
        return;
    }
    QUrl url(m_options.apiBase + QStringLiteral("/pods/") + QString::fromLatin1(QUrl::toPercentEncoding(m_podId)) + QStringLiteral("/logs"));
    if (m_lastId.isEmpty()) { // the first connection asks for history; a reconnect resumes after the last event
        QUrlQuery query;
        query.addQueryItem(QStringLiteral("tail"), QString::number(std::clamp(m_options.tail, 0, 5000)));
        url.setQuery(query);
    }
    ++m_connections;
    m_got200 = false;
    m_parser = SseParser();
    setState(QStringLiteral("connecting"));
    const quint64 generation = ++m_generation;
    m_transport = m_factory();
    RunPodSseTransport::Callbacks callbacks;
    m_errorBody.clear();
    callbacks.errorBody = [this, generation](const QByteArray &body) {
        if (generation == m_generation)
            m_errorBody = body;
    };
    callbacks.head = [this, generation](int status, const QByteArray &retryAfter) {
        if (generation != m_generation)
            return;
        if (status == 200) {
            m_got200 = true; // the wait resets only when a line comes: a stream that opens and closes empty keeps backing off
            setState(QStringLiteral("streaming"));
            return;
        }
        const auto stopHere = [this] { ++m_generation; if (m_transport) m_transport->cancel(); };
        if (status == 401 || status == 403) {
            stopHere();
            QString detail = runPodDetail(RunPodReply{status, std::exchange(m_errorBody, {}), {}}).simplified();
            if (detail.size() > 120)
                detail = detail.left(119) + QStringLiteral("…");
            const QString said = detail.isEmpty() ? QString() : QStringLiteral(" RunPod said: %1").arg(detail.endsWith(QLatin1Char('.')) ? detail : detail + QLatin1Char('.'));
            refuse(status == 403
                       ? QStringLiteral("RunPod refused the key Fugue has for reading this pod's log (HTTP 403: the key lacks pods:read). Paste a key with read access in Settings > Providers > RunPod.") + said
                       : QStringLiteral("RunPod refused the key Fugue has for reading this pod's log (HTTP 401). Paste a valid key in Settings > Providers > RunPod.") + said);
        } else if (status == 404) {
            stopHere();
            refuse(QStringLiteral("RunPod has no log for this pod. It may have ended."));
        } else if (status == 429) {
            stopHere();
            bool ok = false;
            const int seconds = retryAfter.trimmed().toInt(&ok);
            dropped(QStringLiteral("RunPod is limiting requests; trying again"), ok && seconds > 0 ? std::min(seconds, 3600) * 1000 : 0);
        } else {
            stopHere();
            dropped(QStringLiteral("RunPod answered HTTP %1; trying again").arg(status), 0);
        }
    };
    callbacks.data = [this, generation](const QByteArray &bytes) {
        if (generation != m_generation || !m_got200)
            return;
        for (const SseEvent &event : m_parser.feed(bytes)) {
            // Event ids are `<RFC3339 time>/<counter>`, which sort as text: a repeat of what was seen is dropped.
            if (!event.id.isEmpty() && !m_lastId.isEmpty() && event.id <= m_lastId)
                continue;
            if (!event.id.isEmpty())
                m_lastId = event.id;
            m_attempt = 0;
            emit line(lineOf(event.data));
        }
    };
    callbacks.finished = [this, generation](const QString &error) {
        if (generation != m_generation)
            return;
        dropped(error.isEmpty() ? QStringLiteral("RunPod closed the log; reconnecting") : QStringLiteral("The log connection dropped; reconnecting"), 0);
    };
    m_transport->open(url, key.toUtf8(), m_lastId.isEmpty() ? QByteArray() : m_lastId, std::move(callbacks));
}

void RunPodLog::dropped(const QString &why, int retryAfterMs) {
    if (!m_running)
        return;
    ++m_generation;
    if (m_transport)
        m_transport->cancel();
    releaseTransport();
    int delay = std::min<qint64>(m_options.maxBackoffMs, qint64(m_options.backoffMs) << std::min(m_attempt, 10));
    delay = std::max(delay, retryAfterMs);
    ++m_attempt;
    setState(QStringLiteral("waiting"), why);
    emit retryScheduled(delay);
    m_retry.start(std::max(1, int(delay * m_options.timeScale)));
}

void RunPodLog::refuse(const QString &problem) {
    ++m_generation;
    if (m_transport)
        m_transport->cancel();
    releaseTransport();
    m_running = false;
    setState(QStringLiteral("refused"), problem);
}

RunPodLogLine RunPodLog::lineOf(const QByteArray &data) {
    const QJsonDocument document = QJsonDocument::fromJson(data);
    RunPodLogLine made;
    if (document.isObject()) {
        const QJsonObject object = document.object();
        made.time = QDateTime::fromString(object.value("ts").toString(), Qt::ISODateWithMs).toUTC();
        made.source = object.value("source").toString() == QLatin1String("system") ? QStringLiteral("system") : QStringLiteral("container");
        made.text = clean(object.value("line").toString());
    } else {
        made.source = QStringLiteral("container");
        made.text = clean(QString::fromUtf8(data));
    }
    if (!made.time.isValid())
        made.time = QDateTime::currentDateTimeUtc();
    return made;
}

QString RunPodLog::clean(const QString &text) {
    // Terminal colour and cursor sequences (CSI and OSC) are dropped; other control characters but the tab become nothing.
    static const QRegularExpression sequences(QStringLiteral("\x1b\\[[0-9;?]*[ -/]*[@-~]|\x1b\\][^\x07\x1b]*(?:\x07|\x1b\\\\)|\x1b."));
    QString out = text;
    out.remove(sequences);
    QString kept;
    kept.reserve(out.size());
    for (const QChar c : std::as_const(out)) {
        if (c == QLatin1Char('\t') || (c.unicode() >= 0x20 && c.unicode() != 0x7f && !(c.unicode() >= 0x80 && c.unicode() < 0xa0)))
            kept.append(c);
    }
    if (kept.size() > kMaxLineChars)
        kept = kept.left(kMaxLineChars) + QStringLiteral("…");
    return kept;
}

} // namespace fugue
