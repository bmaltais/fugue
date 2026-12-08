// The model library panel in the real window (#444, offscreen): M opens it, the keys move, search, add and open the file's menu, a
// drag makes a loader or sets a row, and a file's name is never rich text.

#include <QAccessible>
#include <QQuickStyle>
#include <QSignalSpy>
#include <QtTest>

#include "../canvas/canvas_app.h"
#include "../window_grab.h"
#include "engine/host_models.h"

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
    // The hosts (#848), before the window so they outlive it: lists kept in a folder of their own. No host is ever asked: the kept lists
    // are fresh, and a host asked anyway fails at once, here, without a network, an ssh or a pod.
    QTemporaryDir hostState;
    fugue::HostModelCache cache{hostState.filePath("lists")};
    QList<fugue::ProviderInstance> hosts;
    int asked = 0;
    App app;
    explicit Library(const Look &look = {}) : app(load(blank), {}, look) {
        app.modelBrowser.setHosts([this] { return hosts; });
        app.modelBrowser.setHostCache(&cache);
        app.modelBrowser.setHostMake([this](const fugue::ProviderInstance &) {
            ++asked;
            return fugue::Result<std::shared_ptr<fugue::Provider>>(fugue::makeError("provider_unreachable", "No host is reached from a test."));
        });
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
    // A host with files kept for it, as its last answer.
    // `root`: the helper's model folder that holds them (a helper built before it says none); `ssh`: the entry's "ssh" field.
    void addHost(const QString &name, const QStringList &files, const QString &type = QStringLiteral("fugue-helper"), const QString &root = {},
                 const QString &ssh = {}) {
        fugue::ProviderInstance instance;
        instance.name = name;
        instance.type = type;
        instance.address = QStringLiteral("http://%1.example:8787").arg(name);
        if (!ssh.isEmpty())
            instance.settings.insert("ssh", ssh);
        hosts.append(instance);
        QJsonArray list;
        for (const QString &file : files)
            list.append(QJsonObject{{"name", file}, {"size", 7.0}, {"sha256", QJsonValue()}, {"folder", file.section('/', 0, 0)},
                                    {"root", root.isEmpty() ? QJsonValue() : QJsonValue(root)}});
        cache.record(instance, QJsonObject{{"models", list}, {"hashing", 0}});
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
        // The polish of the panel first: a place chip that came in since the last frame makes the list shorter there, and a row
        // positioned in the taller list would end below it, under the details, where no pointer reaches it (slow under load).
        app.window->grabWindow();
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

// The tooltip shown, or null.
QObject *shownTip(const App &app) {
    for (QObject *o : app.engine.findChildren<QObject *>())
        if (QByteArray(o->metaObject()->className()).contains("ToolTip") && o->property("contentItem").isValid() && o->property("visible").toBool())
            return o;
    return nullptr;
}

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

    // --- where a model is (#848) ---

    // No host that has files: no chips row, nothing else changes.
    void withNoHostFilesThereIsNoChipsRow() {
        Library library;
        QVERIFY(library.open());
        QQuickItem *chips = library.named("modelLibraryPlaces");
        QVERIFY(chips);
        QVERIFY(!chips->isVisible());
        QCOMPARE(chips->height(), 0.0);
        QVERIFY(!library.named("modelLibraryPlace-all") || !library.named("modelLibraryPlace-all")->isVisible());
        QCOMPARE(library.named("modelLibraryOn")->property("text").toString(), QString());
    }

    // The chips by the keys: Tab reaches each, the arrows move between them, Space and Enter choose, Down goes to the list and Up to
    // the field; each has a name for a screen reader that says its count and that it is chosen.
    void theChipsWorkByTheKeysAndHaveNames() {
        Library library;
        library.addHost("gx10", {"diffusion_models/only-there.gguf", "vae/ae.safetensors"});
        library.addHost("pod", {"vae/other.safetensors"}, "runpod");
        QVERIFY(library.open());
        App &app = library.app;
        QQuickItem *chips = library.named("modelLibraryPlaces");
        QVERIFY(chips->isVisible());
        QQuickItem *all = library.named("modelLibraryPlace-all"), *computer = library.named("modelLibraryPlace-computer"),
                   *gx10 = library.named("modelLibraryPlace-host:gx10"), *pod = library.named("modelLibraryPlace-host:pod");
        QVERIFY(all && computer && gx10 && pod);
        QCOMPARE(all->property("text").toString(), QString("All · 8"));
        QCOMPARE(gx10->property("text").toString(), QString("gx10 · 2"));
        QVERIFY(all->property("current").toBool());
        // Names and state for a screen reader.
        const auto name = [](QQuickItem *item) { return QAccessible::queryAccessibleInterface(item)->text(QAccessible::Name); };
        const auto checked = [](QQuickItem *item) { return QAccessible::queryAccessibleInterface(item)->state().checked; };
        QCOMPARE(QAccessible::queryAccessibleInterface(all)->role(), QAccessible::RadioButton);
        QCOMPARE(QAccessible::queryAccessibleInterface(chips)->role(), QAccessible::Grouping); // not one more radio button
        QCOMPARE(name(gx10), QString("gx10, 2 models"));
        QVERIFY(checked(all) && !checked(gx10));
        // Tab goes on from the refresh button to the first chip, then through each of them to the list.
        library.named("modelLibraryRefresh")->forceActiveFocus(Qt::TabFocusReason);
        app.key(Qt::Key_Tab);
        QVERIFY(all->hasActiveFocus());
        for (QQuickItem *chip : {computer, gx10, pod}) {
            app.key(Qt::Key_Tab);
            QVERIFY(chip->hasActiveFocus());
        }
        app.key(Qt::Key_Tab);
        QVERIFY(library.list()->hasActiveFocus());
        all->forceActiveFocus(Qt::TabFocusReason);
        app.key(Qt::Key_Right);
        QVERIFY(computer->hasActiveFocus());
        app.key(Qt::Key_Right);
        app.key(Qt::Key_Space);
        QVERIFY(gx10->hasActiveFocus());
        QCOMPARE(app.modelBrowser.place(), QString("host:gx10"));
        QVERIFY(checked(gx10) && !checked(all));
        QCOMPARE(library.list()->property("count").toInt(), 4); // two kinds, a heading and a file each
        app.key(Qt::Key_Left);
        QVERIFY(computer->hasActiveFocus());
        app.key(Qt::Key_Return);
        QCOMPARE(app.modelBrowser.place(), fugue::computerPlace());
        app.key(Qt::Key_Left);
        app.key(Qt::Key_Left); // the first: no further
        QVERIFY(all->hasActiveFocus());
        app.key(Qt::Key_Return);
        QCOMPARE(app.modelBrowser.place(), QString());
        app.key(Qt::Key_Up);
        QTRY_VERIFY(library.named("modelLibrarySearchInput")->hasActiveFocus());
        // Right to left the first chip is at the right, and the arrows go the way they point.
        QGuiApplication::setLayoutDirection(Qt::RightToLeft);
        const auto back = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
        app.window->grabWindow();
        QVERIFY(all->mapToScene({0, 0}).x() > computer->mapToScene({0, 0}).x());
        all->forceActiveFocus(Qt::TabFocusReason);
        app.key(Qt::Key_Right); // the first: no further
        QVERIFY(all->hasActiveFocus());
        app.key(Qt::Key_Left);
        QVERIFY(computer->hasActiveFocus());
        app.key(Qt::Key_Right);
        QVERIFY(all->hasActiveFocus());
        app.key(Qt::Key_Down);
        QVERIFY(library.list()->hasActiveFocus());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
        QCOMPARE(library.asked, 0); // the lists were fresh: no host was asked
    }

    // A host's answer (a date in a chip's tooltip, a count) makes no chip again: the chip with the focus keeps it, and with it the panel's
    // guard of the Graph's keys, so Delete never reaches the Graph. A host that goes takes its chip; the focus then stays in the panel.
    void aChipKeepsTheFocusWhenAHostAnswersAndDeleteNeverReachesTheGraph() {
        Library library;
        library.addHost("gx10", {"vae/other.safetensors"});
        library.addHost("pod", {"vae/other.safetensors"}, "runpod");
        QVERIFY(library.open());
        App &app = library.app;
        const QString node = app.model.addNode("fugue/text", 0, 0);
        app.model.select({node});
        const QPointer<QQuickItem> chip = library.named("modelLibraryPlace-host:gx10");
        chip->forceActiveFocus(Qt::TabFocusReason);
        library.cache.record(library.hosts.first(), QJsonObject{{"models", QJsonArray{QJsonObject{{"name", "vae/other.safetensors"}, {"size", 7.0}},
                                                                                     QJsonObject{{"name", "vae/third.safetensors"}, {"size", 9.0}}}}});
        fugue::ProviderInstance down; // never listed, so it is asked, and its answer (a failure) is merged
        down.name = "down";
        down.type = "fugue-helper";
        down.address = "http://down.example:8787";
        library.hosts.append(down);
        app.modelBrowser.refresh();
        QTRY_COMPARE(library.asked, 1);
        QTRY_VERIFY(chip && chip->property("text").toString() == "gx10 · 2");
        QTRY_VERIFY(!app.modelBrowser.scanning());
        QVERIFY(chip && chip->hasActiveFocus());
        QCOMPARE(library.named("modelLibraryPlace-host:gx10"), chip.data());
        app.key(Qt::Key_Delete);
        QCOMPARE(app.model.document().graph.nodes.size(), 1);
        library.hosts.removeFirst();
        app.modelBrowser.refresh();
        QTRY_VERIFY(!library.named("modelLibraryPlace-host:gx10"));
        QTRY_VERIFY(library.named("modelLibrarySearchInput")->hasActiveFocus());
        app.key(Qt::Key_Delete);
        QCOMPARE(app.model.document().graph.nodes.size(), 1);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // A long name is cut in its middle, so its count stays, and the chip stays in the panel; a host that is off has the mark of its last
    // list and does not look disabled (it works); a tag in a name is never rich text.
    void aLongNameAndAHostThatIsOff() {
        Library library;
        library.addHost(QStringLiteral("a <b>very</b> long name of a host, longer than the panel is wide, by far, in any font"), {"vae/other.safetensors"}, "runpod");
        library.hosts.last().address.clear(); // no pod up
        QVERIFY(library.open());
        App &app = library.app;
        app.window->grabWindow();
        QQuickItem *chips = library.named("modelLibraryPlaces");
        QQuickItem *chip = library.named("modelLibraryPlace-" + fugue::hostPlace(library.hosts.first().name));
        QVERIFY(chip);
        QVERIFY2(chip->width() <= chips->width(), qPrintable(QStringLiteral("%1 of %2").arg(chip->width()).arg(chips->width())));
        QCOMPARE(chip->property("textElide").toInt(), int(Qt::ElideMiddle));
        QCOMPARE(chip->property("glyph").toString(), QString("history"));
        QCOMPARE(chip->opacity(), 1.0);
        QVERIFY(QAccessible::queryAccessibleInterface(chip)->text(QAccessible::Name).endsWith("offline"));
        chip->forceActiveFocus(Qt::TabFocusReason);
        app.key(Qt::Key_Space);
        QVERIFY(!app.modelBrowser.place().isEmpty());
        QCOMPARE(chip->property("glyph").toString(), QString("check"));
        QVERIFY(library.named("modelLibrarySummary")->property("text").toString().endsWith("offline"));
        QTest::mouseMove(app.window, chip->mapToScene(QPointF(chip->width() / 2, chip->height() / 2)).toPoint());
        QObject *tip = nullptr;
        QTRY_VERIFY((tip = shownTip(app)));
        // The tooltip is plain text (bin/check-quick holds every Text to its format): a host's name shows exactly as written.
        QVERIFY2(tip->property("text").toString().contains(QStringLiteral("a <b>very</b> long name")), qPrintable(tip->property("text").toString()));
    }

    // A model that is only on a host: the mark, the tooltip's and the pointer's why, no Add, no Open folder, and nothing on the graph.
    void aModelOnlyOnAHostHasTheMarkAndCannotBeDraggedOrAdded() {
        Library library;
        library.addHost("gx10", {"diffusion_models/only-there.gguf"});
        QVERIFY(library.open());
        App &app = library.app;
        const QString only = library.app.modelBrowser.hostOnly().value(0).key(), why = QStringLiteral("Not on this computer, so no loader can take it. On: gx10");
        QVERIFY(!only.isEmpty());
        QTest::mouseMove(app.window, library.rowPoint(only));
        QObject *tip = nullptr;
        QTRY_VERIFY((tip = shownTip(app)));
        QCOMPARE(tip->property("text").toString(), QString("only-there.gguf\nNot on this computer, so no loader can take it.\nOn: gx10"));
        // Dragged out, the pointer says why nothing will be added, and letting go adds nothing and says it.
        const QPoint spot = app.canvas->mapToScene(QPointF(app.canvas->width() / 2, app.canvas->height() / 2)).toPoint();
        library.drag(library.rowPoint(only), spot, false);
        QQuickItem *ghost = library.named("modelLibraryGhost");
        QVERIFY(ghost->isVisible());
        QCOMPARE(ghost->property("does").toString(), QString("refuse"));
        QCOMPARE(ghost->property("hint").toString(), why);
        QTest::mouseRelease(app.window, Qt::LeftButton, {}, spot);
        QVERIFY(!ghost->isVisible());
        QVERIFY(app.model.document().graph.nodes.isEmpty());
        QCOMPARE(app.workflows.notice(), why);
        // Chosen: the details say where it is and why it cannot be added; both buttons are off.
        QTest::mouseClick(app.window, Qt::LeftButton, {}, library.rowPoint(only));
        QCOMPARE(library.current(), only);
        app.window->grabWindow();
        QCOMPARE(library.named("modelLibraryOn")->property("text").toString(), QString("On: gx10"));
        QCOMPARE(library.named("modelLibraryNotHere")->property("text").toString(), QString("Not on this computer, so no loader can take it."));
        QVERIFY(!library.named("modelLibraryAdd")->property("enabled").toBool());
        QVERIFY(!library.named("modelLibraryOpenFolder")->property("enabled").toBool());
        // Enter and a double click add nothing, each time with the notice.
        QList<QUrl> opened;
        app.mediaLibrary.setOpenUrl([&opened](const QUrl &url) { opened << url; });
        app.workflows.notify({});
        library.list()->forceActiveFocus();
        app.key(Qt::Key_Return);
        QCOMPARE(app.workflows.notice(), why);
        app.workflows.notify({});
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, library.rowPoint(only));
        QCOMPARE(app.workflows.notice(), why);
        QVERIFY(app.model.document().graph.nodes.isEmpty());
        QVERIFY(opened.isEmpty());
        // Its menu: Add is off and says why (with no key to press), and Open folder is off and says what is missing.
        app.key(Qt::Key_Menu);
        QTRY_VERIFY(app.window->findChild<QObject *>("modelLibraryMenu"));
        const QVariantList entries = app.window->findChild<QObject *>("modelLibraryMenu")->property("entries").toList();
        QCOMPARE(entries.size(), 3); // Add, a line, Open folder
        QCOMPARE(entries.at(0).toMap().value("text").toString(), QString("Not on this computer"));
        QCOMPARE(entries.at(0).toMap().value("enabled").toBool(), false);
        QCOMPARE(entries.at(0).toMap().value("detail").toString(), QString());
        QCOMPARE(entries.at(2).toMap().value("text").toString(), QString("Open folder"));
        QCOMPARE(entries.at(2).toMap().value("enabled").toBool(), false);
        QCOMPARE(entries.at(2).toMap().value("note").toString(),
                 QString("Fugue does not know how to reach gx10 by ssh: add an \"ssh\" field, the host as ssh names it, to its entry in providers.json."));
        app.key(Qt::Key_Escape);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The pictures (FUGUE_SHOT_DIR=<dir> [FUGUE_SHOT_THEME=<omarchy theme>] [FUGUE_SHOT_TAG=<tag>]): the panel with one place only (as it
    // was), with three places, in a narrow panel, with a host that is off, and with a host's row chosen. Run once for each of the dark
    // and light themes, and right to left (FUGUE_SHOT_RTL=1). A picture to look at, not a test: it skips without the folder.
    void thePanelWithPlacesPictures() {
        const QByteArray dir = qgetenv("FUGUE_SHOT_DIR");
        if (dir.isEmpty())
            QSKIP("Set FUGUE_SHOT_DIR to take the pictures.");
        const QString theme = qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("tokyo-night"));
        const QString tag = qEnvironmentVariable("FUGUE_SHOT_TAG", theme);
        struct Direction {
            bool rtl;
            Direction(bool on) : rtl(on) { if (on) QGuiApplication::setLayoutDirection(Qt::RightToLeft); }
            ~Direction() { if (rtl) QGuiApplication::setLayoutDirection(Qt::LeftToRight); }
        };
        Library library(Look{theme, 12});
        Direction direction(qEnvironmentVariableIntValue("FUGUE_SHOT_RTL") == 1); // after the translator, which sets its language's
        const QString where = QString::fromLocal8Bit(dir) + QLatin1Char('/') + tag;
        const auto shot = [&](const QString &name) {
            QTest::qWait(200);
            library.app.window->grabWindow();
            QVERIFY(test_support::grab(library.app.window).save(where + "-" + name + ".png"));
        };
        QVERIFY(library.open());
        shot("one-place");
        library.app.modelBrowser.setActive(false);
        library.addHost("gx10", {"diffusion_models/z_image_turbo_bf16.safetensors", "diffusion_models/wan-2.2-i2v-high.gguf", "vae/ae.safetensors", "loras/<b>bold<img src=x>.safetensors"});
        library.addHost("RunPod pod", {"diffusion_models/wan-2.2-i2v-high.gguf", "diffusion_models/only-on-the-pod.gguf"}, "runpod");
        library.hosts.last().address.clear(); // no pod up: its last report is shown, dimmed
        library.app.modelBrowser.setActive(true);
        QTRY_VERIFY(library.app.modelBrowser.places()->chips().size() == 4);
        shot("three-places");
        library.app.modelBrowser.setPlace("host:gx10");
        library.named("modelLibraryPlace-host:gx10")->forceActiveFocus(Qt::TabFocusReason);
        QString gx10Only;
        for (const fugue::BrowserFile &each : library.app.modelBrowser.hostOnly())
            if (gx10Only.isEmpty() && each.at.value(0).host == "gx10")
                gx10Only = each.key();
        QVERIFY(!gx10Only.isEmpty());
        QTest::mouseClick(library.app.window, Qt::LeftButton, {}, library.rowPoint(gx10Only));
        library.named("modelLibraryPlace-host:gx10")->forceActiveFocus(Qt::TabFocusReason);
        shot("host-chosen");
        library.app.sidePanels.setWidth(fugue::SidePanels::kMinWidth);
        shot("narrow");
    }

    // The pictures (FUGUE_SHOT_DIR=<dir> [FUGUE_SHOT_THEME=<omarchy theme>] [FUGUE_SHOT_TAG=<tag>]): the row menu of a host's file that can
    // open its folder (Open folder on) and of one that cannot (off, drawn off, with its note). Skips without the folder.
    void theOpenFolderMenuPictures() {
        const QByteArray dir = qgetenv("FUGUE_SHOT_DIR");
        if (dir.isEmpty())
            QSKIP("Set FUGUE_SHOT_DIR to take the pictures.");
        const QString theme = qEnvironmentVariable("FUGUE_SHOT_THEME", QStringLiteral("tokyo-night"));
        const QString tag = qEnvironmentVariable("FUGUE_SHOT_TAG", theme);
        Library library(Look{theme, 12});
        library.addHost("gx10", {"diffusion_models/reached.gguf"}, "fugue-helper", "/home/b/fugue-cache", "gx10-f5f4");
        library.addHost("plain", {"diffusion_models/unreached.gguf"}, "fugue-helper", "/m");
        library.app.modelBrowser.setOpenHostFolder([](const QUrl &) {});
        QVERIFY(library.open());
        App &app = library.app;
        for (const auto &[name, picture] : {std::pair{QString("reached.gguf"), QString("menu-reached")}, std::pair{QString("unreached.gguf"), QString("menu-unreached")}}) {
            QString key;
            for (const fugue::BrowserFile &each : app.modelBrowser.hostOnly())
                if (each.model.name == name)
                    key = each.key();
            QVERIFY(!key.isEmpty());
            QTest::mouseClick(app.window, Qt::LeftButton, {}, library.rowPoint(key));
            library.list()->forceActiveFocus();
            app.key(Qt::Key_Menu);
            QObject *menu = nullptr;
            QTRY_VERIFY((menu = app.window->findChild<QObject *>("modelLibraryMenu")) && menu->property("opened").toBool());
            QTest::qWait(250);
            app.window->grabWindow();
            QVERIFY(test_support::grab(app.window).save(QString::fromLocal8Bit(dir) + "/" + tag + "-" + picture + ".png"));
            app.key(Qt::Key_Escape);
            QTRY_VERIFY(!app.window->findChild<QObject *>("modelLibraryMenu"));
        }
    }

    // Open folder on a host's file Fugue can reach by ssh: the button and the menu row open its folder over sftp; one it cannot reach has
    // both off, drawn off, and saying what is missing.
    void openFolderOnAHostsFileOpensItOverSftpOrSaysWhatIsMissing() {
        Library library;
        library.addHost("gx10", {"diffusion_models/reached.gguf"}, "fugue-helper", "/home/b/fugue-cache", "gx10-f5f4");
        library.addHost("plain", {"diffusion_models/unreached.gguf"}, "fugue-helper", "/m");
        QList<QUrl> opened;
        library.app.modelBrowser.setOpenHostFolder([&opened](const QUrl &url) { opened << url; });
        QVERIFY(library.open());
        App &app = library.app;
        const auto keyOf = [&](const QString &name) {
            for (const fugue::BrowserFile &each : app.modelBrowser.hostOnly())
                if (each.model.name == name)
                    return each.key();
            return QString();
        };
        const QUrl there("sftp://gx10-f5f4/home/b/fugue-cache/diffusion_models");
        QQuickItem *button = library.named("modelLibraryOpenFolder");
        const auto press = [&] {
            app.window->grabWindow();
            QTest::mouseClick(app.window, Qt::LeftButton, {}, button->mapToScene(QPointF(button->width() / 2, button->height() / 2)).toPoint());
        };
        QTest::mouseClick(app.window, Qt::LeftButton, {}, library.rowPoint(keyOf("reached.gguf")));
        QVERIFY(button->property("enabled").toBool());
        press();
        QCOMPARE(opened, QList<QUrl>{there});
        // The menu by the keys: Open folder is the first row that can be chosen, and Enter opens it.
        library.list()->forceActiveFocus();
        app.key(Qt::Key_Menu);
        QObject *menu = nullptr;
        QTRY_VERIFY((menu = app.window->findChild<QObject *>("modelLibraryMenu")) && menu->property("opened").toBool());
        app.key(Qt::Key_Return);
        QCOMPARE(opened, (QList<QUrl>{there, there}));
        QTRY_VERIFY(!app.window->findChild<QObject *>("modelLibraryMenu"));
        // One it cannot reach: the button is off and its tip says why; the menu's row is off, drawn faint, and its note says why.
        const QString why = QStringLiteral("Fugue does not know how to reach plain by ssh: add an \"ssh\" field, the host as ssh names it, to its entry in providers.json.");
        QTest::mouseClick(app.window, Qt::LeftButton, {}, library.rowPoint(keyOf("unreached.gguf")));
        QVERIFY(!button->property("enabled").toBool());
        QCOMPARE(button->property("tip").toString(), why);
        press();
        app.key(Qt::Key_Menu);
        QTRY_VERIFY((menu = app.window->findChild<QObject *>("modelLibraryMenu")) && menu->property("opened").toBool());
        app.window->grabWindow();
        QList<QQuickItem *> texts;
        std::function<void(QQuickItem *)> walk = [&](QQuickItem *each) {
            if (each->objectName() == "widgetMenuText" && each->isVisible())
                texts << each;
            for (QQuickItem *child : each->childItems())
                walk(child);
        };
        walk(menu->property("contentItem").value<QQuickItem *>());
        QCOMPARE(texts.size(), 2); // Not on this computer, Open folder
        for (QQuickItem *text : texts)
            QVERIFY2(text->opacity() < 0.6, qPrintable(text->property("text").toString()));
        app.key(Qt::Key_Return); // nothing can be chosen
        app.key(Qt::Key_Escape);
        QCOMPARE(opened.size(), 2);
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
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
};

QTEST_MAIN(TestModelLibraryWindow)
#include "test_model_library_window.moc"
