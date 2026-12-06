#pragma once

// Which photo reaches an input, as the graph says it, with no run (spec 14.7): what the window compares before and after an
// edit to tell whether a node got a new photo.

#include "engine/document.h"
#include "engine/node_type.h"

#include <QSet>
#include <QString>
#include <QStringList>

namespace fugue {

class Registry;

// The input that takes the photo of a node whose camera starts again with every new photo: the first image input of a type
// with a `fugue/splat` output (Object to 3D). Empty for any other type.
QString cameraPhotoInput(const NodeType &type);

struct PhotoOrigin {
    // Where the pictures come from, sorted, each once: "file:<path as written>" for a picture file a node reads (also a path a
    // Text node gives it), "named-by:<node>.<output>" for a path no literal says, "made:<node>.<output>" for a node that makes a
    // picture from no picture. Empty when no picture reaches the input.
    QStringList photos;
    // The nodes of document.graph the pictures pass through, the sources included (a group instance stands for what is inside it).
    QSet<QString> nodes;
};

// Walks the links back from `input` of `node` along the inputs that take a picture or a video (and those of any type), into
// groups. A mask input is not followed. A setting, a seed, a model or a node put on the way changes nothing.
PhotoOrigin photoOrigin(const Document &document, const Registry &registry, const QString &node, const QString &input);

} // namespace fugue
