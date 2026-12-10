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
#include <QString>

#include <array>
#include <optional>

namespace fugue::panorama {

constexpr double kSensorLongSide = 36.0; // mm
constexpr double kMinFocal = 10;
constexpr double kMaxFocal = 200;
constexpr double kDefaultFocal = 24;
constexpr int kMinSide = 64;
constexpr int kMaxSide = 4096;
constexpr int kMaxViews = 32;
// The shapes a view may take (Image Size's list); "<across>:<down>".
const QStringList &aspectChoices();

struct Camera {
    double yaw = 0;   // degrees, + looks right
    double pitch = 0; // degrees, + looks up, -90..90
    double roll = 0;  // degrees, + turns the camera clockwise
    double focal = kDefaultFocal; // mm, 35 mm equivalent
    bool operator==(const Camera &o) const { return yaw == o.yaw && pitch == o.pitch && roll == o.roll && focal == o.focal; }
};

// One view of a node: a camera and the shape of its frame.
struct View {
    Camera camera;
    QString aspect = QStringLiteral("3:2");
    bool operator==(const View &o) const { return camera == o.camera && aspect == o.aspect; }
};

using Vec3 = std::array<double, 3>;
using Mat3 = std::array<std::array<double, 3>, 3>; // [row][column]

// The field of view in degrees along the frame's long side, and the focal length that gives one.
double fieldOfView(double focal);
double focalForFieldOfView(double degrees);
// The field of view across and down for a frame of `width` x `height`: both from the same tangent scale.
double fieldOfViewAcross(double focal, int width, int height);
double fieldOfViewDown(double focal, int width, int height);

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

// The views the node's `views` input holds, as JSON text: an array of {yaw, pitch, roll, focal, aspect}. `problem` says what is wrong
// with text that is not such an array, or with a number or an aspect outside its range (the first one found); empty when fine.
QList<View> viewsFromText(const QString &text, QString *problem);
QString viewsToText(const QList<View> &views);

} // namespace fugue::panorama
