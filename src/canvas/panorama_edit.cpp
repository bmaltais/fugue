// 360 View's face, the model side (spec 14.2): the node's `views` and `selected` as the canvas reads and writes them.

#include "canvas/canvas_model.h"
#include "canvas/panorama_qml.h"
#include "canvas/widget_edit.h"
#include "engine/panorama_view.h"

#include <algorithm>
#include <cmath>

using namespace fugue;

namespace {

const QString kViews = QStringLiteral("views");
const QString kSelected = QStringLiteral("selected");
const QString kSizeMode = QStringLiteral("size_mode");
const QString kSize = QStringLiteral("size");

double roundedTo(double value, double step) { return std::round(value / step) * step; }

// A camera number as the node stores it: yaw and roll within a turn, pitch and focal within their ranges, a hundredth of a degree
// (a tenth of a millimetre) so the file stays readable.
double yawIn(double degrees) {
    const double turned = std::remainder(degrees, 360.0); // -180 to 180
    return roundedTo(turned == -180.0 ? 180.0 : turned, 0.01);
}

// The node's views as they are now, none when the face cannot edit them.
QList<panorama::View> editableViews(const QVariantMap &now) {
    if (!now.value("editable").toBool())
        return {};
    QList<panorama::View> views;
    for (const QVariant &entry : now.value("views").toList())
        views.append(panoramaViewOf(entry.toMap()));
    return views;
}

} // namespace

bool CanvasModel::isPanorama(const QString &node) const {
    return m_document.graph.nodes.value(node).type == QLatin1String("fugue/panorama-view");
}

QVariantMap CanvasModel::panoramaViews(const QString &node) const {
    if (!isPanorama(node))
        return {};
    const auto &inputs = m_document.graph.nodes.value(node).inputs;
    const bool linked = inputs.value(kViews).kind() == InputValue::Kind::Link || inputs.value(kSelected).kind() == InputValue::Kind::Link;
    // An input as the node holds it, else its default.
    const auto held = [&](const QString &input) {
        const QVariant value = widgets()->value(node, input);
        return value.isValid() ? value : widgets()->spec(node, input).value("default");
    };
    const QVariant text = held(kViews);
    QString problem;
    const QList<panorama::View> views = panorama::viewsFromText(text.toString(), &problem);
    if (views.isEmpty())
        return {{"views", QVariantList()}, {"selected", 0}, {"editable", false}, {"problem", problem}};
    const QVariant chosen = held(kSelected);
    QVariantList list;
    for (const panorama::View &view : views)
        list.append(panoramaViewMap(view));
    // How big the views come out (the face says it): at the panorama's own detail, or `size` on the long side (0: linked, not known).
    const bool sizeLinked = inputs.value(kSize).kind() == InputValue::Kind::Link || inputs.value(kSizeMode).kind() == InputValue::Kind::Link;
    return {{"views", list},
            {"sizeMatch", held(kSizeMode).toString() == QLatin1String(panorama::kSizeMatch)},
            {"size", sizeLinked ? 0 : held(kSize).toInt()},
            {"selected", std::clamp(chosen.toInt(), 0, int(views.size()) - 1)},
            {"editable", !linked},
            {"problem", linked ? tr("The views are linked: their value is not known before a run.") : QString()}};
}

bool CanvasModel::writePanorama(const QString &node, const QList<panorama::View> &views, int selected, const QString &text) {
    const QVariantMap now = panoramaViews(node);
    const QString written = panorama::viewsToText(views);
    const bool viewsChanged = written != panorama::viewsToText(editableViews(now));
    const bool selectedChanged = selected != now.value("selected").toInt();
    if (!viewsChanged && !selectedChanged)
        return false;
    beginEdit();
    if (viewsChanged)
        widgets()->setValue(node, kViews, written);
    if (selectedChanged)
        widgets()->setValue(node, kSelected, selected);
    endEdit(text);
    return true;
}

bool CanvasModel::setPanoramaCamera(const QString &node, const QVariantMap &camera, int index) {
    const QVariantMap now = panoramaViews(node);
    QList<panorama::View> views = editableViews(now);
    const int target = index < 0 ? now.value("selected").toInt() : index;
    if (views.isEmpty() || target >= views.size())
        return false;
    panorama::Camera &held = views[target].camera;
    const auto number = [&camera](const char *name, double fallback) {
        const double value = camera.contains(QLatin1String(name)) ? camera.value(QLatin1String(name)).toDouble() : fallback;
        return std::isfinite(value) ? value : fallback;
    };
    held.yaw = yawIn(number("yaw", held.yaw));
    held.pitch = roundedTo(std::clamp(number("pitch", held.pitch), -90.0, 90.0), 0.01);
    held.roll = yawIn(number("roll", held.roll));
    held.focal = roundedTo(std::clamp(number("focal", held.focal), panorama::kMinFocal, panorama::kMaxFocal), 0.1);
    return writePanorama(node, views, target, tr("Look around")); // a view worked on is the view shown
}

bool CanvasModel::setPanoramaAspect(const QString &node, const QString &aspect) {
    const QVariantMap now = panoramaViews(node);
    QList<panorama::View> views = editableViews(now);
    if (views.isEmpty() || !panorama::aspectChoices().contains(aspect))
        return false;
    views[now.value("selected").toInt()].aspect = aspect;
    return writePanorama(node, views, now.value("selected").toInt(), tr("Change view shape"));
}

bool CanvasModel::addPanoramaView(const QString &node, double yaw, double pitch) {
    const QVariantMap now = panoramaViews(node);
    QList<panorama::View> views = editableViews(now);
    if (views.isEmpty() || views.size() >= panorama::kMaxViews || !std::isfinite(yaw) || !std::isfinite(pitch))
        return false;
    // The new view is centred there, with the shape and lens of the selected one (its roll is not carried: a turned camera is no default).
    panorama::View added = views.at(now.value("selected").toInt());
    added.camera.yaw = yawIn(yaw);
    added.camera.pitch = roundedTo(std::clamp(pitch, -90.0, 90.0), 0.01);
    added.camera.roll = 0;
    views.append(added);
    return writePanorama(node, views, int(views.size()) - 1, tr("Add view"));
}

bool CanvasModel::selectPanoramaView(const QString &node, int index) {
    const QVariantMap now = panoramaViews(node);
    const QList<panorama::View> views = editableViews(now);
    if (views.isEmpty() || index < 0 || index >= views.size())
        return false;
    return writePanorama(node, views, index, tr("Select view"));
}

bool CanvasModel::removePanoramaView(const QString &node, int index) {
    const QVariantMap now = panoramaViews(node);
    QList<panorama::View> views = editableViews(now);
    if (views.size() < 2 || index < 0 || index >= views.size())
        return false;
    const int chosen = now.value("selected").toInt();
    views.removeAt(index);
    // The view that was shown stays shown; when it is the one removed, the next one takes its place (the last, at the end).
    const int selected = index < chosen ? chosen - 1 : index == chosen ? std::min(chosen, int(views.size()) - 1) : chosen;
    return writePanorama(node, views, selected, tr("Remove view"));
}
