#pragma once

// The one primitive of CanvasStore::sweep (engine/canvas_store.h) that decides whether a file is lost, kept apart so a test can
// call it on a file it has just touched.

#include <QString>

namespace fugue::canvas {

enum class Removal {
    Removed, // the file is gone, `bytes` is its size
    Touched, // it was used again after it was judged old: it is back in its place and stays
    Gone,    // it was not there any more
    Failed   // it could not be removed (or put back: it is then under its `.sweep` name, which the next sweep puts back or removes)
};

// Removes the regular file `path`, which was judged older than `cutoffMs` (milliseconds since the epoch), only if it still is.
// It is renamed to `<path>.sweep` first and its mtime is read from there: a writer that reuses the object touches it
// (CanvasStore::storeBlob and the like), and a touch of a name that is gone fails and makes the writer write the file again, so a touch
// is either seen here (the file goes back) or never lost on a file that is gone. Never follows or removes a link or a folder.
Removal removeIfStillOld(const QString &path, qint64 cutoffMs, qint64 *bytes);

} // namespace fugue::canvas
