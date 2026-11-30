#pragma once

// The fugue-helper provider (spec 8.7, 8.10): Fugue's own generation helper (helper/, on
// stable-diffusion.cpp with the stage patch), spoken to over the stdio transport of 8.8.
//
// - Started on demand: on the first submit, not by describe (a model picker describes every
//   provider each time it opens, and that must not start a GPU process).
// - Kept warm while it has jobs and for `idle_timeout_s` after the last one, then sent
//   `shutdown` (and killed if it does not exit within the grace period) to give its memory back.
// - One job at a time: the helper runs the jobs it is sent in order.
// - A helper that dies fails the jobs it held (node_failed, with the last lines of its log) and
//   is started again on the next submit. Out of memory is the job's `out_of_memory`.
// - Cancel is cooperative (the helper stops at its next step); a running job that is not over
//   within the grace period is ended by killing the helper.
//
// The stage capabilities take their models as files: params.context names them by path, as
// stable-diffusion.cpp's context options do, so a capability's one offered model has an empty
// handle (provider.h, OfferedModel). Results are written into the job's outputDir by the helper
// itself (it shares the filesystem).

#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
#include <QProcess>
#include <QStringList>
#include <QTimer>

#include <functional>
#include <optional>

#include "engine/providers.h"

namespace fugue {

// The capabilities the helper serves (8.1).
QStringList helperCapabilities();

// What a person calls the work of a capability ("make a point cloud from a photo"); the id itself for one it has no name for.
QString capabilityLabel(const QString &capability);

// The capability a helper's refusal names (`no capability "image.reconstruct"`, what a helper without the operation answers a submit
// with), or empty when `message` is not that refusal.
QString refusedCapability(const QString &message);

// The error for a helper that has not the capability a job asked for, in words for a person: which helper (the one on this machine when
// `host` is empty, else the provider instance `host` of type `type`), what it cannot do and why, and how to update it. The code is
// capability_unavailable (8.5).
Error helperLacksCapability(const QString &capability, const QString &host = {}, const QString &type = {});

// Where the helper is, in the order looked at: FUGUE_HELPER when set; else `lib/fugue` beside the
// app's own folder (`<prefix>/bin/fugue` -> `<prefix>/lib/fugue`), then a source checkout's
// `build-helper-<backend>/` beside the app's build folder. In each folder the CUDA build
// (`fugue-helper-cuda`) wins on an NVIDIA GPU, then the Vulkan one, then a CPU one (a developer
// build). Empty when there is none.
QString helperProgram(bool nvidia);
// The folders helperProgram(bool) looks in, in order.
QStringList helperFolders();
QString helperProgram(const QStringList &folders, bool nvidia);

// Whether this machine has an NVIDIA GPU (its kernel driver is loaded).
bool hasNvidiaGpu();

// The faster-CUDA-helper notice (#97, spec 8.10): due when the machine has an NVIDIA card, the
// Vulkan helper is the one found in `folders` (no `fugue-helper-cuda` in any folder before it),
// and the person has not dismissed it. The dismissal is a marker file in `stateFolder`.
struct CudaHelperNotice {
    // What to run to get the CUDA helper: `sudo pacman -S fugue-helper-cuda` where the package manager is pacman, else
    // install.sh's helper download (the portable tarball, docs/helper.md).
    static QString command(bool pacman);
    static QString command();
    // True on Arch (and Arch-based) hosts that run the packaged build; false in an AppImage or without pacman.
    static bool usesPacman();
    static bool due(const QStringList &folders, bool nvidia, const QString &stateFolder);
    // The same question when AppRun chose the helper (`helperPath` is its FUGUE_HELPER): the AppImage ships none, so the
    // folders above do not hold it. Due when it is the Vulkan or the CPU helper, not already the CUDA one.
    static bool dueForHelper(const QString &helperPath, bool nvidia, const QString &stateFolder);
    static void dismiss(const QString &stateFolder);
    // True when the person named the helper: FUGUE_HELPER is set and the AppImage's AppRun did not set it (AppRun exports
    // FUGUE_HELPER_FROM_APPRUN=1 beside the helper it found, so its own choice does not hide the offer).
    static bool helperChosenByUser();
    // On this machine; never due when the person set FUGUE_HELPER.
    static bool due();
    static void dismiss();
};

// How a stdio provider is started, and what it is called in messages. The helper's own is
// {program, {"--serve"}}, found by helperProgram(); a stdio module's comes from its provider.json (8.8).
struct StdioLaunch {
    QString program;       // empty: none installed, every operation fails with provider_unreachable
    QStringList arguments;
    QString workingDirectory;
    QString label = QStringLiteral("The Fugue helper"); // "<label> stopped while running this node."
    QString hint = QStringLiteral("Install fugue (it has fugue-helper-vulkan), or fugue-helper-cuda on an NVIDIA card.");
    // A module describes itself: describe is sent to the process (starting it) and its reply read
    // with parseDescription. The helper answers describe here, so a model picker never starts it.
    bool describeOverProtocol = false;
    QString engine = QStringLiteral("sdcpp");
};

class HelperProvider : public Provider {
    Q_OBJECT

public:
    // `program` is the helper to start; empty when none is installed, which makes every
    // operation fail with provider_unreachable. The instance's `idle_timeout_s` setting (seconds,
    // a number or its text; default 600, as 8.8 and 8.10 say; 0 never stops it for idling) is how long it stays warm.
    HelperProvider(const ProviderInstance &instance, QString program, int graceMs = 5000,
                   QObject *parent = nullptr);
    HelperProvider(const ProviderInstance &instance, StdioLaunch launch, int graceMs = 5000, QObject *parent = nullptr);
    ~HelperProvider() override;

