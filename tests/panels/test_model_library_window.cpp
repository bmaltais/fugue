// The model library panel in the real window (#444, offscreen): M opens it, the keys move, search, add and open the file's menu, a
// drag makes a loader or sets a row, and a file's name is never rich text.

#include <QQuickStyle>
#include <QSignalSpy>
#include <QtTest>

#include "../canvas/canvas_app.h"
#include "../window_grab.h"

using namespace canvas_test;

namespace {

const char *blank = R"({"fugue": 1, "graph": {"nodes": {}}})";

bool write(const QString &path, const QByteArray &bytes = "weights") {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

QByteArray zImage() {
    const QByteArray header = R"({"cap_embedder.1.weight": {"dtype": "F16", "shape": [3840, 2560], "data_offsets": [0, 0]},
                                  "x_embedder.weight": {"dtype": "F16", "shape": [3840, 64], "data_offsets": [0, 0]}})";
    QByteArray file;
    for (int i = 0; i < 8; ++i)
        file.append(char((quint64(header.size()) >> (8 * i)) & 0xff));
    return file + header;
}

// The window with the panel over its own model folder, read and opened by its key.
struct Library {
    QTemporaryDir models;
    App app;
    explicit Library(const Look &look = {}) : app(load(blank), {}, look) {
        write(models.filePath("diffusion_models/flux-2-klein-9b-Q8_0.gguf"));
        write(models.filePath("diffusion_models/z_image_turbo_bf16.safetensors"), zImage());
        write(models.filePath("diffusion_models/z_image_turbo_fp8.safetensors"), zImage());
        write(models.filePath("text_encoders/qwen_3_4b.safetensors"));
        write(models.filePath("vae/ae.safetensors"));
        write(models.filePath("loras/<b>bold<img src=x>.safetensors"));
        app.modelBrowser.setLibrary(fugue::ModelLibrary({models.path()}, &app.registry));
        app.modelBrowser.setTemplates([] {
            const auto handle = [](const char *type, const char *name) {
                return QJsonObject{{"resource", type}, {"name", name}, {"hash", "sha256:" + QString(64, QLatin1Char('1'))}};
            };
            return QList<fugue::TemplateModels>{
                {"Text to image", {handle("fugue/diffusion-model", "z_image_turbo_bf16.safetensors"), handle("fugue/vae", "ae.safetensors")}},
                {"Restore a photo", {handle("fugue/diffusion-model", "flux-2-klein-9b-Q8_0.gguf"), handle("fugue/vae", "ae.safetensors")}}};
        });
    }
    bool open() {
        if (!app.open())
            return false;
        app.canvas->forceActiveFocus();
        app.key(Qt::Key_M);
        return QTest::qWaitFor([this] { return named("modelLibrarySearchInput") && named("modelLibrarySearchInput")->hasActiveFocus()
                                               && app.modelBrowser.known() && !app.modelBrowser.scanning(); });
    }
    QQuickItem *named(const QString &name) const { return item(app.window->contentItem(), name); }
    QString key(const QString &type, const QString &name) const { return type + QLatin1Char('\n') + models.filePath(name); }
    QString current() const { return named("modelLibrary")->property("currentKey").toString(); }
    QQuickItem *list() const { return named("modelLibraryList"); }
    // The middle of a row's item in the window.
    QPoint rowPoint(const QString &key) {
        const int index = app.modelBrowser.indexOf(key);
        QMetaObject::invokeMethod(list(), "positionViewAtIndex", Q_ARG(int, index), Q_ARG(int, 4)); // ListView.Contain
        app.window->grabWindow(); // the polish that moves the rows
        QQuickItem *row = nullptr;
        QMetaObject::invokeMethod(list(), "itemAtIndex", Q_RETURN_ARG(QQuickItem *, row), Q_ARG(int, index));
        return row ? row->mapToScene(QPointF(row->width() / 2, row->height() / 2)).toPoint() : QPoint();
    }
    void drag(const QPoint &from, const QPoint &to, bool release = true) {
        QTest::mousePress(app.window, Qt::LeftButton, {}, from);
        for (int i = 1; i <= 8; ++i)
            QTest::mouseMove(app.window, from + (to - from) * i / 8);
        if (release)
            QTest::mouseRelease(app.window, Qt::LeftButton, {}, to);
    }
    QJsonObject value(const QString &node, const QString &input) const {
        return app.model.document().graph.nodes.value(node).inputs.value(input).toJson().toObject();
    }
};

} // namespace

