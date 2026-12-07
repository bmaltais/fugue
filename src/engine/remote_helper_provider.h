#pragma once

// The fugue-helper provider on a paired host (spec 8.8 `http` transport, 8.10): the same stage
// capabilities as HelperProvider, served by a helper running on another machine, e.g. the DGX
// Spark. Every operation is `POST <address>/fugue/v1/<op>` with JSON in and out and
// `Authorization: Bearer <key>`.
//
// - The host does not share this machine's filesystem (describe says shares_filesystem false):
//   the files of a job's `inputs` ({"path": p}: stage files and images) go as
//   {"data": base64, "format"}, per job; its models are handles ({"name","sha256","size"}) the
//   host resolves in its own folders (the stage nodes make them, nodes/components.cpp).
// - Large files go first by the host's chunked upload (`upload_begin`, `upload_chunk`, `upload_end`,
//   helper/README.md) when its describe lists "upload": each file over 8 MB (and more, largest first,
//   while the rest would be over 48 MB inline) is hashed on a worker thread, sent in chunks of at most
//   16 MB (resumed from the host's count after a failed chunk), and named in the job by
//   {"blob": sha256, "format"}. The host keeps blobs by content, so the same file is sent once. Such a
//   submit answers at once with a job id of this provider ("upload-N"); the job is "running" with stage
//   "uploading" and a message ("Sending 245 MB to gx10…") until the host has it, and cancel stops the
//   upload (and sends upload_cancel). A host without "upload" gets everything inline, as before.
// - Linked jobs (spec 8.7): a job whose inputs are {"job": <id of this provider>, "output"} (engine/remote_data.h jobFileOf) reads the output of
//   a job that is queued or running on the host. It gets an id of its own at once ("link-N", status queued, stage "waiting") and goes to the
//   host, with the host's ids in place, as soon as every job it reads has been sent (after its upload, if any), so the host's FIFO order
//   is the order of the run. A job it reads that fails or is cancelled before reaching the host ends it too. A host whose describe does not
//   list `job_refs` refuses it (the scheduler never sends one there).
// - A job with JobRequest::keepOutputs, on a host whose describe lists "blob", is sent with "keep_outputs": its stage files stay there
//   and the result names each as {"remote": {"instance", "blob", "size"}, "format"}, not downloaded (engine/remote_data.h).
//   keepBlobs and downloadBlob are the scheduler's way to check them and to take one here after all.
// - There is no stream: status is polled, and statusChanged is emitted as it changes. The result's
//   files are downloaded with `GET <address>/fugue/v1/result/<job>/<i>` into the job's outputDir,
//   so the JobResult has {"path", "format"} entries exactly as the local helper's.
// - The helper is started by whoever runs the host, never by Fugue: nothing here starts or stops
//   a process, and shutdown is never sent.
// - Errors: out_of_memory, cancelled and model_missing keep their codes; an unreachable host or a
//   rejected key is provider_unreachable; anything else is node_failed.

#include <QDeadlineTimer>
#include <QHash>
#include <QPointer>
#include <QNetworkAccessManager>
#include <QProcess>
#include <QStringList>
#include <QTimer>

#include <atomic>
#include <functional>
#include <memory>

#include "engine/providers.h"
#include "engine/remote_request.h"
#include "engine/ssh_session.h"

class QNetworkReply;

namespace fugue {

// What makes this the provider of an http module (spec 8.8) rather than the helper of a paired
// host. The defaults are the paired helper's.
struct RemoteProviderOptions {
    QString where = QStringLiteral("the paired host"); // in messages
    QString filesTitle = QStringLiteral("Model files on the paired host");
    QString defaultEngine = QStringLiteral("sdcpp");
    // What describe offers when its reply names no capabilities at all.
    QStringList defaultCapabilities;

    // A module Fugue starts: the program and its arguments ({port} in them and in
    // `addressTemplate` is a free loopback port), started by the first describe or submit, asked
    // to shut down and ended after `idleMs` without a job (0: never), and given `startTimeoutMs`
    // to answer describe. Used only when the instance has no address of its own.
    QString program;
    QStringList arguments;
    QString workingDirectory;
    QString addressTemplate;
    int idleMs = 0;
    int startTimeoutMs = 30000;

