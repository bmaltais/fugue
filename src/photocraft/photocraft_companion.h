#pragma once

// Finding the companion, `fugue-photocraft` (docs/photocraft-panel.md). A command line, split into words as a shell would split it without
// expanding anything (QProcess::splitCommand): one program and its arguments, so `uv run --directory ~/github/fugue-photocraft fugue-photocraft`
// works as well as a path. Where it comes from, in this order:
//
//   1. the environment variable FUGUE_PHOTOCRAFT (a run's own choice beats a kept one),
//   2. the setting `photocraft_companion` of settings.json,
//   3. `fugue-photocraft` on PATH.
//
// A choice of 1 or 2 that names a program that is not there is said as it is (it is never replaced by the next one: the person asked for
// that one). Only the first word is looked up: a path (a leading ~/ is the home folder) or a name on PATH.

#include <QString>
#include <QStringList>

namespace fugue::photocraft {

enum class Source { Environment, Setting, Path };

struct Lookup {
    Source source = Source::Path;
    QString program;   // the first word, as written
    QStringList argv;  // the program as found (absolute) and its arguments; empty when nothing was found
    bool found() const { return !argv.isEmpty(); }
};

// `environment` is the value of FUGUE_PHOTOCRAFT and `setting` the value of photocraft_companion (either may be empty). `searchPaths` are the
// folders a name is looked up in; empty: the PATH of this process.
Lookup findCompanion(const QString &environment, const QString &setting, const QStringList &searchPaths = {});

// The name of the variable and the key, for the words that say where a choice was made.
constexpr const char *kEnvironmentVariable = "FUGUE_PHOTOCRAFT";
constexpr const char *kSettingKey = "photocraft_companion";
constexpr const char *kDefaultProgram = "fugue-photocraft";

} // namespace fugue::photocraft
