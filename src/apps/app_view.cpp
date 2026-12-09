#include "apps/app_view.h"

#include "engine/templates.h"

#include <QPointer>
#include <QClipboard>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRandomGenerator>

#include <algorithm>
#include <cmath>
#include <utility>

#include "apps/app_models.h"
#include "apps/app_takes.h"
#include "canvas/widget_edit.h"
#include "engine/app_input.h"
#include "engine/characters.h"
#include "engine/prompt_styles.h"
#include "engine/error.h"
#include "engine/file_roots.h"
#include "engine/hash.h"
#include "engine/image_format.h"
#include "engine/input_binding.h"
#include "engine/list_map.h"
#include "engine/photo_origin.h"
#include "engine/picture_identity.h"
#include "engine/media.h"
#include "engine/paths.h"
#include "engine/port_type.h"
#include "engine/registry.h"
#include "engine/skills.h"
#include "nodes/picture_sizes.h"
#include "workflow/image_inputs.h"
#include "workflow/model_downloads.h"
#include "run/run_service.h"

namespace fugue {

namespace {

// "negative_prompt" -> "Negative prompt": what an input with no label is called (no role words reach the form as they are).
QString humanize(const QString &word) {
    QString text = word;
    text.replace(QLatin1Char('_'), QLatin1Char(' ')).replace(QLatin1Char('-'), QLatin1Char(' '));
    text = text.trimmed();
    return text.isEmpty() ? text : text.at(0).toUpper() + text.mid(1);
}

constexpr double maxSeed = 9007199254740991.0; // 2^53 - 1 (spec 2.1): what a number can hold exactly

// The resource type and capabilities of the node that takes a model input (a group's exposed input: its inner node's).
struct ModelTarget {
    QString type;
    QStringList capabilities;
};
ModelTarget modelTargetOf(const Document &document, const InputBinding &input, const Registry *registry) {
    if (input.targets.isEmpty() || !registry)
        return {};
    PortRef target = input.targets.first();
    auto node = document.graph.nodes.constFind(target.node);
    if (node == document.graph.nodes.constEnd())
        return {};
    QString nodeType = node->type;
    int major = node->version.major;
    if (!registry->nodeType(nodeType)) {
        const GroupDefinition *group = document.group(nodeType);
        if (!group)
            return {};
        for (const GroupInput &exposed : group->inputs)
            if (exposed.name == target.port && !exposed.targets.isEmpty()) {
                const PortRef inner = exposed.targets.first();
                const Node &innerNode = group->nodes.value(inner.node);
                nodeType = innerNode.type;
                major = innerNode.version.major;
                target = inner;
            }
    }
    const NodeType *installed = registry->nodeTypeFor(nodeType, major);
    const InputSpec *spec = installed ? installed->input(target.port) : nullptr;
    if (!spec)
        return {};
    ModelTarget result{spec->type.type.toString(), {}};
    for (const QJsonValue &capability : installed->capabilities.toArray())
        result.capabilities << capability.toString();
    return result;
}

// A fresh seed in the input's range.
double newSeed(const InputBinding &input) {
    const double low = std::max(0.0, input.min.value_or(0)), high = std::min(maxSeed, input.max.value_or(maxSeed));
    return high <= low ? low : low + double(QRandomGenerator::global()->bounded(quint64(high - low) + 1));
}

} // namespace

AppView::AppView(Start start, Cancel cancel, const Registry *registry, QObject *parent)
    : QObject(parent), m_start(std::move(start)), m_cancel(std::move(cancel)), m_registry(registry) {
    m_liveTimer.setSingleShot(true);
    m_liveTimer.setInterval(600);
    connect(&m_liveTimer, &QTimer::timeout, this, &AppView::liveFire);
    m_textTimer.setSingleShot(true);
    m_textTimer.setInterval(100);
    connect(&m_textTimer, &QTimer::timeout, this, &AppView::liveTextChanged);
    m_needs = new NeedsModel(this);
    // A new app, or a run that ended, may have found something missing: the panel looks again (the source says "ready" at once
    // when nothing is).
    connect(this, &AppView::appChanged, m_needs, &NeedsModel::refreshSoon);
    connect(this, &AppView::appChanged, this, &AppView::shownChanged); // what the tab shows follows the app and its mode
    connect(this, &AppView::runChanged, m_needs, [this] { if (status() == QLatin1String("failed")) m_needs->refreshSoon(); });
    if (registry) {
        m_models = new AppModels(registry, this);
        connect(m_models, &AppModels::changed, this, &AppView::modelsChanged);
        connect(m_models, &AppModels::hashed, this, &AppView::modelHashed);
    }
}

void AppView::setDownloads(ModelDownloads *downloads) {
    if (m_models)
        m_models->setDownloads(downloads);
}

void AppView::setPairedHosts(const QString &runsOn, const QString &silentHost) {
    if (runsOn == m_runsOn && silentHost == m_silentHost)
        return;
    const QString before = this->runsOn(), silentBefore = this->silentHost();
    m_runsOn = runsOn;
    m_silentHost = silentHost;
    if (this->runsOn() != before || this->silentHost() != silentBefore)
        emit runsOnChanged();
}

void AppView::setOffMachine(const QString &services) {
    if (services == m_offMachine)
        return;
    const QString before = runsOn(), silentBefore = silentHost();
    m_offMachine = services;
    if (runsOn() != before || silentHost() != silentBefore)
        emit runsOnChanged();
}

void AppView::setWorkflowRunOn(const QString &target) { m_workflowRunOn = target == QLatin1String("auto") ? QString() : target; }

void AppView::show(const QString &tab, const Document &document, const QString &file, const QString &templateFolder) {
    if (tab != m_tab) // another tab: where it runs is decided again
        setPairedHosts({}, {});
    // The same app after an edit of its graph: the form is made again (under the keyboard) only when something it shows changed.
    const bool refreshed = std::exchange(m_stale, false) && m_app && tab == m_tab && file == m_file;
    const Look before = refreshed ? look() : Look();
    m_tab = tab;
    m_file = file;
    m_takesKey = !file.isEmpty() ? file : templateFolder.isEmpty() ? QString() : QDir(templateFolder).filePath("workflow.fugue");
    m_document = document;
    m_workflowRunOn = document.graph.runOn;
    m_app.reset();
    m_problem.clear();
    m_switchOff.clear();
    m_warning.clear();
    const Result<std::optional<app::App>> parsed = app::appOf(document);
    if (parsed && parsed->has_value()) {
        m_app = **parsed;
        if (m_registry) {
            app::pruneApp(*m_app, m_document, *m_registry);
            const app::AppCheck checked = app::checkAppIn(*m_app, m_document, *m_registry);
            m_switchOff = checked.switchOff; // what each switch leaves running when it is off, from the same pass as the check
            QStringList warned;
            for (const Error &error : checked.errors) {
                if (error.severity != Error::Severity::Error) // a warning (a switch not checked, a `bypass` list ignored) does not stop the app, and is said beside it
                    warned << error.message;
                else if (m_problem.isEmpty())
                    m_problem = error.message;
            }
            m_warning = warned.join(QLatin1Char('\n'));
        }
        TabState &state = m_state[tab];
        state.outputs = m_app->outputs;
        if (!state.seen) {
            state.seen = true;
            state.graph = m_app->defaultView == QLatin1String("graph");
        }
        if (!templateFolder.isEmpty() && !state.fromTemplate) { // a template's folder is set a moment after its tab is made: its first sight decides
            state.fromTemplate = true;
            state.graph = true;
        }
        if (m_noAppTabs.remove(tab)) // This app was what was shown, and it has an app now (a redo)
            state.graph = false;
    }
    else if (!parsed && !m_told.contains(tab)) {
        m_told.insert(tab);
        const Error &why = parsed.error();
        emit notice(why.code == QLatin1String("unsupported_format_version")
                        ? tr("This workflow's app was made by a newer Fugue, so it opens as a graph.")
                        : tr("This workflow's app block cannot be used, so it opens as a graph: %1").arg(why.message));
    }
    buildFields();
    if (refreshed && m_app && m_state[tab].storedFor == m_takesKey && look() == before) {
        m_needs->refreshSoon(); // the form is the same; what the nodes behind it need may not be
        return;
    }
    // A debounce waiting for another tab is that tab's: it is owed again when the tab comes back.
    m_liveTimer.stop();
    if (m_app) {
        TabState &state = m_state[tab];
        if (state.storedFor != m_takesKey)
            loadStored(state);
        if (state.live != QLatin1String("off") && state.liveDirty)
            scheduleLive(tab);
    }
    emit appChanged();
    emit usesChanged(); // the "Using ..." lines are the shown tab's
    emit runChanged();
    emit progressChanged();
    emit liveTextChanged();
    emit liveChanged();
}

AppView::Look AppView::look() const {
    QVariantList fields;
    for (const QVariant &field : m_fields) {
        QVariantMap map = field.toMap();
        map.insert("value", valueOf(map.value("key").toString()));
        fields << map;
    }
    return {m_document.extra.value(QLatin1String("app")), m_problem, fields};
}

void AppView::markStale() { m_stale = true; }

void AppView::refresh() {
    if (m_stale)
        emit documentWanted();
}

void AppView::setHistory(const QString &runsRoot, Replay replay) {
    m_runsRoot = runsRoot;
    m_replay = std::move(replay);
}

void AppView::forget(const QString &tab) {
    const auto it = m_state.constFind(tab);
    m_told.remove(tab);
    m_noAppTabs.remove(tab);
    if (it == m_state.constEnd())
        return;
    if (!it->run.isEmpty() && m_cancel)
        m_cancel(it->run);
    m_state.erase(it);
    m_waiting.removeIf([&tab](const auto &waiting) { return waiting.value().tab == tab; });
    m_replaying.removeIf([&tab](const auto &replaying) { return replaying.value() == tab; });
    if (tab == m_tab) {
        m_liveTimer.stop();
        m_tab.clear();
        m_app.reset();
        m_fields.clear();
        emit appChanged();
        emit usesChanged();
        emit runChanged();
    }
}

QString AppView::status() const { return m_state.value(m_tab).status; }

QString AppView::runTime() const {
    const TabState state = m_state.value(m_tab);
    return state.clock.ended() ? state.clock.line(state.waiting.valid()) : QString();
}

bool AppView::busy() const { return !m_state.value(m_tab).run.isEmpty(); }

void AppView::buildFields() {
    m_fields.clear();
    if (!m_app)
        return;
    TabState &state = m_state[m_tab];
    m_styles.reset(); // a form built again reads the library again
    // A value kept for an input the block no longer has goes; one whose node is gone for now (pruned from m_app) stays, for an undo.
    const Result<std::optional<app::App>> block = app::appOf(m_document);
    QStringList keys;
    for (const InputBinding &input : block && *block ? (*block)->inputs : m_app->inputs)
        keys << input.key();
    for (auto it = state.values.begin(); it != state.values.end();)
        it = keys.contains(it.key()) ? std::next(it) : state.values.erase(it);
    // The sections a switch heads: a section name that is not Advanced, on a switch.
    QSet<QString> headed;
    for (const InputBinding &input : m_app->inputs)
        if (isSwitch(input) && !input.section.isEmpty() && input.section.compare(QStringLiteral("Advanced"), Qt::CaseInsensitive) != 0)
            headed.insert(input.section);
    for (const InputBinding &input : m_app->inputs) {
        const app::AppInput described = app::describeInput(input, m_document, m_registry);
        if (!m_styles && described.spec && described.spec->widget() == QLatin1String("style"))
            m_styles = PromptStyles::load();
        startValue(described, state);
        QVariantMap field = fieldFor(described, state);
        if (headed.contains(input.section)) {
            field.insert("headedBy", input.section);
            field.insert("heads", described.stage);
        }
        m_fields << field;
    }
    state.modelHeld.clear();
    for (const QVariant &field : std::as_const(m_fields)) {
        const QVariantMap map = field.toMap();
        if (map.value("kind").toString() == QLatin1String("model"))
            state.modelHeld.insert(map.value("key").toString(), map.value("value").toMap().value("hash").toString());
    }
}

// What the form keeps for an input it shows, so that what is shown is what every run binds: a choice with none in force takes
// the first, a seed that is not Random takes a number (a new one in its range).
void AppView::startValue(const app::AppInput &described, TabState &state) {
    const QString key = described.binding.key();
    if (described.kind == QLatin1String("choice")) {
        const QJsonValue held = state.values.contains(key) ? state.values.value(key) : described.own;
        if (!held.isString() || !described.binding.choices->contains(held.toString()))
            state.values.insert(key, described.initial);
    } else if (described.kind == QLatin1String("seed")) {
        const QJsonValue held = state.values.contains(key) ? state.values.value(key) : described.initial;
        if (!app::isNumber(held) && seedModeOf(described, state) != QLatin1String("random"))
            state.values.insert(key, newSeed(described.binding));
    }
}

QString AppView::seedModeOf(const app::AppInput &described, const TabState &state) {
    return state.seedModes.value(described.binding.key(), described.randomSeed ? QStringLiteral("random") : QStringLiteral("fixed"));
}

QVariantMap AppView::fieldFor(const app::AppInput &described, const TabState &state) const {
    const InputBinding &input = described.binding;
    const QString &kind = described.kind;
    QVariantMap field{{"key", input.key()},
                      {"label", input.label.isEmpty() ? humanize(input.key()) : input.label},
                      {"kind", kind},
                      {"section", input.section},
                      {"advanced", described.advanced}};
    if (input.min)
        field.insert("min", *input.min);
    if (input.max)
        field.insert("max", *input.max);
    if (described.optionalPicture) {
        field.insert("optional", true);
        field.insert("hint", tr("Optional"));
    }
    if (kind == QLatin1String("text")) {
        // Every free text wraps and grows (the form's text area); a prompt starts three lines tall and takes newlines, any other
        // text starts one line tall and takes newlines only when its target's widget is `multiline` (#567).
        const bool prompt = input.role == QLatin1String("prompt") || input.role == QLatin1String("negative_prompt");
        field.insert("multiline", prompt || (described.spec && described.spec->widget() == QLatin1String("multiline")));
        field.insert("minLines", prompt ? 3 : 1);
    }
    if (kind == QLatin1String("seed"))
        field.insert("mode", seedModeOf(described, state));
    if (described.stage) {
        field.insert("stage", true);
        field.insert("off", m_switchOff.value(input.key()));
    }
    if (kind == QLatin1String("image")) {
        // The template's own sample first: the block's default, else what the workflow holds, when it is a file there.
        QVariantList samples = samplesOf();
        const QString sample = described.own.isString() ? QFileInfo(resolvedPath(described.own.toString())).canonicalFilePath() : QString();
        if (!sample.isEmpty()) {
            // The template's own sample leads the list, once.
            for (int i = 0; i < samples.size(); ++i)
                if (QFileInfo(samples.at(i).toMap().value("path").toString()).canonicalFilePath() == sample) {
                    samples.removeAt(i);
                    break;
                }
            samples.prepend(QVariantMap{{"path", sample}, {"url", QUrl::fromLocalFile(sample)},
                                        {"name", QFileInfo(sample).completeBaseName()}});
        }
        field.insert("samples", samples);
        field.insert("sample", sample);
    }
    if (kind == QLatin1String("model"))
        field.insert("resource", described.portType);
    QJsonValue value = state.values.contains(input.key()) ? state.values.value(input.key()) : described.initial;
    if (kind == QLatin1String("choice")) {
        QVariantList choices;
        for (const QString &word : *input.choices)
            choices << QVariantMap{{"value", word}, {"text", word}};
        field.insert("choices", choices);
    } else if (kind == QLatin1String("toggle")) {
        value = QJsonValue(value.toBool());
    } else if (kind == QLatin1String("seed") && !app::isNumber(value)) {
        value = QJsonValue::Undefined; // a seed shows a number, or none while it is Random
    }
    // A skill is chosen from the ones the workflow can use (engine/skills.h): by name, and where one is from elsewhere.
    if (described.spec && described.spec->holdsSkill()) {
        QVariantList choices;
        for (const SkillChoice &skill : skillChoices(skillHome(m_file, m_document.extra)))
            choices << QVariantMap{{"value", skill.name},
                                   {"text", skill.source == SkillSource::Workflow
                                                ? skill.name
                                                : tr("%1 (%2)").arg(skill.name, skillSourceName(skill.source))}};
        field.insert("kind", QStringLiteral("choice"));
        field.insert("choices", choices);
    }
    // A character is picked from the ones kept in the documents folder (engine/characters.h), as on the node's card.
    if (described.spec && described.spec->widget() == QLatin1String("character")) {
        const QString held = value.toString();
        QVariantList choices;
        const QStringList names = characterNames();
        if (!held.isEmpty() && !names.contains(held))
            choices << QVariantMap{{"value", held}, {"text", tr("%1 (not saved)").arg(held)}};
        for (const QString &name : names)
            choices << QVariantMap{{"value", name}, {"text", name}};
        field.insert("kind", QStringLiteral("choice"));
        field.insert("choices", choices);
    }
    // A style is picked from the library as on the node's card: searched, by category.
    if (described.spec && described.spec->widget() == QLatin1String("style")) {
        const PromptStyles styles = m_styles.value_or(PromptStyles());
        const QString held = value.toString();
        QVariantList choices{WidgetEdit::noStyleRow(held)};
        if (!held.isEmpty() && !styles.find(held))
            choices << QVariantMap{{"value", held}, {"text", tr("%1 (not on this computer)").arg(held)}};
        choices += WidgetEdit::styleRows(styles, held);
        value = held;
        field.insert("kind", QStringLiteral("choice"));
        field.insert("searchable", true);
        field.insert("choices", choices);
    }
    field.insert("value", value.isUndefined() ? QVariant() : value.toVariant());
    return field;
}

void AppView::setValue(const QString &key, const QVariant &value) {
    if (!m_app)
        return;
    TabState &state = m_state[m_tab];
    QString kind;
    for (const QVariant &field : std::as_const(m_fields))
        if (field.toMap().value("key").toString() == key)
            kind = field.toMap().value("kind").toString();
    if (kind.isEmpty())
        return;
    const QMap<QString, QJsonValue> before = state.values;
    const QMap<QString, QString> modesBefore = state.seedModes;
    const QVariant was = valueOf(key);
    const QJsonValue typed = app::describeInput(*inputOf(key), m_document, m_registry).fromTyped(value);
    if (kind == QLatin1String("image"))
        followPicture(key, typed.toString());
    if (typed.isUndefined() && (kind == QLatin1String("number") || kind == QLatin1String("seed"))) {
        state.values.remove(key); // no number: the input is left alone
    } else {
        state.values.insert(key, typed);
        if (kind == QLatin1String("seed") && seedMode(key) == QLatin1String("random"))
            state.seedModes.insert(key, QStringLiteral("fixed")); // a number typed is the number to use
    }
    if (state.values != before && !followStyle(key, was.toString())) {
        state.values = before;
        emit valueChanged(key);
        return;
    }
    if (state.values != before || state.seedModes != modesBefore)
        inputEdited();
    if (state.values != before)
        emit valueTyped(key);
}

// A style picked in the form, or its `use` switched, rewrites the node's text boxes as on its card (styleWrites): those
// the form shows change here, the others when the run is bound (app::bindApp). A group that does not expose Description
// cannot take a style: said, and the caller takes the pick back.
bool AppView::followStyle(const QString &key, const QString &was) {
    const InputBinding *changed = inputOf(key);
    if (!changed)
        return true;
    const auto fieldAt = [this](const QString &node, const QString &port) {
        for (const InputBinding &input : std::as_const(m_app->inputs))
            for (const PortRef &to : input.targets)
                if (to.node == node && to.port == port)
                    return input.key();
        return QString();
    };
    for (const PortRef &target : changed->targets)
        for (StyleCard card : styleCards(m_document, target.node, target.port)) {
            // The values in force: the form's, else the workflow's own.
            for (StyleSlot *slot : {&card.style, &card.use, &card.description, &card.keep, &card.negative})
                if (const QString field = fieldAt(target.node, slot->port); !field.isEmpty() && slot->held.kind() != InputValue::Kind::Link)
                    slot->held = InputValue::literal(valueOf(field).toString());
            const bool picked = card.style.port == target.port;
            // `card` is the card as it was: the changed input held `was`.
            const QString now = valueOf(key).toString();
            (picked ? card.style : card.use).held = InputValue::literal(was);
            const QString id = picked ? now : card.style.text();
            if (!m_styles)
                m_styles = PromptStyles::load();
            if (picked && m_styles->find(id))
                if (const QString why = styleRefusal(card, id); !why.isEmpty()) {
                    emit notice(why);
                    return false;
                }
            const StyleUse use = styleUseOf(picked ? card.use.text() : now);
            for (const auto &[port, text] : styleWrites(card, id, use, *m_styles,
                                                        picked ? StyleChange::Picked : StyleChange::UseSwitched))
                if (const QString field = fieldAt(target.node, port); !field.isEmpty()) {
                    m_state[m_tab].values.insert(field, text);
                    emit valueChanged(field);
                }
        }
    return true;
}

QMap<QString, QJsonValue> AppView::values() const { return m_state.value(m_tab).values; }

Document AppView::withModes(const Document &document, const QString &tab) const {
    if (!m_app || tab != m_tab)
        return document;
    Document staged = document;
    bindModes(staged, m_app->inputs, m_state.value(tab).values);
    return staged;
}

bool AppView::decidesModes(const QString &key) const {
    const InputBinding *input = inputOf(key);
    return input && (isSwitch(*input) || isOptionalPicture(*input));
}

QVariant AppView::valueOf(const QString &key) const {
    const TabState state = m_state.value(m_tab);
    if (state.values.contains(key))
        return state.values.value(key).toVariant();
    for (const QVariant &field : m_fields)
        if (field.toMap().value("key").toString() == key)
            return field.toMap().value("value");
    return {};
}

void AppView::takeUses(const QString &tab, const QList<OnDiskUse> &chosen, const Uses &resolved) {
    TabState &state = m_state[tab];
    for (const OnDiskUse &use : chosen) {
        const QString hash = use.wanted.value("hash").toString();
        const auto handle = resolved.constFind(hash);
        if (handle == resolved.constEnd())
            continue;
        TabState::ModelUse kept{use.wanted.value("name").toString(), use.match.name, use.match.tier, use.match.otherSource, handle.value(), use.wantedSize, {}};
        // A model field of the form that holds the missing model takes the file: it is what the form shows and the takes record. The
        // tab's own state holds it, so it holds for a tab that is not shown too (it shows the file when it comes back).
        for (auto field = state.modelHeld.cbegin(); field != state.modelHeld.cend(); ++field) {
            const QString held = state.values.contains(field.key()) ? state.values.value(field.key()).toObject().value("hash").toString() : field.value();
            if (held != hash)
                continue;
            state.values.insert(field.key(), handle.value());
            kept.keys << field.key();
            if (tab == m_tab)
                emit valueChanged(field.key());
        }
        // Chosen again (a second press while the file was read): the fields the first choice changed already hold the file, so they are kept,
        // or Undo would leave the file in the form.
        if (const auto earlier = state.uses.constFind(hash); earlier != state.uses.constEnd())
            for (const QString &key : earlier->keys)
                if (!kept.keys.contains(key))
                    kept.keys << key;
        state.uses.insert(hash, kept);
    }
    emit usesChanged();
    if (tab == m_tab)
        inputEdited(); // the file is an input of the run: Live runs again with it
}

Uses AppView::usesOf(const QString &tab) const {
    Uses out;
    const auto state = m_state.constFind(tab);
    if (state != m_state.constEnd())
        for (auto it = state->uses.cbegin(); it != state->uses.cend(); ++it)
            out.insert(it.key(), it->handle);
    return out;
}

QVariantList AppView::usesList() const {
    QVariantList list;
    const auto state = m_state.constFind(m_tab);
    if (state == m_state.constEnd())
        return list;
    for (auto it = state->uses.cbegin(); it != state->uses.cend(); ++it) {
        OnDiskUse text;
        text.match.name = it->file;
        text.match.tier = it->tier;
        text.match.otherSource = it->otherSource;
        list.append(QVariantMap{{"hash", it.key()},
                                {"name", it->name},
                                {"file", it->file},
                                {"tier", it->tier},
                                {"size", it->wantedSize >= 0 ? ModelDownloads::sizeText(it->wantedSize) : QString()},
                                {"text", tr("Using %1 in place of %2 (%3).").arg(it->file, it->name, text.sameModelText())}});
    }
    return list;
}

void AppView::undoUse(const QString &hash) {
    TabState &state = m_state[m_tab];
    const auto use = state.uses.constFind(hash);
    if (use == state.uses.constEnd())
        return;
    // A field the person has changed since keeps its value; one still holding the file goes back to the workflow's own.
    for (const QString &key : use->keys)
        if (state.values.value(key).toObject() == use->handle) {
            state.values.remove(key);
            emit valueChanged(key);
        }
    state.uses.erase(use);
    emit usesChanged();
    inputEdited();
}

const InputBinding *AppView::inputOf(const QString &key) const {
    if (m_app)
        for (const InputBinding &input : std::as_const(m_app->inputs))
            if (input.key() == key)
                return &input;
    return nullptr;
}

QString AppView::kindOfField(const QString &key) const {
    for (const QVariant &field : m_fields)
        if (field.toMap().value("key").toString() == key)
            return field.toMap().value("kind").toString();
    return {};
}

// --- seeds ---------------------------------------------------------------------

QString AppView::seedMode(const QString &key) const {
    if (kindOfField(key) != QLatin1String("seed"))
        return {};
    const QString given = m_state.value(m_tab).seedModes.value(key);
    return !given.isEmpty() ? given : seedModeOf(app::describeInput(*inputOf(key), m_document, m_registry), {});
}

void AppView::setSeedMode(const QString &key, const QString &mode) {
    if (kindOfField(key) != QLatin1String("seed") || !QStringList{"fixed", "random", "increment"}.contains(mode))
        return;
    TabState &state = m_state[m_tab];
    state.seedModes.insert(key, mode);
    // A number that stays has to be one: the field shows it, the run binds it.
    if (mode != QLatin1String("random") && !app::isNumber(QJsonValue::fromVariant(valueOf(key))))
        state.values.insert(key, newSeed(*inputOf(key)));
    emit valueChanged(key);
    inputEdited();
    // Repeat that waited for a seed to vary goes on now.
    if (state.live == QLatin1String("repeat") && !busy() && !state.waiting.valid() && repeatVaries()) {
        state.liveDirty = true;
        liveFire();
    }
    emit liveChanged(); // repeatWaits
}

void AppView::rollSeed(const QString &key) {
    if (kindOfField(key) != QLatin1String("seed"))
        return;
    m_state[m_tab].values.insert(key, newSeed(*inputOf(key)));
    emit valueChanged(key);
    inputEdited();
}

std::optional<AppView::SeedAt> AppView::seedAt(const QString &key) const {
    if (kindOfField(key) != QLatin1String("seed") || seedMode(key) != QLatin1String("fixed"))
        return std::nullopt;
    const QJsonValue held = QJsonValue::fromVariant(valueOf(key));
    if (!app::isNumber(held))
        return std::nullopt;
    const double number = held.isString() ? held.toString().toDouble() : held.toDouble();
    if (!std::isfinite(number) || number != std::floor(number) || number < 0 || number > double(kMaxSeed))
        return std::nullopt;
    const InputBinding *input = inputOf(key);
    const SeedRange range = seedRange(input ? input->min : std::nullopt, input ? input->max : std::nullopt);
    return SeedAt{qint64(number), range.low, range.high};
}

QVariantMap AppView::seedSteps(const QString &key) const {
    const auto at = seedAt(key);
    if (!at)
        return {{"shown", false}, {"down", false}, {"up", false}};
    return {{"shown", true}, {"down", at->value > at->low}, {"up", at->value < at->high}};
}

bool AppView::stepSeed(const QString &key, int steps) {
    const auto at = seedAt(key);
    if (!at || steps == 0)
        return false;
    const qint64 next = steppedSeed(at->value, steps, {at->low, at->high});
    if (next == at->value)
        return false;
    m_state[m_tab].values.insert(key, double(next));
    emit valueChanged(key);
    inputEdited();
    return true;
}

// --- images --------------------------------------------------------------------

QString AppView::resolvedPath(const QString &path) const {
    if (path.isEmpty())
        return {};
    const QString expanded = expandHome(path);
    const QFileInfo info(expanded);
    if (!info.isRelative())
        return expanded;
    return m_file.isEmpty() ? QString() : QFileInfo(m_file).absoluteDir().filePath(expanded);
}

QUrl AppView::preview() const {
    if (m_file.isEmpty())
        return {};
    const QString still = previewFilesIn(QFileInfo(m_file).absolutePath()).still;
    return still.isEmpty() ? QUrl() : QUrl::fromLocalFile(still);
}

QUrl AppView::previewVideo() const {
    if (m_file.isEmpty())
        return {};
    const QString video = previewFilesIn(QFileInfo(m_file).absolutePath()).video;
    return video.isEmpty() ? QUrl() : QUrl::fromLocalFile(video);
}

QUrl AppView::fileUrl(const QString &path) const {
    const QString resolved = resolvedPath(path);
    return resolved.isEmpty() ? QUrl() : QUrl::fromLocalFile(resolved);
}

// The pictures the template ships in the inputs folder beside the workflow file (spec 11.10): a form offers them to try.
QVariantList AppView::samplesOf() const {
    QVariantList list;
    if (m_file.isEmpty())
        return list;
    static const QStringList suffixes{"png", "jpg", "jpeg", "webp", "bmp", "gif"};
    const QDir folder(inputsDirBeside(m_file));
    for (const QFileInfo &file : folder.entryInfoList(QDir::Files | QDir::Readable, QDir::Name))
        if (suffixes.contains(file.suffix().toLower()) && list.size() < 12)
            list << QVariantMap{{"path", file.absoluteFilePath()}, {"url", QUrl::fromLocalFile(file.absoluteFilePath())},
                                {"name", file.completeBaseName()}};
    return list;
}

void AppView::followPicture(const QString &key, const QString &path) {
    const InputBinding *image = inputOf(key);
    if (!image)
        return;
    followCameras(key, path);
    for (const QVariant &field : std::as_const(m_fields)) {
        const QString maskKey = field.toMap().value("key").toString();
        const InputBinding *mask = inputOf(maskKey);
        // A painted mask, or a crop the form offers (Load Image's `crop`).
        const bool bound = mask && (field.toMap().value("kind").toString() == QLatin1String("mask")
                                    || std::any_of(mask->targets.cbegin(), mask->targets.cend(),
                                                   [](const PortRef &to) { return to.port == QLatin1String("crop"); }));
        if (!bound || valueOf(maskKey).toString().isEmpty()
            || std::none_of(mask->targets.cbegin(), mask->targets.cend(), [&](const PortRef &painted) {
                   return std::any_of(image->targets.cbegin(), image->targets.cend(),
                                      [&](const PortRef &picture) { return picture.node == painted.node; });
               }))
            continue;
        TabState &state = m_state[m_tab];
        QString was = pictureHash(valueOf(key).toString());
        if (was.isEmpty())
            was = state.clearedPictures.value(key);
        const QString now = pictureHash(path);
        if (now.isEmpty()) {
            if (!was.isEmpty())
                state.clearedPictures.insert(key, was);
        } else if (!was.isEmpty() && now != was) {
            state.values.insert(maskKey, QString());
            emit valueChanged(maskKey);
        }
    }
}

QList<PortRef> AppView::camerasOf(const InputBinding &picture) const {
    QList<PortRef> cameras;
    if (!m_registry)
        return cameras;
    for (auto it = m_document.graph.nodes.cbegin(); it != m_document.graph.nodes.cend(); ++it) {
        const NodeType *type = m_registry->nodeTypeFor(it->type, it->version.major);
        const QString input = type ? cameraPhotoInput(*type) : QString();
        if (input.isEmpty())
            continue;
        const QSet<QString> through = photoOrigin(m_document, *m_registry, it.key(), input).nodes;
        if (std::none_of(picture.targets.cbegin(), picture.targets.cend(), [&](const PortRef &to) { return through.contains(to.node); }))
            continue;
        for (const QString &name : cameraInputs())
            if (type->input(name) && it->inputs.value(name).kind() != InputValue::Kind::Link)
                cameras << PortRef{it.key(), name};
    }
    return cameras;
}

void AppView::followCameras(const QString &key, const QString &path) {
    const QList<PortRef> cameras = camerasOf(*inputOf(key));
    if (cameras.isEmpty())
        return;
    TabState &state = m_state[m_tab];
    const QString now = pictureHash(path);
    QString was = pictureHash(valueOf(key).toString());
    if (was.isEmpty())
        was = state.clearedCameraPictures.value(key);
    if (now.isEmpty()) { // cleared: the same picture put back keeps its camera
        if (!was.isEmpty())
            state.clearedCameraPictures.insert(key, was);
        return;
    }
    state.clearedCameraPictures.remove(key);
    if (now == was)
        return;
    for (const QVariant &field : std::as_const(m_fields)) {
        const QString other = field.toMap().value("key").toString();
        const InputBinding *input = inputOf(other);
        for (const PortRef &camera : cameras)
            if (input && input->targets.contains(camera)) {
                state.values.insert(other, neutralCamera(camera.port));
                emit valueChanged(other);
                break;
            }
    }
}

void AppView::resetOwnCameras(Document &bound, const QMap<QString, QJsonValue> &given) {
    for (const InputBinding &picture : std::as_const(m_app->inputs)) {
        const QString key = picture.key();
        if (!given.contains(key) || kindOfField(key) != QLatin1String("image") || picture.targets.isEmpty())
            continue;
        const QList<PortRef> cameras = camerasOf(picture);
        const PortRef target = picture.targets.first();
        const QString own = m_document.graph.nodes.value(target.node).inputs.value(target.port).literal().toString();
        const QString now = pictureHash(given.value(key).toString());
        if (cameras.isEmpty() || now.isEmpty() || now == pictureHash(own))
            continue;
        for (const PortRef &camera : cameras) {
            const bool offered = std::any_of(m_app->inputs.cbegin(), m_app->inputs.cend(),
                                             [&](const InputBinding &input) { return input.targets.contains(camera); });
            const auto node = bound.graph.nodes.find(camera.node);
            if (!offered && node != bound.graph.nodes.end() && node->inputs.contains(camera.port))
                node->inputs.insert(camera.port, InputValue::literal(neutralCamera(camera.port)));
        }
    }
}

QString AppView::pictureHash(const QString &text) const {
    const QString file = resolvedPath(text);
    const QFileInfo info(file);
    if (!info.isFile()) // never a device
        return {};
    const QString key = QStringLiteral("%1|%2|%3").arg(file).arg(info.size()).arg(info.lastModified().toMSecsSinceEpoch());
    auto found = m_pictureHashes.find(key);
    if (found == m_pictureHashes.end())
        found = m_pictureHashes.insert(key, sha256File(file));
    return found.value();
}

QStringList AppView::otherPicturesEdits(const QString &id, const QString &file, const QString &path) const {
    const auto literal = [](const Node &node, const QString &input) {
        const InputValue value = node.inputs.value(input);
        return value.kind() == InputValue::Kind::Literal ? value.literal().toString() : QString();
    };
    const Node node = m_document.graph.nodes.value(id);
    // {the node's input, its record}; a group instance has no record inputs.
    QList<QPair<QString, QString>> bound;
    QString own = literal(node, file);
    if (node.type == QLatin1String("fugue/load-image")) {
        if (file == QLatin1String("file"))
            bound = {{QStringLiteral("crop"), QStringLiteral("crop_source")}, {QStringLiteral("mask"), QStringLiteral("mask_source")}};
    } else if (const GroupDefinition *group = m_document.group(node.type)) {
        for (const GroupInput &exposed : group->inputs)
            for (const PortRef &picture : exposed.name == file ? exposed.targets : QList<PortRef>()) {
                const Node inner = group->nodes.value(picture.node);
                if (inner.type != QLatin1String("fugue/load-image") || picture.port != QLatin1String("file"))
                    continue;
                if (!node.inputs.contains(file))
                    own = literal(inner, picture.port);
                for (const GroupInput &other : group->inputs)
                    for (const PortRef &to : other.targets)
                        if (to.node == picture.node && (to.port == QLatin1String("crop") || to.port == QLatin1String("mask")))
                            bound.append({other.name, QString()});
            }
    }
    QStringList out;
    for (const auto &[input, record] : std::as_const(bound)) {
        const QString set = literal(node, input);
        const bool offered = std::any_of(m_app->inputs.cbegin(), m_app->inputs.cend(), [&](const InputBinding &binding) {
            return std::any_of(binding.targets.cbegin(), binding.targets.cend(),
                               [&](const PortRef &to) { return to.node == id && to.port == input; });
        });
        if (set.isEmpty() || offered)
            continue;
        QString was = recordedPictureHash(literal(node, record), set);
        if (was.isEmpty())
            was = pictureHash(own);
        const QString now = pictureHash(path);
        if (!was.isEmpty() && !now.isEmpty() && was != now)
            out << input;
    }
    return out;
}

QString AppView::storeImages(const QStringList &paths, const QString &key) {
    if (kindOfField(key) != QLatin1String("image") || paths.isEmpty())
        return {};
    const Result<QString> stored = storeImageFile(paths.first(), inputsDir(), FileRoots::forInputs());
    if (!stored)
        return QObject::tr("Could not take the image: %1").arg(stored.error().message);
    followPicture(key, stored.value());
    m_state[m_tab].values.insert(key, stored.value());
    emit valueChanged(key);
    inputEdited();
    return {};
}

QString AppView::setImageFiles(const QString &key, const QList<QUrl> &files) {
    QStringList paths;
    for (const QUrl &url : files)
        if (url.isLocalFile())
            paths << url.toLocalFile();
    return paths.isEmpty() ? QObject::tr("Drop a picture file.") : storeImages(paths, key);
}

QString AppView::setImageFromMime(const QString &key, const QMimeData &data) {
    if (kindOfField(key) != QLatin1String("image"))
        return {};
    // Encoded bytes first, then a file manager's copy (the files themselves, which decoded pixels would lose), then the pixels.
    Result<QByteArray> bytes = clipboardImageBytes(data, false);
    if (!bytes) {
        if (const QStringList files = clipboardFiles(data); !files.isEmpty())
            return storeImages(files, key);
        bytes = clipboardImageBytes(data);
    }
    if (!bytes)
        return QObject::tr("Could not paste the image: %1").arg(bytes.error().message);
    const Result<QString> stored = storeImage(bytes.value(), inputsDir(), FileRoots::forInputs());
    if (!stored)
        return QObject::tr("Could not paste the image: %1").arg(stored.error().message);
    followPicture(key, stored.value());
    m_state[m_tab].values.insert(key, stored.value());
    emit valueChanged(key);
    inputEdited(); // as a dropped file: Live runs with it
    return {};
}

bool AppView::canPasteImage() const {
    const QClipboard *clipboard = QGuiApplication::clipboard();
    return clipboard && clipboard->mimeData() && clipboardHasImage(*clipboard->mimeData());
}

QString AppView::pasteImage(const QString &key) {
    const QClipboard *clipboard = QGuiApplication::clipboard();
    if (!clipboard || !clipboard->mimeData() || !clipboardHasImage(*clipboard->mimeData()))
        return QObject::tr("The clipboard has no picture.");
    return setImageFromMime(key, *clipboard->mimeData());
}

QString AppView::imageTarget() const {
    QString first;
    for (const QVariant &field : m_fields) {
        const QVariantMap map = field.toMap();
        if (map.value("kind").toString() != QLatin1String("image"))
            continue;
        if (map.value("key").toString() == m_focusedImage)
            return m_focusedImage;
        if (first.isEmpty())
            first = map.value("key").toString();
    }
    return first;
}

void AppView::setFocusedImage(const QString &key, bool focused) {
    if (focused)
        m_focusedImage = key;
    else if (m_focusedImage == key)
        m_focusedImage.clear();
}

bool AppView::pasteToApp() {
    const QString key = imageTarget();
    if (!shown() || key.isEmpty() || !canPasteImage())
        return false;
    emit imageNotice(key, pasteImage(key));
    return true;
}

bool AppView::takesDrop(const QList<QUrl> &files) const {
    if (files.isEmpty() || imageTarget().isEmpty())
        return false;
    return m_ownWindow || std::all_of(files.cbegin(), files.cend(), [](const QUrl &url) {
        QFile file(url.toLocalFile());
        return url.isLocalFile() && QFileInfo(file).isFile() && file.open(QIODevice::ReadOnly) && sniffImage(file.read(16));
    });
}

QString AppView::dropImageFiles(const QList<QUrl> &files) {
    const QString key = imageTarget();
    if (key.isEmpty())
        return {};
    const QString why = setImageFiles(key, files);
    emit imageNotice(key, why);
    return why;
}

void AppView::useImage(const QString &key, const QString &path) {
    if (kindOfField(key) != QLatin1String("image"))
        return;
    // Only what the form offered: the inputs folder's files and the template's samples.
    const QString canonical = QFileInfo(path).canonicalFilePath();
    QStringList roots{QFileInfo(inputsDir()).canonicalFilePath()};
    if (!m_file.isEmpty())
        roots << QFileInfo(inputsDirBeside(m_file)).canonicalFilePath();
    const bool offered = !canonical.isEmpty() && std::any_of(roots.cbegin(), roots.cend(), [&](const QString &root) {
                             return !root.isEmpty() && canonical.startsWith(root + QLatin1Char('/'));
                         });
    if (!offered || !QFileInfo(canonical).isFile())
        return;
    followPicture(key, canonical);
    m_state[m_tab].values.insert(key, canonical);
    emit valueChanged(key);
    inputEdited();
}

QVariantList AppView::recentImages() const {
    QVariantList list;
    for (const RecentInput &input : recentInputs(48))
        list << QVariantMap{{"path", input.path}, {"url", QUrl::fromLocalFile(input.path)}, {"name", input.name}};
    return list;
}

QVariantMap AppView::maskPicture() const {
    for (const QVariant &field : m_fields) {
        const QVariantMap map = field.toMap();
        if (map.value("kind").toString() != QLatin1String("image"))
            continue;
        const QUrl url = fileUrl(valueOf(map.value("key").toString()).toString());
        if (!url.isValid())
            return {};
        const std::optional<QSize> size = MediaHandle::imageHeaderSize(url.toLocalFile());
        if (!size)
            return {};
        return {{"url", url}, {"width", size->width()}, {"height", size->height()}};
    }
    return {};
}

std::optional<AppView::PictureLoader> AppView::loaderOf(const PortRef &target) const {
    const auto written = [](const Node &node, const QString &input) { return node.inputs.value(input).literal().toString(); };
    const QLatin1String loadImage("fugue/load-image"), file("file"), crop("crop");
    const Node node = m_document.graph.nodes.value(target.node);
    if (node.type == loadImage && target.port == file)
        return PictureLoader{target.node, crop, written(node, crop)};
    const GroupDefinition *group = m_document.group(node.type);
    if (!group)
        return std::nullopt;
    for (const GroupInput &exposed : group->inputs)
        for (const PortRef &to : exposed.name == target.port ? exposed.targets : QList<PortRef>()) {
            const Node inner = group->nodes.value(to.node);
            if (inner.type != loadImage || to.port != file)
                continue;
            PictureLoader loader{target.node + QLatin1Char('/') + to.node, {}, written(inner, crop)};
            for (const GroupInput &other : group->inputs)
                for (const PortRef &port : other.targets)
                    if (port.node == to.node && port.port == crop) {
                        loader.cropInput = other.name;
                        if (node.inputs.contains(other.name))
                            loader.crop = written(node, other.name);
                    }
            return loader;
        }
    return std::nullopt;
}

QVariantMap AppView::inputCrop(const QString &key) const {
    const InputBinding *picture = inputOf(key);
    if (!picture || picture->targets.isEmpty())
        return {};
    const PortRef target = picture->targets.first();
    const std::optional<PictureLoader> loader = loaderOf(target);
    const QString path = valueOf(key).toString();
    const std::optional<QSize> size = MediaHandle::imageHeaderSize(resolvedPath(path));
    if (!loader || !size)
        return {};
    QString text = loader->crop;
    if (!loader->cropInput.isEmpty()) {
        if (otherPicturesEdits(target.node, target.port, path).contains(loader->cropInput))
            return {};
        // What the form gives the crop, else the workflow's own.
        for (const InputBinding &input : m_app->inputs)
            for (const PortRef &to : input.targets)
                if (to.node == target.node && to.port == loader->cropInput)
                    if (const QVariant value = valueOf(input.key()); value.isValid())
                        text = value.toString();
    }
    const auto rect = nodes::picturesize::parseCrop(text);
    if (!rect)
        return {};
    return {{"rect", QRectF(nodes::picturesize::cropped(*size, *rect))}, {"size", *size}};
}

QVariantMap AppView::takeInputPicture() const {
    if (!m_app)
        return {};
    const int index = takeIndex();
    if (index < 0)
        return {};
    const TabState state = m_state.value(m_tab); // value() is a copy: hold it, or `take` dangles
    const Take &take = state.takes.at(index);
    const QString key = m_app->compare ? m_app->compare->input : imageKey();
    if (key.isEmpty())
        return {};
    const auto picture = [](const QString &file) -> QVariantMap {
        const std::optional<QSize> size = MediaHandle::imageHeaderSize(file);
        if (!size)
            return {};
        return {{"url", QUrl::fromLocalFile(file)}, {"width", size->width()}, {"height", size->height()}};
    };
    // A Load Image's file is not what it gives (a crop, a size): only what the run read from it will do, never the file.
    const InputBinding *input = inputOf(key);
    if (input && !input->targets.isEmpty())
        if (const std::optional<PictureLoader> loader = loaderOf(input->targets.first()))
            return picture(take.pictures.value(loader->node));
    const QVariantMap taken = take.values.contains(key) ? picture(fileUrl(take.values.value(key).toString()).toLocalFile()) : QVariantMap();
    return taken.isEmpty() ? maskPicture() : taken;
}

QRectF AppView::inputPlacement(int resultWidth, int resultHeight) const {
    if (!m_app || !m_app->compare)
        return {};
    const TabState state = m_state.value(m_tab);
    const int index = takeIndex();
    if (index < 0)
        return {};
    const Take &take = state.takes.at(index);
    const app::AppCompare &place = *m_app->compare;
    // What the take ran with; an input it left alone has the block's default, else the workflow's own (what bindApp used).
    const auto valueIn = [&](const QString &key) -> QJsonValue {
        if (take.values.contains(key))
            return take.values.value(key);
        const InputBinding *input = inputOf(key);
        if (!input)
            return {};
        return app::describeInput(*input, m_document, m_registry).defaultValue;
    };
    const auto side = [&](const QString &key) { return key.isEmpty() ? 0.0 : qMax(0.0, valueIn(key).toDouble()); };
    // The sides added are pixels of the picture as it went on, which is Compare's B.
    const QVariantMap picture = takeInputPicture();
    if (picture.isEmpty())
        return {};
    const QSize size(picture.value("width").toInt(), picture.value("height").toInt());
    const double left = side(place.left), top = side(place.top), right = side(place.right), bottom = side(place.bottom);
    const double wide = size.width() + left + right, tall = size.height() + top + bottom;
    const double scale = resultWidth > 0 ? resultWidth / wide : resultHeight > 0 ? resultHeight / tall : 0;
    if (scale <= 0)
        return {};
    return {left * scale, top * scale, size.width() * scale, size.height() * scale};
}

// --- models --------------------------------------------------------------------

void AppView::requestModels(const QString &key) {
    const InputBinding *input = inputOf(key);
    if (!m_models || !input || kindOfField(key) != QLatin1String("model"))
        return;
    const ModelTarget target = modelTargetOf(m_document, *input, m_registry);
    if (!target.type.isEmpty())
        m_models->request(target.type, target.capabilities);
}

QVariantList AppView::models(const QString &key) const {
    const InputBinding *input = inputOf(key);
    if (!m_models || !input)
        return {};
    const ModelTarget target = modelTargetOf(m_document, *input, m_registry);
    return m_models->entries(target.type, target.capabilities);
}

QString AppView::modelsEmptyText(const QString &key) const {
    const InputBinding *input = inputOf(key);
    if (!m_models || !input)
        return {};
    const ModelTarget target = modelTargetOf(m_document, *input, m_registry);
    return m_models->emptyText(target.type, target.capabilities);
}

bool AppView::modelsLoading(const QString &key) const {
    const InputBinding *input = inputOf(key);
    if (!m_models || !input)
        return false;
    const ModelTarget target = modelTargetOf(m_document, *input, m_registry);
    return m_models->loading(target.type, target.capabilities);
}

void AppView::pickModel(const QString &key, const QVariantMap &handle) {
    if (kindOfField(key) != QLatin1String("model"))
        return;
    m_state[m_tab].values.insert(key, QJsonObject::fromVariantMap(handle));
    emit valueChanged(key);
    inputEdited();
}

void AppView::pickModelFile(const QString &key, const QString &path) {
    const InputBinding *input = inputOf(key);
    if (!m_models || !input || kindOfField(key) != QLatin1String("model"))
        return;
    const QString type = modelTargetOf(m_document, *input, m_registry).type;
    const int ticket = waitFor(key);
    emit modelsChanged();
    m_models->pick(ticket, type, path);
}

int AppView::waitFor(const QString &key) {
    const int ticket = ++m_tickets;
    m_waiting.insert(ticket, Waiting{m_tab, key});
    return ticket;
}

QStringList AppView::waitingModels() const {
    QStringList keys;
    for (const Waiting &waiting : m_waiting)
        if (waiting.tab == m_tab && !keys.contains(waiting.key))
            keys << waiting.key;
    return keys;
}

QVariantMap AppView::catalogInfo(const QString &key, const QString &id) const {
    const InputBinding *input = inputOf(key);
    return m_models && input ? m_models->catalogInfo(modelTargetOf(m_document, *input, m_registry).type, id) : QVariantMap();
}

QString AppView::downloadModel(const QString &key, const QString &id) {
    const InputBinding *input = inputOf(key);
    if (!m_models || !input || kindOfField(key) != QLatin1String("model"))
        return {};
    const QString type = modelTargetOf(m_document, *input, m_registry).type;
    const int ticket = waitFor(key);
    const QString why = m_models->download(ticket, type, id);
    if (!why.isEmpty())
        m_waiting.remove(ticket);
    emit modelsChanged();
    return why;
}

void AppView::modelHashed(int ticket, const QVariantMap &handle) {
    const auto it = m_waiting.constFind(ticket);
    if (it == m_waiting.constEnd())
        return; // its tab was closed
    const Waiting waiting = *it;
    m_waiting.erase(it);
    if (!handle.isEmpty()) {
        if (waiting.tab == m_tab)
            pickModel(waiting.key, handle);
        else if (const auto state = m_state.find(waiting.tab); state != m_state.end())
            state->values.insert(waiting.key, QJsonObject::fromVariantMap(handle)); // shown when that tab is
    }
    emit modelsChanged();
}

QString AppView::run() {
    refresh();
    if (!canRun())
        return {};
    TabState &state = m_state[m_tab];
    // A seed left to chance is the engine's own (as a node's is); the others are what the form shows.
    QMap<QString, QJsonValue> given = state.values;
    QStringList incrementing;
    QMap<QString, QJsonValue> drawn; // the seeds the form drew for this run
    for (const QVariant &field : std::as_const(m_fields)) {
        const QVariantMap map = field.toMap();
        const QString key = map.value("key").toString();
        if (map.value("kind").toString() != QLatin1String("seed"))
            continue;
        const QString mode = seedMode(key);
        if (mode == QLatin1String("random")) {
            // The form draws the seed (as the engine would, in the input's range) and binds it as a number: the take then
            // knows the number the picture came from, and Run again with it makes the same picture (#389). The form's own
            // mode stays Random for the next run.
            const InputBinding *input = inputOf(key);
            const double seed = input ? newSeed(*input) : 0;
            given.insert(key, seed);
            drawn.insert(key, seed);
        } else if (mode == QLatin1String("increment"))
            incrementing << key;
    }
    Result<Document> bound = app::bindApp(m_document, *m_app, given);
    if (bound)
        resetOwnCameras(bound.value(), given);
    if (!bound) {
        state.status = QStringLiteral("failed");
        state.error = bound.errors().first().message;
        state.details.clear();
        addDetail(state, bound.errors().first().message, bound.errors().first().hint);
        emit runChanged();
        return {};
    }
    QMap<QString, QJsonValue> shownValues = state.values;
    QMap<QString, QString> shownModes = state.seedModes;
    QJsonObject valuesJson, modesJson;
    for (auto it = drawn.cbegin(); it != drawn.cend(); ++it) {
        shownValues.insert(it.key(), it.value());
        shownModes.insert(it.key(), QStringLiteral("fixed"));
    }
    for (auto it = shownValues.cbegin(); it != shownValues.cend(); ++it)
        valuesJson.insert(it.key(), it.value());
    for (auto it = shownModes.cbegin(); it != shownModes.cend(); ++it)
        modesJson.insert(it.key(), it.value());
    RunRequest request;
    request.document = withUses(bound.value(), usesOf(m_tab)); // the files chosen in place of missing models (#605)
    // The workflow's crop and mask were made for its own picture: a form that gives another runs without them, in this copy only.
    for (const InputBinding &input : m_app->inputs)
        for (const PortRef &target : input.targets) {
            Node &node = request.document.graph.nodes[target.node];
            const InputValue value = node.inputs.value(target.port);
            if (value.kind() != InputValue::Kind::Literal || !value.literal().isString())
                continue;
            for (const QString &name : otherPicturesEdits(target.node, target.port, value.literal().toString()))
                if (node.type == QLatin1String("fugue/load-image"))
                    node.inputs.remove(name);
                else // a group instance: empty, as the whole picture and no painted mask
                    node.inputs.insert(name, InputValue::literal(QString()));
        }
    request.document.graph.runOn = m_workflowRunOn; // the choice now: the Run on control writes the canvas's document, not this copy
    request.live = m_liveRun;
    // The tab's run may go in a lane beside a run of another tab (spec 9.2), a live preview never does; the tab never has two going.
    request.lanes = !m_liveRun;
    request.serial = m_tab;
    // The form as it was run, in the run's own folder: what makes the run a take after a restart (apps/app_takes.h).
    if (!m_takesKey.isEmpty())
        request.document.extra.insert(QLatin1String(app::takeKey), app::takeRecord(m_takesKey, valuesJson, modesJson));
    request.workflow = m_file;
    // A Live run after a pause (an edit) keeps the answers given in this take: a pause whose value is unchanged passes, one whose value changed
    // waits. A run of the person's own (Run, Run again) starts over.
    if (m_liveRun && !state.answers.isEmpty()) {
        for (auto node = state.answers.begin(); node != state.answers.end(); ++node) {
            const QJsonObject answer = node.value().toObject();
            request.overrides.append(InputOverride{node.key(), answer.value("input").toString(), InputValue::literal(answer.value("value"))});
            request.overrides.append(InputOverride{node.key(), QStringLiteral("resume"), InputValue::literal(QStringLiteral("stored"))});
        }
    } else {
        state.answers = {};
    }
    state.waiting = {};
    state.lastSeeds.clear();
    for (const QVariant &field : std::as_const(m_fields))
        if (const QString key = field.toMap().value("key").toString(); field.toMap().value("kind").toString() == QLatin1String("seed") && shownValues.contains(key))
            state.lastSeeds.insert(key, shownValues.value(key));
    state.lastDocument = request.document;
    state.lastWorkflow = request.workflow;
    const QString id = m_start(request);
    // The next run's seed is the next number: the run used the one shown (as Increment on a node).
    for (const QString &key : std::as_const(incrementing)) {
        const InputBinding *input = inputOf(key);
        const QVariant now = valueOf(key);
        if (!input || !now.isValid())
            continue;
        // By the Count of the node the seed is on, when it has one: the run made that many items from it (2.7).
        int step = 1;
        for (const PortRef &target : input->targets) {
            const Node node = bound.value().graph.nodes.value(target.node); // as the run was bound: a Count the form sets counts
            const NodeType *type = m_registry ? m_registry->nodeTypeFor(node.type, node.version.major) : nullptr;
            const InputSpec *count = type ? type->countFor(target.port) : nullptr;
            if (!count)
                continue;
            const InputValue written = node.inputs.value(count->name);
            const QJsonValue number = written.isEmpty() ? count->defaultValue : written.kind() == InputValue::Kind::Literal ? written.literal() : QJsonValue();
            if (number.isDouble())
                step = std::max(step, int(std::clamp(number.toDouble(), 1.0, double(kMaxMappedItems))));
        }
        const double next = double(wrapSeed(qint64(now.toDouble()), step, input->min ? qint64(*input->min) : 0,
                                            input->max ? qint64(*input->max) : (1LL << 53) - 1));
        state.values.insert(key, next);
        emit valueChanged(key);
    }
    state.run = id;
    state.status = QStringLiteral("waiting");
    state.progress = -1;
    state.error.clear();
    state.details.clear();
    state.results.clear();
    state.liveFrame.clear();
    clearText(state);
    state.pinned.clear(); // a new run is the one to look at
    state.cleared = false;
    state.takes.prepend({id, state.status, {}, shownValues, shownModes, inputsLine(shownValues, shownModes)});
    while (state.takes.size() > maxTakes)
        state.takes.removeLast();
    emit runChanged();
    emit progressChanged();
    return id;
}

bool AppView::canClear() const {
    const TabState state = m_state.value(m_tab);
    return m_app && state.run.isEmpty() && (state.status != QLatin1String("idle") || !state.takes.isEmpty());
}

bool AppView::canRepeat() const {
    for (const QVariant &field : std::as_const(m_fields))
        if (field.toMap().value("kind").toString() == QLatin1String("seed"))
            return true;
    return false;
}

bool AppView::repeatVaries() const {
    for (const QVariant &field : std::as_const(m_fields)) {
        const QVariantMap map = field.toMap();
        if (map.value("kind").toString() != QLatin1String("seed"))
            continue;
        const QString mode = seedMode(map.value("key").toString());
        if (mode == QLatin1String("random") || mode == QLatin1String("increment"))
            return true;
    }
    return false;
}

bool AppView::repeatWaits() const {
    return m_app && liveMode() == QLatin1String("repeat") && !busy() && !repeatVaries();
}

void AppView::clearResults() {
    if (!canClear())
        return;
    TabState &state = m_state[m_tab];
    state.status = QStringLiteral("idle");
    state.clock.clear();
    state.progress = -1;
    state.error.clear();
    state.details.clear();
    state.results.clear();
    state.cleared = true;
    state.pinned.clear();
    // The strip too (owner, 2026-11-25); the run folders stay. The newest run cleared is recorded, so a restart does not bring the
    // older ones back.
    QString newest;
    for (const Take &take : std::as_const(state.takes))
        newest = std::max(newest, take.run);
    state.takes.clear();
    app::setClearedThrough(m_runsRoot, m_takesKey, newest);
    emit runChanged();
    emit progressChanged();
}

void AppView::cancel() {
    // The person said stop: Live and Repeat end with it.
    if (m_state.value(m_tab).live != QLatin1String("off"))
        setLiveMode(QStringLiteral("off"));
    const QString run = m_state.value(m_tab).run;
    if (!run.isEmpty() && m_cancel)
        m_cancel(run);
}

void AppView::setAreas(bool split, bool appActive) {
    if (m_split == split && m_areaApp == appActive)
        return;
    const bool was = shown();
    const bool cameIn = split && appActive && !(m_split && m_areaApp);
    if (split) // the areas are the body now: No app yet was left, in every tab
        m_noAppTabs.clear();
    m_split = split;
    m_areaApp = appActive;
    if (was != shown())
        emit shownChanged();
    // In a split the graph is edited beside the App area; going into that area takes those edits into the form, as switching to
    // the App view does in one area (showApp). Not on every graph edit: the form is never rebuilt under the person's typing.
    if (cameIn)
        emit documentWanted();
    else if (shown())
        refresh();
}

void AppView::showNoApp() {
    if (m_app || m_split || m_tab.isEmpty() || m_noAppTabs.contains(m_tab))
        return;
    m_noAppTabs.insert(m_tab);
    emit appChanged();
}

void AppView::hideNoApp() {
    if (m_noAppTabs.remove(m_tab))
        emit appChanged();
}

void AppView::openInGraph() {
    hideNoApp();
    if (m_app && m_split) { // the graph is on screen already: bring it to the area that shows the App view
        emit areaViewRequested(false);
        return;
    }
    if (!m_app || m_state[m_tab].graph)
        return;
    m_state[m_tab].graph = true;
    emit appChanged();
}

void AppView::toggle() {
    if (m_split) // an app or not: an area with no app to show says so
        emit areaToggleRequested();
    else if (shown())
        openInGraph();
    else
        showApp();
}

void AppView::showApp() {
    hideNoApp();
    if (m_app && m_split) { // an area shows it, in the active one or the next
        emit areaViewRequested(true);
        return;
    }
    if (!m_app || !m_state[m_tab].graph)
        return;
    emit documentWanted(); // edits made in the graph, and a block changed there, are in the form
    if (!m_app)
        return; // the block was taken out in the graph: it is no app now
    m_state[m_tab].graph = false;
    emit appChanged();
}

QString AppView::tabOfRun(const QString &run) const {
    for (auto it = m_state.cbegin(); it != m_state.cend(); ++it)
        if (it->run == run)
            return it.key();
    return {};
}

void AppView::addDetail(TabState &state, const QString &message, const QString &hint) {
    for (const QVariant &known : std::as_const(state.details))
        if (known.toMap().value("message").toString() == message)
            return;
    state.details << QVariantMap{{"message", message}, {"hint", hint}};
}

// The items of a list result as the stage shows them: [{kind, url, full, width, height, text}], from the event's `itemThumbnails` (a picture, a video or a
// sound each) or, with none, from the first output that is a list of texts or numbers. Empty for a single value.
QVariantList AppView::itemsOf(const QJsonObject &event) {
    const QJsonObject thumbnails = event.value("itemThumbnails").toObject();
    QString key = thumbnails.contains("image") ? QStringLiteral("image") : thumbnails.contains("file") ? QStringLiteral("file")
                  : thumbnails.isEmpty() ? QString() : thumbnails.begin().key();
    QJsonArray values = event.value("outputs").toObject().value(key).toArray();
    if (values.isEmpty())
        values = event.value("shown").toObject().value(key).toArray();
    if (key.isEmpty()) {
        const QJsonObject outputs = event.value("outputs").toObject();
        for (auto it = outputs.begin(); values.isEmpty() && it != outputs.end(); ++it)
            values = it.value().toArray();
    }
    QVariantList items;
    for (int i = 0; i < values.size(); ++i) {
        const QJsonObject thumbnail = thumbnails.value(key).toArray().at(i).toObject();
        QVariantMap item{{"width", thumbnail.value("width").toInt()}, {"height", thumbnail.value("height").toInt()},
                         {"url", QString()}, {"full", QString()}, {"text", QString()}};
        const QString type = thumbnail.value("type").toString();
        const QString media = thumbnail.value("mediaPath").toString();
        if ((type == QLatin1String("video") || type == QLatin1String("audio")) && !media.isEmpty()) {
            const QString url = QUrl::fromLocalFile(media).toString();
            item.insert("kind", type);
            item.insert("url", url);
            item.insert("full", url);
            item.insert("text", thumbnail.value("label").toString());
        } else if (!thumbnail.value("url").toString().isEmpty()) {
            const QString source = thumbnail.value("source").toString();
            item.insert("kind", QStringLiteral("image"));
            item.insert("url", thumbnail.value("url").toString());
            item.insert("full", source.isEmpty() ? thumbnail.value("url").toString() : QUrl::fromLocalFile(source).toString());
        } else {
            item.insert("kind", QStringLiteral("text"));
            const QJsonValue value = values.at(i);
            item.insert("text", value.isString() ? value.toString() : value.isDouble() ? QString::number(value.toDouble()) : QString());
        }
        items << item;
    }
    return items;
}

namespace {
constexpr qsizetype maxShownText = 100000; // of a text result, on the stage: a bound on what is laid out; the copy button has it whole
}

void AppView::addResult(const QList<app::AppOutput> &outputs, QVariantList &list, const QJsonObject &event) {
    const QString node = event.value("node").toString();
    int index = -1;
    QString label;
    QStringList order;
    for (int i = 0; i < outputs.size(); ++i) {
        order << outputs.at(i).node;
        if (outputs.at(i).node == node) {
            index = i;
            label = outputs.at(i).label;
        }
    }
    if (index < 0)
        return;
    if (label.isEmpty())
        label = index == 0 ? QObject::tr("Result") : QObject::tr("Result %1").arg(index + 1);
    const QJsonObject thumbnails = event.value("thumbnails").toObject();
    const QJsonObject thumbnail = thumbnails.contains("image")  ? thumbnails.value("image").toObject()
                                  : thumbnails.contains("file") ? thumbnails.value("file").toObject()
                                  : thumbnails.isEmpty()        ? QJsonObject()
                                                                : thumbnails.begin().value().toObject();
    QVariantMap result{{"id", node}, {"label", label}, {"width", thumbnail.value("width").toInt()},
                       {"height", thumbnail.value("height").toInt()}, {"url", QString()}, {"full", QString()}, {"text", QString()}};
    const QString type = thumbnail.value("type").toString();
    const QString media = thumbnail.value("mediaPath").toString();
    if ((type == QLatin1String("video") || type == QLatin1String("audio")) && !media.isEmpty()) {
        const QString url = QUrl::fromLocalFile(media).toString();
        result.insert("kind", type);
        result.insert("url", url);
        result.insert("full", url);
        result.insert("text", thumbnail.value("label").toString());
    } else if (!thumbnail.value("url").toString().isEmpty()) {
        const QString source = thumbnail.value("source").toString();
        result.insert("kind", QStringLiteral("image"));
        result.insert("url", thumbnail.value("url").toString());
        result.insert("full", source.isEmpty() ? thumbnail.value("url").toString() : QUrl::fromLocalFile(source).toString());
    } else {
        result.insert("kind", QStringLiteral("text"));
        result.insert("text", thumbnail.value("label").toString());
        // A text result has no thumbnail to name it: it is its words (a sink's, else the node's own `text`).
        if (result.value("text").toString().isEmpty()) {
            const QJsonObject shown = event.value("shown").toObject();
            const QJsonObject values = shown.isEmpty() ? event.value("outputs").toObject() : shown;
            QJsonValue value = values.value(values.contains("text") ? "text" : "value");
            if (!value.isString() && !value.isDouble() && !values.isEmpty())
                value = values.begin().value();
            QString words = value.isString() ? value.toString() : value.isDouble() ? QString::number(value.toDouble()) : QString();
            if (words.size() > maxShownText) {
                result.insert("whole", words);
                words.truncate(words.at(maxShownText - 1).isHighSurrogate() ? maxShownText - 1 : maxShownText); // never half a character
            }
            result.insert("text", words);
        }
    }
    // A list result (2.7, 12.7): every item, in order, each as a result of its own; the result itself stands for the first, so a
    // consumer that knows no lists (Save as…, the takes' thumbnail) still has a picture.
    if (const QVariantList items = itemsOf(event); items.size() >= 2) {
        const QVariantMap first = items.first().toMap();
        for (const char *key : {"kind", "url", "full", "text", "width", "height"})
            if (first.contains(QLatin1String(key)))
                result.insert(QLatin1String(key), first.value(QLatin1String(key)));
        result.insert("items", items);
    }
    // In the block's order, one per output.
    for (int i = 0; i < list.size(); ++i)
        if (list.at(i).toMap().value("id") == node) {
            list[i] = result;
            return;
        }
    int at = 0;
    while (at < list.size() && order.indexOf(list.at(at).toMap().value("id").toString()) < index)
        ++at;
    list.insert(at, result);
}

void AppView::clearText(TabState &state) {
    if (state.writing.isEmpty())
        return;
    state.writing.clear();
    emit liveTextChanged();
}

void AppView::end(const QString &tab, const QString &status) {
    TabState &state = m_state[tab];
    const QString finished = state.run;
    state.run.clear();
    state.clock.stop(status);
    state.progress = -1;
    state.item = -1;
    state.items = 0;
    state.liveFrame.clear();
    clearText(state);
    state.status = status == QLatin1String("ok") ? QStringLiteral("done")
                   : status == QLatin1String("cancelled") ? QStringLiteral("cancelled")
                                                          : QStringLiteral("failed");
    if (state.status == QLatin1String("failed"))
        state.error = state.details.isEmpty() ? QObject::tr("The run did not finish.")
                                              : state.details.first().toMap().value("message").toString();
    syncTake(state);
    // A run cancelled before it made anything leaves no take: nothing of it to look at or reuse.
    if (state.status == QLatin1String("cancelled") && !state.takes.isEmpty() && state.takes.first().run == finished
        && state.takes.first().results.isEmpty()) {
        state.takes.removeFirst();
        if (state.pinned == finished)
            state.pinned.clear();
    }
    if (tab == m_tab) {
        emit runChanged();
        emit progressChanged();
    }
    // Repeat: the next run when this one made something and the next would differ (a seed varies: a tab not shown is checked when
    // it is); an edit made while it ran (Live) is owed the same way.
    // A run that ended at a Pause or Choose Images (9.10) made nothing to repeat: Repeat waits for the person's Continue.
    if (state.live == QLatin1String("repeat") && state.waiting.valid())
        state.liveDirty = false;
    else if (state.live == QLatin1String("repeat") && state.status == QLatin1String("done") && (tab != m_tab || repeatVaries()))
        state.liveDirty = true;
    if (tab == m_tab)
        emit liveChanged(); // repeatWaits
    if (state.liveDirty && state.live != QLatin1String("off"))
        scheduleLive(tab);
}

void AppView::onEvent(const QString &run, const QJsonObject &event) {
    const auto replaying = m_replaying.constFind(run);
    if (replaying != m_replaying.constEnd()) {
        replayEvent(replaying.value(), run, event);
        return;
    }
    const QString tab = tabOfRun(run);
    if (tab.isEmpty())
        return;
    TabState &state = m_state[tab];
    const QString kind = event.value("event").toString();
    const bool current = tab == m_tab;
    // The answer a text node writes (#837); its end, like the run's, is shown at once.
    if (kind == QLatin1String("node.text")) {
        state.writing.take(event);
        if (current && !m_textTimer.isActive())
            m_textTimer.start();
        return;
    }
    if (!state.writing.isEmpty() && !state.writing.take(event).isEmpty() && current)
        emit liveTextChanged();
    if (kind == QLatin1String("run.started")) {
        state.status = QStringLiteral("running");
        state.clock.start();
        syncTake(state);
        if (current)
            emit runChanged();
    } else if (kind == QLatin1String("node.running")) {
        state.progress = -1;
        state.item = -1;
        state.items = 0;
        if (current)
            emit progressChanged();
    } else if (kind == QLatin1String("node.progress")) {
        state.progress = std::clamp(event.value("value").toDouble(), 0.0, 1.0);
        state.item = event.contains("items") ? event.value("item").toInt(-1) : -1;
        state.items = event.contains("items") ? event.value("items").toInt() : 0;
        if (current)
            emit progressChanged();
    } else if (kind == QLatin1String("node.done") || kind == QLatin1String("node.cached")) {
        // The app's own outputs are the app's results; the other nodes' pictures are the graph's.
        addResult(state.outputs, state.results, event);
        if (!state.takes.isEmpty())
            recordPicture(state.takes.first(), event);
        syncTake(state);
        if (current)
            emit runChanged();
    } else if (kind == QLatin1String("node.waiting")) {
        // The run ended at a Pause or Choose Images (9.10): the stage shows what it holds, and Continue goes on from it.
        TabState::Waiting waiting;
        waiting.node = event.value("node").toString();
        for (const QJsonValue &hash : event.value("held").toArray())
            waiting.held << hash.toString();
        waiting.resolved = event.value("auto").toObject();
        const QJsonObject shown = event.value("shown").toObject();
        const QJsonObject lists = event.value("thumbnails").toObject();
        const QJsonObject items = event.value("itemThumbnails").toObject();
        if (shown.contains("images")) {
            waiting.kind = QStringLiteral("choose");
            for (const QJsonValue &item : items.value("images").toArray())
                waiting.urls << item.toObject().value("url").toString();
            if (waiting.urls.isEmpty() && lists.contains("images"))
                waiting.urls << lists.value("images").toObject().value("url").toString();
        } else {
            waiting.kind = QStringLiteral("pause");
            const QJsonValue value = shown.value("value");
            waiting.text = value.isString() ? value.toString() : QString();
            if (lists.contains("value"))
                waiting.urls << lists.value("value").toObject().value("url").toString();
            for (const QJsonValue &item : items.value("value").toArray())
                waiting.urls << item.toObject().value("url").toString();
        }
        // The pictures already picked in the node (a rerun keeps them): not known here, the stage starts with none.
        waiting.document = state.lastDocument;
        waiting.workflow = state.lastWorkflow;
        waiting.seeds = state.lastSeeds;
        state.waiting = waiting;
        if (current)
            emit runChanged();
    } else if (kind == QLatin1String("node.preview")) {
        // A step picture of a node at work (a Sampler's): the stage shows the newest while the run goes.
        const QString url = event.value("thumbnails").toObject().value("preview").toObject().value("url").toString();
        if (!url.isEmpty()) {
            state.liveFrame = url;
            if (current)
                emit progressChanged();
        }
    } else if (kind == QLatin1String("node.error")) {
        const Error error = Error::fromJson(event.value("error").toObject());
        addDetail(state, error.message, error.hint);
        if (current)
            emit runChanged();
    } else if (kind == QLatin1String("run.done")) {
        for (const QJsonValue &value : event.value("errors").toArray()) {
            const Error error = Error::fromJson(value.toObject());
            if (error.severity != Error::Severity::Warning)
                addDetail(state, error.message, error.hint);
        }
        end(tab, event.value("status").toString());
    }
}

} // namespace fugue

