#pragma once

// What the Providers page needs of the RunPod provider (spec 8.7 "The `runpod` provider"): the pod's state and cost for a row, the
// GPU list with prices, and Start, Stop, Terminate and "create a volume". The work is engine/runpod.h's; this holds one RunPod per
// instance, ticks the display each second, and has each of them end an idle pod or one over its budget (every 30 s).

#include <QJsonObject>
#include <QObject>
#include <QSet>
#include <QTimer>
#include <QVariantList>
#include <QtQmlIntegration/qqmlintegration.h>
#include <QVariantMap>

#include <functional>
#include <map>
#include <memory>

#include "engine/runpod.h"

namespace fugue {

class RunPodModel : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through the settings")
    Q_PROPERTY(int tick READ tick NOTIFY ticked)             // changes every second while a pod is up, so a binding re-reads status()
    Q_PROPERTY(QVariantList gpus READ gpus NOTIFY gpusChanged) // {id, name, memoryGb, price, priceText, availability}
    Q_PROPERTY(QString gpusState READ gpusState NOTIFY gpusChanged) // "", "loading", "failed"
    Q_PROPERTY(QString message READ message NOTIFY messageChanged)  // the last line of progress or the last failure, for the row

public:
    // `instances` gives the providers as the page holds them; `http` and `options` are for a test.
    explicit RunPodModel(std::function<QList<ProviderInstance>()> instances, QObject *parent = nullptr);
    void setHttp(RunPodHttp *http) { m_http = http; }
    void setOptions(const RunPod::Options &options) { m_options = options; }

    int tick() const { return m_tick; }
    QVariantList gpus() const { return m_gpus; }
    QString gpusState() const { return m_gpusState; }
    QString message() const { return m_message; }

    // The instances changed: a RunPod is made for each runpod instance (and the ones that are gone dropped), and each begins its checks.
    void refresh();
    // {state, busy, line, cost, canStart, canStop}: what the row shows for the pod of instance `name`.
    Q_INVOKABLE QVariantMap status(const QString &name) const;
    // The words that go before a start: the GPU, its price per hour, billed per second, an hour of credit.
    Q_INVOKABLE QString startNotice(const QString &name) const;
    Q_INVOKABLE void loadGpus(const QString &name);
    Q_INVOKABLE void start(const QString &name);
    Q_INVOKABLE void stop(const QString &name);
    Q_INVOKABLE void terminate(const QString &name);
    Q_INVOKABLE void createVolume(const QString &name, int sizeGb, const QString &dataCenter);

signals:
    void ticked();
    void gpusChanged();
    void messageChanged();
    // A volume was made for `name`: the page writes it into the instance's settings.
    void volumeCreated(const QString &name, const QString &volumeId, const QString &dataCenter);
    void stateChanged(); // a start, stop or end finished
    void upChanged();    // a pod came up or went (a row's status changes)

private:
    RunPod *manager(const QString &name) const;
    void say(const QString &text);
    void finished(const Result<QJsonObject> &result);

    std::function<QList<ProviderInstance>()> m_instances;
    RunPodHttp *m_http = nullptr;
    RunPod::Options m_options;
    std::map<QString, std::unique_ptr<RunPod>> m_pods;
    QTimer m_timer;
    int m_tick = 0;
    QSet<QString> m_up;
    QVariantList m_gpus;
    QString m_gpusState;
    QString m_message;
};

} // namespace fugue
