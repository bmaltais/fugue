// The Drift kit's controls (src/kit/, docs/canvas-look.md "Drift kit") in a window of their own: a slider's value, steps and keys,
// a switch's key and click, a row's click reaching its switch and leaving a chip in the row alone. With FUGUE_KIT_SHOTS set to a folder,
// the gallery (tests/kit/KitGallery.qml) is also saved as pictures, a dark and a light theme, narrow and wide, and the dusk header with no picture:
//
//   FUGUE_KIT_SHOTS=~/.cache/fugue-ui-kit QT_QUICK_BACKEND=rhi build/test_kit shots

#include <QClipboard>
#include <QDir>
#include <QGuiApplication>
#include <QFile>
#include <QImage>
#include <QPainter>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QRadialGradient>
#include <QTemporaryDir>
#include <QtTest>

#include "../test_paths.h"
#include "canvas/canvas_model.h"
#include "commands/command_registry.h"
#include "engine/registry.h"
#include "qml_app.h"
#include "theme.h"
#include "translator.h"
#include "workflow/workflows.h"
#include "../window_grab.h"

using namespace fugue;

namespace {

const char *windowQml = R"(
import QtQuick
import Fugue
import "qrc:/kit"

Window {
    id: window
    width: 420
    height: 460
    visible: true
    property real level: 5
    property bool on: false
    property int mode: 0
    property int chips: 0
    property int steps: 0
    property int frosts: 0
    property bool frostOn: false
    property bool noticeShown: true
    property bool popShown: false
    property int dismissals: 0
    Column {
        width: parent.width
        // A notice in a panel that takes Tab, its returnFocus hidden: the focus falls back to the panel.
        Rectangle {
            objectName: "noticeHost"
            width: parent.width
            height: kitNotice.height
            activeFocusOnTab: true
            Item { id: gone; visible: false; activeFocusOnTab: true }
            Loader { // a notice made and dropped in one turn, as the helper's offer is when it is dismissed
                objectName: "popLoader"
                active: window.popShown
                sourceComponent: KitNotice { objectName: "popNotice"; width: 100; title: "Gone soon" }
            }
            KitNotice {
                id: kitNotice
                objectName: "kitNotice"
                width: parent.width
                visible: window.noticeShown
                tone: "attention"
                title: "Opened with your file"
                lines: [{ mine: "a.gguf", theirs: "b.gguf", minePath: "/m/a.gguf", tier: "" }]
                returnFocus: gone
                onDismissed: { window.noticeShown = false; window.dismissals++ }
            }
        }
        Rectangle {
            id: sky
            width: 200
            height: 50
            color: "#c9a4c8"
            KitCopyButton { objectName: "copyButton"; x: 150; y: 8; copyText: "It broke (request r-42)\nSecond line" }
            KitChip { objectName: "frostChip"; x: 10; y: 8; frosted: true; backdrop: sky; text: "Frost"; current: window.frostOn; onTapped: window.frosts++ }
        }
        KitGroup {
            id: group
            objectName: "group"
            KitRow {
                objectName: "toggleRow"
                label: "Follow the day"
                hint: "Local light"
                target: toggle
                KitChip { objectName: "chip"; text: "Here"; onTapped: window.chips++ }
                KitToggle { id: toggle; objectName: "toggle"; checked: window.on; onToggled: v => { window.on = v; window.steps++ } }
            }
            KitRow {
                label: "Seed"
                KitSegmented {
                    objectName: "seg"
                    options: ["Fixed", "Random", "Increment"]
                    currentIndex: window.mode
                    onMoved: i => window.mode = i
                }
            }
            KitRow {
                label: "Blobs"
                KitSlider {
                    id: slider
                    objectName: "slider"
                    from: 2; to: 8; stepSize: 1; ticks: true; showValue: true; value: window.level
                    onMoved: v => window.level = v
                }
            }
            KitRow {
                label: "Progress"
                KitProgress { objectName: "progress"; value: window.level; from: 2; to: 8; text: "Progress" }
            }
        }
    }
}
)";

// A moving picture: a clip over its poster, wanted or not by the window's `wanted` (KitVideo, docs/canvas-look.md 20.19).
const char *videoQml = R"(
import QtQuick
import Fugue
import "qrc:/kit"

Window {
    id: window
    width: 240
    height: 240
    visible: true
    property bool wanted: false
    property url clip
    KitVideo {
        objectName: "video"
        anchors.fill: parent
        source: window.clip
        active: window.wanted
    }
}
)";

void writeScene(const QString &path) {
    QImage image(760, 280, QImage::Format_RGB32);
    QPainter p(&image);
    p.setRenderHint(QPainter::Antialiasing);
    QLinearGradient sky(0, 0, 760, 280);
    sky.setColorAt(0, QColor("#7aa2c8"));
    sky.setColorAt(0.5, QColor("#c9a4c8"));
    sky.setColorAt(1, QColor("#f0c0a0"));
    p.fillRect(image.rect(), sky);
    QRadialGradient sun(560, 90, 160);
    sun.setColorAt(0, QColor(255, 240, 210, 230));
    sun.setColorAt(1, QColor(255, 240, 210, 0));
    p.fillRect(image.rect(), sun);
    p.end();
    image.save(path);
}

} // namespace

class TestKit : public QObject {
    Q_OBJECT

    QTemporaryDir dir;
    QString themeFolder; // the folder a Theme reads Omarchy's colors from
    QStringList warnings;

    // A theme as the window reads it: a shipped Omarchy theme's palette (empty: Theme's fallbacks).
    struct Shell {
        Translator translator;
        Theme theme;
        Registry registry;
        CanvasModel model{&registry};
        CommandRegistry commands;
        Workflows workflows;
        QQmlEngine engine;
        Shell(const QString &home, const QString &name)
            : translator(home + "/language"), theme(prepare(home, name)),
              workflows(&model, &registry, &commands, {home + "/recovery", home + "/trust.json"}) {
            exposeToQml(engine, {&translator, &theme, &commands, &model, &workflows});
        }
        static QString prepare(const QString &home, const QString &name) {
            if (!name.isEmpty()) {
                const QString from = QStringLiteral("/usr/share/omarchy/themes/") + name;
                QDir().mkpath(home + "/theme");
                QFile::remove(home + "/theme/colors.toml");
                QFile::remove(home + "/theme/light.mode");
                QFile::copy(from + "/colors.toml", home + "/theme/colors.toml");
                if (QFile::exists(from + "/light.mode"))
                    QFile::copy(from + "/light.mode", home + "/theme/light.mode");
            }
            return home;
        }
    };

