#include "canvas/widget_edit.h"

#include "workflow/image_inputs.h"
#include "workflow/model_downloads.h"
#include "workflow/model_picker.h"

#include "canvas/canvas_model.h"
#include "canvas/input_links.h"
#include "engine/characters.h"
#include "engine/compiler.h"
#include "engine/file_hashes.h"
#include "engine/group_library.h"
#include "engine/host_fetch.h"
#include "engine/list_map.h"
#include "engine/model_download.h"
#include "engine/model_family.h"
#include "engine/sandbox.h"
#include "engine/model_inspect.h"
#include "engine/model_library.h"
#include "engine/model_name.h"
#include "engine/model_speed.h"
#include "engine/model_use.h"
#include "engine/registry.h"
#include "engine/settings.h"
#include "engine/skills.h"
#include "open_outside.h"

#include "typed_number.h"

#include <QFileInfo>
#include <QJsonArray>
#include <QPointer>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QTimer>
#include <QUndoStack>
#include <QUrl>

#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>
#include <vector>

using namespace fugue;

namespace {

constexpr double maxSeed = 9007199254740991.0; // 2^53 - 1 (2.1)

QString label(const InputSpec &spec) { return spec.label.isEmpty() ? spec.name : spec.label; }

double stepOf(const InputSpec &spec) {
    if (spec.step && *spec.step > 0)
        return *spec.step;
    return spec.integer ? 1 : 0.1;
}

// Rounds to the step's decimals, so 0.1 + 0.2 is 0.3.
double rounded(double value, const InputSpec &spec) {
    if (spec.integer)
        return std::round(value);
    const QString text = QString::number(stepOf(spec), 'g', 15);
    const int point = text.indexOf('.');
    const int decimals = point < 0 || text.contains('e') ? 0 : int(text.size() - point - 1);
    const double scale = std::pow(10.0, std::min(decimals, 12));
    return std::round(value * scale) / scale;
}

double clamped(double value, const InputSpec &spec) {
    if (spec.min)
        value = std::max(value, *spec.min);
    if (spec.max)
        value = std::min(value, *spec.max);
    return value;
}

// The Count `node` holds for the seed input `seedInput` of its type, or nullopt when the type has no Count on it. A Count that is
// linked or not a number is taken as 1: the next run is at least new.
std::optional<int> countOn(const Registry &registry, const Node &node, const QString &seedInput) {
    const NodeType *type = registry.nodeTypeFor(node.type, node.version.major);
    const InputSpec *count = type ? type->countFor(seedInput) : nullptr;
    if (!count)
        return std::nullopt;
    const InputValue value = node.inputs.value(count->name);
    const QJsonValue number = value.isEmpty() ? count->defaultValue : value.kind() == InputValue::Kind::Literal ? value.literal() : QJsonValue();
    return number.isDouble() ? int(std::clamp(number.toDouble(), 1.0, double(kMaxMappedItems))) : 1;
}

// How far a seed advances after a run: the node's Count when it has one on that seed (2.7: the run made Count items at seed to seed + Count - 1).
// A seed with no Count of its own that an output of the same name hands on (Seed, 14.2) takes the largest Count of the seeds that output is
// linked to on this level, so a shared seed's next batch is new pictures too; else 1.
int seedStep(const Registry &registry, const Nodes &nodes, const QString &id, const QString &seedInput) {
    if (const std::optional<int> own = countOn(registry, nodes.value(id), seedInput))
        return *own;
    int step = 1;
    for (const Node &consumer : nodes)
        for (auto in = consumer.inputs.cbegin(); in != consumer.inputs.cend(); ++in)
            if (in->kind() == InputValue::Kind::Link && in->from().node == id && in->from().port == seedInput)
                step = std::max(step, countOn(registry, consumer, in.key()).value_or(1));
    return step;
}

double advancedSeed(double now, int step, const InputSpec &seed) {
    return double(wrapSeed(qint64(now), step, seed.min ? qint64(*seed.min) : 0, seed.max ? qint64(*seed.max) : (1LL << 53) - 1));
}

// The increment list of a node's layout entry (6.2's increment seeds).
QStringList incrementing(const Document &document, const QString &node) {
    QStringList names;
    const QJsonArray list =
        document.layout.value("nodes").toObject().value(node).toObject().value("increment").toArray();
    for (const QJsonValue &each : list)
        names << each.toString();
    return names;
}

void setIncrementing(Document &document, const QString &node, const QString &input, bool on) {
    QJsonObject layout = document.layout;
    QJsonObject nodes = layout.value("nodes").toObject();
    QJsonObject entry = nodes.value(node).toObject();
    QStringList names = incrementing(document, node);
    names.removeAll(input);
    if (on)
        names << input;
    names.sort();
    if (names.isEmpty())
        entry.remove("increment");
    else
        entry.insert("increment", QJsonArray::fromStringList(names));
    nodes.insert(node, entry);
    layout.insert("nodes", nodes);
    document.layout = layout;
}

} // namespace

WidgetEdit::WidgetEdit(const Registry *registry, CanvasModel *canvas, QObject *parent)
    : QObject(parent), m_registry(registry), m_canvas(canvas) {
    connect(&m_canvases, &CanvasChoices::changed, this, &WidgetEdit::canvasesChanged);
    const auto bump = [this] {
        ++m_graphRevision;
        emit graphChanged();
    };
    connect(canvas, &CanvasModel::documentReset, this, bump);
    for (auto changed : {&CanvasModel::documentReset, &CanvasModel::documentReplaced, &CanvasModel::scopeChanged, &CanvasModel::undoChanged})
        connect(canvas, changed, this, &WidgetEdit::refreshSkills);
    connect(canvas, &CanvasModel::runStateChanged, this, &WidgetEdit::refreshSkills);
    connect(canvas, &CanvasModel::undoChanged, this, bump);
    connect(canvas, &CanvasModel::documentReplaced, this, [this] {
        if (m_picks.isEmpty())
            return;
        // Those of the document that went. A tab left keeps its picks with its undo stack (Workflows), which is this one again once the
        // tab is shown: they are stored then, when the document and its stack are both in place.
        m_picks.removeIf([this](const Pick &pick) { return !pick.tab || pick.tab == m_canvas->undoStack(); });
        ++m_hashRevision;
        emit hashingChanged();
        QMetaObject::invokeMethod(this, &WidgetEdit::storePicks, Qt::QueuedConnection);
    });
    connect(canvas, &CanvasModel::scopeChanged, this, [this] {
        storePicks();
        ++m_hashRevision;
        emit hashingChanged();
    });
    connect(canvas, &CanvasModel::documentReset, this, [this] {
        if (!editing())
            return;
        m_session = {};
        emit sessionEnded();
    });
}

WidgetEdit::Target WidgetEdit::target(const QString &node, const QString &input) const {
    const InputSpec *spec = m_canvas->inputSpec(node, input);
    if (!spec || !m_registry || spec->type.list)
        return {};
    Target target;
    target.kind = m_registry->portKind(spec->type.type);
    target.widget = target.kind == PortKind::Resource ? QStringLiteral("model") : spec->widget();
    if (target.widget.isEmpty())
        return {};
    target.spec = spec;
    return target;
}

WidgetEdit::Target WidgetEdit::canvasTarget(const QString &node, const QString &input) const {
    const Target t = target(node, input);
    return t.widget == QLatin1String("canvas") ? t : Target{};
}

QVariantList WidgetEdit::canvases() { return m_canvases.rows(); }

QVariantList WidgetEdit::skills(const QString &node, const QString &input) const {
    QVariantList rows;
    if (!target(node, input).spec)
        return rows;
    const QString current = value(node, input).toString().trimmed();
    const QString home = skillHome(m_canvas->workflowFile(), m_canvas->document().extra);
    std::optional<SkillSource> group;
    bool canCopy = false;
    for (const SkillChoice &skill : skillChoices(home)) {
        // A heading wherever the place the skills come from changes.
        if (group != skill.source) {
            group = skill.source;
            rows << QVariantMap{{"text", skillSourceName(skill.source)}, {"heading", true}, {"enabled", false}};
        }
        const bool checked = skill.name == current;
        canCopy = canCopy || (checked && skill.source != SkillSource::Workflow);
        rows << QVariantMap{{"text", skill.name}, {"value", skill.name}, {"checked", checked},
                            {"note", skill.description.left(160)}};
    }
    if (!current.isEmpty()) {
        rows << QVariantMap{{"separator", true}};
        const QVariantMap view = skillView(node, input);
        if (view.value("updated").toBool()) {
            const bool kept = view.value("kept").toBool();
            rows << QVariantMap{{"text", tr("Keep the previous version")}, {"value", QVariantMap{{"keep", true}}}, {"enabled", kept},
                                {"note", kept ? tr("Skill updated since this node last ran. The text it ran with goes into skills beside the workflow.")
                                              : tr("Skill updated since this node last ran. Its previous text is not here any more.")}};
        }
        rows << QVariantMap{{"text", tr("View skill…")}, {"value", QVariantMap{{"view", true}}}};
        rows << QVariantMap{{"text", tr("Open skill folder")}, {"value", QVariantMap{{"folder", true}}},
                            {"enabled", view.value("canOpen").toBool()}};
    }
    if (canCopy) {
        const bool saved = !m_canvas->workflowFile().isEmpty();
        rows << QVariantMap{{"text", tr("Copy to this workflow")}, {"value", QVariantMap{{"copy", true}}}, {"enabled", saved},
                            {"note", saved ? tr("Into skills beside the workflow, to edit it or keep it as it is now.")
                                           : tr("Save the workflow first.")}};
    }
    return rows;
}

QString WidgetEdit::copySkill(const QString &node, const QString &input) {
    if (!target(node, input).spec)
        return {};
    const QString file = m_canvas->workflowFile();
    const Result<QString> copy = copySkillHere(file.isEmpty() ? QString() : skillHome(file, {}), value(node, input).toString());
    if (!copy)
        return copy.error().message;
    return *copy == value(node, input).toString() ? QString() : setValue(node, input, *copy);
}

QString WidgetEdit::skillInput(const QString &node) const {
    const int row = m_canvas->rowOf(node);
    if (row < 0)
        return {};
    for (const CanvasModel::Port &port : m_canvas->m_rows[size_t(row)].inputs)
        if (port.widgetType == QLatin1String("skill") && !value(node, port.name).toString().trimmed().isEmpty()
            && m_canvas->m_document.graph.nodes.value(node).inputs.value(port.name).kind() != InputValue::Kind::Link)
            return port.name;
    return {};
}

QString WidgetEdit::skillNode(const QString &target) const {
    const QStringList selected = m_canvas->selectedIds();
    const QString node = !target.isEmpty() ? target : selected.size() == 1 ? selected.first() : QString();
    return !node.isEmpty() && !skillInput(node).isEmpty() ? node : QString();
}

std::optional<SkillChange> WidgetEdit::skillChange(const QString &node, const QString &input) const {
    const Node &held = m_canvas->scopeDocument().graph.nodes.value(node);
    if (held.inputs.value(input).kind() == InputValue::Kind::Link)
        return std::nullopt;
    return changedSkill(m_canvas->workflowFile(), runPath(node), input, value(node, input).toString());
}

QString WidgetEdit::runPath(const QString &node) const {
    const QString scope = m_canvas->scopePath();
    return scope.isEmpty() ? node : scope + QLatin1Char('/') + node;
}

bool WidgetEdit::skillUpdated(const QString &node, const QString &input) const { return skillChange(node, input).has_value(); }

QString WidgetEdit::keepSkill(const QString &node, const QString &input) {
    if (!target(node, input).spec)
        return {};
    const Result<QString> copy = keepPreviousSkill(m_canvas->workflowFile(), runPath(node), input, value(node, input).toString());
    if (!copy)
        return copy.error().message;
    return setValue(node, input, *copy);
}

