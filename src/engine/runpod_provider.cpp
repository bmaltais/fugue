#include "engine/runpod_provider.h"

namespace fugue {

RunPodHelper::RunPodHelper(const ProviderInstance &instance, int pollMs, QObject *parent)
    : RemoteHelperProvider(instance, pollMs, parent), m_pod(instance) {}

void RunPodHelper::submit(const JobRequest &request, Reply<QString> reply) {
    m_pod.touch();
    m_pod.startReaping(); // a pod that was left idle by this process is ended by it
    RemoteHelperProvider::submit(request, std::move(reply));
}

void RunPodHelper::status(const QString &job, Reply<JobStatus> reply) {
    m_pod.touch(); // a job that is going is not idle
    RemoteHelperProvider::status(job, std::move(reply));
}

RunPodIdleProvider::RunPodIdleProvider(const ProviderInstance &instance, QObject *parent)
    : Provider(parent), m_instance(instance), m_pod(instance) {}

void RunPodIdleProvider::describe(Reply<Description> reply) {
    const RunPodState state = loadRunPodState(m_instance.name);
    if (state.describe.isEmpty())
        return later(std::move(reply),
                     Result<Description>(makeError(QStringLiteral("provider_unreachable"),
                                                   QStringLiteral("%1 has no pod running, and has not run one yet.").arg(m_instance.name),
                                                   QStringLiteral("Start it once in Settings > Providers or with `fugue runpod start`; after that a job placed there starts it."))));
    later(std::move(reply), Result<Description>(parseDescription(state.describe, QStringLiteral("sdcpp"), QStringLiteral("Model files on the paired host"))));
}

void RunPodIdleProvider::submit(const JobRequest &request, Reply<QString> reply) {
    // A pod ended since the last job is a dead address: that job fails as unreachable, and the next one starts the pod again.
    if (m_inner)
        return m_inner->submit(request, std::move(reply));
    m_waiting.append({[this, request, reply] { m_inner->submit(request, reply); }, reply});
    if (m_starting)
        return;
    m_starting = true;
    m_pod.start([this](const Result<QJsonObject> &started) {
        m_starting = false;
        const QList<Waiting> waiting = std::exchange(m_waiting, {});
        Errors failed;
        if (!started) {
            failed = started.errors();
        } else {
            const QList<ProviderInstance> resolved = resolveRunPodInstances({m_instance});
            if (resolved.first().address.isEmpty())
                failed = {makeError(QStringLiteral("provider_unreachable"), QStringLiteral("The RunPod pod is not ready."))};
            else {
                m_inner = std::make_unique<RunPodHelper>(resolved.first());
                connect(m_inner.get(), &Provider::statusChanged, this, &Provider::statusChanged);
            }
        }
        for (const Waiting &entry : waiting) {
            if (failed.isEmpty())
                entry.send();
            else
                entry.reply(Result<QString>(failed));
        }
    });
}

void RunPodIdleProvider::status(const QString &job, Reply<JobStatus> reply) {
    if (!m_inner)
        return later(std::move(reply), Result<JobStatus>(makeError(QStringLiteral("unknown_run"), QStringLiteral("No job %1.").arg(job))));
    m_inner->status(job, std::move(reply));
}

void RunPodIdleProvider::cancel(const QString &job, Reply<QString> reply) {
    if (!m_inner)
        return later(std::move(reply), Result<QString>(makeError(QStringLiteral("unknown_run"), QStringLiteral("No job %1.").arg(job))));
    m_inner->cancel(job, std::move(reply));
}

void RunPodIdleProvider::result(const QString &job, Reply<JobResult> reply) {
    if (!m_inner)
        return later(std::move(reply), Result<JobResult>(makeError(QStringLiteral("unknown_run"), QStringLiteral("No job %1.").arg(job))));
    m_inner->result(job, std::move(reply));
}

} // namespace fugue
