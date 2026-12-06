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

// The camera numbers of a viewport (spec 14.6), as 3D View and Object to 3D declare them.
inline QStringList cameraInputs() {
    return {QStringLiteral("azimuth"), QStringLiteral("elevation"), QStringLiteral("roll"), QStringLiteral("distance"),
            QStringLiteral("target_x"), QStringLiteral("target_y"), QStringLiteral("target_z"), QStringLiteral("lens")};
}

// The inputs whose values were set for one picture: the Crop's frame, the camera of 3D View and Object to 3D. Empty for any other
// node. Object to 3D's camera is reset by the edit that brings another photo (engine/photo_origin.h, spec 14.7), not by its `source`.
inline QStringList pictureBoundInputs(const QString &type) {
    if (type == QLatin1String("fugue/crop"))
        return {QStringLiteral("x"), QStringLiteral("y"), QStringLiteral("width"), QStringLiteral("height")};
    if (type == QLatin1String("fugue/view-3d") || type == QLatin1String("fugue/object-3d"))
        return cameraInputs();
    return {};
}

// Load Image's record of the picture its `mask` or `crop` was set on (`mask_source`, `crop_source`): "<picture hash>|<mask file
// name, or the crop>". It speaks only for the value it names, so one set from outside (the CLI, a hand edit) is not judged by an
// older record. A mask's name, not its path: saving moves the file beside the workflow.
inline QString pictureRecord(const QString &hash, const QString &value) {
    return hash + QLatin1Char('|') + value.section(QLatin1Char('/'), -1);
}

// The picture hash `record` holds for `value`; empty when it speaks of another one.
inline QString recordedPictureHash(const QString &record, const QString &value) {
    return record.section(QLatin1Char('|'), 1) == value.section(QLatin1Char('/'), -1) ? record.section(QLatin1Char('|'), 0, 0) : QString();
}

// A mask the group around a Load Image does not expose follows its picture (spec 14.4, #924): true when the instance gives `file` a
// literal (`given`) that names another file than the definition's own (`own`) and the definition has a `mask` set. Judged by the
// file's name; a link or an empty file on either side keeps the mask. One rule for the compile and for Ungroup.
inline bool maskLeavesWithPicture(const QString &own, const QString &given, const QString &mask) {
    return !mask.isEmpty() && !own.isEmpty() && !given.isEmpty() && given.section(QLatin1Char('/'), -1) != own.section(QLatin1Char('/'), -1);
}

// A 3D View camera number at the photo's own view.
inline double neutralCamera(const QString &input) {
    return input == QLatin1String("distance") || input == QLatin1String("lens") ? 1 : 0;
}

} // namespace fugue
