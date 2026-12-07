#include "engine/runpod_provider.h"

namespace fugue {

RunPodSshHelper::RunPodSshHelper(const ProviderInstance &instance, RemoteProviderOptions options, int pollMs, QObject *parent)
    : RemoteHelperProvider(instance, std::move(options), pollMs, parent), m_pod(instance), m_podId(loadRunPodState(instance.name).podId) {}

void RunPodSshHelper::submit(const JobRequest &request, Reply<QString> reply) {
    m_pod.touch();
    m_pod.startReaping(); // a pod that was left idle by this process is ended by it
    RemoteHelperProvider::submit(request, std::move(reply));
}

void RunPodSshHelper::transferring() { m_pod.touch(); } // an upload that goes is activity: the idle time counts from its last chunk

void RunPodSshHelper::fetchModel(const QJsonObject &body, Reply<QJsonObject> reply) {
    m_pod.touch();
    RemoteHelperProvider::fetchModel(body, std::move(reply));
}

void RunPodSshHelper::fetchStatus(const QString &name, Reply<QJsonObject> reply) {
    m_pod.touch(); // polled while the download goes: the idle time counts from the last poll
    RemoteHelperProvider::fetchStatus(name, std::move(reply));
}

void RunPodSshHelper::status(const QString &job, Reply<JobStatus> reply) {
    m_pod.touch(); // a job that is going is not idle
    RemoteHelperProvider::status(job, std::move(reply));
}

RunPodIdleProvider::RunPodIdleProvider(const ProviderInstance &instance, bool legacy, QObject *parent) : Provider(parent), m_instance(instance), m_legacy(legacy) {}

Error RunPodIdleProvider::notRunning() const {
    if (m_legacy)
        return makeError(QStringLiteral("provider_unreachable"), QStringLiteral("%1's pod was started by an older Fugue and cannot be used by this one.").arg(m_instance.name),
                         QStringLiteral("Stop it (Settings > Providers or `fugue runpod stop`) and start a new one."));
    // A ready pod bills while this says nothing is there: its ssh key folder is gone, so no session can reach it, and only Stop ends it.
    if (const RunPodState state = loadRunPodState(m_instance.name); state.state == QLatin1String("ready") && state.transport == QLatin1String("ssh"))
        return makeError(QStringLiteral("provider_unreachable"), QStringLiteral("%1's pod is running (and billing), but its ssh key is gone, so Fugue cannot reach it.").arg(m_instance.name),
                         QStringLiteral("Stop it (Settings > Providers or `fugue runpod stop`) and start again."));
    return makeError(QStringLiteral("provider_unreachable"), QStringLiteral("%1 has no pod running.").arg(m_instance.name),
                     QStringLiteral("Start the RunPod pod first: Settings > Providers or `fugue runpod start`. A run never starts one, and --allow-remote does not either."));
}

void RunPodIdleProvider::describe(Reply<Description> reply) { later(std::move(reply), Result<Description>(notRunning())); }
void RunPodIdleProvider::submit(const JobRequest &, Reply<QString> reply) { later(std::move(reply), Result<QString>(notRunning())); }
void RunPodIdleProvider::status(const QString &, Reply<JobStatus> reply) { later(std::move(reply), Result<JobStatus>(notRunning())); }
void RunPodIdleProvider::cancel(const QString &, Reply<QString> reply) { later(std::move(reply), Result<QString>(notRunning())); }
void RunPodIdleProvider::result(const QString &, Reply<JobResult> reply) { later(std::move(reply), Result<JobResult>(notRunning())); }

} // namespace fugue
