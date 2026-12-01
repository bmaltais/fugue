#pragma once

// The sizes Generate Image and Edit Image send (spec 14.1), as pure functions of sizes: what the nodes' request() does with the
// pictures it is given (the start image fitted, a reference taken as it is or fitted) and what the check (outputSizes) and the cost
// estimate (#403) say before a run, from the sizes of the pictures that are linked. One rule, so a figure shown before a run is the
// size the run sends. Nothing here reads a file.

#include <QSize>

#include <optional>

namespace fugue {

constexpr double kMegapixel = 1024.0 * 1024.0;
// Image sizes go in steps of 64 (Fantasi's generator).
constexpr int kSizeMultiple = 64;

// The size of `megapixels` (of 1024 x 1024 pixels each) in the shape `aspect` (width / height), each side a multiple of `multiple`
// and at least one step: the width is the nearest multiple to the exact one, the height the nearest to the area left (Image Size).
QSize sizeForMegapixels(double aspect, double megapixels, int multiple);

// The size nearest a megapixel in the shape width x height, in steps of 64.
QSize fitMegapixel(int width, int height);

// A side in the shape of `aspect` (width / height) next to a given one, in steps of 64.
int alongside(double length, double aspect);

// Whether a picture of this size may go to the model as it is: in steps of 64 and near a megapixel (0.4 to 1.6). The file must
// also be an upright PNG, which a size does not say.
bool mayGoAsItIs(const QSize &picture);

// The size a picture goes to the model at when nothing else sets it: its own when it goes as it is (`asItIs`), else fitted near a
// megapixel. `asItIs` unknown (only the size is): the answer is known when the size settles it, that is when the picture cannot go
// as it is, or when fitting gives its own size; else nothing, never a guess.
std::optional<QSize> ownSentSize(const QSize &picture, std::optional<bool> asItIs);

// Generate Image's start image: both sides written, else one written side with the other in the image's shape, else its own
// size (`own`, nothing when that is not known). `width` and `height` are the written sides.
std::optional<QSize> startImageSize(std::optional<int> width, std::optional<int> height, const QSize &picture, const std::optional<QSize> &own);

} // namespace fugue
