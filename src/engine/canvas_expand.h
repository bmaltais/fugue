#pragma once

// How far Expand grows the canvas (#847, docs/canvas.md "Refine, Remove and Expand"): pure numbers, no store and no Qt GUI.
//   - expandMargins(): the margins a growth asks for, from the request's `expand` map. One side by an amount (`side` and `percent` or
//     `pixels`), the four sides at once (`margins`: left, top, right, bottom, each pixels or a percent of that axis), or the shape of the
//     picture (`ratio`, and `orientation`): the smallest canvas of that ratio that holds the picture, grown on the axis that is too
//     short, the same on both sides, in multiples of 16 (so it can miss the shape by up to 16 px, and an editor that can only anchor the picture, PhotoCraft's Canvas Size, puts the result where Fugue did). A picture that already has the ratio,
//     and `original`, grow 25% on every side, so a preset always adds something. Nothing here crops: a negative margin is refused.
//   - expandRounds(): a growth in steps. No side may grow by more than half the picture's side it grows from in one round (the canvas
//     grows after each), so a big jump is the fewest rounds that keep to it, every margin split evenly, the larger parts first. One round
//     for everything the bar offered before (25% and 50% of one side).

#include <QList>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include "engine/canvas_router.h"
#include "engine/result.h"

namespace fugue::canvas {

struct Margins {
    int left = 0, top = 0, right = 0, bottom = 0;
    bool operator==(const Margins &o) const { return left == o.left && top == o.top && right == o.right && bottom == o.bottom; }
    bool any() const { return left > 0 || top > 0 || right > 0 || bottom > 0; }
    // How many sides grow.
    int sides() const { return int(left > 0) + int(top > 0) + int(right > 0) + int(bottom > 0); }
};

inline constexpr int expandMultiple = 16;
inline constexpr double expandRoundFraction = 0.5; // the most a side grows in a round, of the picture's side it grows from
inline constexpr int expandMaxRounds = 8;

// The ratios the presets offer ("original" first), as words: "original", "1:1", "5:4", "4:3", "3:2", "16:9".
QStringList expandRatios();
QStringList expandOrientations(); // "landscape", "portrait"

// An error with `act_refused` for a side that is not left, right, top or bottom, a ratio or orientation that is not offered, a negative
// or empty growth, or an `expand` that names nothing to do.
Result<Margins> expandMargins(const QVariantMap &expand, int width, int height);

// The margins of each round, in order; their sum is `total`. Empty when `total` grows nothing.
QList<Margins> expandRounds(const Margins &total, int width, int height, double maxFraction = expandRoundFraction, int maxRounds = expandMaxRounds);

// The canvas after growing by `margins`, in the old canvas's pixels (x and y negative on the left and the top).
RouteRect grownBounds(const Margins &margins, int width, int height);

} // namespace fugue::canvas