QVariantMap WidgetEdit::skillView(const QString &node, const QString &input) const {
    const QString name = value(node, input).toString().trimmed();
    const Result<FoundSkill> found = locateSkill(skillHome(m_canvas->workflowFile(), m_canvas->document().extra), name);
    QVariantMap view{{"has", false}, {"name", name}, {"canOpen", false}, {"builtIn", false}, {"updated", false}, {"kept", false}};
    if (const std::optional<SkillChange> change = skillChange(node, input)) {
        view.insert("updated", true);
        view.insert("kept", change->kept);
    }
    if (!found) {
        view.insert("error", found.error().message);
        return view;
    }
    view.insert("source", skillOrigin(*found));
    view.insert("builtIn", found->source == SkillSource::BuiltIn);
    view.insert("canOpen", true);
    const Result<Skill> skill = readSkill(found->folder);
    if (!skill) {
        view.insert("error", skill.error().message);
        return view;
    }
    QStringList files;
    for (const QList<SkillFile> *list : {&skill->files, &skill->notices})
        for (const SkillFile &file : *list)
            files << file.path;
    files.removeFirst(); // SKILL.md, the text shown
    view.insert("has", true);
    view.insert("version", shortSkillVersion(skillHash(*skill)));
    view.insert("text", QString::fromUtf8(skill->files.first().bytes));
    view.insert("files", files);
    return view;
}

QString WidgetEdit::openSkillFolder(const QString &node, const QString &input) {
    const Result<FoundSkill> found =
        locateSkill(skillHome(m_canvas->workflowFile(), m_canvas->document().extra), value(node, input).toString());
    if (!found)
        return found.error().message;
    const QUrl url = QUrl::fromLocalFile(found->folder);
    if (m_canvas->m_openUrl)
        m_canvas->m_openUrl(url);
    else
        fugue::openOutside(url);
    return {};
}

namespace {
// A style file's text in a menu note or tooltip: never read as rich text.
QString plain(QString text) { return text.replace(QLatin1Char('<'), QChar(0x2039)); }
constexpr int kProblemsShown = 5;
} // namespace

QList<StyleCard> WidgetEdit::cardsAt(const QString &node, const QString &input) const {
    return styleCards(m_canvas->scopeDocument(), node, input);
}

const PromptStyles &WidgetEdit::styleLibrary() {
    if (!m_styles)
        m_styles = PromptStyles::load();
    return *m_styles;
}

QVariantMap WidgetEdit::noStyleRow(const QString &current) {
    return {{"text", tr("No style")}, {"value", QString()}, {"checked", current.isEmpty()}};
}

QString WidgetEdit::textIn(const QString &node, const QString &input) const {
    const QVariant stored = value(node, input);
    return (stored.isValid() ? stored : spec(node, input).value("default")).toString();
}

QVariantList WidgetEdit::characters(const QString &node, const QString &input) const {
    QVariantList rows;
    if (target(node, input).widget != QLatin1String("character"))
        return rows;
    const QString current = textIn(node, input);
    const QStringList names = characterNames();
    if (!current.isEmpty() && !names.contains(current))
        rows << QVariantMap{{"text", tr("%1 (not saved)").arg(current)}, {"value", current}, {"checked", true}};
    for (const QString &name : names)
        rows << QVariantMap{{"text", name}, {"value", name}, {"checked", name == current}};
    if (rows.isEmpty())
        rows << QVariantMap{{"text", tr("No character saved yet")}, {"note", tr("Save one with Save Character.")}, {"enabled", false}};
    return rows;
}

QVariantList WidgetEdit::styles(const QString &node, const QString &input) {
    QVariantList rows;
    if (target(node, input).widget != QLatin1String("style"))
        return rows;
    m_styles = PromptStyles::load();
    const QStringList &problems = m_styles->problems();
    for (const QString &problem : problems.mid(0, kProblemsShown))
        rows << QVariantMap{{"text", tr("Not loaded")}, {"note", plain(problem)}, {"enabled", false}};
    if (problems.size() > kProblemsShown)
        rows << QVariantMap{{"text", tr("%n more not loaded", nullptr, int(problems.size()) - kProblemsShown)}, {"enabled", false}};

    const QString current = textIn(node, input);
    const PromptStyle *picked = m_styles->find(current);
    bool edited = false;
    for (const StyleCard &card : cardsAt(node, input))
        edited = edited || (picked && !card.description.port.isEmpty() && card.description.held.kind() != InputValue::Kind::Link
                            && card.description.text() != styleText(*picked, styleUseOf(card.use.text())));
    rows << noStyleRow(current);
    for (const QVariant &each : styleRows(*m_styles, current)) {
        QVariantMap row = each.toMap();
        if (edited && row.value("checked").toBool())
            row.insert("note", tr("Edited. Pick it again to restore its text."));
        rows << row;
    }
    return rows;
}

QVariantList WidgetEdit::styleRows(const PromptStyles &styles, const QString &current) {
    QVariantList rows;
    QStringList categories;
    for (const PromptStyle &style : styles.all())
        if (!categories.contains(style.category))
            categories << style.category;
    for (const QString &category : std::as_const(categories)) {
        rows << QVariantMap{{"text", category.isEmpty() ? tr("Other") : category}, {"heading", true}, {"enabled", false}};
        for (const PromptStyle &style : styles.all())
            if (style.category == category)
                rows << QVariantMap{{"text", style.label},
                                    {"value", style.id},
                                    {"keywords", style.tags.join(QLatin1Char(' ')) + QLatin1Char(' ') + style.description},
                                    {"tip", plain(style.description)},
                                    {"checked", style.id == current}};
    }
    return rows;
}

QString WidgetEdit::styleName(const QString &id) {
    const PromptStyle *style = styleLibrary().find(id);
    return style ? style->label : tr("%1 (not on this computer)").arg(id);
}

void WidgetEdit::setBox(const QString &node, const QString &input, const QString &text) {
    if (!check(node, input, text).isEmpty())
        return;
    // An empty text takes the value away, unless that would bring back text from under it (a group's own value).
    if (text.isEmpty() && spec(node, input).value("default").toString().isEmpty())
        unset(node, input);
    else
        setText(node, input, text);
}

bool WidgetEdit::pickStyle(const QString &node, const QString &input, const QString &id) {
    if (target(node, input).widget != QLatin1String("style") || !check(node, input, id).isEmpty())
        return false;
    if (!id.isEmpty() && !styleLibrary().find(id))
        return false;
    const QList<StyleCard> cards = cardsAt(node, input);
    for (const StyleCard &card : cards) {
        QString why = styleRefusal(card, id);
        // Inside a group, a Description the group's card gives its value would not take the text either.
        if (why.isEmpty() && !id.isEmpty())
            why = setOnGroup(node, card.description.port);
        if (!why.isEmpty()) {
            emit notice(why);
            return false;
        }
    }
    QList<std::pair<QString, QString>> writes;
    for (const StyleCard &card : cards)
        writes += styleWrites(card, id, styleUseOf(card.use.text()), styleLibrary(), StyleChange::Picked);
    m_canvas->beginEdit();
    setBox(node, input, id);
    for (const auto &[box, text] : std::as_const(writes))
        setBox(node, box, text);
    m_canvas->endEdit(tr("Pick style"));
    return true;
}

void WidgetEdit::setStyleUse(const QString &node, const QString &input, const QJsonValue &value) {
    m_canvas->beginEdit(); // ends a typing session first, so the boxes are read as they were left
    QList<std::pair<QString, QString>> writes;
    for (const StyleCard &card : cardsAt(node, input))
        writes += styleWrites(card, card.style.text(), styleUseOf(value.toString()), styleLibrary(), StyleChange::UseSwitched);
    write(node, input, value, stepText(node, input));
    for (const auto &[box, text] : std::as_const(writes))
        setBox(node, box, text);
    m_canvas->endEdit(stepText(node, input));
}

QVariantMap WidgetEdit::canvasRow(const QString &id) { return id.isEmpty() ? QVariantMap() : m_canvases.row(id); }

QString WidgetEdit::useCanvas(const QString &node, const QString &input, const QString &id) {
    if (!canvasTarget(node, input).spec)
        return tr("%1 is not a canvas input.").arg(input);
    return setText(node, input, id);
}

QString WidgetEdit::importCanvas(const QString &node, const QString &input, const QString &path, const QString &name) {
    if (!canvasTarget(node, input).spec)
        return tr("%1 is not a canvas input.").arg(input);
    QString id;
    if (const QString why = m_canvases.makeFromFile(path, name, &id); !why.isEmpty())
        return why;
    return setText(node, input, id);
}

namespace {
const char *const kRegionNumbers[] = {"x", "y", "width", "height", "padding", "scale", "max_megapixels", "multiple"};
}

QVariantMap WidgetEdit::regionState(const QString &node) const {
    if (!canvasTarget(node, "canvas").spec)
        return {};
    for (const char *name : kRegionNumbers)
        if (!target(node, QLatin1String(name)).spec)
            return {};
    const Node &n = m_canvas->m_document.graph.nodes.value(node);
    const auto linked = [&n](const char *name) { return n.inputs.value(QLatin1String(name)).kind() == InputValue::Kind::Link; };
    const auto number = [&](const char *name) {
        QVariant stored = value(node, QLatin1String(name));
        return (stored.isValid() ? stored : spec(node, QLatin1String(name)).value("default")).toDouble();
    };
    const auto text = [&](const char *name) {
        QVariant stored = value(node, QLatin1String(name));
        return (stored.isValid() ? stored : spec(node, QLatin1String(name)).value("default")).toString();
    };
    QVariantMap state{{"ok", true},
                      {"canvas", text("canvas")},
                      {"revision", text("revision").isEmpty() ? QStringLiteral("head") : text("revision")},
                      {"storeRoot", m_canvases.storeRoot()},
                      {"canvasLinked", linked("canvas")},
                      {"maskLinked", linked("mask")},
                      {"revisionLinked", linked("revision")},
                      {"editable", !(linked("x") || linked("y") || linked("width") || linked("height"))},
                      // Region 1.2 (#230): the selection painted in a Canvas view, a hash; "" for none (an older Region has no such input).
                      {"selection", target(node, QStringLiteral("selection")).spec ? text("selection") : QString()},
                      {"selectionWritable", target(node, QStringLiteral("selection")).spec != nullptr && !linked("selection")}};
    for (const char *name : kRegionNumbers)
        state.insert(QLatin1String(name) == QLatin1String("max_megapixels") ? QStringLiteral("cap") : QLatin1String(name), number(name));
    // Region 1.3 (#242): the target size and the feather shape the model's size; an older Region has no target (0).
    state.insert(QStringLiteral("target"), target(node, QStringLiteral("target_megapixels")).spec ? number("target_megapixels") : 0.0);
    state.insert(QStringLiteral("feather"), target(node, QStringLiteral("feather")).spec ? number("feather") : 0.0);
    return state;
}

bool WidgetEdit::setRegion(const QString &node, int x, int y, int width, int height) {
    const QVariantMap now = regionState(node);
    if (now.isEmpty() || !now.value("editable").toBool())
        return false;
    const QVariantMap wanted{{"x", x}, {"y", y}, {"width", width}, {"height", height}};
    QStringList changed;
    for (auto it = wanted.cbegin(); it != wanted.cend(); ++it)
        if (it.value().toInt() != now.value(it.key()).toInt())
            changed << it.key();
    // A rectangle drawn replaces a painted selection (as a new selection does in Photoshop): the node reads the rectangle.
    const bool dropSelection = !now.value("selection").toString().isEmpty() && now.value("selectionWritable").toBool();
    if (changed.isEmpty() && !dropSelection)
        return false;
    m_canvas->beginEdit();
    for (const QString &name : std::as_const(changed))
        setValue(node, name, wanted.value(name).toInt());
    if (dropSelection)
        setText(node, QStringLiteral("selection"), QString());
    m_canvas->endEdit(tr("Pick region"));
    return true;
}

bool WidgetEdit::setSelection(const QString &node, const QString &selection, int x, int y, int width, int height) {
    const QVariantMap now = regionState(node);
    if (now.isEmpty() || !now.value("selectionWritable").toBool())
        return false;
    const bool rect = now.value("editable").toBool();
    const QVariantMap wanted{{"x", x}, {"y", y}, {"width", width}, {"height", height}};
    QStringList changed;
    for (auto it = wanted.cbegin(); rect && it != wanted.cend(); ++it)
        if (it.value().toInt() != now.value(it.key()).toInt())
            changed << it.key();
    if (changed.isEmpty() && now.value("selection").toString() == selection)
        return false;
    m_canvas->beginEdit();
    setText(node, QStringLiteral("selection"), selection);
    for (const QString &name : std::as_const(changed))
        setValue(node, name, wanted.value(name).toInt());
    m_canvas->endEdit(tr("Use selection"));
    return true;
}

