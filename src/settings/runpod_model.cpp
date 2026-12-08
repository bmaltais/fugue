#include "settings/runpod_model.h"

#include <QCoreApplication>
#include <QPointer>

#include <algorithm>

#include "engine/json.h"

namespace fugue {

namespace {
QString duration(qint64 seconds) {
    return seconds >= 3600 ? QStringLiteral("%1 h %2 min").arg(seconds / 3600).arg(seconds % 3600 / 60, 2, 10, QLatin1Char('0')) : QStringLiteral("%1 min").arg(seconds / 60);
}

const RunPodGpu *gpuIn(const QList<RunPodGpu> &catalog, const QString &id) {
    const auto found = std::find_if(catalog.cbegin(), catalog.cend(), [&](const RunPodGpu &gpu) { return gpu.id == id; });
    return found == catalog.cend() ? nullptr : &*found;
}

bool podIsUp(const QJsonObject &status) {
    const QString state = status.value("state").toString();
    return state == QLatin1String("ready") || state == QLatin1String("starting");
}

// RunPodState::recorded, from RunPod::status: a pod, or a start that may have made one.
bool podRecorded(const QJsonObject &status) {
    return podIsUp(status) || status.value("state").toString() == QLatin1String("creating") || status.value("pending_cleanup").toBool();
}
} // namespace

RunPodModel::RunPodModel(std::function<QList<ProviderInstance>()> instances, QObject *parent) : QObject(parent), m_instances(std::move(instances)) {
    m_timer.setInterval(1000);
    connect(&m_timer, &QTimer::timeout, this, [this] {
        ++m_tick;
        // runpod.json is read once this second, for every entry: the rows' bindings read the status kept here (podStatus).
        const Result<QJsonObject> file = readJsonObject(m_options.statePath);
        m_seen.clear();
        QSet<QString> up;
        for (const auto &[name, pod] : m_pods) {
            const QJsonObject &status = m_seen[name] = pod->status(file);
            if (podIsUp(status))
                up.insert(name);
            // Another process may have stopped the pod and started another, or installed its add-on: the add-on runs wait on is the record's.
            pod->followRecord(RunPodState::fromJson(file ? file.value().value(name).toObject() : QJsonObject()));
        }
        logSync();
        if (up != m_up) {
            m_up = up;
            emit upChanged();
        }
        emit ticked();
    });
}

void RunPodModel::setBusy(std::function<bool()> busy) {
    m_runsBusy = std::move(busy);
    if (m_runsBusy)
        for (const auto &[name, pod] : m_pods)
            pod->updateHelper(m_runsBusy);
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
            if (m_questionFor == instance.name && instance.settings != m_questionSettings)
                cancelStart(); // any edit of the instance withdraws the question: the yes was for what was shown
            pod->setInstance(instance);
        } else {
            RunPod::Options options = m_options;
            if (!options.addons)
                options.addons = HostAddons::shared(); // the window's runs find the pod's add-on by the instance's name
            pod = std::make_unique<RunPod>(instance, m_http, options);
            connect(pod.get(), &RunPod::progress, this, [this, name = instance.name](const QString &line) {
                say(line);
                progressed(name, line);
            });
            connect(pod.get(), &RunPod::progressInPlace, this, [this, name = instance.name](const QString &line) {
                say(line);
                progressedInPlace(name, line);
            });
            connect(pod.get(), &RunPod::changed, this, [this, name = instance.name] {
                m_seen.erase(name); // read again at the next look
                emit stateChanged();
            });
            pod->startReaping(); // a pod a restart found is looked after too: idle and budget end it
        }
        kept.emplace(instance.name, std::move(pod));
    }
    for (const auto &[name, gone] : m_pods) // an instance that is no longer here takes its add-on state with it
        if (kept.find(name) == kept.end())
            HostAddons::shared()->forget(name);
    m_pods = std::move(kept);
    m_seen.clear(); // an entry's settings are in its status (its budget, its volume)
    setBusy(m_runsBusy);
    if (any)
        m_timer.start();
    else
        m_timer.stop();
}

RunPod *RunPodModel::manager(const QString &name) const {
    const auto found = m_pods.find(name);
    return found == m_pods.end() ? nullptr : found->second.get();
}

