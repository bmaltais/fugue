// The settings panel in the real window (#51): Ctrl+, opens its sheet over the canvas (#942). The pages are one panel for the sheet and
// Settings' own window, and are tested in the window. A change made with the mouse
// and keys applies live and is in the file, so a model built from that file has it. The
// files live in a temporary XDG_CONFIG_HOME, never the owner's.

#include <QAccessible>
#include <QClipboard>
#include <QFile>
#include <QQmlProperty>
#include <QTemporaryDir>
#include <QtTest>

#include "canvas_app.h"
#include "../scroll_checks.h"
#include "../test_home_guard.h"
#include "../window_grab.h"
#include "engine/file_hashes.h"
#include "engine/freeze.h"
#include "engine/hash.h"
#include "engine/json.h"
#include "engine/paths.h"
#include "engine/providers.h"
#include "engine/result_cache.h"
#include "engine/runpod.h"
#include "engine/spend_ledger.h"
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
    if (!window)
        return nullptr;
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

// An item of the main window (the quit question is the main window's, also when Settings asked it).
QQuickItem *mainItem(App &app, const QString &name) {
    QQuickItem *found = nullptr;
    [&] { QTRY_VERIFY2((found = find(app.window, name)), qPrintable(QStringLiteral("no %1").arg(name))); }();
    return found;
}

// Settings is a window of its own (#748): the one the app made, once it was asked for.
QQuickWindow *sw(App &app) { return app.settingsWindow(); }

bool panelOpen(QQuickWindow *window) {
    return window && window->isVisible() && window->isExposed();
}

#define NEED(name)                                                                                                     \
    [&] {                                                                                                              \
        QQuickItem *found = nullptr;                                                                                   \
        [&] { QTRY_VERIFY2((found = find(sw(app), name)), qPrintable(QStringLiteral("no %1").arg(name))); }();      \
        return found;                                                                                                  \
    }()

// Where `item` is once the layouts have placed it: a list that just changed moves its rows
// when the next frame is polished, so the item must stay put for a few frames first.
QPoint settled(QQuickItem *item) {
    // A row's tray still opening clips its body: a click on a control half inside it falls through to the row under it
    // (the Providers key field caught a row header in about half the runs). Wait until no row around the item animates.
    // A page that has just opened a row (its revealName or revealKey, for 400 ms) scrolls itself to that row whenever the row's height
    // changes, from a deferred call: on a slow machine that scroll undid scrollIntoView's after the click was aimed, and the click hit
    // the page's heading. Wait until the page has stopped revealing too.
    for (QQuickItem *up = item->parentItem(); up; up = up->parentItem()) {
        if (up->property("animating").isValid())
            for (int i = 0; i < 200 && up->property("animating").toBool(); ++i)
                QTest::qWait(10);
        for (const char *reveal : {"revealName", "revealKey"})
            for (int i = 0; i < 200 && !up->property(reveal).toString().isEmpty(); ++i)
                QTest::qWait(10);
    }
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
    QTest::mouseClick(sw(app), Qt::LeftButton, {}, at);
}

// Types `text` into a field of the panel and presses Enter.
void type(App &app, QQuickItem *field, const QString &text) {
    click(app, field);
    QTest::keySequence(sw(app), QKeySequence::SelectAll);
    QTest::keyClick(sw(app), Qt::Key_Backspace);
    for (const QChar c : text)
        QTest::keyClick(sw(app), c.toLatin1());
    QTest::keyClick(sw(app), Qt::Key_Return);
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
    QTRY_VERIFY(openAndGrown(sw(app), QStringLiteral("folderRow-") + key));
}

} // namespace

class TestSettingsPanel : public QObject {
    Q_OBJECT

    QTemporaryDir m_config;

private slots:
    void initTestCase() {
        qputenv("XDG_CONFIG_HOME", m_config.filePath("config").toUtf8());
        // The state folder is the test's own too, gone with it: the month's spend ledger (#403 part 4) is kept there, and one left in ctest's
        // home by an earlier run made "$1.20 spent" read "$4.80" the second time.
        qputenv("XDG_STATE_HOME", m_config.filePath("state").toUtf8());
    }

    // The size a window of an earlier test was left at is not this one's (the window remembers its size, #748), nor the spend of an earlier test.
    void init() {
        QFile::remove(fugue::stateDir() + "/settings-window.json");
        QFile::remove(fugue::SpendLedger::defaultPath());
    }

