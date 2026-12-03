#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QQmlApplicationEngine>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QSet>
#include <QStyleHints>
#include "test_home_sweep.h"
#include <QTemporaryDir>
#include <QTimer>
#include <QCoreApplication>
#include <QtTest>
#include <cmath>

#include "canvas/canvas_model.h"
#include "commands/command_registry.h"
#include "menu/menus.h"
#include "qml_app.h"
#include "theme.h"
#include "workflow/workflows.h"
#include "translator.h"
#include "window_grab.h"

namespace {

bool write(const QString &path, const QByteArray &contents) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

int lines(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll().count('\n') : 0;
}

// The window's item with this objectName. What a Repeater, ListView or Loader
// makes isn't a QObject child of the window, so findChild never finds it; walk
// the items instead. Popups aren't items: find those with findChild.
QQuickItem *item(QQuickItem *from, const QString &name) {
    for (auto *child : from->childItems()) {
        if (child->objectName() == name)
            return child;
        if (auto *found = item(child, name))
            return found;
    }
    return nullptr;
}

// A hyprctl that answers with response.json beside it and counts its calls.
QString fakeHyprctl(const QString &directory) {
    const QString command = directory + "/hyprctl";
    write(command, "#!/bin/bash\necho >> '" + directory.toUtf8() + "/calls'\ncat '" + directory.toUtf8()
                       + "/response.json'\n");
    QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return command;
}

QJsonObject readCatalog(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
}

// The placeholders in a text, sorted: %1 to %99, and the count (%n, %Ln).
QStringList placeholders(const QString &text) {
    static const QRegularExpression placeholder("%L?(?:[1-9][0-9]?|n)");
    QStringList found;
    for (auto it = placeholder.globalMatch(text); it.hasNext();)
        found << it.next().captured();
    found.sort();
    return found;
}

// Every text the sources hand to qsTr() or tr(), and whether a call passes it
// a count. It walks the code a token at a time, so a string never hides a
// comment or the other way round, C++'s adjacent literals join, and QML's
// single quotes count. A text that isn't a literal can't be in a catalog.
QMap<QString, bool> translatables(const QString &folder, QStringList *problems) {
    QMap<QString, bool> found;
    // Every folder under src/ too: the canvas keeps its QML and C++ in src/canvas/.
    QDirIterator files(folder, {"*.qml", "*.js", "*.cpp", "*.h"}, QDir::Files, QDirIterator::Subdirectories);
    while (files.hasNext()) {
        const QFileInfo info(files.next());
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const QString code = QString::fromUtf8(file.readAll());
        qsizetype i = 0;
        auto literal = [&](QString *text) {
            const QChar quote = code[i++];
            for (; i < code.size() && code[i] != quote; ++i) {
                if (code[i] == '\\' && i + 1 < code.size()) {
                    const QChar escaped = code[++i];
                    const int digits = escaped == 'u' ? 4 : escaped == 'x' ? 2 : 0;
                    bool hex = false;
                    const ushort unit = code.mid(i + 1, digits).toUShort(&hex, 16);
                    if (digits && hex) {
                        *text += QChar(unit);
                        i += digits;
                    } else {
                        *text += escaped == 'n' ? QChar('\n') : escaped == 't' ? QChar('\t') : escaped;
                    }
                } else {
                    *text += code[i];
                }
            }
            ++i;
        };
        auto skipSpace = [&] {
            while (i < code.size() && code[i].isSpace())
                ++i;
        };
        while (i < code.size()) {
            const QChar c = code[i];
            if (code.mid(i, 2) == "//") {
                i = code.indexOf('\n', i);
                if (i < 0)
                    break;
            } else if (code.mid(i, 2) == "/*") {
                i = code.indexOf("*/", i + 2);
                if (i < 0)
                    break;
                i += 2;
            } else if (c == '"' || c == '\'') {
                QString skipped;
                literal(&skipped);
            } else if (c.isLetter() || c == '_') {
                const qsizetype start = i;
                while (i < code.size() && (code[i].isLetterOrNumber() || code[i] == '_'))
                    ++i;
                const QString word = code.mid(start, i - start);
                skipSpace();
                // qsTr("text") and tr("text"); QT_TRANSLATE_NOOP("Context", "text") and
                // translate("Context", "text"), which C++ uses for strings listed in tables
                // (command names, menu titles) and translated when shown.
                const bool withContext = word == "QT_TRANSLATE_NOOP" || word == "translate";
                if ((word != "qsTr" && word != "tr" && !withContext) || i >= code.size() || code[i] != '(')
                    continue;
                ++i;
                skipSpace();
                if (withContext) {
                    // translate() with a text that is not a literal looks up one listed elsewhere.
                    if (i >= code.size() || code[i] != '"')
                        continue;
                    QString context;
                    literal(&context);
                    skipSpace();
                    if (i >= code.size() || code[i] != ',')
                        continue;
                    ++i;
                    skipSpace();
                    if (i >= code.size() || code[i] != '"')
                        continue;
                }
                if (i >= code.size() || (code[i] != '"' && code[i] != '\'')) {
                    *problems << info.fileName() + ": not a literal: " + code.mid(start, 40);
                    continue;
                }
                QString text;
                do {
                    literal(&text);
                    skipSpace();
                } while (i < code.size() && code[i] == '"');
                // The arguments after the text, to the call's closing parenthesis.
                int depth = 0, commas = 0;
                while (i < code.size()) {
                    const QChar d = code[i];
                    if (d == '"' || d == '\'') {
                        QString skipped;
                        literal(&skipped);
                        continue;
                    }
                    if (d == '(' || d == '[' || d == '{')
                        ++depth;
                    else if ((d == ')' || d == ']' || d == '}') && depth-- == 0)
                        break;
                    else if (d == ',' && depth == 0)
                        ++commas;
                    ++i;
                }
                found[text] = found.value(text) || commas >= 2;
            } else {
                ++i;
            }
        }
    }
    return found;
}

} // namespace

