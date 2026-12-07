#pragma once

// The `runpod` provider (spec 8.12, epic #735): a pod on RunPod, reached by the ordinary ssh session (engine/runpod.h).
//
// Two classes, by whether the pod is up when the provider is made:
//   - RunPodSshHelper: the pod is ready (the instance carries its ssh address, resolveRunPodInstances). It is a RemoteHelperProvider, so
//     placement, the models list and the Get ready check treat it as any paired helper; it tells the manager that a job is going, so
//     the idle time counts from the last one.
//   - RunPodIdleProvider: no pod is up. describe and submit fail with "Start the RunPod pod first": no job ever starts a pod.

#include <QPointer>

#include <memory>

#include "engine/remote_helper_provider.h"
#include "engine/runpod.h"

namespace fugue {

class RunPodSshHelper : public RemoteHelperProvider {
    Q_OBJECT

public:
    RunPodSshHelper(const ProviderInstance &instance, RemoteProviderOptions options, int pollMs = 500, QObject *parent = nullptr);
    void submit(const JobRequest &request, Reply<QString> reply) override;
    void status(const QString &job, Reply<JobStatus> reply) override;
    // A model fetch onto the pod is activity as a job is: the idle stop never ends the pod under a long download (#405).
    void fetchModel(const QJsonObject &body, Reply<QJsonObject> reply) override;
    void fetchStatus(const QString &name, Reply<QJsonObject> reply) override;
    // The pod it was made for (its ssh key and host key are that pod's): a provider of another pod is made anew, even at the same address.
    QString podId() const { return m_podId; }

protected:
    void transferring() override;

private:
    RunPod m_pod;
    QString m_podId;
};

// No pod is up: nothing starts one from here (a pod costs money, and only a person's Start does, 8.12). describe and submit say so.
class RunPodIdleProvider : public Provider {
    Q_OBJECT

public:
    // `legacy`: a pod an older Fugue started from the helper image is recorded; this Fugue can only end it.
    explicit RunPodIdleProvider(const ProviderInstance &instance, bool legacy = false, QObject *parent = nullptr);
    void describe(Reply<Description> reply) override;
    void submit(const JobRequest &request, Reply<QString> reply) override;
    void status(const QString &job, Reply<JobStatus> reply) override;
    void cancel(const QString &job, Reply<QString> reply) override;
    void result(const QString &job, Reply<JobResult> reply) override;

private:
    Error notRunning() const;
    ProviderInstance m_instance;
    bool m_legacy = false;
};

} // namespace fugue
