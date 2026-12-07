#pragma once

// Finding the companion, `fugue-photocraft` (docs/photocraft-panel.md). A command line, split into words as a shell would split it without
// expanding anything (QProcess::splitCommand): one program and its arguments, so `uv run --directory ~/github/fugue-photocraft fugue-photocraft`
// works as well as a path. Where it comes from, in this order:
//
//   1. the environment variable FUGUE_PHOTOCRAFT (a run's own choice beats a kept one),
//   2. the setting `photocraft_companion` of settings.json,
//   3. `fugue-photocraft` on PATH,
//   4. the companion Fugue ships (share/fugue/photocraft, a Python package) run by `python3` of PATH, which must be 3.10 or newer.
//
// A choice of 1 or 2 that names a program that is not there is said as it is (it is never replaced by the next one: the person asked for
// that one). Only the first word is looked up: a path (a leading ~/ is the home folder) or a name on PATH. The bundled one is tried last, so a
// companion the person installed (a newer one) always beats it; it is a Lookup of its own source whose argv stays empty when python3 is missing
// or too old (`problem` says which).

#include <QProcessEnvironment>
#include <QString>
#include <QStringList>

namespace fugue::photocraft {

enum class Source { Environment, Setting, Path, Bundled };

// Why the bundled companion cannot be run (Source::Bundled only).
enum class Problem { None, NoPython, OldPython };

struct Lookup {
    Source source = Source::Path;
    QString program;   // the first word, as written
    QStringList argv;  // the program as found (absolute) and its arguments; empty when nothing was found
    Problem problem = Problem::None;
    QString pythonVersion; // Problem::OldPython: the version python3 says it is, as "3.9"
    bool found() const { return !argv.isEmpty(); }
};

// `environment` is the value of FUGUE_PHOTOCRAFT and `setting` the value of photocraft_companion (either may be empty). `searchPaths` are the
// folders a name is looked up in; empty: the PATH of this process. `bundledFolder` is the folder that holds the package `fugue_photocraft` (see
// bundledCompanionFolder()); empty: Fugue ships none here, and the lookup ends at PATH.
Lookup findCompanion(const QString &environment, const QString &setting, const QStringList &searchPaths = {}, const QString &bundledFolder = {});

// The folder the shipped companion's package `fugue_photocraft` is in, found beside the running binary as the bundled templates are
// (engine/templates.h): <prefix>/share/fugue/photocraft (an install or the AppImage), else photocraft/src beside the binary (the build
// folder links the source tree's there); empty when there is none.
QString bundledCompanionFolder();

// The environment the companion runs in, made from `current` (this process's). The companion and the PhotoCraft it starts are the
// person's programs, so they get the ordinary session's folders (baseEnvironment(), the rule of userEnvironment()): PhotoCraft's menu
// entry and settings are found where they are and a PhotoCraft it starts keeps its own folders outside the project. Two variables are
// added: FUGUE_BIN, the Fugue it runs (this one, not an older one on PATH), and FUGUE_HOME, the root `current` names, if any, so that
// Fugue works in this window's project (it redirects its own folders into that root again).
QProcessEnvironment companionEnvironment(const QProcessEnvironment &current, const QString &fugueBin);

// The name of the variable and the key, for the words that say where a choice was made.
constexpr const char *kEnvironmentVariable = "FUGUE_PHOTOCRAFT";
constexpr const char *kSettingKey = "photocraft_companion";
constexpr const char *kDefaultProgram = "fugue-photocraft";
constexpr const char *kPythonProgram = "python3";
constexpr int kPythonMajor = 3;
constexpr int kPythonMinor = 10; // the oldest python3 the bundled companion runs on

} // namespace fugue::photocraft