    // An `ssh` instance (engine/ssh_session.h): the helper runs on the host and its HTTP server is reached through the session's local Unix
    // socket (`unix+http`), with the session's own key. The session is shared by every provider of that host; describe, submit, models
    // and fetch start it, and a job belongs to the generation it began in: when that ends its jobs fail as provider_unreachable.
    std::shared_ptr<SshSession> ssh;
};

class RemoteHelperProvider : public Provider {
    Q_OBJECT

public:
    explicit RemoteHelperProvider(const ProviderInstance &instance, int pollMs = 500, QObject *parent = nullptr);
    RemoteHelperProvider(const ProviderInstance &instance, RemoteProviderOptions options, int pollMs = 500,
                         QObject *parent = nullptr);
    ~RemoteHelperProvider() override;

    void describe(Reply<Description> reply) override;
    void submit(const JobRequest &request, Reply<QString> reply) override;
    void status(const QString &job, Reply<JobStatus> reply) override;
    void cancel(const QString &job, Reply<QString> reply) override;
    void result(const QString &job, Reply<JobResult> reply) override;
    // The models under the host's --models roots (`POST /fugue/v1/models`, 8.7), as the host answered. `hash`: ask it to hash, in
    // the background, up to a few files that have no hash yet, `names` first. A host without the operation is the error
    // `not_found`. Read-only on the host.
    void listModels(bool hash, const QStringList &names, Reply<QJsonObject> reply);
    // `POST /fugue/v1/fetch`, `fetch_status` and `fetch_cancel` (8.7): the host downloads a model by source into its --cache. The answers are
    // the host's own, {"name","state","received","size","error"?}; a host without the operation, or with no --cache, is an error
    // (`not_found` for an old helper, `fetch_disabled`).
    // Virtual so a RunPod pod counts a fetch that is going as activity (its idle stop must not end a long download).
    virtual void fetchModel(const QJsonObject &body, Reply<QJsonObject> reply);
    virtual void fetchStatus(const QString &name, Reply<QJsonObject> reply);
    void fetchCancel(const QString &name, Reply<QJsonObject> reply);
    // A model of this computer sent into the host's cache (#756, helper/README.md "Models"): `upload_begin` with "kind": "model" and the
    // name ("<folder>/<file>"), the chunks (resumed from the host's count after a failed one, as a job's upload is), `upload_end`; the host
    // checks the size and the sha256 (hex, hashed by the caller) and lists the file. `progress` hears the bytes the host has. The reply is
    // Nothing, or the error (`upload_failed`, `cancelled`, `provider_unreachable`). Returns what stops it: it asks the host to drop the part
    // (the reply is then `cancelled`). A RunPod pod counts each chunk as activity (transferring()).
    std::function<void()> uploadModel(const QString &path, const QString &name, const QString &sha256, qint64 size,
                                      const std::function<void(qint64 sent)> &progress, Reply<Nothing> reply);
    // The host's describe lists "upload_model" (after a describe).
    bool takesModelUploads() const { return m_operations.contains(QLatin1String("upload_model")); }
    // Kept results (#735, engine/remote_data.h): `blob_keep` (which the host no longer has; the rest leased again) and
    // `GET blob/<sha>`, streamed into `path`. A helper without them has none.
    void keepBlobs(const QStringList &blobs, Reply<QStringList> reply) override;
    void downloadBlob(const QString &blob, qint64 size, const QString &path, Reply<QString> reply) override;
    // Inputs at least this large go by upload when the host has it (8 MB); tests may lower it.
    void setUploadThreshold(qint64 bytes) { m_uploadThreshold = bytes; }
    // Tests: the status poll period (0: the one each provider was made with, 500 ms for a paired helper) and the wait before a failed
    // chunk is resumed (0: 1 s), for every provider of the process. A test shortens them in initTestCase.
    static void setTimingForTest(int pollMs, int retryMs);

protected:
    // Each chunk of an upload as it goes (a RunPod pod counts it as activity).
    virtual void transferring() {}

public:
    // Only for a provider Fugue started: asks it to shut down and ends it; returns once it is gone.
    void shutdown(Reply<Nothing> reply) override;

private:
    struct Job {
        QString hostJob;        // the host's id; empty while the job's files are still being uploaded
        QString outputDir;
        JobStatus status;
        JobResult result;
        bool polling = false;   // a status request is out, or the result is being fetched
        int failures = 0;       // polls in a row that did not reach the host
        quint64 previewSeq = 0;  // the host's count of sampling frames it holds (status "preview_seq"; 0: it has none, or is older)
        quint64 previewSeen = 0; // the count of the frame last fetched
        bool previewBusy = false; // a frame is being fetched
        QString note;            // a line shown while the job has made no progress yet ("Reloading models..."), until its first step
        quint64 generation = 0; // an ssh host: the session generation the host's id belongs to (the helper numbers jobs from 1 in each process)
        bool restarted = false; // sent once more after its helper refused it to restart (helper_restarting): a second refusal fails it
    };

