#include "remote_helper_provider.h"

#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QPromise>
#include <QRegularExpression>
#include <QSet>
#include <QTcpServer>
#include <QThreadPool>
#include <QUrl>

#include <algorithm>
#include <atomic>

#include "engine/helper_provider.h"
#include "engine/host_models.h"
#include "engine/remote_request.h"

namespace fugue {

namespace {

constexpr int kDefaultPollMs = 500;
constexpr int kTransferTimeoutMs = 120000; // of silence: a large upload or download is not one
// describe on a paired helper is a few bytes: a host that does not answer it in this long is gone (#395), so a run or a check says so
// at once instead of waiting out the transfer timeout. Other http providers (modules, which start_timeout_s governs) keep theirs.
constexpr int kDescribeTimeoutMs = 10000;
constexpr int kRestartWaitMs = 60000;  // how long a job waits for a paired helper that restarts for the ONNX CUDA add-on
constexpr int kLostPolls = 3;              // status requests in a row that may fail before the job does

Error hostError(const QJsonObject &error, const ProviderInstance &instance) {
    const QString code = error.value("code").toString();
    const QString message = error.value("message").toString(QStringLiteral("The provider failed."));
    if (const QString capability = refusedCapability(message); !capability.isEmpty())
        return helperLacksCapability(capability, instance.name, instance.type);
    // MOSS Image's and Ming-Image's tokenizer is a file the host's engine reads (#544): without it the engine says to pass one on its
    // command line, which is not something a person here can do. The host's tokenizers folder is where it goes.
    if (message.contains(QLatin1String("--tokenizer")) || message.contains(QLatin1String("qwen3.5_tokenizer")) ||
        (message.contains(QLatin1String("requires")) && message.contains(QLatin1String("tokenizer"), Qt::CaseInsensitive))) {
        const bool ling = message.contains(QLatin1String("Ling"));
        const QString file = ling ? QStringLiteral("ming_image_ling_tokenizer.json") : QStringLiteral("qwen3.5_tokenizer.json");
        return makeError(QStringLiteral("model_missing"),
                         QStringLiteral("The paired host has no %1 tokenizer (%2), which %3 reads.")
                             .arg(ling ? QStringLiteral("Ling") : QStringLiteral("Qwen3.5"), file, ling ? QStringLiteral("Ming-Image") : QStringLiteral("MOSS Image")),
                         QStringLiteral("Put %1 in the tokenizers folder of the paired host (Get ready here downloads it to this computer only).").arg(file));
    }
    // The host lacks a file: a list kept of its models may say otherwise (a new pod, a folder emptied), so it is dropped and the next run asks.
    if (code == QLatin1String("model_missing"))
        HostModelCache::shared().forget(instance);
    // These keep their codes (8.5, 8.8, 9.5); everything else the host says is about this job's work.
    if (code == QLatin1String("out_of_memory") || code == QLatin1String("cancelled") ||
        code == QLatin1String("model_missing") || code == QLatin1String("not_found") || // not_found: a host too old for an operation
        code == QLatin1String("blob_missing") || // a kept or uploaded file the host no longer has: the scheduler makes it again
        code == QLatin1String("helper_restarting") || // it ends itself to load the ONNX CUDA add-on: the job goes to the next helper (restartsFor)
        code.startsWith(QLatin1String("fetch_"))) // the host's own refusals to fetch a model by source (its --cache, allow-list, quota)
        return makeError(code, message);
    return makeError(QStringLiteral("node_failed"), message);
}

// How a file goes to the host: a stage file by the input it is (their names are the host's to
// read back), an image by its extension.
QString formatOf(const QString &input, const QString &path) {
    if (input == QLatin1String("conditioning"))
        return input;
    if (input == QLatin1String("latent") || input == QLatin1String("init_latent"))
        return QStringLiteral("latent");
    const QString suffix = QFileInfo(path).suffix().toLower();
    if (suffix == QLatin1String("jpeg") || suffix == QLatin1String("jpg"))
        return QStringLiteral("jpg");
    return suffix.isEmpty() ? QStringLiteral("png") : suffix;
}

// The file as {"data", "format"}, or why it cannot be read.
Result<QJsonObject> asData(const QString &input, const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return makeError(QStringLiteral("node_failed"),
                         QStringLiteral("Cannot read %1 to send it to the paired host: %2.").arg(path, file.errorString()));
    return QJsonObject{{"data", QString::fromLatin1(file.readAll().toBase64())}, {"format", formatOf(input, path)}};
}

// `value` with every {"path": p} replaced by the file's data, or by {"blob", "format"} when it went by upload (`blobs`: path to
// sha256); a list item by item.
Result<QJsonValue> dataOf(const QString &input, const QJsonValue &value, const QHash<QString, QString> &blobs) {
    if (value.isArray()) {
        QJsonArray items;
        for (const QJsonValue &item : value.toArray()) {
            const Result<QJsonValue> one = dataOf(input, item, blobs);
            if (!one)
                return one.errors();
            items.append(one.value());
        }
        return QJsonValue(items);
    }
    QJsonObject object = value.toObject();
    if (object.contains(QStringLiteral("blob")) && !object.contains(QStringLiteral("format"))) { // a file kept on the host (remote_data.h)
        object.insert(QStringLiteral("format"), formatOf(input, {}));
        return QJsonValue(object);
    }
    if (!object.contains(QStringLiteral("path")))
        return value;
    const QString path = object.value(QStringLiteral("path")).toString();
    if (blobs.contains(path))
        return QJsonValue(QJsonObject{{"blob", blobs.value(path)}, {"format", formatOf(input, path)}});
    const Result<QJsonObject> data = asData(input, path);
    if (!data)
        return data.errors();
    return QJsonValue(data.value());
}

// What the host names is data: a file name is only letters, digits, - and _, a format is a short
// word, so no name or format makes a path outside the job's folder.
QString safeName(const QString &name) {
    QString out;
    for (const QChar c : name)
        out += (c.isLetterOrNumber() && c.unicode() < 128) || c == QLatin1Char('-') || c == QLatin1Char('_') ? c : QLatin1Char('_');
    return out.isEmpty() ? QStringLiteral("out") : out.left(64);
}

QString extensionOf(const QString &format) {
    static const QRegularExpression word(QStringLiteral("^[a-z0-9]{1,12}$"));
    return word.match(format).hasMatch() ? format : QStringLiteral("bin");
}

constexpr qint64 kMaxDownloadBytes = qint64(4) << 30; // the largest file taken from a host
constexpr qint64 kInlineMost = qint64(48) << 20;      // with uploads, what may still go inline (as base64, a third larger)
constexpr int kChunkRetries = 3;                      // failed chunks in a row before the upload fails
constexpr int kRetryDelayMs = 1000;
std::atomic<int> g_testPollMs{0};  // setTimingForTest
std::atomic<int> g_testRetryMs{0};
int retryDelayMs() { return g_testRetryMs.load() > 0 ? g_testRetryMs.load() : kRetryDelayMs; }
// The wait before begin is asked again of a host that is reading a kept part again ("hashing"): short at first, longer as it goes (a part of many GB takes minutes).
int hashingDelayMs(int asked) { return std::max(1, std::min(retryDelayMs() * 3, retryDelayMs() / 4 * (1 + asked))); }
constexpr int kCancelTries = 4;            // how often a stopped upload's cancel is sent when it is lost on the way
constexpr int kStopLateMs = 50;            // a stop timer later than this means this process was held up, not the host
constexpr int kStopWaitMs = 3000;           // how long a stopped model upload waits for the host to say it dropped the part

// Each file a job sends: the {"path"} of its inputs (and their lists), and its reference images.
QStringList jobFiles(const JobRequest &request) {
    QStringList files;
    const auto add = [&files](const QString &path) {
        if (!path.isEmpty() && !files.contains(path))
            files.append(path);
    };
    for (auto it = request.inputs.begin(); it != request.inputs.end(); ++it) {
        const QJsonArray items = it.value().isArray() ? it.value().toArray() : QJsonArray{it.value()};
        for (const QJsonValue &item : items)
            add(item.toObject().value(QStringLiteral("path")).toString());
    }
    for (const QJsonValue &item : request.params.value(QStringLiteral("ref_images")).toArray())
        add(item.toObject().value(QStringLiteral("image")).toString());
    return files;
}

// The raw bytes a job's inputs carry inline already ({"data"} values).
qint64 inlineDataBytes(const JobRequest &request) {
    qint64 bytes = 0;
    for (auto it = request.inputs.begin(); it != request.inputs.end(); ++it) {
        const QJsonArray items = it.value().isArray() ? it.value().toArray() : QJsonArray{it.value()};
        for (const QJsonValue &item : items)
            bytes += item.toObject().value(QStringLiteral("data")).toString().size() * 3 / 4;
    }
    return bytes;
}

QString megabytes(qint64 bytes) { return QString::number(std::max<qint64>(1, (bytes + (qint64(1) << 19)) >> 20)); }

// The SHA-256 of a file in lower-case hex, read on a pool thread; empty when it cannot be read or `cancelled` was set.
QFuture<QString> hashLater(const QString &path, std::shared_ptr<std::atomic<bool>> cancelled) {
    auto promise = std::make_shared<QPromise<QString>>();
    QFuture<QString> future = promise->future();
    promise->start();
    QThreadPool::globalInstance()->start([promise, path, cancelled] {
        QFile file(path);
        QCryptographicHash hash(QCryptographicHash::Sha256);
        bool ok = file.open(QIODevice::ReadOnly);
        while (ok && !file.atEnd()) {
            if (cancelled->load()) {
                ok = false;
                break;
            }
            const QByteArray chunk = file.read(qint64(4) << 20);
            if (chunk.isEmpty() && !file.atEnd())
                ok = false;
            hash.addData(chunk);
        }
        promise->addResult(ok ? QString::fromLatin1(hash.result().toHex()) : QString());
        promise->finish();
    });
    return future;
}

} // namespace

void RemoteHelperProvider::setTimingForTest(int pollMs, int retryMs) {
    g_testPollMs = pollMs;
    g_testRetryMs = retryMs;
}

RemoteHelperProvider::RemoteHelperProvider(const ProviderInstance &instance, int pollMs, QObject *parent)
    : RemoteHelperProvider(instance, [] {
          RemoteProviderOptions options; // the paired helper's
          options.defaultCapabilities = helperCapabilities();
          return options;
      }(), pollMs, parent) {}

RemoteHelperProvider::RemoteHelperProvider(const ProviderInstance &instance, RemoteProviderOptions options, int pollMs,
                                           QObject *parent)
    : Provider(parent), m_instance(instance), m_options(std::move(options)) {
    m_network.setTransferTimeout(kTransferTimeoutMs);
    remote::noProxyForClearText(m_network); // an http:// helper address carries the key in clear: never through a proxy
    m_poll.setInterval(g_testPollMs.load() > 0 ? g_testPollMs.load() : pollMs > 0 ? pollMs : kDefaultPollMs);
    connect(&m_poll, &QTimer::timeout, this, &RemoteHelperProvider::poll);
    m_idle.setSingleShot(true);
    connect(&m_idle, &QTimer::timeout, this, [this] {
        for (const Job &job : std::as_const(m_jobs))
            if (!job.status.isTerminal())
                return touch(); // a job is still out: wait again
        stopServer();
    });
    m_startLimit.setSingleShot(true);
    connect(&m_startLimit, &QTimer::timeout, this, [this] {
        startDone(QStringLiteral("it did not answer describe in %1 seconds.").arg(m_options.startTimeoutMs / 1000));
    });
    if (m_options.ssh) // from the session's thread: queued to this provider's
        connect(m_options.ssh.get(), &SshSession::ended, this, [this](quint64 generation, const QString &why) {
            if (generation == m_tunnel.generation)
                sessionEnded(why);
        });
}

RemoteHelperProvider::~RemoteHelperProvider() {
    if (!m_process)
        return;
    m_process->disconnect();
    m_process->kill();
    m_process->waitForFinished(3000);
}

QString RemoteHelperProvider::address() const {
    if (tunneled())
        return QStringLiteral("unix+http://") + (m_tunnel.authority.isEmpty() ? QStringLiteral("ssh") : m_tunnel.authority); // the socket is in the request's attribute
    return launched() ? m_runAddress : m_instance.address;
}

Error RemoteHelperProvider::unreachable(const QString &why) const {
    if (tunneled()) {
        // What ssh said that explains it (a forward refused, a host key) is more use than "connection closed".
        const SshProblem problem = m_options.ssh->lastProblem();
        const bool current = m_tunnel.valid() && m_options.ssh->isCurrent(m_tunnel.generation);
        const QString note = current ? QString() : m_options.ssh->restartNote(); // an update of the helper ended it on purpose
        const QString reason = current ? why : !note.isEmpty() ? note : QStringLiteral("the ssh session ended (it starts again on the next job).");
        return makeError(QStringLiteral("provider_unreachable"),
                         QStringLiteral("%1 (%2): %3%4").arg(m_instance.name, m_instance.address, reason,
                                                              problem.known ? QStringLiteral(" ") + problem.message + (problem.line.isEmpty() ? QString() : QStringLiteral(" ssh said: ") + problem.line) : QString()),
                         problem.known ? problem.hint : QStringLiteral("Check that `ssh %1` works in a terminal.").arg(m_options.ssh->host().destination));
    }
    return makeError(QStringLiteral("provider_unreachable"),
                     QStringLiteral("%1 (%2): %3").arg(m_instance.name, address(), why),
                     launched() ? QStringLiteral("Check the provider's own log; Fugue starts it when it is needed.")
                                : QStringLiteral("Check that %1 is running and that its address and key in providers.json "
                                                 "are right.")
                                      .arg(m_options.where == QLatin1String("the paired host") ? QStringLiteral("the Fugue helper on the host")
                                                                                              : QStringLiteral("the provider")));
}

bool RemoteHelperProvider::keyVerified() const { return tunneled() || m_instance.key.isEmpty() || m_gate.verified(QUrl(address())); }

void RemoteHelperProvider::withKeyCheck(std::function<void()> go, std::function<void(const Error &)> refuse) {
    if (keyVerified())
        return go();
    QPointer<RemoteHelperProvider> self(this);
    m_gate.check(QUrl(address()), [self, go = std::move(go), refuse = std::move(refuse)](bool ok) {
        if (!self)
            return;
        if (ok)
            return go();
        refuse(self->clearKeyRefused());
    });
}

Error RemoteHelperProvider::clearKeyRefused() const {
    return makeError(QStringLiteral("insecure_address"),
                     QStringLiteral("%1 (%2): the key would go in clear text to an address that is not on your own network.").arg(m_instance.name, address()),
                     QStringLiteral("Use an https:// address; http:// is only for hosts whose name resolves to this computer, a private network or a tailnet."));
}

QNetworkReply *RemoteHelperProvider::request(const QString &method, const QString &path, const QByteArray &body, const QByteArray &contentType) {
    QNetworkRequest request(QUrl(address() + path));
    if (path.endsWith(QLatin1String("/describe")) && isPairedHelper(m_instance))
        request.setTransferTimeout(kDescribeTimeoutMs);
    if (tunneled()) {
        // The session's own key and socket (a 0600 file in a 0700 folder of this user): never the instance's, never a proxy. Once its session
        // has ended there is none: the request goes nowhere and fails at once, as unreachable (unreachable() says why).
        const bool current = !tunnelDown();
        request.setAttribute(QNetworkRequest::FullLocalServerNameAttribute, current ? m_tunnel.socket : QStringLiteral("/nonexistent/fugue-ssh-ended"));
        request.setRawHeader("Authorization", "Bearer " + m_tunnel.key);
        if (!path.endsWith(QLatin1String("/describe")) && !path.endsWith(QLatin1String("/models")))
            m_options.ssh->touch(); // a job's activity: the idle stop counts from the last one
    } else if (!m_instance.key.isEmpty()) {
        request.setRawHeader("Authorization", "Bearer " + m_instance.key.toUtf8());
    }
    // The host answers where it is asked: a redirect would carry the key elsewhere.
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    if (!body.isEmpty())
        request.setHeader(QNetworkRequest::ContentTypeHeader, contentType);
    return m_network.sendCustomRequest(request, method.toLatin1(), body);
}

Result<QJsonObject> RemoteHelperProvider::parse(QNetworkReply *reply) const {
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QByteArray body = reply->readAll();
    const QJsonObject object = QJsonDocument::fromJson(body).object();
    if (status == 401 || status == 403)
        return unreachable(QStringLiteral("the host refused the key (HTTP %1).").arg(status));
    if (object.value("error").isObject())
        return hostError(object.value("error").toObject(), m_instance);
    if (status == 0)
        return unreachable(QStringLiteral("cannot reach it: %1.").arg(reply->errorString()));
    if (remote::isRedirect(status))
        return makeError(QStringLiteral("node_failed"), QStringLiteral("%1 answered with a redirect (HTTP %2); an address that redirects is not followed.").arg(m_options.where, QString::number(status)));
    if (status >= 400 || reply->error() != QNetworkReply::NoError)
        return makeError(QStringLiteral("node_failed"), QStringLiteral("%1 answered HTTP %2.").arg(m_options.where, QString::number(status)));
    return object;
}

void RemoteHelperProvider::sendPost(const QString &op, const QJsonObject &body, SentAnswer answer) {
    if (!keyVerified())
        return withKeyCheck([this, op, body, answer] { sendPost(op, body, answer); },
                            [answer](const Error &error) { answer(Result<QJsonObject>(error), 0); });
    // The generation it goes to, as it goes: its answer may come after that session ended, and another started.
    const quint64 generation = tunneled() && !tunnelDown() ? m_tunnel.generation : 0;
    QNetworkReply *reply = request(QStringLiteral("POST"), QStringLiteral("/fugue/v1/") + op,
                                   QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, generation, answer = std::move(answer)] {
        const Result<QJsonObject> parsed = parse(reply);
        reply->deleteLater();
        answer(parsed, generation);
    });
}

