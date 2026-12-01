#pragma once

// How a model file's name is shown (#840): without the format extension (.safetensors, .gguf, .sft), which takes room the useful
// part (size, quantization) needs. A label only: matching, storing, hashing, searching and the CLI use the full name.

#include <QSet>
#include <QString>
#include <QStringList>

namespace fugue {

// `name` without a trailing .safetensors, .gguf or .sft (any case); anything else, and a name that is only an extension, as it is.
QString modelDisplayName(const QString &name);

// The format a file's extension says ("GGUF", "safetensors"), or empty for a name with none of the three.
QString modelFormatTag(const QString &name);

// The names (of `names`) whose display name another name has too (flux-q8.gguf beside flux-q8.safetensors): those keep their
// extension, so two files that differ only by it stay apart.
QSet<QString> modelNamesKeepingExtension(const QStringList &names);

// What to show for `name`: the full name when it is in `keep`, else modelDisplayName.
QString modelShownName(const QString &name, const QSet<QString> &keep);

} // namespace fugue
