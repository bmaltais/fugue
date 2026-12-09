#pragma once

// The characters kept in the documents folder (Save Character and Load Character, spec 14.7): one folder each under
// <documentsDir>/characters/<name>/, holding the splat and, when they were given, its photo, matte and a record.
// A name is a plain folder name, so a typed name can never reach another folder.

#include <QString>
#include <QStringList>

#include "engine/result.h"

namespace fugue {

// The files of a character folder.
inline constexpr char kCharacterSplat[] = "splat.ply";
inline constexpr char kCharacterPhoto[] = "photo.png";
inline constexpr char kCharacterMatte[] = "matte.png";
inline constexpr char kCharacterMeta[] = "meta.json";

// A character's name: letters, digits, spaces, `-`, `_` and `.` (not first), 1 to 64 characters, no `..`. The name
// trimmed, or an error on `input` that says what is wrong (a path separator included).
Result<QString> characterName(const QString &typed, const QString &input = QStringLiteral("name"));

// <documentsDir>/characters, and the folder of a name that characterName accepted.
QString charactersDir();
QString characterFolder(const QString &name);

// The names of the characters kept: the folders of charactersDir() that hold a splat, sorted without regard to case.
QStringList characterNames();

} // namespace fugue