QJsonObject RunPodModel::podStatus(const QString &name) const {
    if (const auto seen = m_seen.find(name); seen != m_seen.end())
        return seen->second;
    RunPod *pod = manager(name);
    return pod ? m_seen[name] = pod->status() : QJsonObject();
}

void RunPodModel::say(const QString &text) {
    m_message = text;
    emit messageChanged();
}

QVariantMap RunPodModel::status(const QString &name) const {
    RunPod *pod = manager(name);
    if (!pod)
        return {};
    const QJsonObject s = podStatus(name);
    const QString state = s.value("state").toString();
    const bool up = state == QLatin1String("ready") || state == QLatin1String("starting");
    QString line;
    if (up) {
        line = tr("%1 · %2 per hour · %3 · %4 so far")
                   .arg(state == QLatin1String("ready") ? s.value("gpu").toString() : tr("Starting %1").arg(s.value("gpu").toString()),
                        moneyText(s.value("price_per_hour").toDouble()), duration(qint64(s.value("elapsed_s").toDouble())), moneyText(s.value("cost_usd").toDouble()));
        if (s.value("budget_usd").toDouble() > 0)
            line += tr(" of %1").arg(moneyText(s.value("budget_usd").toDouble()));
        if (s.contains(QLatin1String("idle_in_s")))
            line += tr(" · stops after %1 idle").arg(duration(qint64(s.value("idle_in_s").toDouble())));
        if (!s.value("helper_warning").toString().isEmpty())
            line += tr(" · warning: the pod may not end itself (%1)").arg(s.value("helper_warning").toString());
    } else if (!s.value("end_reason").toString().isEmpty()) {
        const QString why = s.value("end_reason").toString();
        line = tr("No pod running. The last one ended (%1) and cost %2.")
                   .arg(why == QLatin1String("idle") ? tr("idle") : why == QLatin1String("budget") ? tr("budget reached") : why == QLatin1String("lost") ? tr("RunPod lost it") : tr("stopped"),
                        moneyText(s.value("last_cost_usd").toDouble()));
    } else {
        line = tr("No pod running.");
    }
    return QVariantMap{{"state", state}, {"busy", pod->busy()}, {"up", up}, {"line", line}, {"cost", s.value("cost_usd").toDouble()},
                       {"statusText", state == QLatin1String("ready") ? tr("Running · %1").arg(moneyText(s.value("cost_usd").toDouble()))
                                      : state == QLatin1String("starting") ? tr("Starting…") : QString()},
                       {"budget", s.value("budget_usd").toDouble()}, {"ended", !up && !s.value("end_reason").toString().isEmpty()},
                       {"problem", s.value("state_problem").toString()}, {"cleanup", s.value("pending_cleanup").toBool() || state == QLatin1String("creating")}};
}

QString RunPodModel::podLine(const QString &name) const {
    for (const ProviderInstance &instance : m_instances())
        if (instance.name == name && instance.type == QLatin1String("runpod"))
            return podLine(instance);
    return {};
}