    void describe(Reply<Description> reply) override;
    void submit(const JobRequest &request, Reply<QString> reply) override;
    void status(const QString &job, Reply<JobStatus> reply) override;
    void cancel(const QString &job, Reply<QString> reply) override;
    void result(const QString &job, Reply<JobResult> reply) override;
    // Stops the helper now: `shutdown`, then killed after the grace period; returns once it is
    // gone, so its memory is back. Jobs it held fail.
    void shutdown(Reply<Nothing> reply) override;

    // The helper's process id while it runs, else 0.
    qint64 pid() const;

    // Gives the GPU's memory back for another root (spec 1.4.2): while the helper has no job, `probe` is asked
    // every half second and when a job ends; when it says true (a run of another root waits for the GPU) the
    // helper is stopped at once instead of staying warm until the idle timeout. Without a probe, or while it
    // says false, nothing changes. The probe is called on this provider's thread and must be quick.
    void setYieldProbe(std::function<bool()> probe);

    // GpuPeaks::workKey of a job: its capability, its context's model files (not its LoRAs, which only some stages are sent:
    // the memory estimate makes the same key from the same files), its size and frames.
    static QString peakWork(const JobRequest &request);
    // What this process's helpers on this machine hold on the GPU between jobs (the helper's stats.held_vram_mb of its last
    // job, 0 once it stopped), in MB: the memory a run here can take back from them (engine/gpu_estimate.h, #602). Thread-safe.
    static qint64 heldOnThisMachineMb();

private:
    // Keeps what this helper holds for heldOnThisMachineMb.
    void noteHeld(qint64 mb);
    // A reply of the helper's, or why there is none (its error, or it stopped).
    using Answer = std::function<void(const Result<QJsonObject> &)>;

    struct Job {
        JobStatus status;
        JobResult result;
        int generation = 0; // the helper process it ran in
        QString helperJob;  // its id in that process
        bool cancelled = false; // asked to stop: a helper that dies meanwhile cancels it
        // The sampling's speed (#370, engine/model_speed.h): set for a sampling job at guidance 1 on a
        // model file; the steps' times from the first progress line seen to the last.
        struct Speed {
            QString modelFile;
            double megapixels = 0;
            double firstProgress = 0;
            double lastProgress = 0;
            qint64 firstMs = 0;
            qint64 lastMs = 0;
        };
        std::optional<Speed> speed;
        // The work its measured peak is kept under (engine/gpu_peaks.h); empty for a job of a helper that is not this machine's.
        QString peakWork;
    };

    // Starts a helper; why not, when it failed at once.
    QString start();
    void send(QJsonObject message, Answer answer);
    void readOutput(QProcess *process);
    // One protocol line: a reply, or a status the helper sent unasked.
    void line(const QJsonObject &message);
    void helperStatus(const QString &helperJob, const QJsonObject &message);
    // A job's new status, emitted.
    void change(const QString &job, const JobStatus &status);
    // The helper process ended.
    void finished();
    // Fails the replies waited for with `why`, and the jobs the helper held.
    void abandon(const Error &why);
    // Lets go of the helper: asked to shut down, killed after the grace period. The process
    // while it is still running, else null.
    QProcess *stop();
    void updateIdle();
    Error unreachable(const QString &why = {}) const;
    static Error stopped(const QString &why);
    static QString previewMode(const QString &capability);
    static QList<QByteArray> takeLines(QByteArray &buffer);
    // The speed probe of a job, when it is a sampling job worth measuring.
    static std::optional<Job::Speed> speedProbe(const JobRequest &request);
    // Notes a progress line of a running job, and records the speed when the job is done.
    void noteSpeed(Job &job, const QJsonObject &message);
    QString lastLog() const;

    ProviderInstance m_instance;
    StdioLaunch m_launch;
    QString m_program;
    int m_graceMs;
    int m_idleMs;

    QProcess *m_process = nullptr;
    int m_generation = 0;
    int m_nextId = 0;
    QByteArray m_out;
    QByteArray m_err;
    QStringList m_log; // the helper's last stderr lines
    QString m_startError; // why the last helper could not be started
    QHash<QString, Answer> m_waiting; // request id -> what to do with the reply
    QHash<QString, Job> m_jobs;       // by our job id
    QHash<QString, QString> m_byHelperJob; // the running helper's job id -> ours, while not over
    QElapsedTimer m_clock; // for the steps' times
    QTimer m_idle;
    QTimer m_yield; // asks m_yieldProbe while the helper idles
    std::function<bool()> m_yieldProbe;
};

} // namespace fugue
