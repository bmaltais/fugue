#pragma once

// A running pod's log (spec 8.12): RunPod's `GET /v2/pods/{id}/logs`, a Server-Sent Events stream that never closes on its own. It
// sends nothing until the pod has a line, so an empty stream while the image is pulled is normal. Each event is
// `id: <time>/<counter>` and `data: {"ts", "source": "container"|"system", "line"}`; a reconnect resumes with `Last-Event-ID`.
//
// Three parts: SseParser (the wire format, tolerant of chunks cut anywhere), RunPodSseTransport (one streaming GET, a seam a test
// replaces with a fake the way RunPodHttp is), and RunPodLog (the stream kept alive: backoff, Retry-After, a cap on the lines).
// Pod lines are untrusted text: cleaned of escape and control characters, never read as markup.

#include <QByteArray>
#include <QDateTime>
#include <QList>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QUrl>

#include <functional>
#include <memory>

namespace fugue {

struct SseEvent {
    QByteArray id;   // the last `id:` seen (it stays for the next events, as the spec says)
    QByteArray data; // the `data:` lines joined with a newline
};

// The text/event-stream format (WHATWG HTML 9.2): lines end in CRLF, LF or CR; a blank line dispatches the event; `:` starts a comment;
// a field has an optional space after its colon; an event with no data is dropped.
class SseParser {
public:
    // Feeds the next bytes of the stream; returns the events they completed.
    QList<SseEvent> feed(const QByteArray &chunk);
    QByteArray lastId() const { return m_id; }

private:
    QByteArray m_pending; // an unfinished line
    QByteArray m_id;
    QByteArray m_data;
    bool m_hasData = false;
    bool m_lastWasCr = false;
    void line(const QByteArray &text, QList<SseEvent> &out);
};

// One streaming GET. The head (status, Retry-After) comes first, then the body in pieces, then `finished` once (`error` is empty
// when the server closed it cleanly; a cancel() ends it without calling anything).
class RunPodSseTransport {
public:
    struct Callbacks {
        std::function<void(int status, const QByteArray &retryAfter)> head;
        std::function<void(const QByteArray &)> errorBody; // optional: the body of a non-200 answer (RunPod's problem+json), just before its head()
        std::function<void(const QByteArray &)> data;
        std::function<void(const QString &error)> finished;
    };
    virtual ~RunPodSseTransport() = default;
    virtual void open(const QUrl &url, const QByteArray &bearer, const QByteArray &lastEventId, Callbacks callbacks) = 0;
    virtual void cancel() = 0;
};
// The Qt one: https only (or loopback), no redirect, no timeout (a quiet stream is normal).
std::unique_ptr<RunPodSseTransport> makeRunPodSseTransport();

struct RunPodLogLine {
    QDateTime time;
    QString source; // "system" or "container"
    QString text;
};

// Keeps the stream of one pod open while someone looks: start() opens it, stop() closes it for good.
class RunPodLog : public QObject {
    Q_OBJECT

public:
    struct Options {
        QString apiBase;     // https://api.runpod.io/v2
        QString secretsPath; // where the API key is, when there is no `apiKey`
        std::function<QString()> apiKey; // the key of the pod's account (runPodKeyFor its entry), read at each connection
        int tail = 500;      // lines of history asked for on the first connection (RunPod allows 0 to 5000)
        int maxLines = 5000; // kept in memory; the oldest go first
        int backoffMs = 1000; // the first wait after a drop; doubles to maxBackoffMs
        int maxBackoffMs = 30000;
        double timeScale = 1; // a test shortens every wait
    };
    using TransportFactory = std::function<std::unique_ptr<RunPodSseTransport>()>;

    // `factory` makes the transport of each connection (null: the Qt one).
    explicit RunPodLog(Options options, TransportFactory factory = nullptr, QObject *parent = nullptr);
    ~RunPodLog() override;

    void start(const QString &podId);
    void stop();
    bool running() const { return m_running; }
    // "" (not started), "connecting", "streaming", "waiting" (a drop: the next try is scheduled), "refused" (no key, 401, 403, 404: not retried).
    QString state() const { return m_state; }
    // A plain sentence for the person when the state is "refused" or "waiting"; empty otherwise.
    QString problem() const { return m_problem; }
    QString lastEventId() const { return QString::fromLatin1(m_parser.lastId()); }
    int connections() const { return m_connections; }

    // The line a data payload makes ({"ts","source","line"}); a payload that is no JSON object is taken as the text, stamped now.
    static RunPodLogLine lineOf(const QByteArray &data);
    // Escapes, control characters and over-long lines removed.
    static QString clean(const QString &text);

signals:
    void line(const fugue::RunPodLogLine &line);
    void stateChanged();
    void retryScheduled(int ms); // the unscaled wait

private:
    void connectNow();
    void dropped(const QString &why, int retryAfterMs);
    void releaseTransport();
    void refuse(const QString &problem);
    void setState(const QString &state, const QString &problem = {});

    Options m_options;
    TransportFactory m_factory;
    std::unique_ptr<RunPodSseTransport> m_transport;
    SseParser m_parser;
    QTimer m_retry;
    QString m_podId;
    QString m_state;
    QString m_problem;
    QByteArray m_lastId;
    bool m_running = false;
    bool m_got200 = false;
    QByteArray m_errorBody; // the body of a 401 or 403, read just before its head
    int m_attempt = 0;
    int m_connections = 0;
    quint64 m_generation = 0; // a late callback of a closed connection is ignored
};

} // namespace fugue

Q_DECLARE_METATYPE(fugue::RunPodLogLine)
