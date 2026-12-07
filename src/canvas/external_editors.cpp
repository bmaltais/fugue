#include "canvas/external_editors.h"

#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QSet>
#include <QStandardPaths>

#include <algorithm>

#include "engine/project.h"

namespace fugue {

namespace {

constexpr auto photocraftId = "ai.storyteller.photocraft";

// The unlocalized keys of the [Desktop Entry] group.
QHash<QString, QString> readEntry(const QString &path) {
    QHash<QString, QString> keys;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return keys;
    bool inEntry = false;
    for (const QByteArray &raw : file.readAll().split('\n')) {
        const QString line = QString::fromUtf8(raw).trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#')))
            continue;
        if (line.startsWith(QLatin1Char('['))) {
            inEntry = line == QLatin1String("[Desktop Entry]");
            continue;
        }
        const qsizetype eq = line.indexOf(QLatin1Char('='));
        if (!inEntry || eq <= 0)
            continue;
        const QString key = line.left(eq).trimmed();
        if (key.contains(QLatin1Char('['))) // Name[de]: the plain Name is what is used
            continue;
        keys.insert(key, line.mid(eq + 1).trimmed());
    }
    return keys;
}

bool isFugue(const QString &id) { return id == QLatin1String("fugue") || id.startsWith(QLatin1String("fugue-app-")); }

} // namespace

QStringList psdMimeTypes() { return {QStringLiteral("image/vnd.adobe.photoshop"), QStringLiteral("image/x-psd")}; }

QStringList xdgDataDirs() {
    QStringList dirs{userDataHome()}; // the ordinary session's, not a project's: the person's own menu entries are there
    const QString more = qEnvironmentVariable("XDG_DATA_DIRS");
    dirs << (more.isEmpty() ? QStringList{QStringLiteral("/usr/local/share"), QStringLiteral("/usr/share")} : more.split(QLatin1Char(':'), Qt::SkipEmptyParts));
    return dirs;
}

std::vector<ExternalEditor> editorsFor(const QStringList &mimeTypes, const QStringList &dataDirs) {
    std::vector<ExternalEditor> found;
    QSet<QString> seen; // ids of the earlier folders: they hide the same id in a later one, even when that one is not an editor
    for (const QString &dir : dataDirs) {
        const QString root = QDir(dir + QStringLiteral("/applications")).absolutePath();
        if (!QDir(root).exists())
            continue;
        QDirIterator it(root, {QStringLiteral("*.desktop")}, QDir::Files, QDirIterator::Subdirectories);
        QStringList paths;
        while (it.hasNext())
            paths << it.next();
        paths.sort();
        for (const QString &path : paths) {
            // A file in a subfolder is `sub-name.desktop`, as the desktop names it.
            QString id = QDir(root).relativeFilePath(path);
            id.chop(8);
            id.replace(QLatin1Char('/'), QLatin1Char('-'));
            if (seen.contains(id))
                continue;
            seen.insert(id);
            if (isFugue(id))
                continue;
            const QHash<QString, QString> keys = readEntry(path);
            if (keys.value(QStringLiteral("Type")) != QLatin1String("Application") || keys.value(QStringLiteral("Hidden")) == QLatin1String("true"))
                continue;
            const QStringList types = keys.value(QStringLiteral("MimeType")).split(QLatin1Char(';'), Qt::SkipEmptyParts);
            const bool opens = std::any_of(mimeTypes.begin(), mimeTypes.end(), [&](const QString &type) { return types.contains(type); });
            if (!opens)
                continue;
            const QString tryExec = keys.value(QStringLiteral("TryExec"));
            if (!tryExec.isEmpty() && QStandardPaths::findExecutable(tryExec).isEmpty())
                continue;
            ExternalEditor editor;
            editor.id = id;
            editor.name = keys.value(QStringLiteral("Name"), id);
            editor.desktopFile = path;
            editor.icon = keys.value(QStringLiteral("Icon"));
            found.push_back(editor);
        }
    }
    std::sort(found.begin(), found.end(), [](const ExternalEditor &a, const ExternalEditor &b) {
        const bool pa = a.id == QLatin1String(photocraftId), pb = b.id == QLatin1String(photocraftId);
        if (pa != pb)
            return pa;
        const int byName = a.name.compare(b.name, Qt::CaseInsensitive);
        return byName != 0 ? byName < 0 : a.id < b.id;
    });
    return found;
}

QString launchWithGio(const ExternalEditor &editor, const QString &file, const EditorFailed &failed) {
    const QString gio = QStandardPaths::findExecutable(QStringLiteral("gio"));
    if (gio.isEmpty())
        return QObject::tr("Opening %1 needs the gio program (the glib tools), which is not installed.").arg(editor.name);
    // Owned by the application and deleted when it ends; gio returns as soon as the editor is started, so it lives a moment.
    auto *process = new QProcess(QCoreApplication::instance());
    process->setProcessEnvironment(userEnvironment()); // the editor is the person's: it keeps its settings outside the project
    const QString name = editor.name;
    const auto fail = [process, failed, name](const QString &said) {
        if (failed)
            failed(said.isEmpty() ? QObject::tr("%1 could not be started.").arg(name) : QObject::tr("%1 could not be started: %2").arg(name, said));
        process->deleteLater();
    };
    QObject::connect(process, &QProcess::errorOccurred, process, [process, fail](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            fail(process->errorString());
    });
    QObject::connect(process, &QProcess::finished, process, [process, fail](int code, QProcess::ExitStatus status) {
        if (status == QProcess::NormalExit && code == 0) {
            process->deleteLater();
            return;
        }
        const QString said = QString::fromLocal8Bit(process->readAllStandardError()).trimmed();
        fail(said.isEmpty() ? QObject::tr("gio stopped with the code %1").arg(code) : said);
    });
    process->start(gio, {QStringLiteral("launch"), editor.desktopFile, file});
    return {};
}

} // namespace fugue