class TestModelLibraryWindow : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    void theKeysSearchMoveFoldAddAndOpenTheMenu() {
        Library library;
        QVERIFY(library.open());
        App &app = library.app;
        QVERIFY(app.commands.entry("panel.models").value("checked").toBool());
        // Down from the field goes to the list's first row, a family; Left closes it, Right opens it.
        app.key(Qt::Key_Down);
        QVERIFY(library.list()->hasActiveFocus());
        QCOMPARE(library.current(), QString("family:FLUX.2 Klein 9B"));
        const int rows = library.list()->property("count").toInt();
        app.key(Qt::Key_Left);
        QCOMPARE(library.list()->property("count").toInt(), rows - 1);
        app.key(Qt::Key_Right);
        QCOMPARE(library.list()->property("count").toInt(), rows);
        app.key(Qt::Key_Down);
        QCOMPARE(library.current(), library.key("fugue/diffusion-model", "diffusion_models/flux-2-klein-9b-Q8_0.gguf"));
        QCOMPARE(library.named("modelLibraryTemplates")->property("text").toString(), QString("Used by Restore a photo"));
        app.key(Qt::Key_End); // the list's, not the graph's
        QCOMPARE(library.list()->property("currentIndex").toInt(), rows - 1);
        app.key(Qt::Key_Home);
        QCOMPARE(library.list()->property("currentIndex").toInt(), 0);
        // Enter adds the loader at the middle of the view, one step.
        app.key(Qt::Key_Down);
        app.key(Qt::Key_Return);
        QTRY_COMPARE(app.model.document().graph.nodes.size(), 1);
        const QString node = app.model.document().graph.nodes.firstKey();
        QCOMPARE(app.model.undoStack()->count(), 1);
        QTRY_COMPARE(library.value(node, "diffusion_model").value("name").toString(), QString("flux-2-klein-9b-Q8_0.gguf"));
        QCOMPARE(app.model.undoStack()->count(), 1);
        const QPointF centre = app.world->mapFromItem(app.canvas, QPointF(app.canvas->width() / 2, app.canvas->height() / 2));
        QVERIFY(QLineF(app.model.position(node), centre).length() < 2);
        // The Menu key opens the file's menu: the keys' way to set a row of the selected node.
        for (int i = 0; i < 4; ++i) // past Qwen3 4B, to Z-Image's first file
            app.key(Qt::Key_Down);
        QCOMPARE(library.current(), library.key("fugue/diffusion-model", "diffusion_models/z_image_turbo_bf16.safetensors"));
        app.key(Qt::Key_Menu);
        QTRY_VERIFY(app.window->findChild<QObject *>("modelLibraryMenu"));
        QObject *menu = app.window->findChild<QObject *>("modelLibraryMenu");
        QTRY_VERIFY(menu->property("opened").toBool());
        QVERIFY(!item(app.window->contentItem(), "contextMenuPopup")); // the graph's stays shut
        app.key(Qt::Key_Down); // Add Load Models, then Set Diffusion model on Load Models
        app.key(Qt::Key_Return);
        QTRY_COMPARE(library.value(node, "diffusion_model").value("name").toString(), QString("z_image_turbo_bf16.safetensors"));
        QCOMPARE(app.model.document().graph.nodes.size(), 1);
        QCOMPARE(app.model.undoStack()->count(), 2);
        // A search from the field; Escape empties it, then closes the panel.
        library.list()->setProperty("currentIndex", 0);
        app.key(Qt::Key_Up);
        QTRY_VERIFY(library.named("modelLibrarySearchInput")->hasActiveFocus());
        for (const char c : {'v', 'a', 'e'})
            QTest::keyClick(app.window, c);
        QCOMPARE(app.modelBrowser.query(), QString("vae"));
        QCOMPARE(library.list()->property("count").toInt(), 2);
        app.key(Qt::Key_Escape);
        QCOMPARE(app.modelBrowser.query(), QString());
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!library.named("modelLibrary"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void aDragMakesALoaderSetsARowAndSaysWhyNot() {
        Library library;
        QVERIFY(library.open());
        App &app = library.app;
        const QString klein = library.key("fugue/diffusion-model", "diffusion_models/flux-2-klein-9b-Q8_0.gguf");
        const QPoint spot = app.canvas->mapToScene(QPointF(120, 80)).toPoint();
        // Shown while dragged; Escape ends the drag with nothing made.
        library.drag(library.rowPoint(klein), spot, false);
        QQuickItem *ghost = library.named("modelLibraryGhost");
        QTRY_VERIFY(ghost->isVisible());
        QCOMPARE(ghost->property("hint").toString(), QString("Add Load Models"));
        app.key(Qt::Key_Escape);
        QVERIFY(!ghost->isVisible());
        QTest::mouseRelease(app.window, Qt::LeftButton, {}, spot);
        QVERIFY(app.model.document().graph.nodes.isEmpty());
        // Let go on the graph, then back over the panel: one node, at the point.
        library.drag(library.rowPoint(klein), spot);
        QTRY_COMPARE(app.model.document().graph.nodes.size(), 1);
        library.drag(library.rowPoint(klein), library.rowPoint(klein) + QPoint(0, 60));
        QCOMPARE(app.model.document().graph.nodes.size(), 1);
        const QString node = app.model.document().graph.nodes.firstKey();
        QTRY_VERIFY(!library.value(node, "diffusion_model").isEmpty());
        // On a row: set. A row of another kind: refused, said while dragged and on the notice line.
        const QPointF row = app.model.inputRowRect(node, "vae").center();
        const QPoint at = app.screen(row.x(), row.y());
        library.drag(library.rowPoint(library.key("fugue/vae", "vae/ae.safetensors")), at);
        QTRY_COMPARE(library.value(node, "vae").value("name").toString(), QString("ae.safetensors"));
        const int steps = app.model.undoStack()->count();
        library.drag(library.rowPoint(klein), at, false);
        QCOMPARE(ghost->property("does").toString(), QString("refuse"));
        const QString why = ghost->property("hint").toString();
        QVERIFY(!why.isEmpty());
        QTest::mouseRelease(app.window, Qt::LeftButton, {}, at);
        QCOMPARE(app.workflows.notice(), why);
        QCOMPARE(app.model.undoStack()->count(), steps);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // Escape is the drag's, then the panel's: never Leave group's or Cancel run's.
    void escapeEndsTheDragAndNothingElse() {
        Library library;
        QVERIFY(library.open());
        App &app = library.app;
        int cancelled = 0;
        app.commands.setHandler("run.cancel", [&cancelled] { ++cancelled; });
        const QString klein = library.key("fugue/diffusion-model", "diffusion_models/flux-2-klein-9b-Q8_0.gguf");
        const QPoint spot = app.canvas->mapToScene(QPointF(120, 300)).toPoint();
        const auto dragAndEscape = [&] {
            library.drag(library.rowPoint(klein), spot, false);
            app.key(Qt::Key_Escape);
            QTest::mouseRelease(app.window, Qt::LeftButton, {}, spot);
        };
        app.commands.setContextActive("run", true);
        dragAndEscape();
        QCOMPARE(cancelled, 0);
        QVERIFY(app.model.document().graph.nodes.isEmpty());
        app.commands.setContextActive("run", false);

        const QString a = app.model.addNode("fugue/text", 0, 0), b = app.model.addNode("fugue/text", 400, 0);
        app.model.select({a, b});
        const QString group = app.model.groups()->makeGroup();
        QVERIFY(app.model.groups()->enterGroup(group));
        const QString scope = app.model.scopePath();
        QVERIFY(!scope.isEmpty());
        dragAndEscape();
        QCOMPARE(app.model.scopePath(), scope);
        QCOMPARE(app.model.scopeDocument().graph.nodes.size(), 2);
        // In the list and in the field it closes the panel.
        app.commands.setContextActive("run", true);
        library.list()->forceActiveFocus();
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!library.named("modelLibrary"));
        app.canvas->forceActiveFocus();
        app.key(Qt::Key_M);
        QTRY_VERIFY(library.named("modelLibrarySearchInput") && library.named("modelLibrarySearchInput")->hasActiveFocus());
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!library.named("modelLibrary"));
        QCOMPARE(app.model.scopePath(), scope);
        QCOMPARE(cancelled, 0);
    }

