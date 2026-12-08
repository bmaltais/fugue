#pragma once

// The kernel provider interface (spec 8.11). It has exactly the operations of the provider
// protocol (8.8): describe, submit, status (polled, or streamed by statusChanged), cancel,
// result and shutdown, with the same data in and out. The engine only ever talks to this
// interface; the omarchy adapter and the fake provider implement it.
//
// Every operation is asynchronous: its reply arrives later from the event loop, never inside
// the call, so the scheduler can drive many providers from one thread.

#include <QByteArray>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QString>

#include <functional>
#include <optional>

#include "engine/error.h"
#include "engine/price.h"
#include "engine/result.h"

namespace fugue {

template <typename T> using Reply = std::function<void(const Result<T> &)>;

// The value of an operation that returns nothing (shutdown).
struct Nothing {};

// Whether a model can take a job now (8.8). A module's own word for it is read with
// parseModelStatus: anything that is not ready or loading is unavailable.
enum class ModelStatus { Ready, Loading, Unavailable };
// "ready", "loading", "unavailable". Not a free toString(): QtTest takes one found by
// argument lookup for its own char *toString() and fails to compile QCOMPARE.
QString modelStatusName(ModelStatus status);
ModelStatus parseModelStatus(const QString &text);

// One model a provider can serve for a capability. Status, properties, limits and defaults are
// per model, not per capability as 8.8's table reads, because one omarchy instance can run
// several image servers at once with different defaults and edit support.
struct OfferedModel {
    // A resource handle (2.5); served-by-name models have no hash. Empty for a provider that
    // takes its model files in the job (the helper's stage capabilities, 8.10): it is chosen for
    // "any ready model", and a model picker does not list it.
    QJsonObject handle;
    QString title;          // the name people know it by ("FLUX.2 Klein 4B"); display only, not in the handle
    ModelStatus status = ModelStatus::Unavailable;
    QString reason;         // why it is not ready, one sentence
    QString hint;           // how to make it ready, for the 8.5 error
    QJsonObject properties; // for routing (8.1): e.g. {"edit": true, "input": ["text"]}
    QJsonObject limits;     // min_width, max_width, min_height, max_height, ...
    QJsonObject defaults;   // steps, guidance, width, height
    // What the service charges for it (engine/price.h, #403). None: not known, which is never free. A price that was given and
    // refused (parsePrice) leaves it empty and says why in `priceRefused`, one sentence for the person.
    std::optional<Price> price;
    QString priceRefused;
};

struct CapabilityOffer {
    QString capability; // an open id such as image.generate (8.1)
    QList<OfferedModel> models;

    // Ready when any model is, else loading when any is, else unavailable.
    ModelStatus status() const;
};

// The reply of describe (8.8).
struct Description {
    int protocol = 1;
    QString engine; // stable id of the inference engine, used in cache keys (8.11)
    QList<CapabilityOffer> capabilities;
    // False for a provider on another machine (a paired helper, 8.10): it cannot read this
    // machine's files, so media go to it as data and models as handles it resolves itself.
    bool sharesFilesystem = true;
    // The memory the provider's machine has free, when it says (8.10).
    std::optional<qint64> freeMemoryBytes;
    // A helper's GPU (describe's `gpu_memory`, #602): its memory and what is free there for a run (free now, and what the
    // helper's own loaded models take, which it gives up), when it says.
    std::optional<qint64> gpuTotalBytes;
    std::optional<qint64> gpuFreeBytes;
    // A paired helper's own build (spec 8.7): the version, and the commits of the engine fork and of ggml it was built from ("local" for an
    // engine clone). Empty for a helper older than this handshake, and for any other provider.
    QString helperVersion;
    QString engineFork;
    QString engineGgml;
    QString engineCutlass; // null off CUDA
    QString engineBackend;
    // Whether ONNX Runtime's CUDA provider is the helper's own (build's `onnxruntime_cuda`, #1059). Unset: a helper older than the CUDA
    // tarball that carries it, whose ONNX nodes run on the processor unless a separate add-on was installed.
    std::optional<bool> onnxRuntimeCuda;
    QString gpu;           // the GPU the helper reports (describe's `gpu`), for the Settings check
    bool pod = false;      // a RunPod pod: the engine id names its GPU type, not its random host name
    bool jobRefs = false;  // takes inputs that name another job's output ({"job", "output"})

    // The helper reports the engine build this Fugue was made for: the commits match (an engine clone, "local", never does).
    bool buildMatches() const;
    // Why linked jobs are off for this helper, as a sentence for the person, or empty when they may be used. A provider that is no
    // helper (no build, no job refs) is not asked.
    QString linkedJobsOffReason(const QString &name) const;

