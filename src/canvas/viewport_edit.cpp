// The 3D view's camera on the node's face (spec 14.6): the model side of the viewport, as crop_edit.cpp is the
// Crop's. The face writes the camera numbers; the workflow, the cache, the App view and `fugue run` see numbers only.

#include "canvas/canvas_model.h"
#include "canvas/view_orbit.h"
#include "canvas/widget_edit.h"
#include "engine/file_roots.h"
#include "engine/hash.h"
#include "engine/links.h"
#include "engine/paths.h"
#include "engine/photo_origin.h"
#include "engine/picture_identity.h"
#include "engine/registry.h"
#include "engine/view_camera.h"
#include "nodes/camera_view.h"

#include <QDateTime>
#include <QFileInfo>
#include <QJsonDocument>

#include <algorithm>
#include <cmath>

using namespace fugue;

namespace {
const QStringList kCameraInputs = pictureBoundInputs(QStringLiteral("fugue/view-3d"));
const QLatin1String kPointsType("fugue/points");
const QLatin1String kSplatType("fugue/splat");
constexpr int kCameraLinkDepth = 8; // a camera passed on through this many nodes is followed
const QLatin1String kPaintedView("painted_view"); // Select Splat Region's record of the view its mask was painted at (#1110)
} // namespace

bool CanvasModel::isViewport(const QString &node) const { return hasViewOutput(node, kPointsType) || hasViewOutput(node, kSplatType); }

bool CanvasModel::isSplatView(const QString &node) const { return hasViewOutput(node, kSplatType); }

bool CanvasModel::hasViewOutput(const QString &node, QLatin1String type) const {
    const auto found = m_document.graph.nodes.constFind(node);
    if (found == m_document.graph.nodes.cend() || !m_registry)
        return false;
    const NodeType *nodeType = m_registry->nodeTypeFor(found->type, found->version.major);
    return nodeType && std::any_of(nodeType->outputs.cbegin(), nodeType->outputs.cend(),
                                   [&](const OutputSpec &output) { return output.type.type.id == type && !output.type.list; });
}

QVariantMap CanvasModel::viewCamera(const QString &node) const { return viewCameraOf(node, 0); }

// A window of the view as the node holds it (x, y, w, h), whole for those it never set, and `whole` for the rule that says so; empty for a node
// without a window. A linked number is not known here (the model keeps no last value of it): the window then is `linked`, not `whole`, and has no
// place to outline, so the face draws nothing and the hint says why the tools are off.
QVariantMap CanvasModel::viewWindow(const QString &node) const {
    const QStringList &names = nodes::windowInputs();
    if (std::any_of(names.cbegin(), names.cend(), [&](const QString &name) { return widgets()->spec(node, name).isEmpty(); }))
        return {};
    const Node &held = m_document.graph.nodes.value(node);
    if (std::any_of(names.cbegin(), names.cend(), [&](const QString &name) { return held.inputs.value(name).kind() == InputValue::Kind::Link; }))
        return {{"x", 0.0}, {"y", 0.0}, {"w", 1.0}, {"h", 1.0}, {"whole", false}, {"linked", true}};
    QVariantMap window;
    for (const QString &name : names) {
        const QVariant number = widgets()->value(node, name);
        window.insert(name, (number.isValid() ? number : widgets()->spec(node, name).value("default")).toDouble());
    }
    window.insert(QStringLiteral("whole"), view3d::Window{window.value("x").toDouble(), window.value("y").toDouble(), window.value("w").toDouble(),
                                                          window.value("h").toDouble()}.whole());
    return window;
}