    // A double click adds the row pressed, wherever it is: choosing it moves nothing under the pointer.
    void aDoubleClickOnTheLowestRowAddsIt() {
        Library library;
        for (int i = 0; i < 40; ++i)
            QVERIFY(write(library.models.filePath(QStringLiteral("vae/more-%1.safetensors").arg(i))));
        QVERIFY(library.open());
        App &app = library.app;
        QList<QUrl> opened;
        app.mediaLibrary.setOpenUrl([&opened](const QUrl &url) { opened << url; });
        app.window->grabWindow();
        QQuickItem *list = library.list();
        // Every few px down the list, its last and partly hidden row too.
        for (qreal y = list->height() - 3; y > list->height() - 120; y -= 20) {
            library.named("modelLibrary")->setProperty("currentKey", QString());
            list->setProperty("currentIndex", -1);
            app.window->grabWindow();
            const QPoint at = list->mapToScene(QPointF(80, y)).toPoint();
            int index = -1;
            const QPointF content = list->property("contentItem").value<QQuickItem *>()->mapFromScene(at);
            QMetaObject::invokeMethod(list, "indexAt", Q_RETURN_ARG(int, index), Q_ARG(double, content.x()), Q_ARG(double, content.y()));
            const QVariantMap row = app.modelBrowser.rowAt(index);
            if (row.isEmpty() || row.value("group").toBool())
                continue;
            const qsizetype nodes = app.model.document().graph.nodes.size();
            QTest::mouseClick(app.window, Qt::LeftButton, {}, at);
            app.window->grabWindow(); // the layout the first click asks for
            QTest::mouseDClick(app.window, Qt::LeftButton, {}, at);
            QCOMPARE(library.current(), row.value("key").toString());
            QCOMPARE(app.model.document().graph.nodes.size(), nodes + 1);
            QVERIFY(opened.isEmpty());
        }
    }