namespace fugue {

// --- takes (#389) ---------------------------------------------------------------

namespace {
QString fileNameOf(const QString &path) { return QFileInfo(path).fileName(); }
} // namespace

QString AppView::inputsLine(const QMap<QString, QJsonValue> &values, const QMap<QString, QString> &modes) const {
    QStringList parts;
    for (const QVariant &entry : m_fields) {
        const QVariantMap field = entry.toMap();
        const QString key = field.value("key").toString(), kind = field.value("kind").toString(), label = field.value("label").toString();
        if (kind == QLatin1String("mask") || kind == QLatin1String("model"))
            continue;
        if (kind == QLatin1String("seed")) {
            // The number the run used: the form's (a take's own), else the one the workflow holds; a seed left to chance has none.
            const QVariant number = values.contains(key) ? values.value(key).toVariant() : field.value("value");
            parts << (modes.value(key) == QLatin1String("random") || !number.isValid() || number.isNull()
                          ? tr("seed new each run")
                          : tr("seed %1").arg(qint64(number.toDouble())));
            continue;
        }
        if (!values.contains(key))
            continue;
        const QJsonValue value = values.value(key);
        if (kind == QLatin1String("image")) {
            parts << fileNameOf(value.toString());
        } else if (kind == QLatin1String("toggle")) {
            parts << (value.toBool() ? label : tr("no %1").arg(label.toLower()));
        } else if (value.isDouble()) {
            parts << QStringLiteral("%1 %2").arg(label).arg(value.toDouble());
        } else {
            QString text = value.toString().simplified();
            if (text.size() > 40)
                text = text.left(39) + QStringLiteral("…");
            if (!text.isEmpty())
                parts << (kind == QLatin1String("text") ? QStringLiteral("“%1”").arg(text) : text);
        }
    }
    QString line = parts.join(QStringLiteral(" · "));
    if (line.size() > 160)
        line = line.left(159) + QStringLiteral("…");
    return line;
}

QVariantMap AppView::waiting() const {
    const TabState::Waiting &waiting = m_state.value(m_tab).waiting;
    if (!waiting.valid() || busy())
        return {};
    QVariantList items;
    for (int i = 0; i < waiting.urls.size(); ++i)
        items.append(QVariantMap{{"url", waiting.urls.at(i)}, {"picked", i < waiting.held.size() && waiting.picked.contains(waiting.held.at(i))}});
    QString say = tr("Waiting for you");
    bool enabled = true;
    if (waiting.kind == QLatin1String("choose") && waiting.held.size() > 1) {
        const int picked = int(std::count_if(waiting.held.cbegin(), waiting.held.cend(), [&](const QString &hash) { return waiting.picked.contains(hash); }));
        say = picked == 0 ? tr("Click the ones to keep") : tr("%1 of %2 picked").arg(picked).arg(waiting.held.size());
        enabled = picked > 0;
    }
    return {{"node", waiting.node}, {"kind", waiting.kind}, {"text", waiting.text}, {"items", items}, {"say", say}, {"enabled", enabled}};
}

bool AppView::togglePick(int index) {
    TabState &state = m_state[m_tab];
    TabState::Waiting &waiting = state.waiting;
    if (!waiting.valid() || waiting.kind != QLatin1String("choose") || index < 0 || index >= waiting.held.size() || busy())
        return false;
    if (!waiting.picked.removeOne(waiting.held.at(index)))
        waiting.picked << waiting.held.at(index);
    emit runChanged();
    return true;
}

QString AppView::continueWaiting() {
    refresh();
    TabState &state = m_state[m_tab];
    const TabState::Waiting waiting = state.waiting;
    if (!m_app || !waiting.valid() || busy() || waiting.held.isEmpty())
        return {};
    QString answerInput, answer;
    if (waiting.kind == QLatin1String("pause")) {
        answerInput = QStringLiteral("approved");
        answer = waiting.held.first();
    } else {
        QStringList picks = waiting.picked;
        if (picks.isEmpty() && waiting.held.size() == 1)
            picks = waiting.held;
        if (picks.isEmpty())
            return {};
        answerInput = QStringLiteral("picks");
        answer = QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(picks)).toJson(QJsonDocument::Compact));
    }
    // The same run again from the node: what the run drew before it is written back, so the pictures looked at are the ones that go on.
    // The form as it is now, bound again, with the seeds the paused run used: a field changed after the pause (an upscale factor) takes
    // effect, and one before the node (the prompt) changes what the node holds, so its answer no longer fits and it waits again.
    QMap<QString, QJsonValue> given = state.values;
    for (auto seed = waiting.seeds.cbegin(); seed != waiting.seeds.cend(); ++seed)
        given.insert(seed.key(), seed.value());
    Result<Document> bound = app::bindApp(m_document, *m_app, given);
    if (bound)
        resetOwnCameras(bound.value(), given);
    if (!bound) {
        addDetail(state, bound.errors().first().message, bound.errors().first().hint);
        state.error = bound.errors().first().message;
        state.status = QStringLiteral("failed");
        emit runChanged();
        return {};
    }
    RunRequest request;
    request.document = withUses(bound.value(), usesOf(m_tab));
    request.document.graph.runOn = m_workflowRunOn;
    // The take record is the form as it is now (the seeds the paused run used), not the paused run's.
    QJsonObject valuesJson, modesJson;
    QMap<QString, QString> modes = state.seedModes;
    for (auto it = given.cbegin(); it != given.cend(); ++it)
        valuesJson.insert(it.key(), it.value());
    for (auto seed = waiting.seeds.cbegin(); seed != waiting.seeds.cend(); ++seed)
        modes.insert(seed.key(), QStringLiteral("fixed"));
    for (auto it = modes.cbegin(); it != modes.cend(); ++it)
        modesJson.insert(it.key(), it.value());
    request.document.extra = bound.value().extra;
    if (!m_takesKey.isEmpty())
        request.document.extra.insert(QLatin1String(app::takeKey), app::takeRecord(m_takesKey, valuesJson, modesJson));
    request.workflow = waiting.workflow;
    request.lanes = true;
    request.serial = m_tab; // the tab's run that waited has ended: this one follows it
    request.from = waiting.node;
    for (auto node = waiting.resolved.begin(); node != waiting.resolved.end(); ++node) {
        const QJsonObject inputs = node.value().toObject();
        for (auto input = inputs.begin(); input != inputs.end(); ++input)
            request.overrides.append(InputOverride{node.key(), input.key(), InputValue::fromJson(input.value())});
    }
    // The answers given in this take are remembered (an overriding value is for one run only), so a second wait further on does not
    // send the run back to the first: every later Continue writes all of them again.
    state.answers.insert(waiting.node, QJsonObject{{"input", answerInput}, {"value", answer}});
    for (auto node = state.answers.begin(); node != state.answers.end(); ++node) {
        const QJsonObject kept = node.value().toObject();
        request.overrides.append(InputOverride{node.key(), kept.value("input").toString(), InputValue::literal(kept.value("value"))});
    }
    request.overrides.append(InputOverride{waiting.node, QStringLiteral("resume"), InputValue::literal(QStringLiteral("stored"))});
    const QString id = m_start(request);
    state.waiting = {};
    state.run = id;
    state.status = QStringLiteral("waiting");
    state.progress = -1;
    state.error.clear();
    state.details.clear();
    state.liveFrame.clear();
    clearText(state);
    // The take of the paused run is the one going on: the new run is the same take, so its results fill in beside the first.
    if (!state.takes.isEmpty()) {
        Take &take = state.takes.first();
        take.run = id;
        take.status = state.status;
        take.values = given; // the take shows the form it was continued with
        take.seedModes = modes;
        take.line = inputsLine(given, modes);
    }
    emit runChanged();
    emit progressChanged();
    return id;
}

