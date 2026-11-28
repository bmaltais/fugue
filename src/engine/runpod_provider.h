#pragma once

// The `runpod` provider (spec 8.12, epic #735): a pod on RunPod that runs the fugue-helper image (engine/runpod.h), used as a paired
// fugue-helper at its https proxy address.
//
// Two classes, by whether the pod is up when the provider is made:
//   - RunPodHelper: the pod is ready (the instance carries its address and key, resolveRunPodInstances). It is a RemoteHelperProvider, so
//     placement, the models list and the Get ready check treat it as any paired helper; it tells the manager that a job is going, so
//     the idle time counts from the last one.
//   - RunPodIdleProvider: no pod is up. describe answers what the helper said the last time (a pod that has been up once), so a node
//     can be placed there; the first submit starts the pod (the person agreed when the run asked about RunPod, 8.2) and the job goes to
//     it once it answers.

#include <QPointer>

#include <memory>

#include "engine/remote_helper_provider.h"
#include "engine/runpod.h"

namespace fugue {

class RunPodHelper : public RemoteHelperProvider {
    Q_OBJECT

public:
    explicit RunPodHelper(const ProviderInstance &instance, int pollMs = 500, QObject *parent = nullptr);
    void submit(const JobRequest &request, Reply<QString> reply) override;
    void status(const QString &job, Reply<JobStatus> reply) override;

private:
    RunPod m_pod;
};

class RunPodIdleProvider : public Provider {
    Q_OBJECT

public:
    explicit RunPodIdleProvider(const ProviderInstance &instance, QObject *parent = nullptr);
    void describe(Reply<Description> reply) override;
    void submit(const JobRequest &request, Reply<QString> reply) override;
    void status(const QString &job, Reply<JobStatus> reply) override;
    void cancel(const QString &job, Reply<QString> reply) override;
    void result(const QString &job, Reply<JobResult> reply) override;

private:
    ProviderInstance m_instance;
    RunPod m_pod;
    std::unique_ptr<RunPodHelper> m_inner;
    struct Waiting {
        std::function<void()> send;
        Reply<QString> reply;
    };
    QList<Waiting> m_waiting; // submits that wait for the pod
    bool m_starting = false;
};

} // namespace fugue