QString RunPodModel::podLine(const ProviderInstance &instance) const {
    const RunPodSettings settings = RunPodSettings::fromInstance(instance);
    // The catalog's prices hold for the cloud it was asked for.
    const bool catalogFits = !m_catalog.isEmpty() && m_gpusAsked.section(QLatin1Char('\n'), 1) == settings.cloud;
    QStringList parts;
    const QJsonObject s = podStatus(instance.name);
    if (podIsUp(s)) {
        const RunPodGpu *gpu = gpuIn(m_catalog, s.value("gpu_id").toString());
        const QString name = s.value("gpu").toString();
        if (!name.isEmpty()) // a pod still starting may not know its GPU yet
            parts << (gpu && gpu->memoryGb > 0 ? tr("%1 %2 GB").arg(name).arg(gpu->memoryGb) : name);
        if (!settings.dataCenter.isEmpty()) // Any: where RunPod placed the pod is not recorded
            parts << settings.dataCenter;
        const double rate = s.value("price_per_hour").toDouble();
        if (rate > 0)
            parts << tr("%1/h").arg(moneyText(rate));
        parts << tr("up %1").arg(duration(qint64(s.value("elapsed_s").toDouble())));
        const double budget = s.value("budget_usd").toDouble(), cost = s.value("cost_usd").toDouble();
        if (budget > 0) {
            const double left = std::max(0.0, budget - cost);
            parts << (rate > 0 ? tr("%1 of %2 left (about %3)").arg(moneyText(left), moneyText(budget), duration(qint64(left / rate * 3600)))
                               : tr("%1 of %2 left").arg(moneyText(left), moneyText(budget)));
        }
        if (s.contains(QLatin1String("idle_in_s")))
            parts << tr("idle stop in %1").arg(duration(qint64(s.value("idle_in_s").toDouble())));
        return parts.join(QStringLiteral(" · "));
    }
    const RunPodGpu *first = settings.gpus.isEmpty() ? nullptr : gpuIn(m_catalog, settings.gpus.first());
    if (settings.gpus.isEmpty())
        parts << tr("no GPU chosen");
    else
        parts << (first && first->memoryGb > 0 ? tr("%1 %2 GB").arg(first->name).arg(first->memoryGb) : first ? first->name : settings.gpus.first())
                     + (settings.gpus.size() > 1 ? QStringLiteral(" +%1").arg(settings.gpus.size() - 1) : QString());
    parts << (settings.dataCenter.isEmpty() ? tr("any data center") : settings.dataCenter);
    parts << (settings.cloud.compare(QLatin1String("COMMUNITY"), Qt::CaseInsensitive) == 0 ? tr("Community") : tr("Secure"));
    if (first && catalogFits && first->pricePerHour > 0)
        parts << tr("about %1/h").arg(moneyText(first->pricePerHour));
    parts << (settings.volumeId.isEmpty() ? tr("no volume") : tr("volume %1").arg(settings.volumeId));
    parts << (settings.budgetUsd > 0 ? tr("%1 a session at most").arg(moneyText(settings.budgetUsd)) : tr("no budget limit"));
    return parts.join(QStringLiteral(" · "));
}

QVariantMap RunPodModel::group() const {
    int running = 0;
    double rate = 0, cost = 0;
    bool held = false;
    for (const ProviderInstance &instance : m_instances()) {
        if (instance.type != QLatin1String("runpod"))
            continue;
        if (RunPod *pod = manager(instance.name)) {
            const QJsonObject s = podStatus(instance.name);
            if (podIsUp(s)) {
                ++running;
                rate += s.value("price_per_hour").toDouble();
                cost += s.value("cost_usd").toDouble();
            }
            held = held || pod->busy() || podRecorded(s);
        } else {
            held = held || loadRunPodState(instance.name, m_options.statePath).recorded();
        }
    }
    QString badge;
    if (running == 1)
        badge = tr("1 pod running · %1 so far").arg(moneyText(cost));
    else if (running > 1)
        badge = tr("%1 pods running · %2/h · %3 so far").arg(running).arg(moneyText(rate), moneyText(cost));
    return QVariantMap{{"running", running}, {"badge", badge}, {"held", held}};
}

QVariantList RunPodModel::volumes() const {
    QVariantList volumes;
    QMap<QString, int> volumeAt; // volume id -> its place in `volumes`
    for (const ProviderInstance &instance : m_instances()) {
        if (instance.type != QLatin1String("runpod"))
            continue;
        const RunPodSettings settings = RunPodSettings::fromInstance(instance);
        if (settings.volumeId.isEmpty())
            continue;
        if (const auto at = volumeAt.constFind(settings.volumeId); at != volumeAt.cend()) { // two entries on one volume
            QVariantMap volume = volumes.at(*at).toMap();
            volume["usedBy"] = volume.value("usedBy").toStringList() << instance.name;
            volumes[*at] = volume;
            continue;
        }
        volumeAt.insert(settings.volumeId, int(volumes.size()));
        volumes.append(QVariantMap{{"id", settings.volumeId}, {"dataCenter", settings.dataCenter}, {"usedBy", QStringList{instance.name}}});
    }
    return volumes;
}

void RunPodModel::prepareStart(const QString &name) {
    RunPod *pod = manager(name);
    if (!pod)
        return;
    m_questionState = QStringLiteral("loading");
    m_question.clear();
    emit questionChanged();
    m_questionFor = name;
    m_questionSettings = pod->instance().settings;
    pod->quote([this, name](const Result<RunPodQuote> &quote) {
        m_quote = quote ? std::optional<RunPodQuote>(quote.value()) : std::nullopt;
        m_questionState = quote ? QStringLiteral("ready") : QStringLiteral("failed");
        m_question = quote ? quote->text : quote.errors().first().message;
        if (const QString others = othersRunning(name); quote && !others.isEmpty())
            m_question += QStringLiteral("\n\n") + others;
        emit questionChanged();
    });
}