    using Answer = std::function<void(const Result<QJsonObject> &)>;
    // The answer, and the ssh session generation the request went to (0: none, or not an ssh host). Read as it is sent: the answer may come
    // after that session ended and another began.
    using SentAnswer = std::function<void(const Result<QJsonObject> &, quint64 generation)>;

    // A file of a job that goes by upload, and the upload of a job's files before its submit.
    struct UploadFile {
        QString path;
        qint64 size = 0;
        QString sha;
    };
    struct Upload {
        JobRequest request;
        QList<UploadFile> files;
        int next = 0;          // the file being sent
        qint64 total = 0;      // bytes of all the files
        qint64 done = 0;       // of the files already on the host
        qint64 offset = 0;     // of the file being sent
        int retries = 0;       // failed chunks in a row
        int hashWaits = 0;     // begins the host answered "hashing" to, in a row
        std::shared_ptr<std::atomic<bool>> cancelled = std::make_shared<std::atomic<bool>>(false);
        QPointer<QNetworkReply> inFlight;
    };

    // What the host's describe says of its operations (upload, and its largest chunk).
    void learn(const QJsonObject &described);
    // What the job's files are on the host: {"path"} values become {"data"} inline, or {"blob"} for an uploaded one.
    void submitNow(const JobRequest &request, const QHash<QString, QString> &blobs, SentAnswer answer);
    // `linkedId`: the id of a linked job that has one already (submitLinked), else the job gets the host's.
    void submitAs(const QString &linkedId, const JobRequest &request, Reply<QString> reply);
    void submitInline(const JobRequest &request, Reply<QString> reply, const QString &linkedId = {});
    void startUpload(const JobRequest &request, const QList<UploadFile> &files, Reply<QString> reply, const QString &linkedId = {});
    void submitLinked(const JobRequest &request, const QStringList &reads, Reply<QString> reply);
    void resolveLinked();
    void resolveLinkedLater();
    void uploadNext(const QString &id);
    void beginFile(const QString &id);
    void sendChunk(const QString &id);
    void resumeFile(const QString &id, const Error &why);
    void endFile(const QString &id);
    void uploadProgress(const QString &id);
    void uploadFailed(const QString &id, const Error &error);
    struct ModelSend;
    bool uploadLive(const QString &id) const; // an upload of this provider that is going on under that host id
    void cancelUpload(const QString &id, std::function<bool()> wanted, std::function<void()> done, int tries = 1);
    void modelBegin(const std::shared_ptr<ModelSend> &send);
    void modelChunk(const std::shared_ptr<ModelSend> &send);
    void modelResume(const std::shared_ptr<ModelSend> &send);
    void modelEnd(const std::shared_ptr<ModelSend> &send);