QUndoStack *WidgetEdit::undoStack() const { return m_canvas->undoStack(); }
qint64 WidgetEdit::undoStepTime(const QString &node) const { return m_canvas->undoStepTime(node); }
qint64 WidgetEdit::redoStepTime(const QString &node) const { return m_canvas->redoStepTime(node); }
void WidgetEdit::undoDocument() { m_canvas->undo(); }
void WidgetEdit::redoDocument() { m_canvas->redo(); }


QString WidgetEdit::nodeName(const QString &node) const { return m_canvas ? m_canvas->nodeName(node) : QString(); }

QVariantList WidgetEdit::regionNodes() const {
    QVariantList out;
    if (!m_canvas)
        return out;
    for (const QString &id : m_canvas->m_document.graph.nodes.keys()) {
        const QVariantMap state = regionState(id);
        if (state.value("ok").toBool()) {
            const QString name = nodeName(id);
            out.append(QVariantMap{{"id", id}, {"name", name.isEmpty() ? id : name}, {"canvas", state.value("canvas")}});
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const QVariant &a, const QVariant &b) {
        return a.toMap().value("name").toString().localeAwareCompare(b.toMap().value("name").toString()) < 0;
    });
    return out;
}

QString WidgetEdit::addRegionNode(const QString &canvas, const QVariantMap &rect) {
    if (!m_canvas || canvas.isEmpty())
        return {};
    const QVariantList center = m_canvas->view().value("center").toList();
    const qreal x = center.size() == 2 ? center.at(0).toReal() : 0, y = center.size() == 2 ? center.at(1).toReal() : 0;
    // One EditCommand, not a macro: the step is read back as one (a Canvas view's Undo asks it whether it made the region it follows).
    m_canvas->beginEdit();
    const QString id = m_canvas->addNode(QStringLiteral("fugue/canvas-region"), x, y);
    if (!id.isEmpty()) {
        setText(id, QStringLiteral("canvas"), canvas);
        setRegion(id, rect.value("x").toInt(), rect.value("y").toInt(), rect.value("width").toInt(), rect.value("height").toInt());
    }
    m_canvas->endEdit(tr("Add a Canvas Region"));
    return id;
}

QVariantMap WidgetEdit::spec(const QString &node, const QString &input) const {
    const Target t = target(node, input);
    if (!t.spec)
        return {};
    const InputSpec &s = *t.spec;
    QVariantMap map{{"widget", t.widget},
                    {"type", s.type.type.toString()},
                    {"label", label(s)},
                    {"integer", s.integer},
                    {"optional", s.optional},
                    {"step", stepOf(s)},
                    {"syntax", s.syntax}};
    if (s.min)
        map.insert("min", *s.min);
    if (s.max)
        map.insert("max", *s.max);
    if (s.choices)
        map.insert("choices", *s.choices);
    if (!s.defaultValue.isUndefined())
        map.insert("default", s.defaultValue.toVariant());
    return map;
}

QVariant WidgetEdit::value(const QString &node, const QString &input) const {
    const InputValue value = m_canvas->m_document.graph.nodes.value(node).inputs.value(input);
    if (value.isEmpty() || value.kind() == InputValue::Kind::Link)
        return {};
    return value.toJson().toVariant();
}

QString WidgetEdit::source(const QString &node, const QString &input) const {
    const InputValue value = m_canvas->m_document.graph.nodes.value(node).inputs.value(input);
    if (value.kind() != InputValue::Kind::Link)
        return {};
    const PortRef from = value.from();
    const int row = m_canvas->rowOf(from.node);
    const QString title = row >= 0 ? m_canvas->m_rows[size_t(row)].title : from.node;
    const CanvasModel::Port *port = m_canvas->findPort(from.node, from.port, true);
    return QStringLiteral("%1 · %2").arg(title, port ? port->label : from.port);
}

QString WidgetEdit::parse(const Target &t, const QString &text, QJsonValue *value, bool *unsetIt) const {
    const InputSpec &s = *t.spec;
    *unsetIt = false;
    const bool canUnset = s.optional || !s.defaultValue.isUndefined();
    if (t.widget == "spin" || t.widget == "slider" || t.widget == "seed") {
        QString number = text.trimmed();
        if (number.isEmpty()) {
            if (!canUnset)
                return tr("%1 needs a value.").arg(label(s));
            *unsetIt = true;
            return {};
        }
        // One rule for every typed number (typed_number.h): a point always, a comma only where the
        // language writes the decimal point as one, never a thousands separator. Numbers in a
        // workflow file are JSON numbers and never come through here.
        const QLocale locale;
        if (const std::optional<double> d = fugue::TypedNumber::read(number, locale)) {
            *value = *d;
            return {};
        }
        if (number.count(',') + number.count('.') > 1
            || (number.contains(',') && locale.decimalPoint() != QStringLiteral(",")))
            return tr("%1 has a thousands separator or a decimal separator this language does not use; type it "
                      "without grouping, as 1000 or %2.").arg(number, locale.toString(0.5));
        return tr("%1 is not a number.").arg(text.trimmed());
    }
    if (t.widget == "model") {
        const QString name = text.trimmed();
        if (name.isEmpty()) {
            if (!s.optional)
                return tr("%1 needs a value.").arg(label(s));
            *unsetIt = true;
            return {};
        }
        *value = QJsonObject{{"resource", s.type.type.toString()}, {"name", name}};
        return {};
    }
    const QString textValue = t.widget == "color" ? text.trimmed() : text;
    if (textValue.isEmpty() && s.optional && s.defaultValue.isUndefined()) {
        *unsetIt = true;
        return {};
    }
    *value = textValue;
    return {};
}

QString WidgetEdit::checkValue(const Target &t, const QJsonValue &value) const {
    const Errors errors = checkLiteral(*t.spec, value, t.kind);
    if (errors.isEmpty())
        return {};
    const Error &first = errors.first();
    return first.hint.isEmpty() ? first.message : first.message + ' ' + first.hint;
}

QString WidgetEdit::setOnGroup(const QString &node, const QString &input) const {
    return m_canvas->setOnGroupProblem(node, input);
}

QString WidgetEdit::check(const QString &node, const QString &input, const QString &text) const {
    const Target t = target(node, input);
    if (!t.spec)
        return tr("%1 cannot be edited here.").arg(input);
    if (const QString problem = setOnGroup(node, input); !problem.isEmpty())
        return problem;
    if (m_canvas->m_document.graph.nodes.value(node).inputs.value(input).kind() == InputValue::Kind::Link)
        return tr("%1 is linked; take the link out to type a value.").arg(label(*t.spec));
    QJsonValue value;
    bool unsetIt = false;
    if (const QString problem = parse(t, text, &value, &unsetIt); !problem.isEmpty())
        return problem;
    return unsetIt ? QString() : checkValue(t, value);
}

WidgetEdit::~WidgetEdit() {
    // A model being hashed, or headers being read, are not waited for: the next pick or open
    // reads them again (m_work stops them as it goes).
}

void WidgetEdit::write(const QString &node, const QString &input, const QJsonValue &value, const QString &text, const QStringList &pinned,
                       const QString &host) {
    if (!setOnGroup(node, input).isEmpty())
        return; // the face never offers it; a value written here would never run
    Document document = m_canvas->scopeDocument();
    if (!document.graph.nodes.contains(node))
        return;
    // Any other value for the input replaces a file still being hashed for it.
    if (dropPick(node, input)) {
        ++m_hashRevision;
        emit hashingChanged();
    }
    m_canvas->followPicture(document, node, input, value.toString());
    m_canvas->followCamera(document, node, input, value);
    Node &n = document.graph.nodes[node];
    if (value.isUndefined())
        n.inputs.remove(input);
    else
        n.inputs.insert(input, InputValue::fromJson(value));
    // Host pins (#735) carry a marker in the layout, {host, by: "<node>.<input>"}: a pick that is not a remote one takes back exactly the
    // pins this input's earlier remote pick set, and a pin the person set themselves (no marker) is never overwritten or cleared.
    {
        QJsonObject layoutNodes = document.layout.value("nodes").toObject();
        const QString by = node + QLatin1Char('.') + input;
        bool touched = false;
        for (auto it = layoutNodes.begin(); it != layoutNodes.end(); ++it) {
            QJsonObject entry = it.value().toObject();
            const QJsonObject mark = entry.value("host_pin").toObject();
            if (mark.value("by").toString() != by || !document.graph.nodes.contains(it.key()))
                continue;
            if (host.isEmpty() || !pinned.contains(it.key())) {
                Node &pinnedNode = document.graph.nodes[it.key()];
                if (pinnedNode.provider == mark.value("host").toString())
                    pinnedNode.provider.clear();
                entry.remove("host_pin");
                it.value() = entry;
                touched = true;
            }
        }
        for (const QString &id : pinned) {
            if (!document.graph.nodes.contains(id))
                continue;
            Node &target = document.graph.nodes[id];
            QJsonObject entry = layoutNodes.value(id).toObject();
            const QJsonObject mark = entry.value("host_pin").toObject();
            const bool ours = !mark.isEmpty() && target.provider == mark.value("host").toString();
            if (!target.provider.isEmpty() && !ours)
                continue; // the person's own pin stays
            if (ours && mark.value("by").toString() != by && mark.value("host").toString() != host) {
                m_pinNotice = tr("Models on two hosts: %1 stays pinned to %2.").arg(id, mark.value("host").toString());
                continue; // another input's host: not re-pinned silently
            }
            target.provider = host;
            entry.insert("host_pin", QJsonObject{{"host", host}, {"by", ours ? mark.value("by").toString() : by}});
            layoutNodes.insert(id, entry);
            touched = true;
        }
        if (touched)
            document.layout.insert("nodes", layoutNodes);
    }
    // The session's own value goes into its open edit; anything else is an edit of its own,
    // which ends the session first (CanvasModel::beginEdit).
    const bool inSession = editing() && m_session.node == node && m_session.input == input;
    const bool wasWriting = m_writing;
    m_writing = inSession;
    m_canvas->commit(document, text);
    m_writing = wasWriting;
}

QString WidgetEdit::stepText(const QString &node, const QString &input) const {
    const InputSpec *spec = m_canvas->inputSpec(node, input);
    return tr("Edit %1").arg(spec ? label(*spec) : input);
}

QString WidgetEdit::setText(const QString &node, const QString &input, const QString &text) {
    if (const QString problem = check(node, input, text); !problem.isEmpty())
        return problem;
    QJsonValue value;
    bool unsetIt = false;
    parse(target(node, input), text, &value, &unsetIt);
    write(node, input, unsetIt ? QJsonValue(QJsonValue::Undefined) : value, stepText(node, input));
    return {};
}

QString WidgetEdit::setValue(const QString &node, const QString &input, const QVariant &value) {
    const Target t = target(node, input);
    if (!t.spec)
        return tr("%1 cannot be edited here.").arg(input);
    if (const QString problem = setOnGroup(node, input); !problem.isEmpty())
        return problem;
    if (m_canvas->m_document.graph.nodes.value(node).inputs.value(input).kind() == InputValue::Kind::Link)
        return tr("%1 is linked; take the link out to type a value.").arg(label(*t.spec));
    const QJsonValue json = QJsonValue::fromVariant(value);
    if (json.isUndefined() || json.isNull())
        return tr("%1 needs a value.").arg(label(*t.spec));
    if (const QString problem = checkValue(t, json); !problem.isEmpty())
        return problem;
    const QList<StyleCard> cards = cardsAt(node, input);
    if (std::any_of(cards.cbegin(), cards.cend(), [&input](const StyleCard &card) { return card.use.port == input; }))
        setStyleUse(node, input, json);
    else
        write(node, input, json, stepText(node, input));
    return {};
}

QString WidgetEdit::setPath(const QString &node, const QString &input, const QVariant &url) {
    const QUrl asUrl = url.toUrl();
    const QString path = asUrl.isLocalFile() ? asUrl.toLocalFile() : url.toString();
    return setText(node, input, path);
}

QString WidgetEdit::setColor(const QString &node, const QString &input, const QColor &color) {
    if (!color.isValid())
        return tr("%1 is not a color.").arg(color.name());
    QString text = color.name(QColor::HexRgb);
    if (color.alpha() != 255) // HexArgb is #aarrggbb; 6.2 wants the alpha last
        text += color.name(QColor::HexArgb).mid(1, 2);
    return setText(node, input, text);
}