QString RunPodModel::othersRunning(const QString &name) const {
    QStringList running;
    double rate = 0;
    QString first; // the first in list order of this entry and the ones that run: Automatic tries it first
    for (const ProviderInstance &instance : m_instances()) {
        if (instance.type != QLatin1String("runpod"))
            continue;
        if (instance.name == name) {
            if (first.isEmpty())
                first = name;
            continue;
        }
        const QJsonObject s = podStatus(instance.name);
        if (!podIsUp(s))
            continue;
        running << instance.name;
        rate += s.value("price_per_hour").toDouble();
        if (first.isEmpty())
            first = instance.name;
    }
    if (running.isEmpty())
        return {};
    const QString who = running.size() == 1 ? tr("%1 is running too (%2/h): both bill.").arg(running.first(), moneyText(rate))
                                            : tr("%1 are running too (%2/h together): all of them bill.").arg(running.join(QStringLiteral(", ")), moneyText(rate));
    const QString where = first == name ? tr("Automatic sends image work to %1 first (it is higher in the list); the others get the workflows set to them.").arg(name)
                                        : tr("Automatic sends image work to %1 first (it is higher in the list); this pod gets the workflows set to %2.").arg(first, name);
    return who + QLatin1Char(' ') + where;
}

void RunPodModel::cancelStart() {
    m_questionFor.clear();
    m_quote.reset();
    m_questionState.clear();
    m_question.clear();
    emit questionChanged();
}

void RunPodModel::loadGpus(const QString &name) {
    RunPod *pod = manager(name);
    if (!pod)
        return;
    m_gpusState = QStringLiteral("loading");
    m_gpusAsked = pod->apiKey() + QLatin1Char('\n') + RunPodSettings::fromInstance(pod->instance()).cloud;
    emit gpusChanged();
    pod->gpus([this, name](const Result<QList<RunPodGpu>> &list) {
        if (!list && m_pickerFor.isEmpty()) { // the picker open keeps what it has; the row shows the failure
            m_gpus.clear();
            m_catalog.clear();
        }
        if (!list) {
            m_gpusState = QStringLiteral("failed");
            say(list.errors().first().message);
            emit gpusChanged();
            emit dataCentersChanged();
            return;
        }
        m_gpus.clear();
        m_catalog.clear();
        m_gpusState.clear();
        m_catalog = list.value();
        for (const RunPodGpu &gpu : list.value())
            m_gpus.append(QVariantMap{{"id", gpu.id}, {"name", gpu.name}, {"memoryGb", gpu.memoryGb}, {"price", gpu.pricePerHour},
                                      {"priceText", tr("%1 per hour").arg(moneyText(gpu.pricePerHour))}, {"availability", gpu.availability}});
        emit gpusChanged();
        emit dataCentersChanged();
        if (!m_pickerFor.isEmpty())
            m_picker.reload(catalogFor(m_pickerFor));
        // A new instance starts with a sensible GPU, so key and Start is the whole setup; once only, so a list cleared on purpose stays empty.
        RunPod *pod = manager(name);
        if (pod && RunPodSettings::fromInstance(pod->instance()).gpus.isEmpty() && !m_defaulted.contains(name)) {
            m_defaulted.insert(name);
            if (const QString id = defaultRunPodGpu(list.value()); !id.isEmpty())
                emit defaultGpuChosen(name, id);
        }
    });
}

QString RunPodModel::defaultGpu() const {
    ProviderInstance fresh; // a new entry: the default account's key
    fresh.type = QStringLiteral("runpod");
    const QString key = runPodKeyFor(fresh, m_options.secretsPath);
    if (key.isEmpty() || !m_gpusState.isEmpty() || m_gpusAsked != key + QLatin1Char('\n') + RunPodSettings().cloud)
        return {};
    return defaultRunPodGpu(m_catalog);
}