void RemoteHelperProvider::listModels(bool hash, const QStringList &names, Reply<QJsonObject> reply) {
    QJsonObject body;
    if (hash)
        body.insert("hash", true);
    if (!names.isEmpty())
        body.insert("names", QJsonArray::fromStringList(names));
    // A request to hash keeps an SSH host's session up as a job does (#814): its idle stop would end the helper, and the hashing with it,
    // while Fugue waits for the hashes. Touched on the answer, when the session is up (a touch before it is lost). A run asks again every
    // 20 s while files wait, which also queues them again in a new session.
    post(QStringLiteral("models"), body, [this, hash, reply = std::move(reply)](const Result<QJsonObject> &answer) {
        if (hash && answer.ok() && tunneled())
            m_options.ssh->touch();
        reply(answer);
    });
}

void RemoteHelperProvider::fetchModel(const QJsonObject &body, Reply<QJsonObject> reply) {
    post(QStringLiteral("fetch"), body, [reply = std::move(reply)](const Result<QJsonObject> &answer) { reply(answer); });
}

void RemoteHelperProvider::fetchStatus(const QString &name, Reply<QJsonObject> reply) {
    post(QStringLiteral("fetch_status"), QJsonObject{{"name", name}}, [reply = std::move(reply)](const Result<QJsonObject> &answer) { reply(answer); });
}

void RemoteHelperProvider::fetchCancel(const QString &name, Reply<QJsonObject> reply) {
    post(QStringLiteral("fetch_cancel"), QJsonObject{{"name", name}}, [reply = std::move(reply)](const Result<QJsonObject> &answer) { reply(answer); });
}

void RemoteHelperProvider::describe(Reply<Description> reply) {
    post(QStringLiteral("describe"), {}, [this, reply](const Result<QJsonObject> &answer) {
        if (!answer)
            return reply(Result<Description>(answer.errors()));
        QJsonObject described = answer.value();
        learn(described);
        if (!described.contains("capabilities") && !m_options.defaultCapabilities.isEmpty())
            described.insert("capabilities", QJsonArray::fromStringList(m_options.defaultCapabilities));
        reply(Result<Description>(parseDescription(described, m_options.defaultEngine, m_options.filesTitle)));
    }, true);
}

void RemoteHelperProvider::learn(const QJsonObject &described) {
    m_operations.clear();
    for (const QJsonValue &op : described.value("operations").toArray())
        m_operations.append(op.toString());
    if (const qint64 most = qint64(described.value("upload").toObject().value("chunk_most").toDouble()); most > 0)
        m_chunkMost = std::min(most, qint64(16) << 20);
    m_described = true;
}

