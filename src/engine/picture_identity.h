#pragma once

// A picture's identity as the canvas and a node both see it (the Crop's `source`, spec 12.7): the hex of the content hash of
// its handle ("sha256:<hex>" -> "<hex>"), the same text the canvas's thumbnail of it is kept under. Empty for a handle with
// no content hash (an unhashed file, or a picture held only in memory), which has no identity.

#include <QString>
#include <QStringList>

namespace fugue {

inline QString pictureIdentity(const QString &handleHash) {
    const QString key = handleHash.section(QLatin1Char(':'), -1);
    return key.contains(QLatin1Char('/')) ? QString() : key;
}

// The inputs whose values were set for the picture a node's `source` names: the Crop's frame, the 3D View's camera. Empty for a
// node with no `source`.
inline QStringList pictureBoundInputs(const QString &type) {
    if (type == QLatin1String("fugue/crop"))
        return {QStringLiteral("x"), QStringLiteral("y"), QStringLiteral("width"), QStringLiteral("height")};
    if (type == QLatin1String("fugue/view-3d"))
        return {QStringLiteral("azimuth"), QStringLiteral("elevation"), QStringLiteral("roll"), QStringLiteral("distance"),
                QStringLiteral("target_x"), QStringLiteral("target_y"), QStringLiteral("target_z"), QStringLiteral("lens")};
    return {};
}

// A 3D View camera number at the photo's own view.
inline double neutralCamera(const QString &input) {
    return input == QLatin1String("distance") || input == QLatin1String("lens") ? 1 : 0;
}

} // namespace fugue