    // The same in a list scrolled down and not focused yet: the focus a press gives it must not go to its first row.
    void aDoubleClickInAScrolledListAddsTheRowPressed() {
        Library library;
        for (int i = 0; i < 40; ++i)
            QVERIFY(write(library.models.filePath(QStringLiteral("vae/more-%1.safetensors").arg(i))));
        QVERIFY(library.open());
        App &app = library.app;
        QQuickItem *list = library.list();
        for (const Qt::MouseButton button : {Qt::LeftButton, Qt::RightButton}) {
            library.named("modelLibrarySearchInput")->forceActiveFocus();
            library.named("modelLibrary")->setProperty("currentKey", QString());
            list->setProperty("currentIndex", -1);
            list->setProperty("contentY", 700);
            app.window->grabWindow();
            const QPoint at = list->mapToScene(QPointF(80, list->height() / 2)).toPoint();
            const QPointF content = list->property("contentItem").value<QQuickItem *>()->mapFromScene(at);
            int index = -1;
            QMetaObject::invokeMethod(list, "indexAt", Q_RETURN_ARG(int, index), Q_ARG(double, content.x()), Q_ARG(double, content.y()));
            const QString key = app.modelBrowser.rowAt(index).value("key").toString();
            QVERIFY(key.contains("more-"));
            QTest::mouseClick(app.window, button, {}, at);
            app.window->grabWindow();
            QCOMPARE(library.current(), key);
            QCOMPARE(list->property("contentY").toReal(), 700.0);
            QVERIFY(button == Qt::RightButton || list->hasActiveFocus());
            if (button == Qt::RightButton) {
                app.key(Qt::Key_Escape); // its menu
                continue;
            }
            QTest::mouseDClick(app.window, button, {}, at);
            QCOMPARE(library.current(), key);
            QCOMPARE(list->property("contentY").toReal(), 700.0);
            QCOMPARE(app.model.document().graph.nodes.size(), 1);
            const QString node = app.model.document().graph.nodes.firstKey();
            QTRY_VERIFY(!library.value(node, "vae").isEmpty());
            QVERIFY(key.endsWith(library.value(node, "vae").value("name").toString()));
        }
        // Given the focus by the keys with no current row, it starts at the first.
        library.named("modelLibrarySearchInput")->forceActiveFocus();
        library.named("modelLibrary")->setProperty("currentKey", QString());
        list->setProperty("currentIndex", -1);
        list->forceActiveFocus(Qt::TabFocusReason);
        QCOMPARE(list->property("currentIndex").toInt(), 0);
    }