namespace {

// The ids (of this provider) of the jobs whose output an input of `request` names: {"job", "output"} (engine/remote_data.h jobFileOf).
QStringList linkedJobsOf(const JobRequest &request) {
    QStringList jobs;
    for (auto it = request.inputs.begin(); it != request.inputs.end(); ++it) {
        const QJsonArray items = it.value().isArray() ? it.value().toArray() : QJsonArray{it.value()};
        for (const QJsonValue &item : items)
            if (const QString job = item.toObject().value(QStringLiteral("job")).toString(); !job.isEmpty() && !jobs.contains(job))
                jobs.append(job);
    }
    return jobs;
}

// `request` with every {"job": <this provider's id>, "output"} named the host's id for that job.
JobRequest withHostJobs(JobRequest request, const QHash<QString, QString> &hostJobs) {
    const auto host = [&hostJobs](const QJsonValue &value) {
        QJsonObject object = value.toObject();
        if (object.contains(QStringLiteral("job")))
            object.insert(QStringLiteral("job"), hostJobs.value(object.value(QStringLiteral("job")).toString()));
        return QJsonValue(object);
    };
    for (auto it = request.inputs.begin(); it != request.inputs.end(); ++it) {
        if (it.value().isArray()) {
            QJsonArray items;
            for (const QJsonValue &item : it.value().toArray())
                items.append(host(item));
            it.value() = items;
        } else {
            it.value() = host(it.value());
        }
    }
    return request;
}

} // namespace

void RemoteHelperProvider::submit(const JobRequest &request, Reply<QString> reply) {
    if (const QStringList linked = linkedJobsOf(request); !linked.isEmpty())
        return submitLinked(request, linked, std::move(reply));
    if (tunneled() && tunnelDown())
        return submitCold(request, std::move(reply));
    submitAs({}, request, std::move(reply));
}

// A job for an ssh host with no session up: the session starts first (ssh, the helper, its models), which takes seconds with nothing else to
// show. The job has an id of its own at once ("start-N", as a linked job has) so the run can show "Connecting to <host>..." meanwhile.
void RemoteHelperProvider::submitCold(const JobRequest &request, Reply<QString> reply) {
    const QString id = QStringLiteral("start-%1").arg(++m_linkCount);
    Job job;
    job.outputDir = request.outputDir;
    job.status.state = QStringLiteral("running");
    job.status.stage = QStringLiteral("connecting");
    job.status.message = QStringLiteral("Connecting to %1…").arg(m_instance.name);
    m_jobs.insert(id, job);
    later(std::move(reply), Result<QString>(id));
    QTimer::singleShot(0, this, [this, id, request] {
        const auto found = m_jobs.constFind(id);
        if (found == m_jobs.constEnd() || found->status.isTerminal())
            return;
        emit statusChanged(id, found->status);
        joinSession(id, request);
    });
}

// The job `id` (that has its id already) goes to the session that is up, or the one that starts for it.
void RemoteHelperProvider::joinSession(const QString &id, const JobRequest &request) {
    QPointer<RemoteHelperProvider> self(this);
    m_options.ssh->acquire(this, [self, id, request](const SshTunnel &tunnel, const Error &error) {
        if (!self)
            return;
        if (error.code.isEmpty()) { // the session is up whatever became of this job: the next one joins it
            self->m_tunnel = tunnel;
            self->m_tunnelLost = false;
        }
        if (!self->m_jobs.contains(id) || self->m_jobs.value(id).status.isTerminal())
            return; // cancelled meanwhile: the session stays up for the next job
        if (!error.code.isEmpty())
            return self->fail(id, error);
        // The helper of a session that restarted holds none of the models: the first step waits for them to load again.
        Job &job = self->m_jobs[id];
        job.note = tunnel.generation > 1 ? QStringLiteral("Reloading models…") : QString();
        job.status.message = job.note;
        job.status.stage = QStringLiteral("starting");
        emit self->statusChanged(id, job.status);
        self->submitAs(id, request, [self, id](const Result<QString> &sent) {
            if (self && !sent)
                self->fail(id, sent.error());
        });
    });
}

// A job the helper refused with helper_restarting (it ends itself, once quiet, to load the ONNX CUDA add-on installed since it started:
// helper/src/serve_flags.h) as a job of its own ("start-N"), sent once more to the next helper.
QString RemoteHelperProvider::restartJob(const JobRequest &request, quint64 generation) {
    const QString id = QStringLiteral("start-%1").arg(++m_linkCount);
    Job job;
    job.outputDir = request.outputDir;
    job.status.state = QStringLiteral("queued");
    m_jobs.insert(id, job);
    QTimer::singleShot(0, this, [this, id, request, generation] {
        if (m_jobs.contains(id) && !m_jobs.value(id).status.isTerminal())
            restartsFor(id, request, makeError(QStringLiteral("helper_restarting"), {}), generation);
    });
    return id;
}

// When `error` is the helper's helper_restarting and job `id` was not sent again yet: it waits for the next helper and goes once more (true).
// An ssh host's session is expected to end (SshSession::expectEnd: the next acquire waits for it, and starts the next one); a paired helper is
// asked until its describe no longer says "restarting". A second refusal fails the job as the helper said, and so does the first of a linked
// job: the outputs it reads are the ending helper's.
bool RemoteHelperProvider::restartsFor(const QString &id, const JobRequest &request, const Error &error, quint64 generation) {
    if (error.code != QLatin1String("helper_restarting") || !m_jobs.contains(id) || m_jobs.value(id).restarted || id.startsWith(QLatin1String("link-")))
        return false;
    Job &job = m_jobs[id];
    job.restarted = true;
    job.hostJob.clear();
    job.generation = 0;
    job.status.state = QStringLiteral("running");
    job.status.stage = QStringLiteral("restarting");
    job.status.message = QStringLiteral("Restarting %1's helper for the ONNX CUDA add-on…").arg(m_instance.name);
    emit statusChanged(id, job.status);
    if (tunneled()) {
        m_options.ssh->expectEnd(generation);
        joinSession(id, request);
    } else {
        whenRestarted(id, request, QDeadlineTimer(kRestartWaitMs));
    }
    return true;
}

// A paired helper that restarts (systemd brings it back): its describe is asked every second until it answers without "restarting", or
// the wait is over; then the job goes once more.
void RemoteHelperProvider::whenRestarted(const QString &id, const JobRequest &request, const QDeadlineTimer &deadline) {
    if (!m_jobs.contains(id) || m_jobs.value(id).status.isTerminal())
        return;
    sendPost(QStringLiteral("describe"), {}, [this, id, request, deadline](const Result<QJsonObject> &answer, quint64) {
        if (!m_jobs.contains(id) || m_jobs.value(id).status.isTerminal())
            return;
        if ((!answer || answer->value(QStringLiteral("restarting")).toBool()) && !deadline.hasExpired()) {
            QTimer::singleShot(retryDelayMs(), this, [this, id, request, deadline] { whenRestarted(id, request, deadline); });
            return;
        }
        m_described = false; // the new helper may offer more (the ops that need CUDA)
        submitAs(id, request, [this, id](const Result<QString> &sent) {
            if (!sent)
                fail(id, sent.error());
        });
    });
}

// A job that reads the output of jobs queued on this host (linked jobs, helper/README.md): it has an id of its own at once ("link-N"), so the
// scheduler can cancel and watch it, and goes to the host the moment every job it reads has its host id, which is after those were sent.
// The host runs jobs in the order they came, so it has them done when this one starts.
void RemoteHelperProvider::submitLinked(const JobRequest &request, const QStringList &reads, Reply<QString> reply) {
    if (!m_operations.contains(QLatin1String("job_refs")))
        return later(std::move(reply), Result<QString>(makeError(QStringLiteral("node_failed"),
                                                                 QStringLiteral("%1 cannot take a job's output as an input (its helper is older than this Fugue).").arg(m_options.where))));
    for (const QString &job : reads)
        if (!m_jobs.contains(job))
            return later(std::move(reply), Result<QString>(makeError(QStringLiteral("unknown_run"), QStringLiteral("No job %1 to read from.").arg(job))));
    const QString id = QStringLiteral("link-%1").arg(++m_linkCount);
    Job job;
    job.outputDir = request.outputDir;
    job.status.state = QStringLiteral("queued");
    job.status.stage = QStringLiteral("waiting");
    m_jobs.insert(id, job);
    m_linked.insert(id, Linked{request, reads});
    later(std::move(reply), Result<QString>(id));
    resolveLinkedLater();
}

void RemoteHelperProvider::resolveLinkedLater() {
    if (m_linkedPending)
        return;
    m_linkedPending = true;
    QTimer::singleShot(0, this, [this] {
        m_linkedPending = false;
        resolveLinked();
    });
}

// Each linked job whose producers all have a host id goes to the host; one whose producer failed or was cancelled ends the same way (the
// host would answer the same, and a producer that never reached it cannot).
void RemoteHelperProvider::resolveLinked() {
    QStringList ids = m_linked.keys();
    // In the order they were submitted, so the host's queue holds the items of a mapped node in item order.
    std::sort(ids.begin(), ids.end(), [](const QString &a, const QString &b) { return a.mid(5).toInt() < b.mid(5).toInt(); });
    for (const QString &id : ids) {
        const auto waiting = m_linked.constFind(id);
        if (waiting == m_linked.constEnd())
            continue;
        QHash<QString, QString> hostJobs;
        bool ready = true;
        std::optional<Error> broken;
        for (const QString &read : waiting->reads) {
            const auto producer = m_jobs.constFind(read);
            if (producer == m_jobs.constEnd() || producer->status.state == QLatin1String("error") || producer->status.state == QLatin1String("cancelled")) {
                const bool cancelled = producer != m_jobs.constEnd() && producer->status.state == QLatin1String("cancelled");
                broken = makeError(cancelled ? QStringLiteral("cancelled") : QStringLiteral("node_failed"),
                                   QStringLiteral("The job whose output this one reads %1.").arg(cancelled ? QStringLiteral("was cancelled") : QStringLiteral("failed")));
                break;
            }
            if (tunneled() && producer->generation != 0 && producer->generation != m_tunnel.generation) {
                // It ran in an earlier session: that host id now names nothing, or another job of the new helper. Never linked; the scheduler makes it again.
                broken = makeError(QStringLiteral("blob_missing"), QStringLiteral("The job whose output this one reads ran in an ssh session that has ended."),
                                   QStringLiteral("Run again: the stages that made it are made again on the new session."));
                break;
            }
            if (producer->hostJob.isEmpty())
                ready = false;
            else
                hostJobs.insert(read, producer->hostJob);
        }
        if (broken) {
            m_linked.remove(id);
            fail(id, *broken);
        } else if (ready) {
            const JobRequest request = withHostJobs(waiting->request, hostJobs);
            m_linked.remove(id);
            submitAs(id, request, [this, id](const Result<QString> &sent) {
                if (!sent)
                    fail(id, sent.error());
            });
        }
    }
}