bool WidgetEdit::canPasteImage(const QString &node, const QString &input) const {
    return m_canvas->images() && m_canvas->images()->accepts(node, input);
}

bool WidgetEdit::pasteImage(const QString &node) {
    return m_canvas->images() && m_canvas->images()->pasteInto(node);
}

QVariantList WidgetEdit::recentInputs() const {
    return m_canvas->images() ? m_canvas->images()->recent() : QVariantList();
}

bool WidgetEdit::useInput(const QString &node, const QString &path) {
    return m_canvas->images() && m_canvas->images()->use(node, path);
}

void WidgetEdit::unset(const QString &node, const QString &input) {
    if (!target(node, input).spec || !m_canvas->m_document.graph.nodes.contains(node) || !setOnGroup(node, input).isEmpty())
        return;
    write(node, input, QJsonValue::Undefined, stepText(node, input));
}

// --- sessions ------------------------------------------------------------------

void WidgetEdit::begin(const QString &node, const QString &input) {
    if (editing())
        finish();
    if (!target(node, input).spec || !m_canvas->m_document.graph.nodes.contains(node) || !setOnGroup(node, input).isEmpty())
        return;
    // Opened before the session exists, so it is not taken for another edit.
    m_canvas->beginEdit();
    m_session = {node, input, m_canvas->m_document.graph.nodes.value(node).inputs.value(input), true};
}

QString WidgetEdit::preview(const QString &text) {
    if (!editing())
        return tr("The edit has ended.");
    if (!m_canvas->m_document.graph.nodes.contains(m_session.node))
        return tr("The node is gone.");
    return setText(m_session.node, m_session.input, text);
}

QString WidgetEdit::previewValue(const QVariant &value) {
    if (!editing())
        return tr("The edit has ended.");
    if (!m_canvas->m_document.graph.nodes.contains(m_session.node))
        return tr("The node is gone.");
    return setValue(m_session.node, m_session.input, value);
}

void WidgetEdit::finish() {
    if (!editing())
        return;
    const QString text = stepText(m_session.node, m_session.input);
    m_session = {};
    if (m_canvas->m_editDepth > 0)
        m_canvas->endEdit(text);
}

QVariantList WidgetEdit::textInputs(const QString &node) const {
    QVariantList found;
    const int row = m_canvas->rowOf(node);
    if (row < 0)
        return found;
    for (const CanvasModel::Port &port : m_canvas->m_rows[size_t(row)].inputs) {
        if (port.widgetType != QLatin1String("multiline") && port.widgetType != QLatin1String("line"))
            continue;
        const bool linked = m_canvas->m_document.graph.nodes.value(node).inputs.value(port.name).kind() == InputValue::Kind::Link
                            || m_canvas->groupSet(node, port.name); // set on the group: not typed into here
        const InputSpec *spec = m_canvas->inputSpec(node, port.name);
        found.append(QVariantMap{{"name", port.name}, {"label", port.label}, {"widget", port.widgetType}, {"linked", linked},
                                 {"syntax", spec ? spec->syntax : QString()}});
    }
    return found;
}

QString WidgetEdit::typeInto(const QString &node, const QString &input, const QString &text) {
    if (m_session.node != node || m_session.input != input)
        begin(node, input);
    return preview(text);
}

void WidgetEdit::finishInto(const QString &node, const QString &input) {
    if (m_session.node == node && m_session.input == input)
        finish();
}

QVariantMap WidgetEdit::linkedText(const QString &node, const QString &input) const {
    const QString from = m_canvas->linkedFrom(node, input);
    if (from.isEmpty())
        return {{"linked", false}};
    const InputValue value = m_canvas->m_document.graph.nodes.value(node).inputs.value(input);
    const CanvasModel::Port *port = m_canvas->findPort(from, value.from().port, true);
    const QVariantMap texts = m_canvas->runTexts(from);
    const bool has = texts.contains(value.from().port);
    return {{"linked", true},
            {"source", from},
            {"sourceTitle", m_canvas->nodeTitle(from)},
            {"output", port ? port->label : value.from().port},
            {"has", has},
            {"text", has ? texts.value(value.from().port).toString() : QString()}};
}

void WidgetEdit::endSession() {
    if (!editing())
        return;
    finish();
    emit sessionEnded();
}

void WidgetEdit::cancel() {
    if (!editing())
        return;
    if (m_canvas->m_document.graph.nodes.contains(m_session.node)) {
        const QJsonValue before = m_session.before.isEmpty() ? QJsonValue(QJsonValue::Undefined)
                                                             : m_session.before.toJson();
        write(m_session.node, m_session.input, before, stepText(m_session.node, m_session.input));
    }
    finish();
}

// --- numbers -------------------------------------------------------------------

double WidgetEdit::stepped(const QString &node, const QString &input, double from, int steps) const {
    const Target t = target(node, input);
    if (!t.spec)
        return from;
    return clamped(rounded(from + steps * stepOf(*t.spec), *t.spec), *t.spec);
}

double WidgetEdit::valueAt(const QString &node, const QString &input, double share) const {
    const Target t = target(node, input);
    if (!t.spec)
        return 0;
    const InputSpec &s = *t.spec;
    const double low = s.min.value_or(0), high = s.max.value_or(1);
    const double step = stepOf(s);
    const double v = low + std::round(std::clamp(share, 0.0, 1.0) * (high - low) / step) * step;
    return clamped(rounded(v, s), s);
}

double WidgetEdit::fraction(const QString &node, const QString &input, double value) const {
    const Target t = target(node, input);
    if (!t.spec)
        return 0;
    const double low = t.spec->min.value_or(0), high = t.spec->max.value_or(1);
    return high > low ? std::clamp((value - low) / (high - low), 0.0, 1.0) : 0;
}

QString WidgetEdit::numberText(double value) {
    if (std::abs(value) <= maxSeed && value == std::floor(value))
        return QString::number(qint64(value));
    return QString::number(value, 'g', 15);
}

// --- seeds ---------------------------------------------------------------------

QString WidgetEdit::seedMode(const QString &node, const QString &input) const {
    if (target(node, input).widget != QLatin1String("seed"))
        return {};
    // A group-set seed is the card's: its mode is the one the card's input has, where it is set.
    if (const auto set = m_canvas->groupSet(node, input)) {
        if (set->value.kind() == InputValue::Kind::Auto)
            return QStringLiteral("random");
        const std::optional<Document> held = CanvasModel::levelOf(m_canvas->m_root, set->level);
        return held && incrementing(*held, set->node).contains(set->input) ? QStringLiteral("increment") : QStringLiteral("fixed");
    }
    const InputValue value = m_canvas->m_document.graph.nodes.value(node).inputs.value(input);
    if (value.kind() == InputValue::Kind::Auto)
        return QStringLiteral("random");
    return incrementing(m_canvas->m_document, node).contains(input) ? QStringLiteral("increment")
                                                                     : QStringLiteral("fixed");
}

double WidgetEdit::randomSeed(const InputSpec &spec) const {
    const double low = std::max(0.0, spec.min.value_or(0)), high = std::min(maxSeed, spec.max.value_or(maxSeed));
    if (high <= low)
        return low;
    return low + double(QRandomGenerator::global()->bounded(quint64(high - low) + 1));
}

void WidgetEdit::setSeedMode(const QString &node, const QString &input, const QString &mode) {
    const Target t = target(node, input);
    if (t.widget != QLatin1String("seed") || !QStringList{"fixed", "random", "increment"}.contains(mode)
        || !setOnGroup(node, input).isEmpty())
        return;
    Document document = m_canvas->scopeDocument();
    Node &n = document.graph.nodes[node];
    if (n.inputs.value(input).kind() == InputValue::Kind::Link)
        return;
    if (mode == QLatin1String("random"))
        n.inputs.insert(input, InputValue::autoRandom());
    else if (n.inputs.value(input).kind() == InputValue::Kind::Auto)
        n.inputs.insert(input, InputValue::literal(lastSeed(node, input).value_or(randomSeed(*t.spec))));
    setIncrementing(document, node, input, mode == QLatin1String("increment"));
    m_canvas->commit(document, stepText(node, input));
}

std::optional<WidgetEdit::SeedAt> WidgetEdit::seedAt(const QString &node, const QString &input) const {
    const Target t = target(node, input);
    if (t.widget != QLatin1String("seed") || !setOnGroup(node, input).isEmpty() || seedMode(node, input) != QLatin1String("fixed"))
        return std::nullopt;
    const InputValue stored = m_canvas->m_document.graph.nodes.value(node).inputs.value(input);
    // Its own number, or the default the face shows while it holds none; a link, a text or a fraction is no seed to step.
    const QJsonValue held = stored.isEmpty() ? t.spec->defaultValue : stored.kind() == InputValue::Kind::Literal ? stored.literal() : QJsonValue();
    if (!held.isDouble())
        return std::nullopt;
    const double number = held.toDouble();
    if (!std::isfinite(number) || number != std::floor(number) || number < 0 || number > double(fugue::kMaxSeed))
        return std::nullopt;
    const fugue::SeedRange range = fugue::seedRange(t.spec->min, t.spec->max);
    return SeedAt{qint64(number), range.low, range.high};
}

QVariantMap WidgetEdit::seedSteps(const QString &node, const QString &input) const {
    const std::optional<SeedAt> at = seedAt(node, input);
    if (!at)
        return {{"shown", false}, {"down", false}, {"up", false}};
    return {{"shown", true}, {"down", at->value > at->low}, {"up", at->value < at->high}};
}

bool WidgetEdit::stepSeed(const QString &node, const QString &input, int steps) {
    const std::optional<SeedAt> at = seedAt(node, input);
    if (!at || steps == 0)
        return false;
    const qint64 next = fugue::steppedSeed(at->value, steps, {at->low, at->high});
    if (next == at->value)
        return false;
    write(node, input, QJsonValue(next), stepText(node, input));
    return true;
}

std::optional<double> WidgetEdit::lastSeed(const QString &node, const QString &input) const {
    // The value a run reported on the output of the same name ("Seed used"), as shown.
    bool ok = false;
    const double seed = m_canvas->m_run.value(node).values.value(input).toString().toDouble(&ok);
    return ok ? std::optional<double>(seed) : std::nullopt;
}

namespace {

// The nodes of one level of a document: the top graph's (`level` empty), or those of the definition of the group instance the
// path of instance ids leads to, whose id goes to `definition`. Null when the path leads nowhere.
const Nodes *nodesAt(const Document &document, const QStringList &level, QString *definition = nullptr) {
    const Nodes *nodes = &document.graph.nodes;
    QString id;
    for (const QString &instance : level) {
        const auto it = nodes->constFind(instance);
        const GroupDefinition *group = it == nodes->constEnd() ? nullptr : document.group(it->type);
        if (!group)
            return nullptr;
        id = it->type;
        nodes = &group->nodes;
    }
    if (definition)
        *definition = id;
    return nodes;
}

// Where the value an input of the flattened graph takes is written (as Compiler::effective reads it): on an exposed input of
// the group around the node that the instance, or a level further out, sets; else on the node itself. Nothing when the value in
// effect is an exposed input's default, which the definition holds for every instance. With `orEmpty`, a node that holds
// nothing for it is its place too (an Increment seed never set has its default).
struct Written {
    QStringList level; // the instance ids around the node it is written on
    QString node;
    QString input;
    QString key() const { return level.join(QLatin1Char('/')) + QLatin1Char('|') + node + QLatin1Char('|') + input; }
};
std::optional<Written> writtenAt(const Document &document, const QStringList &level, const QString &node, const QString &input,
                                 bool orEmpty) {
    QString definition;
    const Nodes *nodes = nodesAt(document, level, &definition);
    if (!nodes)
        return std::nullopt;
    if (const GroupDefinition *group = level.isEmpty() ? nullptr : document.group(definition)) {
        for (const GroupInput &exposed : group->inputs) {
            if (!exposed.targets.contains(PortRef{node, input}))
                continue;
            if (auto outer = writtenAt(document, level.mid(0, level.size() - 1), level.last(), exposed.name, false))
                return outer;
            if (exposed.defaultValue)
                return std::nullopt;
        }
    }
    if (!orEmpty && nodes->value(node).inputs.value(input).isEmpty())
        return std::nullopt;
    return Written{level, node, input};
}

// How many times each group definition runs: its instances in the flattened graph, through every level.
void countInstances(const Document &document, const Nodes &nodes, QHash<QString, int> &count, int depth = 0) {
    if (depth > 64) // recursion is refused on edit (5.2); this only keeps a broken file from looping
        return;
    for (const Node &node : nodes)
        if (const GroupDefinition *group = document.group(node.type)) {
            ++count[node.type];
            countInstances(document, group->nodes, count, depth + 1);
        }
}

} // namespace

