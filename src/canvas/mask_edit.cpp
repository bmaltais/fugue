// The painted mask and the painted canvas of a node (spec 14.4, #174 and #181): which input holds
// them and how the window's result is set. Two widgets, one shape: an input file in the inputs folder.

#include "canvas/canvas_model.h"
#include "canvas/widget_edit.h"
#include "engine/file_roots.h"
#include "engine/hash.h"
#include "engine/paths.h"

#include <QFileInfo>

using namespace fugue;

namespace {
const char *const kMaskWidget = "mask";
const char *const kPaintWidget = "paint";
// The inputs of Load Image that belong to its picture, by widget, each with the internal input that records which picture.
struct Bound {
    const char *widget;
    const char *record;
};
const Bound kBound[] = {{kMaskWidget, "mask_source"}, {"crop", "crop_source"}};

QString literalText(const Node &node, const QString &input) {
    const InputValue value = node.inputs.value(input);
    return value.kind() == InputValue::Kind::Literal ? value.literal().toString() : QString();
}

// The hash of the picture a file input's literal names, as a run would read it.
QString hashOfLiteral(const QString &literal, const QString &workflow) {
    if (literal.isEmpty())
        return {};
    const Result<QString> located = inputFilePath(expandHome(literal), workflow, QStringLiteral("file"));
    return located && QFileInfo(located.value()).isFile() ? sha256File(located.value()) : QString(); // never a device
}

// A record (`mask_source`, `crop_source`) is "<picture hash>|<mask file name, or the crop>": it speaks only for the value it
// names, so one set from outside (the CLI, a hand edit) is not judged by an older record. A mask's name, not its path: saving
// moves the file beside the workflow.
QString recordFor(const QString &hash, const QString &value) { return hash + QLatin1Char('|') + QFileInfo(value).fileName(); }

QString recordedPicture(const Node &node, const QString &record, const QString &value) {
    const QString text = literalText(node, record);
    return text.section(QLatin1Char('|'), 1) == QFileInfo(value).fileName() ? text.section(QLatin1Char('|'), 0, 0) : QString();
}
} // namespace

QString CanvasModel::widgetInput(const QString &node, const QString &widget) const {
    const int row = rowOf(node);
    if (row < 0)
        return {};
    for (const Port &port : m_rows[size_t(row)].inputs)
        if (port.widgetType == widget)
            return port.name;
    return {};
}

QVariantMap CanvasModel::fileWidgetState(const QString &node, const QString &widget) const {
    const QString input = widgetInput(node, widget);
    if (input.isEmpty())
        return {};
    const int row = rowOf(node);
    QString over;
    for (const Port &port : m_rows[size_t(row)].inputs)
        if (port.name == input)
            over = port.over;
    const InputValue value = m_document.graph.nodes.value(node).inputs.value(input);
    const bool linked = value.kind() == InputValue::Kind::Link;
    const QString path = value.kind() == InputValue::Kind::Literal ? value.literal().toString() : QString();
    return {{"input", input}, {"over", over}, {"path", path}, {"editable", !linked}};
}

QString CanvasModel::maskInput(const QString &node) const { return widgetInput(node, QLatin1String(kMaskWidget)); }

QVariantMap CanvasModel::maskState(const QString &node) const { return fileWidgetState(node, QLatin1String(kMaskWidget)); }

QString CanvasModel::setMaskPath(const QString &node, const QString &path) {
    const QString input = maskInput(node);
    if (input.isEmpty())
        return tr("This node has no mask to paint.");
    if (maskState(node).value("path").toString() == path)
        return {};
    return widgets()->setText(node, input, path);
}

CanvasModel::PictureBound CanvasModel::pictureBound(const QString &node) const {
    PictureBound out;
    const QString file = widgetInput(node, QStringLiteral("file"));
    if (file.isEmpty())
        return out;
    const Node found = m_document.graph.nodes.value(node);
    const NodeType *type = m_registry ? m_registry->nodeTypeFor(found.type, found.version.major) : nullptr;
    const GroupDefinition *group = m_document.group(found.type);
    const auto targets = [group](const QString &name) {
        for (const GroupInput &input : group->inputs)
            if (input.name == name)
                return input.targets;
        return QList<PortRef>();
    };
    for (const Bound &bound : kBound) {
        const QString input = widgetInput(node, QLatin1String(bound.widget));
        if (input.isEmpty() || !fileWidgetState(node, QLatin1String(bound.widget)).value("over").toString().isEmpty())
            continue;
        const QString record = QLatin1String(bound.record);
        bool own = type && type->input(record);
        // A group instance counts when both ports lead to one inner Load Image, never for an unrelated pair.
        if (!own && group) {
            const QList<PortRef> files = targets(file);
            for (const PortRef &to : targets(input))
                own = own
                      || (to.port == QLatin1String(bound.widget) && group->nodes.value(to.node).type == QLatin1String("fugue/load-image")
                          && std::any_of(files.cbegin(), files.cend(), [&](const PortRef &picture) {
                                 return picture.node == to.node && picture.port == QLatin1String("file");
                             }));
        }
        if (own) // a group instance has no record input: a value there does not compile
            out.inputs.append({input, record, type != nullptr});
    }
    if (!out.inputs.isEmpty())
        out.file = file;
    return out;
}

