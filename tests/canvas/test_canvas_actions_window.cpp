// The Canvas view's task bar in the real window (#231, docs/canvas-actions-design.md 4, 12), offscreen, QTest events
// only (no real window, no real pointer), with the window's RunService and a FakeProvider, the canvas store in the
// test's own FUGUE_HOME: draw a rectangle and the bar floats under it; choose an action, type a prompt, Enter, and a
// real queued run shows its progress and the shimmer, then lands a layer the layers panel lists; Escape cancels; an
// error is one plain line; an action whose models are missing offers Download and keeps Generate off; the same in a
// Canvas area; Select subject and Select by words of the Select menu (#238) end in marching ants that Ctrl+Z takes back. FUGUE_SHOT_DIR pictures, dark and light, and a narrow area.

#include <QDir>
#include <QQuickStyle>
#include <QTemporaryDir>
#include <QtTest>

#include "canvas_actions_rig.h"
#include "../test_shard.h"
#include "../window_grab.h"
#include "engine/canvas_store.h"

using namespace actions_test;

namespace {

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

QPoint centerOf(QQuickItem *item) { return item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint(); }

QPoint settled(QQuickWindow *window, const QString &name) {
    QPoint at(-1, -1);
    int still = 0;
    for (int i = 0; still < 5 && i < 500; ++i) {
        QTest::qWait(10);
        QQuickItem *now = find(window, name);
        if (!now) {
            still = 0;
            continue;
        }
        const QPoint here = centerOf(now);
        still = here == at ? still + 1 : 0;
        at = here;
    }
    return still >= 3 ? at : QPoint(-1, -1);
}

// Types `text` into the window's focus, one key each (QTest::keyClicks is for widgets).
void typeInto(QQuickWindow *window, const QString &text) {
    for (const QChar c : text)
        QTest::keyClick(window, c.toLatin1());
}

QString textOf(QQuickWindow *window, const QString &name) {
    QQuickItem *item = find(window, name);
    return item ? item->property("text").toString() : QString();
}

} // namespace

