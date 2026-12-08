#include "helper_provider.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QMutex>
#include <QMutexLocker>
#include <QPointer>
#include <QStandardPaths>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <csignal>

#include "engine/gpu_peaks.h"
#include "engine/model_speed.h"
#include "engine/paths.h"
#include "engine/sandbox.h"
#include "engine/settings.h"
#include "engine/shared_helper.h"

namespace fugue {

namespace {

constexpr int kDefaultIdleSeconds = 600;    // spec 8.8's example start block
constexpr double kMaxIdleSeconds = 1000000; // about 11 days: more would overflow the timer
constexpr int kLogLines = 20;

const QString kEngine = QStringLiteral("sdcpp");

Error helperError(const QJsonObject &error) {
    const QString code = error.value("code").toString();
    const QString message = error.value("message").toString(QStringLiteral("The Fugue helper failed."));
    if (const QString capability = refusedCapability(message); !capability.isEmpty())
        return helperLacksCapability(capability); // an old helper, or one without ONNX Runtime
    // Out of memory and a cancel keep their codes (8.8, 9.5); everything else the helper says
    // is about this job's work.
    if (code == QLatin1String("out_of_memory") || code == QLatin1String("cancelled"))
        return makeError(code, message);
    return makeError(QStringLiteral("node_failed"), message);
}

// The helper's log ends with the library's own line when a device allocation failed: stable-diffusion.cpp
// then asserts and aborts the process instead of returning an error (the second helper of one GPU, or
// another program, holds the memory; a CUDA `cudaMalloc failed: out of memory`, a Vulkan out-of-device-memory).
bool endsOutOfMemory(const QStringList &log) {
    for (const QString &line : log)
        if (line.contains(QLatin1String("out of memory"), Qt::CaseInsensitive) ||
            line.contains(QLatin1String("ErrorOutOfDeviceMemory")))
            return true;
    return false;
}

bool executable(const QString &path) {
    const QFileInfo info(path);
    return info.isFile() && info.isExecutable();
}

std::atomic<bool> g_sharedWithNextCommand{false};

// One line on stderr, once per process and text.
void noteOnce(const QString &text) {
    static QMutex mutex;
    static QStringList said;
    const QMutexLocker lock(&mutex);
    if (said.contains(text))
        return;
    said.append(text);
    const QByteArray printable = sandbox::printable(text, true).toUtf8();
    std::fprintf(stderr, "%s\n", printable.constData());
    std::fflush(stderr);
}

// Why the command line has no shared helper this time: the call goes on with a helper of its own.
void noteNotShared(const QString &why) {
    noteOnce(QStringLiteral("fugue: no helper to share (%1); this call starts its own, which loads the models again.").arg(why));
}

} // namespace

QStringList helperCapabilities() {
    return {QStringLiteral("text.encode"), QStringLiteral("latent.sample"), QStringLiteral("latent.decode"),
            QStringLiteral("latent.encode"), QStringLiteral("image.upscale"), QStringLiteral("image.restore"),
            QStringLiteral("image.reconstruct"), QStringLiteral("image.removebg"), QStringLiteral("image.segment"), QStringLiteral("image.find"), QStringLiteral("image.removeobject"), QStringLiteral("image.depth"), QStringLiteral("image.object3d")};
}

QString capabilityLabel(const QString &capability) {
    static const QHash<QString, QString> labels{
        {QStringLiteral("text.encode"), QStringLiteral("encode a prompt")},
        {QStringLiteral("latent.sample"), QStringLiteral("sample an image")},
        {QStringLiteral("latent.decode"), QStringLiteral("decode an image")},
        {QStringLiteral("latent.encode"), QStringLiteral("encode an image")},
        {QStringLiteral("image.upscale"), QStringLiteral("upscale an image")},
        {QStringLiteral("image.restore"), QStringLiteral("restore an image")},
        {QStringLiteral("image.reconstruct"), QStringLiteral("make a point cloud from a photo")},
        {QStringLiteral("image.removebg"), QStringLiteral("find the subject of a photo")},
        {QStringLiteral("image.segment"), QStringLiteral("select an object in a photo")},
        {QStringLiteral("image.find"), QStringLiteral("find things in a photo by their words")},
        {QStringLiteral("image.removeobject"), QStringLiteral("remove an object from a photo")},
        {QStringLiteral("image.depth"), QStringLiteral("make a depth picture of a photo")},
        {QStringLiteral("image.object3d"), QStringLiteral("make a 3D object from a photo")}};
    return labels.value(capability, capability);
}

QString refusedCapability(const QString &message) {
    static const QString head = QStringLiteral("no capability \"");
    if (!message.startsWith(head) || !message.endsWith(QLatin1Char('"')))
        return {};
    return message.mid(head.size(), message.size() - head.size() - 1);
}

Error helperLacksCapability(const QString &capability, const QString &host, const QString &type) {
    // A helper lists these only built with ONNX Runtime and with the library found; a 3D object also only with its CUDA provider started.
    const bool cudaOnnx = capability == QLatin1String("image.object3d");
    const bool onnx = cudaOnnx || capability == QLatin1String("image.reconstruct") || capability == QLatin1String("image.removebg") ||
                      capability == QLatin1String("image.segment") || capability == QLatin1String("image.find") ||
                      capability == QLatin1String("image.removeobject") || capability == QLatin1String("image.depth");
    const QString work = capabilityLabel(capability);
    const QString who = host.isEmpty() ? QStringLiteral("The helper on this computer") : QStringLiteral("The helper on %1").arg(host);
    QString message = QStringLiteral("%1 can't %2: it is older than this Fugue").arg(who, work);
    message += cudaOnnx ? QStringLiteral(", or ONNX Runtime with CUDA is not installed or does not start there.")
               : onnx   ? QStringLiteral(", or ONNX Runtime is not installed there.")
                        : QStringLiteral(".");
    QString fix;
    if (host.isEmpty())
        fix = QStringLiteral("Update the helper (%1)").arg(CudaHelperNotice::command());
    else if (type == QLatin1String("ssh"))
        fix = QStringLiteral("Update its helper with `fugue pair --ssh %1 --upgrade`").arg(host);
    else if (type == QLatin1String("runpod"))
        fix = QStringLiteral("Fugue updates the pod's helper when no run is going; or stop the pod and start it again");
    else
        fix = QStringLiteral("Update its helper with `fugue pair %1`").arg(host);
    if (cudaOnnx)
        fix += host.isEmpty() ? QStringLiteral(", or on Arch install fugue-helper-cuda (an NVIDIA card is needed).")
                              : QStringLiteral(" (an NVIDIA card is needed): the CUDA helper carries ONNX Runtime.");
    else if (onnx)
        fix += host.isEmpty() ? QStringLiteral(", or install onnxruntime-cuda or onnxruntime-cpu.") : QStringLiteral(", and install onnxruntime-cuda or onnxruntime-cpu on it.");
    else
        fix += QLatin1Char('.');
    return makeError(QStringLiteral("capability_unavailable"), message, fix);
}

bool hasNvidiaGpu() { return QFileInfo::exists(QStringLiteral("/proc/driver/nvidia/version")); }

QString helperProgram(const QStringList &folders, bool nvidia) {
    QStringList names;
    if (nvidia)
        names << QStringLiteral("fugue-helper-cuda");
    names << QStringLiteral("fugue-helper-vulkan") << QStringLiteral("fugue-helper-cpu");
    for (const QString &folder : folders)
        for (const QString &name : std::as_const(names))
            if (const QString path = QDir(folder).filePath(name); executable(path))
                return path;
    return {};
}

QStringList helperFolders() {
    const QString app = QCoreApplication::applicationDirPath();
    QStringList folders{QDir(app).filePath(QStringLiteral("../lib/fugue"))};
    for (const char *backend : {"cuda", "vulkan", "cpu"})
        folders << QDir(app).filePath(QStringLiteral("../build-helper-%1").arg(QLatin1String(backend)));
    return folders;
}

QString helperProgram(bool nvidia) {
    if (qEnvironmentVariableIsSet("FUGUE_HELPER")) // empty: none, as the tests have it
        return qEnvironmentVariable("FUGUE_HELPER");
    return helperProgram(helperFolders(), nvidia);
}

QString CudaHelperNotice::command(bool pacman) {
    return pacman ? QStringLiteral("sudo pacman -S fugue-helper-cuda")
                  : QStringLiteral("curl -fsSL https://raw.githubusercontent.com/bmaltais/fugue/main/install.sh | bash -s -- --helper-only");
}

bool CudaHelperNotice::usesPacman() {
    // The AppImage runtime sets APPIMAGE; a host without pacman cannot run the command anyway.
    return !qEnvironmentVariableIsSet("APPIMAGE") && !QStandardPaths::findExecutable(QStringLiteral("pacman")).isEmpty();
}

QString CudaHelperNotice::command() { return command(usesPacman()); }

namespace {
QString noticeMarker(const QString &stateFolder) {
    return QDir(stateFolder).filePath(QStringLiteral("cuda-helper-notice-dismissed"));
}
} // namespace

bool CudaHelperNotice::due(const QStringList &folders, bool nvidia, const QString &stateFolder) {
    if (!nvidia || QFileInfo::exists(noticeMarker(stateFolder)))
        return false;
    return QFileInfo(helperProgram(folders, true)).fileName() == QLatin1String("fugue-helper-vulkan");
}

bool CudaHelperNotice::dueForHelper(const QString &helperPath, bool nvidia, const QString &stateFolder) {
    if (!nvidia || QFileInfo::exists(noticeMarker(stateFolder)))
        return false;
    const QString name = QFileInfo(helperPath).fileName();
    return name == QLatin1String("fugue-helper-vulkan") || name == QLatin1String("fugue-helper-cpu");
}

void CudaHelperNotice::dismiss(const QString &stateFolder) {
    QDir().mkpath(stateFolder);
    QFile marker(noticeMarker(stateFolder));
    if (marker.open(QIODevice::WriteOnly))
        marker.close();
}

bool CudaHelperNotice::helperChosenByUser() {
    return qEnvironmentVariableIsSet("FUGUE_HELPER") && !qEnvironmentVariableIsSet("FUGUE_HELPER_FROM_APPRUN");
}

bool CudaHelperNotice::due() {
    if (helperChosenByUser())
        return false;
    // AppRun's pick (the AppImage's helper lives in the user's data folder, not in helperFolders()).
    if (qEnvironmentVariableIsSet("FUGUE_HELPER_FROM_APPRUN") && qEnvironmentVariableIsSet("FUGUE_HELPER"))
        return dueForHelper(qEnvironmentVariable("FUGUE_HELPER"), hasNvidiaGpu(), stateDir());
    return due(helperFolders(), hasNvidiaGpu(), stateDir());
}

void CudaHelperNotice::dismiss() { dismiss(stateDir()); }

HelperProvider::HelperProvider(const ProviderInstance &instance, QString program, int graceMs, QObject *parent)
    : HelperProvider(instance, StdioLaunch{std::move(program), {QStringLiteral("--serve")}, {}}, graceMs, parent) {}

HelperProvider::HelperProvider(const ProviderInstance &instance, StdioLaunch launch, int graceMs, QObject *parent)
    : Provider(parent), m_instance(instance), m_launch(std::move(launch)), m_program(m_launch.program), m_graceMs(graceMs) {
    // A number, or text as the settings page stores it.
    const QJsonValue setting = instance.settings.value("idle_timeout_s");
    bool ok = setting.isDouble();
    double idle = setting.toDouble();
    if (setting.isString())
        idle = setting.toString().toDouble(&ok);
    if (!ok)
        idle = kDefaultIdleSeconds;
    m_idleMs = idle > 0 ? int(std::min(idle, kMaxIdleSeconds) * 1000) : 0;
    m_idle.setSingleShot(true);
    connect(&m_idle, &QTimer::timeout, this, [this] { stop(); });
    m_yield.setInterval(500);
    connect(&m_yield, &QTimer::timeout, this, [this] {
        if (m_yieldProbe && m_yieldProbe())
            stop();
    });
}

namespace {

// Never destroyed: a provider that a static or the registry frees late in the exit still finds them.
QMutex &heldLock() {
    static auto *mutex = new QMutex;
    return *mutex;
}
QHash<const void *, qint64> &heldByHelper() {
    static auto *held = new QHash<const void *, qint64>;
    return *held;
}

} // namespace

void HelperProvider::setSharedWithNextCommand(bool on) { g_sharedWithNextCommand = on; }
bool HelperProvider::sharedWithNextCommand() { return g_sharedWithNextCommand; }

qint64 HelperProvider::heldByHelpersMb(const QList<GpuProcess> &processes) {
    qint64 listed = 0;
    for (const GpuProcess &process : processes)
        if (process.name.startsWith(QLatin1String("fugue-helper")) && process.usedMb)
            listed += *process.usedMb;
    return std::max(listed, heldOnThisMachineMb());
}

qint64 HelperProvider::heldOnThisMachineMb() {
    const QMutexLocker lock(&heldLock());
    qint64 total = 0;
    for (const qint64 mb : std::as_const(heldByHelper()))
        total += mb;
    return total;
}

void HelperProvider::noteHeld(qint64 mb) {
    if (m_launch.describeOverProtocol) // a module of its own is not this computer's helper
        return;
    const QMutexLocker lock(&heldLock());
    if (mb > 0)
        heldByHelper().insert(this, mb);
    else
        heldByHelper().remove(this);
}

HelperProvider::~HelperProvider() {
    noteHeld(0);
    if (m_socket) { // the shared helper goes on without this provider: the hang-up ends what it was given, its models stay
        m_socket->disconnect();
        m_socket->abort();
        return;
    }
    if (!m_process)
        return;
    m_process->disconnect();
    m_process->kill();
    m_process->waitForFinished(3000);
}

qint64 HelperProvider::pid() const {
    if (m_socket)
        return m_socket->state() == QLocalSocket::ConnectedState ? m_peerPid : 0;
    return m_process && m_process->state() == QProcess::Running ? m_process->processId() : 0;
}

bool HelperProvider::builtinHelper() const {
    return !m_launch.describeOverProtocol && !m_program.isEmpty() && m_launch.arguments == QStringList{QStringLiteral("--serve")};
}

bool HelperProvider::sharesHelper() const {
    return g_sharedWithNextCommand && !perProcessHelperRequested() && m_idleMs > 0 && builtinHelper();
}

Error HelperProvider::unreachable(const QString &why) const {
    return makeError(QStringLiteral("provider_unreachable"),
                     why.isEmpty() ? QStringLiteral("%1 has no Fugue helper to run.").arg(m_instance.name) : why,
                     m_launch.hint);
}

QString HelperProvider::lastLog() const { return m_log.join(QLatin1Char('\n')); }

void HelperProvider::describe(Reply<Description> reply) {
    if (m_program.isEmpty())
        return later(std::move(reply), Result<Description>(unreachable()));
    if (m_launch.describeOverProtocol) {
        if (!m_process) {
            const QString why = start();
            if (!why.isEmpty())
                return later(std::move(reply), Result<Description>(unreachable(why)));
        }
        return send(QJsonObject{{"op", "describe"}}, [this, reply](const Result<QJsonObject> &answer) {
            if (!answer)
                return reply(Result<Description>(answer.errors()));
            // A stdio provider is a process on this computer: it shares the filesystem unless it says not.
            QJsonObject described = answer.value();
            if (!described.contains("shares_filesystem"))
                described.insert("shares_filesystem", true);
            reply(Result<Description>(parseDescription(described, m_launch.engine, {})));
        });
    }
    // Answered here, not by the helper: a model picker describes every provider each time it
    // opens, and that must not start a GPU process.
    Description description;
    description.engine = kEngine;
    for (const QString &capability : helperCapabilities()) {
        OfferedModel files;
        files.title = QStringLiteral("Model files on this computer");
        files.status = ModelStatus::Ready;
        description.capabilities.append(CapabilityOffer{capability, {files}});
    }
    later(std::move(reply), Result<Description>(description));
}

void HelperProvider::submit(const JobRequest &request, Reply<QString> reply) {
    if (m_program.isEmpty())
        return later(std::move(reply), Result<QString>(unreachable()));
    if (!up()) {
        const QString why = start();
        if (!why.isEmpty()) // it failed at once (a file that is not a program)
            return later(std::move(reply), Result<QString>(unreachable(why)));
    }
    const std::optional<Job::Speed> speed = speedProbe(request);
    const QString work = m_launch.describeOverProtocol ? QString() : peakWork(request); // a module of its own is not this computer's helper
    QJsonObject message{{"op", "submit"},
                        {"capability", request.capability},
                        {"model", request.model},
                        {"params", request.params},
                        {"inputs", request.inputs},
                        {"output_dir", request.outputDir}};
    // The picture of the sampling (8.10): a message key, not a param, so it is not in the cache key and
    // a helper that does not know it ignores it.
    const QString preview = previewMode(request.capability);
    if (!preview.isEmpty())
        message.insert("preview", preview);
    sendSubmit(std::move(message), speed, work, std::move(reply), true);
}

void HelperProvider::sendSubmit(QJsonObject message, std::optional<Job::Speed> speed, QString work, Reply<QString> reply, bool mayRetry) {
    const int generation = m_generation;
    send(message,
         [this, reply, generation, speed, work, message, mayRetry](const Result<QJsonObject> &answer) {
             if (!answer) {
                 // The shared helper that was reached in the instant before it ended (its idle exit) closes the connection and says
                 // nothing: nothing of this job was done, so it is sent once more to a helper that is started again.
                 if (mayRetry && generation == m_lostUnheardGeneration) {
                     if (!up()) // the first of the submits that were lost starts it, the others join it
                         if (const QString why = start(); !why.isEmpty())
                             return reply(Result<QString>(unreachable(why)));
                     return sendSubmit(message, speed, work, reply, false);
                 }
                 return reply(Result<QString>(answer.error()));
             }
             const QString helperJob = answer->value("job").toString();
             const QString id = QStringLiteral("%1.%2").arg(generation).arg(helperJob);
             Job job;
             job.status.state = QStringLiteral("queued");
             job.generation = generation;
             job.helperJob = helperJob;
             job.speed = speed;
             job.peakWork = work;
             m_jobs.insert(id, job);
             m_byHelperJob.insert(helperJob, id);
             reply(Result<QString>(id));
             updateIdle();
         });
}

void HelperProvider::status(const QString &job, Reply<JobStatus> reply) {
    const auto found = m_jobs.constFind(job);
    if (found == m_jobs.constEnd())
        return later(std::move(reply),
                     Result<JobStatus>(makeError(QStringLiteral("unknown_run"), QStringLiteral("No job %1.").arg(job))));
    later(std::move(reply), Result<JobStatus>(found->status));
}

void HelperProvider::cancel(const QString &job, Reply<QString> reply) {
    const auto found = m_jobs.find(job);
    if (found == m_jobs.end())
        return later(std::move(reply),
                     Result<QString>(makeError(QStringLiteral("unknown_run"), QStringLiteral("No job %1.").arg(job))));
    if (found->status.isTerminal() || found->generation != m_generation || !up())
        return later(std::move(reply), Result<QString>(found->status.state));
    found->cancelled = true;
    send(QJsonObject{{"op", "cancel"}, {"job", found->helperJob}}, [this, job, reply](const Result<QJsonObject> &) {
        reply(Result<QString>(m_jobs.value(job).status.state));
    });
    // A job that does not stop within the grace period is ended with the helper (9.6).
    const int generation = m_generation;
    QTimer::singleShot(m_graceMs, this, [this, job, generation] {
        if (up() && m_generation == generation && !m_jobs.value(job).status.isTerminal())
            killHelper();
    });
}

void HelperProvider::killHelper() {
    if (m_process)
        m_process->kill();
    else if (m_socket && m_peerPid > 0)
        ::kill(pid_t(m_peerPid), SIGKILL);
}

void HelperProvider::result(const QString &job, Reply<JobResult> reply) {
    const auto found = m_jobs.constFind(job);
    if (found == m_jobs.constEnd() || found->status.state != QLatin1String("done"))
        return later(std::move(reply), Result<JobResult>(makeError(QStringLiteral("unknown_run"),
                                                                   QStringLiteral("Job %1 has no result.").arg(job))));
    later(std::move(reply), Result<JobResult>(found->result));
}

void HelperProvider::shutdown(Reply<Nothing> reply) {
    // Returns once the helper is gone, so the memory is back when the caller measures again
    // (the scheduler makes room this way, 9.3).
    if (!up() && sharesHelper()) { // let go of between jobs, the shared helper is still warm: it is asked to end too
        auto *socket = new QLocalSocket(this);
        if (connectRunningSharedHelper(*socket, m_program))
            adoptSocket(socket);
        else
            delete socket;
    }
    const Ending ending = stop();
    if (ending.process && !ending.process->waitForFinished(m_graceMs)) {
        ending.process->kill();
        ending.process->waitForFinished(1000);
    } else if (ending.socket) {
        // The shared helper is not this process's child: its socket closing says it is going, and its process ending says the memory is back.
        if (ending.socket->state() != QLocalSocket::UnconnectedState)
            ending.socket->waitForDisconnected(m_graceMs);
        if (!waitForProcessEnd(ending.pid, m_graceMs) && ending.pid > 0) {
            ::kill(pid_t(ending.pid), SIGKILL);
            waitForProcessEnd(ending.pid, 1000);
        }
    }
    later(std::move(reply), Result<Nothing>(Nothing{}));
}

QString HelperProvider::start() {
    ++m_generation;
    m_out.clear();
    m_err.clear();
    m_log.clear();
    m_byHelperJob.clear();
    // The jobs of earlier helpers are over (abandon), their results taken.
    for (auto it = m_jobs.begin(); it != m_jobs.end();)
        it = it->status.isTerminal() ? m_jobs.erase(it) : std::next(it);
    if (sharesHelper()) {
        const QString why = startShared();
        if (why.isEmpty())
            return {};
        noteNotShared(why);
    } else if (builtinHelper()) {
        // This process keeps its helper its own child (the window, or a call that was told not to share), and a shared helper that an
        // earlier command-line call left would still hold its models on the card while this one loads: a big run would run out of memory
        // where it fitted before. The run that is starting holds the engine lock and the GPU lock of every root, so no command-line job
        // runs in a shared helper now; a helper that is serving a client all the same is left alone (retireSharedHelpers).
        const RetiredHelpers retired = retireSharedHelpers(m_program, m_graceMs);
        for (const QString &left : retired.left)
            noteOnce(QStringLiteral("fugue: a shared helper (%1) keeps its models on the card, so this run's helper may run out of memory.").arg(left));
    }
    m_process = new QProcess(this);
    QProcess *process = m_process;
    connect(process, &QProcess::readyReadStandardOutput, this, [this, process] {
        if (process == m_process)
            readOutput(process);
    });
    connect(process, &QProcess::readyReadStandardError, this, [this, process] {
        if (process != m_process)
            return;
        m_err += process->readAllStandardError();
        for (const QByteArray &line : takeLines(m_err)) {
            const QString text = QString::fromUtf8(line).trimmed();
            if (!text.isEmpty())
                m_log.append(text.size() > 500 ? text.left(500) + QStringLiteral("…") : text);
        }
        while (m_log.size() > kLogLines)
            m_log.removeFirst();
    });
    connect(process, &QProcess::finished, this, [this, process] {
        if (process == m_process)
            finished();
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (process == m_process && error == QProcess::FailedToStart)
            finished();
    });
    if (!m_launch.workingDirectory.isEmpty())
        process->setWorkingDirectory(m_launch.workingDirectory);
    process->start(m_program, m_launch.arguments);
    if (!m_process) // finished() ran inside start()
        return m_startError;
    return {};
}

QString HelperProvider::startShared() {
    auto *socket = new QLocalSocket(this);
    const QString why = connectSharedHelper(*socket, m_program, int(std::ceil(m_idleMs / 1000.0)));
    if (!why.isEmpty()) {
        delete socket;
        return why;
    }
    adoptSocket(socket);
    return {};
}

void HelperProvider::adoptSocket(QLocalSocket *socket) {
    m_socket = socket;
    m_peerPid = peerProcessId(*socket);
    m_sharedLog = sharedHelperPlace(m_program).log;
    m_sharedLogFrom = QFileInfo(m_sharedLog).size(); // what the helper says from now on is said during this call
    m_heard = false;
    connect(socket, &QLocalSocket::readyRead, this, [this, socket] {
        if (socket == m_socket)
            readOutput(socket);
    });
    connect(socket, &QLocalSocket::disconnected, this, [this, socket] {
        if (socket == m_socket)
            connectionLost();
    });
}

// The helper's preview mode for a job (settings.json's step_preview): "fast" is the helper's cheap
// "proj"; empty for no picture, or for a job that makes none.
QString HelperProvider::previewMode(const QString &capability) {
    if (capability != QLatin1String("latent.sample"))
        return {};
    const QString setting = currentSettings().stepPreview;
    return setting == QLatin1String("fast") ? QStringLiteral("proj") : setting == QLatin1String("off") ? QString() : setting;
}

QString HelperProvider::peakWork(const JobRequest &request) {
    if (request.capability.isEmpty())
        return {};
    QStringList files;
    const QJsonObject context = request.params.value(QStringLiteral("context")).toObject();
    for (auto it = context.begin(); it != context.end(); ++it)
        if (it.key().endsWith(QLatin1String("_path")) && !it.value().toString().isEmpty())
            files << it.value().toString();
    if (files.isEmpty())
        return {};
    const QSize size(request.params.value(QStringLiteral("width")).toInt(), request.params.value(QStringLiteral("height")).toInt());
    return GpuPeaks::workKey(request.capability, files, size, request.params.value(QStringLiteral("video_frames")).toInt());
}

std::optional<HelperProvider::Job::Speed> HelperProvider::speedProbe(const JobRequest &request) {
    if (request.capability != QLatin1String("latent.sample") || request.params.contains(QStringLiteral("video_frames")))
        return std::nullopt;
    // Only a sampling at guidance 1 (a distilled model: one pass a step) compares like with like.
    if (request.params.value(QStringLiteral("sample.guidance.txt_cfg")).toDouble(1) != 1.0)
        return std::nullopt;
    const QJsonObject context = request.params.value(QStringLiteral("context")).toObject();
    const QString file = context.contains(QStringLiteral("diffusion_model_path"))
                             ? context.value(QStringLiteral("diffusion_model_path")).toString()
                             : context.value(QStringLiteral("model_path")).toString();
    const double megapixels = request.params.value(QStringLiteral("width")).toDouble() *
                              request.params.value(QStringLiteral("height")).toDouble() / 1e6;
    if (file.isEmpty() || megapixels <= 0)
        return std::nullopt;
    Job::Speed speed;
    speed.modelFile = file;
    speed.megapixels = megapixels;
    return speed;
}

void HelperProvider::noteSpeed(Job &job, const QJsonObject &message) {
    if (!job.speed || m_launch.describeOverProtocol) // a module of its own is not the helper whose device this is
        return;
    Job::Speed &speed = *job.speed;
    const QString state = message.value("state").toString();
    const double progress = message.value("progress").toDouble();
    if (state == QLatin1String("running") && progress > 0 && progress < 1) {
        if (!m_clock.isValid())
            m_clock.start();
        const qint64 now = m_clock.elapsed();
        if (speed.firstProgress == 0) {
            speed.firstProgress = progress;
            speed.firstMs = now;
        }
        speed.lastProgress = progress;
        speed.lastMs = now;
    } else if (state == QLatin1String("done") && speed.firstProgress > 0) {
        // The first line seen is step 1, so its progress is 1 / steps; the last is the step before the end
        // or the end. At least three steps between them, else the figure is mostly noise.
        const double steps = std::round(1.0 / speed.firstProgress);
        const double between = std::round((speed.lastProgress - speed.firstProgress) * steps);
        if (steps >= 2 && steps <= 200 && between >= 3 && speed.lastMs > speed.firstMs)
            ModelSpeeds().record(localComputeDevice().id(), speed.modelFile,
                                 (speed.lastMs - speed.firstMs) / 1000.0 / between / speed.megapixels);
        job.speed.reset();
    }
}

QList<QByteArray> HelperProvider::takeLines(QByteArray &buffer) {
    QList<QByteArray> lines;
    qsizetype end;
    while ((end = buffer.indexOf('\n')) >= 0) {
        lines.append(buffer.left(end));
        buffer.remove(0, end + 1);
    }
    return lines;
}

void HelperProvider::send(QJsonObject message, Answer answer) {
    if (!up()) // it stopped while a reply was being read
        return answer(Result<QJsonObject>(stopped(m_launch.label + QStringLiteral(" stopped."))));
    const QString id = QString::number(++m_nextId);
    message.insert("id", id);
    m_waiting.insert(id, std::move(answer));
    m_idle.stop();
    m_yield.stop();
    const QByteArray line = QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n';
    if (m_process)
        m_process->write(line);
    else
        m_socket->write(line);
}

Error HelperProvider::stopped(const QString &why) { return makeError(QStringLiteral("node_failed"), why); }

void HelperProvider::readOutput(QIODevice *device) {
    const QByteArray data = device->readAll();
    if (!data.isEmpty())
        m_heard = true;
    m_out += data;
    for (const QByteArray &text : takeLines(m_out)) {
        const QJsonDocument document = QJsonDocument::fromJson(text);
        if (document.isObject())
            line(document.object());
        // Anything else on stdout is not the protocol's; the log goes to stderr.
    }
}

void HelperProvider::line(const QJsonObject &message) {
    const QString id = message.value("id").toString();
    if (!id.isEmpty() && m_waiting.contains(id)) {
        const Answer answer = m_waiting.take(id);
        answer(message.contains("error") ? Result<QJsonObject>(helperError(message.value("error").toObject()))
                                         : Result<QJsonObject>(message));
        updateIdle();
        return;
    }
    if (message.value("op").toString() == QLatin1String("status"))
        helperStatus(message.value("job").toString(), message);
}

void HelperProvider::helperStatus(const QString &helperJob, const QJsonObject &message) {
    const QString id = m_byHelperJob.value(helperJob);
    if (id.isEmpty() || m_jobs.value(id).status.isTerminal())
        return;
    JobStatus status;
    status.state = message.value("state").toString();
    status.progress = message.value("progress").toDouble();
    status.stage = message.value("stage").toString();
    noteSpeed(m_jobs[id], message);
    // What it keeps loaded once a job ended, failed or cancelled too (an out of memory may have freed the other models, #602).
    if (message.contains("held_vram_mb"))
        noteHeld(message.value("held_vram_mb").toInteger());
    // A frame of the sampling: a picture file the helper just wrote, read at once (it writes the next over it).
    if (const QString file = message.value("preview").toString(); !file.isEmpty()) {
        QFile frame(file);
        if (frame.open(QIODevice::ReadOnly))
            status.preview = frame.readAll();
    }
    if (status.state == QLatin1String("error"))
        status.error = helperError(message.value("error").toObject());
    if (status.state != QLatin1String("done"))
        return change(id, status);
    // Fetched at once, so a result() later needs no helper (it may have stopped by then).
    send(QJsonObject{{"op", "result"}, {"job", helperJob}}, [this, id, status](const Result<QJsonObject> &answer) {
        JobStatus over = status;
        if (!answer) {
            over.state = QStringLiteral("error");
            over.error = answer.error();
        } else {
            m_jobs[id].result = JobResult{answer->value("outputs").toObject(), answer->value("used").toObject(), answer->value("stats").toObject()};
            // What it held on the card at its peak (#602): kept for the memory estimate's "last run".
            const QJsonObject stats = answer->value("stats").toObject();
            const qint64 peak = stats.value("peak_vram_mb").toInteger();
            if (peak > 0 && !m_jobs[id].peakWork.isEmpty())
                GpuPeaks::shared().record(localComputeDevice().id(), m_jobs[id].peakWork, peak);
            // What it keeps loaded now, which a run here can take back (#602).
            if (stats.contains("held_vram_mb"))
                noteHeld(stats.value("held_vram_mb").toInteger());
        }
        change(id, over);
    });
}

void HelperProvider::change(const QString &job, const JobStatus &status) {
    m_jobs[job].status = status;
    if (status.isTerminal())
        m_byHelperJob.remove(m_jobs.value(job).helperJob);
    emit statusChanged(job, status);
    updateIdle();
}

void HelperProvider::finished() {
    noteHeld(0); // its memory is back
    QProcess *process = std::exchange(m_process, nullptr);
    const bool startFailed = process->error() == QProcess::FailedToStart;
    if (!startFailed)
        readOutput(process);
    process->deleteLater();
    m_startError = startFailed ? QStringLiteral("%1 could not be started: %2.").arg(m_launch.label, process->errorString())
                               : QString();
    QString why = startFailed ? m_startError
                              : m_launch.label + QStringLiteral(" stopped while running this node; it starts again on the next run.");
    if (!m_log.isEmpty())
        why += QStringLiteral(" Its log ends:\n") + lastLog();
    // A helper that died of a failed allocation is out of memory, as one that said so (8.10): the scheduler
    // frees a resident model and tries again, and names who holds the memory when nothing is left to free.
    abandon(startFailed ? unreachable(why)
            : endsOutOfMemory(m_log) ? makeError(QStringLiteral("out_of_memory"), why)
                                     : stopped(why));
}

void HelperProvider::connectionLost() {
    noteHeld(0); // its memory is back
    QLocalSocket *socket = std::exchange(m_socket, nullptr);
    m_peerPid = 0;
    readOutput(socket); // what it said before it went may answer a request
    socket->deleteLater();
    m_lostUnheardGeneration = !m_heard && !m_waiting.isEmpty() ? m_generation : -1;
    // Its stderr is the file the starter gave it, kept to the helper's last 256 KB: the lines after the file's size when this call
    // connected are said while it was connected (the helper's own cap may have cut the file since: then the whole file is read).
    m_log = tailOfFile(m_sharedLog, kLogLines, m_sharedLogFrom);
    QString why = m_launch.label + QStringLiteral(" stopped while running this node; it starts again on the next run.");
    if (!m_log.isEmpty())
        why += QStringLiteral(" Its log ends:\n") + lastLog();
    abandon(endsOutOfMemory(m_log) ? makeError(QStringLiteral("out_of_memory"), why) : stopped(why));
}

void HelperProvider::releaseShared() {
    m_idle.stop();
    m_yield.stop();
    QLocalSocket *socket = std::exchange(m_socket, nullptr);
    m_peerPid = 0;
    socket->disconnect(this);
    socket->disconnectFromServer(); // the helper forgets what it had of this client (nothing: no job is left) and waits for the next
    socket->deleteLater();
}

void HelperProvider::abandon(const Error &why) {
    m_idle.stop();
    m_yield.stop();
    const int generation = m_generation; // an answer may start a helper again (a submit sent once more): its jobs are not these
    const QHash<QString, Answer> waiting = std::exchange(m_waiting, {});
    for (const Answer &answer : waiting)
        answer(Result<QJsonObject>(why));
    // A provider process that dies fails the jobs it held (8.8).
    for (auto it = m_jobs.begin(); it != m_jobs.end(); ++it) {
        if (it->status.isTerminal() || it->generation != generation)
            continue;
        JobStatus status;
        if (it->cancelled) {
            status.state = QStringLiteral("cancelled");
        } else {
            status.state = QStringLiteral("error");
            status.error = why.code == QLatin1String("out_of_memory") ? why : stopped(why.message);
        }
        it->status = status;
        emit statusChanged(it.key(), status);
    }
    m_byHelperJob.clear();
}

HelperProvider::Ending HelperProvider::stop() {
    Ending ending;
    if (m_socket) {
        // The shared helper ends itself when asked, and takes its socket with it; killed when it is not out within the grace period.
        ending.socket = std::exchange(m_socket, nullptr);
        ending.pid = std::exchange(m_peerPid, 0);
        ending.socket->disconnect(this);
        if (ending.socket->state() == QLocalSocket::UnconnectedState) {
            ending.socket->deleteLater(); // `disconnected` will not be emitted again, so nothing else would delete it
        } else {
            connect(ending.socket, &QLocalSocket::disconnected, ending.socket, &QObject::deleteLater);
            ending.socket->write(QJsonDocument(QJsonObject{{"op", "shutdown"}, {"id", QString::number(++m_nextId)}})
                                     .toJson(QJsonDocument::Compact) +
                                 '\n');
            const qint64 pid = ending.pid;
            QTimer::singleShot(m_graceMs, ending.socket, [socket = QPointer<QLocalSocket>(ending.socket), pid] {
                if (socket && socket->state() != QLocalSocket::UnconnectedState && pid > 0)
                    ::kill(pid_t(pid), SIGKILL);
            });
        }
        abandon(stopped(m_launch.label + QStringLiteral(" was stopped while running this node.")));
        return ending;
    }
    if (!m_process)
        return ending;
    // Let go of it now, so a job submitted meanwhile starts a new one; it is asked to stop, and
    // killed when it is not out within the grace period (8.10: the memory goes back either way).
    QProcess *process = std::exchange(m_process, nullptr);
    process->disconnect(this);
    if (process->state() == QProcess::NotRunning) {
        process->deleteLater();
        process = nullptr;
    } else {
        connect(process, &QProcess::finished, process, &QObject::deleteLater);
        process->write(QJsonDocument(QJsonObject{{"op", "shutdown"}, {"id", QString::number(++m_nextId)}})
                           .toJson(QJsonDocument::Compact) +
                       '\n');
        process->closeWriteChannel();
        QTimer::singleShot(m_graceMs, process, [process] { process->kill(); });
    }
    abandon(stopped(m_launch.label + QStringLiteral(" was stopped while running this node.")));
    ending.process = process;
    return ending;
}

void HelperProvider::setYieldProbe(std::function<bool()> probe) {
    m_yieldProbe = std::move(probe);
    updateIdle();
}

void HelperProvider::updateIdle() {
    const auto busy = [this] {
        if (!up() || !m_waiting.isEmpty())
            return true;
        for (const Job &job : std::as_const(m_jobs))
            if (job.generation == m_generation && !job.status.isTerminal())
                return true;
        return false;
    };
    if (busy()) {
        m_idle.stop();
        m_yield.stop();
        return;
    }
    // No job: a run of another root that waits for the GPU gets the memory now, not at the idle timeout.
    if (m_yieldProbe && m_yieldProbe()) {
        m_yield.stop();
        stop();
        return;
    }
    // The shared helper keeps its own idle timeout (--idle-exit): this provider only lets go of it, so the next call (or the next job
    // of this one) reaches it at once, and a call that waits for it is not held up by one that has nothing to ask.
    if (m_socket) {
        releaseShared();
        return;
    }
    if (m_yieldProbe)
        m_yield.start();
    if (m_idleMs <= 0)
        m_idle.stop();
    else
        m_idle.start(m_idleMs);
}

} // namespace fugue
