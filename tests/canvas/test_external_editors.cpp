// The editors Canvas > Edit in lists (#847, slice 8): the desktop entries that open a Photoshop file, read from the XDG data
// folders as the desktop reads them. Seam: canvas/external_editors.h with temp folders; nothing is started.

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

#include "canvas/external_editors.h"

using namespace fugue;

namespace {

void entry(const QString &dir, const QString &file, const QString &body) {
    QVERIFY(QDir().mkpath(QFileInfo(dir + "/applications/" + file).absolutePath()));
    QFile f(dir + "/applications/" + file);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("[Desktop Entry]\n" + body.toUtf8());
}

QString application(const QString &name, const QString &mime = "image/vnd.adobe.photoshop;image/png;", const QString &more = {}) {
    return "Type=Application\nName=" + name + "\nExec=" + name.toLower() + " %F\nIcon=" + name.toLower() + "\nMimeType=" + mime + "\n" + more;
}

QStringList names(const std::vector<ExternalEditor> &editors) {
    QStringList out;
    for (const ExternalEditor &e : editors)
        out << e.name;
    return out;
}

} // namespace

class TestExternalEditors : public QObject {
    Q_OBJECT
private slots:
    void anEntryThatOpensAPhotoshopFileIsListedPhotoCraftFirstThenByName() {
        QTemporaryDir dir;
        entry(dir.path(), "org.kde.krita.desktop", application("Krita"));
        entry(dir.path(), "gimp.desktop", application("GIMP", "image/x-psd;"));
        entry(dir.path(), "ai.storyteller.photocraft.desktop", application("PhotoCraft"));
        entry(dir.path(), "viewer.desktop", application("Zed Viewer"));
        entry(dir.path(), "text.desktop", application("Notes", "text/plain;"));
        const std::vector<ExternalEditor> found = editorsFor(psdMimeTypes(), {dir.path()});
        QCOMPARE(names(found), (QStringList{"PhotoCraft", "GIMP", "Krita", "Zed Viewer"}));
        QCOMPARE(found[0].id, QString("ai.storyteller.photocraft"));
        QCOMPARE(found[0].desktopFile, QDir(dir.path()).absoluteFilePath("applications/ai.storyteller.photocraft.desktop"));
        QCOMPARE(found[0].icon, QString("photocraft"));
    }

    void nothingInstalledIsAnEmptyList() {
        QTemporaryDir dir;
        QVERIFY(editorsFor(psdMimeTypes(), {dir.path()}).empty());
        QVERIFY(editorsFor(psdMimeTypes(), {dir.path() + "/missing"}).empty());
        QVERIFY(editorsFor(psdMimeTypes(), {}).empty());
    }

    void anEarlierFolderHidesTheSameIdInALaterOne() {
        QTemporaryDir home, system;
        entry(system.path(), "krita.desktop", application("Krita (system)"));
        entry(home.path(), "krita.desktop", application("Krita (mine)"));
        entry(system.path(), "gimp.desktop", application("GIMP"));
        entry(home.path(), "gimp.desktop", application("GIMP", "image/png;", "")); // mine does not open it: the id is still taken
        const std::vector<ExternalEditor> found = editorsFor(psdMimeTypes(), {home.path(), system.path()});
        QCOMPARE(names(found), QStringList{"Krita (mine)"});
    }

    void hiddenNotApplicationsAndMissingProgramsAreLeftOut() {
        QTemporaryDir dir;
        entry(dir.path(), "hidden.desktop", application("Hidden", "image/vnd.adobe.photoshop;", "Hidden=true\n"));
        entry(dir.path(), "link.desktop", "Type=Link\nName=Link\nMimeType=image/vnd.adobe.photoshop;\n");
        entry(dir.path(), "gone.desktop", application("Gone", "image/vnd.adobe.photoshop;", "TryExec=/nonexistent/program\n"));
        entry(dir.path(), "here.desktop", application("Here", "image/vnd.adobe.photoshop;", "TryExec=sh\n"));
        QCOMPARE(names(editorsFor(psdMimeTypes(), {dir.path()})), QStringList{"Here"});
    }

