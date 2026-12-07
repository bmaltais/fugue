// The person's own programs, started from a window in a project (engine/project.h userEnvironment()): they get the ordinary session's
// folders, not the project's redirected ones. The companion's environment, Canvas > Edit in's menu entries and its editor, the app
// launcher's entries and every page, file or folder opened (open_outside.h). Seams: the pure functions, and stand-ins for gio and
// xdg-open on PATH that write down the environment they were started in.

#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QUrl>
#include <QtTest>

#include "apps/launcher_entries.h"
#include "canvas/external_editors.h"
#include "open_outside.h"
#include "photocraft/photocraft_companion.h"

using namespace fugue;

namespace {

// This process inside a project, as setFugueHome leaves it: the XDG folders in the root, the ordinary ones saved. Put back on destruction.
class InProject {
public:
    InProject() {
        for (const char *name : {"FUGUE_HOME", "XDG_DATA_HOME", "XDG_CONFIG_HOME", "FUGUE_BASE_XDG_DATA_HOME", "FUGUE_BASE_XDG_CONFIG_HOME", "PATH",
                                 "STAND_IN_OUT", "SET_DATA", "SHOWN_BY"})
            m_saved.append({name, qEnvironmentVariableIsSet(name), qgetenv(name)});
        QDir().mkpath(base("data"));
        qputenv("FUGUE_HOME", root().toUtf8());
        qputenv("XDG_DATA_HOME", (root() + "/data").toUtf8());
        qputenv("XDG_CONFIG_HOME", (root() + "/config").toUtf8());
        qputenv("FUGUE_BASE_XDG_DATA_HOME", base("data").toUtf8());
        qputenv("FUGUE_BASE_XDG_CONFIG_HOME", base("config").toUtf8());
    }
    ~InProject() {
        for (const Saved &s : m_saved)
            s.set ? qputenv(s.name, s.value) : qunsetenv(s.name);
    }
    QString root() const { return m_dir.filePath("project"); }
    QString base(const QString &folder) const { return m_dir.filePath("home/" + folder); }
    QString out() const { return m_dir.filePath("said"); }
    // A program named `name` first on PATH that writes the folders it was started in, and its argument, to out().
    void standIn(const QString &name) const {
        script(name, "printf '%s\\n' \"$XDG_DATA_HOME\" \"$XDG_CONFIG_HOME\" \"${FUGUE_HOME-none}\" \"$*\" > \"$STAND_IN_OUT.tmp\"\n"
                     "mv \"$STAND_IN_OUT.tmp\" \"$STAND_IN_OUT\"\n");
    }
    // A program named `name` first on PATH that runs `body`.
    void script(const QString &name, const QByteArray &body) const {
        QDir().mkpath(m_dir.filePath("bin"));
        QFile file(m_dir.filePath("bin/" + name));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("#!/bin/sh\n" + body);
        file.close();
        file.setPermissions(file.permissions() | QFile::ExeUser);
        if (!qEnvironmentVariable("PATH").startsWith(m_dir.filePath("bin") + ":"))
            qputenv("PATH", (m_dir.filePath("bin") + ":" + qEnvironmentVariable("PATH")).toUtf8());
        qputenv("STAND_IN_OUT", out().toUtf8());
    }
    QStringList said() const {
        QFile file(out());
        return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()).split('\n', Qt::SkipEmptyParts) : QStringList();
    }

private:
    struct Saved {
        const char *name;
        bool set;
        QByteArray value;
    };
    QTemporaryDir m_dir;
    QList<Saved> m_saved;
};

} // namespace

class TestOutsidePrograms : public QObject {
    Q_OBJECT
private slots:
    void theCompanionGetsTheOrdinaryFoldersAndWorksInThisProject() {
        QProcessEnvironment current;
        current.insert("FUGUE_HOME", "/p/test3");
        current.insert("XDG_DATA_HOME", "/p/test3/data");
        current.insert("FUGUE_BASE_XDG_DATA_HOME", "/home/me/.local/share");
        current.insert("PATH", "/usr/bin");
        const QProcessEnvironment env = photocraft::companionEnvironment(current, "/opt/this/fugue");
        QCOMPARE(env.value("XDG_DATA_HOME"), QString("/home/me/.local/share")); // PhotoCraft's menu entry is found, its folders stay home
        QCOMPARE(env.value("FUGUE_HOME"), QString("/p/test3"));                 // the Fugue it runs works in the same project
        QCOMPARE(env.value("FUGUE_BIN"), QString("/opt/this/fugue"));
        QCOMPARE(env.value("PATH"), QString("/usr/bin"));
        QVERIFY(!env.contains("FUGUE_BASE_XDG_DATA_HOME"));
        // The Default session: nothing to restore, no root to name.
        QProcessEnvironment plain;
        plain.insert("XDG_DATA_HOME", "/home/me/.local/share");
        const QProcessEnvironment fromDefault = photocraft::companionEnvironment(plain, "/opt/this/fugue");
        QCOMPARE(fromDefault.value("XDG_DATA_HOME"), QString("/home/me/.local/share"));
        QVERIFY(!fromDefault.contains("FUGUE_HOME"));
    }

