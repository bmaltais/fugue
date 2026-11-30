// The settings panel in the real window (#51): Ctrl+, opens it, a change made with the mouse
// and keys applies live and is in the file, so a model built from that file has it. The
// files live in a temporary XDG_CONFIG_HOME, never the owner's.

#include <QClipboard>
#include <QFile>
#include <QQmlProperty>
#include <QTemporaryDir>
#include <QtTest>

#include "canvas_app.h"
#include "../scroll_checks.h"
#include "../window_grab.h"
#include "engine/json.h"
#include "engine/paths.h"
#include "engine/providers.h"
#include "engine/runpod.h"
#include "settings/runpod_dc_picker.h"
#include "settings/runpod_gpu_picker.h"
#include "../engine/fake_http.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include "../test_shard.h"

using namespace canvas_test;

namespace {

// A pod's log stream the test drives by hand: what the model opened (its url) and the callbacks to feed.
struct LogWire {
    QUrl url;
    QByteArray lastEventId;
    fugue::RunPodSseTransport::Callbacks calls;
    bool cancelled = false;
    bool opened = false;
};
class LogTransport : public fugue::RunPodSseTransport {
public:
    explicit LogTransport(std::shared_ptr<LogWire> wire) : m_wire(std::move(wire)) {}
    void open(const QUrl &url, const QByteArray &, const QByteArray &lastEventId, Callbacks callbacks) override {
        m_wire->url = url;
        m_wire->lastEventId = lastEventId;
        m_wire->calls = std::move(callbacks);
        m_wire->opened = true;
    }
    void cancel() override { m_wire->cancelled = true; }

private:
    std::shared_ptr<LogWire> m_wire;
};

const QByteArray emptyDoc = R"({"fugue": 1, "graph": {"nodes": {}}})";

QQuickItem *visibleItem(QQuickItem *from, const QString &name) {
    for (QQuickItem *child : from->childItems()) {
        if (!child->isVisible())
            continue;
        if (child->objectName() == name)
            return child;
        if (QQuickItem *found = visibleItem(child, name))
            return found;
    }
    return nullptr;
}

QQuickItem *find(QQuickWindow *window, const QString &name) {
    QQuickItem *root = window->contentItem();
    while (root->parentItem())
        root = root->parentItem();
    return visibleItem(root, name);
}

// RunPod's catalog as it looks (GPU ids and VRAM from docs.runpod.io/references/gpu-types; Secure prices of the right order, made up):
// 33 GPUs, enough to show what a picker is for.
QByteArray realisticCatalog() {
    struct Gpu { const char *id, *name; int gb; double price; const char *availability; };
    const Gpu gpus[] = {
        {"NVIDIA GeForce RTX 3070", "RTX 3070", 8, 0.13, "LOW"}, {"NVIDIA GeForce RTX 3080", "RTX 3080", 10, 0.17, "LOW"},
        {"NVIDIA GeForce RTX 3080 Ti", "RTX 3080 Ti", 12, 0.18, "LOW"}, {"NVIDIA RTX A4000", "RTX A4000", 16, 0.25, "HIGH"},
        {"NVIDIA RTX 2000 Ada Generation", "RTX 2000 Ada", 16, 0.24, "MEDIUM"}, {"NVIDIA GeForce RTX 4080", "RTX 4080", 16, 0.34, "MEDIUM"},
        {"NVIDIA GeForce RTX 4080 SUPER", "RTX 4080 SUPER", 16, 0.36, "LOW"}, {"NVIDIA GeForce RTX 5080", "RTX 5080", 16, 0.43, "LOW"},
        {"Tesla V100-PCIE-16GB", "Tesla V100", 16, 0.29, "LOW"}, {"NVIDIA RTX 4000 Ada Generation", "RTX 4000 Ada", 20, 0.26, "HIGH"},
        {"NVIDIA RTX A4500", "RTX A4500", 20, 0.27, "MEDIUM"}, {"NVIDIA RTX A5000", "RTX A5000", 24, 0.29, "HIGH"},
        {"NVIDIA GeForce RTX 3090", "RTX 3090", 24, 0.22, "NONE"}, {"NVIDIA GeForce RTX 3090 Ti", "RTX 3090 Ti", 24, 0.49, "LOW"},
        {"NVIDIA L4", "L4", 24, 0.43, "HIGH"}, {"NVIDIA A30", "A30", 24, 0.39, "LOW"}, {"NVIDIA GeForce RTX 4090", "RTX 4090", 24, 0.69, "HIGH"},
        {"NVIDIA GeForce RTX 5090", "RTX 5090", 32, 0.94, "MEDIUM"}, {"NVIDIA RTX 5000 Ada Generation", "RTX 5000 Ada", 32, 0.86, "LOW"},
        {"NVIDIA RTX A6000", "RTX A6000", 48, 0.49, "HIGH"}, {"NVIDIA A40", "A40", 48, 0.40, "MEDIUM"}, {"NVIDIA L40", "L40", 48, 0.99, "LOW"},
        {"NVIDIA L40S", "L40S", 48, 0.86, "HIGH"}, {"NVIDIA RTX 6000 Ada Generation", "RTX 6000 Ada", 48, 0.77, "MEDIUM"},
        {"NVIDIA A100 80GB PCIe", "A100 PCIe", 80, 1.64, "MEDIUM"}, {"NVIDIA A100-SXM4-80GB", "A100 SXM", 80, 1.74, "LOW"},
        {"NVIDIA H100 PCIe", "H100 PCIe", 80, 2.39, "LOW"}, {"NVIDIA H100 80GB HBM3", "H100 SXM", 80, 2.69, "HIGH"},
        {"NVIDIA H100 NVL", "H100 NVL", 94, 2.79, "LOW"}, {"NVIDIA H200", "H200 SXM", 141, 3.59, "MEDIUM"},
        {"NVIDIA RTX PRO 6000 Blackwell Server Edition", "RTX PRO 6000", 96, 1.79, "LOW"}, {"NVIDIA B200", "B200", 180, 5.99, "LOW"},
        {"AMD Instinct MI300X OAM", "MI300X", 192, 2.49, "LOW"}};
    QJsonArray list;
    for (const Gpu &gpu : gpus)
        list.append(QJsonObject{{"id", gpu.id}, {"name", gpu.name}, {"memory", gpu.gb}, {"secure", true},
                                {"price", QJsonObject{{"secure", gpu.price}}}, {"availability", gpu.availability}});
    return QJsonDocument(QJsonObject{{"gpus", list}}).toJson(QJsonDocument::Compact);
}

QPoint centerOf(QQuickItem *item) { return item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint(); }

bool panelOpen(QQuickWindow *window) {
    QObject *panel = window->findChild<QObject *>("settingsPanel");
    return panel && panel->property("opened").toBool();
}

#define NEED(name)                                                                                                     \
    [&] {                                                                                                              \
        QQuickItem *found = nullptr;                                                                                   \
        [&] { QTRY_VERIFY2((found = find(app.window, name)), qPrintable(QStringLiteral("no %1").arg(name))); }();      \
        return found;                                                                                                  \
    }()

// Where `item` is once the layouts have placed it: a list that just changed moves its rows
// when the next frame is polished, so the item must stay put for a few frames first.
QPoint settled(QQuickItem *item) {
    // A row's tray still opening clips its body: a click on a control half inside it falls through to the row under it
    // (the Providers key field caught a row header in about half the runs). Wait until no row around the item animates.
    for (QQuickItem *up = item->parentItem(); up; up = up->parentItem())
        if (up->property("animating").isValid())
            for (int i = 0; i < 200 && up->property("animating").toBool(); ++i)
                QTest::qWait(10);
    QPoint at = centerOf(item);
    for (int still = 0, i = 0; still < 5 && i < 50; ++i) {
        QTest::qWait(10);
        const QPoint now = centerOf(item);
        still = now == at ? still + 1 : 0;
        at = now;
    }
    return at;
}

// Scrolls the page that holds `item` until all of it shows, as a person scrolls to a control
// below the fold. Where the fold falls depends on the fonts: CI's Noto Sans makes the pages
// taller than the sans of a desktop, so a row that shows here can be under the fold there.
// Says whether it scrolled.
bool scrollIntoView(QQuickItem *item) {
    QQuickItem *view = item->parentItem();
    while (view && !view->inherits("QQuickFlickable"))
        view = view->parentItem();
    if (!view)
        return false;
    const QRectF in = item->mapRectToItem(view, QRectF(0, 0, item->width(), item->height()));
    qreal y = view->property("contentY").toReal();
    if (in.bottom() > view->height())
        y += in.bottom() - view->height();
    else if (in.top() < 0)
        y += in.top();
    else
        return false;
    const qreal most = qMax(0.0, view->property("contentHeight").toReal() - view->height());
    view->setProperty("contentY", qBound(0.0, y, most));
    return true;
}

// Clicks an item where it settles, scrolled into view first.
void click(App &app, QQuickItem *item) {
    QPoint at = settled(item);
    if (scrollIntoView(item))
        at = settled(item);
    QTest::mouseClick(app.window, Qt::LeftButton, {}, at);
}

// Types `text` into a field of the panel and presses Enter.
void type(App &app, QQuickItem *field, const QString &text) {
    click(app, field);
    QTest::keySequence(app.window, QKeySequence::SelectAll);
    QTest::keyClick(app.window, Qt::Key_Backspace);
    for (const QChar c : text)
        QTest::keyClick(app.window, c.toLatin1());
    QTest::keyClick(app.window, Qt::Key_Return);
}

// True once the disclosure row `name` is open and its body has finished growing (a click on its controls before that lands on the clip).
bool openAndGrown(QQuickWindow *window, const QString &name) {
    QQuickItem *row = find(window, name);
    return row && row->property("expanded").toBool() && !row->property("animating").toBool()
           && qAbs(row->property("shown").toReal() - row->property("bodyHeight").toReal()) < 0.5;
}

// Opens a row of the Folders page (a KitDisclosureRow) by a click on its header; one open at a time, so the one before shuts.
void openFolderRow(App &app, const QString &key) {
    QQuickItem *row = NEED(QStringLiteral("folderRow-") + key);
    click(app, row->property("header").value<QQuickItem *>());
    QTRY_VERIFY(row->property("expanded").toBool());
    QTRY_VERIFY(openAndGrown(app.window, QStringLiteral("folderRow-") + key));
}

} // namespace

class TestSettingsPanel : public QObject {
    Q_OBJECT

    QTemporaryDir m_config;

private slots:
    void initTestCase() {
        qputenv("XDG_CONFIG_HOME", m_config.filePath("config").toUtf8());
    }