    // `mayStart`: describe and submit start a module that is not running; the other operations
    // belong to a job of the running one, which has died if it is not (its jobs then fail).
    void post(const QString &op, const QJsonObject &body, Answer answer, bool mayStart = false);
    void postSent(const QString &op, const QJsonObject &body, SentAnswer answer, bool mayStart = false);
    void sendPost(const QString &op, const QJsonObject &body, SentAnswer answer);
    QString address() const;
    // The key goes in clear only to the own network, by the addresses the host name resolves to (remote::checkKeyMayGoInClear);
    // checked once per address, before the first keyed request. `go` runs when it may, else `refuse` with the error.
    void withKeyCheck(std::function<void()> go, std::function<void(const Error &)> refuse);
    bool keyVerified() const; // no lookup is left to do
    Error clearKeyRefused() const;
    bool launched() const { return !m_options.program.isEmpty() && m_instance.address.isEmpty(); }
    bool tunneled() const { return m_options.ssh != nullptr; }
    // An ssh host whose session (the generation this provider uses) has ended: a request would go nowhere.
    // A provider that has not asked yet joins the generation that is up.
    bool tunnelDown() {
        if (!tunneled())
            return false;
        if (!m_tunnel.valid() && !m_tunnelLost)
            if (const std::optional<SshTunnel> current = m_options.ssh->current())
                m_tunnel = *current;
        return !(m_tunnel.valid() && m_options.ssh->isCurrent(m_tunnel.generation));
    }
    // The session ended under this provider's jobs (or it was stopped): they fail, and the next describe or submit starts it again.
    void sessionEnded(const QString &why);
    using Ready = std::function<void(const QString &why)>;
    void whenUp(Ready ready);
    void probe();
    void startDone(const QString &why);
    void touch();
    // Ends the process: shutdown asked, terminated, killed after the grace period. Returns it
    // while it still runs.
    QProcess *stopServer();
    QNetworkReply *request(const QString &method, const QString &path, const QByteArray &body,
                           const QByteArray &contentType = QByteArrayLiteral("application/json"));
    Error unreachable(const QString &why) const;
    // The reply as JSON, or why it is not.
    Result<QJsonObject> parse(QNetworkReply *reply) const;
    void poll();
    void fetch(const QString &job);
    void change(const QString &job, const JobStatus &status);
    void submitCold(const JobRequest &request, Reply<QString> reply);
    void joinSession(const QString &id, const JobRequest &request);
    // A helper that ends itself to load the ONNX CUDA add-on refused a job (helper_restarting): it waits for the next helper and goes once more.
    QString restartJob(const JobRequest &request, quint64 generation);
    bool restartsFor(const QString &id, const JobRequest &request, const Error &error, quint64 generation);
    void whenRestarted(const QString &id, const JobRequest &request, const QDeadlineTimer &deadline);
    void fail(const QString &job, const Error &error);
    // Fetches the newest sampling frame of a running job (GET /fugue/v1/preview/<job>) when the host says there is one not seen yet.
    void fetchPreview(const QString &id);

    ProviderInstance m_instance;
    RemoteProviderOptions m_options;
    QNetworkAccessManager m_network;
    QTimer m_poll;
    QHash<QString, Job> m_jobs; // by this provider's job id: the host's, or "upload-N" for a job whose files went by upload
    // A job that reads the output of jobs not yet on the host, until they are (submitLinked): its request, and the ids of those jobs.
    struct Linked {
        JobRequest request;
        QStringList reads;
    };
    QHash<QString, Linked> m_linked;
    int m_linkCount = 0;
    bool m_linkedPending = false;
    QHash<QString, std::shared_ptr<Upload>> m_uploads;
    QList<std::weak_ptr<ModelSend>> m_modelSends;
    int m_uploadCount = 0;
    qint64 m_uploadThreshold = qint64(8) << 20;
    QStringList m_operations;   // the host's describe "operations", once it answered
    bool m_described = false;
    qint64 m_chunkMost = qint64(16) << 20;

    // The module's process, while Fugue runs one (launched()).
    QProcess *m_process = nullptr;
    bool m_up = false;       // it answered describe
    bool m_starting = false;
    SshTunnel m_tunnel;      // the session generation this provider uses (tunneled())
    bool m_tunnelLost = false; // its generation ended: only describe, submit, models and fetch start another
    remote::ClearKeyGate m_gate; // the host passed the own-network check (remote_request.h)
    QString m_runAddress;    // addressTemplate with its port
    QList<Ready> m_waiters;  // operations that wait for it to be up
    QStringList m_log;       // its last output lines
    QTimer m_idle;
    QTimer m_startLimit;
};

} // namespace fugue
