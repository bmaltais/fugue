#include "engine/runpod_provider.h"

namespace fugue {

RunPodHelper::RunPodHelper(const ProviderInstance &instance, int pollMs, QObject *parent)
    : RemoteHelperProvider(instance, pollMs, parent), m_pod(instance) {}

void RunPodHelper::submit(const JobRequest &request, Reply<QString> reply) {
    m_pod.touch();
    m_pod.startReaping(); // a pod that was left idle by this process is ended by it
    RemoteHelperProvider::submit(request, std::move(reply));
}

Error RunPodHelper::inlineRefused(qint64 bytes, bool cannotUpload) const {
    // RunPod's proxy takes about 100 MB a request, and inline files go as base64 (a third larger): over 70 MB of raw bytes fails here
    // with a clear error, before sending, instead of a confusing 413 there. A pod whose helper has the upload sends large files in
    // parts first (RemoteHelperProvider), so only an old one gets here with a large file.
    if (bytes <= (70LL << 20))
        return {};
    if (cannotUpload)
        return makeError(QStringLiteral("input_invalid"),
                         QStringLiteral("This job's files are %1 MB, more than the 70 MB RunPod's proxy takes in one request, and the pod's helper is too old to send them in parts.").arg(bytes >> 20),
                         QStringLiteral("Start the pod again from a newer fugue-helper image, or use a host on your own network."));
    return makeError(QStringLiteral("input_invalid"),
                     QStringLiteral("This job's files are %1 MB, more than the 70 MB RunPod's proxy takes in one request (they go as base64).").arg(bytes >> 20),
                     QStringLiteral("Use smaller pictures, or a host on your own network."));
}

void RunPodHelper::transferring() { m_pod.touch(); } // an upload that goes is activity: the idle time counts from its last chunk

void RunPodHelper::fetchModel(const QJsonObject &body, Reply<QJsonObject> reply) {
    m_pod.touch();
    RemoteHelperProvider::fetchModel(body, std::move(reply));
}

void RunPodHelper::fetchStatus(const QString &name, Reply<QJsonObject> reply) {
    m_pod.touch(); // polled while the download goes: the idle time counts from the last poll
    RemoteHelperProvider::fetchStatus(name, std::move(reply));
}

void RunPodHelper::status(const QString &job, Reply<JobStatus> reply) {
    m_pod.touch(); // a job that is going is not idle
    RemoteHelperProvider::status(job, std::move(reply));
}

RunPodIdleProvider::RunPodIdleProvider(const ProviderInstance &instance, QObject *parent) : Provider(parent), m_instance(instance) {}

Error RunPodIdleProvider::notRunning() const {
    return makeError(QStringLiteral("provider_unreachable"), QStringLiteral("%1 has no pod running.").arg(m_instance.name),
                     QStringLiteral("Start the RunPod pod first: Settings > Providers or `fugue runpod start`. A run never starts one, and --allow-remote does not either."));
}

void RunPodIdleProvider::describe(Reply<Description> reply) { later(std::move(reply), Result<Description>(notRunning())); }
void RunPodIdleProvider::submit(const JobRequest &, Reply<QString> reply) { later(std::move(reply), Result<QString>(notRunning())); }
void RunPodIdleProvider::status(const QString &, Reply<JobStatus> reply) { later(std::move(reply), Result<JobStatus>(notRunning())); }
void RunPodIdleProvider::cancel(const QString &, Reply<QString> reply) { later(std::move(reply), Result<QString>(notRunning())); }
void RunPodIdleProvider::result(const QString &, Reply<JobResult> reply) { later(std::move(reply), Result<JobResult>(notRunning())); }

} // namespace fugue