    void ctrlCommaOpensItAndEscClosesIt() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        QTest::keyClick(app.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(panelOpen(app.window));
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!panelOpen(app.window));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The window by keys alone (#464, the owner's keyboard rule): opening puts the focus on the current page, Tab walks the page list and
    // then the page's controls in reading order, Space flips a switch, Escape closes and the focus goes back to what had it.
    void theWindowWorksByKeysAlone() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.canvas->forceActiveFocus();
        QTRY_VERIFY(app.canvas->hasActiveFocus());
        QQuickItem *before = app.window->activeFocusItem();
        QVERIFY(!app.canvas->property("hoverMagnifier").toBool());
        QTest::keyClick(app.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(panelOpen(app.window));
        QTRY_VERIFY(NEED("settingsPage-general")->hasActiveFocus());
        // Down moves in the page list and opens that page; Up comes back.
        QTest::keyClick(app.window, Qt::Key_Down);
        QTRY_COMPARE(app.window->findChild<QObject *>("settingsPanel")->property("page").toString(), QStringLiteral("keymap"));
        NEED("settingsPage-keymap")->forceActiveFocus();
        QTest::keyClick(app.window, Qt::Key_Up);
        QTRY_COMPARE(app.window->findChild<QObject *>("settingsPanel")->property("page").toString(), QStringLiteral("general"));
        // Tab: out of the list into the page, the kit's ring on each, until the magnify switch; Space flips it.
        QStringList order;
        for (int i = 0; i < 60; ++i) {
            QTest::keyClick(app.window, Qt::Key_Tab);
            QQuickItem *focused = app.window->activeFocusItem();
            QVERIFY(focused);
            QQuickItem *named = focused;
            while (named && named->objectName().isEmpty())
                named = named->parentItem();
            order << (named ? named->objectName() : QString());
            if (named && named->objectName() == "hoverMagnifier")
                break;
        }
        QVERIFY2(order.last() == "hoverMagnifier", qPrintable(order.join(',')));
        QVERIFY2(order.indexOf("navigation-legacy") < 0 || order.indexOf("navigation-legacy") < order.size() - 1, qPrintable(order.join(',')));
        QTest::keyClick(app.window, Qt::Key_Space);
        QTRY_VERIFY(app.canvas->property("hoverMagnifier").toBool());
        QVERIFY(fugue::SettingsModel(app.settings.path()).hoverMagnifier());
        // Escape closes it and the focus is where it was.
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!panelOpen(app.window));
        QTRY_COMPARE(app.window->activeFocusItem(), before);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // Settings > Cache (#141): the command "Clear image preview cache" opens the page with the
    // question for the previews; nothing goes before the yes, and a no keeps everything.
    void clearingTheImagePreviewsAsksFirst() {
        const QString file = fugue::thumbnailsDir() + "/probe-512.png";
        QDir().mkpath(fugue::thumbnailsDir());
        QFile probe(file);
        QVERIFY(probe.open(QIODevice::WriteOnly));
        probe.write(QByteArray(1000, 'x'));
        probe.close();
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("cache.clear-previews");
        QTRY_VERIFY(panelOpen(app.window));
        NEED("cacheQuestion");
        QTRY_VERIFY(NEED("cacheQuestionDetail")->property("text").toString().contains("Nothing is lost for good"));
        // The safe answer is the highlighted one and comes first; Clear is the danger tint, last (the cohesion audit's D8).
        QVERIFY(NEED("cacheNo")->property("highlighted").toBool());
        QVERIFY(!NEED("cacheYes")->property("highlighted").toBool());
        QVERIFY(NEED("cacheYes")->property("danger").toBool());
        QVERIFY(NEED("cacheNo")->mapToScene({0, 0}).x() < NEED("cacheYes")->mapToScene({0, 0}).x());
        click(app, NEED("cacheNo"));
        QTRY_VERIFY(!find(app.window, "cacheQuestion"));
        QVERIFY(QFile::exists(file));
        // Asked again, the yes clears it, and the page says how much.
        app.commands.trigger("cache.clear-previews");
        click(app, NEED("cacheYes"));
        QTRY_VERIFY(!QFile::exists(file));
        QTRY_VERIFY(NEED("cacheMessage")->property("text").toString().contains("Cleared"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // Clear all (spec 10.6): one button beside the total, off while there is nothing to clear;
    // it asks first, with the total and what is lost, and the yes clears every kind.
    void clearAllAsksFirstAndClearsEveryKind() {
        QDir(fugue::thumbnailsDir()).removeRecursively();
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("cache.clear-previews");
        QTRY_VERIFY(panelOpen(app.window));
        NEED("cacheQuestion"); // the previews' question, shown by the command
        click(app, NEED("cacheNo"));
        QQuickItem *clearAll = NEED("cacheClearAll");
        QTRY_VERIFY(!clearAll->property("enabled").toBool()); // nothing there yet (and not while measuring)
        QVERIFY(QFile::exists(fugue::thumbnailsDir()) || QDir().mkpath(fugue::thumbnailsDir()));
        const QString file = fugue::thumbnailsDir() + "/probe-all-512.png";
        QFile probe(file);
        QVERIFY(probe.open(QIODevice::WriteOnly));
        probe.write(QByteArray(1000, 'x'));
        probe.close();
        // Something to clear: measured again when the page is made again.
        app.commands.trigger("cache.clear-previews");
        click(app, NEED("cacheNo"));
        QQuickItem *button = NEED("cacheClearAll");
        QTRY_VERIFY(button->property("enabled").toBool());
        QVERIFY(button->height() >= 28);
        click(app, button);
        NEED("cacheQuestion");
        const QString detail = NEED("cacheQuestionDetail")->property("text").toString();
        QVERIFY(detail.contains("run again"));
        QVERIFY(detail.contains("history of past runs"));
        QVERIFY(detail.contains("Pictures on the canvas"));
        // A no keeps everything.
        click(app, NEED("cacheNo"));
        QTRY_VERIFY(!find(app.window, "cacheQuestion"));
        QVERIFY(QFile::exists(file));
        // The yes clears it, and the page says how much.
        click(app, NEED("cacheClearAll"));
        click(app, NEED("cacheYes"));
        QTRY_VERIFY(!QFile::exists(file));
        QTRY_VERIFY(NEED("cacheMessage")->property("text").toString().contains("everything cached"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void theCacheLimitsAreChoicesThatPersist() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("cache.clear-previews");
        QTRY_VERIFY(panelOpen(app.window));
        click(app, NEED("cacheResults-5"));
        QTRY_COMPARE(fugue::SettingsModel(app.settings.path()).cacheResultsGb(), 5.0);
        click(app, NEED("cacheThumbnails-0"));
        QTRY_COMPARE(fugue::SettingsModel(app.settings.path()).cacheThumbnailsGb(), 0.0);
        click(app, NEED("runsKept-50")); // below the fold of the page: click() scrolls to it
        QTRY_COMPARE(fugue::SettingsModel(app.settings.path()).runsKept(), 50);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void navigationChangesLiveAndPersists() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        QCOMPARE(app.canvas->property("navigation").toString(), QStringLiteral("legacy"));
        app.commands.trigger("app.settings");
        QTRY_VERIFY(panelOpen(app.window));
        click(app, NEED("navigation-standard"));
        QTRY_COMPARE(app.canvas->property("navigation").toString(), QStringLiteral("standard"));
        // A model made from the file, as the next start makes it, has it.
        fugue::SettingsModel again(app.settings.path());
        QCOMPARE(again.navigation(), QStringLiteral("standard"));
        click(app, NEED("navigation-legacy"));
        QTRY_COMPARE(app.canvas->property("navigation").toString(), QStringLiteral("legacy"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // General > Magnify small nodes on hover (#123): off by default, the switch turns it on and
    // off live and the file keeps it.
    void theHoverMagnifierSwitchChangesLiveAndPersists() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        QVERIFY(!app.canvas->property("hoverMagnifier").toBool());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(panelOpen(app.window));
        QQuickItem *toggle = NEED("hoverMagnifier");
        QVERIFY(!toggle->property("on").toBool());
        click(app, toggle);
        QTRY_VERIFY(app.canvas->property("hoverMagnifier").toBool());
        QVERIFY(fugue::SettingsModel(app.settings.path()).hoverMagnifier());
        click(app, toggle);
        QTRY_VERIFY(!app.canvas->property("hoverMagnifier").toBool());
        QVERIFY(!fugue::SettingsModel(app.settings.path()).hoverMagnifier());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // General > Reopen tabs at start (#212): on by default; the switch turns it off and on and the file keeps it.
    void theRestoreTabsSwitchPersists() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(panelOpen(app.window));
        QQuickItem *toggle = NEED("restoreTabs");
        QVERIFY(toggle->property("on").toBool());
        click(app, toggle);
        QTRY_VERIFY(!fugue::SettingsModel(app.settings.path()).restoreTabs());
        click(app, toggle);
        QTRY_VERIFY(fugue::SettingsModel(app.settings.path()).restoreTabs());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // Theme > Look > Follow Omarchy's rounding (#467, replacing General > Corner radius, #63): the Corners slider starts from Omarchy's
    // rounding (none here: square) instead of 8 px; the canvas redraws at once and the file keeps it. The old General row is gone.
    void theCornersFollowOmarchyOptionChangesLiveAndPersists() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        const auto corner = [&] { return app.theme.look()->property("corner").toInt(); };
        QCOMPARE(corner(), 8);
        app.commands.trigger("app.settings");
        QTRY_VERIFY(panelOpen(app.window));
        QVERIFY(!find(app.window, "cornerValue")); // the old General row
        click(app, NEED("settingsPage-theme"));
        QQuickItem *toggle = NEED("lookCornersOmarchy");
        QVERIFY(!toggle->property("checked").toBool());
        click(app, toggle);
        QTRY_COMPARE(corner(), 0);
        QTRY_VERIFY(fugue::SettingsModel(app.settings.path()).lookCornersOmarchy());
        click(app, toggle);
        QTRY_COMPARE(corner(), 8);
        QTRY_VERIFY(!fugue::SettingsModel(app.settings.path()).lookCornersOmarchy());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The performance budget (docs/canvas-look.md 20.17, #467): Settings, settled on its Theme page (sliders, switches, choosers), swaps
    // no frame, in the Calm and the Flat look.
private:
    void idleSettingsWindowDoesNotRedraw(const QString &preset) {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        QCOMPARE(app.settings.applyLookPreset(preset), QString());
        QElapsedTimer opened;
        opened.start();
        app.commands.trigger("app.settings");
        QTRY_VERIFY(panelOpen(app.window));
        click(app, NEED("settingsPage-theme"));
        qInfo() << "Settings' first frame after open," << preset << ":" << opened.elapsed() << "ms";
        app.window->contentItem()->forceActiveFocus();
        QTest::mouseMove(app.window, QPoint(5, 5));
        int frames = 0;
        const auto connection = connect(app.window, &QQuickWindow::frameSwapped, this, [&frames] { ++frames; });
        bool quiet = false;
        for (int i = 0; i < 20 && !quiet; ++i) {
            frames = 0;
            QTest::qWait(500);
            quiet = frames == 0;
        }
        QVERIFY2(quiet, "Settings never stopped drawing");
        QTest::qWait(600);
        disconnect(connection);
        QCOMPARE(frames, 0);
    }

private slots:
    // One function per look (not a data row), so the two are separate shards.
    void anIdleSettingsWindowDoesNotRedrawCalm() { idleSettingsWindowDoesNotRedraw("calm"); }
    void anIdleSettingsWindowDoesNotRedrawFlat() { idleSettingsWindowDoesNotRedraw("flat"); }

    // The page list is alphabetical by title, opens on General, and Up and Down walk it in that order.
    void thePagesAreAlphabeticalAndOpenOnGeneral() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(panelOpen(app.window));
        QObject *panel = app.window->findChild<QObject *>("settingsPanel");
        QCOMPARE(panel->property("page").toString(), QStringLiteral("general"));
        QStringList ids;
        for (const QVariant &page : panel->property("pages").toList())
            ids << page.toMap().value("id").toString();
        QCOMPARE(ids, (QStringList{"cache", "folders", "general", "keymap", "packs", "providers", "run", "theme"}));
        QQuickItem *cache = NEED("settingsPage-cache");
        QVERIFY(cache->mapToScene(QPointF(0, 0)).y() < NEED("settingsPage-folders")->mapToScene(QPointF(0, 0)).y());
        click(app, NEED("settingsPage-general"));
        NEED("settingsPage-general")->forceActiveFocus();
        QTest::keyClick(app.window, Qt::Key_Down);
        QTRY_COMPARE(panel->property("page").toString(), QStringLiteral("keymap"));
        NEED("settingsPage-keymap")->forceActiveFocus();
        QTest::keyClick(app.window, Qt::Key_Up);
        QTRY_COMPARE(panel->property("page").toString(), QStringLiteral("general"));
    }

    void aTypedFolderIsCheckedAndPersists() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(panelOpen(app.window));
        click(app, NEED("settingsPage-folders"));
        openFolderRow(app, "output_folder");
        QQuickItem *output = NEED("output_folder");
        type(app, output, "not/absolute");
        QTRY_VERIFY(find(app.window, "settingsError"));
        QVERIFY(fugue::SettingsModel(app.settings.path()).outputFolderIsDefault());
        type(app, output, "~/Art/Fugue");
        QTRY_COMPARE(app.settings.outputFolder(), QStringLiteral("~/Art/Fugue"));
        QCOMPARE(fugue::SettingsModel(app.settings.path()).outputFolder(), QStringLiteral("~/Art/Fugue"));
        openFolderRow(app, "model_paths");
        type(app, NEED("model_paths-add"), "/srv/models");
        QTRY_COMPARE(fugue::SettingsModel(app.settings.path()).modelPaths(), QStringList{"/srv/models"});
        click(app, NEED("model_paths-remove-0"));
        QTRY_VERIFY(fugue::SettingsModel(app.settings.path()).modelPaths().isEmpty());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // Choose… opens the folder dialog. It once called the callback instead of the dialog (a line starting
    // with "(" continued the one above), which warned "Property 'open' of object false is not a function".
    void chooseOpensTheFolderDialog() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(panelOpen(app.window));
        click(app, NEED("settingsPage-folders"));
        openFolderRow(app, "output_folder");
        click(app, NEED("output_folder-choose"));
        QTRY_VERIFY(app.window->findChild<QObject *>("settingsFolderDialog"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #86: an extra model folder says what it holds: what its files say, or a kind set here.
    void aModelFolderShowsWhatItHoldsAndTakesAKind() {
        QTemporaryDir loras;
        const QByteArray json = "{\"x.lora_A.weight\": {\"dtype\": \"F16\", \"shape\": [4, 4], \"data_offsets\": [0, 0]}}";
        QByteArray header;
        for (int i = 0; i < 8; ++i)
            header.append(char((quint64(json.size()) >> (8 * i)) & 0xff));
        for (const char *name : {"a.safetensors", "b.safetensors"}) {
            QFile file(loras.filePath(QString::fromLatin1(name)));
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write(header + json);
        }
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(panelOpen(app.window));
        click(app, NEED("settingsPage-folders"));
        openFolderRow(app, "model_paths");
        type(app, NEED("model_paths-add"), loras.path());
        QTRY_COMPARE(fugue::SettingsModel(app.settings.path()).modelPaths(), QStringList{loras.path()});
        QTRY_COMPARE(NEED("model_paths-found-0")->property("text").toString(), QStringLiteral("Found: LoRAs"));
        click(app, NEED("model_paths-holds-0-fugue/vae"));
        QTRY_COMPARE(fugue::SettingsModel(app.settings.path()).modelFolderKind(loras.path()), QStringLiteral("fugue/vae"));
        QTRY_VERIFY(!find(app.window, "model_paths-found-0")); // a set kind needs no finding: hidden
        click(app, NEED("model_paths-holds-0-"));
        QTRY_VERIFY(fugue::SettingsModel(app.settings.path()).modelFolderKind(loras.path()).isEmpty());
        click(app, NEED("model_paths-holds-0-layout"));
        QTRY_COMPARE(fugue::SettingsModel(app.settings.path()).modelFolderKind(loras.path()), QStringLiteral("layout"));
        click(app, NEED("model_paths-remove-0")); // its kind goes with it
        QTRY_VERIFY(fugue::SettingsModel(app.settings.path()).modelPaths().isEmpty());
        QTRY_VERIFY(fugue::SettingsModel(app.settings.path()).modelFolderKind(loras.path()).isEmpty());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void runOptionsReachNewNodes() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(panelOpen(app.window));
        click(app, NEED("settingsPage-run"));
        click(app, NEED("newSeed-fixed"));
        click(app, NEED("embed-none"));
        QTRY_COMPARE(fugue::SettingsModel(app.settings.path()).embedWorkflow(), QStringLiteral("none"));
        QCOMPARE(fugue::SettingsModel(app.settings.path()).newSeed(), QStringLiteral("fixed"));
        const QString seeded = app.model.addNode("fugue/generate-image", 0, 0);
        QCOMPARE(app.model.document().graph.nodes.value(seeded).inputs.value("seed").kind(),
                 fugue::InputValue::Kind::Literal);
        const QString saver = app.model.addNode("fugue/save-image", 0, 0);
        QCOMPARE(app.model.document().graph.nodes.value(saver).inputs.value("embed").literal(), QJsonValue("none"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void providersPageShowsDefaultsAndKeepsKeysHidden() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        const QString providers = app.settings.providersPath();
        QVERIFY(providers.startsWith(app.dir.path()));
        app.commands.trigger("app.settings");
        QTRY_VERIFY(panelOpen(app.window));
        click(app, NEED("settingsPage-providers"));
        NEED("providerRow-0");
        QVERIFY(!find(app.window, "providerKey-0")); // the rows are shut: one line each
        click(app, NEED("providerRow-0"));
        NEED("providerDefault-0");
        QVERIFY(!QFile::exists(providers));
        type(app, NEED("providerKey-0"), "sk-hidden-123");
        QTRY_VERIFY(QFile::exists(providers));
        QCOMPARE(fugue::loadProviderInstances(providers).value().first().key, QStringLiteral("sk-hidden-123"));
        QTRY_VERIFY(!find(app.window, "providerDefault-0")); // saved now
        NEED("providerKeyClear-0");
        // The field never shows the key, and nothing in the panel's model holds it. (The
        // rows are made again from the new list, so the field is found again.)
        const QList<QObject *> inputs = NEED("providerKey-0")->findChildren<QObject *>();
        for (QObject *child : inputs)
            QVERIFY(!child->property("text").toString().contains("sk-hidden"));
        QVERIFY(!QJsonDocument::fromVariant(app.settings.providers()).toJson().contains("sk-hidden"));
        type(app, NEED("providerAddress-0"), "nonsense address");
        QTRY_VERIFY(find(app.window, "settingsError"));
        QCOMPARE(fugue::loadProviderInstances(providers).value().first().address, QString());
        click(app, NEED("providerEnabled-0"));
        QTRY_COMPARE(fugue::loadProviderInstances(providers).value().first().enabled, false);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The search and the catalogue, by keyboard alone: typing filters the list and opens the catalogue (a query nothing answers says so and
    // offers to clear it), Down goes to the first match, Enter on its Add adds fal.ai, its row opens, the focus lands in its key field,
    // and what is typed there shows as dots.
    void theSearchFiltersAndAddingAServiceFocusesTheMaskedKey() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(panelOpen(app.window));
        click(app, NEED("settingsPage-providers"));
        QVERIFY(!find(app.window, "providerAddService")); // the dropdown is gone: the catalogue is a row
        QQuickItem *search = NEED("providerSearch");
        QVERIFY(!find(app.window, "providerPreset-fal")); // the catalogue starts shut
        QQuickItem *input = search->findChild<QQuickItem *>("providerSearchInput");
        QVERIFY(input);
        QMetaObject::invokeMethod(search, "focusField");
        input->setProperty("text", "xyz");
        QTRY_VERIFY(find(app.window, "providerNoMatch"));
        QVERIFY(find(app.window, "providerClearSearch"));
        QVERIFY(!find(app.window, "providerCatalogue")); // nothing anywhere: the catalogue steps aside
        click(app, NEED("providerClearSearch"));
        QTRY_VERIFY(find(app.window, "providerRow-0"));
        QVERIFY(!find(app.window, "providerNoMatch"));
        QMetaObject::invokeMethod(search, "focusField");
        for (const QChar c : QStringLiteral("fal"))
            QTest::keyClick(app.window, c.toLatin1());
        QTRY_VERIFY(find(app.window, "providerPreset-fal")); // typing opens the catalogue and filters it
        QVERIFY(!find(app.window, "providerPreset-openai"));
        QVERIFY(find(app.window, "providerNoMatch")); // none of the services on the list match
        QVERIFY(!find(app.window, "providerRow-0")); // and the list is filtered too
        QTest::keyClick(app.window, Qt::Key_Down);
        QQuickItem *chip = NEED("providerPresetAdd-fal");
        QTRY_VERIFY(app.window->activeFocusItem() == chip);
        const int before = app.settings.providers().size();
        QTest::keyClick(app.window, Qt::Key_Return);
        const int fal = app.settings.providers().size() - 1;
        QCOMPARE(fal, before);
        QCOMPARE(app.settings.providers().last().toMap().value("name").toString(), QStringLiteral("fal.ai"));
        QQuickItem *key = NEED(QStringLiteral("providerKey-%1").arg(fal));
        QTRY_VERIFY(app.window->activeFocusItem() && key->isAncestorOf(app.window->activeFocusItem()));
        QVERIFY(find(app.window, QStringLiteral("providerPrivacy-%1").arg(fal)));
        QCOMPARE(input->property("text").toString(), QString()); // the search cleared
        QTRY_VERIFY(!find(app.window, "providerPreset-fal")); // and the catalogue shut
        for (const QChar c : QStringLiteral("sk-abc"))
            QTest::keyClick(app.window, c.toLatin1());
        QCOMPARE(app.window->activeFocusItem()->property("echoMode").toInt(), 2 /* TextInput.Password */);
        // With a filter on, moving is off and Enter in the search never adds.
        QMetaObject::invokeMethod(search, "focusField");
        input->setProperty("text", "fal");
        QTRY_VERIFY(!find(app.window, "providerRow-0"));
        QTest::keyClick(app.window, Qt::Key_Return);
        QCOMPARE(app.settings.providers().size(), before + 1);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The rows by keys alone, and the two fixed bugs. Down from the search, End, Enter opens, Down goes on to "Add a service", Alt+Up moves
    // the service (its open row and the focus go with it, Advanced too: the page keeps its state by name), Tab goes to its switch and into
    // its body, Escape closes the row with the focus on its header and then closes Settings. A switch flipped by keyboard keeps the
    // focus although the rows are made again.
    void theRowsWorkByKeysAndKeepTheirStateByName() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        QCOMPARE(app.settings.addPreset("fal"), QString());
        const int fal = app.settings.providers().size() - 1;
        QVERIFY(fal >= 1);
        app.commands.trigger("app.settings");
        QTRY_VERIFY(panelOpen(app.window));
        click(app, NEED("settingsPage-providers"));
        const auto header = [&](int n) { return NEED(QStringLiteral("providerRow-%1").arg(n))->property("header").value<QQuickItem *>(); };
        QVERIFY(!header(fal)->activeFocusOnTab()); // roving: only the first row's header is a Tab stop
        QVERIFY(header(0)->activeFocusOnTab());
        // The bug of the keyboard switch: Space flips it, the rows are made again, the focus is still on it.
        NEED("providerEnabled-0")->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(app.window, Qt::Key_Space);
        QTRY_COMPARE(fugue::loadProviderInstances(app.settings.providersPath()).value().first().enabled, false);
        QTRY_VERIFY(app.window->activeFocusItem() == find(app.window, "providerEnabled-0"));
        QTest::keyClick(app.window, Qt::Key_Space); // and again: it still has it
        QTRY_COMPARE(fugue::loadProviderInstances(app.settings.providersPath()).value().first().enabled, true);
        QTRY_VERIFY(app.window->activeFocusItem() == find(app.window, "providerEnabled-0"));
        // Down, End, Enter.
        QMetaObject::invokeMethod(NEED("providerSearch"), "focusField");
        QTest::keyClick(app.window, Qt::Key_Down);
        QTRY_VERIFY(app.window->activeFocusItem() == header(0));
        QTest::keyClick(app.window, Qt::Key_End);
        QTRY_VERIFY(app.window->activeFocusItem() == header(fal));
        QTest::keyClick(app.window, Qt::Key_Return);
        QTRY_VERIFY(find(app.window, QStringLiteral("providerBody-%1").arg(fal)));
        QTest::keyClick(app.window, Qt::Key_Down); // Down from the last header goes on to "Add a service"
        QTRY_VERIFY(app.window->activeFocusItem() == NEED("providerCatalogue")->property("header").value<QQuickItem *>());
        QTest::keyClick(app.window, Qt::Key_Up);
        QTRY_VERIFY(app.window->activeFocusItem() == header(fal));
        // The bug of Advanced by place: open for fal.ai, then move fal.ai up.
        QTest::qWait(300); // the body grows over 160 ms
        test_support::grab(app.window); // a grab polishes the layout: the chip is where it will be clicked
        QVERIFY(!find(app.window, QStringLiteral("providerName-%1").arg(fal))); // a cloud service keeps its name under Advanced
        click(app, NEED(QStringLiteral("providerAdvanced-%1").arg(fal)));
        NEED(QStringLiteral("providerName-%1").arg(fal));
        header(fal)->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(app.window, Qt::Key_Up, Qt::AltModifier);
        QTRY_COMPARE(app.settings.providers().at(fal - 1).toMap().value("name").toString(), QStringLiteral("fal.ai"));
        QTRY_VERIFY(app.window->activeFocusItem() == header(fal - 1)); // the focus stayed with the service
        QVERIFY(find(app.window, QStringLiteral("providerBody-%1").arg(fal - 1))); // and so did its open row
        NEED(QStringLiteral("providerName-%1").arg(fal - 1)); // and its Advanced
        QVERIFY(!find(app.window, QStringLiteral("providerBody-%1").arg(fal)));
        // Opening the row that took its old place closes this one (one at a time).
        header(fal)->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(app.window, Qt::Key_Return);
        QTRY_VERIFY(!find(app.window, QStringLiteral("providerBody-%1").arg(fal - 1)));
        NEED(QStringLiteral("providerBody-%1").arg(fal));
        // Back to fal.ai: Tab to its switch, then into its body; Escape closes the row, then Settings.
        header(fal - 1)->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(app.window, Qt::Key_Return);
        QTRY_VERIFY(find(app.window, QStringLiteral("providerBody-%1").arg(fal - 1)));
        QTest::keyClick(app.window, Qt::Key_Tab);
        QCOMPARE(app.window->activeFocusItem(), NEED(QStringLiteral("providerEnabled-%1").arg(fal - 1)));
        QTest::keyClick(app.window, Qt::Key_Tab);
        QTRY_VERIFY(NEED(QStringLiteral("providerKey-%1").arg(fal - 1))->isAncestorOf(app.window->activeFocusItem()));
        QTest::keyClick(app.window, Qt::Key_Escape); // one layer per press: the row, with the focus on its header
        QTRY_VERIFY(!find(app.window, QStringLiteral("providerBody-%1").arg(fal - 1)));
        QTRY_VERIFY(app.window->activeFocusItem() == header(fal - 1));
        QVERIFY(panelOpen(app.window));
        // Removing a service with no key stored needs no question; the focus goes to the next header (the previous, when it was the last).
        QTest::keyClick(app.window, Qt::Key_Return);
        QTRY_VERIFY(find(app.window, QStringLiteral("providerBody-%1").arg(fal - 1)));
        QTest::qWait(300);
        test_support::grab(app.window);
        click(app, NEED(QStringLiteral("providerRemove-%1").arg(fal - 1)));
        QTRY_COMPARE(app.settings.providers().size(), fal);
        QTRY_VERIFY(app.window->activeFocusItem() == header(fal - 1));
        QTest::keyClick(app.window, Qt::Key_Escape); // closed: Escape is the panel's
        QTRY_VERIFY(!panelOpen(app.window));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void keymapPageOpensTheFileAndShowsItsProblems() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        const QString keymap = fugue::CommandRegistry::keymapPath();
        QVERIFY(keymap.startsWith(m_config.path()));
        QFile::remove(keymap);
        app.commands.trigger("app.settings");
        QTRY_VERIFY(panelOpen(app.window));
        click(app, NEED("settingsPage-keymap"));
        click(app, NEED("keymapOpen"));
        QTRY_COMPARE(app.openedUrls.size(), 1);
        QCOMPARE(app.openedUrls.first(), QUrl::fromLocalFile(keymap));
        QVERIFY(QFile::exists(keymap)); // an empty diff to start from
        QFile file(keymap);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(R"({"add": [{"command": "no.such.command", "key": "F7"}]})");
        file.close();
        click(app, NEED("keymapReload"));
        QTRY_VERIFY(!app.commands.problems().isEmpty());
        QFile::remove(keymap);
        app.commands.loadKeymap(keymap);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void everyPageOpensWithoutWarnings() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(panelOpen(app.window));
        for (const QString &page : QStringList{"general", "folders", "run", "providers", "keymap", "theme"}) {
            click(app, NEED("settingsPage-" + page));
            QTest::qWait(20);
        }
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // A page taller than the window shows the bar over its right edge: no text runs under it, and the
    // wheel and the thumb scroll the page. At least one page overflows in a short window.
    void aTallPageKeepsItsContentClearOfTheScrollBar() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.window->resize(app.window->width(), 420);
        app.commands.trigger("app.settings");
        QTRY_VERIFY(panelOpen(app.window));
        int overflowing = 0;
        for (const QString &index : QStringList{"general", "folders", "run", "providers", "keymap", "theme"}) {
            click(app, NEED("settingsPage-" + index));
            QTest::qWait(60);
            QQuickItem *page = nullptr;
            for (QQuickItem *flick : app.window->contentItem()->findChildren<QQuickItem *>())
                if (flick->property("contentHeight").isValid() && scroll_checks::barOf(flick) && flick->isVisible())
                    page = flick;
            QVERIFY(page);
            QCOMPARE(page->property("contentY").toReal(), 0.0); // the page before was scrolled; this one starts at its top
            QQuickItem *bar = scroll_checks::barOf(page);
            if (!bar->isVisible())
                continue;
            ++overflowing;
            const QString under = scroll_checks::contentUnderBar(page, bar);
            QVERIFY2(under.isEmpty(), qPrintable(QStringLiteral("page %1: %2").arg(index, under)));
            const QString failed = scroll_checks::scrollsByWheelAndThumb(app.window, page);
            QVERIFY2(failed.isEmpty(), qPrintable(QStringLiteral("page %1: %2").arg(index, failed)));
            page->setProperty("contentY", page->property("contentHeight").toReal() - page->height()); // left at its foot
        }
        QVERIFY(overflowing > 0);
    }

    // FUGUE_SETTINGS_SHOTS=<dir> [FUGUE_SHOT_THEME=<omarchy theme>] [FUGUE_SHOT_LOOK="preset=flat"] [QT_QUICK_BACKEND=rhi]: pages as PNGs, to look at,
    // at the two sizes of the owner's checks (one theme and look per process).
    void screenshots() {
        const QString out = qEnvironmentVariable("FUGUE_SETTINGS_SHOTS");
        if (out.isEmpty())
            QSKIP("Set FUGUE_SETTINGS_SHOTS to a folder to write the pages there.");
        QDir().mkpath(out);
        App app(load(emptyDoc), {}, Look{qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("tokyo-night")), 12});
        QVERIFY(app.open());
        for (const QString &part : qEnvironmentVariable("FUGUE_SHOT_LOOK").split(';', Qt::SkipEmptyParts)) {
            const QStringList kv = part.split('=');
            QVERIFY(kv.size() == 2);
            QCOMPARE(kv[0] == "preset" ? app.settings.applyLookPreset(kv[1]) : app.settings.set(kv[0], kv[1].toDouble()), QString());
        }
        QCOMPARE(app.settings.addPath("model_paths", "~/ComfyUI/models"), QString());
        QCOMPARE(app.settings.addProvider("omarchy"), QString());
        QCOMPARE(app.settings.setProviderField(1, "key", "k"), QString());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(panelOpen(app.window));
        for (const QSize size : {QSize(1888, 971), QSize(900, 700)}) {
            app.window->resize(size);
            for (const QString &page : QStringList{"general", "folders", "run", "providers", "keymap", "theme", "packs", "cache"}) {
                click(app, NEED("settingsPage-" + page));
                QTest::qWait(300);
                QVERIFY(test_support::grab(app.window).save(QStringLiteral("%1/settings-%2-%3x%4.png").arg(out, page).arg(size.width()).arg(size.height())));
                if (page == "general") { // the General page is longer than the window: also scrolled to Reopen tabs and Get new templates
                    QQuickItem *flickable = nullptr;
                    for (QQuickItem *flick : app.window->contentItem()->findChildren<QQuickItem *>())
                        if (flick->property("contentHeight").isValid() && scroll_checks::barOf(flick) && flick->isVisible())
                            flickable = flick;
                    QQuickItem *toggle = app.window->contentItem()->findChild<QQuickItem *>("restoreTabs");
                    QVERIFY(flickable && toggle);
                    auto *content = flickable->property("contentItem").value<QQuickItem *>();
                    flickable->setProperty("contentY", toggle->mapToItem(content, QPointF()).y() - 120);
                    QTRY_VERIFY(!flickable->property("moving").toBool());
                    QVERIFY(test_support::grab(app.window).save(QStringLiteral("%1/settings-general-scrolled-%2x%3.png").arg(out).arg(size.width()).arg(size.height())));
                }
            }
        }
    }

    // The RunPod rows (spec 8.12; one setup that ends in Start): with no key Start waits and says why; with a key the catalog loads by
    // itself, the cheapest GPU with 24 GB is chosen and marked, the budget and idle fields show their defaults, and Start is ready. Enter
    // on Start asks first, right there, with the focus on Cancel; Escape takes it back and nothing starts. A fake RunPod on loopback; no
    // pod is ever made. With FUGUE_SETTINGS_SHOTS the empty setup, the ready one, the question and a running pod are saved as pictures.
    void runpodRowsAskBeforeStarting() {
        struct Clean { // the pod this test records must not outlive it: a quit in another test would ask about it
            Clean() { QFile::remove(fugue::runPodStatePath()); }
            ~Clean() { QFile::remove(fugue::runPodStatePath()); }
        } clean;
        fugue::test::FakeHttpServer runpod;
        QVERIFY(runpod.listen());
        runpod.on("GET", "/v2/catalog/gpus?include=AVAILABILITY&product=POD&cloud=SECURE", [](const fugue::test::HttpRequest &) {
            return fugue::test::HttpResponse{200, realisticCatalog()};
        });
        runpod.on("GET", "/v2/pods/pod123", [](const fugue::test::HttpRequest &request) { // only the account of rpa_NEWKEY456 knows the pod
            return request.headers.value("authorization") == "Bearer rpa_NEWKEY456" ? fugue::test::HttpResponse{200, R"({"id":"pod123"})"}
                                                                                    : fugue::test::HttpResponse{404, R"({"detail":"pod not found"})"};
        });
        qputenv("FUGUE_RUNPOD_API", runpod.origin() + "/v2");
        App app(load(emptyDoc), {}, Look{qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("tokyo-night")), 12});
        QVERIFY(app.open());
        QCOMPARE(app.settings.addPreset("runpod"), QString());
        const int row = app.settings.providers().size() - 1;
        QCOMPARE(app.settings.providers().at(row).toMap().value("type").toString(), QString("runpod"));
        QCOMPARE(app.settings.providers().at(row).toMap().value("status").toString(), QString("needsKey"));
        const QString out = qEnvironmentVariable("FUGUE_SETTINGS_SHOTS");
        const QString tag = qEnvironmentVariable("FUGUE_SHOT_TAG", QStringLiteral("dark"));
        const auto shot = [&](const QString &name, QQuickItem *show = nullptr) {
            if (out.isEmpty())
                return;
            if (show)
                scrollIntoView(show);
            QDir().mkpath(out);
            QTest::qWait(500);
            QVERIFY(test_support::grab(app.window).save(QStringLiteral("%1/runpod-%2-%3.png").arg(out, name, tag)));
        };
        app.window->resize(1300, 1000);
        app.commands.trigger("app.settings");
        QTRY_VERIFY(panelOpen(app.window));
        click(app, NEED("settingsPage-providers"));
        const QString rowName = QStringLiteral("providerRow-%1").arg(row);
        click(app, NEED(rowName));
        QTRY_VERIFY(openAndGrown(app.window, rowName));
        QVERIFY(NEED("runpodStart")->property("dimmed").toBool()); // no key, and the row says so
        QVERIFY(NEED("runpodStartRow")->property("hint").toString().contains("key"));
        QCOMPARE(NEED("runpodBudget")->property("value").toString(), QString("2")); // the defaults are values, not hints
        QCOMPARE(NEED("runpodIdle")->property("value").toString(), QString("10"));
        QVERIFY(runpod.requestsTo("GET", "/v2/catalog/gpus?include=AVAILABILITY&product=POD&cloud=SECURE").isEmpty()); // nothing asked without a key
        shot("1-empty");
        shot("1-empty-end", NEED("runpodStart")); // the end of the setup: Start, and what it waits for

        // The key is all a person types: the catalog comes by itself and the cheapest available GPU with 24 GB is chosen, first; the
        // GPU row is one line (no list of 33 chips).
        QCOMPARE(app.settings.setProviderField(row, "key", "rpa_NOTAREALKEY123"), QString());
        QTRY_COMPARE(app.settings.providers().at(row).toMap().value("keySet").toBool(), true);
        QTRY_COMPARE(NEED("runpodGpus")->property("hint").toString(), QString("1. RTX A5000 24 GB · $0.29 per hour"));
        QTRY_VERIFY(!NEED("runpodStart")->property("dimmed").toBool());
        QVERIFY(NEED("runpodStartRow")->property("hint").toString().contains("RTX A5000 at $0.29 per hour"));
        QVERIFY(NEED("runpodStartRow")->property("hint").toString().contains("$2.00"));
        shot("2-ready", NEED("runpodStart"));

        // Change… opens the picker with the focus in the search, which filters as you type; Down goes into the table, Space ticks the
        // row (second in the order); Escape clears the search first; Enter is OK and writes the order.
        click(app, NEED("runpodGpusChange"));
        QQuickItem *search = NEED("runpodGpuSearch");
        QTRY_VERIFY(search->property("hasFocus").toBool());
        QQuickItem *table = NEED("runpodGpuTable");
        QCOMPARE(table->property("count").toInt(), 33);
        QTest::keyClick(app.window, Qt::Key_A);
        QTest::keyClick(app.window, Qt::Key_6);
        QTRY_COMPARE(table->property("count").toInt(), 1);
        shot("5-picker-search");
        QTest::keyClick(app.window, Qt::Key_Down);
        QTRY_VERIFY(table->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_Space);
        QTRY_COMPARE(app.settings.runpod()->picker()->chosenIds(), (QStringList{"NVIDIA RTX A5000", "NVIDIA RTX A6000"}));
        QTest::keyClick(app.window, Qt::Key_Escape); // clears the search, the picker stays
        QTRY_COMPARE(table->property("count").toInt(), 33);
        QVERIFY(find(app.window, "runpodGpuPickerCard"));
        click(app, NEED("runpodGpuVram-24"));
        QTRY_COMPARE(table->property("count").toInt(), 22);
        NEED("runpodGpuOrder")->forceActiveFocus(Qt::TabFocusReason); // Alt+Down moves the first back: the A6000 is tried first
        QTest::keyClick(app.window, Qt::Key_Down, Qt::AltModifier);
        QTRY_COMPARE(app.settings.runpod()->picker()->chosenIds(), (QStringList{"NVIDIA RTX A6000", "NVIDIA RTX A5000"}));
        app.settings.runpod()->picker()->move(0, 1); // and back, for the question below
        shot("6-picker");
        click(app, NEED("runpodGpuVram-48"));
        QTRY_COMPARE(table->property("count").toInt(), 14);
        shot("7-picker-48gb");
        search->setProperty("text", "");
        QMetaObject::invokeMethod(search, "focusField");
        QTest::keyClick(app.window, Qt::Key_Return);
        QTRY_VERIFY(!find(app.window, "runpodGpuPickerCard"));
        QTRY_COMPARE(NEED("runpodGpus")->property("hint").toString(), QString("1. RTX A5000 24 GB · 2. RTX A6000 48 GB · $0.29–$0.49 per hour"));
        // Cancel leaves the settings as they were.
        click(app, NEED("runpodGpusChange"));
        QTRY_VERIFY(NEED("runpodGpuSearch")->property("hasFocus").toBool());
        app.settings.runpod()->picker()->recommend(80);
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!find(app.window, "runpodGpuPickerCard"));
        QVERIFY(NEED("runpodGpus")->property("hint").toString().startsWith("1. RTX A5000"));

        // Enter on Start asks, with the focus on Cancel; Escape takes the question back.
        NEED("runpodStart")->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(app.window, Qt::Key_Return);
        QQuickItem *ask = NEED("runpodConfirm");
        QTRY_VERIFY(NEED("runpodConfirmCancel")->hasActiveFocus());
        QTRY_VERIFY(ask->property("hint").toString().contains("per second")); // after the catalog answered
        QVERIFY(ask->property("hint").toString().contains("RunPod"));
        QVERIFY(ask->property("hint").toString().contains("1. NVIDIA RTX A5000 (24 GB), $0.29 per hour"));
        QVERIFY(ask->property("hint").toString().contains("2. NVIDIA RTX A6000 (48 GB), $0.49 per hour"));
        QVERIFY(ask->property("hint").toString().contains("ended when it has cost $2.00"));
        QVERIFY(NEED("runpodGpusChange")->property("dimmed").toBool()); // the list it names stays as shown
        shot("3-confirm", ask);
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!find(app.window, "runpodConfirm"));
        QVERIFY(panelOpen(app.window)); // Escape answered the question, not the panel
        QVERIFY(runpod.requestsTo("POST", "/v2/pods").isEmpty()); // asked, and nothing was started
        click(app, NEED("runpodStart"));
        click(app, NEED("runpodConfirmCancel"));
        QTRY_VERIFY(!find(app.window, "runpodConfirm"));
        QVERIFY(runpod.requestsTo("POST", "/v2/pods").isEmpty());

        // The key is in the secrets file; providers.json has neither it nor an address.
        QFile saved(app.settings.providersPath());
        QVERIFY(saved.open(QIODevice::ReadOnly));
        const QByteArray text = saved.readAll();
        QVERIFY(!text.contains("NOTAREALKEY"));
        QVERIFY(text.contains("NVIDIA RTX A5000,NVIDIA RTX A6000"));
        QCOMPARE(fugue::RunPodSecrets().apiKey(), QString("rpa_NOTAREALKEY123"));

        // A pod that is up (as a restart finds it): the row says so, with its cost and Stop and Terminate.
        fugue::RunPodState up;
        up.state = "ready";
        up.podId = "pod123";
        up.gpuId = "NVIDIA GeForce RTX 4090";
        up.gpuName = "RTX 4090";
        up.pricePerHour = 0.69;
        up.startedAt = QDateTime::currentDateTimeUtc().addSecs(-12 * 60);
        up.lastActivity = QDateTime::currentDateTimeUtc().addSecs(-3 * 60);
        up.budgetUsd = 2;
        up.idleMinutes = 10;
        QJsonObject all;
        all.insert(app.settings.providers().at(row).toMap().value("name").toString(), up.toJson());
        QDir().mkpath(QFileInfo(fugue::runPodStatePath()).path());
        QVERIFY(fugue::writeJsonFile(fugue::runPodStatePath(), all).isEmpty());
        QTRY_VERIFY(find(app.window, "runpodStop"));
        QVERIFY(!find(app.window, "runpodStart"));
        QCOMPARE(app.settings.providers().at(row).toMap().value("statusText").toString(), QString("Pod running"));
        QTRY_VERIFY(NEED(QStringLiteral("providerKeyClear-%1").arg(row))->property("dimmed").toBool()); // clearing the key waits until the pod is stopped
        QVERIFY(NEED(QStringLiteral("providerKey-%1").arg(row))->isEnabled()); // a new one does not: it is checked against the pod first
        QVERIFY(NEED(QStringLiteral("providerRemove-%1").arg(row))->property("dimmed").toBool());
        QVERIFY(NEED("runpodGpusChange")->property("dimmed").toBool()); // and the GPUs
        QVERIFY(NEED("runpodGpusChange")->property("tip").toString().contains("Stop the pod"));
        shot("4-running", NEED("runpodProgress"));
        // A recorded pod holds its instance: no rename, no removal, no new key until it is stopped.
        QVERIFY(!app.settings.setProviderField(row, "name", "Other name").isEmpty());
        QVERIFY(!app.settings.setProviderField(row, "key", "rpa_another").isEmpty());
        QVERIFY(!app.settings.removeProvider(row).isEmpty());
        QCOMPARE(fugue::RunPodSecrets().apiKey(), QString("rpa_NOTAREALKEY123"));
        // Typing a new key in the field: RunPod is asked for the pod with it. A key it does not know the pod for is refused (the panel says why,
        // the old key stays); one it does is saved.
        type(app, NEED(QStringLiteral("providerKey-%1").arg(row)), "rpa_OTHERACCOUNT");
        QTRY_VERIFY(app.settings.runpod()->keyChecking() || !runpod.requestsTo("GET", "/v2/pods/pod123").isEmpty());
        QTRY_VERIFY(NEED("settingsError")->property("text").toString().contains("can't see the running pod"));
        QCOMPARE(fugue::RunPodSecrets().apiKey(), QString("rpa_NOTAREALKEY123"));
        type(app, NEED(QStringLiteral("providerKey-%1").arg(row)), "rpa_NEWKEY456");
        QTRY_COMPARE(fugue::RunPodSecrets().apiKey(), QString("rpa_NEWKEY456"));
        QTRY_VERIFY(!find(app.window, "settingsError") || !find(app.window, "settingsError")->isVisible());
    }

    // RunPod's data centers (spec 8.12, listDataCenters): the row after GPU shows Any by default; Change… opens a picker that lists each data center
    // with its region and the stock of the chosen GPUs, Any first; a choice is the id in providers.json; the GPU picker then shows that data
    // center's stock, and its Refresh asks again keeping the choice and the search; a volume fixes the data center and offers only the ones that hold
    // volumes; a stored id RunPod does not list stays, with a warning. With FUGUE_SETTINGS_SHOTS the pickers are saved as pictures.
    void runpodDataCenterPicker() {
        struct Clean {
            Clean() { QFile::remove(fugue::runPodStatePath()); }
            ~Clean() { QFile::remove(fugue::runPodStatePath()); QVERIFY(fugue::RunPodSecrets().setApiKey("").isEmpty()); }
        } clean;
        QVERIFY(fugue::RunPodSecrets().setApiKey("").isEmpty()); // the test before this one left its key
        fugue::test::FakeHttpServer runpod;
        QVERIFY(runpod.listen());
        bool catalogDown = false;
        runpod.on("GET", "/v2/catalog/gpus?include=AVAILABILITY&product=POD&cloud=SECURE", [&](const fugue::test::HttpRequest &) {
            return catalogDown ? fugue::test::HttpResponse{503, R"({"detail":"try later"})"} : fugue::test::HttpResponse{200, realisticCatalog()};
        });
        runpod.on("GET", "/v2/catalog/datacenters?include=GPU_AVAILABILITY", [&](const fugue::test::HttpRequest &) {
            return catalogDown ? fugue::test::HttpResponse{503, R"({"detail":"try later"})"} : fugue::test::HttpResponse{200, R"({"dataCenters":[
                {"id":"US-KS-2","name":"US Kansas 2","region":"NORTH_AMERICA","globalNetwork":true,"networkVolumeTypes":["STANDARD","HIGH_PERFORMANCE"],"compliance":["SOC_2_TYPE_2"],
                 "gpuAvailability":[{"id":"NVIDIA RTX A5000","name":"RTX A5000","availability":"LOW"},{"id":"NVIDIA RTX A6000","name":"RTX A6000","availability":"MEDIUM"}]},
                {"id":"EU-RO-1","name":"EU Romania 1","region":"EUROPE","globalNetwork":false,"networkVolumeTypes":["STANDARD"],"compliance":["GDPR"],
                 "gpuAvailability":[{"id":"NVIDIA RTX A6000","name":"RTX A6000","availability":"HIGH"}]},
                {"id":"AP-JP-1","name":"Japan 1","region":"ASIA","globalNetwork":false,"networkVolumeTypes":[],"compliance":[],
                 "gpuAvailability":[{"id":"NVIDIA RTX A5000","name":"RTX A5000","availability":"HIGH"}]}]})"};
        });
        qputenv("FUGUE_RUNPOD_API", runpod.origin() + "/v2");
        App app(load(emptyDoc), {}, Look{qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("tokyo-night")), 12});
        QVERIFY(app.open());
        QCOMPARE(app.settings.addPreset("runpod"), QString());
        const int row = app.settings.providers().size() - 1;
        const QString out = qEnvironmentVariable("FUGUE_SETTINGS_SHOTS");
        const QString tag = qEnvironmentVariable("FUGUE_SHOT_TAG", QStringLiteral("dark"));
        const auto shot = [&](const QString &name, QQuickItem *show = nullptr) {
            if (out.isEmpty())
                return;
            if (show)
                scrollIntoView(show);
            QDir().mkpath(out);
            QTest::qWait(500);
            QVERIFY(test_support::grab(app.window).save(QStringLiteral("%1/runpod-dc-%2-%3.png").arg(out, name, tag)));
        };
        const auto value = [&](const QString &name) {
            for (const QVariant &f : app.settings.providers().at(row).toMap().value("fields").toList())
                if (f.toMap().value("name").toString() == name)
                    return f.toMap().value("value").toString();
            return QString();
        };
        app.window->resize(1300, 1100);
        app.commands.trigger("app.settings");
        QTRY_VERIFY(panelOpen(app.window));
        click(app, NEED("settingsPage-providers"));
        const QString rowName = QStringLiteral("providerRow-%1").arg(row);
        click(app, NEED(rowName));
        QTRY_VERIFY(openAndGrown(app.window, rowName));
        QVERIFY(NEED("runpodDataCenterChange")->property("dimmed").toBool()); // no key: nothing to ask
        QCOMPARE(app.settings.setProviderField(row, "key", "rpa_NOTAREALKEY123"), QString());
        QTRY_COMPARE(NEED("runpodGpus")->property("hint").toString(), QString("1. RTX A5000 24 GB · $0.29 per hour"));
        QCOMPARE(app.settings.setProviderField(row, "gpus", "NVIDIA RTX A5000,NVIDIA RTX A6000"), QString());
        QTRY_VERIFY(!NEED("runpodDataCenterChange")->property("dimmed").toBool());
        QVERIFY(NEED("runpodDataCenterRow")->property("hint").toString().startsWith("Any data center"));
        QVERIFY(!runpod.requestsTo("GET", "/v2/catalog/datacenters?include=GPU_AVAILABILITY").isEmpty()); // the catalog came with the key
        auto *dcs = app.settings.runpod()->dcPicker();

        // The picker: Any first, then each data center with the most chosen GPUs in stock first; a search narrows it.
        click(app, NEED("runpodDataCenterChange"));
        QTRY_VERIFY(NEED("runpodDcSearch")->property("hasFocus").toBool());
        QCOMPARE(dcs->count(), 4);
        const auto ids = [&] {
            QStringList list;
            for (int i = 0; i < dcs->rowCount(); ++i)
                list << dcs->data(dcs->index(i), fugue::RunPodDataCenterPicker::IdRole).toString();
            return list;
        };
        QCOMPARE(ids(), (QStringList{"", "US-KS-2", "AP-JP-1", "EU-RO-1"}));
        QCOMPARE(dcs->data(dcs->index(1), fugue::RunPodDataCenterPicker::StockTextRole).toString(), QString("RTX A5000 low · RTX A6000 medium"));
        QCOMPARE(dcs->data(dcs->index(3), fugue::RunPodDataCenterPicker::StockTextRole).toString(), QString("RTX A5000 none · RTX A6000 high"));
        QCOMPARE(dcs->data(dcs->index(1), fugue::RunPodDataCenterPicker::RegionRole).toString(), QString("North America"));
        QCOMPARE(dcs->selected(), QString()); // Any is the default
        shot("1-picker", NEED("runpodDcList"));
        QTest::keyClick(app.window, Qt::Key_E);
        QTest::keyClick(app.window, Qt::Key_U);
        QTRY_COMPARE(dcs->count(), 1); // "eu": Any and the others no longer match
        QCOMPARE(ids(), QStringList{"EU-RO-1"});
        QTest::keyClick(app.window, Qt::Key_Escape); // clears the search
        QTRY_COMPARE(dcs->count(), 4);
        // Any is the choice: OK writes an empty id (sends no dataCenterIds), and Cancel leaves a choice alone.
        QVERIFY(dcs->select("EU-RO-1"));
        click(app, NEED("runpodDcCancel"));
        QTRY_VERIFY(!find(app.window, "runpodDcPickerCard"));
        QCOMPARE(value("datacenter"), QString());
        click(app, NEED("runpodDataCenterChange"));
        QTRY_VERIFY(find(app.window, "runpodDcPickerCard"));
        QVERIFY(dcs->select("EU-RO-1"));
        click(app, NEED("runpodDcOk"));
        QTRY_VERIFY(!find(app.window, "runpodDcPickerCard"));
        QCOMPARE(value("datacenter"), QString("EU-RO-1"));
        QTRY_COMPARE(NEED("runpodDataCenterRow")->property("hint").toString(), QString("EU-RO-1 · EU Romania 1, Europe · RTX A5000 none · RTX A6000 high"));
        shot("2-row", NEED("runpodDataCenterRow"));

        // The GPU picker shows that data center's stock (the global one said HIGH for the A5000); Refresh asks again, the choice and search stay.
        click(app, NEED("runpodGpusChange"));
        QTRY_VERIFY(NEED("runpodGpuSearch")->property("hasFocus").toBool());
        auto *gpus = app.settings.runpod()->picker();
        const auto availability = [&](const QString &id) {
            for (int i = 0; i < gpus->rowCount(); ++i)
                if (gpus->data(gpus->index(i), fugue::RunPodGpuPicker::IdRole).toString() == id)
                    return gpus->data(gpus->index(i), fugue::RunPodGpuPicker::AvailabilityRole).toString();
            return QStringLiteral("?");
        };
        QCOMPARE(availability("NVIDIA RTX A5000"), QString("NONE"));
        QCOMPARE(availability("NVIDIA RTX A6000"), QString("HIGH"));
        QCOMPARE(availability("NVIDIA L4"), QString("NONE")); // EU-RO-1 does not offer it
        QTest::keyClick(app.window, Qt::Key_A);
        QTest::keyClick(app.window, Qt::Key_6);
        QTRY_COMPARE(gpus->count(), 1);
        shot("3-gpu-picker");
        const int gpuAsks = int(runpod.requestsTo("GET", "/v2/catalog/gpus?include=AVAILABILITY&product=POD&cloud=SECURE").size());
        const int dcAsks = int(runpod.requestsTo("GET", "/v2/catalog/datacenters?include=GPU_AVAILABILITY").size());
        click(app, NEED("runpodGpuRefresh"));
        QTRY_COMPARE(int(runpod.requestsTo("GET", "/v2/catalog/gpus?include=AVAILABILITY&product=POD&cloud=SECURE").size()), gpuAsks + 1);
        QTRY_COMPARE(int(runpod.requestsTo("GET", "/v2/catalog/datacenters?include=GPU_AVAILABILITY").size()), dcAsks + 1);
        QTRY_VERIFY(!app.settings.runpod()->pickerBusy());
        QVERIFY(find(app.window, "runpodGpuPickerCard")); // still open
        QCOMPARE(NEED("runpodGpuSearch")->property("text").toString(), QString("a6"));
        QCOMPARE(gpus->count(), 1);
        QCOMPARE(gpus->chosenIds(), (QStringList{"NVIDIA RTX A5000", "NVIDIA RTX A6000"}));
        // A refresh that fails says so inside the dialog and keeps the list.
        catalogDown = true;
        click(app, NEED("runpodGpuRefresh"));
        QTRY_VERIFY(!app.settings.runpod()->pickerProblem().isEmpty());
        QTRY_VERIFY(NEED("runpodGpuStatus")->property("text").toString().contains("RunPod did not give"));
        QCOMPARE(gpus->total(), 33);
        QCOMPARE(gpus->chosenIds(), (QStringList{"NVIDIA RTX A5000", "NVIDIA RTX A6000"}));
        shot("4-gpu-refresh-failed");
        catalogDown = false;
        click(app, NEED("runpodGpuRefresh"));
        QTRY_VERIFY(app.settings.runpod()->pickerProblem().isEmpty());
        QTest::keyClick(app.window, Qt::Key_Escape); // the search
        QTest::keyClick(app.window, Qt::Key_Escape); // the dialog
        QTRY_VERIFY(!find(app.window, "runpodGpuPickerCard"));

        // A network volume fixes the data center: the row says so and Change… is dimmed.
        QCOMPARE(app.settings.setProviderField(row, "volume_id", "vol1"), QString());
        QTRY_VERIFY(NEED("runpodDataCenterChange")->property("dimmed").toBool());
        QVERIFY(NEED("runpodDataCenterRow")->property("hint").toString().contains("fixed by the network volume"));
        QVERIFY(NEED("runpodDataCenterChange")->property("tip").toString().contains("Fixed by the network volume"));
        // With a volume and no data center (a volume pasted in) the picker has no Any and only the data centers that hold volumes.
        QCOMPARE(app.settings.setProviderField(row, "datacenter", ""), QString());
        QTRY_VERIFY(!NEED("runpodDataCenterChange")->property("dimmed").toBool());
        click(app, NEED("runpodDataCenterChange"));
        QTRY_VERIFY(find(app.window, "runpodDcPickerCard"));
        QVERIFY(dcs->volumeOnly());
        QCOMPARE(ids(), (QStringList{"US-KS-2", "EU-RO-1"})); // no Any, no Japan (no volumes there)
        QVERIFY(NEED("runpodDcOk")->property("dimmed").toBool()); // none chosen: a volume needs one
        shot("5-volume-picker");
        QVERIFY(dcs->select("US-KS-2"));
        click(app, NEED("runpodDcOk"));
        QTRY_VERIFY(!find(app.window, "runpodDcPickerCard"));
        QCOMPARE(value("datacenter"), QString("US-KS-2"));

        // Making a volume needs a real data center: with none, Create opens the picker without Any.
        QCOMPARE(app.settings.setProviderField(row, "volume_id", ""), QString());
        QCOMPARE(app.settings.setProviderField(row, "datacenter", ""), QString());
        click(app, NEED("runpodStorage"));
        QTRY_VERIFY(find(app.window, "runpodVolumeCreate"));
        click(app, NEED("runpodVolumeCreate"));
        QTRY_VERIFY(find(app.window, "runpodDcPickerCard"));
        QVERIFY(dcs->volumeOnly());
        QCOMPARE(dcs->count(), 2);
        click(app, NEED("runpodDcCancel"));
        QTRY_VERIFY(!find(app.window, "runpodDcPickerCard"));
        QCOMPARE(value("datacenter"), QString());

        // A stored id RunPod does not list is kept, shown first with a warning, and the row warns.
        QCOMPARE(app.settings.setProviderField(row, "datacenter", "MARS-1"), QString());
        QTRY_VERIFY(find(app.window, "runpodDataCenterProblem"));
        QVERIFY(NEED("runpodDataCenterProblem")->property("hint").toString().contains("does not list the data center MARS-1"));
        QVERIFY(NEED("runpodDataCenterRow")->property("hint").toString().startsWith("MARS-1"));
        click(app, NEED("runpodDataCenterChange"));
        QTRY_VERIFY(find(app.window, "runpodDcPickerCard"));
        QCOMPARE(ids().first(), QString("MARS-1"));
        QVERIFY(!dcs->data(dcs->index(0), fugue::RunPodDataCenterPicker::WarningRole).toString().isEmpty());
        QCOMPARE(dcs->selected(), QString("MARS-1"));
        click(app, NEED("runpodDcOk"));
        QTRY_VERIFY(!find(app.window, "runpodDcPickerCard"));
        QCOMPARE(value("datacenter"), QString("MARS-1")); // kept, not dropped
        // No GPU of the choice has stock in the data center: said on the row (a start still tries them, #774).
        QCOMPARE(app.settings.setProviderField(row, "datacenter", "AP-JP-1"), QString());
        QCOMPARE(app.settings.setProviderField(row, "gpus", "NVIDIA RTX A6000"), QString());
        QTRY_VERIFY(NEED("runpodDataCenterProblem")->property("hint").toString().contains("None of your GPUs shows stock in AP-JP-1"));
    }

    // The Log chip of a pod that is up opens the pod's log: Fugue's progress lines of the start with the pod's stream, in time order, nothing
    // read before it opens or after it closes. With FUGUE_SETTINGS_SHOTS the log is saved as a picture (empty, then with lines).
    void runpodLogView() {
        struct Clean {
            Clean() { QFile::remove(fugue::runPodStatePath()); }
            ~Clean() { QFile::remove(fugue::runPodStatePath()); QVERIFY(fugue::RunPodSecrets().setApiKey("").isEmpty()); } // no key stays for another test
        } clean;
        fugue::test::FakeHttpServer runpod; // the catalog the rows ask for as soon as there is a key: never the real RunPod
        QVERIFY(runpod.listen());
        runpod.on("GET", "/v2/catalog/gpus?include=AVAILABILITY&product=POD&cloud=SECURE", [](const fugue::test::HttpRequest &) {
            return fugue::test::HttpResponse{200, realisticCatalog()};
        });
        qputenv("FUGUE_RUNPOD_API", runpod.origin() + "/v2");
        App app(load(emptyDoc), {}, Look{qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("tokyo-night")), 12});
        QVERIFY(app.open());
        QCOMPARE(app.settings.addPreset("runpod"), QString());
        const int row = app.settings.providers().size() - 1;
        const QString name = app.settings.providers().at(row).toMap().value("name").toString();
        QCOMPARE(app.settings.setProviderField(row, "key", "rpa_NOTAREALKEY123"), QString());
        std::vector<std::shared_ptr<LogWire>> wires;
        fugue::RunPodModel *model = app.settings.runpod();
        model->setLogTransport([&wires] {
            wires.push_back(std::make_shared<LogWire>());
            return std::make_unique<LogTransport>(wires.back());
        }, 0.001);
        const QString out = qEnvironmentVariable("FUGUE_SETTINGS_SHOTS");
        const QString tag = qEnvironmentVariable("FUGUE_SHOT_TAG", QStringLiteral("dark"));
        const auto shot = [&](const QString &shotName) {
            if (out.isEmpty())
                return;
            QDir().mkpath(out);
            QTest::qWait(300);
            QVERIFY(test_support::grab(app.window).save(QStringLiteral("%1/runpod-log-%2-%3.png").arg(out, shotName, tag)));
        };
        app.window->resize(1300, 1000);
        app.commands.trigger("app.settings");
        QTRY_VERIFY(panelOpen(app.window));
        click(app, NEED("settingsPage-providers"));
        const QString rowName = QStringLiteral("providerRow-%1").arg(row);
        click(app, NEED(rowName));
        QTRY_VERIFY(openAndGrown(app.window, rowName));
        QVERIFY(!find(app.window, "runpodLog")); // no pod, no chip

        // Fugue's own lines of the start are kept before anyone looks.
        const QDateTime now = QDateTime::currentDateTimeUtc();
        model->progressed(name, "Asking RunPod for NVIDIA GeForce RTX 4090 (1 of 1).");
        fugue::RunPodState up;
        up.state = "starting";
        up.podId = "pod123";
        up.gpuId = "NVIDIA GeForce RTX 4090";
        up.gpuName = "RTX 4090";
        up.pricePerHour = 0.69;
        up.startedAt = now.addSecs(-30);
        up.budgetUsd = 2;
        up.idleMinutes = 10;
        QJsonObject all;
        all.insert(name, up.toJson());
        QDir().mkpath(QFileInfo(fugue::runPodStatePath()).path());
        QVERIFY(fugue::writeJsonFile(fugue::runPodStatePath(), all).isEmpty());
        QTRY_VERIFY(find(app.window, "runpodLog"));
        QVERIFY(wires.empty()); // the chip is there, and nothing is read yet

        click(app, NEED("runpodLog"));
        QQuickItem *card = NEED("podLogCard");
        QTRY_VERIFY(model->logOpen());
        QTRY_COMPARE(wires.size(), size_t(1));
        QCOMPARE(wires[0]->url.path(), QString("/v2/pods/pod123/logs"));
        QCOMPARE(wires[0]->url.query(), QString("tail=500"));
        QCOMPARE(model->logLines()->rowCount(), 1);
        QVERIFY(NEED("podLogState")->property("text").toString().contains("first line")); // a quiet stream says why, not a blank pane
        QTRY_VERIFY(!find(app.window, "podLogEmpty")); // Fugue's own line is there
        QVERIFY(NEED("podLogList")->hasActiveFocus());
        shot("1-waiting");

        // The pod's lines arrive in pieces and are merged by time with Fugue's; a pod's markup is text.
        wires[0]->calls.head(200, {});
        QByteArray feed;
        for (int i = 1; i <= 120; ++i)
            feed += QStringLiteral("id: 2999-01-01T00:%3:%1Z/%2\ndata: {\"ts\":\"2999-01-01T00:%3:%4Z\",\"source\":\"%5\",\"line\":\"%6\"}\n\n")
                        .arg(i % 60, 2, 10, QLatin1Char('0')).arg(i, 12, 10, QLatin1Char('0')).arg(i / 60, 2, 10, QLatin1Char('0')).arg(i % 60, 2, 10, QLatin1Char('0'))
                        .arg(i % 3 == 0 ? "system" : "container", i == 2 ? QString("<b>Pulling</b> layer %1").arg(i) : QString("step %1 of the container start-up: loading models").arg(i)).toUtf8();
        wires[0]->calls.data(feed.left(100));
        wires[0]->calls.data(feed.mid(100));
        QTRY_COMPARE(model->logLines()->rowCount(), 121);
        QCOMPARE(model->logLines()->index(0, 0).data(fugue::RunPodLogModel::SourceRole).toString(), QString("fugue")); // the earliest first
        QCOMPARE(model->logLines()->index(2, 0).data(fugue::RunPodLogModel::TextRole).toString(), QString("<b>Pulling</b> layer 2"));
        QCOMPARE(model->logState(), QString("streaming"));
        QQuickItem *list = NEED("podLogList");
        QTRY_VERIFY(list->property("atYEnd").toBool()); // it follows the end
        QVERIFY(!find(app.window, "podLogToEnd"));
        shot("2-lines");
        // Scrolled up, it stays where it is, and says how to get back.
        list->setProperty("contentY", 0);
        QTest::keyClick(app.window, Qt::Key_PageDown);
        QTest::keyClick(app.window, Qt::Key_Home);
        QTRY_VERIFY(find(app.window, "podLogToEnd"));
        wires[0]->calls.data(QByteArray("id: 3000-01-01T00:00:00Z/1\ndata: {\"ts\":\"3000-01-01T00:00:00Z\",\"source\":\"container\",\"line\":\"later\"}\n\n"));
        QTRY_COMPARE(model->logLines()->rowCount(), 122);
        QVERIFY(!list->property("atYEnd").toBool());
        shot("3-scrolled-up");
        QTest::keyClick(app.window, Qt::Key_End);
        QTRY_VERIFY(!find(app.window, "podLogToEnd"));

        // Copy all: every line as text.
        click(app, NEED("podLogCopy"));
        const QString copied = QGuiApplication::clipboard()->text();
        QVERIFY(copied.contains("<b>Pulling</b> layer 2"));
        QVERIFY(copied.contains("fugue Asking RunPod"));
        QCOMPARE(copied.count(QLatin1Char('\n')), 122);

        // Escape closes it and ends the stream.
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!find(app.window, "podLogCard"));
        QVERIFY(!model->logOpen());
        QVERIFY(wires[0]->cancelled);
        QVERIFY(panelOpen(app.window)); // Escape closed the log, not the panel
        QCOMPARE(wires.size(), size_t(1));
        Q_UNUSED(card);

        // The list is bounded: the oldest lines go first.
        for (int i = 0; i < 5100; ++i)
            model->logLines()->add(QDateTime(QDate(3001, 1, 1), QTime(0, 0), QTimeZone::UTC).addSecs(i), "container", QString::number(i));
        QCOMPARE(model->logLines()->rowCount(), 5000);
        QCOMPARE(model->logLines()->index(4999, 0).data(fugue::RunPodLogModel::TextRole).toString(), QString("5099"));
    }

    // The quit question knows about a pod that is billing: Stop it (the default, focused, Enter) or Keep it running; Escape cancels the quit.
    // With FUGUE_SETTINGS_SHOTS the question is saved as a picture.
    void quitAsksAboutARunningPod() {
        struct Clean {
            Clean() { QFile::remove(fugue::runPodStatePath()); }
            ~Clean() { QFile::remove(fugue::runPodStatePath()); }
        } clean;
        App app(load(emptyDoc), {}, Look{qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("tokyo-night")), 12});
        QVERIFY(app.open());
        QCOMPARE(app.settings.addPreset("runpod"), QString());
        const QString name = app.settings.providers().last().toMap().value("name").toString();
        app.window->resize(900, 560);
        fugue::RunPodState up;
        up.state = "ready";
        up.podId = "pod123";
        up.gpuName = "RTX 4090";
        up.pricePerHour = 0.69;
        up.startedAt = QDateTime::currentDateTimeUtc().addSecs(-12 * 60);
        up.lastActivity = QDateTime::currentDateTimeUtc();
        QDir().mkpath(QFileInfo(fugue::runPodStatePath()).path());
        QVERIFY(fugue::writeJsonFile(fugue::runPodStatePath(), QJsonObject{{name, up.toJson()}}).isEmpty());
        QVERIFY(app.settings.runpod()->podRunning());
        QVERIFY(app.settings.runpod()->podRunningText().contains("$0.69 per hour"));
        QVERIFY(!app.commands.mayCloseWindow()); // the window keeps itself and asks
        auto *ask = app.window->findChild<QObject *>("quitAsk");
        QVERIFY(ask);
        QTRY_VERIFY(ask->property("opened").toBool());
        QQuickItem *stop = NEED("quitStopPod");
        QTRY_VERIFY(stop->property("activeFocus").toBool()); // Enter is Stop
        QVERIFY(!NEED("quitKeep")->property("primary").toBool()); // Keep working is neutral here: the accent is Stop it and quit
        QVERIFY(NEED("quitStopPod")->property("primary").toBool());
        QVERIFY(NEED("quitAnyway")->property("text").toString().contains("Keep it running"));
        const QString out = qEnvironmentVariable("FUGUE_SETTINGS_SHOTS");
        if (!out.isEmpty()) {
            QDir().mkpath(out);
            QTest::qWait(400);
            QVERIFY(test_support::grab(app.window).save(QStringLiteral("%1/runpod-5-quit-%2.png").arg(out, qEnvironmentVariable("FUGUE_SHOT_TAG", QStringLiteral("dark")))));
        }
        QTest::keyClick(app.window, Qt::Key_Escape); // cancels the quit
        QTRY_VERIFY(!ask->property("visible").toBool());
        QVERIFY(app.settings.runpod()->podRunning()); // nothing was stopped
    }

    // FUGUE_SETTINGS_SHOTS=<dir> (as screenshots()): the Providers page as a person meets it: the collapsed list (the default install and a fal.ai
    // row), one row open, the search "flux", the catalogue open, a search nothing answers, and the list in a narrow window.
    void providerShots() {
        const QString out = qEnvironmentVariable("FUGUE_SETTINGS_SHOTS");
        if (out.isEmpty())
            QSKIP("Set FUGUE_SETTINGS_SHOTS to a folder to write the pages there.");
        QDir().mkpath(out);
        App app(load(emptyDoc), {}, Look{qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("tokyo-night")), 12});
        QVERIFY(app.open());
        for (const QString &part : qEnvironmentVariable("FUGUE_SHOT_LOOK").split(';', Qt::SkipEmptyParts)) {
            const QStringList kv = part.split('=');
            QVERIFY(kv.size() == 2);
            QCOMPARE(kv[0] == "preset" ? app.settings.applyLookPreset(kv[1]) : app.settings.set(kv[0], kv[1].toDouble()), QString());
        }
        const QString tag = qEnvironmentVariable("FUGUE_SHOT_TAG", QStringLiteral("dark"));
        const auto shot = [&](const QString &name) {
            QTest::qWait(500);
            QVERIFY(test_support::grab(app.window).save(QStringLiteral("%1/providers-%2-%3.png").arg(out, name, tag)));
        };
        QCOMPARE(app.settings.addPreset("fal"), QString());
        const int fal = app.settings.providers().size() - 1;
        app.window->resize(1300, 850);
        app.commands.trigger("app.settings");
        QTRY_VERIFY(panelOpen(app.window));
        click(app, NEED("settingsPage-providers"));
        shot("1-list");
        click(app, NEED(QStringLiteral("providerRow-%1").arg(fal)));
        shot("2-open");
        click(app, NEED(QStringLiteral("providerRow-%1").arg(fal))->property("header").value<QQuickItem *>()); // shut again (the header: the row is tall now)
        QMetaObject::invokeMethod(NEED("providerSearch"), "focusField");
        for (const QChar c : QStringLiteral("flux"))
            QTest::keyClick(app.window, c.toLatin1());
        shot("3-search");
        QQuickItem *input = NEED("providerSearch")->findChild<QQuickItem *>("providerSearchInput");
        input->setProperty("text", "");
        QTRY_VERIFY(find(app.window, "providerPreset-fal")); // typing opened the catalogue, and clearing the search left it open
        shot("4-catalogue");
        input->setProperty("text", "xyz");
        QTRY_VERIFY(find(app.window, "providerClearSearch"));
        shot("5-nomatch");
        input->setProperty("text", "");
        QTRY_VERIFY(find(app.window, "providerRow-0"));
        app.window->resize(520, 760);
        shot("6-narrow");
    }
};

FUGUE_TEST_MAIN(TestSettingsPanel, QGuiApplication)
#include "test_settings_panel.moc"
