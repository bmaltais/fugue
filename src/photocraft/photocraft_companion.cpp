#include "photocraft/photocraft_companion.h"

#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>

#include "engine/paths.h"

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

} // namespace

Lookup findCompanion(const QString &environment, const QString &setting, const QStringList &searchPaths) {
    if (!environment.trimmed().isEmpty())
        return lookupOf(Source::Environment, environment.trimmed(), searchPaths);
    if (!setting.trimmed().isEmpty())
        return lookupOf(Source::Setting, setting.trimmed(), searchPaths);
    return lookupOf(Source::Path, QString::fromLatin1(kDefaultProgram), searchPaths);
}

} // namespace fugue::photocraft