void CanvasModel::followPicture(Document &document, const QString &node, const QString &input, const QString &value) const {
    const PictureBound bound = pictureBound(node);
    if (bound.inputs.isEmpty() || !document.graph.nodes.contains(node))
        return;
    Node &n = document.graph.nodes[node];
    if (input != bound.file) {
        for (const PictureBound::Input &owned : bound.inputs) {
            if (owned.name != input || !owned.records)
                continue;
            const QString hash = value.isEmpty() ? QString() : hashOfLiteral(literalText(n, bound.file), workflowFile());
            if (hash.isEmpty())
                n.inputs.remove(owned.record);
            else
                n.inputs.insert(owned.record, InputValue::literal(recordFor(hash, value)));
        }
        return;
    }
    for (const PictureBound::Input &owned : bound.inputs) {
        const QString set = literalText(n, owned.name);
        if (set.isEmpty())
            continue;
        QString was = recordedPicture(n, owned.record, set);
        if (was.isEmpty())
            was = hashOfLiteral(literalText(n, bound.file), workflowFile());
        if (was.isEmpty())
            continue; // nothing says what it was set on
        const QString now = hashOfLiteral(value, workflowFile());
        if (now.isEmpty()) { // cleared, or not a file yet: remember whose it is for the next one
            if (owned.records)
                n.inputs.insert(owned.record, InputValue::literal(recordFor(was, set)));
        } else if (now != was) {
            n.inputs.remove(owned.name);
            n.inputs.remove(owned.record);
        }
    }
}

void CanvasModel::pictureRan(const QString &node) {
    // The inputs whose record names another picture than the one the file holds now, and that picture's hash.
    const auto other = [this, node]() -> QPair<QString, QList<PictureBound::Input>> {
        const PictureBound bound = pictureBound(node);
        if (!m_scope.isEmpty() || bound.inputs.isEmpty())
            return {};
        const Node n = m_document.graph.nodes.value(node);
        QString now;
        QList<PictureBound::Input> stale;
        for (const PictureBound::Input &owned : bound.inputs) {
            const QString set = literalText(n, owned.name);
            const QString was = set.isEmpty() ? QString() : recordedPicture(n, owned.record, set);
            if (was.isEmpty())
                continue;
            if (now.isEmpty())
                now = hashOfLiteral(literalText(n, bound.file), workflowFile());
            if (!now.isEmpty() && now != was)
                stale.append(owned);
        }
        return {now, stale};
    };
    if (other().second.isEmpty())
        return;
    onNextPass(node, [this, node, other] {
        finishGestures();
        const auto [now, stale] = other();
        if (stale.isEmpty())
            return;
        // Recorded before the step, so its undo gives the old values to this picture and they stay (as Crop's reset).
        Node &n = m_document.graph.nodes[node];
        for (const PictureBound::Input &owned : stale)
            n.inputs.insert(owned.record, InputValue::literal(recordFor(now, literalText(n, owned.name))));
        const QString crop = widgetInput(node, QStringLiteral("crop"));
        const bool crops = std::any_of(stale.cbegin(), stale.cend(), [&](const PictureBound::Input &owned) { return owned.name == crop; });
        beginEdit();
        for (const PictureBound::Input &owned : stale)
            widgets()->setText(node, owned.name, QString());
        endEdit(!crops ? tr("Reset mask") : stale.size() == 1 ? tr("Reset crop") : tr("Reset mask and crop"));
    });
}

QString CanvasModel::paintInput(const QString &node) const { return widgetInput(node, QLatin1String(kPaintWidget)); }

QVariantMap CanvasModel::paintState(const QString &node) const {
    QVariantMap state = fileWidgetState(node, QLatin1String(kPaintWidget));
    if (state.isEmpty())
        return state;
    const Node instance = m_document.graph.nodes.value(node);
    const auto size = [&](const char *name) {
        const InputValue value = instance.inputs.value(QLatin1String(name));
        return value.kind() == InputValue::Kind::Literal && value.literal().isDouble() ? int(value.literal().toDouble()) : 0;
    };
    state.insert("linked", instance.inputs.value(state.value("over").toString()).kind() == InputValue::Kind::Link);
    state.insert("width", size("width"));
    state.insert("height", size("height"));
    return state;
}

QString CanvasModel::setPaintPath(const QString &node, const QString &path) {
    const QString input = paintInput(node);
    if (input.isEmpty())
        return tr("This node has nothing to paint.");
    if (paintState(node).value("path").toString() == path)
        return {};
    return widgets()->setText(node, input, path);
}
