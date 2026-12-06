// The Crop node's frame and the picture under a point (#73): the model side of the crop view.

#include "canvas/canvas_model.h"
#include "canvas/widget_edit.h"
#include "engine/file_roots.h"
#include "engine/media.h"
#include "engine/paths.h"
#include "nodes/picture_sizes.h"

#include <algorithm>
#include <cmath>
#include <memory>

using namespace fugue;

namespace {
const char *const kCropInputs[] = {"x", "y", "width", "height"};
// Past any picture, so the frame of a node that crops nothing yet is the whole of its picture (CropGeometry holds it inside).
constexpr int kWhole = 16384;
}

bool CanvasModel::isCrop(const QString &node) const {
    return m_document.graph.nodes.value(node).type == QLatin1String("fugue/crop");
}

QVariantMap CanvasModel::cropRect(const QString &node) const {
    if (!isCrop(node)) {
        // Load Image: its one `crop` input, "x,y,width,height" (empty: the whole file).
        const QVariantMap state = fileWidgetState(node, QStringLiteral("crop"));
        if (state.isEmpty())
            return {};
        const auto rect = nodes::picturesize::parseCrop(state.value("path").toString());
        const QRect shown = rect.value_or(QRect(0, 0, kWhole, kWhole));
        return {{"editable", state.value("editable")}, {"set", rect.has_value()},
                {"linkedFile", !linkedFrom(node, widgetInput(node, QStringLiteral("file"))).isEmpty()}, {"x", shown.x()}, {"y", shown.y()},
                {"width", shown.width()}, {"height", shown.height()}};
    }
    QVariantMap rect{{"editable", true}};
    for (const char *name : kCropInputs) {
        const InputValue value = m_document.graph.nodes.value(node).inputs.value(QLatin1String(name));
        if (value.kind() == InputValue::Kind::Link)
            rect.insert("editable", false);
        QVariant number = widgets()->value(node, QLatin1String(name));
        if (!number.isValid())
            number = widgets()->spec(node, QLatin1String(name)).value("default");
        rect.insert(QLatin1String(name), number.toInt());
    }
    return rect;
}

bool CanvasModel::setCropRect(const QString &node, const QVariantMap &rect) {
    const QVariantMap now = cropRect(node);
    if (now.isEmpty() || !now.value("editable").toBool())
        return false;
    if (!isCrop(node))
        return setFileCrop(node, QRect(rect.value("x").toInt(), rect.value("y").toInt(), rect.value("width").toInt(),
                                       rect.value("height").toInt()));
    const QString id = m_run.value(node).thumbnailId;
    QStringList changed;
    for (const char *name : kCropInputs)
        if (rect.contains(QLatin1String(name)) && rect.value(QLatin1String(name)).toInt() != now.value(QLatin1String(name)).toInt())
            changed << QLatin1String(name);
    if (changed.isEmpty())
        return false;
    beginEdit();
    for (const QString &name : std::as_const(changed))
        widgets()->setValue(node, name, rect.value(name).toInt());
    // The crop now belongs to the picture it was framed on.
    if (!id.isEmpty() && m_scope.isEmpty()) // at the top level only: a group's definition is every instance's
        widgets()->setText(node, QStringLiteral("source"), id);
    endEdit(tr("Crop"));
    return true;
}

bool CanvasModel::isRotate(const QString &node) const {
    return m_document.graph.nodes.value(node).type == QLatin1String("fugue/rotate");
}

QVariantMap CanvasModel::straightenAngle(const QString &node) const {
    if (!isRotate(node))
        return {};
    const InputValue value = m_document.graph.nodes.value(node).inputs.value(QStringLiteral("angle"));
    QVariant number = widgets()->value(node, QStringLiteral("angle"));
    if (!number.isValid())
        number = widgets()->spec(node, QStringLiteral("angle")).value("default");
    return {{"angle", number.toDouble()}, {"editable", value.kind() != InputValue::Kind::Link}};
}

bool CanvasModel::setStraightenAngle(const QString &node, double angle) {
    const QVariantMap now = straightenAngle(node);
    if (now.isEmpty() || !now.value("editable").toBool() || !std::isfinite(angle))
        return false;
    const double rounded = std::round(std::clamp(angle, -180.0, 180.0) * 100.0) / 100.0;
    if (qFuzzyCompare(rounded + 1.0, now.value("angle").toDouble() + 1.0))
        return false;
    beginEdit();
    widgets()->setValue(node, QStringLiteral("angle"), rounded);
    endEdit(tr("Straighten"));
    return true;
}

// Load Image's crop of its file, one undo step; the whole picture is stored as no crop.
bool CanvasModel::setFileCrop(const QString &node, const QRect &rect) {
    const QString input = widgetInput(node, QStringLiteral("crop"));
    const QString was = fileWidgetState(node, QStringLiteral("crop")).value("path").toString();
    const QString file = m_document.graph.nodes.value(node).inputs.value(widgetInput(node, QStringLiteral("file"))).literal().toString();
    const Result<QString> located = inputFilePath(expandHome(file), workflowFile(), QStringLiteral("file"));
    const std::optional<QSize> size = file.isEmpty() || !located ? std::nullopt : MediaHandle::imageHeaderSize(located.value());
    QString text = nodes::picturesize::cropText(rect);
    if (rect.width() < 1 || rect.height() < 1 || (size && nodes::picturesize::cropped(*size, rect) == QRect(QPoint(0, 0), *size)))
        text.clear();
    return text != was && widgets()->setText(node, input, text).isEmpty();
}

