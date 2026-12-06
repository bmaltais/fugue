#include "run/run_on_model.h"

#include <QDateTime>
#include <QFileInfo>

#include <algorithm>

#include "canvas/canvas_model.h"
#include "engine/helper_provider.h"
#include "engine/links.h"
#include "engine/paths.h"
#include "engine/providers.h"
#include "engine/runpod.h"
#include "engine/settings.h"

namespace fugue {

namespace {

QString stateText(const QString &state) {
    if (state == QLatin1String("ready"))
        return RunOnModel::tr("ready");
    if (state == QLatin1String("not_running"))
        return RunOnModel::tr("not running");
    if (state == QLatin1String("not_answering"))
        return RunOnModel::tr("not answering");
    return {};
}

// The place badge's kind (canvas/PlaceBadge.qml): this machine, a paired host, or a service off it.
QString placeOf(const QString &kind) {
    if (kind == QLatin1String("host"))
        return QStringLiteral("host");
    if (kind == QLatin1String("runpod") || kind == QLatin1String("cloud"))
        return QStringLiteral("cloud");
    return QStringLiteral("local");
}

// The header mark's kind: as placeOf, but a model server on another machine of the network is a `server`, not this computer.
QString markOf(const QString &kind) {
    return kind == QLatin1String("server") ? QStringLiteral("host") : placeOf(kind);
}

} // namespace

RunOnModel::RunOnModel(CanvasModel *canvas, InstancesFn instances, MakeProvider make, QObject *parent)
    : QObject(parent), m_canvas(canvas), m_instances(std::move(instances)), m_make(std::move(make)) {
    connect(this, &RunOnModel::defaultChanged, canvas, &CanvasModel::inheritedPinChanged);
    connect(canvas, &CanvasModel::edited, this, &RunOnModel::syncWorkflow);
    connect(canvas, &CanvasModel::documentReset, this, &RunOnModel::syncWorkflow);
    m_workflow = canvas->document().graph.runOn;
    m_default = computerRunOn(currentSettings().runOn, this->instances());
    syncAutomatic();
}

void RunOnModel::syncDefault() {
    forgetCandidates();
    const ComputerRunOn now = computerRunOn(currentSettings().runOn, instances());
    if (now.target == m_default.target && now.missing == m_default.missing)
        return;
    const bool moved = now.target != m_default.target;
    m_default = now;
    ++m_revision;
    emit changed();
    emit summaryChanged();
    if (moved && m_workflow.isEmpty())
        emit workflowChanged(); // Get ready counts the models by it
    if (moved)
        emit defaultChanged();
}

bool RunOnModel::canSetDefault() const {
    if (m_workflow.isEmpty() || m_workflow == m_default.target)
        return false;
    const QList<RunTarget> targets = workflowTargets(candidates());
    return std::any_of(targets.cbegin(), targets.cend(), [this](const RunTarget &target) { return target.name == m_workflow; });
}

QList<ProviderInstance> RunOnModel::instances() const {
    if (m_instances)
        return m_instances();
    const Result<QList<ProviderInstance>> loaded = loadProviderInstances(providersPath());
    return loaded.ok() ? loaded.value() : QList<ProviderInstance>();
}

QString RunOnModel::stateOf(const Candidate &candidate) const {
    if (!m_asked && !(candidate.instance.type == QLatin1String("runpod") && candidate.instance.address.isEmpty()))
        return QStringLiteral("unknown"); // not asked yet: no claim
    return targetState(candidate);
}

// The candidates of now: the instances as providers.json has them, each with what it last answered (by name and address).
// The files the candidates are made from: providers.json, what paired helpers last said, the pods. Their sizes and times, so the badges
// and the run bar follow a change made in Settings, by pairing or by a pod start or stop, without waiting for a menu to open.
static QString filesStamp() {
    QString stamp;
    for (const QString &path : {providersPath(), stateDir() + QStringLiteral("/paired_helpers.json"), runPodStatePath()}) {
        const QFileInfo info(path);
        stamp += info.exists() ? QString::number(info.size()) + QLatin1Char('@') + QString::number(info.lastModified().toMSecsSinceEpoch()) : QStringLiteral("-");
        stamp += QLatin1Char(';');
    }
    return stamp;
}

QList<Candidate> RunOnModel::candidates() const {
    const QString stamp = m_instances ? QString() : filesStamp(); // a test's own instances have no files
    if (m_candidatesValid && stamp == m_candidatesStamp)
        return m_candidatesMade;
    m_candidatesStamp = stamp;
    QList<Candidate> now;
    for (const ProviderInstance &instance : instances()) {
        Candidate candidate;
        candidate.instance = instance;
        candidate.description = Result<Description>(makeError(QStringLiteral("provider_unreachable"), QStringLiteral("Not asked.")));
        for (const Candidate &asked : m_candidates)
            if (asked.instance.name == instance.name && asked.instance.address == instance.address && asked.instance.type == instance.type) {
                candidate.description = asked.description;
                candidate.remembered = asked.remembered;
            }
        if (!candidate.remembered && isPairedHelper(instance))
            candidate.remembered = rememberedPairedHelper(instance);
        now.append(candidate);
    }
    m_candidatesMade = now;
    m_candidatesValid = true;
    return now;
}

void RunOnModel::syncAutomatic() {
    QSet<QString> automatic;
    const Document whole = m_canvas->document();
    for (auto it = whole.graph.nodes.cbegin(); it != whole.graph.nodes.cend(); ++it)
        if (whole.hasAutomaticPin(it.key()))
            automatic.insert(it.key());
    if (automatic != m_automatic) {
        m_automatic = automatic;
        ++m_revision;
        emit changed();
    }
}

QString RunOnModel::ownPin(const QString &node, const QString &pin, int) const {
    if (pin.isEmpty() || choice().isEmpty() || m_canvas->inGroup() || !m_automatic.contains(node))
        return pin;
    return {};
}

void RunOnModel::syncWorkflow() {
    syncAutomatic();
    const QString now = m_canvas->document().graph.runOn;
    const bool moved = now != m_workflow;
    if (moved) {
        m_workflow = now;
        ++m_revision;
        emit changed();
    }
    emit summaryChanged(); // a pin, a group's pin or an undo changes the count the run bar shows (after the choice is read)
    if (moved)
        emit workflowChanged();
}

void RunOnModel::refresh(bool force) {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    syncDefault(); // providers.json or settings.json may have changed since the menu last opened
    if (m_asking || (!force && m_asked && now - m_askedAt < 30000))
        return;
    m_asking = true;
    const int ticket = ++m_ticket;
    emit changed();
    describeCandidates(instances(), [this, ticket](QList<Candidate> answered) {
        if (ticket != m_ticket)
            return;
        m_candidates = answered;
        forgetCandidates();
        m_asked = true;
        m_asking = false;
        m_askedAt = QDateTime::currentMSecsSinceEpoch();
        ++m_revision;
        emit changed();
        emit summaryChanged();
    }, m_make);
}

QString RunOnModel::targetText(const QString &target) const {
    if (target.isEmpty() || target == QLatin1String("auto"))
        return tr("Automatic");
    if (target == QLatin1String("local"))
        return tr("This computer");
    return target;
}

QString RunOnModel::workflowText() const {
    return following() ? tr("%1 (your default)").arg(targetText(m_default.target)) : targetText(m_workflow);
}

QString RunOnModel::workflowState() const {
    const QString where = choice();
    if (where.isEmpty() || where == QLatin1String("local"))
        return QStringLiteral("ready");
    for (const Candidate &candidate : candidates())
        if (candidate.instance.name == where)
            return stateOf(candidate);
    return QStringLiteral("not_answering"); // a name providers.json no longer has
}

bool RunOnModel::askedToStartPod(const QString &value) {
    static const QString prefix = QStringLiteral("start:");
    if (!value.startsWith(prefix))
        return false;
    emit startPodRequested(value.mid(prefix.size()));
    return true;
}

// "Start pod: X" for each RunPod instance with no pod up (spec 8.12): a run never starts one, so the place that says "not running" offers
// the action. It opens the instance's Start (Settings > Providers), whose question shows the GPU and the price before anything is spent.
QVariantList RunOnModel::podStartEntries(const QStringList &only) const {
    QVariantList entries;
    for (const Candidate &candidate : candidates())
        if ((only.isEmpty() || only.contains(candidate.instance.name)) && candidate.instance.enabled && candidate.instance.type == QLatin1String("runpod") && stateOf(candidate) == QLatin1String("not_running")) {
            if (entries.isEmpty())
                entries.append(QVariantMap{{"separator", true}, {"enabled", false}});
            entries.append(QVariantMap{{"text", tr("Start pod: %1\u2026").arg(candidate.instance.name)},
                                       {"value", QStringLiteral("start:") + candidate.instance.name}});
        }
    return entries;
}

QVariantList RunOnModel::workflowEntries() const {
    QVariantList entries;
    const QList<Candidate> all = candidates();
    for (const RunTarget &target : workflowTargets(all)) {
        const QString value = target.kind == QLatin1String("auto") ? QStringLiteral("auto") : target.name;
        QString state = target.state;
        if (target.kind == QLatin1String("host") || target.kind == QLatin1String("runpod"))
            for (const Candidate &candidate : all)
                if (candidate.instance.name == target.name)
                    state = stateOf(candidate);
        QVariantMap entry{{"text", targetText(value)}, {"value", value}, {"detail", stateText(state)},
                          {"checked", target.name == m_workflow}, {"dim", state == QLatin1String("not_running") || state == QLatin1String("not_answering")}};
        if (target.kind != QLatin1String("auto")) {
            entry.insert("place", placeOf(target.kind));
            entry.insert("placeHost", target.kind == QLatin1String("local") ? QString() : target.name);
        } else if (!m_default.target.isEmpty()) { // Automatic follows this computer's setting: the row says where that is
            entry.insert("text", tr("%1 (your default)").arg(targetText(m_default.target)));
            const QString kind = kindOfTarget(m_default.target);
            entry.insert("place", kind);
            entry.insert("placeHost", kind == QLatin1String("local") ? QString() : m_default.target);
        }
        entries.append(entry);
    }
    entries += podStartEntries();
    return entries;
}

void RunOnModel::setWorkflow(const QString &target) {
    if (askedToStartPod(target))
        return;
    const QString wanted = target == QLatin1String("auto") ? QString() : target;
    Document whole = m_canvas->document();
    if (whole.graph.runOn == wanted)
        return;
    whole.graph.runOn = wanted;
    m_canvas->commitWhole(whole, tr("Run on"));
    syncWorkflow();
}

void RunOnModel::makeDefault(const QStringList &nodes, const QString &target) {
    if (askedToStartPod(target))
        return;
    const QString wanted = target == QLatin1String("auto") ? QString() : target;
    Document whole = m_canvas->document();
    bool changed = whole.graph.runOn != wanted;
    whole.graph.runOn = wanted;
    if (!m_canvas->inGroup()) // the nodes that were pinned to it now follow it
        for (const QString &id : nodes) {
            const auto it = whole.graph.nodes.find(id);
            if (it != whole.graph.nodes.end() && !wanted.isEmpty() && it->provider == wanted) {
                it->provider.clear();
                changed = true;
            }
        }
    if (!changed)
        return;
    m_canvas->commitWhole(whole, tr("Run on"));
    syncWorkflow();
}

QVariantList RunOnModel::nodeEntries(const QStringList &nodes) const {
    QVariantList entries;
    const Document level = m_canvas->scopeDocument();
    QStringList placeable;
    for (const QString &id : nodes)
        if (!m_canvas->needsOf(id).isEmpty())
            placeable << id;
    const auto pinnedAll = [&](const QString &target) {
        return !placeable.isEmpty() && std::all_of(placeable.cbegin(), placeable.cend(), [&](const QString &id) {
            return level.graph.nodes.value(id).provider == target;
        });
    };
    entries.append(QVariantMap{{"text", tr("Workflow default (%1)").arg(targetText(choice()))}, {"value", QStringLiteral("auto")},
                               {"checked", pinnedAll(QString())}});
    QStringList pods; // the RunPod instances that could run these nodes, for their Start
    for (const Candidate &candidate : candidates()) {
        int can = 0;
        for (const QString &id : placeable)
            can += canRunAll(candidate, m_canvas->needsOf(id)) ? 1 : 0;
        if (can == 0 || !candidate.instance.enabled)
            continue;
        const QString kind = targetKind(candidate.instance);
        const QString state = stateOf(candidate);
        const QString detail = can < placeable.size() ? tr("%1 of %2 nodes").arg(can).arg(placeable.size()) : stateText(state);
        const bool local = kind == QLatin1String("local");
        QVariantMap entry{{"text", local ? tr("This computer (%1)").arg(candidate.instance.name) : candidate.instance.name},
                          {"value", candidate.instance.name}, {"detail", detail}, {"checked", pinnedAll(candidate.instance.name)},
                          {"dim", state == QLatin1String("not_running") || state == QLatin1String("not_answering")},
                          {"place", placeOf(kind)}};
        if (!local)
            entry.insert("placeHost", candidate.instance.name);
        entries.append(entry);
        if (candidate.instance.type == QLatin1String("runpod"))
            pods << candidate.instance.name;
    }
    if (!pods.isEmpty())
        entries += podStartEntries(pods);
    // Houdini's "Set As Default Scheduler": when the nodes are all pinned to one target other than the default, offer to make it the default.
    if (!m_canvas->inGroup() && !placeable.isEmpty()) {
        const QString first = level.graph.nodes.value(placeable.first()).provider;
        if (!first.isEmpty() && first != m_workflow && pinnedAll(first)) {
            entries.append(QVariantMap{{"separator", true}, {"enabled", false}});
            entries.append(QVariantMap{{"text", tr("Make %1 the workflow default").arg(targetText(first))},
                                       {"value", QStringLiteral("default:") + first}});
        }
    }
    if (m_asking) // the instances that have not answered yet are not listed: say so, and the rows are made again when they answer
        entries.append(QVariantMap{{"text", tr("Checking the other places…")}, {"value", QString()}, {"enabled", false}, {"dim", true}});
    return entries;
}

QVariantMap RunOnModel::pinNodes(const QStringList &nodes, const QString &target) {
    if (askedToStartPod(target))
        return QVariantMap{{"pinned", 0}, {"refused", 0}, {"text", QString()}};
    const QString wanted = target == QLatin1String("auto") ? QString() : target;
    Document level = m_canvas->scopeDocument();
    const Document before = level;
    const QList<Candidate> all = candidates();
    const PinOutcome outcome = fugue::pinNodes(level, nodes, wanted, all, [this](const QString &id) { return m_canvas->needsOf(id); });
    // A model pick's marker that pinNodes dropped is a change too: the pin it names becomes the person's own, and must be committed or the
    // next write that follows the picks takes it back.
    const auto marked = [](const Document &document, const QString &id) {
        return document.layout.value(QStringLiteral("nodes")).toObject().value(id).toObject().contains(QStringLiteral("host_pin"));
    };
    const bool changed = std::any_of(outcome.pinned.cbegin(), outcome.pinned.cend(), [&](const QString &id) {
        return level.graph.nodes.value(id).provider != before.graph.nodes.value(id).provider || marked(before, id) != marked(level, id);
    });
    if (changed)
        m_canvas->commit(level, tr("Run on"));
    QString text;
    if (!outcome.refused.isEmpty())
        text = outcome.pinned.isEmpty() ? tr("%1 cannot run the selected nodes.").arg(targetText(wanted))
                                        : tr("%1 nodes pinned, %2 cannot run on %3.").arg(outcome.pinned.size()).arg(outcome.refused.size()).arg(targetText(wanted));
    if (!text.isEmpty())
        emit message(text);
    ++m_revision;
    emit this->changed();
    emit summaryChanged();
    return QVariantMap{{"pinned", int(outcome.pinned.size())}, {"refused", int(outcome.refused.size())}, {"text", text}};
}

QString RunOnModel::effective(const QStringList &capabilities, const QString &pin) const {
    if (!pin.isEmpty())
        return pin;
    const QString where = choice();
    if (where.isEmpty())
        return {};
    const QStringList helper = helperCapabilities();
    const QList<Candidate> all = candidates();
    for (const QString &capability : capabilities)
        if (helper.contains(capability) && followsRunOn(all, where, capability))
            return where;
    return {};
}

QString RunOnModel::kindOfTarget(const QString &target) const {
    if (target.isEmpty() || target == QLatin1String("local"))
        return QStringLiteral("local");
    for (const Candidate &candidate : candidates())
        if (candidate.instance.name == target)
            return markOf(targetKind(candidate.instance));
    return QStringLiteral("host");
}

bool RunOnModel::isPod(const QString &target) const {
    if (target.isEmpty())
        return false;
    for (const Candidate &candidate : candidates())
        if (candidate.instance.name == target)
            return candidate.instance.type == QLatin1String("runpod");
    return false;
}

bool RunOnModel::modelPick(const QString &node, int) const {
    return choice().isEmpty() && !m_canvas->inGroup() && m_automatic.contains(node);
}

namespace {
// Whether a node on `target` is somewhere other than the workflow's default `workflow`, kinds aside: "local" and a local instance are one place.
bool samePlace(const QString &target, const QString &workflow, const QString &targetKind) {
    if (target == workflow)
        return true;
    return workflow == QLatin1String("local") && targetKind == QLatin1String("local");
}
} // namespace

QVariantMap RunOnModel::badgeFor(const QStringList &capabilities, const QString &pin, int, bool inherited, bool model) const {
    if (capabilities.isEmpty())
        return {{"placeable", false}};
    const QString target = effective(capabilities, pin);
    QString kind = QStringLiteral("local"), state = QStringLiteral("ready");
    if (!target.isEmpty() && target != QLatin1String("local")) {
        kind = QStringLiteral("host");
        state = QStringLiteral("not_answering");
        for (const Candidate &candidate : candidates())
            if (candidate.instance.name == target) {
                kind = targetKind(candidate.instance);
                state = stateOf(candidate);
            }
    }
    const QString place = markOf(kind);
    const QString source = pin.isEmpty() ? QStringLiteral("default") : inherited ? QStringLiteral("group") : model ? QStringLiteral("model") : QStringLiteral("pin");
    bool differs = false;
    const QString where = choice();
    if (source == QLatin1String("pin"))
        differs = !samePlace(target, where, place);
    else if (source == QLatin1String("default"))
        differs = !where.isEmpty() && !samePlace(target, where, place) && !(where == QLatin1String("local") && target.isEmpty());
    return {{"placeable", true}, {"text", target.isEmpty() ? QString() : tr("Runs on %1").arg(targetText(target))},
            {"target", target}, {"kind", place}, {"state", state}, {"pinned", !pin.isEmpty() && !inherited}, {"inherited", !pin.isEmpty() && inherited},
            {"differs", differs}, {"source", source}, {"billed", isPod(target)}};
}

QList<RunOnModel::Placed> RunOnModel::placed() const {
    QList<Placed> out;
    const Document whole = m_canvas->document();
    for (auto it = whole.graph.nodes.cbegin(); it != whole.graph.nodes.cend(); ++it) {
        QStringList capabilities;
        for (const QStringList &each : m_canvas->needsOf(it.key()))
            capabilities << each;
        if (capabilities.isEmpty())
            continue;
        const bool automatic = m_automatic.contains(it.key());
        const QString pin = automatic && !choice().isEmpty() ? QString() : it->provider;
        const QVariantMap info = badgeFor(capabilities, pin, 0, false, automatic && !pin.isEmpty());
        out.append({it.key(), info.value("target").toString(), info.value("source").toString(), info.value("differs").toBool()});
    }
    return out;
}

QString RunOnModel::summaryKind() const { return choice().isEmpty() ? QString() : kindOfTarget(choice()); }

QVariantList RunOnModel::differing() const {
    QVariantList list;
    for (const Placed &each : placed())
        if (each.differs)
            list.append(QVariantMap{{"node", each.node}, {"title", m_canvas->nodeName(each.node)},
                                    {"text", each.target.isEmpty() ? targetText(QStringLiteral("local")) : targetText(each.target)},
                                    {"kind", kindOfTarget(each.target)}});
    return list;
}

QString RunOnModel::summaryText() const {
    int count = 0;
    for (const Placed &each : placed())
        count += each.differs ? 1 : 0;
    if (count == 0)
        return workflowText();
    return tr("%1 · %2").arg(workflowText(), count == 1 ? tr("1 differs") : tr("%1 differ").arg(count));
}

bool RunOnModel::billed() const {
    if (isPod(choice()))
        return true;
    for (const Placed &each : placed())
        if (isPod(each.target))
            return true;
    return false;
}

QString RunOnModel::mixNote(const QString &node) const {
    const Document level = m_canvas->scopeDocument();
    const auto here = level.graph.nodes.constFind(node);
    if (here == level.graph.nodes.constEnd() || here->provider.isEmpty())
        return {};
    const auto targetOf = [&](const QString &id) {
        const Node &other = level.graph.nodes.value(id);
        QStringList capabilities;
        for (const QStringList &each : m_canvas->needsOf(id))
            capabilities << each;
        return other.provider.isEmpty() ? effective(capabilities, {}) : other.provider;
    };
    const QString mine = here->provider;
    for (auto it = level.graph.nodes.cbegin(); it != level.graph.nodes.cend(); ++it) {
        if (it.key() == node)
            continue;
        bool linked = false;
        for (const InputValue &value : it->inputs)
            for (const auto &[from, item] : linksIn(value))
                if (from.node == node)
                    linked = true;
        for (const InputValue &value : here->inputs)
            for (const auto &[from, item] : linksIn(value))
                if (from.node == it.key())
                    linked = true;
        if (linked && !m_canvas->needsOf(it.key()).isEmpty() && targetOf(it.key()) != mine)
            return tr("Its neighbours run elsewhere: what passes between them is uploaded or downloaded on every run.");
    }
    return {};
}

} // namespace fugue