class TestCanvasActionsWindow : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    QString m_canvas, m_head;

    canvas::CanvasStore store() const { return canvas::CanvasStore::forSession(); }
    QString head() const { return store().info(m_canvas)->head; }
    QObject *dialog(App &app) const { return app.window->findChild<QObject *>("canvasViewDialog"); }
    QObject *view(App &app) const { return dialog(app)->property("view").value<QObject *>(); }
    QQuickItem *taskBar(App &app) const { return find(app.window, "canvasTaskBar"); }
    void openDialog(App &app) {
        QVERIFY(app.commands.trigger("file.canvas-view"));
        QTRY_VERIFY(dialog(app) && dialog(app)->property("opened").toBool());
        QTRY_VERIFY(find(app.window, "canvasLayer-0"));
    }
    void click(App &app, const QString &name) {
        const QPoint at = settled(app.window, name);
        QVERIFY2(at.x() >= 0, qPrintable(name + " never settled"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, at);
    }
    // A rectangle drawn on the picture of the (first visible) Canvas view, `size` canvas pixels square from (160, 120).
    void drawRectangle(App &app, int size = 100) {
        QQuickItem *picture = find(app.window, "canvasViewViewer");
        QVERIFY(picture);
        QTRY_VERIFY(picture->property("imageScale").toReal() > 0);
        const auto at = [&](double px, double py) {
            const qreal k = picture->property("imageScale").toReal();
            return picture->mapToScene(QPointF(picture->property("imageX").toReal() + px * k, picture->property("imageY").toReal() + py * k)).toPoint();
        };
        // The picture's place has stopped moving: a bar laid out late (the dialog just opened) shifts it, and the drag with it.
        QPoint place(-1, -1);
        QTRY_VERIFY(std::exchange(place, at(0, 0)) == at(0, 0));
        const QPoint from = at(160, 120), to = at(160 + size, 120 + size);
        QTest::mouseMove(app.window, from);
        QTest::mousePress(app.window, Qt::LeftButton, {}, from);
        for (int i = 1; i <= 8; ++i)
            QTest::mouseMove(app.window, from + (to - from) * i / 8);
        QTest::mouseRelease(app.window, Qt::LeftButton, {}, to);
    }
    // The action menu's row `index` (0 Auto, then the actions in the list's order).
    void chooseAction(App &app, int index) {
        click(app, "canvasTaskAction");
        QObject *menu = nullptr;
        QTRY_VERIFY((menu = app.window->findChild<QObject *>("canvasTaskActionMenu")) && menu->property("opened").toBool());
        QMetaObject::invokeMethod(menu, "choose", Q_ARG(QVariant, index));
        QTRY_VERIFY(!app.window->findChild<QObject *>("canvasTaskActionMenu"));
    }
    int indexOf(Rig &r, const QString &id) const {
        const QVariantList rows = r.actions->actions();
        for (int i = 0; i < rows.size(); ++i)
            if (rows.at(i).toMap().value("id") == id)
                return i + 1; // after Auto
        return -1;
    }
    void typePrompt(App &app, const QString &text) {
        click(app, "canvasTaskPrompt");
        QTRY_VERIFY(find(app.window, "canvasTaskPrompt")->hasActiveFocus());
        typeInto(app.window, text);
        QTRY_COMPARE(textOf(app.window, "canvasTaskPrompt"), text);
    }

    // A row of the view's own menu bar, pressed.
    void viaMenu(App &app, const QString &menu, const QString &command) {
        click(app, "canvasMenuTitle-" + menu);
        click(app, "menuItem-" + command);
    }
    // The Region's inputs of a run the bar started: where it was told to look.
    QJsonObject regionOf(App &app, const QString &run) {
        QFile workflow(app.dir.path() + "/runs/" + run + "/workflow.json");
        if (!QTest::qWaitFor([&] { return workflow.exists(); }, 5000) || !workflow.open(QIODevice::ReadOnly))
            return {};
        return QJsonDocument::fromJson(workflow.readAll()).object().value("graph").toObject().value("nodes").toObject().value("region").toObject().value("inputs").toObject();
    }
    // The bar asked for a run: its id, the mode and the area it said (empty: the whole picture).
    struct Asked {
        QString run, mode;
        QVariantMap area;
    };
    static Asked askedAt(const QSignalSpy &spy, int index) {
        return {spy.at(index).at(0).toString(), spy.at(index).at(1).toString(), spy.at(index).at(2).toMap()};
    }
    static QRect areaRect(const QVariantMap &area) {
        return area.isEmpty() ? QRect() : QRect(area.value("x").toInt(), area.value("y").toInt(), area.value("width").toInt(), area.value("height").toInt());
    }
    static QRect regionRect(const QJsonObject &region) {
        if (region.isEmpty())
            return {-1, -1, 1, 1}; // the run was not found: not "the whole picture"
        return region.value("width").toInt() <= 0 ? QRect() : QRect(region.value("x").toInt(), region.value("y").toInt(), region.value("width").toInt(), region.value("height").toInt());
    }
    void sendWords(App &app, const QString &words) {
        QTRY_VERIFY(find(app.window, "canvasTaskPrompt"));
        click(app, "canvasTaskPrompt");
        QTRY_VERIFY(find(app.window, "canvasTaskPrompt")->hasActiveFocus());
        QTest::keyClick(app.window, Qt::Key_A, Qt::ControlModifier);
        typeInto(app.window, words);
        QTRY_COMPARE(textOf(app.window, "canvasTaskPrompt"), words);
        QTest::keyClick(app.window, Qt::Key_Return);
    }

    MaskLayer *selectionOf(App &app) const { return view(app)->property("selectionMask").value<MaskLayer *>(); }
    // The run's result is in the selection. The run ends before that (canvas/selection_landing.h lands it a pass later): a rectangle drawn
    // in between had the result added into it, and the next request said another area (#951).
    bool landed(App &app) const {
        const QObject *landing = view(app)->findChild<QObject *>("canvasViewSelectionLanding");
        return landing && !landing->property("pending").toBool();
    }
    // What the model answers a select action: the left half of the canvas is red.
    static QByteArray leftHalf() {
        QImage image(512, 384, QImage::Format_RGB32);
        image.fill(Qt::black);
        for (int y = 0; y < 384; ++y)
            for (int x = 0; x < 256; ++x)
                image.setPixel(x, y, qRgb(255, 0, 0));
        QByteArray bytes;
        QBuffer buffer(&bytes);
        buffer.open(QIODevice::WriteOnly);
        image.save(&buffer, "PNG");
        return bytes;
    }

private slots:
    void initTestCase() {
        QQuickStyle::setStyle("Material");
        QVERIFY(m_dir.isValid());
        for (const char *variable : {"FUGUE_PROJECT", "FUGUE_BASE_XDG_CONFIG_HOME", "FUGUE_BASE_XDG_DATA_HOME", "FUGUE_BASE_XDG_STATE_HOME",
                                     "FUGUE_BASE_XDG_CACHE_HOME", "FUGUE_BASE_XDG_RUNTIME_DIR"})
            qunsetenv(variable);
        qputenv("FUGUE_HOME", m_dir.filePath("home").toLocal8Bit());
        qputenv("XDG_CONFIG_HOME", m_dir.filePath("config").toLocal8Bit());
        qputenv("XDG_DATA_HOME", m_dir.filePath("data").toLocal8Bit());
        qputenv("XDG_STATE_HOME", m_dir.filePath("state").toLocal8Bit());
        qputenv("XDG_CACHE_HOME", m_dir.filePath("cache").toLocal8Bit());
        QDir().mkpath(m_dir.filePath("run"));
        qputenv("XDG_RUNTIME_DIR", m_dir.filePath("run").toLocal8Bit());
    }

    void init() {
        QDir(m_dir.filePath("home")).removeRecursively();
        PaintDocument d(512, 384);
        d.loadLayer(LayerKind::Paint, "Base", true, 1, solid(512, 384, {30, 60, 200, 255}));
        const auto made = store().create("Actions", d, "new");
        QVERIFY(made);
        m_canvas = made->id;
        m_head = made->head;
    }

    // The hobbyist's loop (design 9): drag a rectangle, type, Enter; progress and the shimmer while it runs; a layer.
    void aRectangleATypedPromptAndEnterLandALayer() {
        Rig r;
        QVERIFY(r.app.open());
        openDialog(r.app);
        QVERIFY(!taskBar(r.app)); // nothing selected: no bar over the picture
        drawRectangle(r.app);
        QTRY_VERIFY(taskBar(r.app));
        // Under the selection.
        QQuickItem *box = find(r.app.window, "canvasTaskBox");
        const QRectF selection = taskBar(r.app)->property("selectionBox").toRectF();
        QVERIFY(selection.width() > 0);
        QVERIFY(box->y() >= selection.bottom());
        // Auto picks Generative fill, whose models are not here: Generate is off; choose Test fill.
        QVERIFY(!find(r.app.window, "canvasTaskGenerate")->isEnabled());
        chooseAction(r.app, indexOf(r, "test-fill"));
        QCOMPARE(textOf(r.app.window, "canvasTaskAction"), QStringLiteral("Test fill"));
        typePrompt(r.app, "a red umbrella");
        QVERIFY(find(r.app.window, "canvasTaskGenerate")->isEnabled());
        QTest::keyClick(r.app.window, Qt::Key_Return);
        QTRY_COMPARE(r.jobs().size(), 1);
        QTRY_VERIFY(find(r.app.window, "canvasTaskCancel"));
        QVERIFY(!find(r.app.window, "canvasTaskGenerate"));
        r.onFake([&](FakeProvider &f) { f.progress(f.jobs().at(0), 0.45, "sampling"); });
        QTRY_COMPARE(textOf(r.app.window, "canvasTaskStatus"), QStringLiteral("Generating… 45%"));
        QVERIFY(find(r.app.window, "canvasTaskShimmer"));
        // The Sampler's step frame shows in the selection over the shimmer, and goes with the run.
        QVERIFY(!find(r.app.window, "canvasLiveFill"));
        const QString step = m_dir.filePath("step.png");
        QVERIFY(QImage(32, 32, QImage::Format_RGB32).save(step));
        emit r.service->event(r.actions->lastRun(), {{"event", "node.preview"}, {"node", "gen"},
                                                      {"thumbnails", QJsonObject{{"preview", QJsonObject{{"url", QUrl::fromLocalFile(step).toString()}}}}}});
        QTRY_VERIFY(find(r.app.window, "canvasLiveFill"));
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", png(64, 64)}}); });
        QTRY_VERIFY(!r.actions->busy());
        QTRY_VERIFY(!find(r.app.window, "canvasLiveFill")); // faded away
        QTRY_VERIFY(find(r.app.window, "canvasLayer-1")); // the layer, in the layers panel
        QVERIFY(head() != m_head);
        QTRY_VERIFY(find(r.app.window, "canvasTaskGenerate"));
        QVERIFY(!find(r.app.window, "canvasTaskShimmer"));
        QVERIFY(!r.runs->busy()); // the Graph's runs never saw it
        // Up in the empty field brings the prompt back.
        click(r.app, "canvasTaskPrompt");
        find(r.app.window, "canvasTaskPrompt")->setProperty("text", QString());
        QTest::keyClick(r.app.window, Qt::Key_Up);
        QTRY_COMPARE(textOf(r.app.window, "canvasTaskPrompt"), QStringLiteral("a red umbrella"));
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Live (#315): the toggle in the bar turns the link on; typing a prompt starts a preview in the selection that lands nothing;
    // Enter keeps it as a layer through the same seed (the sampler is a cache hit).
    void liveFollowsThePromptAndEnterKeepsThePreview() {
        Rig r;
        r.actions->setLiveQuiet(20);
        QVERIFY(r.app.open());
        openDialog(r.app);
        drawRectangle(r.app);
        QTRY_VERIFY(taskBar(r.app));
        chooseAction(r.app, indexOf(r, "test-fill"));
        typePrompt(r.app, "a red umbrella");
        click(r.app, "canvasTaskLive");
        QVERIFY(r.actions->live());
        QTRY_COMPARE(r.jobs().size(), 1);
        QVERIFY(find(r.app.window, "canvasTaskGenerate")); // a preview is not a Generate
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", png(64, 64)}}); });
        QTRY_VERIFY(!r.actions->liveBusy());
        QCOMPARE(head(), m_head);
        QTest::keyClick(r.app.window, Qt::Key_Return);
        QTRY_VERIFY(head() != m_head);
        QCOMPARE(r.jobs().size(), 1);
        QTest::qWait(200); // the kept layer starts no new preview
        QCOMPARE(r.jobs().size(), 1);
        click(r.app, "canvasTaskLive");
        QVERIFY(!r.actions->live());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Escape cancels this bar's run: nothing lands, nothing is said; an error is one plain line in the error color.
    void escapeCancelsAndAnErrorIsOnePlainLine() {
        Rig r;
        QVERIFY(r.app.open());
        openDialog(r.app);
        drawRectangle(r.app);
        QTRY_VERIFY(taskBar(r.app));
        chooseAction(r.app, indexOf(r, "test-fill"));
        typePrompt(r.app, "a cat");
        QTest::keyClick(r.app.window, Qt::Key_Return);
        QTRY_COMPARE(r.jobs().size(), 1);
        QSignalSpy finished(r.actions.get(), &CanvasActions::finished);
        QTest::keyClick(r.app.window, Qt::Key_Escape);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(finished.first().at(1).toString(), QStringLiteral("cancelled"));
        QVERIFY(dialog(r.app)->property("opened").toBool()); // the Escape was the bar's, not the dialog's
        QCOMPARE(head(), m_head);
        QTRY_VERIFY(!find(r.app.window, "canvasTaskStatusRow"));
        // A failure: one line, the plain words.
        QTest::keyClick(r.app.window, Qt::Key_Return);
        QTRY_COMPARE(r.jobs().size(), 2);
        r.onFake([&](FakeProvider &f) { f.fail(f.jobs().at(1), makeError("mask_empty", "Nothing is painted in the mask.")); });
        QTRY_COMPARE(textOf(r.app.window, "canvasTaskStatus"), QStringLiteral("The selection is empty. Draw one, then Generate."));
        QCOMPARE(find(r.app.window, "canvasTaskStatus")->property("color").value<QColor>(),
                 r.app.theme.look()->property("error").value<QColor>());
        // A pack's or a server's words are never markup (rich text could name a picture to fetch).
        QCOMPARE(find(r.app.window, "canvasTaskStatus")->property("textFormat").toInt(), int(Qt::PlainText));
        // Typing clears it.
        typeInto(r.app.window, "s");
        QTRY_VERIFY(!find(r.app.window, "canvasTaskStatusRow"));
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Models missing (design 4): the line says how much, Download goes through the window's download line, Generate stays off.
    void missingModelsOfferDownloadAndKeepGenerateOff() {
        Rig r;
        QVERIFY(r.app.open());
        openDialog(r.app);
        drawRectangle(r.app);
        QTRY_VERIFY(taskBar(r.app));
        typePrompt(r.app, "a red umbrella");
        const QString status = textOf(r.app.window, "canvasTaskStatus");
        QVERIFY2(status.startsWith("Generative fill needs 3 models, "), qPrintable(status));
        QVERIFY(find(r.app.window, "canvasTaskDownload"));
        QQuickItem *generate = find(r.app.window, "canvasTaskGenerate");
        QVERIFY(!generate->isEnabled());
        QCOMPARE(generate->property("tip").toString(), QStringLiteral("Download the models first"));
        QTest::keyClick(r.app.window, Qt::Key_Return); // Enter does nothing either
        QTest::qWait(200);
        QCOMPARE(r.jobs().size(), 0);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // "Use my file": the line says the files that stand in, with nothing to download, and Generate is on.
    void theFilesOnDiskAreSaidAndGenerateIsOn() {
        Rig r;
        const QString folder = dataDir() + "/models/";
        writeModel(folder + "diffusion_models/flux-2-klein-4b-Q8_0.safetensors");
        writeModel(folder + "text_encoders/qwen_3_4b.safetensors", 2);
        r.addTemplate("generative-fill", kModelFill);
        QVERIFY(r.app.open());
        openDialog(r.app);
        drawRectangle(r.app);
        QTRY_VERIFY(taskBar(r.app));
        typePrompt(r.app, "a red umbrella");
        QTRY_COMPARE(textOf(r.app.window, "canvasTaskStatus"),
                     QStringLiteral("Using flux-2-klein-4b-Q8_0.safetensors (same model, Q8_0), qwen_3_4b.safetensors (same model, full-precision) from your disk."));
        QVERIFY(!find(r.app.window, "canvasTaskDownload"));
        QVERIFY(find(r.app.window, "canvasTaskGenerate")->isEnabled());
        // While a file is read before the run, the line says so.
        QStringList said;
        connect(r.actions.get(), &CanvasActions::readingChanged, this, [&] { said << textOf(r.app.window, "canvasTaskStatus"); });
        QTest::keyClick(r.app.window, Qt::Key_Return);
        QTRY_COMPARE(r.jobs().size(), 1);
        QVERIFY2(!said.filter("Reading flux-2-klein-4b-Q8_0.safetensors").isEmpty(), qPrintable(said.join('|')));
        r.actions->cancel();
        QDir(dataDir() + "/models").removeRecursively();
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Slice 6: an action on the current layer (a stand-in for Remove background, no pack) runs from the bar with one click, no prompt.
    void anActionOnTheCurrentLayerRunsInOneClick() {
        Rig r;
        r.addTemplate("lib-cut", kCutAction, "Cut");
        QVERIFY(r.app.open());
        openDialog(r.app);
        drawRectangle(r.app);
        QTRY_VERIFY(taskBar(r.app));
        chooseAction(r.app, indexOf(r, "lib-cut"));
        QTRY_VERIFY(find(r.app.window, "canvasTaskGenerate")->isEnabled());
        QVERIFY(!find(r.app.window, "canvasTaskInstallPack"));
        click(r.app, "canvasTaskGenerate");
        QTRY_VERIFY(head() != m_head);
        const auto tree = store().tree(store().revision(m_canvas, head())->tree);
        QCOMPARE(int(tree->layers.size()), 1);
        QVERIFY(tree->layers.front().hasMask);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Expand's row (#847): how the canvas grows is one side by an amount, or a shape; a shape that has two ways round says which, Original and 1:1
    // have only one. The bar sends what was chosen.
    void growTheCanvasOnOneSideOrToAShape() {
        Rig r;
        r.addRepositoryTemplate("expand");
        QVERIFY(r.app.open());
        openDialog(r.app);
        drawRectangle(r.app);
        QTRY_VERIFY(taskBar(r.app));
        chooseAction(r.app, indexOf(r, "expand"));
        QTRY_VERIFY(find(r.app.window, "canvasTaskExpandRow"));
        const auto choose = [&](const QString &button, const QString &menuName, int row) {
            click(r.app, button);
            QObject *menu = nullptr;
            QTRY_VERIFY((menu = r.app.window->findChild<QObject *>(menuName)) && menu->property("opened").toBool());
            QMetaObject::invokeMethod(menu, "choose", Q_ARG(QVariant, row));
            QTRY_VERIFY(!r.app.window->findChild<QObject *>(menuName));
        };
        QCOMPARE(textOf(r.app.window, "canvasTaskExpandShape"), QStringLiteral("One side"));
        QVERIFY(find(r.app.window, "canvasTaskExpand"));
        QVERIFY(!find(r.app.window, "canvasTaskExpandTurn"));
        QCOMPARE(taskBar(r.app)->property("expandRatio").toString(), QString());

        choose("canvasTaskExpandShape", "canvasTaskExpandShapeMenu", 6); // 16:9
        QTRY_COMPARE(textOf(r.app.window, "canvasTaskExpandShape"), QStringLiteral("16:9"));
        QTRY_VERIFY(!find(r.app.window, "canvasTaskExpand"));
        QTRY_VERIFY(find(r.app.window, "canvasTaskExpandTurn"));
        QCOMPARE(textOf(r.app.window, "canvasTaskExpandTurn"), QStringLiteral("Landscape"));
        choose("canvasTaskExpandTurn", "canvasTaskExpandTurnMenu", 1);
        QTRY_COMPARE(textOf(r.app.window, "canvasTaskExpandTurn"), QStringLiteral("Portrait"));
        QCOMPARE(taskBar(r.app)->property("expandRatio").toString(), QStringLiteral("16:9"));
        QCOMPARE(taskBar(r.app)->property("expandOrientation").toString(), QStringLiteral("portrait"));

        choose("canvasTaskExpandShape", "canvasTaskExpandShapeMenu", 1); // Original: one way round
        QTRY_COMPARE(textOf(r.app.window, "canvasTaskExpandShape"), QStringLiteral("Original"));
        QTRY_VERIFY(!find(r.app.window, "canvasTaskExpandTurn"));
        choose("canvasTaskExpandShape", "canvasTaskExpandShapeMenu", 0); // back to one side
        QTRY_VERIFY(find(r.app.window, "canvasTaskExpand"));
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // The real template, whose pack is not installed here, shows what it needs with Install… and keeps Generate off. Install… asks
    // the window (Settings > Packs, which asks the person); nothing is installed by the test.
    void aMissingPackShowsWhatItNeedsAndInstallAsksTheWindow() {
        Rig r;
        r.addRepositoryTemplate("remove-background-action");
        QVERIFY(r.app.open());
        openDialog(r.app);
        drawRectangle(r.app);
        QTRY_VERIFY(taskBar(r.app));
        chooseAction(r.app, indexOf(r, "remove-background-action"));
        QTRY_COMPARE(textOf(r.app.window, "canvasTaskStatus"), QStringLiteral("Needs the Remove Background pack"));
        QQuickItem *generate = find(r.app.window, "canvasTaskGenerate");
        QVERIFY(!generate->isEnabled());
        QCOMPARE(generate->property("tip").toString(), QStringLiteral("Install the pack first"));
        QVERIFY(!find(r.app.window, "canvasTaskDownload")); // the models wait for the pack
        QSignalSpy asked(&r.app.workflows, &Workflows::packInstallRequested);
        click(r.app, "canvasTaskInstallPack");
        QCOMPARE(asked.size(), 1);
    }

    // The words field has the focus and a tool is picked by the pointer: the canvas gets the focus back, so Ctrl+Z takes the selection back
    // and the words stay as they were (the field used to keep the focus, and Ctrl+Z edited the words). A press on the picture does the same.
    void aToolPickedByPointerLeavesTheWordsFieldForTheCanvas() {
        Rig r;
        r.addTemplate("select-subject", selectByModel("Select subject", false));
        QVERIFY(r.app.open());
        openDialog(r.app);
        drawRectangle(r.app);
        QTRY_VERIFY(taskBar(r.app));
        viaMenu(r.app, "Select", "canvas-view.select-subject");
        QTRY_COMPARE(r.jobs().size(), 1);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", leftHalf()}}); });
        QTRY_VERIFY(!selectionOf(r.app)->isEmpty());
        QTRY_VERIFY(find(r.app.window, "canvasViewAnts")->property("outlined").toBool());
        typePrompt(r.app, "the cat");
        click(r.app, "canvasViewTool-hand");
        QTRY_COMPARE(view(r.app)->property("tool").toString(), QStringLiteral("hand"));
        QVERIFY(!find(r.app.window, "canvasTaskPrompt")->hasActiveFocus());
        QTRY_VERIFY(find(r.app.window, "canvasViewViewer")->hasActiveFocus());
        QTest::keyClick(r.app.window, Qt::Key_Z, Qt::ControlModifier);
        QTRY_VERIFY(selectionOf(r.app)->isEmpty());
        QCOMPARE(textOf(r.app.window, "canvasTaskPrompt"), QStringLiteral("the cat"));
        // A tool chosen with the keyboard leaves the focus on its button: Tab goes on from there.
        QQuickItem *button = find(r.app.window, "canvasViewTool-brush");
        button->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(r.app.window, Qt::Key_Space);
        QTRY_COMPARE(view(r.app)->property("tool").toString(), QStringLiteral("brush"));
        QVERIFY(button->hasActiveFocus());
        // A press on the picture, with the focus back in the field.
        click(r.app, "canvasTaskPrompt");
        QTRY_VERIFY(find(r.app.window, "canvasTaskPrompt")->hasActiveFocus());
        click(r.app, "canvasViewViewer");
        QTRY_VERIFY(!find(r.app.window, "canvasTaskPrompt")->hasActiveFocus());
        QCOMPARE(textOf(r.app.window, "canvasTaskPrompt"), QStringLiteral("the cat"));
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Select > Select subject… (#238): the run, the marching ants, Ctrl+Z back to the area that was drawn, and the chosen action left as it was.
    // Select by words…: the field takes the words and every key with them, nothing typed is refused, and the bar keeps the mode.
    void selectingFromTheMenuEndsInAntsAndCtrlZBringsTheAreaBack() {
        Rig r;
        r.addTemplate("select-subject", selectByModel("Select subject", false));
        r.addTemplate("select-words", selectByModel("Select by words", true));
        QVERIFY(r.app.open());
        openDialog(r.app);
        drawRectangle(r.app); // 100 px from 160, 120
        QTRY_VERIFY(taskBar(r.app));
        viaMenu(r.app, "Select", "canvas-view.select-subject");
        QTRY_COMPARE(r.jobs().size(), 1);
        QTRY_VERIFY(textOf(r.app.window, "canvasTaskStatus").startsWith("Selecting"));
        QCOMPARE(textOf(r.app.window, "canvasTaskAction"), QStringLiteral("Auto"));
        QVERIFY(selectionOf(r.app)->isEmpty()); // the rectangle is still the selection
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", leftHalf()}}); });
        QTRY_VERIFY(!selectionOf(r.app)->isEmpty());
        QCOMPARE(r.actions->error(), QString());
        QCOMPARE(selectionOf(r.app)->valueAt(20, 20), 255);
        QCOMPARE(selectionOf(r.app)->valueAt(400, 200), 0);
        QTRY_VERIFY(find(r.app.window, "canvasViewAnts"));
        QTRY_VERIFY(find(r.app.window, "canvasViewAnts")->property("outlined").toBool());
        QCOMPARE(head(), m_head); // no layer, no revision
        QMetaObject::invokeMethod(view(r.app), "refresh"); // the store read again is no change: Ctrl+Z is still the selection's
        QTest::keyClick(r.app.window, Qt::Key_Z, Qt::ControlModifier);
        QTRY_VERIFY(selectionOf(r.app)->isEmpty());
        QVERIFY(view(r.app)->property("hasFreeRect").toBool()); // the rectangle drawn before, itself
        QTest::keyClick(r.app.window, Qt::Key_Z, Qt::ControlModifier); // a second one takes nothing more of it
        QTest::qWait(20);
        QVERIFY(view(r.app)->property("hasFreeRect").toBool());
        QCOMPARE(head(), m_head);
        // By words.
        QVERIFY(!find(r.app.window, "canvasTaskSelectRow"));
        viaMenu(r.app, "Select", "canvas-view.select-words");
        QTRY_VERIFY(find(r.app.window, "canvasTaskSelectRow"));
        QTRY_VERIFY(find(r.app.window, "canvasTaskPrompt")->hasActiveFocus());
        QVERIFY(!find(r.app.window, "canvasTaskGenerate")->isEnabled());
        QCOMPARE(find(r.app.window, "canvasTaskGenerate")->property("tip").toString(), QStringLiteral("Type what to select"));
        QTest::keyClick(r.app.window, Qt::Key_Return);
        QCOMPARE(r.jobs().size(), 1); // empty: nothing ran
        const QString tool = view(r.app)->property("tool").toString();
        typeInto(r.app.window, "bevx q1");
        QTest::keyClick(r.app.window, Qt::Key_Delete); // at the end of the field: nothing there, and not the layer's
        QTest::keyClick(r.app.window, Qt::Key_Backspace);
        QCOMPARE(textOf(r.app.window, "canvasTaskPrompt"), QStringLiteral("bevx q"));
        QCOMPARE(view(r.app)->property("tool").toString(), tool);
        QVERIFY(!view(r.app)->property("quickMask").toBool());
        QCOMPARE(head(), m_head);
        click(r.app, "canvasTaskSelectMode-subtract");
        click(r.app, "canvasTaskGenerate");
        QTRY_COMPARE(r.jobs().size(), 2);
        r.onFake([&](FakeProvider &f) {
            QCOMPARE(f.submitted(f.jobs().at(1)).params.value("prompt").toString(), QStringLiteral("bevx q"));
            f.finish(f.jobs().at(1), {{"image.png", leftHalf()}});
        });
        QTRY_COMPARE(selectionOf(r.app)->valueAt(258, 160), 255); // taken from the area (160 to 260)
        QCOMPARE(selectionOf(r.app)->valueAt(200, 160), 0);
        QCOMPARE(textOf(r.app.window, "canvasTaskAction"), QStringLiteral("Select by words"));
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Select by words in an area (#238 slice 2): the toggle "In the area" is there only when there is an area, on by default; the request
    // carries the rectangle (not the result) and the toggle off, Add, Subtract and Intersect send nothing, and trying other words after a
    // result looks again where the person pointed.
    void selectByWordsLooksInTheAreaTheToggleSaysAndTheBarSendsNothingElse() {
        Rig r;
        r.addTemplate("select-words", selectByModel("Select by words", true, "optional"));
        QVERIFY(r.app.open());
        openDialog(r.app);
        QObject *bar = nullptr;
        viaMenu(r.app, "Select", "canvas-view.select-words");
        QTRY_VERIFY(find(r.app.window, "canvasTaskSelectRow"));
        QTRY_VERIFY((bar = taskBar(r.app)));
        QSignalSpy asked(bar, SIGNAL(selectAsked(QString, QString, QVariant)));
        // Nothing selected: the whole picture is all there is to look in, and the toggle has nothing to say.
        QVERIFY(!find(r.app.window, "canvasTaskSelectInArea"));
        QCOMPARE(find(r.app.window, "canvasTaskPrompt")->property("placeholderText").toString(), QStringLiteral("Name what to select"));
        // A rectangle: the toggle is on, and the words are for the area.
        drawRectangle(r.app); // 100 px from 160, 120
        QTRY_VERIFY(find(r.app.window, "canvasTaskSelectInArea"));
        QQuickItem *toggle = find(r.app.window, "canvasTaskSelectInArea");
        QCOMPARE(toggle->property("text").toString(), QStringLiteral("In the area"));
        QVERIFY(toggle->property("current").toBool() && toggle->property("checkable").toBool());
        QVERIFY(toggle->property("tip").toString().startsWith("Looks only in the area you drew"));
        QCOMPARE(find(r.app.window, "canvasTaskPrompt")->property("placeholderText").toString(), QStringLiteral("What to select in the area"));
        sendWords(r.app, "mug");
        QTRY_COMPARE(asked.size(), 1);
        QCOMPARE(areaRect(askedAt(asked, 0).area), QRect(160, 120, 100, 100));
        QTRY_COMPARE(r.jobs().size(), 1);
        QCOMPARE(regionRect(regionOf(r.app, askedAt(asked, 0).run)), QRect(160, 120, 100, 100));
        QVERIFY(!regionOf(r.app, askedAt(asked, 0).run).contains("selection"));
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", leftHalf()}}); });
        QTRY_VERIFY(!selectionOf(r.app)->isEmpty());
        QTRY_VERIFY(bar->property("resultShown").toBool());
        QCOMPARE(areaRect(bar->property("resultArea").toMap()), QRect(160, 120, 100, 100));
        // Other words after the result: the area the person pointed at again, never the result (the left half of the picture).
        QVERIFY(find(r.app.window, "canvasTaskSelectInArea"));
        sendWords(r.app, "cup");
        QTRY_COMPARE(asked.size(), 2);
        QCOMPARE(areaRect(askedAt(asked, 1).area), QRect(160, 120, 100, 100));
        QTRY_COMPARE(r.jobs().size(), 2);
        QCOMPARE(regionRect(regionOf(r.app, askedAt(asked, 1).run)), QRect(160, 120, 100, 100));
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(1), {{"image.png", leftHalf()}}); });
        QTRY_VERIFY(!r.actions->selecting());
        // Off: nothing is sent, the whole picture is looked at, and the toggle and the placeholder say so.
        click(r.app, "canvasTaskSelectInArea");
        QTRY_VERIFY(!find(r.app.window, "canvasTaskSelectInArea")->property("current").toBool());
        QVERIFY(find(r.app.window, "canvasTaskSelectInArea")->property("tip").toString().startsWith("Looks in the whole picture"));
        QCOMPARE(find(r.app.window, "canvasTaskPrompt")->property("placeholderText").toString(), QStringLiteral("Name what to select"));
        sendWords(r.app, "mugs");
        QTRY_COMPARE(asked.size(), 3);
        QCOMPARE(areaRect(askedAt(asked, 2).area), QRect(160, 120, 100, 100)); // remembered all the same
        QTRY_COMPARE(r.jobs().size(), 3);
        QCOMPARE(regionRect(regionOf(r.app, askedAt(asked, 2).run)), QRect());
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(2), {{"image.png", leftHalf()}}); });
        QTRY_VERIFY(!r.actions->selecting());
        // The drawn area is remembered, so the toggle stays and can be turned on again. A new rectangle finds it off (this bar's).
        QTRY_VERIFY(bar->property("resultShown").toBool());
        QCOMPARE(areaRect(bar->property("resultArea").toMap()), QRect(160, 120, 100, 100));
        QVERIFY(find(r.app.window, "canvasTaskSelectInArea"));
        drawRectangle(r.app, 80);
        QTRY_VERIFY(find(r.app.window, "canvasTaskSelectInArea"));
        QVERIFY(!bar->property("resultShown").toBool());
        QVERIFY(!find(r.app.window, "canvasTaskSelectInArea")->property("current").toBool());
        click(r.app, "canvasTaskSelectInArea");
        sendWords(r.app, "mug");
        QTRY_COMPARE(asked.size(), 4);
        QCOMPARE(areaRect(askedAt(asked, 3).area), QRect(160, 120, 80, 80));
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // The modes: Add, Subtract and Intersect join the result to the person's own selection, which is not the area to look in; after a result,
    // the area it was made in is the one to look in again in every mode. Select subject looks everywhere and a `required` select action
    // keeps taking the selection.
    void onlyNewTakesTheOwnSelectionAsTheAreaAndOtherActionsKeepTheirWay() {
        Rig r;
        r.addTemplate("select-words", selectByModel("Select by words", true, "optional"));
        r.addTemplate("select-subject", selectByModel("Select subject", false));
        r.addTemplate("select-in-box", selectByModel("Select in box", true, "required"));
        QVERIFY(r.app.open());
        openDialog(r.app);
        drawRectangle(r.app);
        QTRY_VERIFY(taskBar(r.app));
        QSignalSpy asked(taskBar(r.app), SIGNAL(selectAsked(QString, QString, QVariant)));
        viaMenu(r.app, "Select", "canvas-view.select-words");
        QTRY_VERIFY(find(r.app.window, "canvasTaskSelectInArea"));
        for (const char *mode : {"add", "subtract", "intersect"}) {
            click(r.app, QStringLiteral("canvasTaskSelectMode-") + mode);
            QTRY_VERIFY2(!find(r.app.window, "canvasTaskSelectInArea"), mode);
            QCOMPARE(find(r.app.window, "canvasTaskPrompt")->property("placeholderText").toString(), QStringLiteral("Name what to select"));
        }
        click(r.app, "canvasTaskSelectMode-add");
        sendWords(r.app, "mug");
        QTRY_COMPARE(asked.size(), 1);
        QCOMPARE(askedAt(asked, 0).mode, QStringLiteral("add"));
        QVERIFY(askedAt(asked, 0).area.isEmpty());
        QTRY_COMPARE(r.jobs().size(), 1);
        QCOMPARE(regionRect(regionOf(r.app, askedAt(asked, 0).run)), QRect()); // the whole picture
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", leftHalf()}}); });
        QTRY_VERIFY(landed(r.app));
        // Select subject, with a rectangle drawn: nothing sent.
        drawRectangle(r.app);
        viaMenu(r.app, "Select", "canvas-view.select-subject");
        QTRY_COMPARE(asked.size(), 2);
        QVERIFY(askedAt(asked, 1).area.isEmpty());
        QTRY_COMPARE(r.jobs().size(), 2);
        QCOMPARE(regionRect(regionOf(r.app, askedAt(asked, 1).run)), QRect());
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(1), {{"image.png", leftHalf()}}); });
        QTRY_VERIFY(landed(r.app));
        // An action that needs a selection takes it as it always did, in any mode, with no toggle.
        drawRectangle(r.app);
        taskBar(r.app)->setProperty("chosen", "select-in-box");
        QTRY_VERIFY(!find(r.app.window, "canvasTaskSelectInArea"));
        sendWords(r.app, "mug");
        QTRY_COMPARE(asked.size(), 3);
        QCOMPARE(areaRect(askedAt(asked, 2).area), QRect(160, 120, 100, 100));
        QTRY_COMPARE(r.jobs().size(), 3);
        QCOMPARE(regionRect(regionOf(r.app, askedAt(asked, 2).run)), QRect(160, 120, 100, 100));
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(2), {{"image.png", leftHalf()}}); });
        QTRY_VERIFY(landed(r.app));
        // A result made in an area, tried again in Add: the same area.
        QMetaObject::invokeMethod(view(r.app), "deselect"); // a drag from the old frame's corner would size it
        QTRY_VERIFY(!taskBar(r.app) || !taskBar(r.app)->property("selection").isValid() || taskBar(r.app)->property("selection").isNull());
        drawRectangle(r.app, 90);
        taskBar(r.app)->setProperty("chosen", "select-words");
        click(r.app, "canvasTaskSelectMode-replace");
        sendWords(r.app, "mug");
        QTRY_COMPARE(asked.size(), 4);
        QCOMPARE(areaRect(askedAt(asked, 3).area).size(), QSize(90, 90));
        QTRY_COMPARE(r.jobs().size(), 4);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(3), {{"image.png", leftHalf()}}); });
        QTRY_VERIFY(landed(r.app));
        QTRY_VERIFY(taskBar(r.app)->property("resultShown").toBool());
        click(r.app, "canvasTaskSelectMode-add");
        QVERIFY(find(r.app.window, "canvasTaskSelectInArea")); // the result's area, in every mode
        sendWords(r.app, "cup");
        QTRY_COMPARE(asked.size(), 5);
        QCOMPARE(askedAt(asked, 4).mode, QStringLiteral("add"));
        QCOMPARE(areaRect(askedAt(asked, 4).area), areaRect(askedAt(asked, 3).area)); // the rectangle, not what it made
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // A painted selection is the area by its stored hash, sent again with other words; an action without words that the Select menu runs (its
    // result is New) looks in it whatever the row's mode is.
    void aPaintedSelectionIsTheAreaByItsHash() {
        Rig r;
        r.addTemplate("select-words", selectByModel("Select by words", true, "optional"));
        r.addTemplate("select-subject", selectByModel("Select subject", false, "optional"));
        QVERIFY(r.app.open());
        openDialog(r.app);
        viaMenu(r.app, "Select", "canvas-view.select-words");
        QTRY_VERIFY(taskBar(r.app));
        QSignalSpy asked(taskBar(r.app), SIGNAL(selectAsked(QString, QString, QVariant)));
        const auto paint = [&] { selectionOf(r.app)->fillRect(30, 40, 50, 60, false); };
        paint();
        QTRY_VERIFY(find(r.app.window, "canvasTaskSelectInArea"));
        for (const char *words : {"mug", "cup"}) {
            sendWords(r.app, words);
            const int n = asked.size() - 1;
            QVERIFY(n >= 0);
            const QVariantMap area = askedAt(asked, n).area;
            QCOMPARE(areaRect(area), QRect(30, 40, 50, 60));
            QVERIFY(area.value("selection").toString().startsWith("sha256:"));
            QCOMPARE(area, askedAt(asked, 0).area);
            QCOMPARE(regionOf(r.app, askedAt(asked, n).run).value("selection").toString(), area.value("selection").toString());
            QTRY_COMPARE(r.jobs().size(), n + 1);
            r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(n), {{"image.png", leftHalf()}}); });
            QTRY_VERIFY(!r.actions->busy());
            QTRY_VERIFY(taskBar(r.app)->property("resultShown").toBool());
        }
        paint(); // one's own again
        QTRY_VERIFY(!taskBar(r.app)->property("resultShown").toBool());
        click(r.app, "canvasTaskSelectMode-add");
        viaMenu(r.app, "Select", "canvas-view.select-subject");
        QTRY_COMPARE(asked.size(), 3);
        QCOMPARE(askedAt(asked, 2).mode, QStringLiteral("replace"));
        QVERIFY(askedAt(asked, 2).area.value("selection").toString().startsWith("sha256:"));
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // What the Select menu cannot run it says: an action of a library that has the name and makes a picture never starts (with whatever
    // prompt is in the field), a broken one says why, none says where templates come from. A notice over another has its own time.
    void theSelectMenuSaysWhatItCannotRun() {
        Rig r;
        r.addTemplate("select-subject", kTestFill);
        QVERIFY(r.app.open());
        openDialog(r.app);
        drawRectangle(r.app);
        QTRY_VERIFY(taskBar(r.app));
        chooseAction(r.app, indexOf(r, "test-fill"));
        typePrompt(r.app, "a red umbrella");
        viaMenu(r.app, "Select", "canvas-view.select-subject");
        QTRY_VERIFY(textOf(r.app.window, "canvasViewSelectionNoticeText").contains("makes a picture"));
        QVERIFY(!r.actions->busy());
        QCOMPARE(r.jobs().size(), 0);
        QCOMPARE(textOf(r.app.window, "canvasTaskAction"), QStringLiteral("Test fill"));
        r.addTemplate("select-subject", QByteArray(kSelectAction).replace(R"("format": 1)", R"("format": 9)"));
        viaMenu(r.app, "Select", "canvas-view.select-subject");
        QTRY_COMPARE(textOf(r.app.window, "canvasViewSelectionNoticeText"), QStringLiteral("Needs a newer Fugue."));
        viaMenu(r.app, "Select", "canvas-view.select-words");
        QTRY_VERIFY(textOf(r.app.window, "canvasViewSelectionNoticeText").contains("does not have yet"));
        QObject *timer = r.app.window->findChild<QObject *>("canvasViewSelectionNoticeTimer");
        QVERIFY(timer);
        const auto say = [&](const char *words) {
            QMetaObject::invokeMethod(view(r.app), "selectionSays", Q_ARG(QVariant, words), Q_ARG(QVariant, true));
        };
        timer->setProperty("interval", 1000);
        say("one");
        QTest::qWait(700);
        say("two");
        QTest::qWait(500);
        QCOMPARE(textOf(r.app.window, "canvasViewSelectionNoticeText"), QStringLiteral("two"));
        QTRY_VERIFY(!find(r.app.window, "canvasViewSelectionNotice"));
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // A result that comes while a rectangle is dragged says that it waits; the rectangle drawn then is the newer one and stays, and the words
    // say so.
    void aResultWaitsForADragAndSaysSo() {
        Rig r;
        r.addTemplate("select-subject", selectByModel("Select subject", false));
        QVERIFY(r.app.open());
        openDialog(r.app);
        viaMenu(r.app, "Select", "canvas-view.select-subject");
        QTRY_COMPARE(r.jobs().size(), 1);
        QQuickItem *picture = find(r.app.window, "canvasViewViewer");
        const QPoint from = picture->mapToScene(QPointF(picture->width() / 3, picture->height() / 3)).toPoint();
        QTest::mouseMove(r.app.window, from);
        QTest::mousePress(r.app.window, Qt::LeftButton, {}, from);
        for (int i = 1; i <= 4; ++i)
            QTest::mouseMove(r.app.window, from + QPoint(10, 10) * i);
        QTRY_VERIFY(view(r.app)->property("gesturing").toBool());
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", leftHalf()}}); });
        QTRY_VERIFY(!r.actions->busy());
        QTRY_VERIFY(textOf(r.app.window, "canvasViewSelectionNoticeText").startsWith("The selection is ready"));
        QVERIFY(selectionOf(r.app)->isEmpty());
        QTest::mouseRelease(r.app.window, Qt::LeftButton, {}, from + QPoint(40, 40));
        QTRY_VERIFY(textOf(r.app.window, "canvasViewSelectionNoticeText").contains("yours was kept"));
        QVERIFY(view(r.app)->property("hasFreeRect").toBool());
        QVERIFY(selectionOf(r.app)->isEmpty());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Select by words from a Canvas area's header: the words go to the field, Enter runs, the result lands in that area's view. And the bar
    // keeps every control inside itself however narrow the area is.
    void selectByWordsWorksFromAnAreasHeaderAndTheBarFitsANarrowOne() {
        Rig r;
        r.addTemplate("select-words", selectByModel("Select by words", true, "optional"));
        QVERIFY(r.app.open());
        QVERIFY(r.app.commands.trigger("area.split-row"));
        QTRY_VERIFY(find(r.app.window, "canvasArea"));
        QTRY_VERIFY(find(r.app.window, "canvasLayer-0"));
        drawRectangle(r.app, 80); // an area to look in: the row has its toggle too
        QTRY_VERIFY(taskBar(r.app));
        r.app.window->resize(1400, 800); // the header's titles, not its one Menu button
        click(r.app, "canvasHeaderMenuTitle-Select");
        click(r.app, "menuItem-canvas-view.select-words");
        QTRY_VERIFY(find(r.app.window, "canvasTaskPrompt") && find(r.app.window, "canvasTaskPrompt")->hasActiveFocus());
        typeInto(r.app.window, "mug");
        QTest::keyClick(r.app.window, Qt::Key_Return);
        QTRY_COMPARE(r.jobs().size(), 1);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", leftHalf()}}); });
        QQuickItem *selection = find(r.app.window, "canvasArea")->findChild<QQuickItem *>("canvasViewSelection");
        QVERIFY(selection);
        QTRY_COMPARE(qobject_cast<MaskLayer *>(selection)->valueAt(170, 160), 255); // the left half of the area drawn (160 to 240), which the result stays in
        QCOMPARE(r.actions->error(), QString());
        r.app.window->resize(960, 708); // the picture is too narrow for the bar: it docks across the area
        QTRY_VERIFY(taskBar(r.app)->property("docked").toBool());
        QQuickItem *box = find(r.app.window, "canvasTaskBox");
        for (const int width : {500, 400, 380, 330, 250}) {
            taskBar(r.app)->setProperty("roomWidth", width);
            QTRY_COMPARE(box->width(), width - 8 * taskBar(r.app)->property("u").toReal());
            for (const char *name : {"canvasTaskAction", "canvasTaskPrompt", "canvasTaskGenerate", "canvasTaskMore", "canvasTaskSelectMode-replace", "canvasTaskSelectMode-intersect", "canvasTaskSelectInArea"}) {
                QQuickItem *item = nullptr;
                QTRY_VERIFY2((item = find(r.app.window, name)), name);
                QTRY_VERIFY2(item->mapToItem(box, QPointF(0, 0)).x() >= 0 && item->mapToItem(box, QPointF(item->width(), 0)).x() <= box->width(),
                             qPrintable(QStringLiteral("%1 at %2: to %3 of %4").arg(name).arg(width).arg(item->mapToItem(box, QPointF(item->width(), 0)).x()).arg(box->width())));
            }
            QTRY_VERIFY(find(r.app.window, "canvasTaskPrompt")->width() >= 80); // room for words
        }
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // The same bar in a Canvas area (#217): it works in either host.
    void theBarWorksInACanvasArea() {
        Rig r;
        QVERIFY(r.app.open());
        QVERIFY(r.app.commands.trigger("area.split-row"));
        QTRY_VERIFY(find(r.app.window, "canvasArea"));
        QTRY_VERIFY(find(r.app.window, "canvasLayer-0"));
        drawRectangle(r.app, 80);
        QTRY_VERIFY(taskBar(r.app));
        chooseAction(r.app, indexOf(r, "test-fill"));
        typePrompt(r.app, "a boat");
        QTest::keyClick(r.app.window, Qt::Key_Return);
        QTRY_COMPARE(r.jobs().size(), 1);
        r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", png(64, 64)}}); });
        QTRY_VERIFY(!r.actions->busy());
        QTRY_VERIFY(find(r.app.window, "canvasLayer-1"));
        QCOMPARE(r.actions->error(), QString());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Advanced > Edit workflow (design 7): the chosen action's graph opens as a tab and the Graph's area takes over.
    void editWorkflowShowsTheGraphInAnArea() {
        Rig r;
        QVERIFY(r.app.open());
        QVERIFY(r.app.commands.trigger("area.split-row"));
        QTRY_VERIFY(find(r.app.window, "canvasArea"));
        QTRY_VERIFY(find(r.app.window, "canvasLayer-0"));
        QVERIFY(r.app.workspace.active() != r.app.workspace.graphArea()); // the new area is the Canvas's
        drawRectangle(r.app, 80);
        QTRY_VERIFY(taskBar(r.app));
        chooseAction(r.app, indexOf(r, "test-fill"));
        click(r.app, "canvasTaskAdvancedButton");
        QTRY_VERIFY(r.app.window->findChild<QObject *>("canvasTaskAdvanced")->property("opened").toBool());
        click(r.app, "canvasTaskEdit"); // Edit workflow
        QTRY_COMPARE(r.app.workflows.tabs().at(r.app.workflows.current()).toMap().value("title").toString(), QStringLiteral("Test fill")); // replaces the blank tab
        QCOMPARE(r.app.workspace.active(), r.app.workspace.graphArea());
        QCOMPARE(r.actions->error(), QString());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // The Advanced popover (slice 4): the action's other inputs through the Graph's widgets, a choice's words, Count, Reset.
    void theAdvancedPopoverEditsWhatGenerateUses() {
        Rig r;
        QVERIFY(r.app.open());
        openDialog(r.app);
        drawRectangle(r.app, 80);
        QTRY_VERIFY(taskBar(r.app));
        chooseAction(r.app, indexOf(r, "test-advanced"));
        click(r.app, "canvasTaskAdvancedButton");
        QObject *popover = nullptr;
        QTRY_VERIFY((popover = r.app.window->findChild<QObject *>("canvasTaskAdvanced")) && popover->property("opened").toBool());
        QTRY_VERIFY(find(r.app.window, "canvasTaskAdvancedWidget-strength"));
        QVERIFY(find(r.app.window, "canvasTaskAdvancedWidget-steps"));
        QVERIFY(!find(r.app.window, "canvasTaskAdvancedWidget-style")); // a choice of words has buttons instead
        QVERIFY(find(r.app.window, "canvasTaskAdvancedChoice-style-Light"));
        // The strength's widget shows the action's own default, 0.9.
        QQuickItem *strength = find(r.app.window, "canvasTaskAdvancedWidget-strength");
        QTRY_COMPARE(strength->property("number").toDouble(), 0.9);
        click(r.app, "canvasTaskAdvancedChoice-style-Restyle");
        QTRY_COMPARE(r.actions->choiceOf("test-advanced", "style"), QStringLiteral("Restyle"));
        QTRY_VERIFY(find(r.app.window, "canvasTaskAdvancedReset"));
        click(r.app, "canvasTaskCount-3");
        QTRY_COMPARE(r.actions->variations("test-advanced"), 3);
        // Generate runs the first of three with the word's number.
        typePrompt(r.app, "a boat");
        click(r.app, "canvasTaskGenerate");
        QTRY_COMPARE(r.jobs().size(), 1);
        QCOMPARE(r.actions->runTotal(), 3);
        QTRY_VERIFY(textOf(r.app.window, "canvasTaskStatus").startsWith("Generating 1 of 3"));
        QJsonObject params;
        r.onFake([&](FakeProvider &f) { params = f.submitted(f.jobs().at(0)).params; });
        QCOMPARE(params.value("guidance").toDouble(), 9.0);
        r.actions->cancel();
        QTRY_VERIFY(!r.actions->busy());
        QVERIFY(!popover->property("opened").toBool()); // a press on the bar's own fields closed it
        click(r.app, "canvasTaskAdvancedButton");
        QTRY_VERIFY(popover->property("opened").toBool());
        click(r.app, "canvasTaskAdvancedReset");
        QTRY_VERIFY(!r.actions->hasAdvancedChanges("test-advanced"));
        QCOMPARE(r.actions->variations("test-advanced"), 3); // Count stays
        QTest::keyClick(r.app.window, Qt::Key_Escape); // closes it
        QTRY_VERIFY(!popover->property("opened").toBool());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // A switch of the block (spec 4.9) is the words On and Off in the popover: Off remembers it, says what goes on in the stage's place, and dims the
    // other rows of its section (not hidden); On puts them back.
    void aSwitchIsOnAndOffInTheAdvancedPopoverAndDimsItsSection() {
        Rig r;
        const QByteArray json = QByteArray(kTestAdvanced).replace(R"("format": 1)", R"("format": 3)").replace("Test advanced", "Test switch")
            .replace(R"("min": 0.1, "max": 1, "section": "Advanced")", R"("min": 0.1, "max": 1, "section": "Model")")
            .replace(R"({"role": "seed", "targets": ["gen.seed"]},)",
                     R"({"role": "seed", "targets": ["gen.seed"]},
                        {"name": "model_pass", "label": "Redraw with the model", "section": "Model", "bypass": ["gen"], "off": "the selection is put back as it was"},)");
        r.addTemplate("lib-switch", json);
        QVERIFY(r.app.open());
        openDialog(r.app);
        drawRectangle(r.app, 80);
        QTRY_VERIFY(taskBar(r.app));
        chooseAction(r.app, indexOf(r, "lib-switch"));
        click(r.app, "canvasTaskAdvancedButton");
        QTRY_VERIFY(r.app.window->findChild<QObject *>("canvasTaskAdvanced")->property("opened").toBool());
        QTRY_VERIFY(find(r.app.window, "canvasTaskAdvancedChoice-model_pass-on"));
        QQuickItem *strength = find(r.app.window, "canvasTaskAdvancedRow-strength");
        QVERIFY(strength);
        QCOMPARE(strength->opacity(), 1.0);
        QVERIFY(!find(r.app.window, "canvasTaskAdvancedOff-model_pass")); // on: nothing is said
        click(r.app, "canvasTaskAdvancedChoice-model_pass-off");
        QTRY_VERIFY(!r.actions->switchOf("lib-switch", "model_pass"));
        QTRY_COMPARE(strength->opacity(), 0.45);
        QVERIFY(find(r.app.window, "canvasTaskAdvancedWidget-strength")); // dimmed, not hidden
        QQuickItem *said = nullptr;
        QTRY_VERIFY((said = find(r.app.window, "canvasTaskAdvancedOff-model_pass")) != nullptr);
        QCOMPARE(said->property("text").toString(), QStringLiteral("Off: the selection is put back as it was."));
        click(r.app, "canvasTaskAdvancedChoice-model_pass-on");
        QTRY_VERIFY(r.actions->switchOf("lib-switch", "model_pass"));
        QTRY_COMPARE(strength->opacity(), 1.0);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Right to left the whole popover is the left to right one mirrored: a row's label at the start and its value or words at the end, a slider's
    // fill growing from the start edge with the drag measured from it, Count's label and buttons in the other order, and the popover hung from
    // the button's other edge. Left to right nothing moves.
    void theAdvancedPopoverMirrorsRightToLeft_data() {
        QTest::addColumn<bool>("mirrored");
        QTest::newRow("left to right") << false;
        QTest::newRow("right to left") << true;
    }
    void theAdvancedPopoverMirrorsRightToLeft() {
        QFETCH(bool, mirrored);
        Rig r;
        QVERIFY(r.app.open());
        const auto restore = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
        if (mirrored)
            QGuiApplication::setLayoutDirection(Qt::RightToLeft); // after open: the window's translator sets it from the language
        openDialog(r.app);
        drawRectangle(r.app, 80);
        QTRY_VERIFY(taskBar(r.app));
        chooseAction(r.app, indexOf(r, "test-advanced"));
        r.actions->setVariations("test-advanced", 1);
        click(r.app, "canvasTaskAdvancedButton");
        QObject *popover = nullptr;
        QTRY_VERIFY((popover = r.app.window->findChild<QObject *>("canvasTaskAdvanced")) && popover->property("opened").toBool());
        QQuickItem *widget = nullptr;
        QTRY_VERIFY((widget = find(r.app.window, "canvasTaskAdvancedWidget-strength")));
        const auto box = [](QQuickItem *item) { return QRectF(item->mapToScene(QPointF(0, 0)), QSizeF(item->width(), item->height())); };
        // Which edge is the start: a thing is "before" another when it is nearer the start edge.
        const auto before = [&](qreal a, qreal b) { return mirrored ? a > b : a < b; };
        QQuickItem *label = find(r.app.window, "canvasTaskAdvancedLabel-strength");
        QQuickItem *value = widget->findChild<QQuickItem *>("widgetValue");
        QQuickItem *words = find(r.app.window, "canvasTaskAdvancedChoice-style-Restyle");
        QQuickItem *count = find(r.app.window, "canvasTaskCountLabel");
        QVERIFY(label && value && words && count && find(r.app.window, "canvasTaskAdvancedLabel-style"));
        const auto x = [&](const char *name) { return box(find(r.app.window, name)).center().x(); };
        // A slider row: the label at the start, the value at the end. A choice's row: its label, then its words in the order written.
        // Count: its label, then 1 2 3 4 from the start. Read again until the popover has laid out as it opens.
        QTRY_VERIFY(before(box(label).center().x(), box(value).center().x())
                    && before(x("canvasTaskAdvancedLabel-style"), x("canvasTaskAdvancedChoice-style-Light"))
                    && before(x("canvasTaskAdvancedChoice-style-Light"), x("canvasTaskAdvancedChoice-style-Default"))
                    && before(x("canvasTaskAdvancedChoice-style-Default"), box(words).center().x())
                    && before(box(count).center().x(), x("canvasTaskCount-1")) && before(x("canvasTaskCount-1"), x("canvasTaskCount-4")));
        // The labels hug the start edge of their boxes (an implicit alignment follows the text, which may be English in a mirrored popup).
        for (const char *name : {"canvasTaskAdvancedLabel-strength", "canvasTaskAdvancedLabel-style", "canvasTaskCountLabel"})
            QCOMPARE(find(r.app.window, name)->property("effectiveHorizontalAlignment").toInt(), mirrored ? int(Qt::AlignRight) : int(Qt::AlignLeft));
        // Hung from the Advanced button by its end edge: the right left to right, the left right to left.
        const QRectF popup(popover->property("x").toReal(), 0, popover->property("width").toReal(), 0), // in the overlay: the window's coordinates
                     button = box(find(r.app.window, "canvasTaskAdvancedButton"));
        if (mirrored)
            QVERIFY2(qAbs(popup.left() - button.left()) < 1 || popup.left() <= 4, qPrintable(QStringLiteral("%1 %2").arg(popup.left()).arg(button.left())));
        else
            QVERIFY2(qAbs(popup.right() - button.right()) < 1 || popup.right() >= r.app.window->width() - 4,
                     qPrintable(QStringLiteral("%1 %2").arg(popup.right()).arg(button.right())));
        // The fill grows from the start edge, and a drag towards the end raises the value, whichever way that is on the screen.
        QQuickItem *fill = widget->findChild<QQuickItem *>("widgetSliderFill");
        QVERIFY(fill);
        const QRectF well = box(widget);
        QTRY_VERIFY(box(fill).width() > 1);
        if (mirrored)
            QCOMPARE(box(fill).right(), well.right());
        else
            QCOMPARE(box(fill).left(), well.left());
        const auto at = [&](qreal fromStart) { // a point at that share of the well, from its start edge
            return QPoint(int(mirrored ? well.right() - fromStart * well.width() : well.left() + fromStart * well.width()), int(well.center().y()));
        };
        const auto dragTo = [&](qreal fromStart) {
            QTest::mouseMove(r.app.window, at(0.5));
            QTest::mousePress(r.app.window, Qt::LeftButton, {}, at(0.5));
            for (int i = 1; i <= 6; ++i)
                QTest::mouseMove(r.app.window, at(0.5 + (fromStart - 0.5) * i / 6));
            QTest::mouseRelease(r.app.window, Qt::LeftButton, {}, at(fromStart));
            return widget->property("number").toDouble();
        };
        const qreal low = dragTo(0.15);
        const qreal high = dragTo(0.9);
        QVERIFY2(low < high, qPrintable(QStringLiteral("%1 then %2").arg(low).arg(high))); // 0.1 to 1: the end of the well is the top of the range
        QVERIFY(high > 0.8);
        if (const QByteArray shots = qgetenv("FUGUE_SHOT_DIR"); !shots.isEmpty()) { // FUGUE_SHOT_DIR=<folder>: the popover, then with the pointer over Steps (its chevrons)
            const QString tag = mirrored ? QStringLiteral("rtl") : QStringLiteral("ltr");
            QTest::mouseMove(r.app.window, QPoint(1, 1));
            QTest::qWait(400);
            QVERIFY(test_support::grab(r.app.window).save(QStringLiteral("%1/advanced-popover-%2.png").arg(QString::fromLocal8Bit(shots), tag)));
            QQuickItem *steps = find(r.app.window, "canvasTaskAdvancedWidget-steps");
            QVERIFY(steps);
            QTest::mouseMove(r.app.window, centerOf(steps));
            QTest::qWait(400);
            QVERIFY(test_support::grab(r.app.window).save(QStringLiteral("%1/advanced-popover-steps-%2.png").arg(QString::fromLocal8Bit(shots), tag)));
        }
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // In the dialog, which hides the Graph, Edit workflow closes it.
    void editWorkflowClosesTheDialog() {
        Rig r;
        QVERIFY(r.app.open());
        openDialog(r.app);
        drawRectangle(r.app, 80);
        QTRY_VERIFY(taskBar(r.app));
        chooseAction(r.app, indexOf(r, "test-fill"));
        click(r.app, "canvasTaskAdvancedButton");
        QTRY_VERIFY(r.app.window->findChild<QObject *>("canvasTaskAdvanced")->property("opened").toBool());
        click(r.app, "canvasTaskEdit");
        QTRY_COMPARE(r.app.workflows.tabs().at(r.app.workflows.current()).toMap().value("title").toString(), QStringLiteral("Test fill"));
        QTRY_VERIFY(!dialog(r.app)->property("opened").toBool());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Pictures: FUGUE_SHOT_DIR=<dir> test_canvas_actions_window savesThePicturesOfTheBar (nothing without the variable),
    // dark and light: the bar under a rectangle, generating, the missing models, and a narrow area.
    void savesThePicturesOfTheBar_data() {
        QTest::addColumn<QString>("theme");
        QTest::addColumn<QString>("name");
        QTest::newRow("dark") << "tokyo-night" << "dark";
        QTest::newRow("light") << "catppuccin-latte" << "light";
    }
    void savesThePicturesOfTheBar() {
        const QByteArray dir = qgetenv("FUGUE_SHOT_DIR");
        if (dir.isEmpty())
            QSKIP("FUGUE_SHOT_DIR is not set");
        QFETCH(QString, theme);
        QFETCH(QString, name);
        const auto save = [&](App &app, const QString &what) {
            QTest::qWait(400);
            QVERIFY(test_support::grab(app.window).save(QStringLiteral("%1/canvas-taskbar-%2-%3.png").arg(QString::fromLocal8Bit(dir), name, what)));
        };
        for (const char *what : {"use-my-file", "use-my-file-partly"}) {
            const auto gone = qScopeGuard([] { QDir(dataDir() + "/models").removeRecursively(); });
            writeModel(dataDir() + "/models/diffusion_models/flux-2-klein-4b-Q8_0.safetensors");
            if (what == QByteArray("use-my-file"))
                writeModel(dataDir() + "/models/text_encoders/qwen_3_4b.safetensors", 2);
            Rig r(R"({"fugue": 1, "graph": {"nodes": {}}})", Look{theme, 8});
            r.addTemplate("generative-fill", kModelFill);
            QVERIFY(r.app.open());
            openDialog(r.app);
            drawRectangle(r.app, 140);
            QTRY_VERIFY(taskBar(r.app));
            typePrompt(r.app, "a red umbrella");
            save(r.app, what);
        }
        {
            Rig r(R"({"fugue": 1, "graph": {"nodes": {}}})", Look{theme, 8});
            QVERIFY(r.app.open());
            openDialog(r.app);
            drawRectangle(r.app, 140);
            QTRY_VERIFY(taskBar(r.app));
            typePrompt(r.app, "a red umbrella");
            save(r.app, "missing");
            chooseAction(r.app, indexOf(r, "test-fill"));
            save(r.app, "ready");
            QTest::keyClick(r.app.window, Qt::Key_Return);
            QTRY_COMPARE(r.jobs().size(), 1);
            r.onFake([&](FakeProvider &f) { f.progress(f.jobs().at(0), 0.45, "sampling"); });
            QTRY_COMPARE(textOf(r.app.window, "canvasTaskStatus"), QStringLiteral("Generating… 45%"));
            save(r.app, "generating");
            r.onFake([&](FakeProvider &f) { f.fail(f.jobs().at(0), makeError("out_of_memory", "CUDA out of memory.")); });
            QTRY_VERIFY(!r.actions->busy());
            save(r.app, "error");
            chooseAction(r.app, indexOf(r, "test-advanced"));
            r.actions->setVariations("test-advanced", 2);
            click(r.app, "canvasTaskAdvancedButton");
            QTRY_VERIFY(find(r.app.window, "canvasTaskAdvancedWidget-strength"));
            {
                QObject *p = r.app.window->findChild<QObject *>("canvasTaskAdvanced");
                QTRY_VERIFY(p->property("y").toReal() + p->property("height").toReal() <= r.app.window->height()); // kept in the window
            }
            save(r.app, "advanced");
        }
        {
            Rig r(R"({"fugue": 1, "graph": {"nodes": {}}})", Look{theme, 8});
            QVERIFY(r.app.open());
            QVERIFY(r.app.commands.trigger("area.split-row"));
            QTRY_VERIFY(find(r.app.window, "canvasArea"));
            QTRY_VERIFY(find(r.app.window, "canvasLayer-0"));
            drawRectangle(r.app, 80);
            QTRY_VERIFY(taskBar(r.app));
            save(r.app, "area");
        }
    }

    // ---- Object select (#238 slice 4) ----
    // What the model answers: red in the columns from `from` to `to` of the 512 x 384 canvas (the object), black elsewhere.
    static QByteArray redColumns(int from, int to) {
        QImage image(512, 384, QImage::Format_RGB32);
        image.fill(Qt::black);
        for (int y = 0; y < 384; ++y)
            for (int x = from; x < to; ++x)
                image.setPixel(x, y, qRgb(255, 0, 0));
        QByteArray bytes;
        QBuffer buffer(&bytes);
        buffer.open(QIODevice::WriteOnly);
        image.save(&buffer, "PNG");
        return bytes;
    }
    void answer(Rig &r, int job, int from, int to) { r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(job), {{"image.png", redColumns(from, to)}}); }); }
    QString textOfJob(Rig &r, int job, const char *param) {
        QString text;
        r.onFake([&](FakeProvider &f) { text = f.submitted(f.jobs().at(job)).params.value(param).toString(); });
        return text;
    }
    // Where the middle of canvas pixel (x, y) is in the window now, whatever the zoom and the pan are.
    QPoint pixelAt(App &app, int x, int y) {
        QQuickItem *picture = find(app.window, "canvasViewViewer");
        const qreal k = picture->property("imageScale").toReal();
        return picture->mapToScene(QPointF(picture->property("imageX").toReal() + (x + 0.5) * k, picture->property("imageY").toReal() + (y + 0.5) * k)).toPoint();
    }
    void dragFrom(App &app, QPoint from, QPoint to, Qt::KeyboardModifiers modifiers = {}) {
        QTest::mouseMove(app.window, from);
        QTest::mousePress(app.window, Qt::LeftButton, modifiers, from);
        for (int i = 1; i <= 8; ++i)
            QTest::mouseMove(app.window, from + (to - from) * i / 8);
        QTest::mouseRelease(app.window, Qt::LeftButton, modifiers, to);
    }

    // The Canvas view in the window with Object select picked by W, over a canvas the pointer is over, and the picture zoomed in and panned, so a
    // pixel is not the pointer's own coordinate.
    void pickObjectSelectAndZoom(Rig &r) {
        r.addTemplate("select-object", selectObjectByModel());
        QVERIFY(r.app.open());
        openDialog(r.app);
        QQuickItem *picture = find(r.app.window, "canvasViewViewer");
        QVERIFY(picture);
        QTest::mouseMove(r.app.window, centerOf(picture)); // over the view: its keys are live, and over a canvas W is this tool's
        QTRY_COMPARE(r.app.commands.ownerOf("W"), QStringLiteral("canvas-view.tool-object"));
        QTRY_VERIFY((QTest::keyClick(r.app.window, Qt::Key_W), view(r.app)->property("tool").toString() == QStringLiteral("object")));
        QObject *model = r.app.window->findChild<QObject *>("canvasViewObjectSelect");
        QVERIFY(model);
        QVERIFY(model->property("armed").toBool());
        const QVariantMap zoomed{{"zoom", 2.5}, {"centerX", 0.7}, {"centerY", 0.4}};
        QMetaObject::invokeMethod(picture, "setView", Q_ARG(QVariant, zoomed));
        QTRY_VERIFY(picture->property("imageScale").toReal() > 1.5);
    }
    int jobsOf(Rig &r) { return r.jobs().size(); }

    // W picks Object select. A real click at a zoom and a pan is the canvas pixel under the pointer, its run is asked for that pixel and its result is
    // the selection, with one marker.
    void aClickAtAZoomAndPanSelectsTheObjectUnderThePointer() {
        Rig r;
        pickObjectSelectAndZoom(r);
        QQuickItem *picture = find(r.app.window, "canvasViewViewer");
        const QPoint where = pixelAt(r.app, 370, 160);
        QVERIFY2(QRectF(0, 0, picture->width(), picture->height()).contains(picture->mapFromScene(where)), "the pixel is in view");
        QTest::mouseMove(r.app.window, where);
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, where);
        QTRY_COMPARE(jobsOf(r), 1);
        QCOMPARE(textOfJob(r, 0, "prompt"), QStringLiteral("370 160"));
        QCOMPARE(textOfJob(r, 0, "negative_prompt"), QString());
        answer(r, 0, 0, 256);
        QTRY_COMPARE(selectionOf(r.app)->valueAt(20, 20), 255);
        QCOMPARE(selectionOf(r.app)->valueAt(400, 200), 0);
        QCOMPARE(head(), m_head); // no revision
        QObject *model = r.app.window->findChild<QObject *>("canvasViewObjectSelect");
        QTRY_COMPARE(model->property("markers").toList().size(), 1);
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // A drag is a box in canvas pixels, not a click, and Shift on it asks Add: the result before stays.
    void aDragIsABoxAndShiftAsksAdd() {
        Rig r;
        pickObjectSelectAndZoom(r);
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, pixelAt(r.app, 370, 160));
        QTRY_COMPARE(jobsOf(r), 1);
        answer(r, 0, 0, 256);
        QTRY_COMPARE(selectionOf(r.app)->valueAt(20, 20), 255);
        dragFrom(r.app, pixelAt(r.app, 330, 130), pixelAt(r.app, 420, 190), Qt::ShiftModifier);
        QTRY_COMPARE(jobsOf(r), 2);
        QCOMPARE(textOfJob(r, 1, "negative_prompt"), QStringLiteral("330 130 421 191"));
        QCOMPARE(textOfJob(r, 1, "prompt"), QString());
        answer(r, 1, 256, 512);
        QTRY_COMPARE(selectionOf(r.app)->valueAt(400, 200), 255);
        QCOMPARE(selectionOf(r.app)->valueAt(20, 20), 255); // Add: the first result stays
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // A press that moves less than the drag distance is a click; Escape while a box is dragged drops it and asks for nothing; Free Transform's presses
    // are its own.
    void aShortPressIsAClickAndEscapeDropsABox() {
        Rig r;
        pickObjectSelectAndZoom(r);
        QPoint where = pixelAt(r.app, 340, 150);
        dragFrom(r.app, where, where + QPoint(2, 1));
        QTRY_COMPARE(jobsOf(r), 1);
        QCOMPARE(textOfJob(r, 0, "prompt"), QStringLiteral("340 150"));
        QCOMPARE(textOfJob(r, 0, "negative_prompt"), QString());
        QObject *pointer = r.app.window->findChild<QObject *>("canvasViewObjectSelectPointer");
        QVERIFY(pointer);
        where = pixelAt(r.app, 300, 120);
        QTest::mouseMove(r.app.window, where);
        QTest::mousePress(r.app.window, Qt::LeftButton, {}, where);
        QTest::mouseMove(r.app.window, where + QPoint(20, 15));
        QTest::mouseMove(r.app.window, where + QPoint(40, 30));
        QTRY_VERIFY(pointer->property("dragging").toBool());
        QTest::keyClick(r.app.window, Qt::Key_Escape);
        QVERIFY(!pointer->property("dragging").toBool());
        QTest::mouseRelease(r.app.window, Qt::LeftButton, {}, where + QPoint(40, 30));
        // The release asks at once when it asks: the click that runs is all there is, not cancelled and with nothing behind it.
        QObject *model = r.app.window->findChild<QObject *>("canvasViewObjectSelect");
        const QVariantList markers = model->property("markers").toList();
        QCOMPARE(markers.size(), 1);
        QCOMPARE(markers.first().toMap().value("x").toInt(), 340);
        QVERIFY(r.actions->busy());
        answer(r, 0, 0, 256);
        QTRY_COMPARE(selectionOf(r.app)->valueAt(20, 20), 255);
        QTRY_VERIFY(!r.actions->busy());
        // While Free Transform has the pointer a press beside its box asks for nothing either.
        QVERIFY(QMetaObject::invokeMethod(view(r.app), "startFreeTransform"));
        QTRY_VERIFY(view(r.app)->property("freeTransform").toBool());
        QMetaObject::invokeMethod(view(r.app), "nudgeLayer", Q_ARG(QVariant, 400), Q_ARG(QVariant, 0)); // the box is beside the press
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, where);
        QVERIFY(!r.actions->busy());
        QVERIFY(!model->property("active").toBool());
        QVERIFY2(r.app.warnings.isEmpty(), qPrintable(r.app.warnings.join('\n')));
    }

    // Pictures of Object select (#238 slice 4), as the others: the tool with its modes, the markers waiting and landed, a subtract, the box while it
    // is dragged and landed, and a click held for what is missing. Dark, light and right to left.
    void savesThePicturesOfObjectSelect_data() {
        QTest::addColumn<QString>("theme");
        QTest::addColumn<bool>("mirrored");
        QTest::newRow("dark") << "tokyo-night" << false;
        QTest::newRow("light") << "catppuccin-latte" << false;
        QTest::newRow("rtl") << "tokyo-night" << true;
    }
    void savesThePicturesOfObjectSelect() {
        const QByteArray dir = qgetenv("FUGUE_SHOT_DIR");
        if (dir.isEmpty())
            QSKIP("FUGUE_SHOT_DIR is not set");
        QFETCH(QString, theme);
        QFETCH(bool, mirrored);
        const QString name = QTest::currentDataTag();
        const auto restore = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
        Rig r(R"({"fugue": 1, "graph": {"nodes": {}}})", Look{theme, 8});
        r.addTemplate("select-object", selectObjectByModel());
        QVERIFY(r.app.open());
        if (mirrored)
            QGuiApplication::setLayoutDirection(Qt::RightToLeft);
        openDialog(r.app);
        const auto save = [&](const QString &what) {
            QTest::qWait(400);
            QVERIFY(test_support::grab(r.app.window).save(QStringLiteral("%1/object-%2-%3.png").arg(QString::fromLocal8Bit(dir), name, what)));
        };
        QQuickItem *picture = find(r.app.window, "canvasViewViewer");
        QVERIFY(picture);
        QTest::mouseMove(r.app.window, centerOf(picture));
        QTRY_COMPARE(r.app.commands.ownerOf("W"), QStringLiteral("canvas-view.tool-object"));
        QTRY_VERIFY((QTest::keyClick(r.app.window, Qt::Key_W), view(r.app)->property("tool").toString() == QStringLiteral("object")));
        save("tool");
        QTest::mouseClick(r.app.window, Qt::LeftButton, {}, pixelAt(r.app, 150, 120));
        QTRY_COMPARE(r.jobs().size(), 1);
        save("waiting");
        answer(r, 0, 100, 220);
        QTRY_COMPARE(selectionOf(r.app)->valueAt(150, 120), 255);
        save("landed");
        QTest::mouseClick(r.app.window, Qt::LeftButton, Qt::ShiftModifier, pixelAt(r.app, 330, 200));
        QTRY_COMPARE(r.jobs().size(), 2);
        answer(r, 1, 300, 400);
        QTRY_COMPARE(selectionOf(r.app)->valueAt(330, 200), 255);
        QTest::mouseClick(r.app.window, Qt::LeftButton, Qt::AltModifier, pixelAt(r.app, 160, 130)); // not the pixel of the first click: that run is cached
        QTRY_COMPARE(r.jobs().size(), 3);
        answer(r, 2, 130, 170);
        QTRY_COMPARE(selectionOf(r.app)->valueAt(150, 120), 0);
        save("added-and-subtracted");
        const QPoint from = pixelAt(r.app, 40, 230), to = pixelAt(r.app, 260, 340);
        QTest::mouseMove(r.app.window, from);
        QTest::mousePress(r.app.window, Qt::LeftButton, {}, from);
        for (int i = 1; i <= 8; ++i)
            QTest::mouseMove(r.app.window, from + (to - from) * i / 8);
        save("dragging");
        QTest::mouseRelease(r.app.window, Qt::LeftButton, {}, to);
        QTRY_COMPARE(r.jobs().size(), 4);
        answer(r, 3, 40, 260);
        QTRY_COMPARE(selectionOf(r.app)->valueAt(100, 300), 255);
        save("box");
        r.addTemplate("select-object", selectObjectByModel(true));
        QTest::mouseClick(r.app.window, Qt::LeftButton, Qt::ShiftModifier, pixelAt(r.app, 440, 60));
        QTRY_VERIFY(r.app.window->findChild<QObject *>("canvasViewObjectSelect")->property("held").toBool());
        QTRY_VERIFY(taskBar(r.app));
        save("held");
    }

    // Pictures of selecting (#238), as above: the menu's Select group, the words and the modes, the run, the ants, a refusal, a narrow area.
    void savesThePicturesOfSelecting_data() {
        QTest::addColumn<QString>("theme");
        QTest::addColumn<bool>("mirrored");
        QTest::newRow("dark") << "tokyo-night" << false;
        QTest::newRow("light") << "catppuccin-latte" << false;
        QTest::newRow("rtl") << "tokyo-night" << true;
    }
    void savesThePicturesOfSelecting() {
        const QByteArray dir = qgetenv("FUGUE_SHOT_DIR");
        if (dir.isEmpty())
            QSKIP("FUGUE_SHOT_DIR is not set");
        QFETCH(QString, theme);
        QFETCH(bool, mirrored);
        const QString name = QTest::currentDataTag();
        const auto save = [&](App &app, const QString &what) {
            QTest::qWait(400);
            QVERIFY(test_support::grab(app.window).save(QStringLiteral("%1/canvas-select-%2-%3.png").arg(QString::fromLocal8Bit(dir), name, what)));
        };
        const auto restore = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
        for (const bool area : {false, true}) {
            Rig r(R"({"fugue": 1, "graph": {"nodes": {}}})", Look{theme, 8});
            r.addTemplate("select-subject", selectByModel("Select subject", false));
            r.addTemplate("select-words", selectByModel("Select by words", true, "optional"));
            QVERIFY(r.app.open());
            if (mirrored)
                QGuiApplication::setLayoutDirection(Qt::RightToLeft);
            if (area) {
                QVERIFY(r.app.commands.trigger("area.split-row"));
                QTRY_VERIFY(find(r.app.window, "canvasArea"));
                QTRY_VERIFY(find(r.app.window, "canvasLayer-0"));
                drawRectangle(r.app, 80);
                QTRY_VERIFY(taskBar(r.app));
                taskBar(r.app)->setProperty("chosen", "select-words");
                save(r.app, "area");
                for (const int width : {330, 250}) {
                    taskBar(r.app)->setProperty("roomWidth", width);
                    save(r.app, QStringLiteral("area-%1").arg(width));
                    if (find(r.app.window, "canvasTaskSelectInArea")) {
                        click(r.app, "canvasTaskSelectInArea");
                        save(r.app, QStringLiteral("area-%1-off").arg(width));
                        click(r.app, "canvasTaskSelectInArea");
                    }
                }
                continue;
            }
            openDialog(r.app);
            click(r.app, "canvasMenuTitle-Select");
            save(r.app, "menu");
            click(r.app, "menuItem-canvas-view.select-words");
            QTRY_VERIFY(find(r.app.window, "canvasTaskSelectRow"));
            save(r.app, "words");
            // An area to look in (the pictures also run against a build without the toggle, to compare: a toggle that is not there is skipped).
            drawRectangle(r.app);
            QTest::qWait(200);
            save(r.app, "words-area");
            if (find(r.app.window, "canvasTaskSelectInArea")) {
                click(r.app, "canvasTaskSelectInArea");
                save(r.app, "words-area-off");
                click(r.app, "canvasTaskSelectInArea");
            }
            click(r.app, "canvasTaskAction");
            save(r.app, "actions");
            QTest::keyClick(r.app.window, Qt::Key_Escape);
            QTRY_VERIFY(!r.app.window->findChild<QObject *>("canvasTaskActionMenu"));
            typePrompt(r.app, "the left half");
            QTest::keyClick(r.app.window, Qt::Key_Return);
            QTRY_COMPARE(r.jobs().size(), 1);
            r.onFake([&](FakeProvider &f) { f.progress(f.jobs().at(0), 0.45, "sampling"); });
            QTRY_COMPARE(textOf(r.app.window, "canvasTaskStatus"), QStringLiteral("Selecting… 45%"));
            save(r.app, "running");
            r.onFake([&](FakeProvider &f) { f.finish(f.jobs().at(0), {{"image.png", leftHalf()}}); });
            QTRY_VERIFY(!selectionOf(r.app)->isEmpty());
            save(r.app, "ants");
            QMetaObject::invokeMethod(view(r.app), "selectionSays",
                                      Q_ARG(QVariant, "You changed the selection since, so yours was kept. Run it again to replace it."), Q_ARG(QVariant, true));
            save(r.app, "refused");
        }
    }
};

FUGUE_TEST_MAIN(TestCanvasActionsWindow, QGuiApplication)
#include "test_canvas_actions_window.moc"
