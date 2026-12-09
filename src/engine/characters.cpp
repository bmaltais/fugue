#include "engine/characters.h"

#include <QDir>
#include <QFileInfo>

#include <algorithm>

#include "engine/paths.h"

namespace fugue {

namespace {
constexpr qsizetype kMostName = 64;
}

Result<QString> characterName(const QString &typed, const QString &input) {
    const QString name = typed.trimmed();
    const auto refuse = [&](const QString &why) {
        return makeInputError(QStringLiteral("node_failed"), input, QStringLiteral("\"%1\" cannot be a character's name: %2.").arg(name, why),
                              QStringLiteral("Use letters, digits, spaces, - _ and . (not first), up to %1 characters.").arg(kMostName));
    };
    if (name.isEmpty())
        return refuse(QStringLiteral("it is empty"));
    if (name.size() > kMostName)
        return refuse(QStringLiteral("it is longer than %1 characters").arg(kMostName));
    if (name.contains(QLatin1Char('/')) || name.contains(QLatin1Char('\\')))
        return refuse(QStringLiteral("a name is not a path, and holds no / or \\"));
    if (name.contains(QStringLiteral("..")))
        return refuse(QStringLiteral("it holds .."));
    if (name.startsWith(QLatin1Char('.')))
        return refuse(QStringLiteral("it starts with a dot"));
    for (const QChar c : name)
        if (!c.isLetterOrNumber() && !QStringLiteral(" -_.").contains(c))
            return refuse(QStringLiteral("%1 is not allowed").arg(c));
    return name;
}

QString charactersDir() { return documentsDir() + QStringLiteral("/characters"); }

QString characterFolder(const QString &name) { return charactersDir() + QLatin1Char('/') + name; }

QStringList characterNames() {
    QStringList names;
    for (const QFileInfo &entry : QDir(charactersDir()).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks))
        if (const Result<QString> valid = characterName(entry.fileName());
            valid && valid.value() == entry.fileName() && QFileInfo(entry.filePath() + QLatin1Char('/') + QLatin1String(kCharacterSplat)).isFile())
            names << entry.fileName();
    std::sort(names.begin(), names.end(), [](const QString &a, const QString &b) { return a.compare(b, Qt::CaseInsensitive) < 0; });
    return names;
}

} // namespace fugue
