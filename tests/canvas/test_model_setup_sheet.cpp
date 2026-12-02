// The first-run model folder sheet in the real window, by keys alone (#619, the owner's keyboard rule): it opens with the focus on
// Skip, nothing is searched until Search, the focus follows to the primary when looking ends, Space flips a switch, Up and Down move
// between switches, Enter applies (a switch takes no Enter), Escape skips. Fake installs in a scratch home; the real finder.

#include <QDir>
#include <QFile>
#include <QJsonObject>
#include <QQuickItem>
#include <QTemporaryDir>
#include <QtTest>

#include "canvas_app.h"
#include "engine/json.h"
#include "engine/paths.h"
#include "engine/settings.h"

using namespace canvas_test;

namespace {

const QByteArray emptyDoc = R"({"fugue": 1, "graph": {"nodes": {}}})";

void touchFile(const QString &path, qint64 size = 4) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("abc");
    if (size > 3)
        file.resize(size); // sparse: the size shows, nothing is stored
}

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

constexpr qint64 GB = 1000LL * 1000 * 1000;

} // namespace

class TestModelSetupSheet : public QObject {
    Q_OBJECT

    QTemporaryDir m_tree;
    QByteArray m_home;
    QString m_mnt;
    fugue::FinderEnv env() {
        fugue::FinderEnv e;
        e.home = QDir::homePath();
        e.driveParents = {m_mnt};
        e.ownDataDir = e.home + "/.local/share/fugue";
        return e;
    }
    void comfy(const QString &root) {
        QDir().mkpath(root + "/custom_nodes");
        touchFile(root + "/models/checkpoints/flux1-dev-fp8.safetensors", 17 * GB);
        touchFile(root + "/models/checkpoints/sdxl-base-1.0.safetensors", 7 * GB);
        for (int i = 0; i < 24; ++i)
            touchFile(root + QString("/models/loras/style-%1.safetensors").arg(i, 2, 10, QChar('0')), 150 * 1000 * 1000);
        touchFile(root + "/models/vae/ae.safetensors", 335 * 1000 * 1000);
        touchFile(root + "/models/text_encoders/t5xxl_fp8.safetensors", 5 * GB);
    }
    void a1111(const QString &root) {
        touchFile(root + "/webui.py");
        touchFile(root + "/models/Stable-diffusion/dreamshaper-8.safetensors", 2 * GB);
        for (int i = 0; i < 6; ++i)
            touchFile(root + QString("/models/Lora/detail-%1.safetensors").arg(i), 140 * 1000 * 1000);
        touchFile(root + "/models/VAE/sdxl-vae.safetensors", 335 * 1000 * 1000);
    }

    // The sheet, found once the window has made it.
    QObject *sheet(App &app) {
        QObject *found = nullptr;
        [&] { QTRY_VERIFY2((found = app.window->findChild<QObject *>("modelSetupSheet")), "no sheet"); }();
        return found;
    }
    QQuickItem *control(App &app, const QString &name) {
        QQuickItem *item = nullptr;
        [&] { QTRY_VERIFY2((item = find(app.window, name)), qPrintable(name)); }();
        return item;
    }

private slots:
    void initTestCase() {
        m_home = qgetenv("HOME");
        QVERIFY(m_tree.isValid());
        // The scratch home: the finder and the settings both see this one, never the owner's.
        qputenv("HOME", m_tree.filePath("home").toLocal8Bit());
        // The sheet reads the settings and the own model folder from the XDG folders (currentSettings(), dataDir()), not from the
        // App's settings path. ctest's are folders that last between runs (build/test-config/<test>), so a settings.json left there
        // (model_paths) made maybeOffer() false and added in-use rows (22 for 20, 2026-11-28). Scratch ones, and no project.
        for (const char *variable : {"FUGUE_HOME", "FUGUE_PROJECT", "FUGUE_BASE_XDG_CONFIG_HOME", "FUGUE_BASE_XDG_DATA_HOME",
                                     "FUGUE_BASE_XDG_STATE_HOME", "FUGUE_BASE_XDG_CACHE_HOME", "FUGUE_BASE_XDG_RUNTIME_DIR"})
            qunsetenv(variable);
        qputenv("XDG_CONFIG_HOME", m_tree.filePath("xdg-config").toLocal8Bit());
        qputenv("XDG_DATA_HOME", m_tree.filePath("xdg-data").toLocal8Bit());
        m_mnt = m_tree.filePath("mnt");
        QDir().mkpath(QDir::homePath());
        QDir().mkpath(m_mnt);
    }
    void cleanupTestCase() { qputenv("HOME", m_home); }
    void init() {
        QDir(QDir::homePath()).removeRecursively();
        QDir(m_mnt).removeRecursively();
        QDir().mkpath(QDir::homePath());
        QDir().mkpath(m_mnt);
    }

