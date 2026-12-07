#include "apps/launcher_entries.h"

#include <algorithm>

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSaveFile>

#include "engine/fugue_home.h"
#include "engine/project.h"

namespace fugue {

namespace {

QString safe(const QString &text) {
    QString out = text;
    out.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9._-]+")), QStringLiteral("-"));
    out.remove(QRegularExpression(QStringLiteral("^[-.]+|-+$")));
    return out.isEmpty() ? QStringLiteral("app") : out;
}

QString keyOf(const QString &ref) {
    if (!ref.contains(QLatin1Char('/')))
        return safe(ref);
    const QString hash = QString::fromLatin1(QCryptographicHash::hash(ref.toUtf8(), QCryptographicHash::Sha1).toHex().left(8));
    return safe(QFileInfo(ref).completeBaseName()) + QLatin1Char('-') + hash;
}

// A project's part of an entry's name: a short hash of its root (the real path, so a link to it is the same project).
QString projectKey(const QString &root) {
    const QString canonical = QFileInfo(root).canonicalFilePath();
    const QString path = canonical.isEmpty() ? QDir::cleanPath(root) : canonical;
    return QStringLiteral("p") + QString::fromLatin1(QCryptographicHash::hash(path.toUtf8(), QCryptographicHash::Sha1).toHex().left(8));
}

// A value of the entry: one line, with the spec's escapes for a string (a backslash doubled, a line break as \n or \r, a tab as \t).
QString value(QString text) {
    return text.replace(QLatin1Char('\\'), QStringLiteral("\\\\"))
        .replace(QLatin1Char('\n'), QStringLiteral("\\n"))
        .replace(QLatin1Char('\r'), QStringLiteral("\\r"))
        .replace(QLatin1Char('\t'), QStringLiteral("\\t"));
}

// The words of an Exec value as add() wrote it: value()'s escapes undone, then execLine()'s quoting and `%%`.
QStringList execWords(const QString &exec) {
    QString text;
    for (qsizetype i = 0; i < exec.size(); ++i) {
        if (exec[i] != QLatin1Char('\\') || i + 1 == exec.size()) {
            text += exec[i];
            continue;
        }
        const QChar next = exec[++i];
        const qsizetype escape = QStringLiteral("nrst").indexOf(next); // the spec's \n \r \s \t
        text += escape < 0 ? next : QStringLiteral("\n\r \t").at(escape);
    }
    QStringList words;
    QString word;
    bool inWord = false, quoted = false;
    for (qsizetype i = 0; i < text.size(); ++i) {
        const QChar c = text[i];
        if (quoted && c == QLatin1Char('\\') && i + 1 < text.size()) {
            word += text[++i];
        } else if (c == QLatin1Char('"')) {
            quoted = !quoted;
            inWord = true;
        } else if (!quoted && c == QLatin1Char(' ')) {
            if (inWord)
                words << word.replace(QStringLiteral("%%"), QStringLiteral("%"));
            word.clear();
            inWord = false;
        } else {
            word += c;
            inWord = true;
        }
    }
    if (inWord)
        words << word.replace(QStringLiteral("%%"), QStringLiteral("%"));
    return words;
}

// A root that is a project (has project.json); the Default (empty) and a bare root are not.
bool isProject(const QString &root) { return !root.isEmpty() && QFileInfo::exists(projectManifestPath(root)); }

QString entryFile(const QString &dataHome, const QString &name) { return dataHome + QStringLiteral("/applications/") + name + QStringLiteral(".desktop"); }

QString iconFile(const QString &dataHome, const QString &name, const QString &suffix) {
    return dataHome + QStringLiteral("/fugue/app-icons/") + name + QLatin1Char('.') + suffix;
}

// Removes the entry named `name` (a desktopName()) and its picture; none is not a problem. Returns why not, or empty.
QString removeNamed(const QString &dataHome, const QString &name) {
    QString problem;
    const QString path = entryFile(dataHome, name);
    if (QFileInfo::exists(path) && !QFile::remove(path))
        problem = QStringLiteral("Could not remove %1.").arg(path);
    for (const QString &suffix : {QStringLiteral("png"), QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("webp")})
        if (const QString icon = iconFile(dataHome, name, suffix); QFileInfo::exists(icon))
            QFile::remove(icon);
    return problem;
}

QString writeEntry(const QString &path, const QString &text) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(text.toUtf8()) < 0 || !file.commit())
        return QStringLiteral("Could not write %1: %2").arg(path, file.errorString());
    return {};
}

} // namespace

LauncherEntries::LauncherEntries(QString dataHome, QString program, std::optional<QString> root)
    : m_program(std::move(program)), m_root(root ? *root : fugueHome()) {
    // The desktop's menu reads the ordinary session's folder, never a project's. A root that is not a project (a scratch --home) keeps
    // its entries in its own data folder (where setFugueHome points XDG_DATA_HOME), out of the person's menu.
    m_dataHome = !dataHome.isEmpty()                   ? std::move(dataHome)
                 : !m_root.isEmpty() && !isProject(m_root) ? m_root + QStringLiteral("/data")
                                                           : userDataHome();
    if (m_program.isEmpty()) {
        const QString appImage = QProcessEnvironment::systemEnvironment().value(QStringLiteral("APPIMAGE"));
        m_program = appImage.isEmpty() ? QStringLiteral("fugue") : appImage;
    }
}

QString LauncherEntries::desktopName(const QString &ref, const QString &root) {
    return QStringLiteral("fugue-app-") + (root.isEmpty() ? QString() : projectKey(root) + QLatin1Char('-')) + keyOf(ref);
}