class FugueTests : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    // No test may open the desktop's own file or colour picker (the xdg-desktop-portal's,
    // through the owner's platform theme): it would show on the owner's screen. Tests run on
    // the generic theme (tests/test_environment.cpp), so a FileDialog is Qt's own, an item
    // in the test's window.
    void noTestOpensANativeDialog() {
        QCOMPARE(qgetenv("QT_NO_XDG_DESKTOP_PORTAL"), QByteArray("1"));
        QVERIFY(qgetenv("DBUS_SESSION_BUS_ADDRESS").contains("nonexistent"));
        QQmlApplicationEngine engine;
        engine.loadData(R"(
            import QtQuick
            import QtQuick.Dialogs
            Window {
                width: 640; height: 480; visible: true
                FileDialog { id: files; objectName: "files" }
                ColorDialog { id: colors; objectName: "colors" }
            })");
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(QTest::qWaitForWindowExposed(window));
        // Qt's own dialog is a popup item made in the window when it opens.
        auto made = [&](const char *impl) {
            for (QObject *child : window->findChildren<QObject *>())
                if (QByteArray(child->metaObject()->className()).startsWith(impl))
                    return true;
            return false;
        };
        for (const auto &[name, impl] : {std::pair{"files", "QQuickFileDialogImpl"}, {"colors", "QQuickColorDialogImpl"}}) {
            QObject *dialog = window->findChild<QObject *>(name);
            QVERIFY(dialog);
            QVERIFY(QMetaObject::invokeMethod(dialog, "open"));
            QTRY_VERIFY2(made(impl), impl);
            QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
        }
    }

    // FilePicker (src/menu/FilePicker.qml) asks the desktop portal and opens Qt's own dialog, an item of the
    // window, when there is no portal or its call fails. The tests have no session bus, so Qt's is what they see.
    void filePickerFallsBackToQtsDialog() {
        QQmlApplicationEngine engine;
        engine.loadData(R"(
            import QtQuick
            import Fugue
            import "qrc:/menu"
            Window {
                width: 640; height: 480; visible: true
                FilePicker { objectName: "defaultPicker" }
                FilePicker { objectName: "offPicker"; usePortal: false }
                FilePicker { objectName: "brokenPortal"; usePortal: true; fileMode: PortalFileDialog.SaveFile }
                FilePicker { objectName: "folderPicker"; usePortal: false; fileMode: PortalFileDialog.Directory }
            })");
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(QTest::qWaitForWindowExposed(window));
        auto made = [&](const char *impl) {
            for (QObject *child : window->findChildren<QObject *>())
                if (QByteArray(child->metaObject()->className()).startsWith(impl))
                    return true;
            return false;
        };
        auto picker = [&](const char *name) {
            QObject *found = window->findChild<QObject *>(name);
            [&] { QVERIFY(found); }();
            return found;
        };
        // No bus, so no portal: the default is Qt's dialog.
        QObject *byDefault = picker("defaultPicker");
        QCOMPARE(byDefault->property("usePortal").toBool(), false);
        QVERIFY(QMetaObject::invokeMethod(byDefault, "open"));
        QCOMPARE(byDefault->property("route").toString(), QString("qt"));
        QTRY_VERIFY(made("QQuickFileDialogImpl"));
        QVERIFY(QMetaObject::invokeMethod(byDefault, "close"));

        QObject *off = picker("offPicker");
        QVERIFY(QMetaObject::invokeMethod(off, "open"));
        QCOMPARE(off->property("route").toString(), QString("qt"));
        QVERIFY(QMetaObject::invokeMethod(off, "close"));

        // The portal is asked for but its call cannot be made: the failure opens Qt's dialog, and says so.
        QObject *broken = picker("brokenPortal");
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression("FilePicker: the file chooser portal failed"));
        QVERIFY(QMetaObject::invokeMethod(broken, "open"));
        QCOMPARE(broken->property("route").toString(), QString("qt"));
        QVERIFY(QMetaObject::invokeMethod(broken, "close"));

        QObject *folders = picker("folderPicker");
        QVERIFY(QMetaObject::invokeMethod(folders, "open"));
        QTRY_VERIFY(made("QQuickFolderDialogImpl"));
        QVERIFY(QMetaObject::invokeMethod(folders, "close"));
    }

    // What a picker's call site reads, as the portal answers: selectedFile set, then accepted.
    void filePickerPassesTheAnswerOn() {
        QQmlApplicationEngine engine;
        engine.loadData(R"(
            import QtQuick
            import Fugue
            import "qrc:/menu"
            Window {
                width: 200; height: 200; visible: true
                property url got
                property int accepts: 0
                FilePicker { objectName: "picker"; usePortal: false; onAccepted: { accepts++; got = selectedFile } }
            })");
        QVERIFY(!engine.rootObjects().isEmpty());
        QObject *window = engine.rootObjects().first();
        QObject *picker = window->findChild<QObject *>("picker");
        QVERIFY(picker);
        const QUrl f = QUrl::fromLocalFile("/tmp/x.fugue");
        QVERIFY(QMetaObject::invokeMethod(picker, "take", Q_ARG(QVariant, f), Q_ARG(QVariant, QVariantList{f}), Q_ARG(QVariant, f)));
        QCOMPARE(window->property("accepts").toInt(), 1);
        QCOMPARE(window->property("got").toUrl(), QUrl::fromLocalFile("/tmp/x.fugue"));
    }

    // With no Omarchy theme the palette follows the system's color scheme: dark only when the system says dark (the AppImage
    // catalog's review of test13: a window with no desktop, scheme Unknown, must not start dark). The offscreen platform cannot
    // be told a scheme, so these tests tell the Theme (setSystemScheme), and one fires the signal Theme listens to.
    void themeFallsBackToDarkWhenTheSystemIsDark() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        theme.setSystemScheme(Qt::ColorScheme::Dark);
        QCOMPARE(theme.accent(), QColor("#FFD60A"));
        QCOMPARE(theme.accentForeground(), QColor("black"));
        QCOMPARE(theme.background(), QColor("#0e0e10"));
        QVERIFY(!theme.light());
        QVERIFY(!theme.look()->property("light").toBool());
        QCOMPARE(theme.radius(), 0);
    }

    void themeFallsBackToLightWhenTheSystemIsLightOrSaysNothing_data() {
        QTest::addColumn<int>("scheme");
        QTest::newRow("light") << int(Qt::ColorScheme::Light);
        QTest::newRow("unknown") << int(Qt::ColorScheme::Unknown);
    }

    void themeFallsBackToLightWhenTheSystemIsLightOrSaysNothing() {
        QFETCH(int, scheme);
        QTemporaryDir dir;
        Theme theme(dir.path());
        theme.setSystemScheme(Qt::ColorScheme::Dark); // not the platform's value
        theme.setSystemScheme(Qt::ColorScheme(scheme));
        QVERIFY(theme.light());
        QVERIFY(theme.look()->property("light").toBool());
        QCOMPARE(theme.background(), QColor("#eff1f5"));
        QCOMPARE(theme.foreground(), QColor("#4c4f69"));
        QCOMPARE(theme.accent(), QColor("#1e66f5"));
        QCOMPARE(theme.accentForeground(), QColor("white"));
        QCOMPARE(theme.colors().value("red").value<QColor>(), QColor("#d20f39"));
        QCOMPARE(theme.radius(), 0);
    }

    void themeFallbackSwitchesLiveWithTheSystemScheme() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        theme.setSystemScheme(Qt::ColorScheme::Light);
        QVERIFY(theme.light());
        QSignalSpy changed(&theme, &Theme::changed);
        // The platform's own signal, as a desktop's change of scheme sends it.
        QVERIFY(QMetaObject::invokeMethod(QGuiApplication::styleHints(), "colorSchemeChanged", Qt::DirectConnection,
                                          Q_ARG(Qt::ColorScheme, Qt::ColorScheme::Dark)));
        QCOMPARE(changed.count(), 1);
        QVERIFY(!theme.light());
        QCOMPARE(theme.background(), QColor("#0e0e10"));
        QVERIFY(!theme.look()->property("light").toBool());
        theme.setSystemScheme(Qt::ColorScheme::Light);
        QCOMPARE(changed.count(), 2);
        QVERIFY(theme.light());
        QCOMPARE(theme.background(), QColor("#eff1f5"));
        // The same scheme again changes nothing.
        theme.setSystemScheme(Qt::ColorScheme::Light);
        QCOMPARE(changed.count(), 2);
    }

    void anOmarchyThemeIgnoresTheSystemScheme() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "mode = \"dark\"\n"
                                                         "accent = \"#112233\"\n"
                                                         "background = \"#101010\"\n"
                                                         "foreground = \"#f0f0f0\"\n"));
        Theme theme(dir.path());
        theme.setSystemScheme(Qt::ColorScheme::Light);
        QVERIFY(!theme.light());
        QCOMPARE(theme.background(), QColor("#101010"));
        QSignalSpy changed(&theme, &Theme::changed);
        theme.setSystemScheme(Qt::ColorScheme::Dark);
        theme.setSystemScheme(Qt::ColorScheme::Light);
        QVERIFY(!theme.light());
        QCOMPARE(theme.background(), QColor("#101010"));
        QCOMPARE(theme.accent(), QColor("#112233"));
        QCOMPARE(changed.count(), 0);
        // A light Omarchy theme stays light while the system is dark.
        QVERIFY(write(dir.path() + "/theme/colors.toml", "mode = \"light\"\nbackground = \"#fafafa\"\n"));
        theme.setSystemScheme(Qt::ColorScheme::Dark);
        QTRY_VERIFY(theme.light());
        QCOMPARE(theme.background(), QColor("#fafafa"));
    }

    void themeFollowsAnOmarchyThemeThatAppearsAndGoesWhileTheSchemeStays() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        theme.setSystemScheme(Qt::ColorScheme::Dark);
        QVERIFY(!theme.light());
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "mode = \"light\"\nbackground = \"#fafafa\"\nforeground = \"#202020\"\n"));
        QTRY_VERIFY(theme.light());
        QCOMPARE(theme.background(), QColor("#fafafa"));
        QVERIFY(QFile::remove(dir.path() + "/theme/colors.toml"));
        QTRY_VERIFY(!theme.light());
        QCOMPARE(theme.background(), QColor("#0e0e10"));
    }

    void themeReadsThePalette() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "mode = \"light\"\n"
                                                         "theme_type = \"dark\"\n"
                                                         "accent = \"#112233\"\n"
                                                         "bg = #fafafa # paper\n"
                                                         "foreground = '#202020'\n"
                                                         "color1 = \"#aa0000\"\n"));

        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#112233"));
        QCOMPARE(theme.accentForeground(), QColor("white"));
        QCOMPARE(theme.background(), QColor("#fafafa"));
        QCOMPARE(theme.foreground(), QColor("#202020"));
        QCOMPARE(theme.colors().value("red").value<QColor>(), QColor("#aa0000"));
        QVERIFY(theme.light());
    }

    void themeAsksHyprlandAgainOnlyWhenItReloads() {
        // The fake Hyprland lives outside the theme directory, whose changes
        // the Theme also follows.
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));

        // Once on start, and once more when the event socket connects.
        Theme theme(dir.path(), nullptr, command, events.fullServerName());
        QTRY_VERIFY(events.hasPendingConnections());
        QLocalSocket *hyprland = events.nextPendingConnection();
        QTRY_COMPARE(lines(hypr.filePath("calls")), 2);
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":10}"));
        QTest::qWait(300);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        // Events arrive in pieces; only a whole configreloaded line counts.
        hyprland->write("activewindow>>kitty,~\nconfigrel");
        hyprland->flush();
        QTest::qWait(100);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        hyprland->write("oaded>>\n");
        QTRY_COMPARE(theme.radius(), 10);
        QCOMPARE(lines(hypr.filePath("calls")), 3);
    }

    void themeReachesHyprlandOnceItListens() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        Theme theme(dir.path(), nullptr, command, hypr.filePath("events.sock"));
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":8}"));
        // The socket appearing in its folder brings the connection, not the next retry (1 s,
        // 2 s, 4 s and on), which a busy machine could push past any wait here.
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));
        QTRY_VERIFY(events.hasPendingConnections());
        QTRY_COMPARE(theme.radius(), 8);
    }

    // hyprctl answering slowly, as on a busy machine (a test run under ctest -j8), still
    // sets the corners: the query is only given up when it hangs.
    void themeWaitsForASlowHyprctl() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(command, "#!/bin/bash\nsleep 1\ncat '" + hypr.path().toUtf8() + "/response.json'\n"));
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":6}"));
        Theme theme(dir.path(), nullptr, command);
        QTRY_COMPARE(theme.radius(), 6);
    }

    void themeFollowsTheDesktopTextSize() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.textSize(), 12);
        // The user's shell.toml wins over the theme's own.
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/shell.toml", "[font]\nbase-size = 14\n"));
        QTRY_COMPARE(theme.textSize(), 14);
        QVERIFY(write(dir.path() + "/shell.toml", "[bar]\nbase-size = 3\n[font]\nfamily = \"x\"\nbase-size = 18 # big\n"));
        QTRY_COMPARE(theme.textSize(), 18);
        QVERIFY(write(dir.path() + "/shell.toml", "[font]\nbase-size = 400\n"));
        QTRY_COMPARE(theme.textSize(), 14);
    }

    // The folders above the theme's change all the time (the temporary folder of a busy machine, ~/.config): a reload
    // waiting for quiet there never came (2026-11-27, the flake of themeFollowsTheDesktopTextSize under a full suite).
    void themeReloadsWhileItsParentFolderKeepsChanging() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        const QString noise = QFileInfo(dir.path()).absolutePath() + "/fugue-noise-" + QString::number(QCoreApplication::applicationPid());
        QTimer churn;
        bool present = false;
        QObject::connect(&churn, &QTimer::timeout, &churn, [&] {
            if (present)
                QFile::remove(noise);
            else
                write(noise, "x");
            present = !present;
        });
        churn.start(10);
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/shell.toml", "[font]\nbase-size = 14\n"));
        QTRY_COMPARE(theme.textSize(), 14);
        churn.stop();
        QFile::remove(noise);
    }

    // The homes a killed test left in /tmp are removed by the next test to start (tests/test_home_sweep.h).
    void sweepRemovesTheHomesOfDeadOwnersOnly() {
        QTemporaryDir root;
        const std::string base = root.path().toStdString();
        const std::string prefix = "fugue-test-home-";
        auto makeHome = [&](const QString &name, const QByteArray &owner) {
            const QString home = root.filePath(QString::fromStdString(prefix) + name);
            [&] { QVERIFY(QDir().mkpath(home + "/.config/x")); }();
            if (!owner.isEmpty())
                write(home + "/.owner", owner);
            write(home + "/.config/x/file", "x");
            return home;
        };
        const QString live = makeHome("live", QByteArray::fromStdString(test_home_sweep::ownerRecord()));
        const QString dead = makeHome("dead", "999999999 5\n");
        // This process's pid with another start time: the pid was reused.
        const QString reused = makeHome("reused", QByteArray::number(qint64(::getpid())) + " 1\n");
        const QString unowned = makeHome("unowned", "");
        const QString garbage = makeHome("garbage", "not a record");
        const QString other = root.filePath("other-folder");
        QVERIFY(QDir().mkpath(other));
        // A link to a folder that must survive: the sweep never follows it.
        QTemporaryDir outside;
        QVERIFY(write(outside.filePath("keep"), "x"));
        QVERIFY(QFile::link(outside.path(), root.filePath(QString::fromStdString(prefix) + "link")));

        test_home_sweep::sweep(base);
        QVERIFY(QFileInfo::exists(live));
        QVERIFY(!QFileInfo::exists(dead));
        QVERIFY(!QFileInfo::exists(reused));
        QVERIFY(QFileInfo::exists(unowned)); // no record: left alone while young
        QVERIFY(QFileInfo::exists(garbage));
        QVERIFY(QFileInfo::exists(other));
        QVERIFY(QFileInfo::exists(outside.filePath("keep")));
        QVERIFY(QFileInfo(root.filePath(QString::fromStdString(prefix) + "link")).isSymLink());

        // With no record and older than a day, it goes.
        test_home_sweep::sweep(base, prefix, std::time(nullptr) + 2 * 24 * 60 * 60);
        QVERIFY(!QFileInfo::exists(unowned));
        QVERIFY(!QFileInfo::exists(garbage));
        QVERIFY(QFileInfo::exists(live)); // alive still wins over age
        QVERIFY(QFileInfo::exists(outside.filePath("keep")));
        // claim() writes the record the sweep reads back as alive.
        QVERIFY(QDir().mkpath(root.filePath("claimed")));
        test_home_sweep::claim(root.filePath("claimed").toStdString());
        QVERIFY(test_home_sweep::ownerOf(root.filePath("claimed").toStdString()) == test_home_sweep::Owner::Alive);
    }

    void themeHasSemanticTokens() {
        QTemporaryDir dir;
        Theme dark(dir.path());
        dark.setSystemScheme(Qt::ColorScheme::Dark);
        QCOMPARE(dark.portColor("some-declared-type"), dark.portColor("declared"));
        for (const QString &type : QStringList{"text", "number", "boolean", "image", "video", "audio", "declared"})
            QVERIFY2(dark.portColor(type).isValid(), qPrintable(type));
        QVERIFY(dark.portColors().contains("image"));

        // Panels and muted text read on both a dark and a light theme.
        auto contrast = [](const QColor &a, const QColor &b) {
            auto l = [](const QColor &c) {
                auto f = [](double v) { return v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4); };
                return .2126 * f(c.redF()) + .7152 * f(c.greenF()) + .0722 * f(c.blueF());
            };
            return (std::max(l(a), l(b)) + .05) / (std::min(l(a), l(b)) + .05);
        };
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "mode = \"light\"\nbackground = \"#fafafa\"\n"
                                                         "foreground = \"#202020\"\naccent = \"#2255cc\"\n"));
        Theme light(dir.path());
        for (const Theme *theme : {&dark, &light}) {
            QVERIFY(contrast(theme->text(), theme->panel()) >= 7);
            QVERIFY(contrast(theme->muted(), theme->panel()) >= 3);
            QVERIFY(contrast(theme->border(), theme->background()) >= 1.2);
            QVERIFY(theme->panel() != theme->background());
        }
        QVERIFY(light.light());
        QVERIFY(light.panel().lightness() > 200);
    }

    void translatorMirrorsTheLayoutForRightToLeftLanguages() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "ar\n"));
        QVERIFY(write(dir.path() + "/ar.json", R"({"Count": "عد"})"));
        {
            Translator translator(dir.path() + "/language", dir.path());
            QCOMPARE(QGuiApplication::layoutDirection(), Qt::RightToLeft);
            QCOMPARE(translator.translate("Main", "Count"), QString("عد"));
        }
        QVERIFY(write(dir.path() + "/language", "da\n"));
        Translator back(dir.path() + "/language", dir.path());
        QCOMPARE(QGuiApplication::layoutDirection(), Qt::LeftToRight);
    }

    // The window on a dark and a light theme, left-to-right and right-to-left:
    // follows the palette, mirrors its content, scales its text, and is saved
    // to images (set FUGUE_SHOTS to a directory to keep them for a look).
    void windowLooksRightInEveryThemeAndDirection_data() {
        QTest::addColumn<bool>("light");
        QTest::addColumn<QString>("language");
        QTest::newRow("dark ltr") << false << "en";
        QTest::newRow("light rtl") << true << "ar";
    }

    void windowLooksRightInEveryThemeAndDirection() {
        QFETCH(bool, light);
        QFETCH(QString, language);
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml",
                      light ? "mode = \"light\"\nbackground = \"#fafafa\"\nforeground = \"#202020\"\n"
                              "accent = \"#2255cc\"\n"
                            : "background = \"#101418\"\nforeground = \"#d8dee9\"\naccent = \"#88c0d0\"\n"));
        QVERIFY(write(dir.path() + "/shell.toml", "[font]\nbase-size = 16\n"));
        QVERIFY(write(dir.path() + "/language", language.toUtf8() + "\n"));
        QVERIFY(write(dir.path() + "/ar.json", R"({"Count": "عد", "Quit": "إنهاء"})"));
        Translator translator(dir.path() + "/language", dir.path());
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        CanvasModel canvasModel(nullptr);
        fugue::CommandRegistry commands;
        fugue::Workflows workflows(&canvasModel, nullptr, &commands,
                                   {dir.path() + "/recovery", dir.path() + "/trust.json"});
        fugue::registerDefaultCommands(commands);

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        fugue::exposeToQml(engine, {&translator, &theme, &commands, &canvasModel, &workflows});
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        QTest::qWait(100);

        const bool rtl = language == "ar";
        const QImage shot = test_support::grab(window);
        QVERIFY(!shot.isNull());
        // The menu bar along the top in the recessed fill, then the canvas: the theme's
        // background on a dark theme, a shade darker on a light one (docs/canvas-look.md 6.1).
        // Each is read where nothing is drawn on it, in either direction: the bar past its
        // titles, the tab and New, and the canvas's bottom-right corner (the zoom pill sits bottom
        // left, the run pill top right). The text follows the desktop size.
        auto *bar = item(window->contentItem(), "menuBar");
        auto *canvas = item(window->contentItem(), "canvas");
        QVERIFY(bar && canvas);
        auto *file = item(window->contentItem(), "menuTitle-0");
        auto *last = item(window->contentItem(), "menuTitle-4");
        QVERIFY(file && last);
        auto *tabs = item(window->contentItem(), "workflowTabs");
        QVERIFY(tabs && tabs->isVisible());
        const QPoint inBar = tabs->mapToScene(QPointF(rtl ? 6 : tabs->width() - 6, tabs->height() / 2)).toPoint();
        const QRectF titles = file->mapRectToScene(file->boundingRect()).united(last->mapRectToScene(last->boundingRect()));
        QVERIFY2(!titles.contains(inBar), qPrintable(QStringLiteral("%1 %2").arg(inBar.x()).arg(titles.right())));
        QCOMPARE(QColor(shot.pixel(inBar)).name(), theme.look()->tokens().well.name());
        const QPoint inCanvas = canvas->mapToScene(QPointF(canvas->width() - 30, canvas->height() - 30)).toPoint();
        QCOMPARE(QColor(shot.pixel(inCanvas)).name(), theme.look()->tokens().canvas.name());
        // Mirrored, the menu titles start at the right.
        const qreal fileX = file->mapToScene(QPointF(file->width() / 2, 0)).x();
        QVERIFY2(rtl ? fileX > window->width() / 2 : fileX < window->width() / 2, qPrintable(QString::number(fileX)));
        QCOMPARE(theme.look()->tokens().canvas == theme.background(), !light);
        QCOMPARE(window->property("font").value<QFont>().pixelSize(), 16);
        QCOMPARE(QGuiApplication::layoutDirection(), rtl ? Qt::RightToLeft : Qt::LeftToRight);

        // Mirrored: the help popup's first column (Run, its keys at its far side) moves to the
        // right half. Its rows are laid out once the popup is, so wait for that.
        QTest::keyClick(window, '?');
        auto *help = window->findChild<QObject *>("help");
        QTRY_VERIFY(help->property("opened").toBool());
        auto *content = help->property("contentItem").value<QQuickItem *>();
        QTRY_VERIFY(item(content, "helpKeys"));
        auto *keys = item(content, "helpKeys");
        const qreal middle = content->width() / 2;
        QTRY_VERIFY(keys->mapToItem(content, QPointF(0, 0)).x() > 0);
        const QPointF at = keys->mapToItem(content, QPointF(0, 0));
        QVERIFY2(rtl ? at.x() > middle : at.x() < middle, qPrintable(QStringLiteral("%1 %2").arg(at.x()).arg(middle)));
        QTest::qWait(300);
        const QImage popup = test_support::grab(window);
        QVERIFY(!popup.isNull());
        if (const QString out = qEnvironmentVariable("FUGUE_SHOTS"); !out.isEmpty())
            QVERIFY(popup.save(QString("%1/%2-%3.png").arg(out, light ? "light" : "dark", rtl ? "rtl" : "ltr")));

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }

    void translatorFallsBackToEnglish() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Save").isNull());
    }

    void translatorFollowsTheLanguageFile() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "pt-BR\n"));
        QVERIFY(write(dir.path() + "/pt.json", R"({"Save": "Guardar", "Open": "Abrir"})"));
        QVERIFY(write(dir.path() + "/pt-BR.json", R"({"Save": "Salvar"})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("pt-BR"));
        QCOMPARE(translator.translate("Main", "Save"), QString("Salvar"));
        QCOMPARE(translator.translate("Main", "Open"), QString("Abrir"));
        QVERIFY(translator.translate("Main", "Quit").isNull());
    }

    void translatorSeesAFirstPick() {
        // Before the first pick there is no ~/.config/omarchy to watch.
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/da.json", R"({"Save": "Gem"})"));
        Translator translator(dir.path() + "/omarchy/language", dir.path());
        QVERIFY(QDir(dir.path()).mkpath("omarchy"));
        QVERIFY(write(dir.path() + "/omarchy/language", "da\n"));
        QTRY_COMPARE(translator.translate("Main", "Save"), QString("Gem"));
    }

    void translatorPicksPluralForms() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "ru\n"));
        QVERIFY(write(dir.path() + "/en.json", R"({"%n clips": {"one": "%n clip", "other": "%n clips"},
                                                   "%n files": {"one": "%n file", "other": "%n files"}})"));
        QVERIFY(write(dir.path() + "/ru.json", R"({"%n clips": {"one": "%n клип", "few": "%n клипа", "many": "%n клипов", "other": "%n клипа"}})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 21), QString("%n клип"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 22), QString("%n клипа"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 25), QString("%n клипов"));
        // An untranslated counted string falls back to English, with English rules.
        QCOMPARE(translator.translate("Main", "%n files", nullptr, 21), QString("%n files"));
    }

    void englishCatalogListsEveryString() {
        // en.json is what translators work from: every text the sources
        // translate is in it, as itself or, when counted, as its English
        // plural forms, and nothing else is.
        const QString sources = QFileInfo(QFINDTESTDATA("../src/Main.qml")).absolutePath();
        QStringList problems;
        const QMap<QString, bool> used = translatables(sources, &problems);
        const QJsonObject english = readCatalog(sources + "/i18n/en.json");
        for (auto it = used.begin(); it != used.end(); ++it) {
            const QJsonValue value = english.value(it.key());
            if (value.isUndefined())
                problems << "missing from en.json: " + it.key();
            else if (it.value() && (value.toObject().keys() != QStringList{"one", "other"}
                                    || value.toObject().value("other").toString() != it.key()))
                problems << "counted, so needs its one and other forms: " + it.key();
            else if (!it.value() && value.toString() != it.key())
                problems << "should be itself: " + it.key();
        }
        for (const QString &key : english.keys())
            if (!used.contains(key))
                problems << "in en.json but no source translates it: " + key;
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    // QJsonObject keeps one of two equal keys and says nothing, so the English test above never saw "%n runs" twice: the later one is a string
    // nobody reads, and a translator may translate either. Each top-level key (two spaces in, a quote) is in a catalog once.
    void everyCatalogHasEachKeyOnce() {
        const QString folder = QFileInfo(QFINDTESTDATA("../src/i18n/en.json")).absolutePath();
        QStringList problems;
        for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
            QFile catalog(file.absoluteFilePath());
            QVERIFY(catalog.open(QIODevice::ReadOnly));
            QSet<QString> seen;
            for (const QString &line : QString::fromUtf8(catalog.readAll()).split('\n')) {
                if (!line.startsWith(QLatin1String("  \"")))
                    continue;
                qsizetype end = 3;
                while (end < line.size() && !(line.at(end) == '"' && line.at(end - 1) != '\\'))
                    ++end;
                const QString key = line.mid(3, end - 3);
                if (seen.contains(key))
                    problems << file.fileName() + " has " + key + " twice";
                seen.insert(key);
            }
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void catalogsMatchTheEnglishOne() {
        // A catalog may lack a string (it shows in English meanwhile), but what
        // it has translates something in en.json, with the same placeholders,
        // and a counted string has every form its language uses.
        const QString folder = QFileInfo(QFINDTESTDATA("../src/i18n/en.json")).absolutePath();
        const QJsonObject english = readCatalog(folder + "/en.json");
        QStringList problems;
        for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
            const QString code = file.completeBaseName();
            const QJsonObject catalog = readCatalog(file.filePath());
            if (catalog.isEmpty())
                problems << code + ": not a JSON object, or empty";
            // Some languages reach a form only at a million ("many" in French).
            QSet<QString> categories{"other", Translator::pluralCategory(code, 1000000)};
            for (long long n = 0; n <= 1000; ++n)
                categories << Translator::pluralCategory(code, n);
            for (auto it = catalog.begin(); it != catalog.end(); ++it) {
                const QString where = code + ": " + it.key() + ": ";
                const QJsonValue source = english.value(it.key());
                if (source.isUndefined()) {
                    problems << where + "not in en.json";
                } else if (source.isString()) {
                    if (!it.value().isString() || it.value().toString().isEmpty())
                        problems << where + "needs a translation";
                    else if (placeholders(it.value().toString()) != placeholders(it.key()))
                        problems << where + "has other placeholders than the English";
                } else {
                    const QJsonObject forms = it.value().toObject();
                    const QStringList wanted = placeholders(source.toObject().value("other").toString());
                    for (const QString &category : categories)
                        if (forms.value(category).toString().isEmpty())
                            problems << where + "needs its " + category + " form";
                    // A form other than "other" may say its number in words.
                    for (auto form = forms.begin(); form != forms.end(); ++form) {
                        const QStringList has = placeholders(form.value().toString());
                        QStringList needed = wanted;
                        if (form.key() != "other")
                            needed.removeIf([&](const QString &p) { return p.endsWith('n') && !has.contains(p); });
                        if (has != needed)
                            problems << where + form.key() + " has other placeholders than the English";
                    }
                }
            }
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void menuMnemonicsNeverTakeACommandsAltKey() {
        // A top menu's Alt+letter comes from its translated title (MenuBar.qml); a letter
        // that is also a command's Alt key (Alt+C collapses, 12.4) would take it away.
        fugue::CommandRegistry commands;
        fugue::registerDefaultCommands(commands);
        QSet<QString> altKeys;
        for (const QString &id : commands.ids())
            for (const QString &key : commands.keys(id))
                if (key.startsWith("Alt+") && key.size() == 5)
                    altKeys << key;
        auto clashes = [&](const QString &code, const QJsonObject &catalog) {
            QStringList found;
            for (const QVariant &menu : fugue::menus::tree("bar")) {
                const QString english = menu.toMap().value("title").toString();
                const QString title = catalog.value(english).toString(english);
                const qsizetype at = title.indexOf('&');
                const QString key = at >= 0 && at + 1 < title.size() ? "Alt+" + QString(title.at(at + 1).toUpper()) : QString();
                if (altKeys.contains(key))
                    found << code + ": " + title + " takes " + key;
            }
            return found;
        };
        // The check itself sees a clash.
        QCOMPARE(clashes("xx", QJsonObject{{"&File", "&Clé"}}).size(), 1);
        const QString folder = QFileInfo(QFINDTESTDATA("../src/i18n/en.json")).absolutePath();
        QStringList problems;
        for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files))
            problems << clashes(file.completeBaseName(), readCatalog(file.filePath()));
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void windowLoadsWithTheKeyboardOnTheCanvas() {
        // A temp language and theme, so the test never depends on the desktop's.
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        CanvasModel canvasModel(nullptr);
        fugue::CommandRegistry commands;
        fugue::Workflows workflows(&canvasModel, nullptr, &commands,
                                   {dir.path() + "/recovery", dir.path() + "/trust.json"});
        fugue::registerDefaultCommands(commands);

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        fugue::exposeToQml(engine, {&translator, &theme, &commands, &canvasModel, &workflows});
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        // The window is the canvas, and it has the keyboard.
        auto *canvas = item(window->contentItem(), "canvas");
        QVERIFY(canvas);
        QTRY_VERIFY(canvas->hasActiveFocus());

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }
};

QTEST_MAIN(FugueTests)
#include "fugue_tests.moc"