    // The sheet by keys alone (#464, #942, the owner's keyboard rule): Ctrl+, puts the focus on the current page, Tab walks the page list
    // and then the page's controls in reading order, Space flips a switch, Escape closes it and the focus is back on the canvas.
    void theSheetWorksByKeysAlone() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.canvas->forceActiveFocus();
        QTRY_VERIFY(app.canvas->hasActiveFocus());
        QQuickItem *before = app.window->activeFocusItem();
        QVERIFY(!app.canvas->property("hoverMagnifier").toBool());
        QTest::keyClick(app.window, Qt::Key_Comma, Qt::ControlModifier);
        QObject *sheet = nullptr;
        QTRY_VERIFY((sheet = app.window->findChild<QObject *>("settingsSheet")) && sheet->property("opened").toBool());
        QVERIFY(!app.settingsWindow()); // inside the main window
        QTRY_VERIFY(mainItem(app, "settingsPage-general")->hasActiveFocus());
        // Down moves in the page list and opens that page; Up comes back.
        QTest::keyClick(app.window, Qt::Key_Down);
        QTRY_COMPARE(sheet->findChild<QObject *>("settingsPanel")->property("page").toString(), QStringLiteral("keymap"));
        mainItem(app, "settingsPage-keymap")->forceActiveFocus();
        QTest::keyClick(app.window, Qt::Key_Up);
        QTRY_COMPARE(sheet->findChild<QObject *>("settingsPanel")->property("page").toString(), QStringLiteral("general"));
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
        QTest::keyClick(app.window, Qt::Key_Space);
        QTRY_VERIFY(app.canvas->property("hoverMagnifier").toBool());
        QVERIFY(fugue::SettingsModel(app.settings.path()).hoverMagnifier());
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!sheet->property("visible").toBool());
        QTRY_VERIFY(before->hasActiveFocus());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // FUGUE_SHOT_DIR=<dir>: the General page with its host rows, in a dark and a light theme.
    void generalPictures_data() {
        QTest::addColumn<QString>("theme");
        QTest::addColumn<QString>("name");
        QTest::newRow("dark") << QStringLiteral("tokyo-night") << "dark";
        QTest::newRow("light") << QStringLiteral("catppuccin-latte") << "light";
    }
    void generalPictures() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("Set FUGUE_SHOT_DIR to a folder to write the pictures there.");
        QFETCH(QString, theme);
        QFETCH(QString, name);
        QDir().mkpath(out);
        App app(load(emptyDoc), {}, Look{theme, 12});
        QFile providers(app.settings.providersPath());
        QDir().mkpath(QFileInfo(providers).absolutePath());
        QVERIFY(providers.open(QIODevice::WriteOnly));
        providers.write("{\"providers\": [{\"name\": \"gx10\", \"type\": \"fugue-helper\", \"address\": \"http://gx10.invalid:8787\", \"key\": \"k\"}, {\"name\": \"RunPod\", \"type\": \"runpod\"}]}");
        providers.close();
        app.settings.reload();
        QVERIFY(app.open());
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        sw(app)->resize(900, 1300);
        QTest::qWait(500);
        QVERIFY(test_support::grab(sw(app)).save(QStringLiteral("%1/settings-general-%2.png").arg(out, name)));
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
        QVERIFY(QMetaObject::invokeMethod(app.window, "popOutSettings"));
        QTRY_VERIFY(panelOpen(sw(app)));
        NEED("cacheQuestion");
        QTRY_VERIFY(NEED("cacheQuestionDetail")->property("text").toString().contains("Nothing is lost for good"));
        // The safe answer is the highlighted one and comes first; Clear is the danger tint, last (the cohesion audit's D8).
        QVERIFY(NEED("cacheNo")->property("highlighted").toBool());
        QVERIFY(!NEED("cacheYes")->property("highlighted").toBool());
        QVERIFY(NEED("cacheYes")->property("danger").toBool());
        QVERIFY(NEED("cacheNo")->mapToScene({0, 0}).x() < NEED("cacheYes")->mapToScene({0, 0}).x());
        click(app, NEED("cacheNo"));
        QTRY_VERIFY(!find(sw(app), "cacheQuestion"));
        QVERIFY(QFile::exists(file));
        // Asked again, the yes clears it, and the page says how much.
        app.commands.trigger("cache.clear-previews");
        QVERIFY(QMetaObject::invokeMethod(app.window, "popOutSettings"));
        click(app, NEED("cacheYes"));
        QTRY_VERIFY(!QFile::exists(file));
        QTRY_VERIFY(NEED("cacheMessage")->property("text").toString().contains("Cleared"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // Clear all (spec 10.6): one button beside the total, off while there is nothing to clear;
    // it asks first, with the total and what is lost, and the yes clears every kind.
    void clearAllAsksFirstAndClearsEveryKind() {
        // Nothing to clear of any kind: the functions before this one in the same process share its cache.
        FUGUE_REQUIRE_TEST_HOME(fugue::cacheDir());
        QDir(fugue::cacheDir()).removeRecursively();
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("cache.clear-previews");
        QVERIFY(QMetaObject::invokeMethod(app.window, "popOutSettings"));
        QTRY_VERIFY(panelOpen(sw(app)));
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
        QVERIFY(QMetaObject::invokeMethod(app.window, "popOutSettings"));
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
        QTRY_VERIFY(!find(sw(app), "cacheQuestion"));
        QVERIFY(QFile::exists(file));
        // The yes clears it, and the page says how much.
        click(app, NEED("cacheClearAll"));
        click(app, NEED("cacheYes"));
        QTRY_VERIFY(!QFile::exists(file));
        QTRY_VERIFY(NEED("cacheMessage")->property("text").toString().contains("everything cached"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // 10.4: a frozen result no saved workflow holds (a deleted workflow left it) is offered for release on the Cache page, which says
    // what it will do first; a no keeps it frozen, the yes lets it go.
    void aFrozenResultNoWorkflowHoldsIsReleasedFromTheCachePage() {
        const QString root = fugue::ResultCache::defaultRoot();
        FUGUE_REQUIRE_TEST_HOME(root);
        QDir(root).removeRecursively();
        QTemporaryDir scratch;
        fugue::FileHashes hashes(scratch.filePath("hashes.json"));
        fugue::ResultCache cache(root);
        const QString key = fugue::sha256(QByteArray("left behind"));
        QVERIFY(cache.store(key, "fugue/text", fugue::Values{{"text", fugue::Value(QString("x"))}}, scratch.path(),
                            {}, hashes).ok());
        QFile deleted(scratch.filePath("deleted.fugue"));
        QVERIFY(deleted.open(QIODevice::WriteOnly));
        const fugue::Holder left = fugue::fileHolder(deleted.fileName()); // made while the file is there
        QVERIFY(cache.hold(key, left));
        // Not offered: one whose drive is not mounted, and a key with no record.
        const QString away = fugue::sha256(QByteArray("away")), gone = fugue::sha256(QByteArray("no record"));
        for (const QString &each : {away, gone})
            QVERIFY(cache.store(each, "fugue/text", fugue::Values{{"text", fugue::Value(QString("y"))}}, scratch.path(), {}, hashes).ok());
        QVERIFY(cache.hold(away, fugue::Holder{"/mnt/away/flow.fugue", "/mnt/away"}));
        QVERIFY(cache.hold(gone, left));
        QVERIFY(deleted.remove());
        QVERIFY(QFile::remove(root + "/keys/" + gone.mid(7) + ".json"));

        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("cache.clear-previews");
        QVERIFY(QMetaObject::invokeMethod(app.window, "popOutSettings"));
        QTRY_VERIFY(panelOpen(sw(app)));
        click(app, NEED("cacheNo"));
        QTRY_VERIFY(find(sw(app), "cacheFrozenRelease")); // measured off the UI thread
        QVERIFY2(NEED("cacheFrozenCount")->property("text").toString().contains("1 frozen result"), qPrintable(NEED("cacheFrozenCount")->property("text").toString()));
        click(app, NEED("cacheFrozenRelease"));
        QTRY_VERIFY(NEED("cacheQuestionDetail")->property("text").toString().contains("Nothing is deleted now"));
        QVERIFY(NEED("cacheQuestionDetail")->property("text").toString().contains("becomes an ordinary result again"));
        QVERIFY(NEED("cacheYes")->property("text").toString() == "Release");
        click(app, NEED("cacheNo"));
        QVERIFY(cache.isFrozen(key));
        // What is held since the question counted it is not released: an open document took it meanwhile.
        click(app, NEED("cacheFrozenRelease"));
        QVERIFY(app.workflows.openText(QString::fromUtf8(R"({"fugue": 1, "graph": {"nodes": {"a": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "x"}, "frozen": "KEY"}}}})").replace("KEY", key)));
        click(app, NEED("cacheYes"));
        QTRY_VERIFY(NEED("cacheMessage")->property("text").toString().contains("Released 0 frozen"));
        QVERIFY(cache.isFrozen(key));
        app.workflows.closeTab(app.workflows.current());
        app.settings.cache()->refresh();
        QTRY_VERIFY(find(sw(app), "cacheFrozenRelease") && !app.settings.cache()->looking());
        click(app, NEED("cacheFrozenRelease"));
        click(app, NEED("cacheYes"));
        QTRY_VERIFY(!cache.isFrozen(key));
        QVERIFY(cache.isFrozen(away));
        QTRY_VERIFY(NEED("cacheMessage")->property("text").toString().contains("Released 1 frozen"));
        QTRY_VERIFY(!find(sw(app), "cacheFrozenRelease"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // A drive that stalls while the Cache page looks at who holds what: Release is off meanwhile, and quitting does not wait.
    void aStalledDriveHoldsUpNeitherQuittingNorTheClears() {
        QTemporaryDir scratch;
        const QString root = scratch.filePath("results");
        fugue::FileHashes hashes(scratch.filePath("hashes.json"));
        fugue::ResultCache cache(root);
        const QString key = fugue::sha256(QByteArray("stalled"));
        QVERIFY(cache.store(key, "fugue/text", fugue::Values{{"text", fugue::Value(QString("x"))}}, scratch.path(), {}, hashes).ok());
        QVERIFY(cache.hold(key, fugue::Holder{scratch.filePath("away.fugue"), "/drive"}));
        auto drive = std::make_shared<QSemaphore>();
        auto looks = std::make_shared<std::atomic<int>>(0);
        fugue::setMountLookup([drive, looks](const QString &) {
            ++*looks;
            drive->tryAcquire(1, 12000);
            return QString("/");
        });
        const auto back = qScopeGuard([] { fugue::setMountLookup({}); });
        fugue::CacheFolders folders;
        folders.results = root;
        folders.thumbnails = scratch.filePath("thumbnails");
        folders.runs = scratch.filePath("runs");
        auto model = std::make_unique<fugue::CacheModel>(folders);
        model->refresh();
        QTRY_COMPARE(looks->load(), 1);
        QTRY_VERIFY(!model->kinds().isEmpty() && !model->busy()); // the sizes and the Clears do not wait for it
        QVERIFY(model->looking());
        model->refresh(); // no second one beside it
        QElapsedTimer timer;
        timer.start();
        model.reset();
        QVERIFY2(timer.elapsed() < 1500, qPrintable(QString::number(timer.elapsed())));
        drive->release(); // the look ends on its own, with nothing of the model
        QTest::qWait(50);
    }

    void theCacheLimitsAreChoicesThatPersist() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.commands.trigger("cache.clear-previews");
        QVERIFY(QMetaObject::invokeMethod(app.window, "popOutSettings"));
        QTRY_VERIFY(panelOpen(sw(app)));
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
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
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
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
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
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        QQuickItem *toggle = NEED("restoreTabs");
        QVERIFY(toggle->property("on").toBool());
        click(app, toggle);
        QTRY_VERIFY(!fugue::SettingsModel(app.settings.path()).restoreTabs());
        click(app, toggle);
        QTRY_VERIFY(fugue::SettingsModel(app.settings.path()).restoreTabs());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // General > When Fugue starts with nothing open: the graph by default; a pick is written.
    void whatAStartShowsPersists() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        click(app, NEED("startWith-templates"));
        QTRY_COMPARE(fugue::SettingsModel(app.settings.path()).startWith(), QString("templates"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // Theme > Look > Follow Omarchy's rounding (#467, replacing General > Corner radius, #63): the Corners slider starts from Omarchy's
    // rounding (none here: square) instead of 8 px; the canvas redraws at once and the file keeps it. The old General row is gone.
    void theCornersFollowOmarchyOptionChangesLiveAndPersists() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        const auto corner = [&] { return app.theme.look()->property("corner").toInt(); };
        QCOMPARE(corner(), 8);
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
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
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        click(app, NEED("settingsPage-theme"));
        sw(app)->contentItem()->forceActiveFocus();
        QTest::mouseMove(sw(app), QPoint(5, 5));
        int frames = 0;
        const auto connection = connect(sw(app), &QQuickWindow::frameSwapped, this, [&frames] { ++frames; });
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

    // The page list is alphabetical by title, and opens on General.
    void thePagesAreAlphabeticalAndOpenOnGeneral() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        QObject *panel = sw(app)->findChild<QObject *>("settingsPanel");
        QCOMPARE(panel->property("page").toString(), QStringLiteral("general"));
        QStringList ids;
        for (const QVariant &page : panel->property("pages").toList())
            ids << page.toMap().value("id").toString();
        QCOMPARE(ids, (QStringList{"cache", "folders", "general", "keymap", "packs", "providers", "run", "theme"}));
        QQuickItem *cache = NEED("settingsPage-cache");
        QVERIFY(cache->mapToScene(QPointF(0, 0)).y() < NEED("settingsPage-folders")->mapToScene(QPointF(0, 0)).y());
    }

    void aTypedFolderIsCheckedAndPersists() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        click(app, NEED("settingsPage-folders"));
        openFolderRow(app, "output_folder");
        QQuickItem *output = NEED("output_folder");
        type(app, output, "not/absolute");
        QTRY_VERIFY(find(sw(app), "settingsError"));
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

    // An ssh host's model folders are the Folders page's row that opens on its list (PathsList): typed one after another, each is added, a
    // bad one says why where the list's errors show, and there is no Choose… (the file chooser browses this computer, not the host).
    void anSshHostTakesModelFoldersOneAfterAnother() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        QCOMPARE(app.settings.addPreset("ssh-host"), QString());
        const int host = app.settings.providers().size() - 1;
        QCOMPARE(app.settings.setProviderField(host, "address", "spark"), QString());
        QCOMPARE(app.settings.setProviderField(host, "models", "/data/a"), QString()); // set, so no Test is needed to add to it
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        click(app, NEED("settingsPage-providers"));
        click(app, NEED(QStringLiteral("providerRow-%1").arg(host))->property("header").value<QQuickItem *>());
        QTRY_VERIFY(openAndGrown(sw(app), QStringLiteral("providerRow-%1").arg(host)));
        const QString list = QStringLiteral("providerHostFolders-%1").arg(host);
        // Shut, the row says how many; open, it is the list.
        QCOMPARE(NEED(QStringLiteral("providerHostFoldersStatus-%1").arg(host))->property("text").toString(), QStringLiteral("1 folder"));
        QVERIFY(!find(sw(app), list + "-add"));
        click(app, NEED(QStringLiteral("providerHostFoldersRow-%1").arg(host))->property("header").value<QQuickItem *>());
        QTRY_VERIFY(openAndGrown(sw(app), QStringLiteral("providerHostFoldersRow-%1").arg(host)));
        const auto models = [&] { return fugue::loadProviderInstances(app.settings.providersPath()).value().at(host).settings.value("models").toString(); };
        type(app, NEED(list + "-add"), "/data/b");
        QTRY_COMPARE(models(), QStringLiteral("/data/a:/data/b"));
        type(app, NEED(list + "-add"), "/data/c");
        QTRY_COMPARE(models(), QStringLiteral("/data/a:/data/b:/data/c"));
        QTRY_VERIFY(find(sw(app), list + "-remove-2")); // still open: the rows are made again on each change, its state kept by name
        QCOMPARE(NEED(list + "-add")->property("input").value<QObject *>()->property("text").toString(), QString());
        type(app, NEED(list + "-add"), "relative");
        QTRY_VERIFY(find(sw(app), "settingsError"));
        QCOMPARE(models(), QStringLiteral("/data/a:/data/b:/data/c"));
        QVERIFY(!find(sw(app), list + "-choose"));
        click(app, NEED(list + "-remove-1"));
        QTRY_COMPARE(models(), QStringLiteral("/data/a:/data/c"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #1034: an ssh host's line has Start/Stop and the trash like every other line (no switch, no Remove in its tray). Stop is `enabled`; the
    // trash asks, with Keep focused; the helper of a host added by hand stays there (Uninstall is only for one Fugue installed).
    void anSshHostStopsAndItsTrashAsks() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        QCOMPARE(app.settings.addPreset("ssh-host"), QString());
        const int host = app.settings.providers().size() - 1;
        QCOMPARE(app.settings.setProviderField(host, "address", "spark"), QString());
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        click(app, NEED("settingsPage-providers"));
        const auto enabled = [&] { return fugue::loadProviderInstances(app.settings.providersPath()).value().at(host).enabled; };
        QVERIFY(enabled());
        click(app, NEED(QStringLiteral("providerLifecycle-%1").arg(host)));
        QTRY_VERIFY(!enabled());
        QTRY_COMPARE(NEED(QStringLiteral("providerStatus-%1").arg(host))->property("text").toString(), QStringLiteral("Not used for AI nodes"));
        click(app, NEED(QStringLiteral("providerLifecycle-%1").arg(host)));
        QTRY_VERIFY(enabled());
        click(app, NEED(QStringLiteral("providerRow-%1").arg(host))->property("header").value<QQuickItem *>());
        QTRY_VERIFY(openAndGrown(sw(app), QStringLiteral("providerRow-%1").arg(host)));
        for (const QString &gone : {QStringLiteral("providerEnabled-%1").arg(host), QStringLiteral("providerRemove-%1").arg(host)})
            QVERIFY2(!find(sw(app), gone), qPrintable(gone));
        click(app, NEED(QStringLiteral("providerTrash-%1").arg(host)));
        QTRY_VERIFY(NEED("providerRemoveKeep")->hasActiveFocus());
        QVERIFY(NEED("providerRemoveText")->property("text").toString().contains("stays installed on spark"));
        QVERIFY(!find(sw(app), "providerRemoveUninstall"));
        click(app, NEED("providerRemoveKeep"));
        QTRY_VERIFY(!find(sw(app), "providerRemoveKeep"));
        QCOMPARE(app.settings.providers().size(), host + 1);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // Choose… opens the folder dialog. It once called the callback instead of the dialog (a line starting
    // with "(" continued the one above), which warned "Property 'open' of object false is not a function".
    void chooseOpensTheFolderDialog() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        click(app, NEED("settingsPage-folders"));
        openFolderRow(app, "output_folder");
        click(app, NEED("output_folder-choose"));
        QTRY_VERIFY(sw(app)->findChild<QObject *>("settingsFolderDialog"));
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
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        click(app, NEED("settingsPage-folders"));
        openFolderRow(app, "model_paths");
        type(app, NEED("model_paths-add"), loras.path());
        QTRY_COMPARE(fugue::SettingsModel(app.settings.path()).modelPaths(), QStringList{loras.path()});
        QTRY_COMPARE(NEED("model_paths-found-0")->property("text").toString(), QStringLiteral("Found: LoRAs"));
        click(app, NEED("model_paths-holds-0-fugue/vae"));
        QTRY_COMPARE(fugue::SettingsModel(app.settings.path()).modelFolderKind(loras.path()), QStringLiteral("fugue/vae"));
        QTRY_VERIFY(!find(sw(app), "model_paths-found-0")); // a set kind needs no finding: hidden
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
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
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
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        click(app, NEED("settingsPage-providers"));
        NEED("providerRow-0");
        QVERIFY(!find(sw(app), "providerKey-0")); // the rows are shut: one line each
        click(app, NEED("providerRow-0"));
        NEED("providerDefault-0");
        QVERIFY(!QFile::exists(providers));
        // This machine's omarchy-local-ai is found: its page says what it offers, with no key, address, name, switch or Remove to change.
        NEED("providerOffers-0");
        for (const char *gone : {"providerKey-0", "providerAddress-0", "providerName-0", "providerEnabled-0", "providerRemove-0", "providerLifecycle-0", "providerTrash-0"})
            QVERIFY2(!find(sw(app), gone), gone);
        QVERIFY(!QFile::exists(providers));
        // A server the person added keeps them: the key is hidden, saved with Clear key in its own row, and a bad address is refused.
        QCOMPARE(app.settings.addPreset("local-openai"), QString());
        int added = -1;
        for (int at = 0; at < app.settings.providers().size(); ++at)
            if (app.settings.providers().at(at).toMap().value("name").toString().startsWith("Local server"))
                added = at;
        QVERIFY(added > 0);
        QTest::qWait(300); // the rows are made again from the new list
        test_support::grab(sw(app));
        const QString key = QStringLiteral("providerKey-%1").arg(added);
        click(app, NEED(QStringLiteral("providerRow-%1").arg(added)));
        type(app, NEED(key), "sk-hidden-123");
        QTRY_VERIFY(QFile::exists(providers));
        QCOMPARE(fugue::loadProviderInstances(providers).value().at(added).key, QStringLiteral("sk-hidden-123"));
        NEED(QStringLiteral("providerKeyClear-%1").arg(added));
        QVERIFY(!find(sw(app), QStringLiteral("providerKeyGet-%1").arg(added))); // one key, shown once
        // The field never shows the key, and nothing in the panel's model holds it. (The
        // rows are made again from the new list, so the field is found again.)
        const QList<QObject *> inputs = NEED(key)->findChildren<QObject *>();
        for (QObject *child : inputs)
            QVERIFY(!child->property("text").toString().contains("sk-hidden"));
        QVERIFY(!QJsonDocument::fromVariant(app.settings.providers()).toJson().contains("sk-hidden"));
        type(app, NEED(QStringLiteral("providerAddress-%1").arg(added)), "nonsense address");
        QTRY_VERIFY(find(sw(app), "settingsError"));
        click(app, NEED(QStringLiteral("providerLifecycle-%1").arg(added))); // Stop using it: `enabled` false, the key and address stay
        QTRY_COMPARE(fugue::loadProviderInstances(providers).value().at(added).enabled, false);
        QCOMPARE(fugue::loadProviderInstances(providers).value().at(added).key, QStringLiteral("sk-hidden-123")); // a Stop deletes nothing
        QVERIFY(!find(sw(app), QStringLiteral("providerEnabled-%1").arg(added))); // there is no switch
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // A key typed and then tabbed to its eye is still in the field (#1043), and a close saves it: Ctrl+W in the window, the pop-out chip in the
    // sheet (#1044). A refused value keeps Settings open with the words.
    void aKeyTabbedToItsEyeIsSavedByTheClose() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        const QString providers = app.settings.providersPath();
        QCOMPARE(app.settings.addPreset("local-openai"), QString());
        const int added = app.settings.providers().size() - 1;
        const QString key = QStringLiteral("providerKey-%1").arg(added);
        const QString eye = QStringLiteral("providerKeyShow-%1").arg(added);
        const auto savedKey = [&] { return fugue::loadProviderInstances(providers).value().at(added).key; };
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        click(app, NEED("settingsPage-providers"));
        click(app, NEED(QStringLiteral("providerRow-%1").arg(added)));
        QTRY_VERIFY(openAndGrown(sw(app), QStringLiteral("providerRow-%1").arg(added)));
        click(app, NEED(key));
        for (const char c : QByteArray("sk-window"))
            QTest::keyClick(sw(app), c);
        QTest::keyClick(sw(app), Qt::Key_Tab);
        QVERIFY(NEED(eye)->hasActiveFocus());
        QTest::keyClick(sw(app), Qt::Key_W, Qt::ControlModifier); // (Escape here shuts the open row first, one layer per press)
        QTRY_VERIFY(!sw(app)->isVisible());
        QCOMPARE(savedKey(), QStringLiteral("sk-window"));

        // The sheet: the pop-out chip saves it before Settings moves to its window.
        QVERIFY(QMetaObject::invokeMethod(app.window, "openSettings", Q_ARG(QString, QString()))); // where the window was left: the row open
        QObject *sheet = nullptr;
        QTRY_VERIFY((sheet = app.window->findChild<QObject *>("settingsSheet")) && sheet->property("opened").toBool());
        QQuickItem *input = qvariant_cast<QQuickItem *>(mainItem(app, key)->property("input"));
        input->forceActiveFocus();
        QTRY_VERIFY(input->hasActiveFocus());
        for (const char c : QByteArray("sk-sheet"))
            QTest::keyClick(app.window, c);
        QTest::keyClick(app.window, Qt::Key_Tab);
        QTRY_VERIFY(mainItem(app, eye)->hasActiveFocus());
        QVERIFY(QMetaObject::invokeMethod(mainItem(app, "settingsPopOut"), "tapped"));
        QTRY_VERIFY(panelOpen(sw(app)));
        QCOMPARE(savedKey(), QStringLiteral("sk-sheet"));

        // A refused value: Ctrl+W leaves Settings open, the error under the page.
        QTest::qWait(300); // the rows are made again from the new list
        QTRY_VERIFY(openAndGrown(sw(app), QStringLiteral("providerRow-%1").arg(added)));
        click(app, NEED(QStringLiteral("providerAddress-%1").arg(added)));
        QTRY_VERIFY(qvariant_cast<QQuickItem *>(NEED(QStringLiteral("providerAddress-%1").arg(added))->property("input"))->hasActiveFocus());
        QTest::keySequence(sw(app), QKeySequence::SelectAll);
        for (const char c : QByteArray("nonsense address"))
            QTest::keyClick(sw(app), c);
        QTest::keyClick(sw(app), Qt::Key_W, Qt::ControlModifier);
        QTRY_VERIFY(find(sw(app), "settingsError"));
        QVERIFY(panelOpen(sw(app)));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #403 part 4: a service that bills per job has a "Monthly budget" field in its card, with the month's spend as its hint; a model server of this
    // computer has none. What is typed is kept as a number in dollars, empty removes it, and a word is refused with the panel's error line.
    void theBudgetFieldIsInTheCardOfAPaidServiceOnly() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        const QString providers = app.settings.providersPath();
        QCOMPARE(app.settings.addPreset("fal"), QString());
        const int fal = app.settings.providers().size() - 1;
        // A dollar and twenty cents spent this month, as the ledger has it (the test's own state folder).
        fugue::SpendLedger ledger;
        const QString token = ledger.reserve("fal.ai", 1200000000, std::nullopt, false)->token;
        ledger.settle(token, 1200000000, false);
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        click(app, NEED("settingsPage-providers"));
        click(app, NEED("providerRow-0")); // the model server of this computer
        QVERIFY(!find(sw(app), "providerBudget-0"));
        QVERIFY(app.settings.providers().at(0).toMap().value("paid").toBool() == false);
        click(app, NEED(QStringLiteral("providerRow-%1").arg(fal)));
        QTRY_VERIFY(openAndGrown(sw(app), QStringLiteral("providerRow-%1").arg(fal)));
        QQuickItem *field = NEED(QStringLiteral("providerBudget-%1").arg(fal));
        QCOMPARE(field->property("value").toString(), QString());
        QCOMPARE(app.settings.providers().at(fal).toMap().value("spendLine").toString().left(8), QStringLiteral("$1.20 sp"));
        type(app, field, "5.50");
        QTRY_COMPARE(fugue::loadProviderInstances(providers).value().last().settings.value("monthly_budget_usd").toDouble(), 5.5);
        QTRY_COMPARE(NEED(QStringLiteral("providerBudget-%1").arg(fal))->property("value").toString(), QStringLiteral("5.50"));
        QVERIFY2(!find(sw(app), QStringLiteral("providerField-%1-monthly_budget_usd").arg(fal)), "the budget is also shown as a raw field of the module");
        for (const QVariant &field : app.settings.providers().at(fal).toMap().value("fields").toList())
            QVERIFY2(field.toMap().value("name").toString() != QLatin1String("monthly_budget_usd"), "the budget is one of the module's fields");
        QVERIFY2(app.settings.providers().at(fal).toMap().value("spendLine").toString().startsWith("$1.20 of $5.50 spent in "),
                 qPrintable(app.settings.providers().at(fal).toMap().value("spendLine").toString()));
        // "$7" is 7; a word is refused and nothing changes.
        type(app, NEED(QStringLiteral("providerBudget-%1").arg(fal)), "$7");
        QTRY_COMPARE(fugue::loadProviderInstances(providers).value().last().settings.value("monthly_budget_usd").toDouble(), 7.0);
        type(app, NEED(QStringLiteral("providerBudget-%1").arg(fal)), "plenty");
        QTRY_VERIFY(find(sw(app), "settingsError"));
        QCOMPARE(fugue::loadProviderInstances(providers).value().last().settings.value("monthly_budget_usd").toDouble(), 7.0);
        // Empty is no limit.
        type(app, NEED(QStringLiteral("providerBudget-%1").arg(fal)), "");
        QTRY_VERIFY(!fugue::loadProviderInstances(providers).value().last().settings.contains("monthly_budget_usd"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // FUGUE_SETTINGS_SHOTS=<dir>: the card of a paid service with a budget, in the dark and the light look and right to left (FUGUE_SHOT_THEME, FUGUE_SHOT_TAG).
    void pictureOfTheBudgetField() {
        const QString out = qEnvironmentVariable("FUGUE_SETTINGS_SHOTS");
        if (out.isEmpty())
            QSKIP("Set FUGUE_SETTINGS_SHOTS to a folder to write the pictures there.");
        App app(load(emptyDoc), {}, Look{qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("tokyo-night")), 12});
        QVERIFY(app.open());
        const auto restore = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
        if (qEnvironmentVariable("FUGUE_SHOT_TAG").contains("rtl"))
            QGuiApplication::setLayoutDirection(Qt::RightToLeft);
        QCOMPARE(app.settings.addPreset("fal"), QString());
        const int fal = app.settings.providers().size() - 1;
        QCOMPARE(app.settings.setProviderField(fal, "key", "fal-test-key-0123456789abcdef"), QString());
        QCOMPARE(app.settings.setProviderField(fal, "monthly_budget_usd", "5"), QString());
        fugue::SpendLedger ledger;
        const QString token = ledger.reserve("fal.ai", 4120000000, std::nullopt, false)->token; // $4.12 of $5: past the warning
        ledger.settle(token, 4120000000, false);
        const QString held = ledger.reserve("fal.ai", 250000000, std::nullopt, false)->token; // and a job going: $0.25 held
        Q_UNUSED(held);
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        sw(app)->resize(900, 760);
        click(app, NEED("settingsPage-providers"));
        const QString rowName = QStringLiteral("providerRow-%1").arg(fal);
        click(app, NEED(rowName));
        QTRY_VERIFY(openAndGrown(sw(app), rowName));
        scrollIntoView(NEED(QStringLiteral("providerBudget-%1").arg(fal)));
        QDir().mkpath(out);
        QTest::qWait(500);
        QVERIFY(test_support::grab(sw(app)).save(QStringLiteral("%1/budget-field-%2.png").arg(out, qEnvironmentVariable("FUGUE_SHOT_TAG", QStringLiteral("dark")))));
    }

    // The search and the catalogue, by keyboard alone: typing filters the list and opens the catalogue (a query nothing answers says so and
    // offers to clear it), Down goes to the first match, Enter on its Add adds fal.ai, its row opens, the focus lands in its key field,
    // and what is typed there shows as dots.
    void theSearchFiltersAndAddingAServiceFocusesTheMaskedKey() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        click(app, NEED("settingsPage-providers"));
        QQuickItem *search = NEED("providerSearch");
        QVERIFY(!find(sw(app), "providerPreset-fal")); // the catalogue starts shut
        QQuickItem *input = search->findChild<QQuickItem *>("providerSearchInput");
        QVERIFY(input);
        QMetaObject::invokeMethod(search, "focusField");
        input->setProperty("text", "xyz");
        QTRY_VERIFY(find(sw(app), "providerNoMatch"));
        QVERIFY(find(sw(app), "providerClearSearch"));
        QVERIFY(!find(sw(app), "providerCatalogue")); // nothing anywhere: the catalogue steps aside
        click(app, NEED("providerClearSearch"));
        QTRY_VERIFY(find(sw(app), "providerRow-0"));
        QVERIFY(!find(sw(app), "providerNoMatch"));
        QMetaObject::invokeMethod(search, "focusField");
        for (const QChar c : QStringLiteral("fal"))
            QTest::keyClick(sw(app), c.toLatin1());
        QTRY_VERIFY(find(sw(app), "providerPreset-fal")); // typing opens the catalogue and filters it
        QVERIFY(!find(sw(app), "providerPreset-openai"));
        QVERIFY(find(sw(app), "providerNoMatch")); // none of the services on the list match
        QVERIFY(!find(sw(app), "providerRow-0")); // and the list is filtered too
        QTest::keyClick(sw(app), Qt::Key_Down);
        QQuickItem *chip = NEED("providerPresetAdd-fal");
        QTRY_VERIFY(sw(app)->activeFocusItem() == chip);
        const int before = app.settings.providers().size();
        QTest::keyClick(sw(app), Qt::Key_Return);
        const int fal = app.settings.providers().size() - 1;
        QCOMPARE(fal, before);
        QCOMPARE(app.settings.providers().last().toMap().value("name").toString(), QStringLiteral("fal.ai"));
        QQuickItem *key = NEED(QStringLiteral("providerKey-%1").arg(fal));
        QTRY_VERIFY(sw(app)->activeFocusItem() && key->isAncestorOf(sw(app)->activeFocusItem()));
        QVERIFY(find(sw(app), QStringLiteral("providerPrivacy-%1").arg(fal)));
        QCOMPARE(input->property("text").toString(), QString()); // the search cleared
        QTRY_VERIFY(!find(sw(app), "providerPreset-fal")); // and the catalogue shut
        for (const QChar c : QStringLiteral("sk-abc"))
            QTest::keyClick(sw(app), c.toLatin1());
        QCOMPARE(sw(app)->activeFocusItem()->property("echoMode").toInt(), 2 /* TextInput.Password */);
        // With a filter on, moving is off and Enter in the search never adds.
        QMetaObject::invokeMethod(search, "focusField");
        input->setProperty("text", "fal");
        QTRY_VERIFY(!find(sw(app), "providerRow-0"));
        QTest::keyClick(sw(app), Qt::Key_Return);
        QCOMPARE(app.settings.providers().size(), before + 1);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The computer field of "Run AI models on another computer" lists the Tailscale network, read once as it opens (a fake tailscale):
    // a machine already added is marked, a phone is not listed, typing filters, and choosing adds the ssh host and starts its Test.
    void theComputerFieldPicksFromTheTailnet() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        qputenv("FUGUE_SSH", "/bin/false"); // the Test fails at once, on no real host
        const auto restore = qScopeGuard([] { qunsetenv("FUGUE_SSH"); });
        QFile status(QFINDTESTDATA("../engine/data/tailnet/running.json"));
        QVERIFY(status.open(QIODevice::ReadOnly));
        const QByteArray json = status.readAll();
        int reads = 0;
        app.settings.setTailnetRunner([&](const QStringList &, int) { ++reads; return fugue::TailnetRun{true, true, 0, json, {}}; });
        QCOMPARE(app.settings.addPreset("ssh-host", "studio"), QString());
        const int before = app.settings.providers().size();
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        click(app, NEED("settingsPage-providers"));
        click(app, NEED("providerCatalogue")->property("header").value<QQuickItem *>());
        QCOMPARE(reads, 0); // nothing is read before the field opens
        click(app, NEED("providerPresetComputer-ssh-host"));
        QVERIFY(NEED("providerPresetComputer-ssh-hostRow-lab"));
        QCOMPARE(reads, 1);
        const auto marked = [](QQuickItem *row) {
            const QList<QQuickItem *> parts = row->findChildren<QQuickItem *>();
            return std::any_of(parts.cbegin(), parts.cend(), [](QQuickItem *part) { return part->isVisible() && part->property("text").toString() == "Added: show it"; });
        };
        QVERIFY(marked(NEED("providerPresetComputer-ssh-hostRow-studio")));
        QVERIFY(!marked(NEED("providerPresetComputer-ssh-hostRow-lab")));
        QVERIFY(!find(sw(app), "providerPresetComputer-ssh-hostRow-iphone-15"));
        for (const QChar c : QStringLiteral("la"))
            QTest::keyClick(sw(app), c.toLatin1());
        QTRY_VERIFY(!find(sw(app), "providerPresetComputer-ssh-hostRow-studio"));
        QVERIFY(find(sw(app), "providerPresetComputer-ssh-hostRow-lab"));
        QTest::keyClick(sw(app), Qt::Key_Down);
        QTest::keyClick(sw(app), Qt::Key_Return);
        QTRY_COMPARE(app.settings.providers().size(), before + 1);
        const QString name = app.settings.providers().last().toMap().value("name").toString();
        QCOMPARE(name, QStringLiteral("lab")); // named by its machine, not "SSH host 2"
        QCOMPARE(fugue::loadProviderInstances(app.settings.providersPath()).value().last().address, QStringLiteral("ssh://lab"));
        QVERIFY(app.settings.providerTests().contains(name)); // its Test started
        QCOMPARE(reads, 1);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // "Add a computer or service" goes by goal: another computer, a rented GPU, a cloud service, and "More ways to connect" folded until
    // asked, though a search finds what is in it. Rent a GPU adds one more RunPod entry each time (no "Added"); the helper by address
    // takes its address on its own row before anything is added.
    void theCatalogueGoesByGoal() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        click(app, NEED("settingsPage-providers"));
        click(app, NEED("providerCatalogue")->property("header").value<QQuickItem *>());
        QCOMPARE(NEED("providerCatalogue")->property("label").toString(), QStringLiteral("Add a computer or service"));
        const auto y = [&](const QString &name) { QQuickItem *item = NEED(name); return item->mapToScene({0, 0}).y(); };
        QVERIFY(y("providerPreset-ssh-host") < y("providerPreset-runpod"));
        QVERIFY(y("providerPreset-runpod") < y("providerPreset-fal"));
        QVERIFY(y("providerPreset-openrouter") < y("providerPresetMore"));
        QVERIFY(!find(sw(app), "providerPreset-local-openai")); // folded
        // A search opens what it finds there, and has nothing to fold.
        QQuickItem *search = NEED("providerSearch");
        QQuickItem *input = search->findChild<QQuickItem *>("providerSearchInput");
        input->setProperty("text", "lm studio");
        QTRY_VERIFY(find(sw(app), "providerPreset-local-openai"));
        QVERIFY(!find(sw(app), "providerPreset-fal"));
        QVERIFY(!find(sw(app), "providerPresetMore"));
        input->setProperty("text", "");
        QTRY_VERIFY(!find(sw(app), "providerPreset-local-openai"));
        click(app, NEED("providerPresetMore"));
        QTRY_VERIFY(find(sw(app), "providerPreset-local-openai"));
        QVERIFY(find(sw(app), "providerPreset-omarchy-host"));
        // The helper by address: Add with no address goes to the address; Enter there adds it with that address.
        const int before = app.settings.providers().size();
        click(app, NEED("providerPresetAdd-fugue-helper-host"));
        QQuickItem *address = NEED("providerPresetAddress-fugue-helper-host");
        QTRY_VERIFY(sw(app)->activeFocusItem() && address->isAncestorOf(sw(app)->activeFocusItem()));
        QCOMPARE(app.settings.providers().size(), before);
        for (const QChar c : QStringLiteral("https://rig.example.ts.net"))
            QTest::keyClick(sw(app), c.toLatin1());
        QTest::keyClick(sw(app), Qt::Key_Return);
        QTRY_COMPARE(app.settings.providers().size(), before + 1);
        QCOMPARE(fugue::loadProviderInstances(app.settings.providersPath()).value().last().address, QStringLiteral("https://rig.example.ts.net"));
        // Rent a GPU, twice: two entries, the row still offers Add and counts them.
        click(app, NEED("providerCatalogue")->property("header").value<QQuickItem *>());
        click(app, NEED("providerPresetAdd-runpod"));
        QTRY_COMPARE(app.settings.providers().size(), before + 2);
        click(app, NEED("providerCatalogue")->property("header").value<QQuickItem *>());
        click(app, NEED("providerPresetAdd-runpod"));
        QTRY_COMPARE(app.settings.providers().size(), before + 3);
        QStringList pods;
        for (const QVariant &p : app.settings.providers())
            if (p.toMap().value("type").toString() == "runpod")
                pods << p.toMap().value("name").toString();
        QCOMPARE(pods, (QStringList{"RunPod", "RunPod 2"})); // no key, no catalog: the GPU (and so the name) is not known yet
        click(app, NEED("providerCatalogue")->property("header").value<QQuickItem *>());
        QCOMPARE(NEED("providerPresetAdded-runpod")->property("text").toString(), QStringLiteral("You have 2"));
        QVERIFY(NEED("providerPresetAdd-runpod"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The rows by keys alone, and the two fixed bugs. Down from the search, End, Enter opens, Down goes on to "Add a computer or service", Alt+Up moves
    // the service (its open row and the focus go with it, Advanced too: the page keeps its state by name), Tab goes to its switch and into
    // its body, Escape closes the row with the focus on its header and then closes Settings. A switch flipped by keyboard keeps the
    // focus although the rows are made again.
    void theRowsWorkByKeysAndKeepTheirStateByName() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        QCOMPARE(app.settings.addPreset("local-openai"), QString()); // a service of this computer the person added: found ones have no switch
        QCOMPARE(app.settings.addPreset("replicate"), QString()); // a second cloud service: a service moves only inside its machine's card
        QCOMPARE(app.settings.addPreset("fal"), QString());
        const int fal = app.settings.providers().size() - 1;
        QVERIFY(fal >= 1);
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        click(app, NEED("settingsPage-providers"));
        const auto header = [&](int n) { return NEED(QStringLiteral("providerRow-%1").arg(n))->property("header").value<QQuickItem *>(); };
        QVERIFY(!header(fal)->activeFocusOnTab()); // roving: only the first row's header is a Tab stop
        QVERIFY(header(0)->activeFocusOnTab());
        // The keyboard switch: Space flips it, the rows are made again, the focus is still on it (a found service has none, so a model server the person added).
        int server = -1;
        for (int at = 0; at < app.settings.providers().size(); ++at)
            if (app.settings.providers().at(at).toMap().value("name").toString().startsWith("Local server"))
                server = at;
        QVERIFY(server >= 0);
        const QString toggle = QStringLiteral("providerLifecycle-%1").arg(server);
        NEED(toggle)->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(sw(app), Qt::Key_Space);
        QTRY_COMPARE(fugue::loadProviderInstances(app.settings.providersPath()).value().at(server).enabled, false);
        QTRY_VERIFY(sw(app)->activeFocusItem() == find(sw(app), toggle));
        QTest::keyClick(sw(app), Qt::Key_Space); // and again: it still has it
        QTRY_COMPARE(fugue::loadProviderInstances(app.settings.providersPath()).value().at(server).enabled, true);
        QTRY_VERIFY(sw(app)->activeFocusItem() == find(sw(app), toggle));
        // On the line: Space does its Start/Stop (it no longer opens the row; Enter does), and Delete asks to remove, with Keep focused.
        header(server)->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(sw(app), Qt::Key_Space);
        QTRY_COMPARE(fugue::loadProviderInstances(app.settings.providersPath()).value().at(server).enabled, false);
        QTRY_VERIFY(sw(app)->activeFocusItem() == header(server));
        QVERIFY(!find(sw(app), QStringLiteral("providerBody-%1").arg(server)));
        QTest::keyClick(sw(app), Qt::Key_Space);
        QTRY_COMPARE(fugue::loadProviderInstances(app.settings.providersPath()).value().at(server).enabled, true);
        QTRY_VERIFY(sw(app)->activeFocusItem() == header(server));
        QTest::keyClick(sw(app), Qt::Key_Delete);
        QTRY_VERIFY(find(sw(app), "providerRemoveKeep"));
        QTRY_VERIFY(NEED("providerRemoveKeep")->hasActiveFocus());
        QTest::keyClick(sw(app), Qt::Key_Escape);
        QTRY_VERIFY(!find(sw(app), "providerRemoveKeep"));
        QVERIFY(fugue::loadProviderInstances(app.settings.providersPath()).value().size() > server); // asked, and nothing was removed
        // Down, End, Enter.
        QMetaObject::invokeMethod(NEED("providerSearch"), "focusField");
        QTest::keyClick(sw(app), Qt::Key_Down);
        QTRY_VERIFY(sw(app)->activeFocusItem() == header(0));
        QTest::keyClick(sw(app), Qt::Key_End);
        QTRY_VERIFY(sw(app)->activeFocusItem() == header(fal));
        QTest::keyClick(sw(app), Qt::Key_Return);
        QTRY_VERIFY(find(sw(app), QStringLiteral("providerBody-%1").arg(fal)));
        QTest::keyClick(sw(app), Qt::Key_Down); // Down from the last header goes on to "Add a computer or service"
        QTRY_VERIFY(sw(app)->activeFocusItem() == NEED("providerCatalogue")->property("header").value<QQuickItem *>());
        QTest::keyClick(sw(app), Qt::Key_Up);
        QTRY_VERIFY(sw(app)->activeFocusItem() == header(fal));
        // The bug of Advanced by place: open for fal.ai, then move fal.ai up.
        QTest::qWait(300); // the body grows over 160 ms
        test_support::grab(sw(app)); // a grab polishes the layout: the chip is where it will be clicked
        QVERIFY(!find(sw(app), QStringLiteral("providerName-%1").arg(fal))); // a cloud service keeps its name under Advanced
        click(app, NEED(QStringLiteral("providerAdvanced-%1").arg(fal)));
        NEED(QStringLiteral("providerName-%1").arg(fal));
        header(fal)->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(sw(app), Qt::Key_Up, Qt::AltModifier);
        QTRY_COMPARE(app.settings.providers().at(fal - 1).toMap().value("name").toString(), QStringLiteral("fal.ai"));
        QTRY_VERIFY(sw(app)->activeFocusItem() == header(fal - 1)); // the focus stayed with the service
        QVERIFY(find(sw(app), QStringLiteral("providerBody-%1").arg(fal - 1))); // and so did its open row
        NEED(QStringLiteral("providerName-%1").arg(fal - 1)); // and its Advanced
        QVERIFY(!find(sw(app), QStringLiteral("providerBody-%1").arg(fal)));
        // Opening the row that took its old place closes this one (one at a time).
        header(fal)->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(sw(app), Qt::Key_Return);
        QTRY_VERIFY(!find(sw(app), QStringLiteral("providerBody-%1").arg(fal - 1)));
        NEED(QStringLiteral("providerBody-%1").arg(fal));
        // Back to fal.ai: Tab to its switch, then into its body; Escape closes the row, then Settings.
        header(fal - 1)->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(sw(app), Qt::Key_Return);
        QTRY_VERIFY(find(sw(app), QStringLiteral("providerBody-%1").arg(fal - 1)));
        QTest::keyClick(sw(app), Qt::Key_Tab);
        QCOMPARE(sw(app)->activeFocusItem(), NEED(QStringLiteral("providerLifecycle-%1").arg(fal - 1)));
        QTest::keyClick(sw(app), Qt::Key_Tab);
        QCOMPARE(sw(app)->activeFocusItem(), NEED(QStringLiteral("providerTrash-%1").arg(fal - 1)));
        QTest::keyClick(sw(app), Qt::Key_Tab);
        QTRY_VERIFY(NEED(QStringLiteral("providerKey-%1").arg(fal - 1))->isAncestorOf(sw(app)->activeFocusItem()));
        QTest::keyClick(sw(app), Qt::Key_Escape); // one layer per press: the row, with the focus on its header
        QTRY_VERIFY(!find(sw(app), QStringLiteral("providerBody-%1").arg(fal - 1)));
        QTRY_VERIFY(sw(app)->activeFocusItem() == header(fal - 1));
        QVERIFY(panelOpen(sw(app)));
        // Removing a service with no key stored needs no question; the focus goes to the next header (the previous, when it was the last).
        QTest::keyClick(sw(app), Qt::Key_Return);
        QTRY_VERIFY(find(sw(app), QStringLiteral("providerBody-%1").arg(fal - 1)));
        QTest::qWait(300);
        test_support::grab(sw(app));
        click(app, NEED(QStringLiteral("providerTrash-%1").arg(fal - 1)));
        QTRY_VERIFY(NEED("providerRemoveKeep")->hasActiveFocus()); // the trash always asks, with Keep focused
        QTest::keyClick(sw(app), Qt::Key_Escape); // Escape keeps it
        QTRY_VERIFY(!find(sw(app), "providerRemoveKeep"));
        QCOMPARE(app.settings.providers().size(), fal + 1);
        click(app, NEED(QStringLiteral("providerTrash-%1").arg(fal - 1)));
        click(app, NEED("providerRemoveGo"));
        QTRY_COMPARE(app.settings.providers().size(), fal);
        QTRY_VERIFY(sw(app)->activeFocusItem() == header(fal - 1));
        QTest::keyClick(sw(app), Qt::Key_Escape); // closed: Escape is the panel's
        QTRY_VERIFY(!panelOpen(sw(app)));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void keymapPageOpensTheFileAndShowsItsProblems() {
        App app(load(emptyDoc));
        QVERIFY(app.open());
        const QString keymap = fugue::CommandRegistry::keymapPath();
        QVERIFY(keymap.startsWith(m_config.path()));
        QFile::remove(keymap);
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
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
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        for (const QString &page : QStringList{"cache", "folders", "general", "keymap", "packs", "providers", "run", "theme"}) {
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
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        sw(app)->resize(sw(app)->width(), 420);
        int overflowing = 0;
        for (const QString &index : QStringList{"general", "folders", "run", "providers", "keymap", "theme"}) {
            click(app, NEED("settingsPage-" + index));
            QTest::qWait(60);
            QQuickItem *page = nullptr;
            QTRY_VERIFY2((page = [&] {
                QQuickItem *found = nullptr;
                for (QQuickItem *flick : sw(app)->findChildren<QQuickItem *>())
                    if (flick->property("contentHeight").isValid() && scroll_checks::barOf(flick) && flick->isVisible())
                        found = flick;
                return found;
            }()), "no page");
            QCOMPARE(page->property("contentY").toReal(), 0.0); // the page before was scrolled; this one starts at its top
            QQuickItem *bar = scroll_checks::barOf(page);
            if (!bar->isVisible())
                continue;
            ++overflowing;
            const QString under = scroll_checks::contentUnderBar(page, bar);
            QVERIFY2(under.isEmpty(), qPrintable(QStringLiteral("page %1: %2").arg(index, under)));
            const QString failed = scroll_checks::scrollsByWheelAndThumb(sw(app), page);
            QVERIFY2(failed.isEmpty(), qPrintable(QStringLiteral("page %1: %2").arg(index, failed)));
            page->setProperty("contentY", page->property("contentHeight").toReal() - page->height()); // left at its foot
        }
        QVERIFY(overflowing > 0);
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
        runpod.on("POST", "/v2/pods/pod123/action", [](const fugue::test::HttpRequest &) { return fugue::test::HttpResponse{200, "{}"}; }); // terminate
        runpod.on("GET", "/v2/pods/pod123", [](const fugue::test::HttpRequest &request) { // only the account of rpa_NEWKEY456 knows the pod
            return request.headers.value("authorization") == "Bearer rpa_NEWKEY456" ? fugue::test::HttpResponse{200, R"({"id":"pod123"})"}
                                                                                    : fugue::test::HttpResponse{404, R"({"detail":"pod not found"})"};
        });
        qputenv("FUGUE_RUNPOD_API", runpod.origin() + "/v2");
        App app(load(emptyDoc), {}, Look{qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("tokyo-night")), 12});
        QVERIFY(app.open());
        app.settings.runpod()->setTickMs(50); // what the test writes in runpod.json shows at once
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
            QVERIFY(test_support::grab(sw(app)).save(QStringLiteral("%1/runpod-%2-%3.png").arg(out, name, tag)));
        };
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        sw(app)->resize(1300, 1000);
        click(app, NEED("settingsPage-providers"));
        const QString rowName = QStringLiteral("providerRow-%1").arg(row);
        click(app, NEED(rowName));
        QTRY_VERIFY(openAndGrown(sw(app), rowName));
        QVERIFY(NEED(QStringLiteral("providerLifecycle-%1").arg(row))->property("dimmed").toBool()); // no key, and the row says so
        QVERIFY(NEED("runpodStartRow")->property("hint").toString().contains("key"));
        QCOMPARE(NEED(rowName)->property("status").toString(), QString("Needs a key"));
        QVERIFY(NEED("runpodAccountKey")->isVisible()); // the one key is the RunPod heading's: its tray is open while there is none
        QCOMPARE(QAccessible::queryAccessibleInterface(NEED("runpodAccountToggle"))->text(QAccessible::Name), QString("Hide the RunPod account"));
        // The eye (SettingsParts.KeyEye, as a service Key's) shows what is typed, and hides it again.
        click(app, NEED("runpodAccountKeyShow"));
        QTRY_VERIFY(NEED("runpodAccountKey")->property("reveal").toBool());
        click(app, NEED("runpodAccountKeyShow"));
        QTRY_VERIFY(!NEED("runpodAccountKey")->property("reveal").toBool());
        // A click on the RunPod heading focuses it (for Alt+Up/Down) and leaves the tray as it is (#1025).
        QQuickItem *heading = nullptr;
        for (int i = 0; !heading && find(sw(app), QStringLiteral("providerMachine-%1").arg(i)); ++i)
            if (QQuickItem *at = find(sw(app), QStringLiteral("providerMachine-%1").arg(i)); QAccessible::queryAccessibleInterface(at)->text(QAccessible::Name) == "RunPod")
                heading = at;
        QVERIFY(heading);
        click(app, heading);
        QTRY_VERIFY(heading->hasActiveFocus());
        QVERIFY(NEED("runpodAccountKey")->isVisible());
        QVERIFY(!find(sw(app), QStringLiteral("providerKey-%1").arg(row))); // no Key on the line
        QCOMPARE(NEED("runpodBudget")->property("value").toString(), QString("2")); // the defaults are values, not hints
        QCOMPARE(NEED("runpodIdle")->property("value").toString(), QString("10"));
        QVERIFY(runpod.requestsTo("GET", "/v2/catalog/gpus?include=AVAILABILITY&product=POD&cloud=SECURE").isEmpty()); // nothing asked without a key
        shot("1-empty");
        shot("1-empty-end", NEED(QStringLiteral("providerLifecycle-%1").arg(row))); // the end of the setup: Start, and what it waits for
        // A click on the eye, or Tab to it, while typing shows the key as typed: nothing is saved, nothing is cleared (#1043). Enter saves.
        QQuickItem *keyInput = qvariant_cast<QQuickItem *>(NEED("runpodAccountKey")->property("input"));
        click(app, NEED("runpodAccountKey"));
        for (const char c : QByteArray("rpa_TYPED"))
            QTest::keyClick(sw(app), c);
        click(app, NEED("runpodAccountKeyShow"));
        QTRY_VERIFY(NEED("runpodAccountKey")->property("reveal").toBool());
        QCOMPARE(keyInput->property("text").toString(), QString("rpa_TYPED"));
        QCOMPARE(keyInput->property("echoMode").toInt(), 0); // TextInput.Normal: shown as typed
        QVERIFY(fugue::RunPodSecrets().apiKey().isEmpty());
        keyInput->forceActiveFocus();
        QTest::keyClick(sw(app), Qt::Key_Tab); // Tab from the field to the eye
        QVERIFY(NEED("runpodAccountKeyShow")->hasActiveFocus());
        QVERIFY(fugue::RunPodSecrets().apiKey().isEmpty());
        QCOMPARE(keyInput->property("text").toString(), QString("rpa_TYPED"));
        keyInput->forceActiveFocus();
        QTest::keyClick(sw(app), Qt::Key_Return);
        QTRY_COMPARE(fugue::RunPodSecrets().apiKey(), QString("rpa_TYPED"));
        QTRY_VERIFY(!NEED("runpodAccountKey")->property("reveal").toBool()); // a commit hides it again

        // The key is all a person types: the catalog comes by itself and the cheapest available GPU with 24 GB is chosen, first; the
        // GPU row is one line (no list of 33 chips).
        QCOMPARE(app.settings.setProviderField(row, "key", "rpa_NOTAREALKEY123"), QString());
        QTRY_COMPARE(app.settings.providers().at(row).toMap().value("keySet").toBool(), true);
        QTRY_COMPARE(NEED("runpodGpus")->property("hint").toString(), QString("1. RTX A5000 24 GB · $0.29 per hour"));
        QTRY_VERIFY(!NEED(QStringLiteral("providerLifecycle-%1").arg(row))->property("dimmed").toBool());
        QVERIFY(NEED("runpodStartRow")->property("hint").toString().contains("RTX A5000 at $0.29 per hour"));
        QVERIFY(NEED("runpodStartRow")->property("hint").toString().contains("$2.00"));
        shot("2-ready", NEED(QStringLiteral("providerLifecycle-%1").arg(row)));

        // Change… opens the picker with the focus in the search, which filters as you type; Down goes into the table, Space ticks the
        // row (second in the order); Escape clears the search first; Enter is OK and writes the order.
        click(app, NEED("runpodGpusChange"));
        QQuickItem *search = NEED("runpodGpuSearch");
        QTRY_VERIFY(search->property("hasFocus").toBool());
        QQuickItem *table = NEED("runpodGpuTable");
        QCOMPARE(table->property("count").toInt(), 33);
        QTest::keyClick(sw(app), Qt::Key_A);
        QTest::keyClick(sw(app), Qt::Key_6);
        QTRY_COMPARE(table->property("count").toInt(), 1);
        shot("5-picker-search");
        QTest::keyClick(sw(app), Qt::Key_Down);
        QTRY_VERIFY(table->hasActiveFocus());
        QTest::keyClick(sw(app), Qt::Key_Space);
        QTRY_COMPARE(app.settings.runpod()->picker()->chosenIds(), (QStringList{"NVIDIA RTX A5000", "NVIDIA RTX A6000"}));
        QTest::keyClick(sw(app), Qt::Key_Escape); // clears the search, the picker stays
        QTRY_COMPARE(table->property("count").toInt(), 33);
        QVERIFY(find(sw(app), "runpodGpuPickerCard"));
        click(app, NEED("runpodGpuVram-24"));
        QTRY_COMPARE(table->property("count").toInt(), 22);
        NEED("runpodGpuOrder")->forceActiveFocus(Qt::TabFocusReason); // Alt+Down moves the first back: the A6000 is tried first
        QTest::keyClick(sw(app), Qt::Key_Down, Qt::AltModifier);
        QTRY_COMPARE(app.settings.runpod()->picker()->chosenIds(), (QStringList{"NVIDIA RTX A6000", "NVIDIA RTX A5000"}));
        app.settings.runpod()->picker()->move(0, 1); // and back, for the question below
        shot("6-picker");
        click(app, NEED("runpodGpuVram-48"));
        QTRY_COMPARE(table->property("count").toInt(), 14);
        shot("7-picker-48gb");
        search->setProperty("text", "");
        QMetaObject::invokeMethod(search, "focusField");
        QTest::keyClick(sw(app), Qt::Key_Return);
        QTRY_VERIFY(!find(sw(app), "runpodGpuPickerCard"));
        QTRY_COMPARE(NEED("runpodGpus")->property("hint").toString(), QString("1. RTX A5000 24 GB · 2. RTX A6000 48 GB · $0.29–$0.49 per hour"));
        // Cancel leaves the settings as they were.
        click(app, NEED("runpodGpusChange"));
        QTRY_VERIFY(NEED("runpodGpuSearch")->property("hasFocus").toBool());
        app.settings.runpod()->picker()->recommend(80);
        QTest::keyClick(sw(app), Qt::Key_Escape);
        QTRY_VERIFY(!find(sw(app), "runpodGpuPickerCard"));
        QVERIFY(NEED("runpodGpus")->property("hint").toString().startsWith("1. RTX A5000"));

        // Enter on Start asks, with the focus on Cancel; Escape takes the question back.
        NEED(QStringLiteral("providerLifecycle-%1").arg(row))->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(sw(app), Qt::Key_Return);
        QQuickItem *ask = NEED("runpodConfirm");
        QTRY_VERIFY(NEED("runpodConfirmCancel")->hasActiveFocus());
        QTRY_VERIFY(ask->property("hint").toString().contains("per second")); // after the catalog answered
        QVERIFY(ask->property("hint").toString().contains("RunPod"));
        QVERIFY(ask->property("hint").toString().contains("1. NVIDIA RTX A5000 (24 GB), $0.29 per hour"));
        QVERIFY(ask->property("hint").toString().contains("2. NVIDIA RTX A6000 (48 GB), $0.49 per hour"));
        QVERIFY(ask->property("hint").toString().contains("ended when it has cost $2.00"));
        QVERIFY(NEED("runpodGpusChange")->property("dimmed").toBool()); // the list it names stays as shown
        shot("3-confirm", ask);
        QTest::keyClick(sw(app), Qt::Key_Escape);
        QTRY_VERIFY(!find(sw(app), "runpodConfirm"));
        QVERIFY(panelOpen(sw(app))); // Escape answered the question, not the panel
        QVERIFY(runpod.requestsTo("POST", "/v2/pods").isEmpty()); // asked, and nothing was started
        click(app, NEED(QStringLiteral("providerLifecycle-%1").arg(row)));
        click(app, NEED("runpodConfirmCancel"));
        QTRY_VERIFY(!find(sw(app), "runpodConfirm"));
        QVERIFY(runpod.requestsTo("POST", "/v2/pods").isEmpty());
        // "Start pod: RunPod" of the Run on menu (Main.qml) is the same Start: the closed row opens on the question.
        QObject *panel = sw(app)->findChild<QObject *>("settingsPanel");
        QVERIFY(QMetaObject::invokeMethod(panel, "openServiceRow", Q_ARG(QString, "")));
        QTRY_VERIFY(!find(sw(app), "runpodGpusChange"));
        QVERIFY(QMetaObject::invokeMethod(panel, "startPod", Q_ARG(QString, "RunPod")));
        QTRY_VERIFY(find(sw(app), "runpodConfirm"));
        QCOMPARE(panel->property("openService").toString(), QString("RunPod"));
        click(app, NEED("runpodConfirmCancel"));
        QTRY_VERIFY(!find(sw(app), "runpodConfirm"));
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
        QTRY_COMPARE(NEED(QStringLiteral("providerLifecycle-%1").arg(row))->property("glyph").toString(), QString("square")); // the same button now stops
        QCOMPARE(NEED(QStringLiteral("providerLifecycle-%1").arg(row))->property("tip").toString(), QString("Stop RunPod"));
        QCOMPARE(app.settings.providers().at(row).toMap().value("statusText").toString(), QString("Pod running"));
        QTRY_VERIFY(NEED("runpodAccountKeyClear")->property("dimmed").toBool()); // clearing the key waits until the pod is stopped
        QVERIFY(NEED("runpodAccountKey")->isEnabled()); // a new one does not: it is checked against the pod first
        QTRY_VERIFY(NEED("runpodGroupBadge")->property("text").toString().startsWith("1 pod running · $")); // the heading sums what runs
        QVERIFY(NEED(QStringLiteral("providerTrash-%1").arg(row))->property("dimmed").toBool()); // the trash waits for the pod
        QVERIFY(NEED(QStringLiteral("providerTrash-%1").arg(row))->property("tip").toString().contains("Stop the pod"));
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
        type(app, NEED("runpodAccountKey"), "rpa_OTHERACCOUNT");
        QTRY_VERIFY(app.settings.runpod()->keyChecking() || !runpod.requestsTo("GET", "/v2/pods/pod123").isEmpty());
        QTRY_VERIFY(NEED("settingsError")->property("text").toString().contains("can't see the running pod"));
        QCOMPARE(fugue::RunPodSecrets().apiKey(), QString("rpa_NOTAREALKEY123"));
        type(app, NEED("runpodAccountKey"), "rpa_NEWKEY456");
        QTRY_COMPARE(fugue::RunPodSecrets().apiKey(), QString("rpa_NEWKEY456"));
        QTRY_VERIFY(!find(sw(app), "settingsError") || !find(sw(app), "settingsError")->isVisible());
        // Stop, on the line, ends this entry's pod and nothing else: the entry and the key stay, and the button is Start again.
        click(app, NEED(QStringLiteral("providerLifecycle-%1").arg(row)));
        QTRY_VERIFY(!runpod.requestsTo("POST", "/v2/pods/pod123/action").isEmpty());
        QTRY_COMPARE(NEED(QStringLiteral("providerLifecycle-%1").arg(row))->property("glyph").toString(), QString("play"));
        QCOMPARE(fugue::RunPodSecrets().apiKey(), QString("rpa_NEWKEY456"));
        QVERIFY(find(sw(app), QStringLiteral("providerRow-%1").arg(row)));
    }

    // The line's one button on a pod that bills (review of the Start/Stop slice): a pod with its id, booting or stale, can be stopped at once and
    // the stop posts terminate; the round trip before there is an id (a recorded start with no pod yet) waits, trash included; Start on an entry
    // that was off turns it on and asks; Stop ends this entry's pod and leaves another entry's alone.
    void runpodLineStopsABootingPodAndOnlyThatOne() {
        struct Clean {
            Clean() { QFile::remove(fugue::runPodStatePath()); }
            ~Clean() { QFile::remove(fugue::runPodStatePath()); }
        } clean;
        fugue::test::FakeHttpServer runpod;
        QVERIFY(runpod.listen());
        runpod.on("GET", "/v2/catalog/gpus?include=AVAILABILITY&product=POD&cloud=SECURE", [](const fugue::test::HttpRequest &) {
            return fugue::test::HttpResponse{200, realisticCatalog()};
        });
        for (const char *id : {"podaaa111", "podbbb222"})
            runpod.on("POST", QByteArray("/v2/pods/") + id + "/action", [](const fugue::test::HttpRequest &) { return fugue::test::HttpResponse{200, "{}"}; });
        qputenv("FUGUE_RUNPOD_API", runpod.origin() + "/v2");
        App app(load(emptyDoc));
        QVERIFY(app.open());
        app.settings.runpod()->setTickMs(50); // what the test writes in runpod.json shows at once
        QCOMPARE(app.settings.addPreset("runpod"), QString());
        QCOMPARE(app.settings.addPreset("runpod"), QString());
        const int a = app.settings.providers().size() - 2, b = a + 1;
        const auto name = [&](int row) { return app.settings.providers().at(row).toMap().value("name").toString(); };
        QVERIFY(fugue::RunPodSecrets().setApiKey("rpa_NOTAREALKEY123").isEmpty());
        QCOMPARE(app.settings.setProviderField(a, "gpus", "NVIDIA RTX A5000"), QString());
        QCOMPARE(app.settings.setProviderField(b, "gpus", "NVIDIA RTX A5000"), QString());
        QCOMPARE(app.settings.setProviderField(a, "volume_id", "vol1"), QString());
        const auto record = [&](const QString &instance, const QString &state, const QString &podId, const QString &nonce) {
            fugue::RunPodState pod;
            pod.state = state;
            pod.podId = podId;
            pod.nonce = nonce;
            pod.gpuId = "NVIDIA RTX A5000";
            pod.gpuName = "RTX A5000";
            pod.pricePerHour = 0.29;
            pod.startedAt = QDateTime::currentDateTimeUtc();
            pod.lastActivity = pod.startedAt;
            pod.budgetUsd = 2;
            pod.ownerPid = QCoreApplication::applicationPid(); // a start in progress by a live process
            pod.heartbeat = pod.startedAt;
            return std::pair<QString, QJsonObject>(instance, pod.toJson());
        };
        const auto write = [&](QList<std::pair<QString, QJsonObject>> pods) {
            QJsonObject all;
            for (const auto &pod : pods)
                all.insert(pod.first, pod.second);
            QDir().mkpath(QFileInfo(fugue::runPodStatePath()).path());
            QVERIFY(fugue::writeJsonFile(fugue::runPodStatePath(), all).isEmpty());
        };
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        click(app, NEED("settingsPage-providers"));
        const auto chip = [&](int row) { return NEED(QStringLiteral("providerLifecycle-%1").arg(row)); };
        const auto trash = [&](int row) { return NEED(QStringLiteral("providerTrash-%1").arg(row)); };
        // A pod with its id that is still booting, with nothing busy (left by a process that died): stoppable at once, labelled Stop.
        write({record(name(a), "starting", "podaaa111", QString()), record(name(b), "ready", "podbbb222", QString())});
        
        QTRY_COMPARE(chip(a)->property("tip").toString(), QStringLiteral("Stop %1").arg(name(a)));
        QTRY_VERIFY(!chip(a)->property("dimmed").toBool());
        QCOMPARE(chip(a)->property("glyph").toString(), QString("square"));
        QVERIFY(trash(a)->property("dimmed").toBool()); // a held pod: the trash waits for Stop
        QTRY_VERIFY(NEED("runpodGroupBadge")->property("text").toString().startsWith("2 pods running · $0.58/h · $")); // the heading sums both
        // The account tray's volume rows are made once, not again each second as the pods' costs tick (#1025).
        click(app, NEED("runpodAccountToggle"));
        const QPointer<QQuickItem> volume = NEED("runpodAccountVolume-0");
        QVERIFY(volume->property("label").toString().contains("vol1"));
        const int tick = app.settings.runpod()->tick();
        QTRY_VERIFY(app.settings.runpod()->tick() >= tick + 2);
        QVERIFY(volume); // not deleted
        QCOMPARE(NEED("runpodAccountVolume-0"), volume.data());
        click(app, NEED("runpodAccountToggle"));
        click(app, chip(a));
        QTRY_VERIFY(!runpod.requestsTo("POST", "/v2/pods/podaaa111/action").isEmpty());
        QVERIFY(runpod.requestsTo("POST", "/v2/pods/podbbb222/action").isEmpty()); // the other entry's pod is left alone
        QCOMPARE(fugue::RunPodSecrets().apiKey(), QString("rpa_NOTAREALKEY123")); // and the key stays
        // Start on an entry that was off: it is turned on, and the price question opens.
        QFile::remove(fugue::runPodStatePath());
        QCOMPARE(app.settings.setProviderField(b, "enabled", false), QString());
        QTRY_COMPARE(chip(b)->property("glyph").toString(), QString("play"));
        click(app, chip(b));
        QTRY_VERIFY(app.settings.providers().at(b).toMap().value("enabled").toBool());
        QTRY_VERIFY(find(sw(app), "runpodConfirm"));
        QCOMPARE(app.settings.runpod()->questionFor(), name(b));
        app.settings.runpod()->cancelStart();
        // The trash of one: the key stays, for the other entry, which the question names.
        QTRY_VERIFY(!trash(a)->property("dimmed").toBool());
        click(app, trash(a));
        QTRY_VERIFY(NEED("providerRemoveText")->isVisible());
        QVERIFY2(NEED("providerRemoveText")->property("text").toString().contains(QStringLiteral("The RunPod key stays: %1 uses it.").arg(name(b))),
                 qPrintable(NEED("providerRemoveText")->property("text").toString()));
        click(app, NEED("providerRemoveKeep"));
        QTRY_VERIFY(!find(sw(app), "providerRemoveText"));
        // Before any pod id: a start that is only recorded (the create call is out). Start/Stop and the trash wait.
        write({record(name(a), "creating", QString(), "nonce1")});
        QTRY_VERIFY(trash(a)->property("dimmed").toBool());
        QTRY_VERIFY(chip(a)->property("dimmed").toBool());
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
            QVERIFY(test_support::grab(sw(app)).save(QStringLiteral("%1/runpod-dc-%2-%3.png").arg(out, name, tag)));
        };
        const auto value = [&](const QString &name) {
            for (const QVariant &f : app.settings.providers().at(row).toMap().value("fields").toList())
                if (f.toMap().value("name").toString() == name)
                    return f.toMap().value("value").toString();
            return QString();
        };
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        sw(app)->resize(1300, 1100);
        click(app, NEED("settingsPage-providers"));
        const QString rowName = QStringLiteral("providerRow-%1").arg(row);
        click(app, NEED(rowName));
        QTRY_VERIFY(openAndGrown(sw(app), rowName));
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
        QTest::keyClick(sw(app), Qt::Key_E);
        QTest::keyClick(sw(app), Qt::Key_U);
        QTRY_COMPARE(dcs->count(), 1); // "eu": Any and the others no longer match
        QCOMPARE(ids(), QStringList{"EU-RO-1"});
        QTest::keyClick(sw(app), Qt::Key_Escape); // clears the search
        QTRY_COMPARE(dcs->count(), 4);
        // Any is the choice: OK writes an empty id (sends no dataCenterIds), and Cancel leaves a choice alone.
        QVERIFY(dcs->select("EU-RO-1"));
        click(app, NEED("runpodDcCancel"));
        QTRY_VERIFY(!find(sw(app), "runpodDcPickerCard"));
        QCOMPARE(value("datacenter"), QString());
        click(app, NEED("runpodDataCenterChange"));
        QTRY_VERIFY(find(sw(app), "runpodDcPickerCard"));
        QVERIFY(dcs->select("EU-RO-1"));
        click(app, NEED("runpodDcOk"));
        QTRY_VERIFY(!find(sw(app), "runpodDcPickerCard"));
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
        QTest::keyClick(sw(app), Qt::Key_A);
        QTest::keyClick(sw(app), Qt::Key_6);
        QTRY_COMPARE(gpus->count(), 1);
        shot("3-gpu-picker");
        const int gpuAsks = int(runpod.requestsTo("GET", "/v2/catalog/gpus?include=AVAILABILITY&product=POD&cloud=SECURE").size());
        const int dcAsks = int(runpod.requestsTo("GET", "/v2/catalog/datacenters?include=GPU_AVAILABILITY").size());
        click(app, NEED("runpodGpuRefresh"));
        QTRY_COMPARE(int(runpod.requestsTo("GET", "/v2/catalog/gpus?include=AVAILABILITY&product=POD&cloud=SECURE").size()), gpuAsks + 1);
        QTRY_COMPARE(int(runpod.requestsTo("GET", "/v2/catalog/datacenters?include=GPU_AVAILABILITY").size()), dcAsks + 1);
        QTRY_VERIFY(!app.settings.runpod()->pickerBusy());
        QVERIFY(find(sw(app), "runpodGpuPickerCard")); // still open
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
        QTest::keyClick(sw(app), Qt::Key_Escape); // the search
        QTest::keyClick(sw(app), Qt::Key_Escape); // the dialog
        QTRY_VERIFY(!find(sw(app), "runpodGpuPickerCard"));

        // A network volume fixes the data center: the row says so and Change… is dimmed.
        QCOMPARE(app.settings.setProviderField(row, "volume_id", "vol1"), QString());
        QTRY_VERIFY(NEED("runpodDataCenterChange")->property("dimmed").toBool());
        QVERIFY(NEED("runpodDataCenterRow")->property("hint").toString().contains("fixed by the network volume"));
        QVERIFY(NEED("runpodDataCenterChange")->property("tip").toString().contains("Fixed by the network volume"));
        // With a volume and no data center (a volume pasted in) the picker has no Any and only the data centers that hold volumes.
        QCOMPARE(app.settings.setProviderField(row, "datacenter", ""), QString());
        QTRY_VERIFY(!NEED("runpodDataCenterChange")->property("dimmed").toBool());
        click(app, NEED("runpodDataCenterChange"));
        QTRY_VERIFY(find(sw(app), "runpodDcPickerCard"));
        QVERIFY(dcs->volumeOnly());
        QCOMPARE(ids(), (QStringList{"US-KS-2", "EU-RO-1"})); // no Any, no Japan (no volumes there)
        QVERIFY(NEED("runpodDcOk")->property("dimmed").toBool()); // none chosen: a volume needs one
        shot("5-volume-picker");
        QVERIFY(dcs->select("US-KS-2"));
        click(app, NEED("runpodDcOk"));
        QTRY_VERIFY(!find(sw(app), "runpodDcPickerCard"));
        QCOMPARE(value("datacenter"), QString("US-KS-2"));

        // Making a volume needs a real data center: with none, Create opens the picker without Any.
        QCOMPARE(app.settings.setProviderField(row, "volume_id", ""), QString());
        QCOMPARE(app.settings.setProviderField(row, "datacenter", ""), QString());
        click(app, NEED("runpodStorage"));
        QTRY_VERIFY(find(sw(app), "runpodVolumeCreate"));
        click(app, NEED("runpodVolumeCreate"));
        QTRY_VERIFY(find(sw(app), "runpodDcPickerCard"));
        QVERIFY(dcs->volumeOnly());
        QCOMPARE(dcs->count(), 2);
        click(app, NEED("runpodDcCancel"));
        QTRY_VERIFY(!find(sw(app), "runpodDcPickerCard"));
        QCOMPARE(value("datacenter"), QString());

        // A stored id RunPod does not list is kept, shown first with a warning, and the row warns.
        QCOMPARE(app.settings.setProviderField(row, "datacenter", "MARS-1"), QString());
        QTRY_VERIFY(find(sw(app), "runpodDataCenterProblem"));
        QVERIFY(NEED("runpodDataCenterProblem")->property("hint").toString().contains("does not list the data center MARS-1"));
        QVERIFY(NEED("runpodDataCenterRow")->property("hint").toString().startsWith("MARS-1"));
        click(app, NEED("runpodDataCenterChange"));
        QTRY_VERIFY(find(sw(app), "runpodDcPickerCard"));
        QCOMPARE(ids().first(), QString("MARS-1"));
        QVERIFY(!dcs->data(dcs->index(0), fugue::RunPodDataCenterPicker::WarningRole).toString().isEmpty());
        QCOMPARE(dcs->selected(), QString("MARS-1"));
        click(app, NEED("runpodDcOk"));
        QTRY_VERIFY(!find(sw(app), "runpodDcPickerCard"));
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
            QVERIFY(test_support::grab(sw(app)).save(QStringLiteral("%1/runpod-log-%2-%3.png").arg(out, shotName, tag)));
        };
        app.openSettingsWindow();
        QTRY_VERIFY(panelOpen(sw(app)));
        sw(app)->resize(1300, 1000);
        click(app, NEED("settingsPage-providers"));
        const QString rowName = QStringLiteral("providerRow-%1").arg(row);
        click(app, NEED(rowName));
        QTRY_VERIFY(openAndGrown(sw(app), rowName));
        QVERIFY(!find(sw(app), "runpodLog")); // no pod, no chip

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
        QTRY_VERIFY(find(sw(app), "runpodLog"));
        QVERIFY(wires.empty()); // the chip is there, and nothing is read yet

        click(app, NEED("runpodLog"));
        QQuickItem *card = NEED("podLogCard");
        QTRY_VERIFY(model->logOpen());
        QTRY_COMPARE(wires.size(), size_t(1));
        QCOMPARE(wires[0]->url.path(), QString("/v2/pods/pod123/logs"));
        QCOMPARE(wires[0]->url.query(), QString("tail=500"));
        QCOMPARE(model->logLines()->rowCount(), 1);
        QVERIFY(NEED("podLogState")->property("text").toString().contains("first line")); // a quiet stream says why, not a blank pane
        QTRY_VERIFY(!find(sw(app), "podLogEmpty")); // Fugue's own line is there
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
        QVERIFY(!find(sw(app), "podLogToEnd"));
        shot("2-lines");
        // Scrolled up, it stays where it is, and says how to get back.
        list->setProperty("contentY", 0);
        QTest::keyClick(sw(app), Qt::Key_PageDown);
        QTest::keyClick(sw(app), Qt::Key_Home);
        QTRY_VERIFY(find(sw(app), "podLogToEnd"));
        wires[0]->calls.data(QByteArray("id: 3000-01-01T00:00:00Z/1\ndata: {\"ts\":\"3000-01-01T00:00:00Z\",\"source\":\"container\",\"line\":\"later\"}\n\n"));
        QTRY_COMPARE(model->logLines()->rowCount(), 122);
        QVERIFY(!list->property("atYEnd").toBool());
        shot("3-scrolled-up");
        QTest::keyClick(sw(app), Qt::Key_End);
        QTRY_VERIFY(!find(sw(app), "podLogToEnd"));

        // Copy all: every line as text.
        click(app, NEED("podLogCopy"));
        const QString copied = QGuiApplication::clipboard()->text();
        QVERIFY(copied.contains("<b>Pulling</b> layer 2"));
        QVERIFY(copied.contains("fugue Asking RunPod"));
        QCOMPARE(copied.count(QLatin1Char('\n')), 122);

        // Escape closes it and ends the stream.
        QTest::keyClick(sw(app), Qt::Key_Escape);
        QTRY_VERIFY(!find(sw(app), "podLogCard"));
        QVERIFY(!model->logOpen());
        QVERIFY(wires[0]->cancelled);
        QVERIFY(panelOpen(sw(app))); // Escape closed the log, not the panel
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
        QQuickItem *stop = mainItem(app, "quitStopPod");
        QTRY_VERIFY(stop->property("activeFocus").toBool()); // Enter is Stop
        QVERIFY(!mainItem(app, "quitKeep")->property("primary").toBool()); // Keep working is neutral here: the accent is Stop it and quit
        QVERIFY(mainItem(app, "quitStopPod")->property("primary").toBool());
        QVERIFY(mainItem(app, "quitAnyway")->property("text").toString().contains("Keep it running"));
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

    // A pod that is still starting cannot be kept: quitting ends it (~RunPod), so the question has no "Keep it running and quit".
    void quitOffersNoKeepForAStartingPod() {
        struct Clean {
            Clean() { QFile::remove(fugue::runPodStatePath()); }
            ~Clean() { QFile::remove(fugue::runPodStatePath()); }
        } clean;
        App app(load(emptyDoc), {}, Look{QStringLiteral("tokyo-night"), 12});
        QVERIFY(app.open());
        QCOMPARE(app.settings.addPreset("runpod"), QString());
        const QString name = app.settings.providers().last().toMap().value("name").toString();
        app.window->resize(900, 560);
        fugue::RunPodState up;
        up.state = "starting";
        up.podId = "pod123";
        up.pricePerHour = 0.69;
        up.startedAt = QDateTime::currentDateTimeUtc();
        QDir().mkpath(QFileInfo(fugue::runPodStatePath()).path());
        QVERIFY(fugue::writeJsonFile(fugue::runPodStatePath(), QJsonObject{{name, up.toJson()}}).isEmpty());
        QVERIFY(app.settings.runpod()->podStarting());
        QVERIFY(!app.commands.mayCloseWindow());
        auto *ask = app.window->findChild<QObject *>("quitAsk");
        QVERIFY(ask);
        QTRY_VERIFY(ask->property("opened").toBool());
        QVERIFY(mainItem(app, "quitStopPod")->property("visible").toBool());
        auto *keep = app.window->findChild<QQuickItem *>("quitAnyway");
        QVERIFY(keep);
        QVERIFY(!keep->isVisible());
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!ask->property("visible").toBool());
    }
};

FUGUE_TEST_MAIN(TestSettingsPanel, QGuiApplication)
#include "test_settings_panel.moc"