// `id` empty: a job of this provider with the host's id (or "upload-N" while its files go). `id` set: the linked job that has that id already.
void RemoteHelperProvider::submitAs(const QString &id, const JobRequest &request, Reply<QString> reply) {
    // The files that go by upload, when the host has it: each over the threshold, and then the largest while the rest is too much
    // for one request.
    QList<UploadFile> files;
    qint64 inlineBytes = inlineDataBytes(request);
    for (const QString &path : jobFiles(request)) {
        const qint64 size = QFileInfo(path).size();
        files.append({path, size, {}});
        inlineBytes += size;
    }
    std::sort(files.begin(), files.end(), [](const UploadFile &a, const UploadFile &b) { return a.size > b.size; });
    QList<UploadFile> uploads;
    for (const UploadFile &file : std::as_const(files))
        if (file.size > 0 && (file.size >= m_uploadThreshold || inlineBytes > kInlineMost)) {
            uploads.append(file);
            inlineBytes -= file.size;
        }
    if (uploads.isEmpty() && !request.keepOutputs)
        return submitInline(request, std::move(reply), id);
    auto decide = [this, request, uploads, reply, id] {
        JobRequest asked = request;
        asked.keepOutputs = request.keepOutputs && m_operations.contains(QLatin1String("blob")); // an older helper keeps nothing: its files come here
        if (uploads.isEmpty())
            return submitInline(asked, reply, id);
        if (!m_operations.contains(QLatin1String("upload")))
            return submitInline(asked, reply, id); // a helper older than the upload: as before
        startUpload(asked, uploads, reply, id);
    };
    if (m_described)
        return decide();
    post(QStringLiteral("describe"), {}, [this, decide, reply](const Result<QJsonObject> &answer) {
        if (!answer)
            return reply(Result<QString>(answer.errors()));
        learn(answer.value());
        decide();
    }, true);
}

void RemoteHelperProvider::submitInline(const JobRequest &request, Reply<QString> reply, const QString &linkedId) {
    const QString outputDir = request.outputDir;
    submitNow(request, {}, [this, reply, outputDir, linkedId, request](const Result<QJsonObject> &answer, quint64 generation) {
        if (!answer && answer.error().code == QLatin1String("helper_restarting")) {
            if (linkedId.isEmpty()) // refused by a helper that restarts for the ONNX CUDA add-on: the job gets an id now, and goes to the next helper
                return reply(Result<QString>(restartJob(request, generation)));
            if (restartsFor(linkedId, request, answer.error(), generation))
                return;
        }
        if (!answer)
            return reply(Result<QString>(answer.errors()));
        const QString hostJob = answer->value("job").toString();
        if (!linkedId.isEmpty()) { // the job has its id since it was linked
            if (!m_jobs.contains(linkedId))
                return;
            if (m_jobs.value(linkedId).status.isTerminal()) { // cancelled while the submit was out: the host's job is cancelled too
                post(QStringLiteral("cancel"), QJsonObject{{"job", hostJob}}, [](const Result<QJsonObject> &) {});
                return;
            }
            m_jobs[linkedId].hostJob = hostJob;
            m_jobs[linkedId].generation = generation;
            JobStatus queued;
            queued.state = QStringLiteral("queued");
            change(linkedId, queued);
            if (!m_poll.isActive())
                m_poll.start();
            resolveLinkedLater(); // a job that reads this one can go now
            return reply(Result<QString>(linkedId));
        }
        Job job;
        job.hostJob = hostJob;
        job.generation = generation;
        job.outputDir = outputDir;
        job.status.state = QStringLiteral("queued");
        // The host's ids restart at 1 with each helper process: over ssh the provider's id names the generation too, or a job of the next one
        // would take the place of a finished job of this one (and a job that reads the old one would read the new).
        const QString id = tunneled() ? QStringLiteral("s%1-%2").arg(job.generation).arg(hostJob) : hostJob;
        m_jobs.insert(id, job);
        if (!m_poll.isActive())
            m_poll.start();
        resolveLinkedLater();
        reply(Result<QString>(id));
    });
}

void RemoteHelperProvider::submitNow(const JobRequest &request, const QHash<QString, QString> &blobs, SentAnswer answer) {
    const Reply<QJsonObject> unsent = [answer](const Result<QJsonObject> &result) { answer(result, 0); };
    // The files go with the job, read now: a stage file of an earlier node is already in the run folder.
    QJsonObject inputs;
    for (auto it = request.inputs.begin(); it != request.inputs.end(); ++it) {
        const Result<QJsonValue> data = dataOf(it.key(), it.value(), blobs);
        if (!data)
            return later(unsent, Result<QJsonObject>(data.errors()));
        inputs.insert(it.key(), data.value());
    }
    // Edit references are files in the generation options (ref_images: [{"image": PATH}]).
    QJsonObject params = request.params;
    if (params.value("ref_images").isArray()) {
        QJsonArray references;
        for (const QJsonValue &item : params.value("ref_images").toArray()) {
            QJsonObject reference = item.toObject();
            if (reference.value("image").isString()) {
                const QString path = reference.value("image").toString();
                if (blobs.contains(path)) {
                    reference.insert("image", QJsonObject{{"blob", blobs.value(path)}, {"format", formatOf(QStringLiteral("ref_images"), path)}});
                } else {
                    const Result<QJsonObject> data = asData(QStringLiteral("ref_images"), path);
                    if (!data)
                        return later(unsent, Result<QJsonObject>(data.errors()));
                    reference.insert("image", data.value());
                }
            }
            references.append(reference);
        }
        params.insert("ref_images", references);
    }
    QJsonObject message{{"capability", request.capability}, {"params", params}, {"inputs", inputs}};
    if (!request.model.isEmpty())
        message.insert("model", request.model);
    if (request.keepOutputs) // the next stages run there too: the stage files stay as blobs, and the result names them
        message.insert("keep_outputs", true);
    // The picture of the sampling (8.10), as the local helper is asked: a key a helper without it ignores, so it gives no frames.
    if (const QString preview = HelperProvider::previewMode(request.capability); !preview.isEmpty())
        message.insert("preview", preview);
    postSent(QStringLiteral("submit"), message, std::move(answer), true);
}

void RemoteHelperProvider::startUpload(const JobRequest &request, const QList<UploadFile> &files, Reply<QString> reply, const QString &linkedId) {
    if (!linkedId.isEmpty() && (!m_jobs.contains(linkedId) || m_jobs.value(linkedId).status.isTerminal()))
        return; // cancelled (or failed) while the host was asked: a job that is over stays over
    const QString id = linkedId.isEmpty() ? QStringLiteral("upload-%1").arg(++m_uploadCount) : linkedId;
    auto upload = std::make_shared<Upload>();
    upload->request = request;
    upload->files = files;
    for (const UploadFile &file : files)
        upload->total += file.size;
    m_uploads.insert(id, upload);
    Job job = linkedId.isEmpty() ? Job() : m_jobs.value(id);
    job.outputDir = request.outputDir;
    job.status.state = QStringLiteral("running");
    job.status.stage = QStringLiteral("uploading");
    job.status.message = QStringLiteral("Sending %1 MB to %2…").arg(megabytes(upload->total), m_instance.name);
    m_jobs.insert(id, job);
    if (linkedId.isEmpty())
        later(std::move(reply), Result<QString>(id));
    QTimer::singleShot(0, this, [this, id] {
        uploadProgress(id);
        uploadNext(id);
    });
}

void RemoteHelperProvider::uploadNext(const QString &id) {
    const std::shared_ptr<Upload> upload = m_uploads.value(id);
    if (!upload || upload->cancelled->load())
        return;
    if (upload->next >= upload->files.size()) { // every file is on the host: the job goes, naming them
        QHash<QString, QString> blobs;
        for (const UploadFile &file : std::as_const(upload->files))
            blobs.insert(file.path, file.sha);
        submitNow(upload->request, blobs, [this, id, upload](const Result<QJsonObject> &answer, quint64 generation) {
            m_uploads.remove(id);
            if (upload->cancelled->load()) { // cancelled while the submit was out: the host's job is cancelled too
                if (answer)
                    post(QStringLiteral("cancel"), QJsonObject{{"job", answer->value("job").toString()}}, [](const Result<QJsonObject> &) {});
                return;
            }
            if (!m_jobs.contains(id))
                return;
            if (!answer && restartsFor(id, upload->request, answer.error(), generation))
                return;
            if (!answer)
                return fail(id, answer.error());
            Job &job = m_jobs[id];
            job.hostJob = answer->value("job").toString();
            job.generation = generation;
            JobStatus queued;
            queued.state = QStringLiteral("queued");
            change(id, queued);
            if (!m_poll.isActive())
                m_poll.start();
            resolveLinkedLater(); // a job that reads this one can go now
        });
        return;
    }
    // Hashed on a pool thread (a 245 MB file takes a second or so), then begun on the host.
    auto *watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcher<QString>::finished, this, [this, id, upload, watcher] {
        watcher->deleteLater();
        if (upload->cancelled->load() || !m_uploads.contains(id))
            return;
        const QString sha = watcher->result();
        UploadFile &file = upload->files[upload->next];
        if (sha.isEmpty())
            return uploadFailed(id, makeError(QStringLiteral("node_failed"), QStringLiteral("Cannot read %1 to send it to %2.").arg(file.path, m_options.where)));
        file.sha = sha;
        beginFile(id);
    });
    watcher->setFuture(hashLater(upload->files.at(upload->next).path, upload->cancelled));
}