    void anEditorIsFoundInTheOrdinaryMenuAndStartedInTheOrdinaryEnvironment() {
        InProject project;
        QVERIFY(QDir().mkpath(project.base("data/applications")));
        QFile entry(project.base("data/applications/ai.storyteller.photocraft.desktop"));
        QVERIFY(entry.open(QIODevice::WriteOnly));
        entry.write("[Desktop Entry]\nType=Application\nName=PhotoCraft\nExec=photocraft %F\nMimeType=image/vnd.adobe.photoshop;\n");
        entry.close();
        QCOMPARE(xdgDataDirs().value(0), project.base("data"));
        const std::vector<ExternalEditor> editors = editorsFor(psdMimeTypes(), xdgDataDirs());
        QVERIFY(!editors.empty());
        QCOMPARE(editors.front().desktopFile, QFileInfo(entry).absoluteFilePath());

        project.standIn("gio");
        QString failed;
        QCOMPARE(launchWithGio(editors.front(), "/p/picture.psd", [&](const QString &why) { failed = why; }), QString());
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(project.out()), 5000);
        const QStringList said = project.said();
        QCOMPARE(said.value(0), project.base("data"));
        QCOMPARE(said.value(1), project.base("config"));
        QCOMPARE(said.value(2), QString("none"));
        QVERIFY(failed.isEmpty());
    }

    void appLauncherEntriesGoToTheOrdinaryMenu() {
        InProject project;
        QVERIFY(QDir().mkpath(project.root()));
        QVERIFY(QFile(project.root() + "/project.json").open(QIODevice::WriteOnly)); // a bare root keeps its own (test_launcher_entries)
        LauncherEntries entries({}, "fugue");
        QVERIFY(entries.add({"flux-schnell", "Flux", {}, {}}).isEmpty());
        const QString name = LauncherEntries::desktopName("flux-schnell", project.root()); // this project's entry, not the Default's
        QVERIFY(QFile::exists(project.base("data/applications/" + name + ".desktop")));
        QVERIFY(!QDir(project.root() + "/data/applications").exists());
    }

    void anAddressOpensInTheOrdinaryEnvironment() {
        InProject project;
        project.standIn("xdg-open");
        openOutsideInProjects();
        // From C++ and QML alike (Qt.openUrlExternally is QDesktopServices::openUrl).
        QVERIFY(QDesktopServices::openUrl(QUrl::fromLocalFile("/p/a folder")));
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(project.out()), 5000);
        QCOMPARE(project.said(), (QStringList{project.base("data"), project.base("config"), "none", "/p/a folder"}));
        QFile::remove(project.out());
        QVERIFY(QDesktopServices::openUrl(QUrl("https://example.org/a?b=c")));
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(project.out()), 5000);
        QCOMPARE(project.said().value(3), QString("https://example.org/a?b=c"));
        // A local address with more than a path goes whole: the part and the host are not dropped.
        for (const QString &address : {QString("file:///p/manual.html#install"), QString("file://server/share/a.png")}) {
            QFile::remove(project.out());
            QVERIFY(openOutside(QUrl(address)));
            QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(project.out()), 5000);
            QCOMPARE(project.said().value(3), address);
        }
        // A file no program is set to show (xdg-mime, asked in the ordinary environment, names none): nothing starts and C++ hears it.
        const QString picture = project.base("a.png");
        QVERIFY(QFile(picture).open(QIODevice::WriteOnly));
        project.script("xdg-mime", "[ \"$XDG_DATA_HOME\" = \"$SET_DATA\" ] && [ \"$2\" = default ] && [ -n \"$SHOWN_BY\" ] && echo \"$SHOWN_BY\"\nexit 0\n");
        qputenv("SET_DATA", project.base("data").toUtf8());
        QFile::remove(project.out());
        QVERIFY(!openOutside(QUrl::fromLocalFile(picture)));
        qputenv("SHOWN_BY", "viewer.desktop");
        QVERIFY(openOutside(QUrl::fromLocalFile(picture)));
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(project.out()), 5000);
        QCOMPARE(project.said().value(3), picture);
        // Nothing could be started: C++ hears it (Image > Open says so).
        QVERIFY(QFile::remove(QFileInfo(project.out()).dir().filePath("bin/xdg-open")));
        QVERIFY(!openOutside(QUrl::fromLocalFile("/p/a.png")));
    }
};

QTEST_MAIN(TestOutsidePrograms)
#include "test_outside_programs.moc"
