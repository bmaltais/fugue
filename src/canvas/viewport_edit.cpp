// The 3D view's camera on the node's face (spec 14.6): the model side of the viewport, as crop_edit.cpp is the
// Crop's. The face writes the camera numbers; the workflow, the cache, the App view and `fugue run` see numbers only.

#include "canvas/canvas_model.h"
#include "canvas/widget_edit.h"
#include "engine/registry.h"

#include <cmath>

using namespace fugue;

namespace {
const char *const kCameraInputs[] = {"azimuth", "elevation", "roll", "distance", "target_x", "target_y", "target_z", "lens"};
const QLatin1String kPointsType("fugue/points");
} // namespace

bool CanvasModel::isViewport(const QString &node) const {
    const auto found = m_document.graph.nodes.constFind(node);
    if (found == m_document.graph.nodes.cend() || !m_registry)
        return false;
    const NodeType *type = m_registry->nodeTypeFor(found->type, found->version.major);
    if (!type)
        return false;
    for (const OutputSpec &output : type->outputs)
        if (output.type.type.id == kPointsType && !output.type.list)
            return true;
    return false;
}

QVariantMap CanvasModel::viewCamera(const QString &node) const {
    if (!isViewport(node))
        return {};
    QVariantMap camera, limits;
    bool editable = true;
    for (const char *name : kCameraInputs) {
        const QString input = QLatin1String(name);
        const QVariantMap spec = widgets()->spec(node, input);
        if (spec.isEmpty() || spec.value("type").toString() != QLatin1String("number"))
            continue; // the node has no such number: the viewport keeps it at its neutral value
        if (m_document.graph.nodes.value(node).inputs.value(input).kind() == InputValue::Kind::Link)
            editable = false;
        QVariant number = widgets()->value(node, input);
        if (!number.isValid())
            number = spec.value("default");
        if (number.isValid())
            camera.insert(input, number.toDouble());
        if (spec.contains("min") && spec.contains("max"))
            limits.insert(input, QVariantList{spec.value("min").toDouble(), spec.value("max").toDouble()});
    }
    return {{"camera", camera}, {"limits", limits}, {"editable", editable}};
}

bool CanvasModel::setViewCamera(const QString &node, const QVariantMap &camera) {
    const QVariantMap now = viewCamera(node);
    if (now.isEmpty() || !now.value("editable").toBool())
        return false;
    const QVariantMap held = now.value("camera").toMap();
    QStringList changed;
    for (const char *name : kCameraInputs) {
        const QString input = QLatin1String(name);
        if (held.contains(input) && camera.contains(input) && !qFuzzyCompare(1 + camera.value(input).toDouble(), 1 + held.value(input).toDouble()))
            changed << input;
    }
    if (changed.isEmpty())
        return false;
    beginEdit();
    for (const QString &input : std::as_const(changed)) {
        // Whole numbers for an integer input; else a value rounded so the file stays readable (a thousandth of a
        // degree, a millionth of a pivot depth).
        const QVariantMap spec = widgets()->spec(node, input);
        double value = camera.value(input).toDouble();
        value = spec.value("integer").toBool() ? std::round(value) : std::round(value * 1e6) / 1e6;
        widgets()->setValue(node, input, value);
    }
    endEdit(tr("Move view"));
    return true;
}