void RemoteHelperProvider::beginFile(const QString &id) {
    const std::shared_ptr<Upload> upload = m_uploads.value(id);
    if (!upload || upload->cancelled->load())
        return;
    const UploadFile file = upload->files.at(upload->next);
    postSent(QStringLiteral("upload_begin"), QJsonObject{{"sha256", file.sha}, {"size", double(file.size)}, {"kind", "input"}},
         [this, id, upload, file](const Result<QJsonObject> &answer, quint64 generation) {
             if (upload->cancelled->load() || !m_uploads.contains(id))
                 return;
             if (!answer && answer.error().code == QLatin1String("helper_restarting")) { // a helper that is closing to restart: the job goes to the next one
                 m_uploads.remove(id);
                 if (restartsFor(id, upload->request, answer.error(), generation))
                     return;
             }
             if (!answer)
                 return uploadFailed(id, answer.error());
             if (answer->value("state").toString() == QLatin1String("hashing")) { // it reads the part it kept again: asked again after a wait
                 QTimer::singleShot(hashingDelayMs(upload->hashWaits++), this, [this, id] { beginFile(id); });
                 return;
             }
             upload->hashWaits = 0;
             if (answer->value("state").toString() == QLatin1String("done")) { // the host has these bytes already
                 upload->done += file.size;
                 upload->offset = 0;
                 ++upload->next;
                 uploadProgress(id);
                 return uploadNext(id);
             }
             upload->offset = qint64(answer->value("received").toDouble());
             sendChunk(id);
         });
}

void RemoteHelperProvider::sendChunk(const QString &id) {
    const std::shared_ptr<Upload> upload = m_uploads.value(id);
    if (!upload || upload->cancelled->load())
        return;
    const UploadFile file = upload->files.at(upload->next);
    if (upload->offset >= file.size)
        return endFile(id);
    if (tunnelDown())
        return uploadFailed(id, unreachable(QString()));
    if (!keyVerified())
        return withKeyCheck([this, id] { sendChunk(id); }, [this, id](const Error &error) { uploadFailed(id, error); });
    QFile source(file.path);
    QByteArray bytes;
    if (source.open(QIODevice::ReadOnly) && source.seek(upload->offset))
        bytes = source.read(std::min(m_chunkMost, file.size - upload->offset));
    if (bytes.isEmpty())
        return uploadFailed(id, makeError(QStringLiteral("node_failed"), QStringLiteral("Cannot read %1 to send it to %2.").arg(file.path, m_options.where)));
    const qint64 length = bytes.size();
    QNetworkReply *reply = request(QStringLiteral("POST"), QStringLiteral("/fugue/v1/upload_chunk?id=%1&offset=%2").arg(file.sha).arg(upload->offset), bytes,
                                   QByteArrayLiteral("application/octet-stream"));
    upload->inFlight = reply;
    transferring();
    connect(reply, &QNetworkReply::finished, this, [this, id, upload, reply, length] {
        const Result<QJsonObject> answer = parse(reply);
        reply->deleteLater();
        if (upload->cancelled->load() || !m_uploads.contains(id))
            return;
        if (!answer) {
            if (++upload->retries > kChunkRetries)
                return uploadFailed(id, answer.error());
            return resumeFile(id, answer.error());
        }
        upload->retries = 0;
        upload->offset = qint64(answer->value("received").toDouble(double(upload->offset + length)));
        uploadProgress(id);
        sendChunk(id);
    });
}

void RemoteHelperProvider::resumeFile(const QString &id, const Error &why) {
    // After a wait the host says how much it has (upload_status), and the file goes on from there; an upload it no longer knows (it
    // restarted) is begun again, which answers the bytes of its part.
    QTimer::singleShot(retryDelayMs(), this, [this, id, why] {
        const std::shared_ptr<Upload> upload = m_uploads.value(id);
        if (!upload || upload->cancelled->load())
            return;
        const QString sha = upload->files.at(upload->next).sha;
        post(QStringLiteral("upload_status"), QJsonObject{{"id", sha}}, [this, id, upload](const Result<QJsonObject> &answer) {
            if (upload->cancelled->load() || !m_uploads.contains(id))
                return;
            if (!answer)
                return beginFile(id);
            upload->offset = qint64(answer->value("received").toDouble());
            sendChunk(id);
        });
    });
}

void RemoteHelperProvider::endFile(const QString &id) {
    const std::shared_ptr<Upload> upload = m_uploads.value(id);
    if (!upload)
        return;
    const UploadFile file = upload->files.at(upload->next);
    post(QStringLiteral("upload_end"), QJsonObject{{"id", file.sha}}, [this, id, upload, file](const Result<QJsonObject> &answer) {
        if (upload->cancelled->load() || !m_uploads.contains(id))
            return;
        if (!answer)
            return uploadFailed(id, answer.error());
        if (answer->value("blob").toString() != file.sha)
            return uploadFailed(id, makeError(QStringLiteral("node_failed"), QStringLiteral("%1 did not keep %2 after its upload.").arg(m_options.where, file.path)));
        upload->done += file.size;
        upload->offset = 0;
        ++upload->next;
        uploadProgress(id);
        uploadNext(id);
    });
}

void RemoteHelperProvider::uploadProgress(const QString &id) {
    const std::shared_ptr<Upload> upload = m_uploads.value(id);
    if (!upload || !m_jobs.contains(id))
        return;
    JobStatus status = m_jobs.value(id).status;
    status.progress = upload->total > 0 ? double(upload->done + upload->offset) / double(upload->total) : 0;
    change(id, status);
}

void RemoteHelperProvider::uploadFailed(const QString &id, const Error &error) {
    m_uploads.remove(id);
    fail(id, error);
}

struct RemoteHelperProvider::ModelSend {
    QString path, name, sha, id; // id: the host's, "model-<sha256>"
    qint64 size = 0;
    qint64 offset = 0;           // the bytes the host has
    int retries = 0;             // failed chunks in a row
    int hashWaits = 0;           // begins the host answered "hashing" to, in a row
    std::function<void(qint64)> progress;
    Reply<Nothing> reply;
    bool finished = false;
    bool stopping = false;       // a stop was asked: the host is told to drop the part, and the upload ends when it answered
    QPointer<QNetworkReply> inFlight;
    void end(const Result<Nothing> &result) {
        if (finished)
            return;
        finished = true;
        reply(result);
    }
};

std::function<void()> RemoteHelperProvider::uploadModel(const QString &path, const QString &name, const QString &sha256, qint64 size,
                                                        const std::function<void(qint64)> &progress, Reply<Nothing> reply) {
    auto send = std::make_shared<ModelSend>();
    send->path = path;
    send->name = name;
    send->sha = sha256.startsWith(QLatin1String("sha256:")) ? sha256.mid(7) : sha256;
    send->id = QStringLiteral("model-") + send->sha;
    send->size = size;
    send->progress = progress;
    send->reply = std::move(reply);
    m_modelSends.removeIf([](const std::weak_ptr<ModelSend> &old) { return old.expired(); });
    m_modelSends.append(send);
    // The chunk size and the operations are learned from describe, which a run has asked already; a provider made for this asks first.
    const auto go = [this, send] {
        if (!takesModelUploads())
            return send->end(Result<Nothing>(makeError(QStringLiteral("upload_failed"),
                                                       QStringLiteral("%1 could not take %2: its helper is too old to take models by upload.").arg(m_options.where, send->name),
                                                       QStringLiteral("Update its helper (`fugue pair`), and start it with --cache DIR."))));
        modelBegin(send);
    };
    if (m_described)
        QTimer::singleShot(0, this, go);
    else
        post(QStringLiteral("describe"), {}, [this, send, go](const Result<QJsonObject> &answer) {
            if (!answer)
                return send->end(Result<Nothing>(answer.errors()));
            learn(answer.value());
            go();
        }, true);
    return [this, send] {
        if (send->finished || send->stopping)
            return;
        send->stopping = true;
        if (send->inFlight)
            send->inFlight->abort();
        // The upload ends once the host has been told (it removes the part), or after a few seconds when it does not answer.
        const Error stopped = makeError(QStringLiteral("cancelled"), QStringLiteral("Stopped. %1 drops what it had of %2.").arg(m_options.where, send->name));
        cancelUpload(send->id, [send] { return !send->finished; }, [send, stopped] { send->end(Result<Nothing>(stopped)); });
        // The wait counts the host's silence, not a stall of this process: a timer that fires late means the loop was held up (the cancel may
        // not even have left yet, and ending now would drop it with the provider), so the wait starts again, once.
        QElapsedTimer waited;
        waited.start();
        QTimer::singleShot(kStopWaitMs, this, [this, send, stopped, waited] {
            if (waited.elapsed() > kStopWaitMs + kStopLateMs)
                return void(QTimer::singleShot(kStopWaitMs, this, [send, stopped] { send->end(Result<Nothing>(stopped)); }));
            send->end(Result<Nothing>(stopped));
        });
    };
}

// Tells the host to drop the part of the upload `id`, and `done` runs once it has answered. A request that is lost on the way (the connection
// of the chunk that a stop aborted closes the ones queued behind it) is sent again a few times, `wanted` (when set) still true: the part stays
// on the host otherwise. Nothing waits for it: a provider that is gone takes its resends with it.
void RemoteHelperProvider::cancelUpload(const QString &id, std::function<bool()> wanted, std::function<void()> done, int tries) {
    if (uploadLive(id)) { // the id is the content's hash: an upload begun again meanwhile has it, and a cancel would drop its part
        if (done)
            done();
        return;
    }
    post(QStringLiteral("upload_cancel"), QJsonObject{{"id", id}}, [this, id, wanted, done, tries](const Result<QJsonObject> &answer) {
        if (!answer && answer.error().code == QLatin1String("provider_unreachable") && tries < kCancelTries && (!wanted || wanted()))
            return void(QTimer::singleShot(retryDelayMs(), this, [this, id, wanted, done, tries] { cancelUpload(id, wanted, done, tries + 1); }));
        if (done)
            done();
    });
}

bool RemoteHelperProvider::uploadLive(const QString &id) const {
    for (const std::weak_ptr<ModelSend> &weak : m_modelSends)
        if (const std::shared_ptr<ModelSend> send = weak.lock(); send && send->id == id && !send->finished && !send->stopping)
            return true;
    for (const std::shared_ptr<Upload> &upload : m_uploads)
        if (upload->next < upload->files.size() && upload->files.at(upload->next).sha == id && !upload->cancelled->load())
            return true;
    return false;
}

