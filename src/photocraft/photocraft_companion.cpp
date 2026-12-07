#include "photocraft/photocraft_companion.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QProcess>
#include <QStandardPaths>

#include "engine/paths.h"
#include "engine/project.h"

namespace fugue::photocraft {

namespace {

// The program a first word means: a path that is an executable file, or a name found on the search paths.
QString resolved(const QString &word, const QStringList &searchPaths) {
    const QString expanded = expandHome(word);
    if (expanded.contains(QLatin1Char('/'))) {
        const QFileInfo info(expanded);
        return info.isFile() && info.isExecutable() ? info.absoluteFilePath() : QString();
    }
    return QStandardPaths::findExecutable(expanded, searchPaths);
}

Lookup lookupOf(Source source, const QString &line, const QStringList &searchPaths) {
    Lookup lookup;
    lookup.source = source;
    QStringList words = QProcess::splitCommand(line);
    if (words.isEmpty())
        return lookup;
    lookup.program = words.takeFirst();
    const QString program = resolved(lookup.program, searchPaths);
    if (!program.isEmpty())
        lookup.argv = QStringList{program} + words;
    return lookup;
}

// The module the bundled companion is run as, `python3 -m <module>` (its __main__.py runs the command line).
constexpr const char *kBundledModule = "fugue_photocraft";

// -I (isolated: no PYTHONPATH, no user site, no current folder) ignores the environment's module path, so the shim puts the folder on it
// itself, from its first argument, and runs the module as `-m` would. Whatever the panel appends (status --json) follows as the companion's own.
constexpr const char *kShim = "import runpy, sys; sys.path.insert(0, sys.argv.pop(1)); runpy.run_module(sys.argv.pop(1), run_name='__main__', alter_sys=True)";

// What python3 says it is, as {major, minor}; {0, 0} when it cannot be run. Asked once for each program file as it was last changed
// (the window asks for the companion every few seconds, and a process each time is wasted).
std::pair<int, int> pythonVersionOf(const QString &python) {
    static QHash<QString, std::pair<int, int>> known;
    const QFileInfo info(python);
    const QString key = python + QLatin1Char('|') + QString::number(info.lastModified().toMSecsSinceEpoch()) + QLatin1Char('|') + QString::number(info.size());
    if (const auto it = known.constFind(key); it != known.constEnd())
        return *it;
    std::pair<int, int> version{0, 0};
    QProcess process;
    process.start(python, {QStringLiteral("-I"), QStringLiteral("-c"), QStringLiteral("import sys; print(*sys.version_info[:2])")});
    if (process.waitForFinished(5000) && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0) {
        const QStringList numbers = QString::fromUtf8(process.readAllStandardOutput()).simplified().split(QLatin1Char(' '));
        bool major = false, minor = false;
        const int a = numbers.value(0).toInt(&major), b = numbers.value(1).toInt(&minor);
        if (numbers.size() == 2 && major && minor)
            version = {a, b};
    } else if (process.state() != QProcess::NotRunning) {
        process.kill();
    }
    known.insert(key, version);
    return version;
}

Lookup bundledLookup(const QString &folder, const QStringList &searchPaths) {
    Lookup lookup;
    lookup.source = Source::Bundled;
    lookup.program = QString::fromLatin1(kPythonProgram);
    const QString python = QStandardPaths::findExecutable(lookup.program, searchPaths);
    if (python.isEmpty()) {
        lookup.problem = Problem::NoPython;
        return lookup;
    }
    const auto [major, minor] = pythonVersionOf(python);
    if (major == 0) {
        lookup.problem = Problem::NoPython; // there, but it does not run
    } else if (major < kPythonMajor || (major == kPythonMajor && minor < kPythonMinor)) {
        lookup.problem = Problem::OldPython;
        lookup.pythonVersion = QStringLiteral("%1.%2").arg(major).arg(minor);
    } else {
        lookup.argv = {python, QStringLiteral("-I"), QStringLiteral("-c"), QString::fromLatin1(kShim), folder, QString::fromLatin1(kBundledModule)};
    }
    return lookup;
}

} // namespace

QString bundledCompanionFolder() {
    const QString app = QCoreApplication::applicationDirPath();
    for (const QString &candidate : {app + QStringLiteral("/../share/fugue/photocraft"), app + QStringLiteral("/photocraft/src")})
        if (QFileInfo(candidate + QStringLiteral("/fugue_photocraft/__init__.py")).isFile())
            return QDir::cleanPath(candidate);
    return {};
}

Lookup findCompanion(const QString &environment, const QString &setting, const QStringList &searchPaths, const QString &bundledFolder) {
    if (!environment.trimmed().isEmpty())
        return lookupOf(Source::Environment, environment.trimmed(), searchPaths);
    if (!setting.trimmed().isEmpty())
        return lookupOf(Source::Setting, setting.trimmed(), searchPaths);
    Lookup onPath = lookupOf(Source::Path, QString::fromLatin1(kDefaultProgram), searchPaths);
    if (onPath.found() || bundledFolder.isEmpty())
        return onPath;
    return bundledLookup(bundledFolder, searchPaths);
}

QProcessEnvironment companionEnvironment(const QProcessEnvironment &current, const QString &fugueBin) {
    const QString root = current.value(QStringLiteral("FUGUE_HOME"));
    QProcessEnvironment environment = baseEnvironment(current);
    environment.insert(QStringLiteral("FUGUE_BIN"), fugueBin);
    if (!root.isEmpty())
        environment.insert(QStringLiteral("FUGUE_HOME"), root);
    return environment;
}

} // namespace fugue::photocraft
