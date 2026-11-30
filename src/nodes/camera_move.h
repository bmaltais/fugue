#pragma once

// Camera Move (camera move, #832, spec 14.2): a camera position around the subject, snapped to the poses a camera-angle
// LoRA was trained on and written in its phrasing. No model and no pixels: a table per model family, so a new family
// is a new table, not new code. The kernel lives in camera_move.cpp (addCameraMoveKernels, nodes/kernels.h).
//
// Sign convention (every family): azimuth 0 is the front, positive moves the camera to its own right around the
// subject (the subject then turns to the picture's left), 180 is the back; elevation positive raises the camera and
// looks down. ComfyUI's CameraAngle puts the camera at (sin az, cos az) with 90 as "right side view", the same way.

#include <QList>
#include <QString>

#include "engine/result.h"

namespace fugue::nodes {

// One pose a LoRA knows along one axis.
struct CameraStop {
    double degrees = 0; // azimuth in (-180, 180], or elevation
    QString term;       // the LoRA's words: "front-right quarter view"
    QString name;       // short, for the note: "front-right quarter"
};

struct CameraDistance {
    QString id;   // the node's choice: close-up, medium, wide
    QString term; // the LoRA's words: "medium shot"
    QString name; // for the note: "medium"
};

struct CameraFamily {
    QString id;      // the node's `family` choice
    QString pattern; // the prompt, {azimuth} {elevation} {distance} replaced by the stops' terms
    QString lora;    // the LoRA's file name, as its model card gives it
    double strength = 1.0;
    QList<CameraStop> azimuths;   // any order; snapped by the shortest way round the circle
    QList<CameraStop> elevations; // ascending
    QList<CameraDistance> distances;
};

// The families the node knows, in its `family` choices' order.
const QList<CameraFamily> &cameraFamilies();
// The family of that id, or null.
const CameraFamily *cameraFamily(const QString &id);

struct CameraPose {
    CameraStop azimuth;
    CameraStop elevation;
    CameraDistance distance;
    QString prompt;
    QString note;          // "front-right quarter, eye level, medium", with what was held back when a value was beyond the poses
    bool elevationHeld = false; // the elevation was beyond the family's poses by more than half a step
};

// The azimuth in (-180, 180]: 270 is -90, -180 is 180.
double wrapAzimuth(double degrees);

// The family's pose nearest to the request. Azimuth: any finite number, taken round the circle. Elevation: -90 to 90,
// the nearest stop; beyond the last stop it stays there (elevationHeld, and the note says so). A tie (exactly between
// two stops) goes to the stop further from the front or from eye level, so mirrored requests give mirrored poses and a
// half-way request moves the camera. Errors: value_out_of_range (a non-finite azimuth, an elevation outside -90 to 90),
// value_not_in_choices (a distance the family does not have).
Result<CameraPose> snapCamera(const CameraFamily &family, double azimuth, double elevation, const QString &distance);

} // namespace fugue::nodes