QString LauncherEntries::entryPath(const QString &ref) const {
    return entryFile(m_dataHome, desktopName(ref, m_root));
}

QString LauncherEntries::iconPath(const QString &ref, const QString &suffix) const {
    return iconFile(m_dataHome, desktopName(ref, m_root), suffix);
}

bool LauncherEntries::has(const QString &ref) const { return QFileInfo::exists(entryPath(ref)); }

QString LauncherEntries::execLine(const QString &program, const QString &ref, const QString &root) {
    const auto quote = [](QString arg) {
        arg.replace(QLatin1Char('%'), QStringLiteral("%%"));
        static const QRegularExpression special(QStringLiteral("[\\s\"'\\\\<>~|&;$*?#()`]"));
        if (arg.isEmpty() || arg.contains(special)) {
            QString escaped;
            for (const QChar c : std::as_const(arg)) {
                if (c == QLatin1Char('"') || c == QLatin1Char('`') || c == QLatin1Char('$') || c == QLatin1Char('\\'))
                    escaped += QLatin1Char('\\');
                escaped += c;
            }
            arg = QLatin1Char('"') + escaped + QLatin1Char('"');
        }
        return arg;
    };
    // The session the entry was made in, named: with none, Fugue would open the project it last ran in. `--project` takes a
    // project (a root with project.json), `--home` any other root.
    const QString session = root.isEmpty()                                     ? QStringLiteral("--project default")
                            : isProject(root)                         ? QStringLiteral("--project ") + quote(root)
                                                                             : QStringLiteral("--home ") + quote(root);
    return quote(program) + QLatin1Char(' ') + session + QStringLiteral(" --app ") + quote(ref);
}

QString LauncherEntries::add(const LauncherApp &app) const {
    if (app.ref.isEmpty())
        return QStringLiteral("This app has no name to start it by.");
    remove(app.ref); // the picture may change its file type
    QString icon = QStringLiteral("fugue");
    const QFileInfo picture(app.icon);
    if (!app.icon.isEmpty() && picture.isFile()) {
        const QString target = iconPath(app.ref, picture.suffix().toLower());
        QDir().mkpath(QFileInfo(target).absolutePath());
        if (QFile::copy(app.icon, target))
            icon = target;
    }
    const QString name = desktopName(app.ref, m_root);
    QString title = app.name.isEmpty() ? app.ref : app.name;
    if (isProject(m_root))
        title += QStringLiteral(" (") + inspectProject(m_root).name() + QLatin1Char(')'); // apart from the Default's entry of the same app
    QString text = QStringLiteral("[Desktop Entry]\nType=Application\nName=") + value(title) + QLatin1Char('\n');
    if (!app.comment.isEmpty())
        text += QStringLiteral("Comment=") + value(app.comment) + QLatin1Char('\n');
    text += QStringLiteral("Exec=") + value(execLine(m_program, app.ref, m_root)) + QLatin1Char('\n');
    text += QStringLiteral("Icon=") + value(icon) + QLatin1Char('\n');
    text += QStringLiteral("Terminal=false\nCategories=Graphics;\nStartupWMClass=") + name + QStringLiteral("\nX-Fugue-App=true\n");
    return writeEntry(entryPath(app.ref), text);
}

QString LauncherEntries::remove(const QString &ref) const { return removeNamed(m_dataHome, desktopName(ref, m_root)); }

void LauncherEntries::tidy(QString dataHome) {
    if (dataHome.isEmpty())
        dataHome = userDataHome();
    const QDir folder(dataHome + QStringLiteral("/applications"));
    static const QRegularExpression projectPart(QStringLiteral("^fugue-app-p[0-9a-f]{8}-"));
    for (const QString &file : folder.entryList({QStringLiteral("fugue-app-*.desktop")}, QDir::Files)) {
        QFile in(folder.filePath(file));
        if (!in.open(QIODevice::ReadOnly))
            continue;
        QStringList lines = QString::fromUtf8(in.readAll()).split(QLatin1Char('\n'));
        in.close();
        const auto exec = std::find_if(lines.begin(), lines.end(), [](const QString &line) { return line.startsWith(QStringLiteral("Exec=")); });
        if (!lines.contains(QStringLiteral("X-Fugue-App=true")) || exec == lines.end())
            continue; // not Fugue's
        const QStringList words = execWords(exec->mid(5));
        const auto after = [&words](const QString &option) -> std::optional<QString> {
            const qsizetype at = words.indexOf(option);
            return at >= 0 && at + 1 < words.size() ? std::optional<QString>(words.at(at + 1)) : std::nullopt;
        };
        const std::optional<QString> ref = after(QStringLiteral("--app"));
        // A bare root's entry belongs in that root. A project's is never removed here: a root that is gone may be a drive not
        // mounted, and stat-ing roots at the start could hang the window on such a mount.
        if (after(QStringLiteral("--home"))) {
            removeNamed(dataHome, file.chopped(int(sizeof(".desktop") - 1)));
        } else if (!after(QStringLiteral("--project")) && ref && !file.contains(projectPart)) {
            // Made before an entry named its session, and not a project's (no `p<hash>-` in its name): the Default's, which now says so.
            *exec = QStringLiteral("Exec=") + value(execLine(words.first(), *ref, {}));
            writeEntry(folder.filePath(file), lines.join(QLatin1Char('\n')));
        }
    }
}

} // namespace fugue