    void fuguesOwnEntriesAreNotEditors() {
        QTemporaryDir dir;
        entry(dir.path(), "fugue.desktop", application("Fugue"));
        entry(dir.path(), "fugue-app-sketch.desktop", application("Sketch app"));
        entry(dir.path(), "krita.desktop", application("Krita"));
        QCOMPARE(names(editorsFor(psdMimeTypes(), {dir.path()})), QStringList{"Krita"});
    }

    void aSubfolderEntryIsNamedAsTheDesktopNamesIt() {
        QTemporaryDir dir;
        entry(dir.path(), "kde/krita.desktop", application("Krita"));
        const std::vector<ExternalEditor> found = editorsFor(psdMimeTypes(), {dir.path()});
        QCOMPARE(found.size(), size_t(1));
        QCOMPARE(found[0].id, QString("kde-krita"));
    }

    // A gio of the test's own first on the PATH: it says what the body says, and the launcher does what it should with that.
    static QString fakeGio(const QTemporaryDir &bin, const QString &body) {
        QFile f(bin.path() + "/gio");
        if (!f.open(QIODevice::WriteOnly))
            return {};
        f.write(("#!/bin/sh\n" + body + "\n").toUtf8());
        f.close();
        f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        return bin.path();
    }

    void aGioThatFailsIsToldLaterInWordsAndTheCallDoesNotWait() {
        QTemporaryDir bin;
        const QByteArray was = qgetenv("PATH");
        qputenv("PATH", fakeGio(bin, "/usr/bin/sleep 0.3; echo 'Failed to launch: no such application' >&2; exit 3").toUtf8());
        const ExternalEditor editor{"x", "PhotoCraft", "/nonexistent/x.desktop", ""};
        QStringList told;
        QElapsedTimer timer;
        timer.start();
        const QString now = launchWithGio(editor, "/tmp/a.psd", [&told](const QString &why) { told << why; });
        QVERIFY(timer.elapsed() < 250); // gio had not finished: the window was not held up
        QCOMPARE(now, QString());
        QTRY_COMPARE_WITH_TIMEOUT(told.size(), 1, 5000);
        QCOMPARE(told[0], QString("PhotoCraft could not be started: Failed to launch: no such application"));
        qputenv("PATH", was);
    }

    void aGioThatSucceedsSaysNothingAndOneThatCannotRunIsToldToo() {
        QTemporaryDir bin, marks;
        const QByteArray was = qgetenv("PATH");
        qputenv("PATH", fakeGio(bin, "echo \"$@\" > " + marks.path() + "/args").toUtf8());
        const ExternalEditor editor{"x", "PhotoCraft", "/usr/share/applications/x.desktop", ""};
        QStringList told;
        QCOMPARE(launchWithGio(editor, "/tmp/a.psd", [&told](const QString &why) { told << why; }), QString());
        QTRY_VERIFY(QFileInfo::exists(marks.path() + "/args"));
        QTest::qWait(100); // it exited with 0: nothing to tell
        QVERIFY(told.isEmpty());
        QFile args(marks.path() + "/args");
        QVERIFY(args.open(QIODevice::ReadOnly));
        QCOMPARE(args.readAll().trimmed(), QByteArray("launch /usr/share/applications/x.desktop /tmp/a.psd"));
        // no gio at all: said at once
        QTemporaryDir empty;
        qputenv("PATH", empty.path().toUtf8());
        QVERIFY(launchWithGio(editor, "/tmp/a.psd", [&told](const QString &why) { told << why; }).contains("gio"));
        qputenv("PATH", was);
    }

    void theDataFoldersFollowTheEnvironment() {
        qputenv("XDG_DATA_HOME", "/tmp/xdg-home-x");
        qputenv("XDG_DATA_DIRS", "/tmp/xdg-a:/tmp/xdg-b");
        QCOMPARE(xdgDataDirs(), (QStringList{"/tmp/xdg-home-x", "/tmp/xdg-a", "/tmp/xdg-b"}));
        qunsetenv("XDG_DATA_HOME");
        qunsetenv("XDG_DATA_DIRS");
        QCOMPARE(xdgDataDirs().last(), QString("/usr/share"));
        QCOMPARE(xdgDataDirs().first(), QDir::homePath() + "/.local/share");
    }
};

QTEST_GUILESS_MAIN(TestExternalEditors)
#include "test_external_editors.moc"