void RemoteHelperProvider::modelBegin(const std::shared_ptr<ModelSend> &send) {
    if (send->finished || send->stopping)
        return;
    post(QStringLiteral("upload_begin"), QJsonObject{{"sha256", send->sha}, {"size", double(send->size)}, {"kind", "model"}, {"name", send->name}},
         [this, send](const Result<QJsonObject> &answer) {
             if (send->stopping) { // a stop came while the begin was out: the host may have opened the upload since, so it is told again
                 if (answer)
                     cancelUpload(send->id, {}, {});
                 return;
             }
             if (send->finished)
                 return;
             if (!answer)
                 return send->end(Result<Nothing>(answer.errors()));
             if (answer->value("state").toString() == QLatin1String("hashing")) { // it reads the part it kept again: asked again after a wait
                 QTimer::singleShot(hashingDelayMs(send->hashWaits++), this, [this, send] { modelBegin(send); });
                 return;
             }
             send->hashWaits = 0;
             if (answer->value("state").toString() == QLatin1String("done")) { // the host has these bytes at that name already
                 send->progress(send->size);
                 return send->end(Result<Nothing>(Nothing{}));
             }
             send->offset = qint64(answer->value("received").toDouble());
             send->progress(send->offset);
             modelChunk(send);
         });
}

void RemoteHelperProvider::modelChunk(const std::shared_ptr<ModelSend> &send) {
    if (send->finished || send->stopping)
        return;
    if (send->offset >= send->size)
        return modelEnd(send);
    if (tunnelDown())
        return send->end(Result<Nothing>(unreachable(QString())));
    if (!keyVerified())
        return withKeyCheck([this, send] { modelChunk(send); }, [send](const Error &error) { send->end(Result<Nothing>(error)); });
    QFile source(send->path);
    QByteArray bytes;
    if (source.open(QIODevice::ReadOnly) && source.seek(send->offset))
        bytes = source.read(std::min(m_chunkMost, send->size - send->offset));
    if (bytes.isEmpty())
        return send->end(Result<Nothing>(makeError(QStringLiteral("upload_failed"), QStringLiteral("Cannot read %1 to send it to %2.").arg(send->path, m_options.where))));
    const qint64 length = bytes.size();
    QNetworkReply *reply = request(QStringLiteral("POST"), QStringLiteral("/fugue/v1/upload_chunk?id=%1&offset=%2").arg(send->id).arg(send->offset), bytes,
                                   QByteArrayLiteral("application/octet-stream"));
    send->inFlight = reply;
    transferring();
    connect(reply, &QNetworkReply::finished, this, [this, send, reply, length] {
        const Result<QJsonObject> answer = send->stopping ? Result<QJsonObject>(makeError(QStringLiteral("cancelled"), QString())) : parse(reply);
        reply->deleteLater();
        if (send->finished || send->stopping)
            return;
        if (!answer) {
            if (++send->retries > kChunkRetries)
                return send->end(Result<Nothing>(answer.errors()));
            return modelResume(send);
        }
        send->retries = 0;
        send->offset = qint64(answer->value("received").toDouble(double(send->offset + length)));
        send->progress(send->offset);
        modelChunk(send);
    });
}

void RemoteHelperProvider::modelResume(const std::shared_ptr<ModelSend> &send) {
    // After a wait the host says how much it has (upload_status); an upload it no longer knows is begun again, which answers the bytes of its part.
    QTimer::singleShot(retryDelayMs(), this, [this, send] {
        if (send->finished || send->stopping)
            return;
        post(QStringLiteral("upload_status"), QJsonObject{{"id", send->id}}, [this, send](const Result<QJsonObject> &answer) {
            if (send->finished || send->stopping)
                return;
            if (!answer)
                return modelBegin(send);
            send->offset = qint64(answer->value("received").toDouble());
            send->progress(send->offset);
            modelChunk(send);
        });
    });
}

void RemoteHelperProvider::modelEnd(const std::shared_ptr<ModelSend> &send) {
    post(QStringLiteral("upload_end"), QJsonObject{{"id", send->id}, {"name", send->name}}, [this, send](const Result<QJsonObject> &answer) {
        if (send->finished || send->stopping)
            return;
        if (!answer)
            return send->end(Result<Nothing>(answer.errors()));
        if (answer->value("name").toString() != send->name)
            return send->end(Result<Nothing>(makeError(QStringLiteral("upload_failed"), QStringLiteral("%1 did not keep %2 under its name after the upload.").arg(m_options.where, send->name))));
        send->progress(send->size);
        send->end(Result<Nothing>(Nothing{}));
    });
}

void RemoteHelperProvider::status(const QString &job, Reply<JobStatus> reply) {
    const auto found = m_jobs.constFind(job);
    if (found == m_jobs.constEnd())
        return later(std::move(reply),
                     Result<JobStatus>(makeError(QStringLiteral("unknown_run"), QStringLiteral("No job %1.").arg(job))));
    later(std::move(reply), Result<JobStatus>(found->status));
}

void RemoteHelperProvider::cancel(const QString &job, Reply<QString> reply) {
    const auto found = m_jobs.constFind(job);
    if (found == m_jobs.constEnd())
        return later(std::move(reply),
                     Result<QString>(makeError(QStringLiteral("unknown_run"), QStringLiteral("No job %1.").arg(job))));
    if (found->status.isTerminal())
        return later(std::move(reply), Result<QString>(found->status.state));
    if (m_linked.remove(job) || (found->hostJob.isEmpty() && !m_uploads.contains(job))) { // not sent yet (waiting for what it reads, or the submit is out)
        JobStatus cancelled;
        cancelled.state = QStringLiteral("cancelled");
        change(job, cancelled);
        return later(std::move(reply), Result<QString>(cancelled.state));
    }
    if (const std::shared_ptr<Upload> upload = m_uploads.take(job)) { // its files are still going: the upload stops, and the host drops the part
        upload->cancelled->store(true);
        if (upload->inFlight)
            upload->inFlight->abort();
        if (upload->next < upload->files.size() && !upload->files.at(upload->next).sha.isEmpty())
            cancelUpload(upload->files.at(upload->next).sha, {}, {});
        JobStatus cancelled;
        cancelled.state = QStringLiteral("cancelled");
        change(job, cancelled);
        return later(std::move(reply), Result<QString>(cancelled.state));
    }
    post(QStringLiteral("cancel"), QJsonObject{{"job", found->hostJob}}, [this, job, reply](const Result<QJsonObject> &) {
        reply(Result<QString>(m_jobs.value(job).status.state));
    });
}

void RemoteHelperProvider::result(const QString &job, Reply<JobResult> reply) {
    const auto found = m_jobs.constFind(job);
    if (found == m_jobs.constEnd() || found->status.state != QLatin1String("done"))
        return later(std::move(reply), Result<JobResult>(makeError(QStringLiteral("unknown_run"),
                                                                   QStringLiteral("Job %1 has no result.").arg(job))));
    later(std::move(reply), Result<JobResult>(found->result));
}

void RemoteHelperProvider::poll() {
    bool active = false;
    const QStringList ids = m_jobs.keys();
    for (const QString &id : ids) {
        Job &job = m_jobs[id];
        if (job.status.isTerminal() || job.hostJob.isEmpty()) // an upload's job is not on the host yet: polled once it is
            continue;
        if (tunneled() && job.generation != 0 && job.generation != m_tunnel.generation)
            continue; // its session ended (sessionEnded fails it): never asked of another helper
        active = true;
        if (job.polling)
            continue;
        job.polling = true;
        post(QStringLiteral("status"), QJsonObject{{"job", job.hostJob}}, [this, id](const Result<QJsonObject> &answer) {
            if (!m_jobs.contains(id) || m_jobs.value(id).status.isTerminal())
                return;
            Job &job = m_jobs[id];
            if (!answer) {
                job.polling = false;
                // A host that cannot be reached for a few polls in a row has lost the job; an answer
                // that is an error is the job's (it ended).
                if (answer.error().code == QLatin1String("provider_unreachable") && ++job.failures < kLostPolls)
                    return;
                return fail(id, answer.error());
            }
            job.failures = 0;
            JobStatus status;
            status.state = answer->value("state").toString();
            status.progress = answer->value("progress").toDouble();
            status.stage = answer->value("stage").toString();
            if (status.state == QLatin1String("error"))
                status.error = hostError(answer->value("error").toObject(), m_instance);
            if (status.state == QLatin1String("done"))
                return fetch(id); // polling stays set until the files are here
            job.polling = false;
            // A host that has frames of the sampling counts them; an older one has no such field and gives none.
            job.previewSeq = quint64(answer->value("preview_seq").toDouble());
            if (status.state != job.status.state || status.progress != job.status.progress || status.stage != job.status.stage)
                change(id, status);
            if (job.previewSeq > job.previewSeen)
                fetchPreview(id);
        });
    }
    if (!active)
        m_poll.stop();
}

namespace {
constexpr qint64 kMaxPreviewBytes = qint64(8) << 20; // a frame of the sampling is a small picture: more is cut off
}

void RemoteHelperProvider::fetchPreview(const QString &id) {
    Job &job = m_jobs[id];
    if (job.previewBusy || job.hostJob.isEmpty() || tunnelDown() || !keyVerified()) // not asked while the key needs a look: the next poll will
        return;
    job.previewBusy = true;
    const quint64 seq = job.previewSeq;
    QPointer<RemoteHelperProvider> self(this);
    QNetworkReply *reply = request(QStringLiteral("GET"), QStringLiteral("/fugue/v1/preview/%1").arg(QString::fromLatin1(QUrl::toPercentEncoding(job.hostJob))), {});
    // A host that sends more than a frame can be is cut off, so a body is never taken whole into memory.
    connect(reply, &QNetworkReply::downloadProgress, reply, [reply](qint64 received, qint64) {
        if (received > kMaxPreviewBytes)
            reply->abort();
    });
    connect(reply, &QNetworkReply::finished, this, [self, id, seq, reply] {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray bytes = reply->readAll();
        reply->deleteLater();
        if (!self || !self->m_jobs.contains(id))
            return;
        Job &job = self->m_jobs[id];
        job.previewBusy = false;
        job.previewSeen = seq; // a frame that did not come is not asked for again until the host has a newer one
        static const QByteArray png("\x89PNG\r\n\x1a\n");
        if (status != 200 || bytes.isEmpty() || bytes.size() > kMaxPreviewBytes || !bytes.startsWith(png) || job.status.isTerminal())
            return; // a missing or odd frame is no error: the run goes on without it
        JobStatus shown = job.status;
        shown.preview = bytes;
        job.status = shown; // not change(): a status request may be out, and that one is still polling
        emit self->statusChanged(id, shown);
    });
}

