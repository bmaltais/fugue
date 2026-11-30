#pragma once

// A picture's identity as the canvas and a node both see it (the Crop's `source`, spec 12.7): the hex of the content hash of
// its handle ("sha256:<hex>" -> "<hex>"), the same text the canvas's thumbnail of it is kept under. Empty for a handle with
// no content hash (an unhashed file, or a picture held only in memory), which has no identity.

#include <QString>

namespace fugue {

inline QString pictureIdentity(const QString &handleHash) {
    const QString key = handleHash.section(QLatin1Char(':'), -1);
    return key.contains(QLatin1Char('/')) ? QString() : key;
}

} // namespace fugue