void RunPodModel::ensureGpus(const QString &name) {
    RunPod *pod = manager(name);
    const QString key = pod ? pod->apiKey() : QString();
    if (!pod || key.isEmpty() || m_gpusState == QLatin1String("loading"))
        return;
    if (m_dcAsked != key && m_dcState != QLatin1String("loading"))
        loadDataCenters(name); // the data centers hold for the key only: any cloud
    if (m_gpusAsked == key + QLatin1Char('\n') + RunPodSettings::fromInstance(pod->instance()).cloud)
        return; // loaded, or failed, for this key and cloud: the refresh asks again
    loadGpus(name);
}

void RunPodModel::loadDataCenters(const QString &name) {
    RunPod *pod = manager(name);
    if (!pod)
        return;
    m_dcState = QStringLiteral("loading");
    m_dcAsked = pod->apiKey();
    emit dataCentersChanged();
    pod->dataCenters([this](const Result<QList<RunPodDataCenter>> &list) {
        if (!list) {
            m_dcState = QStringLiteral("failed");
            m_dcMessage = list.errors().first().message;
            if (m_pickerFor.isEmpty())
                m_dataCenters.clear();
        } else {
            m_dcState.clear();
            m_dcMessage.clear();
            m_dataCenters = list.value();
        }
        emit dataCentersChanged();
        emit gpusChanged(); // the stock a row's GPU line may show
        if (!m_pickerFor.isEmpty())
            m_picker.reload(catalogFor(m_pickerFor));
    });
}

const RunPodDataCenter *RunPodModel::dataCenterOf(const QString &name) const {
    RunPod *pod = manager(name);
    return pod ? findDataCenter(m_dataCenters, RunPodSettings::fromInstance(pod->instance()).dataCenter) : nullptr;
}

QList<RunPodGpu> RunPodModel::catalogFor(const QString &name) const { return gpusAt(m_catalog, dataCenterOf(name)); }

QString RunPodModel::pickerProblem() const {
    QStringList problems;
    if (m_gpusState == QLatin1String("failed"))
        problems << m_message;
    if (m_dcState == QLatin1String("failed"))
        problems << m_dcMessage;
    return problems.join(QLatin1Char(' '));
}

void RunPodModel::refreshPicker(const QString &name) {
    if (RunPod *pod = manager(name); !pod || pod->apiKey().isEmpty())
        return;
    if (m_gpusState != QLatin1String("loading"))
        loadGpus(name);
    if (m_dcState != QLatin1String("loading"))
        loadDataCenters(name);
}

void RunPodModel::closePicker() { m_pickerFor.clear(); }

void RunPodModel::openDataCenterPicker(const QString &name, bool volumeOnly) {
    RunPod *pod = manager(name);
    if (!pod)
        return;
    const RunPodSettings settings = RunPodSettings::fromInstance(pod->instance());
    m_dcPicker.open(m_dataCenters, m_catalog, settings.gpus, settings.dataCenter, volumeOnly);
}

bool RunPodModel::dataCenterHoldsVolumes(const QString &name) const {
    const RunPodDataCenter *dc = dataCenterOf(name);
    return !dc || dc->supportsVolumes(); // not listed (or not loaded): RunPod is asked and says
}

QString RunPodModel::dataCenterLine(const QString &name) const {
    RunPod *pod = manager(name);
    if (!pod)
        return {};
    const RunPodSettings settings = RunPodSettings::fromInstance(pod->instance());
    if (settings.dataCenter.isEmpty())
        return tr("Any data center: RunPod places the pod where a chosen GPU is free");
    const RunPodDataCenter *dc = findDataCenter(m_dataCenters, settings.dataCenter);
    if (!dc)
        return m_dcState == QLatin1String("loading") ? tr("%1 · asking RunPod about it…").arg(settings.dataCenter) : settings.dataCenter;
    QStringList parts{dc->id};
    parts << (dc->regionText().isEmpty() ? dc->name : tr("%1, %2").arg(dc->name, dc->regionText()));
    if (const QString stock = RunPodDataCenterPicker::stockHint(*dc, m_catalog, settings.gpus); !stock.isEmpty())
        parts << stock;
    return parts.join(QStringLiteral(" · "));
}

