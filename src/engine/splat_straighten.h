#pragma once

// A splat that leans (spec 14.7): TripoSplat's figure of a photo shot from low with a wide lens comes out leaning back, 22
// degrees in one measured case, while a natural standing posture is about 5. The lean is in the splat and not in the photo's
// camera pose, so it shows in every other view. It is measured in the upright frame (upright() in splat_render.h: x right, y
// down, z away from the photo's camera) as the angle, in the y-z plane, of the opacity-weighted principal axis of the
// centres from the vertical, and undone by turning every Gaussian about the horizontal axis. Plain C++17, no Qt.

#include "engine/splat_file.h"

namespace fugue::splats {

// Above this a measured tilt is a lean to undo (degrees); under it the posture is taken as natural.
constexpr double kLeanThreshold = 8.0;

// The tilt of the splat's principal axis from the vertical, in degrees, seen from the side of the photo's camera with the
// pose's `yawDegrees`: positive when the top is away from the camera, in (-90, 90]. Only meaningful for a standing
// subject; 0 for a splat with no opacity or a round one.
double tiltDegrees(const Cloud &saved, double yawDegrees);

// `saved` turned by `degrees` about the horizontal axis (the upright frame's x) through the origin the photo's camera orbits
// (the pivot of its Source), the top coming towards the camera for a positive angle: every centre, and every Gaussian's
// own axes (its quaternion is multiplied from the left by U^T Rx(degrees) U, U being upright()'s turn about y). With the
// photo's pose pitch lowered by the same angle, the photo's own view is unchanged; a tilt of `degrees` becomes 0.
Cloud leanBy(const Cloud &saved, double yawDegrees, double degrees);

} // namespace fugue::splats