bool CanvasModel::pictureAt(const QString &node, qreal x, qreal y) const {
    const int row = rowOf(node);
    const auto run = m_run.constFind(node);
    if (row < 0 || run == m_run.constEnd() || run->thumbnail.isEmpty() || !run->thumbnailText.isEmpty())
        return false;
    const NodeRow &r = m_rows[size_t(row)];
    return r.thumbnail.translated(r.pos).contains(x, y);
}

bool CanvasModel::textResultOpens(const QString &node) const {
    const auto run = m_run.constFind(node);
    return run != m_run.constEnd() && !run->thumbnailText.isEmpty() && !run->thumbnailDim && run->media.isEmpty()
           && resultText(node).value(QStringLiteral("has")).toBool();
}

bool CanvasModel::textResultAt(const QString &node, qreal x, qreal y) const {
    return textResultOpens(node) && resultSlotAt(node, x, y);
}

bool CanvasModel::resultSlotAt(const QString &node, qreal x, qreal y) const {
    const int row = rowOf(node);
    const auto run = m_run.constFind(node);
    if (row < 0 || run == m_run.constEnd() || run->thumbnail.isEmpty())
        return false;
    const NodeRow &r = m_rows[size_t(row)];
    return !r.collapsed && r.thumbnail.translated(r.pos).contains(x, y);
}

QString CanvasModel::pictureViewer(const QString &node) const {
    return isCrop(node)                                          ? QStringLiteral("crop")
           : !paintInput(node).isEmpty()                         ? QStringLiteral("paint")
           : maskState(node).value(QStringLiteral("over")).toBool() ? QStringLiteral("mask")
                                                                    : QStringLiteral("image");
}

QVariantMap CanvasModel::resultText(const QString &node) const {
    const int row = rowOf(node);
    const auto run = m_run.constFind(node);
    if (row < 0 || run == m_run.constEnd())
        return {{"has", false}};
    const NodeRow &r = m_rows[size_t(row)];
    // The text the card's excerpt shows: the key the run recorded (a Preview's input: it has no output), its label the input's or the
    // output's. Without one, the first text output in the card's order.
    if (const QString key = run->textKey; !key.isEmpty() && run->texts.contains(key)) {
        QString label = key;
        for (const Port &port : r.outputs)
            if (port.name == key)
                label = port.label;
        if (label == key)
            for (const Port &port : r.inputs)
                if (port.name == key)
                    label = port.label;
        return {{"has", true}, {"output", key}, {"label", label}, {"text", run->texts.value(key).toString()}};
    }
    for (const Port &port : r.outputs)
        if (run->texts.contains(port.name))
            return {{"has", true}, {"output", port.name}, {"label", port.label}, {"text", run->texts.value(port.name).toString()}};
    return {{"has", false}};
}

QString CanvasModel::linkedFrom(const QString &node, const QString &input) const {
    const InputValue value = m_document.graph.nodes.value(node).inputs.value(input);
    if (value.kind() != InputValue::Kind::Link)
        return {};
    const QString from = value.from().node;
    return m_document.graph.nodes.contains(from) ? from : QString();
}


void CanvasModel::cropSees(const QString &node, const QString &id, const QSize &size) {
    if (!m_scope.isEmpty() || !cropRect(node).value("editable").toBool())
        return;
    // The picture the node was set for: the one the file records, else the one this session saw first (no step for that).
    QString &seen = m_cropSeen[node];
    QString recorded = m_document.graph.nodes.value(node).inputs.value(QStringLiteral("source")).literal().toString();
    if (recorded.isEmpty())
        recorded = seen;
    seen = id;
    if (recorded.isEmpty() || recorded == id || !size.isValid())
        return;
    resetForPicture(
        node, id, tr("Reset crop"), [this, node] { return cropRect(node).value("editable").toBool(); },
        [this, node, size] {
            const int limit = 16384;
            widgets()->setValue(node, QStringLiteral("x"), 0);
            widgets()->setValue(node, QStringLiteral("y"), 0);
            widgets()->setValue(node, QStringLiteral("width"), qMin(size.width(), limit));
            widgets()->setValue(node, QStringLiteral("height"), qMin(size.height(), limit));
        });
}

void CanvasModel::onNextPass(const QString &node, const std::function<void()> &act) {
    // An edit made while the run layer shows the node (setRunState, from CanvasRuns::show, inside its loops over the nodes) makes it read
    // the nodes again under those loops, which then read freed memory (the crashes of 2026-11-30). So it comes on the next pass of the
    // event loop, for the same node of the same document and level.
    const auto replaced = std::make_shared<bool>(false);
    const auto watch = std::make_shared<QMetaObject::Connection>(connect(this, &CanvasModel::documentReplaced, this, [replaced] { *replaced = true; }));
    const QString scope = scopePath();
    QMetaObject::invokeMethod(this, [this, node, scope, replaced, watch, act] {
        disconnect(*watch);
        if (!*replaced && scopePath() == scope && m_document.graph.nodes.contains(node))
            act();
    }, Qt::QueuedConnection);
}

void CanvasModel::resetForPicture(const QString &node, const QString &id, const QString &text, const std::function<bool()> &stands,
                                  const std::function<void()> &reset) {
    onNextPass(node, [this, node, id, text, stands, reset] {
        const QString source = QStringLiteral("source");
        const auto due = [&] { return stands() && m_document.graph.nodes.value(node).inputs.value(source).literal().toString() != id; };
        if (!due())
            return;
        finishGestures(); // a drag or a typing session that is open ends with a step of its own, which may have made it this picture's
        if (!due())
            return;
        // Before the step begins, so its undo leaves the old values set for this picture: they are drawn (the kernel reads `source` too)
        // and kept until another one comes.
        m_document.graph.nodes[node].inputs.insert(source, InputValue::literal(id));
        beginEdit();
        reset();
        endEdit(text);
    });
}