QString RunPodModel::dataCenterProblem(const QString &name) const {
    RunPod *pod = manager(name);
    if (!pod)
        return {};
    const RunPodSettings settings = RunPodSettings::fromInstance(pod->instance());
    if (settings.dataCenter.isEmpty() || m_dataCenters.isEmpty())
        return {};
    const RunPodDataCenter *dc = findDataCenter(m_dataCenters, settings.dataCenter);
    if (!dc)
        return tr("RunPod does not list the data center %1 now. A start asks for it anyway.").arg(settings.dataCenter);
    if (!settings.gpus.isEmpty() && outOfStock(dc, settings.gpus).size() == settings.gpus.size())
        return tr("None of your GPUs shows stock in %1 now; a start tries them anyway, in your order. Another data center or other GPUs may start sooner.").arg(dc->id);
    return {};
}

QString RunPodModel::gpuSummary(const QString &name) const {
    RunPod *pod = manager(name);
    return pod ? RunPodGpuPicker::summary(RunPodSettings::fromInstance(pod->instance()).gpus, m_catalog) : QString();
}

void RunPodModel::openPicker(const QString &name) {
    if (RunPod *pod = manager(name)) {
        m_pickerFor = name;
        m_picker.open(catalogFor(name), RunPodSettings::fromInstance(pod->instance()).gpus);
    }
}

QString RunPodModel::startSummary(const QString &name) const {
    RunPod *pod = manager(name);
    if (!pod)
        return {};
    const RunPodSettings settings = RunPodSettings::fromInstance(pod->instance());
    QStringList gpus;
    for (const QString &id : settings.gpus) {
        const auto found = std::find_if(m_gpus.cbegin(), m_gpus.cend(), [&](const QVariant &gpu) { return gpu.toMap().value("id").toString() == id; });
        gpus << (found == m_gpus.cend() ? id : tr("%1 at %2").arg(found->toMap().value("name").toString(), found->toMap().value("priceText").toString()));
    }
    if (gpus.isEmpty())
        return {};
    QString line = gpus.first();
    if (gpus.size() > 1)
        line += tr(" (if it is taken: %1)").arg(gpus.mid(1).join(QStringLiteral(", ")));
    return settings.budgetUsd > 0 ? tr("%1 · ends at %2 or after %n idle minutes", "", settings.idleMinutes).arg(line, moneyText(settings.budgetUsd))
                                  : tr("%1 · no budget · ends after %n idle minutes", "", settings.idleMinutes).arg(line);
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
    // Only the question that was shown, for this instance, and not withdrawn by an edit, is a yes.
    const std::optional<RunPodQuote> shown = m_questionFor == name ? m_quote : std::nullopt;
    cancelStart();
    if (!shown)
        return;
    if (RunPod *pod = manager(name); pod && !pod->busy()) {
        m_fugueLines[name].clear(); // the log shows this start's lines
        m_liveFugue.erase(name);
        say(tr("Starting the pod."));
        pod->start([this](const Result<QJsonObject> &result) { finished(result); }, shown);
    }
}

bool RunPodModel::podRunning() const {
    for (const auto &entry : m_pods)
        if (loadRunPodState(entry.first).recorded() || entry.second->busy()) // a pod, or a start that may have made one
            return true;
    return false;
}

// Quitting ends a pod that is still starting (its start cannot go on without this process), so the window offers no "keep it running" for it.
bool RunPodModel::podStarting() const {
    for (const auto &entry : m_pods) {
        const QString state = loadRunPodState(entry.first).state;
        if (entry.second->busy() || state == QLatin1String("starting") || state == QLatin1String("creating"))
            return true;
    }
    return false;
}

QString RunPodModel::podRunningText() const {
    double rate = 0, cost = 0;
    bool any = false;
    for (const auto &entry : m_pods) {
        const QJsonObject s = entry.second->status();
        if (s.value("state").toString() == QLatin1String("ready") || s.value("state").toString() == QLatin1String("starting")) {
            any = true;
            rate += s.value("price_per_hour").toDouble();
            cost += s.value("cost_usd").toDouble();
        }
    }
    return any ? tr("A RunPod pod is running (%1 per hour, %2 so far).").arg(moneyText(rate), moneyText(cost)) : tr("A RunPod pod is being started.");
}