Document WidgetEdit::withHeldSeeds(const HeldSeeds &seeds, QSet<QString> *held) const {
    Document document = m_canvas->document();
    if (seeds.isEmpty())
        return document;
    if (m_registry)
        embedGroupTypes(document, *m_registry);
    const QStringList shown = m_canvas->scope();
    QString shownDefinition;
    nodesAt(document, shown, &shownDefinition);
    for (const HeldSeed &seed : seeds) {
        if (seed.perInstance) {
            // The definition's own Increment seed (shown when the canvas is inside it) is kept when no instance that ran used it.
            if (held && seed.increment && seed.keepsDefinition && seed.definition == shownDefinition)
                held->insert(seed.node + QLatin1Char('/') + seed.input);
            continue;
        }
        Nodes *nodes = seed.definition.isEmpty() ? &document.graph.nodes
                       : document.groups.contains(seed.definition) ? &document.groups[seed.definition].nodes
                                                                    : nullptr;
        if (!nodes || !nodes->contains(seed.node))
            continue;
        (*nodes)[seed.node].inputs.insert(seed.input, InputValue::literal(seed.seed));
        if (held && seed.increment && seed.level == shown)
            held->insert(seed.node + QLatin1Char('/') + seed.input);
    }
    return document;
}

QList<InputOverride> WidgetEdit::heldOverrides(const HeldSeeds &seeds) {
    QList<InputOverride> overrides;
    for (const HeldSeed &seed : seeds)
        if (seed.perInstance)
            overrides << InputOverride{(seed.level + QStringList{seed.node}).join(QLatin1Char('/')), seed.input,
                                       InputValue::literal(seed.seed)};
    return overrides;
}

WidgetEdit::HeldSeeds WidgetEdit::seedsToHold(const QString &from, const SeedUsed &seedUsed) const {
    HeldSeeds seeds;
    if (!m_registry || from.isEmpty() || !seedUsed)
        return seeds;
    Document document = m_canvas->document();
    // A library or pack group named only by its type id runs from its definition, as the run embeds it (compileForRun).
    embedGroupTypes(document, *m_registry);
    // The flattened graph the run will have (3.4): what is upstream of `from` there, through the groups' faces.
    CompileOptions options;
    options.from = from;
    options.entered = m_canvas->scopePath();
    options.allowUnsetInputs = true;
    const Compilation compiled = compile(document, *m_registry, options);
    if (!compiled.ok())
        return seeds; // the run reports why; nothing to hold
    const CompiledGraph &graph = compiled.value();
    const auto inside = [&from](const QString &path) { return path == from || path.startsWith(from + QLatin1Char('/')); };
    QSet<QString> upstream;
    QStringList open;
    for (auto it = graph.nodes.constBegin(); it != graph.nodes.constEnd(); ++it)
        if (inside(it.key()))
            open << it.key();
    while (!open.isEmpty()) {
        for (const CompiledLink &link : graph.nodes.value(open.takeLast()).links())
            if (!upstream.contains(link.from.node)) {
                upstream.insert(link.from.node);
                open << link.from.node;
            }
    }
    upstream.removeIf(inside); // a loop cannot compile; the end point's own are never held
    const auto split = [](const QString &path) {
        QStringList segments = path.split(QLatin1Char('/'));
        const QString leaf = segments.takeLast();
        return std::make_pair(segments, leaf);
    };
    // A place whose value also reaches the end point or a node after it (an exposed input driving both sides) is not held:
    // that would pin the end point's own seed.
    QSet<QString> reachesOn;
    for (auto it = graph.nodes.constBegin(); it != graph.nodes.constEnd(); ++it) {
        if (upstream.contains(it.key()))
            continue;
        const auto [level, leaf] = split(it.key());
        for (auto input = it->inputs.constBegin(); input != it->inputs.constEnd(); ++input)
            if (const std::optional<Written> at = writtenAt(document, level, leaf, input.key(), true))
                reachesOn.insert(at->key());
    }
    QHash<QString, int> instances;
    countInstances(document, document.graph.nodes, instances);
    QSet<QString> done;
    for (const QString &path : std::as_const(upstream)) {
        const CompiledNode &compiledNode = graph.nodes.value(path);
        const NodeType *type = m_registry->nodeTypeFor(compiledNode.type, compiledNode.version.major);
        if (!type)
            continue;
        const auto [level, leaf] = split(path);
        for (const InputSpec &spec : type->inputs) {
            if (spec.widget() != QLatin1String("seed"))
                continue;
            const std::optional<Written> at = writtenAt(document, level, leaf, spec.name, true);
            if (!at || done.contains(at->key()) || reachesOn.contains(at->key()))
                continue;
            QString definition;
            const Nodes *nodes = nodesAt(document, at->level, &definition);
            const bool perInstance = !definition.isEmpty() && instances.value(definition) > 1; // the same definition runs elsewhere
            const InputValue value = nodes->value(at->node).inputs.value(at->input);
            const QJsonObject layout = definition.isEmpty()
                                           ? document.layout
                                           : document.layout.value("groups").toObject().value(definition).toObject();
            const bool increment = (value.isEmpty() || value.kind() == InputValue::Kind::Literal)
                                   && layout.value("nodes").toObject().value(at->node).toObject().value("increment").toArray()
                                          .contains(QJsonValue(at->input));
            if (value.kind() != InputValue::Kind::Auto && !increment)
                continue;
            const std::optional<double> seed = seedUsed(path, spec.name);
            if (!seed)
                continue;
            done.insert(at->key());
            seeds << HeldSeed{at->level, definition, at->node, at->input, *seed, increment, perInstance, false};
        }
    }
    // A definition's Increment seed that every instance running in this run had held was used by none: it does not advance.
    // Its places: each instance the run has that the seed's value reaches (as the compile reads it), held or not.
    for (HeldSeed &seed : seeds) {
        if (!seed.perInstance || !seed.increment)
            continue;
        QSet<QString> heldPlaces;
        for (const HeldSeed &other : std::as_const(seeds))
            if (other.perInstance && other.definition == seed.definition && other.node == seed.node && other.input == seed.input)
                heldPlaces.insert(Written{other.level, other.node, other.input}.key());
        seed.keepsDefinition = true;
        for (auto it = graph.nodes.constBegin(); it != graph.nodes.constEnd() && seed.keepsDefinition; ++it) {
            const NodeType *type = m_registry->nodeTypeFor(it->type, it->version.major);
            const auto [level, leaf] = split(it.key());
            if (!type || !type->input(seed.input) || type->input(seed.input)->widget() != QLatin1String("seed"))
                continue;
            const std::optional<Written> at = writtenAt(document, level, leaf, seed.input, true);
            QString definition;
            if (at && at->node == seed.node && at->input == seed.input && nodesAt(document, at->level, &definition)
                && definition == seed.definition && !heldPlaces.contains(at->key()))
                seed.keepsDefinition = false; // an instance ran on the definition's own value
        }
    }
    return seeds;
}

void WidgetEdit::advanceSeeds() { advanceSeedsExcept({}); }

void WidgetEdit::advanceSeedsExcept(const QSet<QString> &held) {
    Document document = m_canvas->scopeDocument();
    // A seed a group's card sets takes the card's value, so the card's input is what advances (when it is on Increment), at the level
    // the card is, whichever level is shown; in the same step as the seeds of the level shown.
    struct Card {
        QStringList level;
        QString node, input;
        const InputSpec *spec;
    };
    QList<Card> cards;
    for (auto it = document.graph.nodes.begin(); it != document.graph.nodes.end(); ++it) {
        for (const QString &input : incrementing(document, it.key())) {
            if (held.contains(it.key() + QLatin1Char('/') + input))
                continue;
            const Target t = target(it.key(), input);
            const InputValue value = it.value().inputs.value(input);
            if (t.widget != QLatin1String("seed")
                || (!value.isEmpty() && value.kind() != InputValue::Kind::Literal)
                || m_canvas->groupSet(it.key(), input)) // the card's value runs; advancing this one would change nothing
                continue;
            const double now = value.isEmpty() ? t.spec->defaultValue.toDouble() : value.literal().toDouble();
            const double next = advancedSeed(now, seedStep(*m_registry, document.graph.nodes, it.key(), input), *t.spec);
            it.value().inputs.insert(input, InputValue::literal(next));
        }
        if (const int row = m_canvas->rowOf(it.key()); row >= 0 && !m_canvas->scope().isEmpty())
            for (const CanvasModel::Port &port : m_canvas->m_rows[size_t(row)].inputs) {
                const Target t = target(it.key(), port.name);
                if (t.widget != QLatin1String("seed") || held.contains(it.key() + QLatin1Char('/') + port.name))
                    continue;
                if (const auto set = m_canvas->groupSet(it.key(), port.name))
                    cards << Card{set->level, set->node, set->input, t.spec};
            }
    }
    Document whole = m_canvas->scope().isEmpty() ? document : m_canvas->merged(document);
    bool advanced = false;
    QSet<QString> done;
    for (const Card &card : std::as_const(cards)) {
        const QString key = card.level.join(QLatin1Char('/')) + QLatin1Char('|') + card.node + QLatin1Char('|') + card.input;
        const std::optional<Document> levelDoc = CanvasModel::levelOf(whole, card.level);
        if (done.contains(key) || !levelDoc || !incrementing(*levelDoc, card.node).contains(card.input))
            continue;
        done.insert(key);
        Nodes *nodes = &whole.graph.nodes;
        for (const QString &instance : card.level) {
            const auto at = nodes->find(instance);
            const auto group = at == nodes->end() ? whole.groups.end() : whole.groups.find(at->type);
            nodes = group == whole.groups.end() ? nullptr : &group->nodes;
            if (!nodes)
                break;
        }
        if (!nodes || !nodes->contains(card.node))
            continue;
        Node &node = (*nodes)[card.node];
        const InputValue value = node.inputs.value(card.input);
        if (!value.isEmpty() && value.kind() != InputValue::Kind::Literal)
            continue;
        const double next = advancedSeed(value.isEmpty() ? card.spec->defaultValue.toDouble() : value.literal().toDouble(),
                                         seedStep(*m_registry, *nodes, card.node, card.input), *card.spec);
        node.inputs.insert(card.input, InputValue::literal(next));
        advanced = true;
    }
    if (advanced)
        m_canvas->commitWhole(whole, tr("Increment seeds"));
    else
        m_canvas->commit(document, tr("Increment seeds"));
}

// --- the model picker ----------------------------------------------------------

QStringList WidgetEdit::capabilities(const QString &node, const QString &input) const {
    if (!m_registry)
        return {};
    const Document &document = m_canvas->scopeDocument();
    QString type = document.graph.nodes.value(node).type;
    int major = document.graph.nodes.value(node).version.major;
    if (!m_registry->nodeType(type)) {
        // A group's exposed input: the node type of the inner input it drives.
        const GroupDefinition *group = document.group(type);
        if (!group)
            return {};
        for (const GroupInput &exposed : group->inputs)
            if (exposed.name == input) {
                const Node &inner = group->nodes.value(exposed.targets.value(0).node);
                type = inner.type;
                major = inner.version.major;
            }
    }
    const NodeType *installed = m_registry->nodeTypeFor(type, major);
    QStringList list;
    if (installed)
        for (const QJsonValue &capability : installed->capabilities.toArray())
            list << capability.toString();
    return list;
}

QString WidgetEdit::modelsKey(const QString &node, const QString &input) const {
    const Target t = target(node, input);
    if (t.widget != QLatin1String("model"))
        return {};
    return t.spec->type.type.toString() + QLatin1Char('\n') + capabilities(node, input).join(QLatin1Char(','));
}

