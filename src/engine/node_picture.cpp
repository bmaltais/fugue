#include "engine/node_picture.h"

#include "engine/node_type.h"

#include <algorithm>

namespace fugue {

QString pictureModeName(PictureMode mode) {
    switch (mode) {
    case PictureMode::Smart:
        break;
    case PictureMode::Sinks:
        return QStringLiteral("sinks");
    case PictureMode::All:
        return QStringLiteral("all");
    }
    return QStringLiteral("smart");
}

PictureMode pictureModeFromName(const QString &name) {
    if (name == QLatin1String("sinks"))
        return PictureMode::Sinks;
    if (name == QLatin1String("all"))
        return PictureMode::All;
    return PictureMode::Smart;
}

QString pictureOverrideName(PictureOverride value) {
    switch (value) {
    case PictureOverride::Show:
        return QStringLiteral("show");
    case PictureOverride::Hide:
        return QStringLiteral("hide");
    case PictureOverride::Default:
        break;
    }
    return {};
}

PictureOverride pictureOverrideFromName(const QString &name) {
    if (name == QLatin1String("show"))
        return PictureOverride::Show;
    if (name == QLatin1String("hide"))
        return PictureOverride::Hide;
    return PictureOverride::Default;
}

bool pictureRoleFromName(const QString &name, PictureRole *role) {
    if (name == QLatin1String("always"))
        *role = PictureRole::Always;
    else if (name == QLatin1String("result"))
        *role = PictureRole::Result;
    else if (name == QLatin1String("never"))
        *role = PictureRole::Never;
    else
        return false;
    return true;
}

PictureRole pictureRole(const NodeType &type) {
    PictureRole role;
    if (pictureRoleFromName(type.picture, &role))
        return role;
    if (type.sink)
        return PictureRole::Always;
    // A 3D view (an output of type fugue/points, spec 14.6): its face is the viewport the camera is moved in, so a quiet
    // category does not hide it (as Crop's frame, which says so in its manifest; here no manifest has to).
    for (const OutputSpec &output : type.outputs)
        if ((output.type.type.id == QLatin1String("fugue/points") || output.type.type.id == QLatin1String("fugue/splat")) && !output.type.list)
            return PictureRole::Result;
    // Pure transforms repeat the picture before them.
    static const char *const quiet[] = {"Image/Transform", "Image/Adjust", "Image/Mask", "Image/Canvas"};
    for (const char *category : quiet)
        if (type.category == QLatin1String(category) || type.category.startsWith(QLatin1String(category) + QLatin1Char('/')))
            return PictureRole::Never;
    return PictureRole::Result;
}

bool isInputNode(const NodeType &type) {
    bool file = false;
    for (const InputSpec &input : type.inputs) {
        if (input.widget() == QLatin1String("file"))
            file = true;
        else if (const QString &id = input.type.type.id; id == "image" || id == "video" || id == "audio")
            return false;
    }
    return file;
}

bool hasPictureSlot(const NodeType &type) {
    if (type.sink || isInputNode(type))
        return true;
    for (const OutputSpec &output : type.outputs) {
        const QString &id = output.type.type.id;
        if (id == "image" || id == "video" || id == "audio")
            return true;
    }
    return false;
}

bool canPreview(const NodeType &type) {
    if (hasPictureSlot(type))
        return true;
    const auto isLatent = [](const PortSpec &port) { return port.type.id == QLatin1String("fugue/latent"); };
    const bool in = std::any_of(type.inputs.begin(), type.inputs.end(), [&](const InputSpec &input) { return isLatent(input.type); });
    const bool out = std::any_of(type.outputs.begin(), type.outputs.end(), [&](const OutputSpec &output) { return isLatent(output.type); });
    return in && out;
}

bool showsPicture(PictureMode mode, PictureRole role, bool inputNode, PictureOverride override) {
    if (override == PictureOverride::Show)
        return true;
    if (override == PictureOverride::Hide)
        return false;
    if (mode == PictureMode::All)
        return true;
    if (role == PictureRole::Always)
        return true;
    if (role == PictureRole::Never)
        return false;
    return mode == PictureMode::Smart || inputNode;
}

} // namespace fugue
