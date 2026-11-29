#pragma once

// The `runpod` provider (spec 8.12, epic #735): a pod on RunPod that runs the fugue-helper image (engine/runpod.h), used as a paired
// fugue-helper at its https proxy address.
//
// Two classes, by whether the pod is up when the provider is made:
//   - RunPodHelper: the pod is ready (the instance carries its address and key, resolveRunPodInstances). It is a RemoteHelperProvider, so
//     placement, the models list and the Get ready check treat it as any paired helper; it tells the manager that a job is going, so
//     the idle time counts from the last one.
//   - RunPodIdleProvider: no pod is up. describe and submit fail with "Start the RunPod pod first": no job ever starts a pod.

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
    // A model fetch onto the pod is activity as a job is: the idle stop never ends the pod under a long download (#405).
    void fetchModel(const QJsonObject &body, Reply<QJsonObject> reply) override;
    void fetchStatus(const QString &name, Reply<QJsonObject> reply) override;

protected:
    Error inlineRefused(qint64 bytes, bool cannotUpload) const override;
    void transferring() override;

private:
    RunPod m_pod;
};

// No pod is up: nothing starts one from here (a pod costs money, and only a person's Start does, 8.12). describe and submit say so.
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
    Error notRunning() const;
    ProviderInstance m_instance;
};

} // namespace fugue