void WidgetEdit::requestModels(const QString &node, const QString &input) {
    const QString key = modelsKey(node, input);
    if (key.isEmpty())
        return;
    const PortType &portType = target(node, input).spec->type.type;
    const QString type = portType.toString();
    m_diskModels.insert(key, listDiskModels(library(), portType, hashes()));
    listHostModels(node, input);
    if (!m_catalogSet)
        m_catalog = ModelCatalog::load(); // read each time: a file dropped in the catalog folder shows
    m_catalogMissing.insert(key, m_catalog.missing(type, library(), portType, hashes()));
    requestFits(node, input);
    requestMarks(node, input);
    if (!m_source)
        m_source = listOfferedModels;
    m_loading.insert(key);
    ++m_modelsRevision;
    emit modelsChanged();
    QPointer<WidgetEdit> self(this);
    m_source(type, capabilities(node, input), [self, key](QList<Model> models) {
        if (!self)
            return;
        self->m_models.insert(key, std::move(models));
        self->m_loading.remove(key);
        ++self->m_modelsRevision;
        emit self->modelsChanged();
    });
}

namespace {
const QString kDiffusionModel = QStringLiteral("fugue/diffusion-model");
const QString kModel = QStringLiteral("fugue/model");
const QString kTextEncoder = QStringLiteral("fugue/text-encoder");
const QString kClipVision = QStringLiteral("fugue/clip-vision");
const QString kVae = QStringLiteral("fugue/vae");
const QString kLora = QStringLiteral("fugue/lora");
} // namespace

// The most links followed back to a diffusion model: a chain of Apply LoRAs longer than that
// gets no list order.
constexpr int kMostModelSteps = 16;

QJsonObject WidgetEdit::diffusionModelOf(const QString &node, int depth) const {
    if (depth > kMostModelSteps)
        return {};
    const auto &inputs = m_canvas->scopeDocument().graph.nodes.value(node).inputs;
    for (auto it = inputs.begin(); it != inputs.end(); ++it) {
        const InputSpec *spec = m_canvas->inputSpec(node, it.key());
        if (!spec)
            continue;
        const QString type = spec->type.type.toString();
        if (type == kDiffusionModel && it.value().kind() == InputValue::Kind::Resource)
            return it.value().handle();
        if (type == kModel && it.value().kind() == InputValue::Kind::Link) // Apply LoRA's, from Load Models
            if (QJsonObject found = diffusionModelOf(it.value().from().node, depth + 1); !found.isEmpty())
                return found;
    }
    return {};
}

QString WidgetEdit::fitsKey(const QString &node, const QString &input) { return node + QLatin1Char('\n') + input; }

void WidgetEdit::requestFits(const QString &node, const QString &input) {
    const QString key = fitsKey(node, input);
    const Target t = target(node, input);
    const QString part = t.spec->type.type.toString();
    // A part is judged against the diffusion model; a diffusion model or checkpoint only by
    // whether the helper can load it at all.
    const bool judgedAlone = part == kDiffusionModel || part == kModel;
    if (part != kTextEncoder && part != kClipVision && part != kVae && part != kLora && !judgedAlone) {
        m_fits.remove(key);
        return;
    }
    Fits &fits = m_fits[key];
    fits.byPath.clear(); // those of another diffusion model, or files no longer listed
    fits.model.clear();
    fits.asked = ++m_fitsAsked;
    // The diffusion model on the level shown: the node's (Load Models), or the one its model
    // comes from (Apply LoRA). A check reads no model file to find it: the one with the
    // handle's name will do.
    QString diffusion;
    if (!judgedAlone) {
        const QJsonObject handle = diffusionModelOf(node);
        const Result<QString> found =
            handle.isEmpty() ? Result<QString>(Error{}) : library().resolve(handle, hashes(), ModelLibrary::Hashing::RememberedOnly);
        if (!found)
            return;
        diffusion = found.value();
        fits.model = handle.value(QStringLiteral("name")).toString();
    }
    QStringList paths;
    for (const Model &model : m_diskModels.value(modelsKey(node, input)))
        paths << model.path;
    using Rule = Fit (*)(const ModelShape &, const ModelShape &);
    const Rule rule = part == kTextEncoder ? (input == QLatin1String("clip_l")   ? Rule(loadableClipFits)
                                              : input == QLatin1String("clip_g") ? Rule(loadableClipGFits)
                                                                                 : Rule(loadableTextEncoderFits))
                      : part == kClipVision ? Rule(loadableClipVisionFits)
                      : part == kVae        ? Rule(vaeFits)
                      : part == kLora       ? Rule([](const ModelShape &model, const ModelShape &lora) { return loraFits(model, lora); })
                                            : nullptr;
    // Whether `shape` fits `wanted`, and why not when it cannot be loaded; nothing when its
    // header tells nothing.
    const auto judge = [rule](const std::optional<ModelShape> &wanted,
                              const std::optional<ModelShape> &shape) -> std::optional<Judged> {
        if (shape && !shape->unloadable.isEmpty())
            return Judged{false, tr("Can't load: %1").arg(shape->unloadable)};
        const Fit fit = !rule || !wanted || !shape ? Fit::Unknown : rule(*wanted, *shape);
        return fit == Fit::Unknown ? std::nullopt : std::optional<Judged>(Judged{fit == Fit::Fits, {}});
    };

    // Headers read before: at once, so a menu opened again does not reorder under the pointer.
    std::optional<ModelShape> wanted;
    bool allKnown = diffusion.isEmpty() || m_shapes->known(diffusion, &wanted);
    QHash<QString, Judged> known;
    for (const QString &path : std::as_const(paths)) {
        std::optional<ModelShape> shape;
        if (!allKnown || !m_shapes->known(path, &shape)) {
            allKnown = false;
            break;
        }
        if (const std::optional<Judged> judged = judge(wanted, shape))
            known.insert(path, *judged);
    }
    if (allKnown) {
        fits.byPath = known;
        return;
    }
    // Else read on the pool; a later request, or the window closing, makes this one moot.
    ModelShapes *shapes = m_shapes;
    const std::shared_ptr<std::atomic_bool> stop = m_work.stopFlag();
    const int asked = fits.asked;
    m_work.read(this, [this, shapes, stop, judge, key, asked, diffusion, paths]() -> std::function<void()> {
        const std::optional<ModelShape> wanted = diffusion.isEmpty() ? std::nullopt : shapes->of(diffusion);
        QHash<QString, Judged> read;
        for (const QString &path : paths) {
            if (stop->load())
                return {};
            if (const std::optional<Judged> judged = judge(wanted, shapes->of(path)))
                read.insert(path, *judged);
        }
        return [this, key, asked, read] {
            if (m_fits.value(key).asked != asked)
                return;
            m_fits[key].byPath = read;
            ++m_modelsRevision;
            emit modelsChanged();
        };
    });
}

qint64 WidgetEdit::otherModelsMb(const QString &node, const QString &input) {
    qint64 total = 0;
    const auto &inputs = m_canvas->scopeDocument().graph.nodes.value(node).inputs;
    for (auto it = inputs.begin(); it != inputs.end(); ++it) {
        if (it.key() == input || it.value().kind() != InputValue::Kind::Resource)
            continue;
        const InputSpec *spec = m_canvas->inputSpec(node, it.key());
        const QString type = spec ? spec->type.type.toString() : QString();
        if (type != kDiffusionModel && type != kTextEncoder && type != kClipVision && type != kVae)
            continue;
        const Result<QString> found = library().resolve(it.value().handle(), hashes(), ModelLibrary::Hashing::RememberedOnly);
        if (found)
            total += QFileInfo(found.value()).size() / (1024 * 1024); // MiB, as the device's memory (fitsMemory)
    }
    return total;
}

void WidgetEdit::requestMarks(const QString &node, const QString &input) {
    const QString key = fitsKey(node, input);
    const QString type = target(node, input).spec->type.type.toString();
    Marks &marks = m_marks[key];
    marks.byPath.clear();
    marks.asked = ++m_fitsAsked;
    QList<MarkedFile> files;
    for (const Model &model : m_diskModels.value(modelsKey(node, input)))
        files.append({model.path, model.size});
    if (files.isEmpty())
        return;
    ModelShapes *shapes = m_shapes;
    const int asked = marks.asked;
    const qint64 others = otherModelsMb(node, input);
    const std::shared_ptr<std::atomic_bool> stopped = m_work.stopFlag();
    m_work.read(this, [this, shapes, key, asked, type, files, others, stopped]() -> std::function<void()> {
        const ModelSpeeds speeds;
        const QHash<QString, ModelMark> found = markModels(type, files, RecommendContext{localComputeDevice(), others, &speeds}, *shapes,
                                                           &ModelInspector::shared(), [stopped] { return stopped->load(); });
        return [this, key, asked, found] {
            if (m_marks.value(key).asked != asked)
                return;
            m_marks[key].byPath = found;
            ++m_modelsRevision;
            emit modelsChanged();
        };
    });
}

QString WidgetEdit::fitsModel(const QString &node, const QString &input) const {
    return modelDisplayName(m_fits.value(fitsKey(node, input)).model); // for the "Fits <model>" heading: a label (#840)
}

namespace {
// "this computer, gx10 (by name)".
QString placesLine(const QList<ModelAt> &at) {
    QStringList parts;
    for (const ModelAt &each : at)
        parts << sandbox::printable(placeText(each));
    return parts.join(QStringLiteral(", "));
}
} // namespace

QVariantList WidgetEdit::models(const QString &node, const QString &input, const QString &place) const {
    const QString key = modelsKey(node, input);
    if (key.isEmpty())
        return {};
    const QHash<QString, Judged> fits = m_fits.value(fitsKey(node, input)).byPath;
    const QHash<QString, ModelMark> marks = m_marks.value(fitsKey(node, input)).byPath;
    const QString type = target(node, input).spec->type.type.toString();
    const Places places = m_places.value(key);
    const bool placed = !places.disk.isEmpty() || !places.host.isEmpty(); // a host has files of the type: the rows say where
    const QString runs = placed ? runPlace(node, input) : QString();
    const QString runsHost = runs.startsWith(QLatin1String("host:")) ? runs.mid(5) : QString();
    // Narrowed to the host the node runs on, and that host takes uploads (its kept list says so): this computer's files of the type that it
    // lacks are offered after its own, as the run sends them (#756, #1148).
    const HostPlace *uploadsTo = nullptr;
    if (!runsHost.isEmpty() && place == runs)
        for (const HostPlace &host : places.hosts)
            if (host.name == runsHost && host.uploads)
                uploadsTo = &host;
    QVariantList list, uploaded;
    const QList<Model> served = m_models.value(key), disk = m_diskModels.value(key), host = m_hostModels.value(key);
    for (qsizetype i = 0; i < served.size() + disk.size() + host.size(); ++i) {
        const bool isDisk = i >= served.size() && i < served.size() + disk.size();
        const bool isHost = i >= served.size() + disk.size();
        const Model &model = isHost ? host.at(i - served.size() - disk.size()) : isDisk ? disk.at(i - served.size()) : served.at(i);
        QVariantMap entry = modelRow(model, type, marks);
        if (placed && (isDisk || isHost)) {
            const QList<ModelAt> at = isDisk ? places.disk.value(i - served.size()) : places.host.value(i - served.size() - disk.size());
            const bool sent = isDisk && uploadsTo && !atPlace(true, at, place) && uploadsTo->takesUpload(model.size) && hostTakesFile(model.name);
            if (!sent && !atPlace(isDisk, at, place))
                continue;
            entry.insert("where", placesLine(at));
            if (sent) {
                entry.insert("notAt", tr("Uploaded to %1 when run").arg(sandbox::printable(runsHost))); // the picked handle is this computer's: the run offers the upload
                entry.insert("uploadTo", runsHost);
            } else if (!atPlace(isDisk, at, runs))
                entry.insert("notAt", runsHost.isEmpty() ? tr("Not on this computer") : tr("Not on %1").arg(sandbox::printable(runsHost)));
            if (isHost && !runsHost.isEmpty() && atPlace(false, at, runs))
                entry.insert("host", runsHost); // picked on the host the node runs on
        }
        if (model.onDisk())
            if (const auto fit = fits.constFind(model.path); fit != fits.constEnd()) {
                entry.insert("fits", fit->fits); // absent when the file's header tells nothing
                if (!fit->why.isEmpty())
                    entry.insert("fitNote", fit->why);
            }
        (entry.contains("uploadTo") ? uploaded : list).append(entry);
    }
    list += uploaded;
    keepCollidingExtensions(list);
    for (const CatalogModel &model : m_catalogMissing.value(key))
        list.append(catalogRow(model));
    return list;
}

