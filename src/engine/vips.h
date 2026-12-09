#pragma once

// libvips set up the way spike 03 decided (spec 9.2): concurrency 1, because
// the engine's executor already runs CPU nodes in parallel, and an operation
// cache of 0, because the engine has its own result cache.
//
// Every engine function that touches libvips calls initVips() itself; call it
// early anyway to learn whether libvips works. A lone CPU node may raise its
// own concurrency later (the scheduler's choice, not measured yet).

#include <QString>

#include <vips/vips8>

#include "engine/result.h"

namespace fugue {

// Starts libvips once per process; later calls only return the first result.
bool initVips();

// The error when initVips() failed (internal).
Error vipsUnavailable();

// The libvips loader that would open `path` (sniffed from its content), when it is one libvips counts as safe for files from
// anywhere; else why not: no loader, or an untrusted one (magick, svg, pdf, dcraw, openexr, jxl, jp2k, fits, mat, openslide,
// ppm, rad, csv, raw, vips, analyze; VIPS_OPERATION_UNTRUSTED). For what a pack's sandboxed program wrote (6.7.1): the block is
// per file, so the person's own RAW, EXR or SVG files still open.
QString untrustedLoaderProblem(const QString &path);

// A libvips failure as an error, with libvips' own message. The code follows one rule:
// media_unreadable when libvips was reading an input's pixels (a file it cannot decode),
// internal for anything else (making, converting or writing an image).
Error vipsError(const vips::VError &error, const QString &code = QStringLiteral("internal"));

// A working image (float or double, 0 to 1, as the pixel nodes and Canvas Region make it and PNG
// saving reads it) as 8-bit sRGB, or gray for one or two bands, so colourspace() and code that takes
// 255 for full read it right (#867); an image of any other format as it is.
vips::VImage eightBitIfWorking(const vips::VImage &image);

// Whether the image has an alpha channel, decided by its bands as the pixel nodes read them (pixel_io.cpp): two (gray and alpha) or
// four (color and alpha). Not by VImage::has_alpha(), which asks the interpretation too: a picture a node made by joining a mask
// as a band (Remove Background) is "multiband", and libvips then says it has none.
inline bool hasAlphaBand(const vips::VImage &image) {
    return image.bands() == 2 || image.bands() == 4;
}

} // namespace fugue