    // After a drop the keys are the Graph's, and act on the node dropped or dropped on; a refused drop leaves them with the list.
    void aDropGivesTheGraphTheKeysAndSelectsItsNode() {
        Library library;
        QVERIFY(library.open());
        App &app = library.app;
        const QString vae = library.key("fugue/vae", "vae/ae.safetensors"), klein = library.key("fugue/diffusion-model", "diffusion_models/flux-2-klein-9b-Q8_0.gguf");
        const QString note = app.model.addNode("fugue/text", 0, 900);
        app.model.select({note});
        library.drag(library.rowPoint(klein), app.canvas->mapToScene(QPointF(120, 80)).toPoint());
        QCOMPARE(app.model.document().graph.nodes.size(), 2);
        QVERIFY(app.canvas->hasActiveFocus());
        const QString node = app.model.selectedIds().value(0);
        QTRY_VERIFY(!library.value(node, "diffusion_model").isEmpty());
        app.key(Qt::Key_D, Qt::ControlModifier);
        QCOMPARE(app.model.document().graph.nodes.size(), 3);
        app.key(Qt::Key_Delete); // the copy, selected
        QCOMPARE(app.model.document().graph.nodes.size(), 2);

        app.model.select({note});
        const QPointF row = app.model.inputRowRect(node, "vae").center();
        const QPoint at = app.screen(row.x(), row.y());
        library.drag(library.rowPoint(vae), at);
        QTRY_VERIFY(!library.value(node, "vae").isEmpty());
        QVERIFY(app.canvas->hasActiveFocus());
        QCOMPARE(app.model.selectedIds(), QStringList{node});

        app.model.select({note});
        library.drag(library.rowPoint(klein), at); // a row of another kind
        QVERIFY(library.list()->hasActiveFocus());
        QCOMPARE(app.model.selectedIds(), QStringList{note});
        library.list()->forceActiveFocus();
        app.key(Qt::Key_Delete);
        QCOMPARE(app.model.document().graph.nodes.size(), 2);
    }

    // The keys that edit the Graph's selection stay with the panel that has the focus.
    void theGraphsEditingKeysStopAtThePanel() {
        Library library;
        QVERIFY(library.open());
        App &app = library.app;
        const QString node = app.model.addNode("fugue/text", 0, 0);
        const auto press = [&](QQuickItem *focus) {
            focus->forceActiveFocus();
            QVERIFY(focus->hasActiveFocus());
            app.model.select({node});
            const int steps = app.model.undoStack()->count();
            app.key(Qt::Key_Delete);
            app.key(Qt::Key_Backspace);
            app.key(Qt::Key_X, Qt::ControlModifier);
            app.key(Qt::Key_D, Qt::ControlModifier);
            app.key(Qt::Key_B, Qt::ControlModifier);
            app.key(Qt::Key_M, Qt::ControlModifier);
            app.key(Qt::Key_P);
            QTest::keyClick(app.window, Qt::Key_Delete, Qt::KeypadModifier);
            QCOMPARE(app.model.undoStack()->count(), steps);
            QCOMPARE(app.model.document().graph.nodes.size(), 1);
        };
        press(library.list());
        press(library.named("modelLibraryRefresh"));
        // Undo is the document's, whatever has the focus.
        library.list()->forceActiveFocus();
        app.key(Qt::Key_Z, Qt::ControlModifier);
        QVERIFY(app.model.document().graph.nodes.isEmpty());
        app.key(Qt::Key_Z, Qt::ControlModifier | Qt::ShiftModifier);
        QCOMPARE(app.model.document().graph.nodes.size(), 1);
        // Tab walks the panel: it does not open node search.
        app.key(Qt::Key_Tab);
        QVERIFY(!app.model.search()->active());
        for (const char *panel : {"panel.nodes", "panel.workflows"}) {
            app.commands.run(panel);
            QTRY_VERIFY(library.named(panel == QByteArrayView("panel.nodes") ? "nodeLibraryList" : "workflowsList"));
            press(library.named(panel == QByteArrayView("panel.nodes") ? "nodeLibraryList" : "workflowsList"));
        }
    }

    void theButtonsStayInTheNarrowestPanel() {
        Library library;
        QVERIFY(library.open());
        library.app.sidePanels.setWidth(fugue::SidePanels::kMinWidth);
        QTest::mouseClick(library.app.window, Qt::LeftButton, {}, library.rowPoint(library.key("fugue/vae", "vae/ae.safetensors")));
        library.app.window->grabWindow();
        QQuickItem *panel = library.named("modelLibrary");
        for (const char *name : {"modelLibraryAdd", "modelLibraryOpenFolder"}) {
            const QRectF at = library.named(name)->mapRectToItem(panel, QRectF(0, 0, library.named(name)->width(), library.named(name)->height()));
            QVERIFY2(at.left() >= 0 && at.right() <= panel->width() && at.bottom() <= panel->height(), name);
        }
    }