    void keysAloneWalkTheSheet() {
        comfy(QDir::homePath() + "/ComfyUI");
        a1111(m_mnt + "/d/stable-diffusion-webui");
        App app(load(emptyDoc));
        app.settings.modelSetup()->setEnv(env());
        QVERIFY(app.open());
        fugue::ModelSetup &setup = *app.settings.modelSetup();
        QVERIFY(setup.maybeOffer());
        QObject *popup = sheet(app);
        QTRY_VERIFY(popup->property("visible").toBool());
        // Consent: the focus is on Skip, and nothing was searched yet.
        QQuickItem *skip = control(app, "modelSetupSkip");
        QTRY_VERIFY(skip->hasActiveFocus());
        QCOMPARE(setup.phase(), QStringLiteral("consent"));
        QVERIFY(find(app.window, "modelSetupPlace-home"));
        // Tab reaches Search; Enter runs it; the sheet looks, then shows the results with the focus on the primary.
        QTest::keyClick(app.window, Qt::Key_Tab);
        QQuickItem *primary = control(app, "modelSetupPrimary");
        QTRY_VERIFY(primary->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_Return);
        QTRY_COMPARE(setup.phase(), QStringLiteral("results"));
        QCOMPARE(setup.rows().size(), 2);
        QTRY_VERIFY(find(app.window, "modelSetupToggle-0"));
        QTRY_VERIFY(primary->hasActiveFocus());
        // A switch: Space flips it, Down moves to the next, Enter on a switch runs the primary.
        QQuickItem *first = control(app, "modelSetupToggle-0");
        first->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(first->hasActiveFocus());
        QVERIFY(setup.rows().first().toMap().value("on").toBool());
        QTest::keyClick(app.window, Qt::Key_Space);
        QVERIFY(!setup.rows().first().toMap().value("on").toBool());
        QTest::keyClick(app.window, Qt::Key_Space);
        QVERIFY(setup.rows().first().toMap().value("on").toBool());
        QTest::keyClick(app.window, Qt::Key_Down);
        QQuickItem *second = control(app, "modelSetupToggle-1");
        QTRY_VERIFY(second->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_Up);
        QTRY_VERIFY(first->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_Return);
        QTRY_VERIFY(!setup.isOpen());
        QCOMPARE(fugue::readSettings(app.settings.path()).settings.modelPaths.size(), 2);
        // Escape on a rerun skips and writes nothing more.
        const QByteArray before = [&] { QFile f(app.settings.path()); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); }();
        setup.show(false);
        QTRY_VERIFY(popup->property("visible").toBool());
        QTest::keyClick(app.window, Qt::Key_Escape);
        QTRY_VERIFY(!setup.isOpen());
        QFile after(app.settings.path());
        QVERIFY(after.open(QIODevice::ReadOnly));
        QCOMPARE(after.readAll(), before);
    }

    // The focus scrolls the list: arrow and Tab moves past what the list shows bring the focused switch into view, in the consent
    // list and in a long list of results.
    void theFocusedSwitchScrollsIntoView() {
        // Every usual install folder exists: a long consent list.
        for (const char *name : {"ComfyUI/models", "ComfyUI-Shared", "ComfyUI-Installs", "StabilityMatrix/Data/Models", "StabilityMatrix/Models",
                                    "stable-diffusion-webui/models", "stable-diffusion-webui-forge/models", "SwarmUI/Models", "invokeai/models"})
            QDir().mkpath(QDir::homePath() + "/" + QString::fromLatin1(name));
        App app(load(emptyDoc));
        fugue::ModelSetup &setup = *app.settings.modelSetup();
        setup.setEnv(env());
        QVERIFY(app.open());
        app.window->resize(900, 480);
        setup.setFinder([](const fugue::ModelSetup::FinderJob &, const std::function<void(const fugue::FoundFolder &)> &found) {
            for (int i = 0; i < 20; ++i) {
                fugue::FoundFolder folder;
                folder.tool = "ComfyUI";
                folder.path = QString("/models-%1").arg(i, 2, 10, QChar('0'));
                folder.models = 100 - i;
                folder.size = 1000000 * (100 - i);
                found(folder);
            }
            return fugue::FindResult();
        }, true);
        setup.show(true);
        QObject *popup = sheet(app);
        QTRY_VERIFY(popup->property("visible").toBool());
        QQuickItem *list = control(app, "modelSetupList");
        const auto visibleIn = [&](QQuickItem *item) {
            const qreal top = item->mapToItem(list, QPointF(0, 0)).y();
            return top >= 0 && top + item->height() <= list->height() + 1;
        };
        // The consent list: the last place's switch, focused, is in view.
        QQuickItem *last = control(app, "modelSetupPlaceToggle-drive:" + m_mnt);
        last->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(visibleIn(last));
        QVERIFY(list->property("contentY").toReal() > 0);
        // The results: Down along twenty rows keeps the focused switch in view.
        setup.search();
        QTRY_COMPARE(setup.phase(), QStringLiteral("results"));
        QVERIFY(popup->setProperty("showAll", true));
        QCOMPARE(setup.rows().size(), 20);
        QQuickItem *first = control(app, "modelSetupToggle-0");
        first->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(first->hasActiveFocus());
        for (int i = 1; i < 20; ++i) {
            QTest::keyClick(app.window, Qt::Key_Down);
            QQuickItem *row = control(app, QString("modelSetupToggle-%1").arg(i));
            QTRY_VERIFY(row->hasActiveFocus());
            QTRY_VERIFY2(visibleIn(row), qPrintable(QString("row %1").arg(i)));
        }
        QTest::keyClick(app.window, Qt::Key_Up);
        QTRY_VERIFY(visibleIn(control(app, "modelSetupToggle-18")));
    }

    // The sheet's rows start at the start edge and keep clear of the scroll bar on its side, and the two chips under a result (Search again,
    // Add a folder) stand at the start edge too, as the text above them (a Column does not mirror, a bar does): left to right, then right to left.
    void theRowsAndTheChipsStartAtTheStartEdge_data() {
        QTest::addColumn<bool>("mirrored");
        QTest::newRow("left to right") << false;
        QTest::newRow("right to left") << true;
    }
    void theRowsAndTheChipsStartAtTheStartEdge() {
        QFETCH(bool, mirrored);
        QDir().mkpath(QDir::homePath() + "/ComfyUI/models");
        App app(load(emptyDoc));
        fugue::ModelSetup &setup = *app.settings.modelSetup();
        setup.setEnv(env());
        QVERIFY(app.open());
        const auto restore = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
        if (mirrored)
            QGuiApplication::setLayoutDirection(Qt::RightToLeft); // after open: the window's translator sets it from the language
        setup.setFinder([](const fugue::ModelSetup::FinderJob &, const std::function<void(const fugue::FoundFolder &)> &) {
            fugue::FindResult result;
            result.capped = true; // nothing found, and it says it stopped early: Search again is shown
            return result;
        }, true);
        setup.show(true);
        QTRY_VERIFY(sheet(app)->property("visible").toBool());
        QQuickItem *list = control(app, "modelSetupList");
        const auto edges = [&](QQuickItem *item) { // the item's left and right, from the list's
            const qreal left = item->mapToItem(list, QPointF(0, 0)).x();
            return QPair<qreal, qreal>(left, left + item->width());
        };
        // The consent's text keeps 4u from the list's start edge and the scroll bar's breadth more at the other side (the bar is at the
        // right left to right, at the left right to left). Re-read until the sheet has laid out.
        QQuickItem *why = control(app, "modelSetupWhy");
        const auto margins = [&] {
            const auto at = edges(why);
            return mirrored ? QPair<qreal, qreal>(list->width() - at.second, at.first) : QPair<qreal, qreal>(at.first, list->width() - at.second);
        };
        QTRY_VERIFY2(margins().first > 0 && margins().second > margins().first + 1,
                     qPrintable(QStringLiteral("start %1, end %2").arg(margins().first).arg(margins().second)));
        setup.search();
        QTRY_VERIFY(setup.searchCapped());
        QQuickItem *capped = control(app, "modelSetupCapped");
        for (const char *name : {"modelSetupSearchAgain", "modelSetupAdd"}) {
            QQuickItem *chip = control(app, name);
            // At the column's start edge: its left edge on the column's left, right to left its right edge on the column's right.
            QTRY_VERIFY2(mirrored ? qAbs(edges(chip).second - edges(capped).second) < 0.5 : qAbs(edges(chip).first - edges(capped).first) < 0.5, name);
        }
    }
};

QTEST_MAIN(TestModelSetupSheet)
#include "test_model_setup_sheet.moc"