void RemoteHelperProvider::fail(const QString &job, const Error &error) {
    JobStatus status;
    status.state = QStringLiteral("error");
    status.error = error;
    change(job, status);
}

void RemoteHelperProvider::change(const QString &job, const JobStatus &status) {
    Job &held = m_jobs[job];
    held.status = status;
    if (held.status.message.isEmpty() && held.status.progress == 0 && !held.note.isEmpty() && !status.isTerminal())
        held.status.message = held.note; // what the person waits for until the first step (submitCold)
    held.polling = false;
    if (status.isTerminal()) {
        touch();
        if (!m_linked.isEmpty())
            resolveLinkedLater(); // the jobs that read this one end with it
    }
    emit statusChanged(job, held.status);
}

namespace {

// What the result's files are to be fetched as: each {"file": i, "format", "size"} in `outputs`.
struct Download {
    QString name;  // the output, with -k for the k-th of a list
    int file = 0;
    QString format;
    qint64 size = -1;
    QStringList where; // the path in outputs: {name} or {name, index}
};

} // namespace

void RemoteHelperProvider::fetch(const QString &id) {
    post(QStringLiteral("result"), QJsonObject{{"job", m_jobs.value(id).hostJob}}, [this, id](const Result<QJsonObject> &answer) {
        if (!answer)
            return fail(id, answer.error());
        const QString outputDir = m_jobs.value(id).outputDir;
        const QString hostJob = m_jobs.value(id).hostJob;
        const QJsonObject outputs = answer->value("outputs").toObject();
        // The files, in order, then each is downloaded one after the other.
        struct Pending {
            QJsonObject outputs;
            QJsonObject used;
            QJsonObject stats; // what the host measured of the job (`seconds`, spec 7.2)
            QList<Download> files;
            QJsonObject placed; // outputs with the paths
            int next = 0;
        };
        auto pending = std::make_shared<Pending>();
        pending->outputs = outputs;
        pending->used = answer->value("used").toObject();
        pending->stats = answer->value("stats").toObject();
        pending->placed = outputs;
        // A stage file the host kept (keep_outputs): not downloaded, named as kept there (engine/remote_data.h).
        const auto keptOf = [this](const QJsonObject &file) {
            return QJsonObject{{"remote", QJsonObject{{"instance", m_instance.name}, {"blob", file.value("blob").toString()}, {"size", file.value("size")}}},
                               {"format", file.value("format")}};
        };
        static const QRegularExpression hex(QStringLiteral("^[0-9a-f]{64}$"));
        const auto isKept = [](const QJsonValue &value) { return hex.match(value.toObject().value("blob").toString()).hasMatch(); };
        for (auto it = pending->placed.begin(); it != pending->placed.end(); ++it) {
            if (isKept(it.value())) {
                it.value() = keptOf(it.value().toObject());
            } else if (it.value().isArray()) {
                QJsonArray list = it.value().toArray();
                for (qsizetype k = 0; k < list.size(); ++k)
                    if (isKept(list.at(k)))
                        list.replace(k, keptOf(list.at(k).toObject()));
                it.value() = list;
            }
        }
        const auto isFile = [isKept](const QJsonValue &value) { return value.isObject() && value.toObject().contains("file") && !isKept(value); };
        for (auto it = outputs.begin(); it != outputs.end(); ++it) {
            if (isFile(it.value())) {
                const QJsonObject file = it.value().toObject();
                pending->files.append({it.key(), file.value("file").toInt(), file.value("format").toString(),
                                       qint64(file.value("size").toDouble(-1)), {it.key()}});
            } else if (it.value().isArray()) {
                const QJsonArray list = it.value().toArray();
                for (qsizetype k = 0; k < list.size(); ++k)
                    if (isFile(list.at(k))) {
                        const QJsonObject file = list.at(k).toObject();
                        pending->files.append({QStringLiteral("%1-%2").arg(it.key()).arg(k + 1), file.value("file").toInt(),
                                               file.value("format").toString(), qint64(file.value("size").toDouble(-1)),
                                               {it.key(), QString::number(k)}});
                    }
            }
        }
        auto step = std::make_shared<std::function<void()>>();
        QPointer<RemoteHelperProvider> self(this);
        std::weak_ptr<std::function<void()>> again = step; // not owned by itself
        *step = [self, id, hostJob, outputDir, pending, again] {
            if (!self)
                return;
            if (pending->next >= pending->files.size()) {
                if (!self->m_jobs.contains(id))
                    return;
                self->m_jobs[id].result = JobResult{pending->placed, pending->used, pending->stats};
                JobStatus done;
                done.state = QStringLiteral("done");
                done.progress = 1;
                return self->change(id, done);
            }
            const Download &download = pending->files.at(pending->next);
            if (download.size < 0 || download.size > kMaxDownloadBytes)
                return self->fail(id, makeError(QStringLiteral("node_failed"),
                                                QStringLiteral("%2 gave no usable size for %1.").arg(download.name, self->m_options.where)));
            if (self->tunnelDown())
                return self->fail(id, self->unreachable(QString()));
            if (!self->keyVerified()) // older than a minute: looked at again before more of the key goes out
                return self->withKeyCheck([keep = again.lock()] { if (keep) (*keep)(); }, [self, id](const Error &error) { self->fail(id, error); });
            QNetworkReply *reply = self->request(QStringLiteral("GET"),
                                                 QStringLiteral("/fugue/v1/result/%1/%2").arg(QString::fromLatin1(QUrl::toPercentEncoding(hostJob))).arg(download.file), {});
            const std::shared_ptr<std::function<void()>> next = again.lock();
            // A host that sends more than it said is cut off, so a body is never taken whole into memory.
            connect(reply, &QNetworkReply::downloadProgress, reply, [reply, limit = download.size](qint64 received, qint64) {
                if (received > limit)
                    reply->abort();
            });
            connect(reply, &QNetworkReply::finished, self.data(), [self, id, outputDir, pending, next, reply, download] {
                if (!self)
                    return;
                const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                const QByteArray bytes = reply->readAll();
                const QString failed = status == 401 || status == 403 ? QStringLiteral("the key was refused")
                                       : status == 0                  ? reply->errorString()
                                       : remote::isRedirect(status)   ? QStringLiteral("HTTP %1 (redirects are not followed)").arg(status)
                                       : status >= 400                ? QStringLiteral("HTTP %1").arg(status)
                                       : download.size >= 0 && bytes.size() != download.size
                                           ? QStringLiteral("the file came short (%1 of %2 bytes)").arg(bytes.size()).arg(download.size)
                                           : QString();
                reply->deleteLater();
                if (!failed.isEmpty())
                    return self->fail(id, status == 0 || status == 401 || status == 403
                                              ? self->unreachable(QStringLiteral("cannot fetch %1: %2.").arg(download.name, failed))
                                              : makeError(QStringLiteral("node_failed"),
                                                          QStringLiteral("Cannot fetch %1 from %2: %3.").arg(download.name, self->m_options.where, failed)));
                const QString path = QDir(outputDir).filePath(QStringLiteral("%1-%2.%3").arg(safeName(download.name)).arg(download.file).arg(extensionOf(download.format)));
                QFile file(path);
                if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.flush())
                    return self->fail(id, makeError(QStringLiteral("node_failed"), QStringLiteral("Cannot write %1.").arg(path)));
                file.close();
                const QJsonObject placed{{"path", path}, {"format", download.format}};
                if (download.where.size() == 1) {
                    pending->placed.insert(download.where.first(), placed);
                } else {
                    QJsonArray list = pending->placed.value(download.where.first()).toArray();
                    list.replace(download.where.last().toInt(), placed);
                    pending->placed.insert(download.where.first(), list);
                }
                ++pending->next;
                (*next)();
            });
        };
        (*step)();
    });
}

void RemoteHelperProvider::keepBlobs(const QStringList &blobs, Reply<QStringList> reply) {
    post(QStringLiteral("blob_keep"), QJsonObject{{"blobs", QJsonArray::fromStringList(blobs)}}, [blobs, reply](const Result<QJsonObject> &answer) {
        if (!answer) {
            if (answer.error().code == QLatin1String("not_found")) // a helper without blob_keep keeps none
                return reply(Result<QStringList>(blobs));
            return reply(Result<QStringList>(answer.errors()));
        }
        QStringList missing;
        for (const QJsonValue &blob : answer->value("missing").toArray())
            missing.append(blob.toString());
        for (const QString &blob : blobs) // what the host did not name as had is missing too
            if (!answer->value("have").toArray().contains(blob) && !missing.contains(blob))
                missing.append(blob);
        reply(Result<QStringList>(missing));
    });
}

void RemoteHelperProvider::downloadBlob(const QString &blob, qint64 size, const QString &path, Reply<QString> reply) {
    if (tunnelDown())
        return later(std::move(reply), Result<QString>(unreachable(QString())));
    static const QRegularExpression hex(QStringLiteral("^[0-9a-f]{64}$"));
    if (!hex.match(blob).hasMatch() || size < 0 || size > kMaxDownloadBytes)
        return later(std::move(reply), Result<QString>(makeError(QStringLiteral("node_failed"), QStringLiteral("%1 named a kept file that cannot be fetched.").arg(m_options.where))));
    if (!keyVerified())
        return withKeyCheck([this, blob, size, path, reply] { downloadBlob(blob, size, path, reply); },
                            [reply](const Error &error) { reply(Result<QString>(error)); });
    auto file = std::make_shared<QFile>(path);
    if (!file->open(QIODevice::WriteOnly | QIODevice::Truncate))
        return later(std::move(reply), Result<QString>(makeError(QStringLiteral("node_failed"), QStringLiteral("Cannot write %1.").arg(path))));
    // Streamed to the file as it comes, never whole in memory; a host that sends more than the size is cut off.
    QNetworkReply *got = request(QStringLiteral("GET"), QStringLiteral("/fugue/v1/blob/%1").arg(blob), {});
    auto written = std::make_shared<qint64>(0);
    auto failedWrite = std::make_shared<bool>(false);
    connect(got, &QNetworkReply::readyRead, got, [got, file, written, failedWrite, size] {
        const QByteArray bytes = got->readAll();
        *written += bytes.size();
        if (*written > size || file->write(bytes) != bytes.size()) {
            *failedWrite = true;
            got->abort();
        }
    });
    connect(got, &QNetworkReply::finished, this, [this, got, file, written, failedWrite, size, path, blob, reply] {
        const int status = got->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status == 200 && !*failedWrite)
            file->write(got->readAll());
        got->deleteLater();
        const bool flushed = file->flush();
        file->close();
        const QString failed = status == 401 || status == 403 ? QStringLiteral("the key was refused")
                               : status == 404                ? QStringLiteral("it no longer has it")
                               : status == 0                  ? got->errorString()
                               : status != 200                ? QStringLiteral("HTTP %1").arg(status)
                               : *failedWrite || !flushed     ? QStringLiteral("it sent more than %1 bytes, or %2 cannot be written").arg(size).arg(path)
                               : QFileInfo(path).size() != size ? QStringLiteral("the file came short (%1 of %2 bytes)").arg(QFileInfo(path).size()).arg(size)
                                                                : QString();
        if (!failed.isEmpty()) {
            QFile::remove(path);
            if (status == 0) // no answer at all (a session that ended under the request, a host gone): unreachable, as for every other request (parse)
                return reply(Result<QString>(unreachable(QStringLiteral("cannot reach it: %1.").arg(failed))));
            return reply(Result<QString>(makeError(status == 404 ? QStringLiteral("blob_missing") : QStringLiteral("node_failed"),
                                                   QStringLiteral("Cannot fetch the kept file %1 from %2: %3.").arg(blob.left(12), m_options.where, failed))));
        }
        reply(Result<QString>(path));
    });
}

