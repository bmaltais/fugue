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
// - In a command-line process (setSharedWithNextCommand) the helper is not this provider's child: it is started detached on a Unix
//   socket and ends itself `idle_timeout_s` after its last client, so the next call finds it, its models still loaded
//   (engine/shared_helper.h, spec 8.10). The provider is connected only while it has a job; its idle timer and the cancel of a job
//   that does not stop act on that helper as on a child (shutdown, kill), and a helper that cannot be shared is a child as before.
//
// The stage capabilities take their models as files: params.context names them by path, as
// stable-diffusion.cpp's context options do, so a capability's one offered model has an empty
// handle (provider.h, OfferedModel). Results are written into the job's outputDir by the helper
// itself (it shares the filesystem).

#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
#include <QLocalSocket>
#include <QProcess>
#include <QStringList>
#include <QTimer>

#include <functional>
#include <optional>

#include "engine/gpu_memory.h"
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
    // The helper's preview mode for a job (settings.json's step_preview; 8.10): empty for none. A host's provider asks the same.
    static QString previewMode(const QString &capability);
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

    // The helper's process id while it runs (and, for a shared one, while this provider is connected to it), else 0.
    qint64 pid() const;

    // The command line says its helpers outlive the process and are found again by the next call (spec 8.10); the window does not.
    // Set by cli::run for the length of one command; a provider decides at each start. Not for a helper whose idle timeout is 0
    // (never stops: it would stay for ever after a one-off call), a stdio module, or FUGUE_HELPER_PER_PROCESS in the environment.
    static void setSharedWithNextCommand(bool on);
    static bool sharedWithNextCommand();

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
    // What this machine's helpers hold, in MB, as a run that checks its memory counts it: every `fugue-helper` process the driver
    // lists (a window's, and the shared one of an earlier command, which this process's providers have not met yet) or what this
    // process's providers last heard, the larger. Counted as free, because a helper gives its models up for the run that needs the room.
    static qint64 heldByHelpersMb(const QList<GpuProcess> &processes);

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

    // Starts a helper; why not, when it failed at once. A process that does not share first ends the shared helpers of this machine
    // (engine/shared_helper.h retireSharedHelpers): their models would sit on the card the one it starts is about to fill.
    QString start();
    // Whether this is the built-in helper (not a module of its own that speaks the protocol with a launch of its own).
    bool builtinHelper() const;
    // The shared helper of the command line (engine/shared_helper.h): connected to, started first when none runs. Why not, empty when
    // connected; the caller then starts a helper of its own.
    QString startShared();
    // Whether this provider's helper may be shared: the command line says so, the built-in helper, a timeout that ends.
    bool sharesHelper() const;
    // Makes `socket`, connected to the shared helper, this provider's way to it.
    void adoptSocket(QLocalSocket *socket);
    // The helper is there for this provider to talk to: its child, or the shared one it is connected to.
    bool up() const { return m_process || m_socket; }
    // The shared helper's end, as `finished` is the child's: the connection is gone (it died, or was killed).
    void connectionLost();
    // Lets go of the shared helper between jobs: it keeps running, models loaded, and ends itself at its idle timeout.
    void releaseShared();
    // Ends the helper, by force: the child is killed, the shared one is sent SIGKILL.
    void killHelper();
    void send(QJsonObject message, Answer answer);
    // Sends a submit message and files the job under the helper's answer. A shared helper that ends in the instant after this call
    // connected (its idle exit, a kill) closes the connection with nothing said: a submit sent over a connection that was lost before
    // the helper said anything is sent once more, to a helper started again; any other failure is the job's.
    void sendSubmit(QJsonObject message, std::optional<Job::Speed> speed, QString work, Reply<QString> reply, bool mayRetry);
    void readOutput(QIODevice *device);
    // One protocol line: a reply, or a status the helper sent unasked.
    void line(const QJsonObject &message);
    void helperStatus(const QString &helperJob, const QJsonObject &message);
    // A job's new status, emitted.
    void change(const QString &job, const JobStatus &status);
    // The helper process ended.
    void finished();
    // Fails the replies waited for with `why`, and the jobs the helper held.
    void abandon(const Error &why);
    // Lets go of the helper: asked to shut down, killed after the grace period. What to wait for until it is gone: the process
    // while it is still running (null when none is), or the shared helper's connection and its process id (shutdown() waits).
    struct Ending {
        QProcess *process = nullptr;
        QLocalSocket *socket = nullptr;
        qint64 pid = 0;
    };
    Ending stop();
    void updateIdle();
    Error unreachable(const QString &why = {}) const;
    static Error stopped(const QString &why);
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
    QLocalSocket *m_socket = nullptr; // the shared helper, while connected (instead of m_process)
    qint64 m_peerPid = 0;             // its process id
    QString m_sharedLog;              // its log file: what its end says
    qint64 m_sharedLogFrom = 0;       // the log's size when this provider connected: what is after it was said during this connection
    bool m_heard = false;             // the shared helper has said something on this connection
    int m_lostUnheardGeneration = -1; // the generation whose connection was lost before the helper said anything (a submit waiting on it is sent again)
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