void AppView::recordPicture(Take &take, const QJsonObject &event) {
    const QString file = event.value("outputs").toObject().value("image").toObject().value("path").toString();
    if (!file.isEmpty())
        take.pictures.insert(event.value("node").toString(), file);
}

void AppView::syncTake(TabState &state) {
    if (state.takes.isEmpty())
        return;
    Take &take = state.takes.first();
    take.results = state.results;
    take.status = state.status;
}

int AppView::takeIndex() const {
    const QList<Take> &takes = m_state.value(m_tab).takes;
    const QString pinned = m_state.value(m_tab).pinned;
    if (m_state.value(m_tab).cleared)
        return -1;
    for (int i = 0; i < takes.size(); ++i)
        if (!pinned.isEmpty() && takes.at(i).run == pinned)
            return i;
    for (int i = 0; i < takes.size(); ++i)
        if (!takes.at(i).results.isEmpty())
            return i;
    return takes.isEmpty() ? -1 : 0;
}

QVariantList AppView::takes() const {
    QVariantList list;
    const TabState state = m_state.value(m_tab);
    const int shown = takeIndex();
    for (int i = 0; i < state.takes.size(); ++i) {
        const Take &take = state.takes.at(i);
        QString url;
        for (const QVariant &result : take.results)
            if (result.toMap().value("kind").toString() == QLatin1String("image")) {
                url = result.toMap().value("url").toString();
                break;
            }
        list << QVariantMap{{"run", take.run}, {"status", take.status},
                            {"pending", take.status == QLatin1String("waiting") || take.status == QLatin1String("running")},
                            {"url", url}, {"count", take.results.size()}, {"line", take.line}, {"shown", i == shown},
                            {"persisted", take.persisted}};
    }
    return list;
}