QVariantList WidgetEdit::modelPlaces(const QString &node, const QString &input) const {
    const Places places = m_places.value(modelsKey(node, input));
    QHash<QString, int> counts;
    const auto count = [&counts](bool local, const QList<ModelAt> &at) {
        ++counts[QString()];
        if (local)
            ++counts[computerPlace()];
        QSet<QString> hosts; // a host with two files of one model counts it once
        for (const ModelAt &each : at)
            if (!each.host.isEmpty())
                hosts.insert(each.host);
        for (const QString &each : std::as_const(hosts))
            ++counts[hostPlace(each)];
    };
    for (const QList<ModelAt> &at : places.disk)
        count(true, at);
    for (const QList<ModelAt> &at : places.host)
        count(false, at);
    QVariantList chips;
    for (const PlaceChip &chip : placeChips(places.hosts, counts))
        chips.append(QVariantMap{{"id", chip.id}, {"label", chip.label}, {"count", chip.count}, {"off", chip.off}, {"why", chip.why}});
    return chips;
}

QString WidgetEdit::runPlace(const QString &node, const QString &input) const {
    Q_UNUSED(input) // the node's: every model input of a node runs where its readers do
    const QString host = m_runTarget ? m_runTarget(providerNodesUsing(node)) : QString();
    return host.isEmpty() ? computerPlace() : hostPlace(host);
}

bool WidgetEdit::modelsLoading(const QString &node, const QString &input) const {
    const QString key = modelsKey(node, input);
    return !key.isEmpty() && m_loading.contains(key);
}

QString WidgetEdit::modelsEmptyText(const QString &node, const QString &input) const {
    const Target t = target(node, input);
    return fugue::modelsEmptyText(capabilities(node, input), t.spec ? &t.spec->type.type : nullptr, library());
}

QString WidgetEdit::setModel(const QString &node, const QString &input, const QVariantMap &handle) {
    if (target(node, input).widget != QLatin1String("model"))
        return tr("%1 cannot be edited here.").arg(input);
    return setValue(node, input, handle);
}

// --- models on a paired host (#735) --------------------------------------------

HostModelCache &WidgetEdit::hostCache() const { return m_hostCache ? *m_hostCache : HostModelCache::shared(); }

void WidgetEdit::setHostModels(std::function<QList<ProviderInstance>()> instances, HostModelCache *cache, HostModelCache::Make make,
                               int hashPollMs) {
    m_hashPollMs = hashPollMs;
    m_hostInstances = std::move(instances);
    m_hostCache = cache;
    m_hostMake = std::move(make);
}

QList<ProviderInstance> WidgetEdit::providerInstances() const {
    if (m_hostInstances)
        return m_hostInstances();
    if (const Result<QList<ProviderInstance>> loaded = loadProviderInstances(providersPath()); loaded.ok())
        return loaded.value();
    return {};
}

QList<ProviderInstance> WidgetEdit::pairedHelpers() const {
    QList<ProviderInstance> paired;
    for (const ProviderInstance &instance : providerInstances())
        if (instance.enabled && isPairedHelper(instance))
            paired.append(instance);
    return paired;
}

void WidgetEdit::placeHostModels(const QString &key, const PortType &type) {
    const QString resource = type.toString();
    const ModelLibrary lib = library();
    QHash<QString, QStringList> typesOfFolder;
    for (const QString &name : lib.hostFolderNames(type))
        typesOfFolder[name] << resource;
    Places places;
    places.hosts = keptHostPlaces(modelHosts(providerInstances()), hostCache(), typesOfFolder, m_registry);
    QList<Model> rows;
    if (std::any_of(places.hosts.cbegin(), places.hosts.cend(), [](const HostPlace &host) { return !host.files.isEmpty(); })) {
        const QList<Model> disk = m_diskModels.value(key);
        QList<PlaceFile> local;
        local.reserve(disk.size());
        for (const Model &file : disk)
            local.append({resource, file.name, file.size, file.handle.value(QStringLiteral("hash")).toString(), {}, 0, {}});
        const PlacedModels placed = placeModels(local, places.hosts);
        places.disk = placed.local;
        for (const HostOnlyFile &only : placed.hostOnly) {
            Model row = hostOnlyModel(only);
            row.family = modelFamily(familyKindOf(resource), QFileInfo(row.name).fileName());
            if (row.family.isEmpty() && !only.file.family.isEmpty())
                row.family = engineFamilyName(only.file.family);
            if (only.maybeHere)
                row.note = tr("A file here has its name, and could be this one.");
            rows.append(row);
            places.host.append(only.at);
        }
    }
    m_hostModels.insert(key, rows);
    m_places.insert(key, places);
}

// The kept lists now (no network), then a refresh of the stale ones in the background: the rows are rebuilt when it answers.
void WidgetEdit::listHostModels(const QString &node, const QString &input) {
    const QString key = modelsKey(node, input);
    const PortType portType = target(node, input).spec->type.type;
    placeHostModels(key, portType);
    const QList<ProviderInstance> hosts = modelHosts(providerInstances());
    if (hosts.isEmpty())
        return;
    QPointer<WidgetEdit> self(this);
    hostCache().refreshStale(hosts, HostModelCache::kTtlSeconds,
                             [self, key, portType](const HostModelList &) {
                                 if (!self)
                                     return;
                                 self->placeHostModels(key, portType);
                                 ++self->m_modelsRevision;
                                 emit self->modelsChanged();
                             },
                             m_hostMake);
}

QStringList WidgetEdit::providerNodesUsing(const QString &node) const {
    const Document document = m_canvas->scopeDocument();
    QSet<QString> reached{node};
    QStringList pinned;
    if (const NodeType *own = document.graph.nodes.contains(node) ? m_registry->nodeTypeFor(document.graph.nodes.value(node).type, document.graph.nodes.value(node).version.major) : nullptr;
        own && !own->capabilities.toArray().isEmpty())
        pinned << node; // a node that takes its own model (Generate Image)
    bool grew = true;
    while (grew) {
        grew = false;
        for (auto it = document.graph.nodes.cbegin(); it != document.graph.nodes.cend(); ++it) {
            if (reached.contains(it.key()))
                continue;
            for (auto input = it->inputs.cbegin(); input != it->inputs.cend(); ++input) {
                if (input->kind() != InputValue::Kind::Link || !reached.contains(input->from().node))
                    continue;
                const InputSpec *spec = m_canvas->inputSpec(it.key(), input.key());
                if (!spec || m_registry->portKind(spec->type.type) != PortKind::Resource)
                    continue;
                reached.insert(it.key());
                grew = true;
                const NodeType *type = m_registry->nodeTypeFor(it->type, it->version.major);
                if (type && !type->capabilities.toArray().isEmpty())
                    pinned << it.key();
                break;
            }
        }
    }
    pinned.sort();
    return pinned;
}

QString WidgetEdit::setRemoteModel(const QString &node, const QString &input, const QVariantMap &handle, const QString &host) {
    const Target t = target(node, input);
    if (t.widget != QLatin1String("model"))
        return tr("%1 cannot be edited here.").arg(input);
    if (const QString problem = setOnGroup(node, input); !problem.isEmpty())
        return problem;
    if (m_canvas->scopeDocument().graph.nodes.value(node).inputs.value(input).kind() == InputValue::Kind::Link)
        return tr("%1 is linked; take the link out to pick a model.").arg(label(*t.spec));
    const QList<ProviderInstance> helpers = pairedHelpers();
    const auto instance = std::find_if(helpers.cbegin(), helpers.cend(), [&host](const ProviderInstance &each) { return each.name == host; });
    if (instance == helpers.cend())
        return tr("%1 is not a paired helper in providers.json.").arg(host);
    QJsonObject picked = QJsonObject::fromVariantMap(handle);
    // A file the host has not hashed is named by its name and size (the row's, hostOnlyModel): the run finds it there by both, and
    // another host's file of that name is not taken for it (#848). The host is asked to hash it, so the next lists name it by content.
    picked.insert("resource", t.spec->type.type.toString());
    if (picked.value("hash").toString().isEmpty())
        askToHash(*instance, picked.value("name").toString());
    // The nodes that take this model run on the host: it is the only place that has it.
    m_pinNotice.clear();
    write(node, input, picked, tr("Pick %1 on %2").arg(picked.value("name").toString(), host), providerNodesUsing(node), host);
    return m_pinNotice;
}

// The host answered and is hashing: a failed ask keeps the last list, still hashing, and is no reason to ask again.
namespace {
bool stillHashing(const HostModelList &list) { return list.error.isEmpty() && list.hashing > 0; }
} // namespace

// Asks the host to hash the files listed under `name` (in the background, on its side), and learns the hash as it comes (pollHashing).
void WidgetEdit::askToHash(const ProviderInstance &instance, const QString &name) {
    QStringList names;
    const QSet<QString> typeFolders = library().allHostFolderNames();
    for (const HostModel &model : hostCache().cached(instance).models)
        if (model.placing(typeFolders).name == name)
            names << model.name;
    if (names.isEmpty() || hostCache().cached(instance).busy)
        return; // busy hashing already: a later pick asks again
    QPointer<WidgetEdit> self(this);
    hostCache().refresh(instance, true, names, [self, instance, names](const HostModelList &list) {
        if (!self)
            return;
        if (list.busy) { // its queue was full: once more after a short delay
            QTimer::singleShot(3000, self, [self, instance, names] {
                if (self)
                    self->hostCache().refresh(instance, true, names, [self, instance](const HostModelList &again) {
                        if (self && stillHashing(again))
                            self->pollHashing(instance, 90);
                    }, self->m_hostMake);
            });
            return;
        }
        if (stillHashing(list))
            self->pollHashing(instance, 90);
    }, m_hostMake);
}

// Asks a host that is hashing a file again in a couple of seconds, so the rows learn the hash (up to a few minutes). It stops with
// this object, when the host is no longer a paired helper here, and at the first ask that fails.
void WidgetEdit::pollHashing(const ProviderInstance &instance, int tries) {
    if (tries <= 0)
        return;
    QPointer<WidgetEdit> self(this);
    QTimer::singleShot(m_hashPollMs, this, [self, instance, tries] {
        if (!self)
            return;
        const QList<ProviderInstance> helpers = self->pairedHelpers();
        if (std::none_of(helpers.cbegin(), helpers.cend(), [&instance](const ProviderInstance &each) { return each.name == instance.name; }))
            return;
        self->hostCache().refresh(instance, false, {}, [self, instance, tries](const HostModelList &list) {
            if (!self)
                return;
            for (const QString &key : self->m_hostModels.keys())
                if (const std::optional<PortType> type = PortType::parse(key.section(QLatin1Char('\n'), 0, 0)))
                    self->placeHostModels(key, *type);
            ++self->m_modelsRevision;
            emit self->modelsChanged();
            if (stillHashing(list))
                self->pollHashing(instance, tries - 1);
        }, self->m_hostMake);
    });
}

// --- files on disk -------------------------------------------------------------

ModelLibrary WidgetEdit::library() const {
    if (m_modelRoots)
        return ModelLibrary(*m_modelRoots, m_registry);
    return ModelLibrary::current(m_registry); // with what each model folder is set to hold (#86)
}

FileHashes &WidgetEdit::hashes() { return m_work.hashes(); }

QString WidgetEdit::setDiskModel(const QString &node, const QString &input, const QString &path) {
    const Target t = target(node, input);
    if (t.widget != QLatin1String("model"))
        return tr("%1 cannot be edited here.").arg(input);
    if (const QString problem = setOnGroup(node, input); !problem.isEmpty())
        return problem;
    if (m_canvas->scopeDocument().graph.nodes.value(node).inputs.value(input).kind() == InputValue::Kind::Link)
        return tr("%1 is linked; take the link out to pick a model.").arg(label(*t.spec));
    // Only a file the library lists for the input's type: its name is what finds it again.
    const PortType &type = t.spec->type.type;
    // The files the picker listed, else the folders walked now.
    const QString key = modelsKey(node, input);
    QList<Model> files = m_diskModels.value(key);
    if (files.isEmpty())
        files = listDiskModels(library(), type, hashes());
    const QString canonical = QFileInfo(path).canonicalFilePath();
    const auto file = std::find_if(files.begin(), files.end(), [&](const Model &each) {
        return !canonical.isEmpty() && QFileInfo(each.path).canonicalFilePath() == canonical;
    });
    if (file == files.end())
        return tr("%1 is not a model file of this kind in the model folders.").arg(QFileInfo(path).fileName());
    return putFile(node, input, *file);
}