QVariantMap CanvasModel::viewCameraOf(const QString &node, int depth) const {
    if (!isViewport(node))
        return {};
    QVariantMap camera, limits, window = viewWindow(node);
    // A linked camera (`fugue/camera`, Select Splat Region) decides the view, as a linked number does: nothing to drag. The face draws the
    // numbers the camera comes from (the node that makes it, as it holds them now), so it shows what the run draws.
    const InputValue cameraLink = m_document.graph.nodes.value(node).inputs.value(QStringLiteral("camera"));
    bool editable = cameraLink.kind() != InputValue::Kind::Link;
    QVariantMap lent;
    if (!editable && depth < kCameraLinkDepth)
        for (const auto &[from, item] : linksIn(cameraLink))
            if (item < 0)
                lent = viewCameraOf(from.node, depth + 1);
    for (const QString &input : kCameraInputs) {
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
    if (!lent.isEmpty()) {
        const QVariantMap lentCamera = lent.value("camera").toMap();
        for (auto it = camera.begin(); it != camera.end(); ++it)
            it.value() = lentCamera.value(it.key(), neutralCamera(it.key()));
        window = lent.value("window").toMap();
    }
    // The frame: a shape of the photo's the node asks for. One that is linked is not known before a run: the last view's size stands for it.
    QVariantMap shape;
    if (const QVariantMap aspectSpec = widgets()->spec(node, QStringLiteral("aspect")); !aspectSpec.isEmpty()) {
        const auto held = [&](const QString &input) {
            const QVariant value = widgets()->value(node, input);
            return value.isValid() ? value : widgets()->spec(node, input).value("default");
        };
        const auto linked = [&](const QString &input) {
            return m_document.graph.nodes.value(node).inputs.value(input).kind() == InputValue::Kind::Link;
        };
        const QString aspect = held(QStringLiteral("aspect")).toString(), width = QStringLiteral("width"), height = QStringLiteral("height");
        if (linked(QStringLiteral("aspect")) || (aspect == QLatin1String("custom") && (linked(width) || linked(height)))) {
            if (const QSizeF last = m_run.value(node).thumbnailSize; last.width() > 0 && last.height() > 0)
                shape = {{"aspect", "custom"}, {"width", qRound(last.width())}, {"height", qRound(last.height())}};
        } else {
            shape = {{"aspect", aspect}, {"width", held(width).toInt()}, {"height", held(height).toInt()}};
        }
    }
    QVariantMap view{{"camera", camera}, {"limits", limits}, {"editable", editable}, {"shape", shape}, {"window", window}};
    if (const QVariantMap paint = paintOf(node, editable, window); !paint.isEmpty())
        view.insert("paint", paint);
    return view;
}

// The mask painted on the face (Select Splat Region's `painted`, #1110) is over the whole view, in the frame the node renders: it is painted only
// while nothing moves the view behind the face's back, which a link would (a camera or a camera or window number), and while the window is whole.
QVariantMap CanvasModel::paintOf(const QString &node, bool editable, const QVariantMap &window) const {
    const QString input = widgetInput(node, QStringLiteral("mask"));
    if (input.isEmpty())
        return {};
    const Node held = m_document.graph.nodes.value(node);
    const auto linked = [&](const QString &name) { return held.inputs.value(name).kind() == InputValue::Kind::Link; };
    const QStringList &numbers = nodes::cameraNumberNames();
    const bool free = editable && !linked(QStringLiteral("mask")) && !linked(input) && std::none_of(numbers.cbegin(), numbers.cend(), linked);
    const bool whole = window.value("whole", true).toBool();
    const QString path = held.inputs.value(input).literal().toString();
    // What still works: a painted mask can always be cleared (and an undo or an unlink brings the tools back).
    const QString hint = !free ? tr("Painting is off while a mask, a camera, or a camera or window number is linked. Unlink it, or undo the change, to paint.")
                         : !whole ? tr("Painting is off while the window is part of the view: set it back to the whole view.") : QString();
    return {{"available", free && whole}, {"path", path}, {"hint", hint.isEmpty() || path.isEmpty() ? hint : hint + QLatin1Char(' ') + tr("Or clear the painted mask.")}};
}

QSize CanvasModel::regionMaskSize(int photoWidth, int photoHeight) const {
    const std::optional<view3d::FrameSize> size = view3d::frameSize(photoWidth, photoHeight, view3d::FrameShape{});
    return size ? QSize(size->width, size->height) : QSize();
}

// The mask carries the view it was painted at (`painted_view`, the camera and window numbers as the run reads them): the run uses it at that view
// only, so a view moved by any way this model does not see (a link, the App view, the CLI) says so instead of selecting the wrong part.
QString CanvasModel::setRegionMask(const QString &node, const QString &path) {
    const QString input = widgetInput(node, QStringLiteral("mask"));
    if (input.isEmpty() || !isViewport(node))
        return tr("This node has no mask to paint.");
    if (m_document.graph.nodes.value(node).inputs.value(input).literal().toString() == path)
        return {};
    const QVariantMap view = viewCamera(node);
    const QVariantMap paint = view.value("paint").toMap();
    if (!path.isEmpty() && !paint.value("available").toBool())
        return paint.value("hint").toString();
    QString seen; // the numbers it is painted at
    if (!path.isEmpty()) {
        const QVariantMap camera = view.value("camera").toMap(), window = view.value("window").toMap();
        seen = QString::fromUtf8(QJsonDocument(nodes::viewNumbers([&](const QString &name) -> std::optional<double> {
                                     const QVariantMap &from = camera.contains(name) ? camera : window;
                                     return from.contains(name) ? std::optional<double>(from.value(name).toDouble()) : std::nullopt;
                                 }, limitsFromMap(view.value("limits").toMap()))).toJson(QJsonDocument::Compact));
    }
    beginEdit();
    QString problem = widgets()->setText(node, input, path);
    if (problem.isEmpty() && !widgets()->spec(node, kPaintedView).isEmpty())
        problem = widgets()->setText(node, kPaintedView, seen);
    endEdit(path.isEmpty() ? tr("Clear mask") : tr("Paint mask"));
    return problem;
}

// A camera or window number of a viewport with a painted mask that changes takes the paint away, in the same write: the mask was painted on the
// view those numbers drew, so it would select the wrong Gaussians on another (the undo step that moves the view gives the paint back).
void CanvasModel::followCamera(Document &document, const QString &node, const QString &input, const QJsonValue &value) const {
    const QString painted = widgetInput(node, QStringLiteral("mask"));
    if (painted.isEmpty() || !nodes::cameraNumberNames().contains(input) || !isViewport(node) || !document.graph.nodes.contains(node))
        return;
    Node &n = document.graph.nodes[node];
    if (n.inputs.value(painted).literal().toString().isEmpty())
        return;
    const double fallback = widgets()->spec(node, input).value("default").toDouble();
    const auto held = n.inputs.constFind(input);
    const bool literal = held == n.inputs.cend() || held->kind() == InputValue::Kind::Literal;
    const double before = held != n.inputs.cend() && held->literal().isDouble() ? held->literal().toDouble() : fallback;
    const double after = value.isDouble() ? value.toDouble() : fallback; // undefined: the input is unset, at its default
    if (literal && qFuzzyCompare(1 + before, 1 + after))
        return; // the same number, or one that is no number a camera has
    n.inputs.remove(painted);
    n.inputs.remove(kPaintedView);
}

bool CanvasModel::setViewCamera(const QString &node, const QVariantMap &camera) {
    const QVariantMap now = viewCamera(node);
    if (now.isEmpty() || !now.value("editable").toBool())
        return false;
    const QVariantMap held = now.value("camera").toMap();
    QStringList changed;
    for (const QString &input : kCameraInputs) {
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

void CanvasModel::viewSees(const QString &node, const QString &id) {
    const QString source = QStringLiteral("source");
    // At the top level only: a group's definition is every instance's, each with a photo of its own.
    if (!m_scope.isEmpty() || !isViewport(node) || isSplatView(node) || widgets()->spec(node, source).isEmpty())
        return;
    const auto moved = [this, node] {
        const QVariantMap now = viewCamera(node);
        const QVariantMap camera = now.value("camera").toMap();
        if (!now.value("editable").toBool())
            return false;
        for (auto it = camera.cbegin(); it != camera.cend(); ++it)
            if (!qFuzzyCompare(1 + it->toDouble(), 1 + neutralCamera(it.key())))
                return true;
        return false;
    };
    if (!moved())
        return;
    const QString recorded = m_document.graph.nodes.value(node).inputs.value(source).literal().toString();
    if (recorded == id)
        return;
    if (!recorded.isEmpty()) {
        resetForPicture(node, id, tr("Reset view"), moved, [this, node] {
            const QVariantMap camera = viewCamera(node).value("camera").toMap();
            for (auto it = camera.cbegin(); it != camera.cend(); ++it)
                widgets()->setValue(node, it.key(), neutralCamera(it.key()));
        });
        return;
    }
    // Not set for any photo yet: this one's from now on. It changes nothing a run makes (the kernel's key leaves `source` out), so it is
    // no step of its own: it goes into the document and every step that has the node (at the top level, where this is) without one.
    onNextPass(node, [this, node, id, source, moved] {
        const auto due = [&] { return moved() && m_document.graph.nodes.value(node).inputs.value(source).literal().toString().isEmpty(); };
        if (!due())
            return;
        finishGestures(); // a step still open is one of its own, and may have recorded the photo itself
        if (!due())
            return;
        rewriteDocuments([&](Document &document) {
            if (const auto found = document.graph.nodes.find(node);
                found != document.graph.nodes.end() && found->inputs.value(source).literal().toString().isEmpty())
                found->inputs.insert(source, InputValue::literal(id));
        });
        contentChanged();
    });
}

void CanvasModel::resetCamerasForNewPhotos() {
    if (!m_registry)
        return;
    const auto photoInput = [this](const Node &node) {
        const NodeType *type = m_registry->nodeTypeFor(node.type, node.version.major);
        return type ? cameraPhotoInput(*type) : QString();
    };
    // At the top level only (a group's definition is every instance's), also while a group is entered: what feeds it may be inside one.
    const Nodes &top = whole().graph.nodes;
    if (std::none_of(top.cbegin(), top.cend(), [&](const Node &node) { return !photoInput(node).isEmpty(); }))
        return;
    Document after = document();
    bool changed = false;
    for (auto it = after.graph.nodes.begin(); it != after.graph.nodes.end(); ++it) {
        const QString input = photoInput(*it);
        const auto was = m_editBefore.document.graph.nodes.constFind(it.key());
        if (input.isEmpty() || was == m_editBefore.document.graph.nodes.cend() || was->type != it->type)
            continue; // a new node (paste, duplicate) brings its own camera
        const QStringList now = photoOrigin(after, *m_registry, it.key(), input).photos;
        if (now.isEmpty())
            continue; // no photo
        const QStringList before = photoOrigin(m_editBefore.document, *m_registry, it.key(), input).photos;
        // The files are read only when the names differ.
        if (now == before || photoContents(now) == photoContents(before))
            continue;
        for (const QString &name : cameraInputs()) {
            const auto number = it->inputs.find(name);
            // A linked number stays, and so does one this very edit set.
            if (number == it->inputs.end() || number->kind() != InputValue::Kind::Literal || *number != was->inputs.value(name)
                || number->literal().toDouble() == neutralCamera(name))
                continue;
            *number = InputValue::literal(neutralCamera(name));
            changed = true;
        }
    }
    if (!changed)
        return;
    QStringList order;
    for (const NodeRow &row : m_rows)
        order << row.id;
    restore({after, order}, false);
}

QStringList CanvasModel::photoContents(const QStringList &photos) {
    const QLatin1String file("file:");
    QStringList out;
    for (const QString &photo : photos) {
        QString content = photo;
        if (photo.startsWith(file)) {
            const Result<QString> path = inputFilePath(expandHome(photo.mid(file.size())), workflowFile(), QStringLiteral("file"));
            if (const QFileInfo info(path ? path.value() : QString()); path && info.isFile()) { // never a device
                QString &hash = m_photoHashes[QStringLiteral("%1|%2|%3").arg(path.value()).arg(info.size()).arg(info.lastModified().toMSecsSinceEpoch())];
                if (hash.isEmpty())
                    hash = sha256File(path.value());
                if (!hash.isEmpty())
                    content = hash;
            }
        }
        out << content;
    }
    out.removeDuplicates();
    out.sort();
    return out;
}

void CanvasModel::recordViewPhotos() {
    if (!m_scope.isEmpty())
        return;
    QHash<QString, QString> photos;
    for (auto it = m_document.graph.nodes.cbegin(); it != m_document.graph.nodes.cend(); ++it) {
        const QString photo = m_run.value(it.key()).viewPhoto;
        const QStringList camera = pictureBoundInputs(it->type);
        if (photo.isEmpty() || camera.isEmpty() || !isViewport(it.key()) || isSplatView(it.key()))
            continue; // the photo is not known: the camera stays the recorded one's
        const auto was = m_editBefore.document.graph.nodes.constFind(it.key());
        if (was == m_editBefore.document.graph.nodes.cend())
            continue; // a new node brings its own
        if (std::any_of(camera.cbegin(), camera.cend(), [&](const QString &name) { return was->inputs.value(name).toJson() != it->inputs.value(name).toJson(); }))
            photos.insert(it.key(), photo);
    }
    for (auto it = photos.cbegin(); it != photos.cend(); ++it)
        m_document.graph.nodes[it.key()].inputs.insert(QStringLiteral("source"), InputValue::literal(*it));
}