    const CapabilityOffer *offer(const QString &capability) const;
};

// The reply of describe (8.8) as the kernel's Description. `capabilities` is a list of ids (one
// ready, anonymous model each: a provider that takes its model files in the job, shown as
// `filesTitle`), or an object by id: {"status", "reason", "hint", "properties", "limits",
// "defaults", "models": [...]}. A model is a string (its name), or {"name", "hash", "resource",
// "title", "status", "reason", "hint", "properties", "limits", "defaults", "price"}, or has a "handle"
// object; what the capability gives for properties, limits and defaults the model has not.
// Without "models" the capability is one anonymous model with the capability's status.
// A status other than ready or loading is unavailable; absent is ready. `engine` of the reply,
// else `defaultEngine`, with "@host" added when the reply names its host.
Description parseDescription(const QJsonObject &reply, const QString &defaultEngine, const QString &filesTitle);
// A helper's `build` object (spec 8.7), as describe or the paired helpers' memo has it, into `description`'s helperVersion, engine
// commits and backend, and onnxRuntimeCuda. The engine id is left as it is.
void readHelperBuild(const QJsonObject &build, Description &description);

// The pictures a request sends, as `used.input_pictures` says (#403): one entry for each, `{"width", "height"}` when the provider knows the size
// it sends it at, `{}` when not. The cost of a job counts them (an input the price does not cover makes the figure "at least"). The mask is no input
// picture here, as in the estimate.
QJsonArray inputPicturesOf(const QJsonObject &inputs);

// The request of submit (8.8), plus where to put the results.
struct JobRequest {
    QString capability; // empty (kernel-only, ProviderKernel::request): no job, the node goes straight to next() and outputs()
    QJsonObject model;  // a resource handle; empty means any ready model (8.4)
    QJsonObject params; // the standard parameters of the capability (8.1)
    QJsonObject inputs; // media, as {"path": …} or an array of them
    // Kernel-only: the directory the provider writes results to the moment the job finishes
    // (8.6). The caller creates it; result() returns paths inside it.
    QString outputDir;
    // Kernel-only, for a node that runs several jobs in turn (ProviderKernel::next): the share of
    // the node's progress this job covers, from `progressFrom` for `progressSpan`, so the node's
    // bar moves once over all of them. The default is the whole bar.
    double progressFrom = 0;
    double progressSpan = 1;
    // Kernel-only, set by the scheduler (#735): every node that reads this job's results runs on the same host, so a provider that can
    // keep its stage files there (a paired helper with "blob") does, and the result names each as {"remote": {"instance", "blob",
    // "size"}, "format"} in place of a downloaded {"path"} (engine/remote_data.h). A provider that cannot ignores it.
    bool keepOutputs = false;
};

// The reply of status (8.8).
struct JobStatus {
    QString state;      // queued, running, done, error or cancelled
    double progress = 0; // 0 to 1, of the current pass when the engine reports passes
    QString stage;
    QString message;    // a line for the person while it goes, e.g. "Sending 245 MB to RunPod…" (the run pill shows it)
    QByteArray preview; // the latest preview frame (PNG bytes), when the provider sends one
    // A text job (text.generate) that streams: its answer so far, as the model wrote it (a thinking part in tags included), up to
    // kMaxText characters, and then it stops growing. What a person sees of it is the node's to say (ProviderKernel::writing);
    // only the job's result is the answer.
    QString text;
    bool reasoned = false; // the model's thinking came apart from `text` (a reasoning field of its own), so none of it is in `text`
    static constexpr qsizetype kMaxText = 256 * 1024;
    Error error;        // set when state is error
    // An error the service does not bill (#403): fal's 5xx answer to the job's own request (never a poll or the result's fetch), a Replicate prediction that failed, Gemini's 4xx and 5xx and its answers with no candidate.
    // Any other job that ends in error or cancelled after it was sent has a cost nobody knows (recorded unknown, never zero).
    bool notBilled = false;

    bool isTerminal() const;
};

// The reply of result (8.8).
struct JobResult {
    explicit JobResult(QJsonObject outputsIn = {}, QJsonObject usedIn = {}, QJsonObject statsIn = {})
        : outputs(std::move(outputsIn)), used(std::move(usedIn)), stats(std::move(statsIn)) {}
    // Values and file references, e.g. {"image": {"path": "/abs/image.png", "format": "png"}}.
    QJsonObject outputs;
    // The values actually used, e.g. seed, width, height, steps, model, engine (8.1).
    QJsonObject used;
    // What the provider measured of the job (spec 7.2): `seconds` (the job's own time on the worker, #603), `peak_vram_mb`. May be empty.
    QJsonObject stats;
};

class Provider : public QObject {
    Q_OBJECT

public:
    using QObject::QObject;
    ~Provider() override;

    virtual void describe(Reply<Description> reply) = 0;
    // The reply's value is the job id, unique within this provider.
    virtual void submit(const JobRequest &request, Reply<QString> reply) = 0;
    virtual void status(const QString &job, Reply<JobStatus> reply) = 0;
    // Cooperative: the reply is the state right after asking. A running job may stay running
    // until the engine reaches a checkpoint; wait for a terminal status (9.6).
    virtual void cancel(const QString &job, Reply<QString> reply) = 0;
    // Only for a job whose state is done; its files are already in the request's outputDir.
    virtual void result(const QString &job, Reply<JobResult> reply) = 0;
    // Only for providers Fugue started; the default has nothing to stop.
    virtual void shutdown(Reply<Nothing> reply);
    // Results kept on the host (JobRequest::keepOutputs, #735). keepBlobs: which of these blobs (sha256 hex) the host no longer has,
    // each one it has leased again so it is not evicted before the next stage reads it. downloadBlob: the blob's bytes into `path`,
    // `size` long. The defaults: a provider that keeps nothing has none of them.
    virtual void keepBlobs(const QStringList &blobs, Reply<QStringList> reply);
    virtual void downloadBlob(const QString &blob, qint64 size, const QString &path, Reply<QString> reply);

signals:
    // The status stream: emitted on every change of a submitted job's status.
    void statusChanged(const QString &job, const fugue::JobStatus &status);

protected:
    // Delivers a reply from the event loop, after the current call has returned.
    template <typename T> void later(Reply<T> reply, Result<T> outcome) {
        deliverLater([reply = std::move(reply), outcome = std::move(outcome)] { reply(outcome); });
    }

private:
    void deliverLater(std::function<void()> deliver);
};

} // namespace fugue
