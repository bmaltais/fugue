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
const QLatin1String kMaskSource("mask_source");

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

// `mask_source` is "<picture hash>|<mask file name>": it speaks only for the mask it names, so a mask set from outside (the
// CLI, a hand edit) is not judged by an older record. The name, not the path: saving moves the file beside the workflow.
QString recordFor(const QString &hash, const QString &mask) { return hash + QLatin1Char('|') + QFileInfo(mask).fileName(); }

QString recordedPicture(const Node &node, const QString &mask) {
    const QString record = literalText(node, kMaskSource);
    return record.section(QLatin1Char('|'), 1) == QFileInfo(mask).fileName() ? record.section(QLatin1Char('|'), 0, 0) : QString();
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

bool CanvasModel::recordsMaskSource(const Node &node) const {
    const NodeType *type = m_registry ? m_registry->nodeTypeFor(node.type, node.version.major) : nullptr;
    return type && type->input(kMaskSource);
}

QStringList CanvasModel::ownMaskInputs(const QString &node) const {
    const QString mask = maskInput(node);
    if (mask.isEmpty() || !maskState(node).value("over").toString().isEmpty())
        return {};
    const QString file = widgetInput(node, QStringLiteral("file"));
    if (file.isEmpty())
        return {};
    const Node found = m_document.graph.nodes.value(node);
    if (recordsMaskSource(found))
        return {file, mask};
    // A group instance counts when both ports lead to one inner Load Image, never for an unrelated pair.
    const GroupDefinition *group = m_document.group(found.type);
    if (!group)
        return {};
    const auto targets = [group](const QString &name) {
        for (const GroupInput &input : group->inputs)
            if (input.name == name)
                return input.targets;
        return QList<PortRef>();
    };
    const QList<PortRef> files = targets(file);
    for (const PortRef &painted : targets(mask))
        if (painted.port == QLatin1String("mask") && group->nodes.value(painted.node).type == QLatin1String("fugue/load-image")
            && std::any_of(files.cbegin(), files.cend(), [&](const PortRef &picture) {
                   return picture.node == painted.node && picture.port == QLatin1String("file");
               }))
            return {file, mask};
    return {};
}

void CanvasModel::maskFollowsPicture(Document &document, const QString &node, const QString &input, const QString &value) const {
    const QStringList ports = ownMaskInputs(node);
    if (!ports.contains(input) || !document.graph.nodes.contains(node))
        return;
    const QString file = ports.at(0), mask = ports.at(1);
    Node &n = document.graph.nodes[node];
    if (input == mask) {
        if (!recordsMaskSource(n))
            return;
        const QString hash = value.isEmpty() ? QString() : hashOfLiteral(literalText(n, file), workflowFile());
        if (hash.isEmpty())
            n.inputs.remove(kMaskSource);
        else
            n.inputs.insert(kMaskSource, InputValue::literal(recordFor(hash, value)));
        return;
    }
    const QString painted = literalText(n, mask);
    if (painted.isEmpty())
        return;
    QString was = recordedPicture(n, painted);
    if (was.isEmpty())
        was = hashOfLiteral(literalText(n, file), workflowFile());
    if (was.isEmpty())
        return; // nothing says what it was painted on
    const QString now = hashOfLiteral(value, workflowFile());
    if (now.isEmpty()) { // cleared, or not a file yet: remember whose mask it is for the next one
        if (recordsMaskSource(n))
            n.inputs.insert(kMaskSource, InputValue::literal(recordFor(was, painted)));
    } else if (now != was) {
        n.inputs.remove(mask);
        n.inputs.remove(kMaskSource);
    }
}

void CanvasModel::pictureRan(const QString &node) {
    // The picture the file holds now, when it is not the one the mask's record names; else empty.
    const auto other = [this, node]() -> QString {
        const QStringList ports = ownMaskInputs(node);
        if (!m_scope.isEmpty() || ports.isEmpty())
            return {};
        const Node n = m_document.graph.nodes.value(node);
        const QString mask = literalText(n, ports.at(1));
        const QString was = mask.isEmpty() ? QString() : recordedPicture(n, mask);
        const QString now = was.isEmpty() ? QString() : hashOfLiteral(literalText(n, ports.at(0)), workflowFile());
        return now == was ? QString() : now;
    };
    if (other().isEmpty())
        return;
    onNextPass(node, [this, node, other] {
        finishGestures();
        const QString now = other();
        if (now.isEmpty())
            return;
        const QString mask = maskInput(node);
        // Recorded before the step, so its undo gives the old mask to this picture and it stays (as Crop's reset).
        Node &n = m_document.graph.nodes[node];
        n.inputs.insert(kMaskSource, InputValue::literal(recordFor(now, literalText(n, mask))));
        beginEdit();
        widgets()->setText(node, mask, QString());
        endEdit(tr("Reset mask"));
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