QVariantList AppView::shownResults() const {
    const TabState state = m_state.value(m_tab);
    const int index = takeIndex();
    return index < 0 ? QVariantList() : state.takes.at(index).results;
}

QString AppView::shownInputs() const {
    const TabState state = m_state.value(m_tab);
    const int index = takeIndex();
    return index < 0 ? QString() : state.takes.at(index).line;
}

void AppView::selectTake(int index) {
    TabState &state = m_state[m_tab];
    if (index < 0 || index >= state.takes.size())
        return;
    state.pinned = index == 0 ? QString() : state.takes.at(index).run;
    state.cleared = false;
    requestTake(state.takes[index]);
    emit runChanged();
}

void AppView::ensureTake(int index) {
    TabState &state = m_state[m_tab];
    if (index >= 0 && index < state.takes.size())
        requestTake(state.takes[index]);
}

// A take read back from History: its results are replayed from its run folder, once.
void AppView::requestTake(Take &take) {
    if (!take.persisted || take.requested || !m_replay)
        return;
    take.requested = true;
    m_replaying.insert(take.run, m_tab);
    m_replay(take.run);
}

void AppView::loadStored(TabState &state) {
    state.storedFor = m_takesKey;
    if (m_runsRoot.isEmpty() || m_takesKey.isEmpty())
        return;
    QSet<QString> have;
    for (const Take &take : std::as_const(state.takes))
        have.insert(take.run);
    for (const app::StoredTake &stored :
         app::storedTakes(m_runsRoot, m_takesKey, maxTakes, 400, app::clearedThrough(m_runsRoot, m_takesKey))) {
        if (have.contains(stored.run) || state.takes.size() >= maxTakes)
            continue;
        Take take;
        take.run = stored.run;
        take.status = stored.status == QLatin1String("ok") ? QStringLiteral("done") : QStringLiteral("failed");
        for (auto it = stored.values.begin(); it != stored.values.end(); ++it)
            take.values.insert(it.key(), it.value());
        for (auto it = stored.modes.begin(); it != stored.modes.end(); ++it)
            take.seedModes.insert(it.key(), it.value().toString());
        take.line = inputsLine(take.values, take.seedModes);
        take.persisted = true;
        state.takes.append(take);
    }
    // The stage shows the newest take that made something: its results are asked for now, the others when the strip draws them.
    for (Take &take : state.takes)
        if (take.persisted && take.status == QLatin1String("done")) {
            requestTake(take);
            break;
        }
}