// The file as the input's value: at once when its hash is remembered, else once it has been read.
QString WidgetEdit::putFile(const QString &node, const QString &input, const Model &file, const QString &newNodeType) {
    const QString type = target(node, input).spec->type.type.toString();
    if (const QString known = hashes().known(file.path); !known.isEmpty())
        return setValue(node, input, diskHandle(type, file.name, known).toVariantMap());
    dropPick(node, input);
    Pick pick;
    pick.tab = m_canvas->undoStack();
    pick.scope = m_canvas->scopePath();
    pick.node = node;
    pick.input = input;
    pick.path = file.path;
    pick.resource = type;
    pick.name = file.name;
    pick.newNodeType = newNodeType;
    m_picks.append(pick);
    startHashing(file.path);
    ++m_hashRevision;
    emit hashingChanged();
    return {};
}

QString WidgetEdit::setListedFile(const QString &node, const QString &input, const Model &file) {
    if (const QString problem = fileRefusal(node, input, file.handle.value(QStringLiteral("resource")).toString(), file); !problem.isEmpty())
        return problem;
    if (!QFileInfo(file.path).isFile())
        return tr("%1 is not there any more.").arg(modelDisplayName(file.name));
    return putFile(node, input, file);
}

QString WidgetEdit::fileRefusal(const QString &node, const QString &input, const QString &type, const Model &file) const {
    const Target t = target(node, input);
    if (t.widget != QLatin1String("model"))
        return tr("%1 cannot be edited here.").arg(input);
    const QString wanted = t.spec->type.type.toString();
    if (wanted != type) {
        return tr("%1 takes %2 files, and %3 is not one (%4).")
            .arg(label(*t.spec), resourceKindLabel(*m_registry, wanted), modelDisplayName(file.name), resourceKindLabel(*m_registry, type));
    }
    if (const QString problem = setOnGroup(node, input); !problem.isEmpty())
        return problem;
    if (m_canvas->m_document.graph.nodes.value(node).inputs.value(input).kind() == InputValue::Kind::Link)
        return tr("%1 is linked; take the link out to pick a model.").arg(label(*t.spec));
    return {};
}

QList<WidgetEdit::ModelInput> WidgetEdit::modelInputs(const QString &node) const {
    QList<ModelInput> found;
    const int row = m_canvas->rowOf(node);
    if (row < 0)
        return found;
    for (const CanvasModel::Port &port : m_canvas->m_rows[size_t(row)].inputs)
        if (const Target t = target(node, port.name); !port.hidden && !port.notUsed && t.widget == QLatin1String("model"))
            found.append({port.name, label(*t.spec), t.spec->type.type.toString()});
    return found;
}

QString WidgetEdit::addFileNode(const QString &nodeType, const QString &input, const Model &file, qreal x, qreal y) {
    m_canvas->beginEdit();
    const QString id = m_canvas->addNode(nodeType, x, y);
    if (!id.isEmpty()) {
        if (target(id, input).widget == QLatin1String("model"))
            putFile(id, input, file, nodeType);
        m_canvas->select({id});
    }
    m_canvas->endEdit(QCoreApplication::translate("CanvasModel", "Add node"));
    return id;
}

void WidgetEdit::storeInNewNode(const Pick &pick) {
    const InputValue value = InputValue::fromJson(diskHandle(pick.resource, pick.name, pick.hash));
    m_canvas->finishGestures(); // an edit still open keeps the document it began from, which no rewrite reaches
    // Wherever the node is by now: grouped, on a level above the one shown, in the undo steps before that.
    const auto nodesOf = [&pick](Document &document) {
        QList<Node *> found;
        const auto take = [&](Nodes &nodes) {
            if (const auto node = nodes.find(pick.node); node != nodes.end() && node->type == pick.newNodeType)
                found.append(&*node);
        };
        take(document.graph.nodes);
        for (GroupDefinition &group : document.groups)
            take(group.nodes);
        return found;
    };
    m_canvas->rewriteDocuments([&](Document &document) {
        for (Node *node : nodesOf(document))
            if (node->inputs.value(pick.input).isEmpty()) // a value given since stays
                node->inputs.insert(pick.input, value);
    });
    m_canvas->contentChanged();
    Document now = m_canvas->document();
    if (nodesOf(now).isEmpty() && !m_canvas->canRedo()) // gone, and not by an undo that a redo takes back
        emit notice(tr("The node for %1 is gone, so it was not set. The file is read: add it again and it is set at once.").arg(modelDisplayName(pick.name)));
}

QVariantList WidgetEdit::onDiskOffers(const QString &node) {
    // Asked on every hover of a warning badge: the answer is kept for a moment (until a model input of the node changes, or 2 s).
    const Document level = m_canvas->scopeDocument();
    QJsonObject inputs;
    const auto here = level.graph.nodes.constFind(node);
    if (here != level.graph.nodes.constEnd())
        for (auto input = here->inputs.cbegin(); input != here->inputs.cend(); ++input)
            if (input->kind() == InputValue::Kind::Resource)
                inputs.insert(input.key(), input->handle());
    const QByteArray key = m_canvas->scopePath().toUtf8() + '\0' + node.toUtf8() + '\0' + QJsonDocument(inputs).toJson(QJsonDocument::Compact);
    if (key == m_offersKey && m_offersAge.isValid() && m_offersAge.elapsed() < 2000)
        return m_offers;
    QVariantList offers;
    const auto found = level.graph.nodes.constFind(node);
    if (found == level.graph.nodes.constEnd())
        return offers;
    const ModelLibrary models = library();
    const ModelSpeeds speeds;
    for (auto input = found->inputs.cbegin(); input != found->inputs.cend(); ++input) {
        if (input->kind() != InputValue::Kind::Resource || target(node, input.key()).widget != QLatin1String("model"))
            continue;
        const QJsonObject handle = input->handle();
        if (handle.value(QStringLiteral("hash")).toString().isEmpty() ||
            models.resolve(handle, hashes(), ModelLibrary::Hashing::RememberedOnly))
            continue; // here, or a model a provider serves
        const std::optional<OnDiskMatch> match = findOnDisk(handle, models, RecommendContext{localComputeDevice(), 0, &speeds}, *m_shapes);
        if (!match)
            continue;
        const OnDiskUse use{handle, *match};
        offers.append(QVariantMap{{"input", input.key()},
                                  {"file", match->name},
                                  {"same", use.sameModelText()},
                                  {"path", match->path},
                                  {"tier", match->tier},
                                  {"otherSource", match->otherSource}});
    }
    m_offersKey = key;
    m_offers = offers;
    m_offersAge.restart();
    return offers;
}

void WidgetEdit::setDownloads(ModelDownloads *downloads) {
    m_downloads = downloads;
    if (downloads)
        connect(downloads, &ModelDownloads::finished, this, [this] { downloadsFinished(); });
}

QVariantMap WidgetEdit::catalogInfo(const QString &node, const QString &input, const QString &id) const {
    const Target t = target(node, input);
    const CatalogModel *model = t.widget == QLatin1String("model") ? m_catalog.find(id) : nullptr;
    if (!model || model->resource != t.spec->type.type.toString())
        return {};
    return catalogDetails(*model, library(), t.spec->type.type);
}

QString WidgetEdit::downloadCatalogModel(const QString &node, const QString &input, const QString &id) {
    const Target t = target(node, input);
    if (t.widget != QLatin1String("model"))
        return tr("%1 cannot be edited here.").arg(input);
    if (m_canvas->scopeDocument().graph.nodes.value(node).inputs.value(input).kind() == InputValue::Kind::Link)
        return tr("%1 is linked; take the link out to pick a model.").arg(label(*t.spec));
    const CatalogModel *model = m_catalog.find(id);
    if (!model || model->resource != t.spec->type.type.toString())
        return tr("This model is not in the catalog for this input.");
    if (!m_downloads)
        return tr("Downloads are not available here.");
    const Result<DownloadTarget> planned = planCatalogDownload(library(), *model, t.spec->type.type);
    if (!planned)
        return planned.error().message;
    QList<DownloadTarget> targets{planned.value()};
    // The files the model needs (CatalogModel::companions, the weights of an ONNX graph) come with it, each into its
    // type's folder, unless they are here already.
    for (const QString &companionId : model->companions) {
        const CatalogModel *companion = m_catalog.find(companionId);
        if (!companion || library().resolve(companion->handle(), hashes(), ModelLibrary::Hashing::RememberedOnly))
            continue;
        const std::optional<PortType> kind = PortType::parse(companion->resource);
        const Result<DownloadTarget> beside = planCatalogDownload(library(), *companion, kind ? *kind : t.spec->type.type);
        if (!beside)
            return beside.error().message;
        targets.append(beside.value());
    }
    m_downloading.append(Download{m_canvas->undoStack(), m_canvas->scopePath(), node, input, planned->path, model->resource, model->file,
                                  QStringLiteral("sha256:") + model->sha256});
    m_downloads->add(targets, QStringLiteral("pick"));
    return {};
}

void WidgetEdit::downloadsFinished() {
    // What came: the file is in place with its hash remembered (a download keeps nothing else).
    // The input gets it as a picked file does, at once when its level is shown, else when it is.
    for (const Download &download : std::as_const(m_downloading)) {
        if (!QFileInfo::exists(download.path) || hashes().known(download.path) != download.hash)
            continue;
        Pick pick;
        pick.tab = download.tab;
        pick.scope = download.scope;
        pick.node = download.node;
        pick.input = download.input;
        pick.path = download.path;
        pick.resource = download.resource;
        pick.name = download.name;
        pick.hash = download.hash;
        m_picks.append(pick);
    }
    m_downloading.clear();
    storePicks();
}

void WidgetEdit::startHashing(const QString &path) {
    if (m_hashing.contains(path))
        return;
    m_hashing.insert(path);
    m_work.hash(
        this, path,
        [this, path](int percent) {
            bool moved = false;
            for (Pick &pick : m_picks)
                if (pick.path == path) {
                    pick.progress = percent / 100.0;
                    moved = true;
                }
            if (moved) {
                ++m_hashRevision;
                emit hashingChanged();
            }
        },
        [this, path](const QString &hash) { hashed(path, hash); });
}

void WidgetEdit::hashed(const QString &path, const QString &hash) {
    m_hashing.remove(path);
    for (Pick &pick : m_picks) {
        if (pick.path != path)
            continue;
        if (hash.isEmpty())
            pick.error = tr("%1 could not be read.").arg(QFileInfo(path).fileName());
        else
            pick.hash = hash;
    }
    storePicks();
    ++m_hashRevision;
    emit hashingChanged();
}

bool WidgetEdit::isHere(const Pick &pick) const {
    return pick.tab && pick.tab == m_canvas->undoStack() && (!pick.newNodeType.isEmpty() || pick.scope == m_canvas->scopePath());
}

void WidgetEdit::storePicks() {
    QList<Pick> ready;
    for (qsizetype i = m_picks.size() - 1; i >= 0; --i)
        if (isHere(m_picks.at(i)) && !m_picks.at(i).hash.isEmpty())
            ready.prepend(m_picks.takeAt(i));
    // Written only while the node still has the input: it may be gone by now.
    for (const Pick &pick : std::as_const(ready))
        if (!pick.newNodeType.isEmpty())
            storeInNewNode(pick);
        else if (target(pick.node, pick.input).widget == QLatin1String("model"))
            setValue(pick.node, pick.input, diskHandle(pick.resource, pick.name, pick.hash).toVariantMap());
}

const WidgetEdit::Pick *WidgetEdit::pickFor(const QString &node, const QString &input) const {
    for (const Pick &pick : m_picks)
        if (isHere(pick) && pick.node == node && pick.input == input)
            return &pick;
    return nullptr;
}

bool WidgetEdit::dropPick(const QString &node, const QString &input) {
    return m_picks.removeIf([&](const Pick &pick) {
        return isHere(pick) && pick.node == node && pick.input == input;
    }) > 0;
}

QVariantMap WidgetEdit::hashState(const QString &node, const QString &input) const {
    const Pick *pick = pickFor(node, input);
    if (!pick)
        return {};
    if (!pick->error.isEmpty())
        return {{"error", pick->error}};
    return {{"progress", pick->progress}, {"name", pick->name}};
}