// A start that is under way settles first (bounded: 150 s), then whatever it left is stopped.
void RunPodModel::settleThenStop(RunPod *pod, int waitedMs, std::function<void(const Result<QJsonObject> &)> done) {
    if (pod->busy() && waitedMs < 150000)
        return void(QTimer::singleShot(500, this, [this, pod, waitedMs, done] { settleThenStop(pod, waitedMs + 500, done); }));
    if (loadRunPodState(pod->instance().name).active())
        return pod->stop(done);
    pod->cleanUp(done);
}

void RunPodModel::stopAll() {
    if (m_stopping)
        return;
    auto left = std::make_shared<int>(0);
    auto failed = std::make_shared<bool>(false);
    for (const auto &entry : m_pods)
        if (loadRunPodState(entry.first).recorded() || entry.second->busy())
            ++*left;
    if (*left == 0)
        return QTimer::singleShot(0, this, [this] { emit allStopped(true); });
    m_stopping = true;
    m_stopError.clear();
    emit stoppingChanged();
    for (const auto &entry : m_pods) {
        if (!(loadRunPodState(entry.first).recorded() || entry.second->busy()))
            continue;
        settleThenStop(entry.second.get(), 0, [this, left, failed](const Result<QJsonObject> &result) {
            if (!result) {
                *failed = true;
                m_stopError = result.errors().first().message;
            }
            if (--*left == 0) {
                m_stopping = false;
                emit stoppingChanged();
                emit allStopped(!*failed);
            }
        });
    }
}

void RunPodModel::cleanUp(const QString &name) {
    if (RunPod *pod = manager(name))
        pod->cleanUp([this](const Result<QJsonObject> &result) { finished(result); });
}

void RunPodModel::stop(const QString &name) {
    if (RunPod *pod = manager(name))
        pod->stop([this](const Result<QJsonObject> &result) { finished(result); });
}

RunPodHttp *RunPodModel::http() {
    if (m_http)
        return m_http;
    if (!m_ownHttp)
        m_ownHttp = makeRunPodHttp();
    return m_ownHttp.get();
}

void RunPodModel::replaceKey(const QString &text) {
    const QString key = text.trimmed();
    if (key.isEmpty() || m_keyChecking)
        return;
    QList<std::pair<QString, QString>> pods; // {instance, pod id} of each pod that is recorded
    for (const ProviderInstance &instance : m_instances()) {
        if (instance.type != QLatin1String("runpod"))
            continue;
        const RunPodState state = loadRunPodState(instance.name, m_options.statePath);
        if (!state.recorded())
            continue;
        if (state.podId.isEmpty()) { // a start that may have made a pod: nothing to ask RunPod about yet
            emit keyReplaced(tr("The pod for %1 is still being made, so the key cannot be checked against it. Try again in a moment.").arg(instance.name));
            return;
        }
        pods.append({instance.name, state.podId});
    }
    m_keyChecking = true;
    emit keyCheckChanged();
    checkKey(key, pods, ++m_keyAsk);
}

void RunPodModel::checkKey(const QString &key, QList<std::pair<QString, QString>> pods, quint64 ask) {
    if (pods.isEmpty()) {
        const Errors saved = RunPodSecrets(m_options.secretsPath).setApiKey(key);
        keyDone(ask, saved.isEmpty() ? QString() : saved.first().message);
        return;
    }
    const std::pair<QString, QString> next = pods.takeFirst();
    const QString name = next.first, podId = next.second;
    const QUrl url(RunPod::apiBase() + QStringLiteral("/pods/") + QString::fromLatin1(QUrl::toPercentEncoding(podId)));
    http()->send("GET", url, {}, key.toUtf8(), [this, key, pods, ask, name](const RunPodReply &reply) {
        if (ask != m_keyAsk)
            return;
        if (reply.status == 200)
            return checkKey(key, pods, ask);
        if (reply.status == 401)
            return keyDone(ask, tr("RunPod refused this key. The old key is kept."));
        if (reply.status == 403 || reply.status == 404)
            return keyDone(ask, tr("This key can't see the running pod %1, so Fugue couldn't stop it with it. Stop the pod first, or use a key from the same account.").arg(name));
        keyDone(ask, reply.status == 0 ? tr("RunPod did not answer (%1), so the key was not checked. The old key is kept.").arg(runPodDetail(reply))
                                       : tr("RunPod answered HTTP %1 when the key was checked. The old key is kept.").arg(reply.status));
    });
}