void AppView::replayEvent(const QString &tab, const QString &run, const QJsonObject &event) {
    TabState &state = m_state[tab];
    const QString kind = event.value("event").toString();
    for (Take &take : state.takes) {
        if (take.run != run)
            continue;
        if (kind == QLatin1String("node.done") || kind == QLatin1String("node.cached")) {
            addResult(state.outputs, take.results, event);
            recordPicture(take, event);
        }
        break;
    }
    if (kind == QLatin1String("run.done"))
        m_replaying.remove(run);
    if (tab == m_tab && (kind == QLatin1String("run.done") || kind == QLatin1String("node.done") || kind == QLatin1String("node.cached")))
        emit runChanged();
}

// --- Live (#471) ------------------------------------------------------------------

void AppView::setLiveMode(const QString &mode) {
    if (!m_app || !QStringList{"off", "live", "repeat"}.contains(mode) || (mode == QLatin1String("repeat") && !canRepeat()))
        return;
    TabState &state = m_state[m_tab];
    if (state.live == mode)
        return;
    state.live = mode;
    state.liveDirty = false;
    m_liveTimer.stop();
    emit liveChanged();
    if (mode == QLatin1String("repeat") && !busy()) {
        state.liveDirty = true;
        liveFire(); // starts at once when nothing goes; else the end of the run chains
    }
}

