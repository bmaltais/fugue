#include "settings/runpod_model.h"

#include <QCoreApplication>

namespace fugue {

namespace {
QString tr(const char *text) { return QCoreApplication::translate("fugue::RunPodModel", text); }
QString duration(qint64 seconds) {
    return seconds >= 3600 ? QStringLiteral("%1 h %2 min").arg(seconds / 3600).arg(seconds % 3600 / 60) : QStringLiteral("%1 min").arg(seconds / 60);
}
} // namespace

RunPodModel::RunPodModel(std::function<QList<ProviderInstance>()> instances, QObject *parent) : QObject(parent), m_instances(std::move(instances)) {
    m_timer.setInterval(1000);
    connect(&m_timer, &QTimer::timeout, this, [this] {
        ++m_tick;
        QSet<QString> up;
        for (const auto &entry : m_pods)
            if (loadRunPodState(entry.first).active())
                up.insert(entry.first);
        if (up != m_up) {
            m_up = up;
            emit upChanged();
        }
        emit ticked();
    });
}

void RunPodModel::refresh() {
    const QList<ProviderInstance> instances = m_instances();
    std::map<QString, std::unique_ptr<RunPod>> kept;
    bool any = false;
    for (const ProviderInstance &instance : instances) {
        if (instance.type != QLatin1String("runpod"))
            continue;
        any = true;
        std::unique_ptr<RunPod> pod;
        if (const auto found = m_pods.find(instance.name); found != m_pods.end()) {
            pod = std::move(found->second);
            pod->setInstance(instance);
        } else {
            pod = std::make_unique<RunPod>(instance, m_http, m_options);
            connect(pod.get(), &RunPod::progress, this, [this](const QString &line) { say(line); });
            connect(pod.get(), &RunPod::changed, this, &RunPodModel::stateChanged);
            pod->startReaping(); // a pod a restart found is looked after too: idle and budget end it
        }
        kept.emplace(instance.name, std::move(pod));
    }
    m_pods = std::move(kept);
    if (any)
        m_timer.start();
    else
        m_timer.stop();
}

RunPod *RunPodModel::manager(const QString &name) const {
    const auto found = m_pods.find(name);
    return found == m_pods.end() ? nullptr : found->second.get();
}

void RunPodModel::say(const QString &text) {
    m_message = text;
    emit messageChanged();
}

QVariantMap RunPodModel::status(const QString &name) const {
    RunPod *pod = manager(name);
    if (!pod)
        return {};
    const QJsonObject s = pod->status();
    const QString state = s.value("state").toString();
    const bool up = state == QLatin1String("ready") || state == QLatin1String("starting");
    QString line;
    if (up) {
        line = tr("%1 · %2 per hour · %3 · %4 so far")
                   .arg(state == QLatin1String("ready") ? s.value("gpu").toString() : tr("Starting %1").arg(s.value("gpu").toString()),
                        moneyText(s.value("price_per_hour").toDouble()), duration(qint64(s.value("elapsed_s").toDouble())), moneyText(s.value("cost_usd").toDouble()));
        if (s.value("budget_usd").toDouble() > 0)
            line += tr(" of %1").arg(moneyText(s.value("budget_usd").toDouble()));
        if (state == QLatin1String("ready"))
            line += tr(" · stops after %1 idle").arg(duration(qint64(s.value("idle_in_s").toDouble())));
    } else if (!s.value("end_reason").toString().isEmpty()) {
        const QString why = s.value("end_reason").toString();
        line = tr("No pod running. The last one ended (%1) and cost %2.")
                   .arg(why == QLatin1String("idle") ? tr("idle") : why == QLatin1String("budget") ? tr("budget reached") : why == QLatin1String("lost") ? tr("RunPod lost it") : tr("stopped"),
                        moneyText(s.value("last_cost_usd").toDouble()));
    } else {
        line = tr("No pod running.");
    }
    return QVariantMap{{"state", state}, {"busy", pod->busy()}, {"up", up}, {"line", line}, {"cost", s.value("cost_usd").toDouble()}};
}

QString RunPodModel::startNotice(const QString &name) const {
    RunPod *pod = manager(name);
    if (!pod)
        return {};
    const RunPodSettings settings = RunPodSettings::fromInstance(pod->instance());
    double price = 0;
    QString gpu = settings.gpus.value(0, tr("a GPU"));
    for (const QVariant &item : m_gpus) {
        const QVariantMap known = item.toMap();
        if (known.value("id").toString() == settings.gpus.value(0)) {
            price = known.value("price").toDouble();
            gpu = tr("%1 (%2 GB)").arg(known.value("id").toString()).arg(known.value("memoryGb").toInt());
        }
    }
    return tr("Your prompts and pictures go to RunPod, to a pod on %1. %2").arg(gpu, pod->costNotice(price));
}

void RunPodModel::loadGpus(const QString &name) {
    RunPod *pod = manager(name);
    if (!pod)
        return;
    m_gpusState = QStringLiteral("loading");
    emit gpusChanged();
    pod->gpus([this](const Result<QList<RunPodGpu>> &list) {
        m_gpus.clear();
        if (!list) {
            m_gpusState = QStringLiteral("failed");
            say(list.errors().first().message);
            emit gpusChanged();
            return;
        }
        m_gpusState.clear();
        for (const RunPodGpu &gpu : list.value())
            m_gpus.append(QVariantMap{{"id", gpu.id}, {"name", gpu.name}, {"memoryGb", gpu.memoryGb}, {"price", gpu.pricePerHour},
                                      {"priceText", tr("%1 per hour").arg(moneyText(gpu.pricePerHour))}, {"availability", gpu.availability}});
        emit gpusChanged();
    });
}

void RunPodModel::finished(const Result<QJsonObject> &result) {
    if (!result)
        say(result.errors().first().message + (result.errors().first().hint.isEmpty() ? QString() : QLatin1Char(' ') + result.errors().first().hint));
    else
        say({});
    emit stateChanged();
    emit ticked();
}

void RunPodModel::start(const QString &name) {
    if (RunPod *pod = manager(name); pod && !pod->busy()) {
        say(tr("Starting the pod."));
        pod->start([this](const Result<QJsonObject> &result) { finished(result); });
    }
}

void RunPodModel::stop(const QString &name) {
    if (RunPod *pod = manager(name))
        pod->stop([this](const Result<QJsonObject> &result) { finished(result); });
}

void RunPodModel::terminate(const QString &name) {
    if (RunPod *pod = manager(name))
        pod->terminate([this](const Result<QJsonObject> &result) { finished(result); });
}

void RunPodModel::createVolume(const QString &name, int sizeGb, const QString &dataCenter) {
    RunPod *pod = manager(name);
    if (!pod)
        return;
    say(tr("Making the volume."));
    pod->createVolume(sizeGb, dataCenter, [this, name](const Result<QJsonObject> &result) {
        finished(result);
        if (result)
            emit volumeCreated(name, result->value("volume_id").toString(), result->value("data_center").toString());
    });
}

} // namespace fugue