void RunPodModel::keyDone(quint64 ask, const QString &problem) {
    if (ask != m_keyAsk)
        return;
    m_keyChecking = false;
    emit keyCheckChanged();
    emit keyReplaced(problem);
}

void RunPodModel::createVolume(const QString &name, int sizeGb, const QString &dataCenter) {
    RunPod *pod = manager(name);
    if (!pod)
        return;
    if (m_volumeBusy)
        return;
    m_volumeBusy = true;
    emit questionChanged();
    say(tr("Making the volume."));
    const RunPodDataCenter *listed = findDataCenter(m_dataCenters, dataCenter);
    pod->createVolume(sizeGb, listed ? listed->id : dataCenter.trimmed(), [this, name](const Result<QJsonObject> &result) {
        m_volumeBusy = false;
        emit questionChanged();
        finished(result);
        if (result)
            emit volumeCreated(name, result->value("volume_id").toString(), result->value("data_center").toString());
    });
}

// --- the log view ---------------------------------------------------------------------

void RunPodModel::progressedInPlace(const QString &name, const QString &line) {
    const QDateTime now = QDateTime::currentDateTimeUtc();
    QList<std::pair<QDateTime, QString>> &kept = m_fugueLines[name];
    if (m_liveFugue.count(name) && !kept.isEmpty()) {
        kept.last().second = line;
        if (m_logName == name)
            m_logLines.updateLive(kept.last().first, line);
        return;
    }
    kept.append({now, line});
    m_liveFugue.insert(name);
    if (m_logName == name)
        m_logLines.addLive(now, line);
}

void RunPodModel::progressed(const QString &name, const QString &line) {
    m_liveFugue.erase(name);
    const QDateTime now = QDateTime::currentDateTimeUtc();
    m_fugueLines[name].append({now, line});
    if (m_logName == name)
        m_logLines.add(now, QStringLiteral("fugue"), line);
}

QString RunPodModel::logState() const {
    if (m_logName.isEmpty())
        return {};
    const QJsonObject s = podStatus(m_logName);
    if (!podIsUp(s))
        return QStringLiteral("ended");
    if (s.value("pod_id").toString().isEmpty())
        return QStringLiteral("pending");
    return m_log && m_log->state() != QString() ? m_log->state() : QStringLiteral("connecting");
}

QString RunPodModel::logProblem() const { return m_log ? m_log->problem() : QString(); }

void RunPodModel::openLog(const QString &name) {
    RunPod *pod = manager(name);
    if (!pod)
        return;
    closeLog();
    m_logName = name;
    m_logLines.clear();
    for (const auto &line : m_fugueLines[name])
        m_logLines.add(line.first, QStringLiteral("fugue"), line.second);
    RunPodLog::Options options;
    options.apiBase = RunPod::apiBase();
    options.apiKey = [owner = QPointer<RunPod>(pod), instance = pod->instance(), path = m_options.secretsPath] {
        return owner ? owner->apiKey() : runPodKeyFor(instance, path); // the key of the account the pod was made with
    };
    options.timeScale = m_logScale;
    m_log = std::make_unique<RunPodLog>(options, m_logFactory);
    connect(m_log.get(), &RunPodLog::line, this, [this](const RunPodLogLine &line) { m_logLines.add(line.time, line.source, line.text); });
    connect(m_log.get(), &RunPodLog::stateChanged, this, &RunPodModel::logChanged);
    emit logChanged();
    logSync();
}

void RunPodModel::closeLog() {
    if (m_logName.isEmpty())
        return;
    m_log.reset(); // its destructor ends the connection
    m_logName.clear();
    m_logPod.clear();
    emit logChanged();
}

// Starts the stream once the pod has an id, ends it when the pod is gone; the one-second tick calls it.
void RunPodModel::logSync() {
    if (m_logName.isEmpty() || !m_log)
        return;
    const QString before = logState();
    const QJsonObject s = podStatus(m_logName);
    const QString podId = s.value("pod_id").toString();
    if (!podIsUp(s) || podId.isEmpty()) {
        if (m_log->running())
            m_log->stop();
        m_logPod.clear();
    } else if (podId != m_logPod) {
        m_logPod = podId;
        m_log->start(podId);
    }
    if (logState() != before)
        emit logChanged();
}

} // namespace fugue