void AppView::inputEdited() {
    if (!m_app)
        return;
    TabState &state = m_state[m_tab];
    if (state.live != QLatin1String("live"))
        return;
    state.liveDirty = true;
    m_liveTimer.start(); // each change restarts the wait: one run once the form has been still
}

void AppView::scheduleLive(const QString &tab) {
    // After the event that ended a run, and only for the tab shown (a tab not shown is owed its run until it is).
    if (tab != m_tab)
        return;
    QTimer::singleShot(0, this, [this, tab] {
        if (tab == m_tab)
            liveFire();
    });
}

void AppView::liveFire() {
    if (!m_app)
        return;
    TabState &state = m_state[m_tab];
    if (state.live == QLatin1String("off") || !state.liveDirty || !m_problem.isEmpty())
        return;
    if (state.status == QLatin1String("running"))
        return; // never cut a run that works: end() starts the owed one
    if (state.status == QLatin1String("waiting") && !state.run.isEmpty()) {
        // Superseded before it began: it leaves the queue and its take goes, as a cancelled run's does.
        const QString old = state.run;
        if (m_cancel)
            m_cancel(old);
        state.run.clear();
        state.status = QStringLiteral("idle");
        for (int i = 0; i < state.takes.size(); ++i)
            if (state.takes.at(i).run == old) {
                state.takes.removeAt(i);
                break;
            }
        if (state.pinned == old)
            state.pinned.clear();
    }
    state.liveDirty = false;
    m_liveRun = true;
    run();
    m_liveRun = false;
}