    // FUGUE_SHOT_DIR=<folder> (FUGUE_SHOT_TAG): the window as a picture, for a person to look at; nothing without the variable.
    static void savePicture(QQuickWindow *window, const QString &name, bool mirrored) {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            return;
        QDir().mkpath(out);
        QTest::qWait(400);
        QVERIFY(test_support::grab(window).save(QStringLiteral("%1/%2-%3.png").arg(out, name, mirrored ? QStringLiteral("rtl") : QStringLiteral("ltr"))));
    }

    QQuickWindow *show(Shell &shell, const QByteArray &qml, const QUrl &url, const QVariantMap &initial = {}) {
        QObject::connect(&shell.engine, &QQmlEngine::warnings, [this](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        QQmlComponent component(&shell.engine);
        component.setData(qml, url);
        QObject *made = component.createWithInitialProperties(initial);
        if (!made)
            qFatal("%s", qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(made);
        window->show();
        return window;
    }

    static QPointF centerOf(QQuickItem *item) { return item->mapToScene(QPointF(item->width() / 2, item->height() / 2)); }

    // A chooser in a row of a card: `room` is the card's width, `rtl` mirrors it.
    struct Chooser {
        QQuickWindow *window;
        QQuickItem *card, *seg, *thumb;
        QList<QQuickItem *> options;

        static QQuickItem *drawn(QQuickItem *from, const QString &name) { // a Repeater's items are no QObject children of what shows them
            for (QQuickItem *child : from->childItems()) {
                if (child->objectName() == name)
                    return child;
                if (QQuickItem *found = drawn(child, name))
                    return found;
            }
            return nullptr;
        }
        explicit Chooser(QQuickWindow *made)
            : window(made), card(drawn(made->contentItem(), "card")), seg(drawn(made->contentItem(), "seg")), thumb(drawn(seg, "kitSegmentedThumb")),
              options{drawn(seg, "fixed"), drawn(seg, "random"), drawn(seg, "increment")} {}
        static QRectF box(QQuickItem *item) { return item->mapRectToScene(item->boundingRect()); }
        static QQuickItem *label(QQuickItem *option) { return option->childItems().constFirst(); }
        int mode() const { return window->property("mode").toInt(); }
        bool thumbOnChosen() const {
            const QRectF t = box(thumb), o = box(options.at(mode()));
            return qAbs(t.x() - o.x()) < 1 && qAbs(t.y() - o.y()) < 1 && qAbs(t.width() - o.width()) < 1 && qAbs(t.height() - o.height()) < 1;
        }
        bool inside() const { // every option in the card, none over the one before
            QRectF last;
            for (QQuickItem *option : options) {
                if (!box(card).contains(box(option)) || box(option).adjusted(0.5, 0.5, -0.5, -0.5).intersects(last))
                    return false;
                last = box(option);
            }
            return true;
        }
        bool whole() const {
            for (QQuickItem *option : options)
                if (label(option)->implicitWidth() > option->width())
                    return false;
            return true;
        }
    };
    QQuickWindow *showChooser(Shell &shell, bool rtl) {
        QQuickWindow *window = show(shell, R"(
import QtQuick
import Fugue
import "qrc:/kit"
Window {
    id: window
    property int mode: 0
    property bool rtl: false
    property real room: 600
    width: 640; height: 460; visible: true
    Item {
        width: window.room
        LayoutMirroring.enabled: window.rtl
        LayoutMirroring.childrenInherit: true
        KitGroup {
            objectName: "card"
            KitRow {
                label: "Run again"
                KitSegmented {
                    objectName: "seg"
                    options: ["Fixed", "Random", "Increment"]
                    optionNames: ["fixed", "random", "increment"]
                    currentIndex: window.mode
                    onMoved: i => window.mode = i
                }
            }
        }
    }
})", QUrl("qrc:/chooser.qml"), {{"rtl", rtl}});
        return QTest::qWaitForWindowExposed(window) ? window : nullptr;
    }
    // The chooser at the width it has: its thumb on the chosen option, a press chooses the option under it, and `next` and `back` are the keys
    // that point at the third option from the second and back.
    void checkChooser(Chooser &c, int next, int back) {
        c.window->setProperty("mode", 0);
        QTRY_VERIFY2(c.thumbOnChosen(), qPrintable(QString("thumb at %1, option at %2").arg(c.box(c.thumb).x()).arg(c.box(c.options.at(0)).x())));
        c.window->grabWindow(); // laid out
        for (const int i : {2, 1}) {
            QTest::mouseClick(c.window, Qt::LeftButton, {}, centerOf(c.options.at(i)).toPoint());
            QCOMPARE(c.mode(), i);
            QTRY_VERIFY(c.thumbOnChosen());
        }
        QTest::keyClick(c.window, Qt::Key(next));
        QCOMPARE(c.mode(), 2);
        QTest::keyClick(c.window, Qt::Key(back));
        QCOMPARE(c.mode(), 1);
    }

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    // A test run by hand from a desktop shell still never opens a window on the owner's screen (tests/test_environment.cpp).
    void aTestBinaryRunsOffscreenWhateverTheShellSays() {
        if (qgetenv("FUGUE_TEST_ON_SCREEN") == "1")
            QSKIP("FUGUE_TEST_ON_SCREEN asks for a real window");
        QCOMPARE(QGuiApplication::platformName(), QStringLiteral("offscreen"));
        QVERIFY(qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY"));
    }

    // KitNotice (docs/canvas-look.md 20.23): Escape on its × asks to dismiss it once, the focus goes to the nearest item above that takes
    // Tab when returnFocus is hidden, and a line with no tier is spoken with no trailing comma.
    void aNoticeTakesEscapeAndGivesTheFocusBack() {
        Shell shell(dir.filePath("notice"), "tokyo-night");
        QQuickWindow *window = show(shell, windowQml, QUrl("qrc:/test_kit.qml"));
        QVERIFY(QTest::qWaitForWindowExposed(window));
        auto *notice = window->findChild<QQuickItem *>("kitNotice");
        QVERIFY(notice);
        QCOMPARE(notice->property("spoken").toString(), QString("Opened with your file\na.gguf in place of b.gguf"));
        QQuickItem *close = nullptr;
        QTRY_VERIFY((close = window->findChild<QQuickItem *>("kitNoticeDismiss")));
        close->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(close->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_COMPARE(window->property("dismissals").toInt(), 1);
        QVERIFY(!notice->isVisible());
        QTRY_COMPARE(window->activeFocusItem() ? window->activeFocusItem()->objectName() : QString(), QString("noticeHost"));
        delete window;
    }

    // A notice dropped before its queued announcement runs (#681): no warning from the call that comes after it.
    void aNoticeDroppedAtOnceSaysNothingMore() {
        Shell shell(dir.filePath("notice-gone"), "tokyo-night");
        QQuickWindow *window = show(shell, windowQml, QUrl("qrc:/test_kit.qml"));
        QVERIFY(QTest::qWaitForWindowExposed(window));
        QTest::failOnWarning();
        window->setProperty("popShown", true);
        window->setProperty("popShown", false); // the Loader and its notice go before the queued call
        QTest::qWait(50);
        QVERIFY(!window->findChild<QQuickItem *>("popNotice"));
        delete window;
    }

    void kitControlsKeepTheirContract() {
        const QString home = dir.filePath("controls");
        Shell shell(home, "tokyo-night");
        QQuickWindow *window = show(shell, windowQml, QUrl("qrc:/test_kit.qml"));
        QVERIFY(QTest::qWaitForWindowExposed(window));
        auto *slider = window->findChild<QQuickItem *>("slider");
        auto *toggle = window->findChild<QQuickItem *>("toggle");
        auto *chip = window->findChild<QQuickItem *>("chip");
        auto *row = window->findChild<QQuickItem *>("toggleRow");
        QVERIFY(slider && toggle && chip && row);

        // The progress bar shows what it is given and is not a control: no focus, a progress bar to assistive tools.
        auto *progress = window->findChild<QQuickItem *>("progress");
        QVERIFY(progress);
        QCOMPARE(progress->property("fraction").toDouble(), 0.5);
        QVERIFY(!progress->activeFocusOnTab());
        QVERIFY(!progress->property("indeterminate").toBool());
        // Indeterminate, it keeps moving while its window is on screen but another window has the focus.
        QWindow other;
        other.resize(40, 40);
        other.show();
        other.requestActivate();
        QTRY_VERIFY(!window->isActive());
        progress->setProperty("indeterminate", true);
        QVERIFY(progress->property("moving").toBool());
        progress->setProperty("indeterminate", false);
        other.close();

        // The slider: keys move it by a step, the ends are Home and End, it never leaves its range, and it asks (`moved`)
        // rather than sets: the window's binding is what changes `value`.
        slider->forceActiveFocus();
        QTRY_VERIFY(slider->hasActiveFocus());
        QCOMPARE(slider->property("value").toDouble(), 5.0);
        QTest::keyClick(window, Qt::Key_Right);
        QTRY_COMPARE(window->property("level").toDouble(), 6.0);
        QTest::keyClick(window, Qt::Key_Left);
        QTest::keyClick(window, Qt::Key_Left);
        QTRY_COMPARE(window->property("level").toDouble(), 4.0);
        QTest::keyClick(window, Qt::Key_End);
        QTRY_COMPARE(window->property("level").toDouble(), 8.0);
        QTest::keyClick(window, Qt::Key_Right);
        QCOMPARE(window->property("level").toDouble(), 8.0);
        QTest::keyClick(window, Qt::Key_Home);
        QTRY_COMPARE(window->property("level").toDouble(), 2.0);
        // A press on the rail picks the value under it, snapped to a step: the middle of the rail is the middle of 2 to 8.
        const QPointF mid = slider->mapToScene(QPointF(slider->property("railWidth").toDouble() / 2, slider->height() / 2));
        QTest::mouseClick(window, Qt::LeftButton, {}, mid.toPoint());
        QTRY_COMPARE(window->property("level").toDouble(), 5.0);
        // The accent ring is for the keyboard: the press gave the focus but no ring, the next key shows it (owner, 2026-11-25).
        QVERIFY(slider->hasActiveFocus());
        QVERIFY(!slider->property("ring").toBool());
        QTest::keyClick(window, Qt::Key_Right);
        QVERIFY(slider->property("ring").toBool());
        QTest::keyClick(window, Qt::Key_Left);
        QTRY_COMPARE(window->property("level").toDouble(), 5.0);
        // Its value is a field (owner, 2026-11-25): a typed number is asked for, kept in the range; words change nothing.
        auto *typed = window->findChild<QQuickItem *>("slider-value");
        QVERIFY(typed);
        QCOMPARE(typed->property("text").toString(), QStringLiteral("5"));
        const auto type = [&](const QString &text) {
            typed->forceActiveFocus();
            QTRY_VERIFY(typed->hasActiveFocus());
            QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
            for (const QChar c : text)
                QTest::keyClick(window, c.toLatin1());
            QTest::keyClick(window, Qt::Key_Return);
        };
        type("7");
        QTRY_COMPARE(window->property("level").toDouble(), 7.0);
        type("99");
        QTRY_COMPARE(window->property("level").toDouble(), 8.0);
        type("x");
        QTest::qWait(20);
        QCOMPARE(window->property("level").toDouble(), 8.0);
        QTRY_COMPARE(typed->property("text").toString(), QStringLiteral("8"));
        slider->forceActiveFocus();
        QTest::keyClick(window, Qt::Key_Home);
        QTRY_COMPARE(window->property("level").toDouble(), 2.0);
        QTest::mouseClick(window, Qt::LeftButton, {}, mid.toPoint());
        QTRY_COMPARE(window->property("level").toDouble(), 5.0);

        // The chooser: one tab stop, the arrows move and choose (never past the ends), Home and End jump, a press on an option chooses it,
        // Space and Enter keep the choice, and it asks (`moved`) rather than sets.
        auto *seg = window->findChild<QQuickItem *>("seg");
        QVERIFY(seg);
        seg->forceActiveFocus();
        QTRY_VERIFY(seg->hasActiveFocus());
        QCOMPARE(window->property("mode").toInt(), 0);
        QTest::keyClick(window, Qt::Key_Left);
        QCOMPARE(window->property("mode").toInt(), 0);
        QTest::keyClick(window, Qt::Key_Right);
        QTRY_COMPARE(window->property("mode").toInt(), 1);
        QTest::keyClick(window, Qt::Key_Space);
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(window->property("mode").toInt(), 1);
        QTest::keyClick(window, Qt::Key_End);
        QTRY_COMPARE(window->property("mode").toInt(), 2);
        QTest::keyClick(window, Qt::Key_Right);
        QCOMPARE(window->property("mode").toInt(), 2);
        QTest::keyClick(window, Qt::Key_Home);
        QTRY_COMPARE(window->property("mode").toInt(), 0);
        QTest::mouseClick(window, Qt::LeftButton, {}, seg->mapToScene(QPointF(seg->width() - 10, seg->height() / 2)).toPoint());
        QTRY_COMPARE(window->property("mode").toInt(), 2);
        QCOMPARE(seg->property("currentIndex").toInt(), 2);
        // A resize (a dragged panel) moves the chosen option's thumb with it at once; only a new choice slides (owner's recording,
        // 2026-11-25: the thumb trailed the drag and stretched over the next option).
        auto *thumb = seg->findChild<QQuickItem *>("kitSegmentedThumb");
        QVERIFY(thumb);
        QTRY_COMPARE(thumb->x() + thumb->width(), seg->width() - seg->property("pad").toReal()); // settled on the last option
        seg->setWidth(seg->width() + 90);
        QCOMPARE(thumb->width(), seg->property("optionWidth").toReal());
        QCOMPARE(thumb->x() + thumb->width(), seg->width() - seg->property("pad").toReal());

        // The switch: Space asks for the opposite, and the window's answer is what shows.
        toggle->forceActiveFocus();
        QTRY_VERIFY(toggle->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_VERIFY(window->property("on").toBool());
        QTRY_VERIFY(toggle->property("checked").toBool());
        QTest::mouseClick(window, Qt::LeftButton, {}, centerOf(toggle).toPoint());
        QTRY_VERIFY(!window->property("on").toBool());
        QCOMPARE(window->property("steps").toInt(), 2);

        // A click on the row, away from its controls, is the switch's click; on the chip it is only the chip's.
        QTest::mouseClick(window, Qt::LeftButton, {}, row->mapToScene(QPointF(30, row->height() / 2)).toPoint());
        QTRY_VERIFY(window->property("on").toBool());
        QTest::mouseClick(window, Qt::LeftButton, {}, centerOf(chip).toPoint());
        QTRY_COMPARE(window->property("chips").toInt(), 1);
        QCOMPARE(window->property("steps").toInt(), 3);
        QVERIFY(window->property("on").toBool());
        // A frosted chip, over a picture, presses by click and by Space as any chip does.
        auto *frost = window->findChild<QQuickItem *>("frostChip");
        QVERIFY(frost);
        QTest::mouseClick(window, Qt::LeftButton, {}, centerOf(frost).toPoint());
        QTRY_COMPARE(window->property("frosts").toInt(), 1);
        frost->forceActiveFocus();
        QTRY_VERIFY(frost->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_COMPARE(window->property("frosts").toInt(), 2);
        // A frosted chip that is on shows it (lit glass, KitFrost.on) and is off again with `current`.
        auto *glass = frost->findChild<QQuickItem *>("frostOn");
        QVERIFY(glass);
        QVERIFY(!frost->findChild<QQuickItem *>("frostOn")->isVisible());
        window->setProperty("frostOn", true);
        QTRY_VERIFY(glass->isVisible());
        QTRY_COMPARE(glass->opacity(), 1.0);
        window->setProperty("frostOn", false);
        QTRY_VERIFY(!glass->isVisible());
        // The copy button: a press and Enter put the whole text on the clipboard, then it says Copied and goes back.
        auto *copy = window->findChild<QQuickItem *>("copyButton");
        QVERIFY(copy);
        QCOMPARE(copy->property("glyph").toString(), QStringLiteral("copy"));
        QGuiApplication::clipboard()->clear();
        QTest::mouseClick(window, Qt::LeftButton, {}, centerOf(copy).toPoint());
        QTRY_COMPARE(QGuiApplication::clipboard()->text(), QStringLiteral("It broke (request r-42)\nSecond line"));
        QVERIFY(copy->property("copied").toBool());
        QCOMPARE(copy->property("glyph").toString(), QStringLiteral("check"));
        QTRY_VERIFY(!copy->property("copied").toBool()); // durCopied, 1.5 s
        QGuiApplication::clipboard()->clear();
        copy->forceActiveFocus();
        QTRY_VERIFY(copy->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_COMPARE(QGuiApplication::clipboard()->text(), QStringLiteral("It broke (request r-42)\nSecond line"));
        QGuiApplication::clipboard()->clear();
        // The frost setting at 0 makes it the plain chip: no glass, still pressed the same.
        QVERIFY(frost->property("glass").toBool());
        shell.theme.look()->setFrost(0);
        QTRY_VERIFY(!frost->property("glass").toBool());
        QTest::mouseClick(window, Qt::LeftButton, {}, centerOf(frost).toPoint());
        QTRY_COMPARE(window->property("frosts").toInt(), 3);
        shell.theme.look()->setFrost(0.6);
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join("\n")));
        delete window;
    }


    // A chooser with no tone to take (here no panel above) never fills its thumb with the accent: that is the primary button's (D7; owner, 2026-12-02).
    void aChoosersThumbIsNeverTheAccent() {
        Shell shell(dir.path(), {});
        QQuickWindow *window = showChooser(shell, true);
        QVERIFY(window);
        Chooser c(window);
        const QColor thumb = c.seg->property("toneColor").value<QColor>();
        QVERIFY(c.seg->property("neutral").toBool());
        QCOMPARE(thumb, QColor(Qt::white));
        const QColor accent = c.seg->property("look").value<QObject *>()->property("accent").value<QColor>();
        QVERIFY(thumb != accent);
    }

    // A moving preview plays only while it is wanted, is stopped (not decoding, not drawing) when it is not, is not even opened until
    // it is first wanted, and never plays under reduced motion (the poster stays). The budget of docs/canvas-look.md 20.17.
    // A title too long for the header wraps to as many lines as the host allows and the header grows with it; one line elides.
    // In a right-to-left window the thumb lies on the chosen option, from the start and after a live switch of the language (the options stood
    // left to right while the thumb went right to left).
    void aChoosersThumbLiesOnTheChosenOptionRightToLeft_data() {
        QTest::addColumn<bool>("fromTheStart");
        QTest::newRow("from the start") << true;
        QTest::newRow("live") << false;
    }
    void aChoosersThumbLiesOnTheChosenOptionRightToLeft() {
        QFETCH(bool, fromTheStart);
        Shell shell(dir.path(), {});
        QQuickWindow *window = showChooser(shell, fromTheStart);
        QVERIFY(window);
        Chooser c(window);
        const auto check = [&](bool rtl) {
            QTRY_COMPARE(c.box(c.options.at(0)).x() > c.box(c.options.at(2)).x(), rtl);
            checkChooser(c, rtl ? Qt::Key_Left : Qt::Key_Right, rtl ? Qt::Key_Right : Qt::Key_Left);
        };
        check(fromTheStart);
        if (QTest::currentTestFailed())
            return;
        window->setProperty("rtl", !fromTheStart);
        check(!fromTheStart);
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join("\n")));
        delete window;
    }

    // A chooser with less room than it asks for never leaves its card: its options share the width, then stand one under another, every word
    // whole; a press, the keys and the thumb follow them. Where not even one word fits, it is cut (a tooltip has it, as its accessible name).
    void aChooserFitsTheWidthItHas() {
        Shell shell(dir.path(), {});
        QQuickWindow *window = showChooser(shell, false);
        QVERIFY(window);
        Chooser c(window);
        const qreal word = c.label(c.options.at(2))->implicitWidth(); // Increment, the widest
        const auto check = [&](qreal room, bool stacked) {
            window->setProperty("room", room);
            QTRY_VERIFY2(c.inside() && c.whole(), qPrintable(QString("at %1 the chooser is %2 wide").arg(room).arg(c.seg->width())));
            QCOMPARE(c.box(c.options.at(1)).y() - c.box(c.options.at(0)).y() > 1, stacked);
            checkChooser(c, stacked ? Qt::Key_Down : Qt::Key_Right, stacked ? Qt::Key_Up : Qt::Key_Left);
        };
        check(600, false);
        if (QTest::currentTestFailed())
            return;
        QCOMPARE(c.seg->width(), c.seg->implicitWidth());
        check(3 * word + 60, false); // 60: the row's and the track's padding and 2u an option
        if (QTest::currentTestFailed())
            return;
        QVERIFY(c.seg->width() < c.seg->implicitWidth());
        check(2 * word + 60, true);
        if (QTest::currentTestFailed())
            return;
        QVERIFY(c.options.at(0)->height() >= 24);
        check(600, false); // and back
        window->setProperty("room", word);
        QTRY_VERIFY(c.label(c.options.at(2))->property("truncated").toBool());
        QTRY_VERIFY(c.inside());
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join("\n")));
        delete window;
    }

    void aLongHeroTitleWrapsWhereTheHostAllowsIt() {
        Shell shell(dir.filePath("heroTitle"), "tokyo-night");
        QQuickWindow *window = show(shell, R"(import QtQuick
import Fugue
import "qrc:/kit"
Window { width: 220; height: 300; visible: true
    KitHero { objectName: "hero"; width: 220; title: "New view in three dimensions" } })", QUrl("qrc:/test_kit_hero.qml"));
        QVERIFY(QTest::qWaitForWindowExposed(window));
        auto *hero = window->findChild<QQuickItem *>("hero");
        auto *title = window->findChild<QQuickItem *>("heroTitle");
        QVERIFY(hero && title);
        QCOMPARE(title->property("lineCount").toInt(), 1);
        QVERIFY(title->property("truncated").toBool());
        const double oneLine = hero->height();
        hero->setProperty("titleLines", 2);
        QTRY_COMPARE(title->property("lineCount").toInt(), 2);
        QTRY_VERIFY(hero->height() > oneLine + 20);
    }

    // Right to left the header mirrors: the title starts at the right edge, the close button and the actions are at the left, the status pill
    // beside the button. Left to right they are where they always were.
    void theHeroMirrorsRightToLeft() {
        Shell shell(dir.filePath("heroMirror"), "tokyo-night");
        QQuickWindow *window = show(shell, R"(import QtQuick
import Fugue
import "qrc:/kit"
Window { width: 400; height: 300; visible: true
    KitHero { objectName: "hero"; width: 400; title: "Settings"; subtitle: "Pages"; status: "Ready"; showClose: true
        Rectangle { objectName: "action"; width: 24; height: 24 } } })", QUrl("qrc:/test_kit_hero_mirror.qml"));
        QVERIFY(QTest::qWaitForWindowExposed(window));
        const auto hero = window->findChild<QQuickItem *>("hero");
        const auto title = window->findChild<QQuickItem *>("heroTitle");
        const auto close = window->findChild<QQuickItem *>("heroClose");
        const auto action = window->findChild<QQuickItem *>("action");
        QVERIFY(hero && title && close && action);
        const auto left = [&](QQuickItem *item) { return item->mapToItem(hero, QPointF(0, 0)).x(); };
        const auto right = [&](QQuickItem *item) { return left(item) + item->width(); };
        // Left to right: the title block from the left edge, ending before the actions; the button at the right edge.
        QVERIFY(left(title) < hero->width() / 4);
        QVERIFY(right(title) <= left(action));
        QVERIFY(right(action) <= left(close));
        QVERIFY(right(close) > hero->width() - hero->width() / 8);
        QGuiApplication::setLayoutDirection(Qt::RightToLeft); // the host sets nothing: the hero follows the language
        const auto leftToRight = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
        // Right to left: the mirror of it.
        QTRY_VERIFY(right(title) > hero->width() - hero->width() / 8);
        QCOMPARE(title->property("effectiveHorizontalAlignment").toInt(), int(Qt::AlignRight)); // the title text starts at the right edge
        QVERIFY(left(title) >= right(action));
        QVERIFY(left(action) >= right(close));
        QVERIFY(left(close) < hero->width() / 8);
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join("\n")));
        delete window;
    }