void RemoteHelperProvider::post(const QString &op, const QJsonObject &body, Answer answer, bool mayStart) {
    postSent(op, body, [answer = std::move(answer)](const Result<QJsonObject> &result, quint64) { answer(result); }, mayStart);
}

void RemoteHelperProvider::postSent(const QString &op, const QJsonObject &body, SentAnswer answer, bool mayStart) {
    const Reply<QJsonObject> unsent = [answer](const Result<QJsonObject> &result) { answer(result, 0); };
    if (tunneled()) {
        const bool starts = mayStart || op == QLatin1String("models") || op == QLatin1String("fetch");
        if (!tunnelDown())
            return sendPost(op, body, std::move(answer));
        if (!starts)
            return later(unsent, Result<QJsonObject>(unreachable(QStringLiteral("the ssh session ended (it starts again on the next job)."))));
        QPointer<RemoteHelperProvider> self(this);
        return m_options.ssh->acquire(this, [self, op, body, answer, unsent](const SshTunnel &tunnel, const Error &error) {
            if (!self)
                return;
            if (!error.code.isEmpty())
                return unsent(Result<QJsonObject>(error));
            self->m_tunnel = tunnel;
            self->m_tunnelLost = false;
            self->sendPost(op, body, answer);
        });
    }
    if (!launched())
        return sendPost(op, body, std::move(answer));
    if (!mayStart && !m_up)
        return later(unsent, Result<QJsonObject>(unreachable(QStringLiteral("it is not running (it stopped, and starts again on the next job)."))));
    if (mayStart)
        touch();
    if (m_up)
        return sendPost(op, body, std::move(answer));
    whenUp([this, op, body, answer = std::move(answer), unsent](const QString &why) {
        if (!why.isEmpty())
            return unsent(Result<QJsonObject>(unreachable(why)));
        sendPost(op, body, answer);
    });
}

void RemoteHelperProvider::whenUp(Ready ready) {
    m_waiters.append(std::move(ready));
    if (m_starting)
        return;
    m_starting = true;
    // A free loopback port: bind one, read it, let go. Another process could take it in between;
    // the module then fails to start, and the next request tries a new one.
    QTcpServer finder;
    if (!finder.listen(QHostAddress::LocalHost, 0))
        return startDone(QStringLiteral("no free port on this computer: %1.").arg(finder.errorString()));
    const QString port = QString::number(finder.serverPort());
    finder.close();
    m_runAddress = QString(m_options.addressTemplate).replace(QStringLiteral("{port}"), port);
    QStringList arguments;
    for (const QString &argument : std::as_const(m_options.arguments))
        arguments.append(QString(argument).replace(QStringLiteral("{port}"), port));
    m_log.clear();
    m_process = new QProcess(this);
    QProcess *process = m_process;
    process->setProcessChannelMode(QProcess::MergedChannels);
    if (!m_options.workingDirectory.isEmpty())
        process->setWorkingDirectory(m_options.workingDirectory);
    connect(process, &QProcess::readyRead, this, [this, process] {
        for (const QByteArray &line : process->readAll().split('\n')) {
            const QString text = QString::fromUtf8(line).trimmed();
            if (!text.isEmpty() && process == m_process)
                m_log.append(text.left(500));
        }
        while (m_log.size() > 20)
            m_log.removeFirst();
    });
    connect(process, &QProcess::finished, this, [this, process] {
        if (process != m_process)
            return;
        m_process = nullptr;
        m_up = false;
        process->deleteLater();
        if (m_starting)
            startDone(QStringLiteral("it exited before it answered."));
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (process == m_process && error == QProcess::FailedToStart) {
            const QString why = QStringLiteral("it could not be started: %1.").arg(process->errorString());
            m_process = nullptr;
            process->deleteLater();
            startDone(why);
        }
    });
    process->start(m_options.program, arguments);
    m_startLimit.start(m_options.startTimeoutMs);
    QTimer::singleShot(0, this, &RemoteHelperProvider::probe);
}

void RemoteHelperProvider::probe() {
    if (!m_starting || !m_process)
        return;
    QProcess *process = m_process;
    sendPost(QStringLiteral("describe"), {}, [this, process](const Result<QJsonObject> &answer, quint64) {
        if (!m_starting || process != m_process)
            return;
        // Anything the server says, even an error, means it is listening.
        if (answer || answer.error().code != QLatin1String("provider_unreachable"))
            return startDone({});
        QTimer::singleShot(100, this, &RemoteHelperProvider::probe);
    });
}

void RemoteHelperProvider::startDone(const QString &why) {
    m_starting = false;
    m_startLimit.stop();
    m_up = why.isEmpty();
    QString reason = why;
    if (!why.isEmpty()) {
        if (!m_log.isEmpty())
            reason += QStringLiteral(" Its log ends:\n") + m_log.join(QLatin1Char('\n'));
        stopServer();
    }
    const QList<Ready> waiters = std::exchange(m_waiters, {});
    for (const Ready &ready : waiters)
        ready(reason);
}

void RemoteHelperProvider::sessionEnded(const QString &why) {
    m_tunnel = {};
    m_tunnelLost = true;
    m_described = false; // the next session's helper is another process: its operations and chunk size are asked again
    // A cold job (submitCold) that only waits for its session has nothing on the ended one: a late `ended` of the generation before
    // must not fail it.
    QSet<QString> waiting;
    for (auto it = m_jobs.cbegin(); it != m_jobs.cend(); ++it)
        if (it->hostJob.isEmpty() && it->generation == 0 && !m_uploads.contains(it.key()) && !m_linked.contains(it.key()) &&
            (it.key().startsWith(QLatin1String("start-")) || it->restarted))
            waiting.insert(it.key());
    for (const std::shared_ptr<Upload> &upload : std::as_const(m_uploads)) {
        upload->cancelled->store(true);
        if (upload->inFlight)
            upload->inFlight->abort();
    }
    m_uploads.clear();
    m_linked.clear();
    const Error error = makeError(QStringLiteral("provider_unreachable"),
                                  QStringLiteral("The ssh session to %1 ended%2").arg(m_instance.name, why.isEmpty() ? QStringLiteral(" (it was idle).") : QStringLiteral(": ") + why),
                                  QStringLiteral("The next job starts it again. Check that `ssh %1` works in a terminal.").arg(m_options.ssh->host().destination));
    for (const QString &id : m_jobs.keys()) {
        if (waiting.contains(id))
            continue;
        if (!m_jobs.value(id).status.isTerminal())
            fail(id, error);
        m_jobs[id].hostJob.clear(); // an id of the ended helper: it means nothing now, and the next helper's "1" is another job
    }
}

void RemoteHelperProvider::touch() {
    if (tunneled())
        return m_options.ssh->touch();
    if (launched() && m_options.idleMs > 0 && m_process)
        m_idle.start(m_options.idleMs);
}

QProcess *RemoteHelperProvider::stopServer() {
    m_idle.stop();
    if (!m_process)
        return nullptr;
    // Let go of it now, so a job submitted meanwhile starts a new one.
    QProcess *process = std::exchange(m_process, nullptr);
    const bool wasUp = std::exchange(m_up, false);
    const QString where = m_runAddress;
    process->disconnect(this);
    if (process->state() == QProcess::NotRunning) {
        process->deleteLater();
        return nullptr;
    }
    connect(process, &QProcess::finished, process, &QObject::deleteLater);
    if (wasUp) { // asked politely first (8.8); a server that does not know the operation is ended below
        QNetworkRequest shutdown(QUrl(where + QStringLiteral("/fugue/v1/shutdown")));
        shutdown.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        // The address is the loopback port Fugue chose; the key still goes only where the rule allows.
        if (!m_instance.key.isEmpty() && remote::keyMayGoInClearWithoutLookup(QUrl(where)).value_or(false))
            shutdown.setRawHeader("Authorization", "Bearer " + m_instance.key.toUtf8());
        shutdown.setHeader(QNetworkRequest::ContentTypeHeader, QByteArrayLiteral("application/json"));
        QNetworkReply *sent = m_network.post(shutdown, QByteArrayLiteral("{}"));
        connect(sent, &QNetworkReply::finished, sent, &QObject::deleteLater);
    }
    QTimer::singleShot(1000, process, [process] { process->terminate(); });
    QTimer::singleShot(5000, process, [process] { process->kill(); });
    return process;
}

void RemoteHelperProvider::shutdown(Reply<Nothing> reply) {
    // Returns once the process is gone, so its memory is back when the caller measures again (9.3).
    // The shutdown request goes out and the process is ended after a second (stopServer), both
    // from the event loop, so it is spun here until the process is over.
    if (QProcess *process = stopServer(); process && process->state() != QProcess::NotRunning) {
        QEventLoop wait;
        connect(process, &QProcess::finished, &wait, &QEventLoop::quit);
        QTimer::singleShot(7000, &wait, &QEventLoop::quit);
        wait.exec();
    }
    later(std::move(reply), Result<Nothing>(Nothing{}));
}

} // namespace fugue