void AppView::reuseInputs(int index) {
    TabState &state = m_state[m_tab];
    if (!m_app || index < 0 || index >= state.takes.size())
        return;
    const Take &take = state.takes.at(index);
    state.values = take.values;
    state.seedModes = take.seedModes;
    for (const QVariant &field : std::as_const(m_fields))
        emit valueChanged(field.toMap().value("key").toString());
}

QString AppView::runAgain(int index) {
    reuseInputs(index);
    return run();
}

QString AppView::saveResult(const QString &fileUrl, const QUrl &destination) {
    const QString from = QUrl(fileUrl).toLocalFile();
    if (from.isEmpty() || !QFileInfo(from).isFile() || !destination.isLocalFile())
        return tr("There is no file to save.");
    const QString to = destination.toLocalFile();
    if (QFileInfo(to) == QFileInfo(from))
        return {};
    if (QFile::exists(to) && !QFile::remove(to))
        return tr("Could not replace %1.").arg(fileNameOf(to));
    return QFile::copy(from, to) ? QString() : tr("Could not save %1.").arg(fileNameOf(to));
}

QString AppView::imageKey() const {
    for (const QVariant &field : m_fields)
        if (field.toMap().value("kind").toString() == QLatin1String("image"))
            return field.toMap().value("key").toString();
    return {};
}