    void openFolderOpensTheFilesFolderAndANameIsNeverRichText() {
        Library library;
        QVERIFY(library.open());
        App &app = library.app;
        QList<QUrl> opened;
        app.mediaLibrary.setOpenUrl([&opened](const QUrl &url) { opened << url; });
        const QString key = library.key("fugue/lora", "loras/<b>bold<img src=x>.safetensors");
        QTest::mouseClick(app.window, Qt::LeftButton, {}, library.rowPoint(key));
        QCOMPARE(library.current(), key);
        app.window->grabWindow(); // the details are laid out
        QQuickItem *button = library.named("modelLibraryOpenFolder");
        QTest::mouseClick(app.window, Qt::LeftButton, {}, button->mapToScene(QPointF(button->width() / 2, button->height() / 2)).toPoint());
        QCOMPARE(opened, QList<QUrl>{QUrl::fromLocalFile(library.models.filePath("loras"))});
        // Every text of the panel that holds the name shows it as it is.
        int shown = 0;
        std::function<void(QQuickItem *)> walk = [&](QQuickItem *each) {
            if (each->property("text").toString().contains("<b>bold") && each->property("textFormat").isValid()) {
                ++shown;
                QCOMPARE(each->property("textFormat").toInt(), int(Qt::PlainText));
            }
            for (QQuickItem *child : each->childItems())
                walk(child);
        };
        walk(library.named("modelLibrary"));
        QVERIFY(shown >= 2); // the row and the details
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // Not a check: with FUGUE_SHOT_DIR set, saves the panel, dark and light, with a file current and one dragged over a wrong row.
    void savesTheShots_data() {
        QTest::addColumn<QString>("theme");
        QTest::newRow("dark") << QString();
        QTest::newRow("light") << "catppuccin-latte";
        QTest::newRow("rtl") << QString();
    }
    void savesTheShots() {
        QFETCH(QString, theme);
        const QString dir = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (dir.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to save the pictures");
        const bool rtl = QByteArrayView(QTest::currentDataTag()) == "rtl";
        const auto back = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
        Library library(Look{theme, 8});
        if (rtl) // after the translator, which sets its language's
            QGuiApplication::setLayoutDirection(Qt::RightToLeft);
        QVERIFY(library.open());
        App &app = library.app;
        app.window->resize(1100, 720);
        const QString name = dir + "/model-library-" + QString::fromLatin1(QTest::currentDataTag());
        const QString zImageKey = library.key("fugue/diffusion-model", "diffusion_models/z_image_turbo_bf16.safetensors");
        QTRY_VERIFY(app.modelBrowser.details(zImageKey).value("recommended").toBool());
        library.drag(library.rowPoint(zImageKey), app.canvas->mapToScene(QPointF(120, 80)).toPoint());
        QTRY_COMPARE(app.model.document().graph.nodes.size(), 1);
        const QString node = app.model.document().graph.nodes.firstKey();
        QTRY_VERIFY(!library.value(node, "diffusion_model").isEmpty());
        QTest::qWait(300);
        test_support::grab(app.window).save(name + ".png");
        const QPointF row = app.model.inputRowRect(node, "vae").center();
        const QPoint at = app.screen(row.x(), row.y());
        library.drag(library.rowPoint(library.key("fugue/text-encoder", "text_encoders/qwen_3_4b.safetensors")), at, false);
        QTest::qWait(100);
        test_support::grab(app.window).save(name + "-refused.png");
        QTest::mouseRelease(app.window, Qt::LeftButton, {}, at);
        app.workflows.dismissNotice();
        QTest::mouseClick(app.window, Qt::RightButton, {}, library.rowPoint(library.key("fugue/vae", "vae/ae.safetensors")));
        QTest::qWait(300);
        test_support::grab(app.window).save(name + "-menu.png");
        app.key(Qt::Key_Escape);
        app.sidePanels.setWidth(fugue::SidePanels::kMinWidth);
        QTest::qWait(200);
        test_support::grab(app.window).save(name + "-narrow.png");
    }
};

QTEST_MAIN(TestModelLibraryWindow)
#include "test_model_library_window.moc"
