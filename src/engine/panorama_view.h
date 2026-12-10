#pragma once

// 360 View (spec 14.2): the maths of a perspective camera inside an equirectangular picture, shared by the node's kernel
// (nodes/panorama_projection.h), the face on the canvas and the tests. Plain numbers: no pixels, no GPU.
//
// Conventions (recorded in the node's help and the spec):
//  - The picture is equirectangular, 2:1. Its centre column is longitude 0 (the "front"), longitude grows to the right
//    (east) and latitude grows upward: u = (lon / 360 + 0.5) W, v = (0.5 - lat / 180) H, a pixel i covering [i, i + 1).
//  - World axes: x right (east), y up, z front (longitude 0, latitude 0): lon = atan2(x, z), lat = asin(y).
//  - The camera looks along +z of its own axes (x right, y up) before it is turned by R = Ry(yaw) Rx(pitch) Rz(roll):
//    yaw + looks right, pitch + looks up, roll + turns the camera clockwise about its view (so the scene turns the
//    other way, as in 3D View). Hugin and PTGui roll the picture instead, so their roll has the other sign.
//  - Focal length is 35 mm equivalent: the sensor's long side is 36 mm, like Blender's Auto sensor fit. The view's long
//    side spans 2 atan(18 / f); the short side as much as its aspect ratio makes of it, in tangents (a rectilinear view).
//  - A pixel (px, py) of a W x H view whose long side is L: its ray is (tx, ty, 1) with
//    tx = (px + 0.5 - W / 2) / (L / 2) * 18 / f, ty = -(py + 0.5 - H / 2) / (L / 2) * 18 / f.

#include <QList>
#include <QPointF>
#include <QString>

#include <array>
#include <cmath>
#include <optional>

namespace fugue::panorama {

// The one pi of the node, the face and their tests (std::numbers::pi needs C++20; the repo is C++17, where M_PI is its idiom).
constexpr double kPi = M_PI;

constexpr double kSensorLongSide = 36.0; // mm
constexpr double kMinFocal = 10;
constexpr double kMaxFocal = 200;
constexpr double kDefaultFocal = 24;
constexpr int kMinSide = 64;
constexpr int kMaxSide = 4096;
// The node's `size_mode` choices: every view at `size` on its long side, or each at the panorama's own detail (matchedSide).
constexpr const char *kSizeFixed = "Fixed";
constexpr const char *kSizeMatch = "Match the panorama";
// Match mode's sides are a multiple of this (what image models and upscalers work in steps of).
constexpr int kSideMultiple = 8;
// The most views one node holds (its `selected` input's max is one less: tests/nodes/test_panorama_view.cpp checks the manifest).
constexpr int kMaxViews = 32;
// The height over the width of the node's face on the canvas: the map (the panorama, 2:1: half the width) over the lens band and the
// live view of the selected view (canvas/PanoramaView.qml).
constexpr double kFaceAspect = 1.25;
// The shapes a view may take (Image Size's list); "<across>:<down>".
const QStringList &aspectChoices();

struct Camera {
    double yaw = 0;   // degrees, + looks right
    double pitch = 0; // degrees, + looks up, -90..90
    double roll = 0;  // degrees, + turns the camera clockwise
    double focal = kDefaultFocal; // mm, 35 mm equivalent
};

// One view of a node: a camera and the shape of its frame.
struct View {
    Camera camera;
    QString aspect = QStringLiteral("3:2");
};

using Vec3 = std::array<double, 3>;
using Mat3 = std::array<std::array<double, 3>, 3>; // [row][column]

// The field of view in degrees along the frame's long side.
double fieldOfView(double focal);

// The long side, in pixels, at which the middle of a view of focal length `focal` has the panorama's own pixels a radian: the long side spans
// 2 tan(F / 2) = 36 / focal in tangents, and at its middle the panorama holds width / 2 pi pixels a radian. Rounded to a multiple
// of kSideMultiple and held within kMinSide to kMaxSide. A view cut at this size invents no pixel; later nodes upscale it.
int matchedSide(double focal, int panoramaWidth);

// `aspect` ("3:2") as across and down, none when it is not two positive whole numbers.
std::optional<std::array<int, 2>> parseAspect(const QString &aspect);
// The frame with `longSide` pixels on its long side and the shape `aspect`: the short side rounded to a whole pixel, at least 1.
// None for an aspect that does not parse.
std::optional<std::array<int, 2>> frameSize(const QString &aspect, int longSide);

// The camera's rotation, camera to world (columns: its right, up and front axes in the world's).
Mat3 rotation(const Camera &camera);
// The world direction (unit) of the ray (tx, ty, 1) of the camera.
Vec3 direction(const Mat3 &rotation, double tx, double ty);
// The ray's tangents of pixel (px, py) (a pixel centre is +0.5) of a width x height frame.
std::array<double, 2> rayOf(double focal, int width, int height, double px, double py);

// Longitude and latitude in radians of a world direction (unit).
std::array<double, 2> longitudeLatitude(const Vec3 &direction);

// ---- The panorama map (#1135): where a view is on the picture ---------------------------------------------------------------
// A place on the picture is (u, v), each 0..1 from the top left, as in the formulas above; a view's centre is its yaw and pitch.

// The (u, v) of a world direction (unit) and the direction of a (u, v).
QPointF uvOf(const Vec3 &direction);
Vec3 directionOf(double u, double v);
// The yaw and pitch (degrees) that centre a view on (u, v): (yaw, pitch) of a QPointF.
QPointF centreAt(double u, double v);
// The (u, v) where the view's frame point (fx, fy) looks, each -1..1 across and up the frame (0, 0 is its middle, 1, 1 its top right).
QPointF spot(const View &view, double fx, double fy);
// Whether the world direction (unit) is inside the view's frame, so exactly across the 0/360 edge and over the poles.
bool contains(const View &view, const Vec3 &direction);
// The solid angle the frame covers, in steradians.
double solidAngle(const View &view);
// The view under a click on (u, v): of those whose frame holds it the smallest, the selected one before the others of its size, then the
// later one; -1 when none does.
int viewAt(const QList<View> &views, int selected, double u, double v);
// The frame's edge on the picture as lines of (u, v), 32 steps to a side: curved (a straight edge of the frame is a great circle), cut
// where it crosses the 0/360 edge (each piece stops at u = 0 or 1 and goes on at the other), and, when the frame holds a pole, one line from
// edge to edge closed along the top or bottom of the picture. A frame inside the picture is one closed line (its first point again last).
QList<QList<QPointF>> footprint(const View &view);

// The views the node's `views` input holds, as JSON text: an array of {yaw, pitch, roll, focal, aspect}. A key left out has its default;
// one of the wrong type (a number as text, an entry that is no object) is refused, not defaulted. `problem` says what is wrong with
// text that is not such an array, or with a number or an aspect outside its range (the first one found); empty when fine.
QList<View> viewsFromText(const QString &text, QString *problem);
QString viewsToText(const QList<View> &views);

} // namespace fugue::panorama