QString AppView::useResultAsInput(const QString &key, const QString &fileUrl) {
    const QString path = QUrl(fileUrl).toLocalFile();
    return path.isEmpty() ? tr("Only a picture can be used as an input.") : storeImages({path}, key);
}

QVariantList AppView::resultPictures() const {
    QVariantList list;
    const QList<Take> &takes = m_state.value(m_tab).takes;
    for (int i = 0; i < takes.size(); ++i)
        for (const QVariant &entry : takes.at(i).results) {
            // A list result gives each of its pictures; a single value, itself.
            const QVariantList parts = entry.toMap().value("items").toList();
            for (const QVariant &part : parts.isEmpty() ? QVariantList{entry} : parts) {
                const QVariantMap result = part.toMap();
                const QString path = QUrl(result.value("full").toString()).toLocalFile();
                if (result.value("kind").toString() != QLatin1String("image") || path.isEmpty() || !QFileInfo::exists(path))
                    continue;
                list << QVariantMap{{"path", path}, {"url", result.value("url")},
                                    {"name", tr("%1 · %2").arg(fileNameOf(path)).arg(takes.size() - i)}};
            }
        }
    return list;
}

void AppView::useSample(const QString &key) {
    for (const QVariant &entry : std::as_const(m_fields)) {
        const QVariantMap field = entry.toMap();
        if (field.value("key").toString() != key || field.value("kind").toString() != QLatin1String("image"))
            continue;
        const QString sample = field.value("sample").toString();
        if (sample.isEmpty())
            return;
        followPicture(key, sample);
        m_state[m_tab].values.insert(key, sample);
        emit valueChanged(key);
        inputEdited();
        return;
    }
}

} // namespace fugue