    // A popup is no child of the item that declares it but of the window's overlay, outside the window's mirrored root: right to left
    // its content mirrors only because KitOverlayMirror (one per window) mirrors the overlay. Open before and after the language changes.
    // The window's button takes Enter and Space with no Ctrl, Alt or Meta; another chord goes on to what is around it.
    void aViewButtonLeavesChordsAlone() {
        Shell shell(dir.filePath("viewButton"), "tokyo-night");
        QQuickWindow *window = show(shell, R"(import QtQuick
import Fugue
import "qrc:/canvas"
Window { width: 200; height: 100; visible: true
    required property CanvasLook look
    property int taps: 0
    property int passed: 0
    Item { Keys.onPressed: event => { if ([Qt.Key_Return, Qt.Key_Enter, Qt.Key_Space].indexOf(event.key) >= 0) ++window.passed }
        ViewButton { objectName: "button"; look: window.look; text: "Go"; onTapped: ++window.taps } }
    id: window })",
                                    QUrl("qrc:/test_kit_view_button.qml"), {{"look", QVariant::fromValue(shell.theme.look())}});
        QVERIFY(QTest::qWaitForWindowExposed(window));
        auto *button = window->findChild<QQuickItem *>("button");
        QVERIFY(button);
        button->forceActiveFocus();
        QTRY_VERIFY(button->hasActiveFocus());
        const Qt::Key keys[] = {Qt::Key_Return, Qt::Key_Enter, Qt::Key_Space};
        for (const Qt::Key key : keys)
            for (const Qt::KeyboardModifier chord : {Qt::ControlModifier, Qt::AltModifier, Qt::MetaModifier})
                QTest::keyClick(window, key, chord);
        QCOMPARE(window->property("taps").toInt(), 0);
        QCOMPARE(window->property("passed").toInt(), 9);
        for (const Qt::Key key : keys)
            QTest::keyClick(window, key);
        QTest::keyClick(window, Qt::Key_Space, Qt::ShiftModifier);
        QTest::keyClick(window, Qt::Key_Enter, Qt::KeypadModifier);
        QCOMPARE(window->property("taps").toInt(), 5);
        QCOMPARE(window->property("passed").toInt(), 9);
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join("\n")));
        delete window;
    }

    // The kit's controls, and the ones built beside them, as aViewButtonLeavesChordsAlone: Return, Enter or Space with Ctrl, Alt or
    // Meta is no press, and goes on to what is around the control.
    void aControlLeavesChordsAlone_data() {
        QTest::addColumn<QByteArray>("control"); // objectName "control" holds the focus unless `focus` names another
        QTest::addColumn<QString>("focus");
        QTest::addColumn<QList<int>>("keys");
        const QList<int> all{Qt::Key_Return, Qt::Key_Enter, Qt::Key_Space};
        const auto row = [](const char *name, const char *qml, const QList<int> &keys, const char *focus = "control") {
            QTest::newRow(name) << QByteArray(qml) << QString::fromLatin1(focus) << keys;
        };
        row("KitChip", R"(KitChip { objectName: "control"; look: window.look; text: "Go"; onTapped: ++window.taps })", all);
        row("KitDropdown", R"(KitDropdown { objectName: "control"; look: window.look; text: "Go"; onTapped: ++window.taps })", all);
        row("KitToggle", R"(KitToggle { objectName: "control"; look: window.look; onToggled: ++window.taps })", {Qt::Key_Space});
        row("KitHero close", R"(KitHero { width: 300; showClose: true; title: "T"; onClosed: ++window.taps })", all, "heroClose");
        row("KitSearch", R"(KitSearch { objectName: "control"; width: 200; look: window.look; onAccepted: ++window.taps })",
            {Qt::Key_Return, Qt::Key_Enter}, "input");
        row("KitComboBox", R"(KitComboBox { objectName: "control"; width: 200; look: window.look; offered: false; onAccepted: ++window.taps })",
            {Qt::Key_Return, Qt::Key_Enter}, "input");
        row("RowTrashButton", R"(RowTrashButton { objectName: "control"; look: window.look; onClicked: ++window.taps })", all);
    }
    void aControlLeavesChordsAlone() {
        QFETCH(QByteArray, control);
        QFETCH(QString, focus);
        QFETCH(QList<int>, keys);
        Shell shell(dir.filePath("chords"), "tokyo-night");
        QQuickWindow *window = show(shell, R"(import QtQuick
import Fugue
import "qrc:/kit"
import "qrc:/panels"
Window { id: window; width: 400; height: 300; visible: true
    required property CanvasLook look
    property int taps: 0
    property int passed: 0
    Item { Keys.onPressed: event => { if ([Qt.Key_Return, Qt.Key_Enter, Qt.Key_Space].indexOf(event.key) >= 0) ++window.passed }
        )" + control + " } }",
                                    QUrl("qrc:/test_kit_chords.qml"), {{"look", QVariant::fromValue(shell.theme.look())}});
        QVERIFY(QTest::qWaitForWindowExposed(window));
        QQuickItem *target = nullptr;
        if (focus == "input") { // KitSearch's own TextInput
            for (QQuickItem *item : window->findChildren<QQuickItem *>())
                if (item->inherits("QQuickTextInput"))
                    target = item;
        } else {
            target = window->findChild<QQuickItem *>(focus);
        }
        QVERIFY(target);
        target->forceActiveFocus();
        QTRY_VERIFY(target->hasActiveFocus());
        for (const int key : keys)
            for (const Qt::KeyboardModifier chord : {Qt::ControlModifier, Qt::AltModifier, Qt::MetaModifier})
                QTest::keyClick(window, Qt::Key(key), chord);
        QCOMPARE(window->property("taps").toInt(), 0);
        QCOMPARE(window->property("passed").toInt(), 3 * keys.size());
        for (const int key : keys)
            QTest::keyClick(window, Qt::Key(key));
        QCOMPARE(window->property("taps").toInt(), keys.size());
        QCOMPARE(window->property("passed").toInt(), 3 * keys.size());
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join("\n")));
        delete window;
    }

    void aPopupMirrorsRightToLeftWithTheWindow() {
        Shell shell(dir.filePath("popupMirror"), "tokyo-night");
        QQuickWindow *window = show(shell, R"(import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Fugue
import "qrc:/kit"
ApplicationWindow { id: win; width: 400; height: 300; visible: true
    KitOverlayMirror { window: win }
    Item { id: mirroredRoot; anchors.fill: parent; LayoutMirroring.enabled: Application.layoutDirection === Qt.RightToLeft; LayoutMirroring.childrenInherit: true
        Popup { objectName: "popup"; parent: Overlay.overlay; width: 300; height: 100
            contentItem: RowLayout {
                Rectangle { objectName: "first"; width: 20; height: 20 }
                Text { objectName: "label"; Layout.fillWidth: true; text: "Label"; horizontalAlignment: Text.AlignLeft }
                Rectangle { objectName: "last"; width: 20; height: 20 } } } } })", QUrl("qrc:/test_kit_popup_mirror.qml"));
        QVERIFY(QTest::qWaitForWindowExposed(window));
        const auto popup = window->findChild<QObject *>("popup");
        QVERIFY(popup);
        QVERIFY(QMetaObject::invokeMethod(popup, "open"));
        QTRY_VERIFY(popup->property("opened").toBool());
        const auto first = window->findChild<QQuickItem *>("first");
        const auto last = window->findChild<QQuickItem *>("last");
        const auto label = window->findChild<QQuickItem *>("label");
        QVERIFY(first && last && label);
        const auto leftOf = [&](QQuickItem *item) { return item->mapToScene(QPointF(0, 0)).x(); };
        QVERIFY(leftOf(first) < leftOf(last)); // left to right: in the order written, the label starts at the left
        QCOMPARE(label->property("effectiveHorizontalAlignment").toInt(), int(Qt::AlignLeft));
        QGuiApplication::setLayoutDirection(Qt::RightToLeft); // the language changes while it is open
        const auto leftToRight = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
        QTRY_VERIFY(leftOf(first) > leftOf(last));
        QCOMPARE(label->property("effectiveHorizontalAlignment").toInt(), int(Qt::AlignRight));
        QVERIFY(popup->property("mirrored").toBool());
        QVERIFY(QMetaObject::invokeMethod(popup, "close")); // and one opened afterwards is the same
        QTRY_VERIFY(!popup->property("visible").toBool());
        QVERIFY(QMetaObject::invokeMethod(popup, "open"));
        QTRY_VERIFY(popup->property("opened").toBool());
        QVERIFY(leftOf(first) > leftOf(last));
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join("\n")));
        delete window;
    }

    // A player's tracks (MediaView, in the large view that mirrors with the window's overlay): the buttons flip right to left, so the seek and
    // volume fills grow from the start edge, a press measures from it, and the arrow keys go as seen (Left goes on where the track runs left).
    void aPlayersTracksRunFromTheStartEdge_data() {
        QTest::addColumn<bool>("mirrored");
        QTest::newRow("left to right") << false;
        QTest::newRow("right to left") << true;
    }
    void aPlayersTracksRunFromTheStartEdge() {
        QFETCH(bool, mirrored);
        const QString clip = (fugueSourceDir() + QStringLiteral("/templates/remove-background/preview.webm"));
        if (!QFileInfo::exists(clip))
            QSKIP("the templates submodule has no preview.webm (git submodule update --init templates)");
        Shell shell(dir.filePath("player"), "tokyo-night");
        QQuickWindow *window = show(shell, R"(import QtQuick
import Fugue
import "qrc:/canvas"
Window { id: win; width: 480; height: 270; visible: true
    property url clip
    Item { anchors.fill: parent; LayoutMirroring.enabled: Application.layoutDirection === Qt.RightToLeft; LayoutMirroring.childrenInherit: true
        MediaView { objectName: "player"; anchors.fill: parent; look: App.theme.look; source: win.clip; kind: "video" } } })",
                                    QUrl("qrc:/test_kit_player.qml"), {{"clip", QUrl::fromLocalFile(clip)}});
        QVERIFY(QTest::qWaitForWindowExposed(window));
        const auto restore = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
        if (mirrored)
            QGuiApplication::setLayoutDirection(Qt::RightToLeft);
        auto *player = window->findChild<QQuickItem *>("player");
        QVERIFY(player);
        QTRY_VERIFY(player->property("duration").toReal() > 3000);
        const auto named = [&](const char *name) {
            auto *item = window->findChild<QQuickItem *>(name);
            if (!item)
                qFatal("no %s", name);
            return item;
        };
        const auto box = [](QQuickItem *item) { return QRectF(item->mapToScene(QPointF(0, 0)), QSizeF(item->width(), item->height())); };
        QQuickItem *seek = named("mediaSeek"), *volume = named("mediaVolume");
        // Left to right the play button is the first thing at the left and the volume track is left of the mute button; right to left, the reverse.
        QCOMPARE(box(named("mediaPlay")).left() < box(seek).left(), !mirrored);
        QCOMPARE(box(volume).left() < box(named("mediaMute")).left(), !mirrored);
        // The position's fill grows from the start edge.
        QVERIFY(QMetaObject::invokeMethod(player, "seek", Q_ARG(QVariant, player->property("duration").toReal() / 2)));
        QQuickItem *fill = named("mediaSeekFill");
        QTRY_VERIFY(box(fill).width() > box(seek).width() * 0.3);
        QVERIFY(box(fill).width() < box(seek).width() * 0.7);
        if (mirrored)
            QCOMPARE(box(fill).right(), box(seek).right());
        else
            QCOMPARE(box(fill).left(), box(seek).left());
        // A press measures from the start edge: 80% along the track is 80% of the clip, either way round, and the volume likewise.
        const auto along = [&](QQuickItem *track, qreal share) {
            const QRectF at = box(track);
            return QPoint(int(mirrored ? at.right() - share * at.width() : at.left() + share * at.width()), int(at.center().y()));
        };
        QTest::mousePress(window, Qt::LeftButton, {}, along(seek, 0.8));
        QTRY_VERIFY(seek->property("scrubbing").toBool());
        QVERIFY2(qAbs(seek->property("scrubAt").toReal() / player->property("duration").toReal() - 0.8) < 0.03,
                 qPrintable(QString::number(seek->property("scrubAt").toReal())));
        QTest::mouseRelease(window, Qt::LeftButton, {}, along(seek, 0.8));
        QTest::mousePress(window, Qt::LeftButton, {}, along(volume, 0.25));
        QTRY_VERIFY(qAbs(player->property("volume").toReal() - 0.25) < 0.03);
        QTest::mouseRelease(window, Qt::LeftButton, {}, along(volume, 0.25));
        QQuickItem *volumeFill = named("mediaVolumeFill");
        QVERIFY(qAbs(box(volumeFill).width() / box(volume).width() - 0.25) < 0.03);
        if (mirrored)
            QCOMPARE(box(volumeFill).right(), box(volume).right());
        else
            QCOMPARE(box(volumeFill).left(), box(volume).left());
        // The arrows go as seen: from the middle, the key towards the track's far end goes to the end, the other to the start.
        QVERIFY(QMetaObject::invokeMethod(player, "seek", Q_ARG(QVariant, player->property("duration").toReal() / 2)));
        player->forceActiveFocus();
        QTest::keyClick(window, mirrored ? Qt::Key_Left : Qt::Key_Right);
        QTRY_VERIFY(player->property("position").toReal() > player->property("duration").toReal() * 0.9);
        QTest::keyClick(window, mirrored ? Qt::Key_Right : Qt::Key_Left);
        QTRY_VERIFY(player->property("position").toReal() < player->property("duration").toReal() * 0.1);
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join("\n")));
        savePicture(window, "media-player", mirrored);
        delete window;
    }

    // A drop-down's list hangs from the field's start edge: its left edge on the field's, and right to left its right edge on the field's
    // (the field sits at the window's right there; hung from its left edge the list would be flipped to the field's other side).
    void aDropDownsListHangsFromItsStartEdge_data() {
        QTest::addColumn<bool>("mirrored");
        QTest::newRow("left to right") << false;
        QTest::newRow("right to left") << true;
    }
    void aDropDownsListHangsFromItsStartEdge() {
        QFETCH(bool, mirrored);
        Shell shell(dir.filePath("dropDown"), "tokyo-night");
        QQuickWindow *window = show(shell, R"(import QtQuick
import QtQuick.Controls
import Fugue
import "qrc:/kit"
import "qrc:/canvas"
ApplicationWindow { id: win; width: 600; height: 300; visible: true
    KitOverlayMirror { window: win }
    Item { anchors.fill: parent; LayoutMirroring.enabled: Application.layoutDirection === Qt.RightToLeft; LayoutMirroring.childrenInherit: true
        ThemedDropDown { objectName: "drop"; x: mirrored ? parent.width - width - 40 : 40; y: 20 // at the start side of the window, where the list has room to hang
            readonly property bool mirrored: Application.layoutDirection === Qt.RightToLeft
            options: [{value: 1, text: "All sources"}, {value: 2, text: "A much longer name than the field is wide, to make the list wider"}]; value: 1 } } })",
                                    QUrl("qrc:/test_kit_drop_down.qml"));
        QVERIFY(QTest::qWaitForWindowExposed(window));
        const auto restore = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
        if (mirrored)
            QGuiApplication::setLayoutDirection(Qt::RightToLeft);
        auto *drop = window->findChild<QQuickItem *>("drop");
        auto *menu = drop ? drop->findChild<QObject *>("widgetMenu") : nullptr; // the list is the drop-down's own child, whatever overlay it is drawn in
        QVERIFY(drop && menu);
        QVERIFY(QMetaObject::invokeMethod(drop, "open"));
        QTRY_VERIFY(menu->property("opened").toBool());
        const QRectF field(drop->mapToScene(QPointF(0, 0)), QSizeF(drop->width(), drop->height()));
        const auto list = [&] { return QRectF(menu->property("x").toReal(), menu->property("y").toReal(), menu->property("width").toReal(), menu->property("height").toReal()); };
        QVERIFY2(list().width() > field.width(), "the fixture's list is wider than its field");
        if (mirrored)
            QTRY_VERIFY2(qAbs(list().right() - field.right()) < 1, qPrintable(QStringLiteral("list %1..%2 field %3..%4").arg(list().left()).arg(list().right()).arg(field.left()).arg(field.right())));
        else
            QTRY_VERIFY2(qAbs(list().left() - field.left()) < 1, qPrintable(QStringLiteral("list %1..%2 field %3..%4").arg(list().left()).arg(list().right()).arg(field.left()).arg(field.right())));
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join("\n")));
        delete window;
    }

    void aMovingPictureOnlyPlaysWhileItIsWanted() {
        const QString clip = (fugueSourceDir() + QStringLiteral("/templates/remove-background/preview.webm"));
        if (!QFileInfo::exists(clip))
            QSKIP("the templates submodule has no preview.webm (git submodule update --init templates)");
        Shell shell(dir.filePath("video"), "tokyo-night");
        QQuickWindow *window = show(shell, videoQml, QUrl("qrc:/test_kit_video.qml"), {{"clip", QUrl::fromLocalFile(clip)}});
        QVERIFY(QTest::qWaitForWindowExposed(window));
        auto *video = window->findChild<QQuickItem *>("video");
        QObject *player = window->findChild<QObject *>("kitVideoPlayer");
        QVERIFY(video && player);
        const auto state = [&] { return player->property("playbackState").toInt(); };
        const int stopped = 0;
        const int playing = 1;

        // Not wanted: nothing is opened, nothing plays.
        QVERIFY(!video->property("made").toBool());
        QVERIFY(player->property("source").toUrl().isEmpty());
        QCOMPARE(state(), stopped);

        window->setProperty("wanted", true);
        QTRY_VERIFY(video->property("wanted").toBool()); // the window is the active one
        QTRY_COMPARE(state(), playing);
        QCOMPARE(player->property("source").toUrl(), QUrl::fromLocalFile(clip));

        // Hidden or out of view again: stopped at once, the player kept for the next time.
        window->setProperty("wanted", false);
        QTRY_COMPARE(state(), stopped);
        QVERIFY(!video->property("playing").toBool());
        window->setProperty("wanted", true);
        QTRY_COMPARE(state(), playing);
        window->setProperty("wanted", false);
        QTRY_COMPARE(state(), stopped);

        // Reduced motion: it is never wanted, so the poster is all there is.
        shell.theme.look()->setPreset({{"motion", "reduced"}});
        QTRY_VERIFY(video->property("reduced").toBool());
        window->setProperty("wanted", true);
        QTest::qWait(150);
        QVERIFY(!video->property("wanted").toBool());
        QCOMPARE(state(), stopped);
        delete window;
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join("\n")));
    }

    void shots_data() {
        QTest::addColumn<QString>("theme");
        QTest::addColumn<QString>("tag");
        QTest::addColumn<int>("cardWidth");
        QTest::addColumn<bool>("picture");
        QTest::addColumn<int>("heroMin");
        QTest::addColumn<QString>("tone");
        QTest::newRow("dark narrow") << "tokyo-night" << "dark-380" << 380 << true << 28 << "dusk";
        QTest::newRow("light narrow") << "catppuccin-latte" << "light-380" << 380 << true << 28 << "dusk";
        QTest::newRow("dusk dark") << "tokyo-night" << "dusk-dark-380" << 380 << false << 0 << "dusk";
        QTest::newRow("dusk light") << "catppuccin-latte" << "dusk-light-380" << 380 << false << 45 << "dusk";
        QTest::newRow("dark wide") << "tokyo-night" << "dark-720" << 720 << true << 28 << "dusk";
        for (const char *tone : {"sea", "ember", "moss", "slate"})
            QTest::newRow(tone) << "tokyo-night" << QString("tone-%1").arg(tone) << 380 << false << 0 << QString(tone);
        QTest::newRow("light wide") << "catppuccin-latte" << "light-720" << 720 << true << 28 << "dusk";
    }

    // Pictures of the gallery, only when asked for: the folder is the caller's, nothing else is written.
    void shots() {
        const QString folder = qEnvironmentVariable("FUGUE_KIT_SHOTS");
        if (folder.isEmpty())
            QSKIP("FUGUE_KIT_SHOTS is not set");
        QFETCH(QString, theme);
        QFETCH(QString, tag);
        QFETCH(int, cardWidth);
        QFETCH(bool, picture);
        QFETCH(int, heroMin);
        QFETCH(QString, tone);
        QDir().mkpath(folder);
        const QString scene = dir.filePath("scene.png");
        writeScene(scene);
        QFile gallery((fugueSourceDir() + QStringLiteral("/tests/kit/KitGallery.qml")));
        QVERIFY(gallery.open(QIODevice::ReadOnly));
        const QByteArray body = gallery.readAll();
        Shell shell(dir.filePath("shot-" + tag), theme);
        QQmlComponent component(&shell.engine);
        component.setData(body, QUrl::fromLocalFile(gallery.fileName()));
        QObject *made = component.createWithInitialProperties({{"heroSource", picture ? QUrl::fromLocalFile(scene) : QUrl()}, {"cardWidth", cardWidth}, {"heroMin", heroMin}, {"heroTone", tone}});
        QVERIFY2(made, qPrintable(component.errorString()));
        auto *item = qobject_cast<QQuickItem *>(made);
        QVERIFY(item);
        QQuickWindow window;
        item->setParentItem(window.contentItem());
        window.resize(int(item->width()), int(item->height()));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        // The hero's picture loads off the main thread: wait for it.
        auto *hero = item->findChild<QQuickItem *>("hero");
        QVERIFY(hero);
        QTest::qWait(300);
        window.resize(int(item->width()), int(item->height()));
        QTest::qWait(100);
        const QImage image = test_support::grab(&window);
        QVERIFY(!image.isNull());
        QVERIFY(image.save(folder + "/" + tag + ".png"));
        delete item;
    }
};

QTEST_MAIN(TestKit)
#include "test_kit.moc"
