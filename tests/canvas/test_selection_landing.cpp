// Where a select action's result goes in the Canvas view (#238, canvas/selection_landing.h): every row of the landing table, at the model level
// (no window): the view's model, a MaskLayer and CanvasActions, whose signals the test sends, and one run through the real RunService.

#include <QTemporaryDir>
#include <QtTest>

#include <memory>

#include "canvas/canvas_view_model.h"
#include "canvas/mask_layer.h"
#include "canvas/selection_landing.h"
#include "canvas_actions_rig.h"
#include "engine/canvas_store.h"

using namespace actions_test;

namespace {
constexpr int kSide = 128;
}

class TestSelectionLanding : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    QString m_canvas, m_head;
    std::unique_ptr<Rig> m_rig;

    // A Canvas view's parts, and what its landing said and did.
    struct View {
        CanvasViewModel data;
        MaskLayer selection;
        SelectionLanding landing;
        QStringList said, refused;
        int landed = 0, changed = 0;

        View(CanvasActions *actions, const QString &canvas) {
            data.setCanvasId(canvas);
            selection.setImageSize(data.pictureSize());
            landing.setActions(actions);
            landing.setView(&data);
            landing.setSelection(&selection);
            QObject::connect(&landing, &SelectionLanding::said, &landing, [this](const QString &words, bool no) { (no ? refused : said) << words; });
            QObject::connect(&landing, &SelectionLanding::landed, &landing, [this](bool did) { ++landed; changed += did; });
        }
        bool quiet() const { return said.isEmpty() && refused.isEmpty() && landed == 0; }
        int at(int x) const { return selection.paint().at(x, kSide / 2); }
    };

    canvas::CanvasStore store() const { return canvas::CanvasStore::forSession(); }
    // A stored selection of the columns from `from` to `to`.
    QString columns(int from, int to, int width = kSide, int height = kSide) {
        MaskPaint paint(width, height);
        paint.fillRect(from, 0, to - from, height);
        return store().storeSelection(paint).value();
    }
    void paintColumns(View &v, int from, int to) { v.selection.fillRect(from, 0, to - from, kSide, false); }
    // The run ended ok and made this selection; what is queued is done.
    void made(const QString &hash, const QString &run = QStringLiteral("run"), const QString &canvas = {}) {
        emit m_rig->actions->selectionMade(run, canvas.isEmpty() ? m_canvas : canvas, hash);
        emit m_rig->actions->finished(run, QStringLiteral("ok"));
        QCoreApplication::processEvents();
    }
    // The canvas's head moves to one more layer (the same size).
    QString addLayer() {
        PaintDocument d = store().load(m_canvas, head()).value();
        d.loadLayer(LayerKind::Paint, "More", true, 1, solid(kSide, kSide, {10, 200, 10, 255}));
        const QString id = store().addRevision(m_canvas, d, head(), "test").value().id;
        (void)store().accept(m_canvas, id);
        return id;
    }
    QString head() const { return store().info(m_canvas)->head; }

private slots:
    void initTestCase() {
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
        m_rig = std::make_unique<Rig>();
    }
    void cleanupTestCase() { m_rig.reset(); }

    void init() {
        QDir(m_dir.filePath("home")).removeRecursively();
        PaintDocument d(kSide, kSide);
        d.loadLayer(LayerKind::Paint, "Base", true, 1, solid(kSide, kSide, {255, 60, 20, 255}));
        const auto canvas = store().create("Landing", d, "new");
        QVERIFY(canvas);
        m_canvas = canvas->id;
        m_head = canvas->head;
    }

    // The whole way through the real run: the action's selection lands, not in the run's event, and Ctrl+Z gives back the one before.
    void aRunsSelectionLandsAsOneStepThatUndoes() {
        m_rig->addTemplate("select-red", kSelectAction);
        QVERIFY(m_rig->row("select-red").value("makesSelection").toBool());
        View v(m_rig->actions.get(), m_canvas);
        paintColumns(v, 0, 20);
        int during = -1; // what was landed when the event was over
        const auto seen = connect(m_rig->actions.get(), &CanvasActions::finished, this, [&] { during = v.landed; });
        const QVariantMap started = m_rig->actions->generate({{"action", "select-red"}, {"canvas", m_canvas}, {"revision", head()}});
        QVERIFY2(started.value("ok").toBool(), qPrintable(started.value("reason").toString()));
        QVERIFY(m_rig->actions->selecting());
        v.landing.expect(started.value("run").toString(), "replace");
        QTRY_COMPARE(v.landed, 1);
        disconnect(seen);
        QCOMPARE(during, 0);
        QVERIFY(!m_rig->actions->selecting());
        QCOMPARE(v.at(100), 255); // all of it is red
        QCOMPARE(head(), m_head); // no revision
        v.selection.undo();
        QCOMPARE(v.at(100), 0);
        QCOMPARE(v.at(10), 255);
        QVERIFY2(v.said.isEmpty() && v.refused.isEmpty(), qPrintable((v.said + v.refused).join('\n')));
    }

    // The four modes, with the selection as it is when the result comes, also when it was changed since (Replace then refuses).
    void theModeSaysHowItGoesIn_data() {
        QTest::addColumn<QString>("mode");
        QTest::addColumn<bool>("edited");
        QTest::addColumn<QList<int>>("values"); // at x = 10 (only the old), 30 (both), 50 (only the new)
        QTest::newRow("replace") << "replace" << false << QList<int>{0, 255, 255};
        QTest::newRow("add") << "add" << false << QList<int>{255, 255, 255};
        QTest::newRow("subtract") << "subtract" << false << QList<int>{255, 0, 0};
        QTest::newRow("intersect") << "intersect" << false << QList<int>{0, 255, 0};
        QTest::newRow("replace, edited") << "replace" << true << QList<int>{255, 255, 0};
        QTest::newRow("add, edited") << "add" << true << QList<int>{255, 255, 255};
        QTest::newRow("subtract, edited") << "subtract" << true << QList<int>{255, 0, 0};
        QTest::newRow("intersect, edited") << "intersect" << true << QList<int>{0, 255, 0};
    }
    void theModeSaysHowItGoesIn() {
        QFETCH(QString, mode);
        QFETCH(bool, edited);
        QFETCH(QList<int>, values);
        View v(m_rig->actions.get(), m_canvas);
        if (!edited)
            paintColumns(v, 0, 40);
        v.landing.expect("run", mode);
        if (edited)
            paintColumns(v, 0, 40);
        made(columns(20, 60));
        QCOMPARE((QList<int>{v.at(10), v.at(30), v.at(50)}), values);
        const bool refuses = edited && mode == "replace";
        QCOMPARE(v.landed, refuses ? 0 : 1);
        QCOMPARE(v.refused.size(), refuses ? 1 : 0);
        if (refuses)
            return;
        v.selection.undo(); // one step
        QCOMPARE((QList<int>{v.at(10), v.at(30), v.at(50)}), (QList<int>{255, 255, 0}));
    }

    // `pending` is true from expect() until the request lands, is refused, is forgotten or ends with nothing: Object select (#238) starts its next
    // click only when it is false, because expect() forgets the request before it, and a run's `finished` comes before the queued landing.
    void aRequestIsPendingUntilItLandsOrEnds() {
        View v(m_rig->actions.get(), m_canvas);
        QSignalSpy spy(&v.landing, &SelectionLanding::pendingChanged);
        QVERIFY(!v.landing.pending());
        v.landing.expect("run", "replace");
        QVERIFY(v.landing.pending());
        QCOMPARE(spy.size(), 1);
        // The run's events: finished is over and the result is not in yet.
        emit m_rig->actions->selectionMade("run", m_canvas, columns(20, 60));
        emit m_rig->actions->finished("run", "ok");
        QVERIFY(v.landing.pending());
        QCOMPARE(v.landed, 0);
        QCoreApplication::processEvents();
        QVERIFY(!v.landing.pending());
        QCOMPARE(v.landed, 1);
        // Forgotten, ended with nothing, refused: not pending either.
        v.landing.expect("run", "replace");
        v.landing.forget();
        QVERIFY(!v.landing.pending());
        v.landing.expect("run", "replace");
        emit m_rig->actions->finished("run", "failed");
        QVERIFY(!v.landing.pending());
        v.landing.expect("run", "subtract"); // nothing is selected to subtract from, after the Deselect
        v.selection.clear();
        made(columns(20, 60));
        QCOMPARE(v.refused.size(), 1);
        QVERIFY(!v.landing.pending());
        // Another run's result is not ours: it stays open.
        v.landing.expect("run", "replace");
        emit m_rig->actions->selectionMade("other", m_canvas, columns(20, 60));
        emit m_rig->actions->finished("other", "ok");
        QCoreApplication::processEvents();
        QVERIFY(v.landing.pending());
    }

    // A selection that is a rectangle is what the step goes back to, and what the other modes work on.
    void aRectangleIsTheSelectionBefore() {
        View v(m_rig->actions.get(), m_canvas);
        v.selection.setRectangle(QRectF(0, 0, 40, kSide));
        QSignalSpy returned(&v.selection, &MaskLayer::rectangleReturned), taken(&v.selection, &MaskLayer::rectangleTaken);
        v.landing.expect("run", "subtract");
        made(columns(20, 60));
        QCOMPARE((QList<int>{v.at(10), v.at(30), v.at(50)}), (QList<int>{255, 0, 0}));
        v.selection.setRectangle({}); // the view's: it is in the painted selection now
        v.selection.undo();
        QVERIFY(v.selection.isEmpty()); // one step, and the rectangle itself comes back
        QCOMPARE(returned.size(), 1);
        QCOMPARE(returned.first().at(0).toRectF(), QRectF(0, 0, 40, kSide));
        QVERIFY(!v.selection.canUndo());
        v.selection.redo();
        QCOMPARE(taken.size(), 1);
        QCOMPARE(v.at(10), 255);
        // Nothing left of a rectangle is a step too.
        v.selection.reset();
        v.selection.setRectangle(QRectF(30, 0, 10, kSide));
        v.landing.expect("run", "subtract");
        made(columns(20, 60));
        QVERIFY(v.selection.isEmpty());
        v.selection.undo();
        QCOMPARE(returned.last().at(0).toRectF(), QRectF(30, 0, 10, kSide));
        // The very rectangle is no step: it stays what it is.
        v.selection.reset();
        const int changed = v.changed;
        v.landing.expect("run", "replace");
        made(columns(30, 40));
        QCOMPARE(v.changed, changed);
        QVERIFY(v.selection.isEmpty() && !v.selection.canUndo());
        // A rectangle drawn since is an edit: Replace refuses.
        v.said.clear();
        v.selection.reset();
        v.landing.expect("run", "replace");
        v.selection.setRectangle(QRectF(50, 0, 10, kSide));
        made(columns(20, 60));
        QCOMPARE(v.refused.size(), 1);
        QVERIFY(v.selection.isEmpty());
    }

    void subtractAndIntersectNeedASelectionAndMayLeaveNone() {
        View v(m_rig->actions.get(), m_canvas);
        for (const QString mode : {"subtract", "intersect"}) {
            v.landing.expect("run", mode);
            made(columns(20, 60));
        }
        QCOMPARE(v.refused.size(), 2);
        QCOMPARE(v.landed, 0);
        paintColumns(v, 30, 40);
        v.landing.expect("run", "subtract");
        made(columns(20, 60));
        QVERIFY(v.selection.isEmpty());
        QCOMPARE(v.said.size(), 1); // and it says that Undo brings it back
        v.selection.undo();
        QCOMPARE(v.at(35), 255);
        // What is selected already is no step.
        v.landing.expect("run", "replace");
        made(columns(30, 40));
        QCOMPARE(v.changed, 1);
        QVERIFY(v.selection.canRedo());
    }

    void aNewerVersionOfTheSameSizeLandsWithANotice() {
        View v(m_rig->actions.get(), m_canvas);
        v.landing.expect("run", "replace");
        const QString newer = addLayer(); // the view has not read it yet
        made(columns(20, 60));
        QCOMPARE(v.data.revisionB(), newer); // it goes along first
        QCOMPARE(v.landed, 1);
        QCOMPARE(v.said.size(), 1);
        QCOMPARE(v.at(30), 255);
    }

    void anotherSizeAnOlderVersionAndCompareAreRefusedInWords() {
        View v(m_rig->actions.get(), m_canvas);
        v.landing.expect("run", "replace");
        v.landing.setComparing(true);
        made(columns(20, 60));
        QCOMPARE(v.refused.size(), 1);
        QVERIFY(v.refused.last().contains("Compare"));
        v.landing.setComparing(false);

        v.landing.expect("run", "replace");
        addLayer();
        v.data.refresh();
        v.data.show(m_head);
        made(columns(20, 60));
        QCOMPARE(v.refused.size(), 2);
        QVERIFY(v.refused.last().contains("older version"));
        v.data.show(v.data.head());

        v.landing.expect("run", "replace");
        QVERIFY(store().resize(m_canvas, head(), mask::IRect{0, 0, kSide + 16, kSide}, edgefill::Mode::Edge, 0, "test"));
        made(columns(20, 60));
        QCOMPARE(v.refused.size(), 3);
        QVERIFY(v.refused.last().contains("changed size"));
        // A selection that is gone, or of another size.
        v.selection.setImageSize(v.data.pictureSize());
        v.landing.expect("run", "replace");
        made("sha256:" + QString(64, 'a'));
        v.landing.expect("run", "replace");
        made(columns(2, 6, 32, 32));
        QCOMPARE(v.refused.size(), 5);
        QCOMPARE(v.landed, 0);
        QVERIFY(v.selection.isEmpty());
    }

    void anotherCanvasAViewThatIsGoneAndAClosedOneLandNothingAndSayNothing() {
        PaintDocument d(kSide, kSide);
        d.addLayer(LayerKind::Paint, "Base");
        const QString other = store().create("Other", d, "new")->id;
        const QString hash = columns(20, 60);
        View v(m_rig->actions.get(), m_canvas);
        v.landing.expect("run", "replace");
        v.data.setCanvasId(other);
        made(hash);
        QVERIFY(v.quiet());
        v.data.setCanvasId(m_canvas); // and not later either
        QCoreApplication::processEvents();
        QVERIFY(v.quiet());
        // Closed (the dialog), or another view's run.
        v.landing.expect("run", "replace");
        v.landing.forget();
        made(hash);
        made(hash, "not asked for");
        v.landing.expect("run", "replace");
        made(hash, "run", other);
        QVERIFY(v.quiet());
        // Deleted.
        v.landing.expect("run", "replace");
        QVERIFY(store().remove(m_canvas));
        made(hash);
        QVERIFY(v.quiet());
        // The view goes between the run's end and the queued call.
        auto gone = std::make_unique<View>(m_rig->actions.get(), other);
        gone->landing.expect("run", "replace");
        emit m_rig->actions->selectionMade("run", other, hash);
        gone.reset();
        QCoreApplication::processEvents();
    }

    // A stroke, a drag or a text edit is never come into; the result waits for its end, however long, and everything is looked at again then.
    void aStrokeOrADragIsWaitedForAndTheResultIsKept() {
        View v(m_rig->actions.get(), m_canvas);
        v.landing.expect("run", "add");
        v.selection.beginStroke(false, 20, 1, 100, 64);
        made(columns(20, 60));
        QVERIFY(v.landing.waiting());
        QCOMPARE(v.landed, 0);
        v.selection.strokeTo(110, 64);
        v.selection.endStroke();
        QTRY_COMPARE(v.landed, 1);
        QCOMPARE(v.at(30), 255);
        QCOMPARE(v.at(105), 255); // the stroke is there too
        QVERIFY(!v.landing.waiting());
        v.selection.undo(); // the landing alone
        QCOMPARE(v.at(30), 0);
        QCOMPARE(v.at(105), 255);
        // The view's own (a drag, a text edit): what changed during it counts.
        v.landing.expect("run", "replace");
        v.landing.setBusy(true);
        made(columns(20, 60));
        QCOMPARE(v.landed, 1);
        paintColumns(v, 0, 5);
        v.landing.setBusy(false);
        QTRY_COMPARE(v.refused.size(), 1);
        QVERIFY(v.refused.last().contains("yours was kept"));
        // It moved to another canvas during it: nothing.
        v.landing.expect("run", "add");
        v.landing.setBusy(true);
        made(columns(20, 60));
        v.data.setCanvasId({});
        v.landing.setBusy(false);
        QCoreApplication::processEvents();
        QCOMPARE(v.landed, 1);
        QCOMPARE(v.refused.size(), 1);
        QVERIFY(!v.landing.waiting());
    }

    void theLaterRequestWinsAndAFailedOrCancelledRunLandsNothing() {
        View v(m_rig->actions.get(), m_canvas);
        // The first one's result waits for a drag when the second is asked for.
        v.landing.expect("first", "replace");
        v.landing.setBusy(true);
        made(columns(0, 10), "first");
        v.landing.expect("second", "replace");
        v.landing.setBusy(false);
        QCoreApplication::processEvents();
        QVERIFY(v.quiet());
        made(columns(0, 10), "first");
        QVERIFY(v.quiet());
        made(columns(20, 60), "second");
        QCOMPARE(v.landed, 1);
        QCOMPARE((QList<int>{v.at(5), v.at(30)}), (QList<int>{0, 255}));
        for (const QString status : {"cancelled", "failed", "ok"}) { // ok with no selection: it was not the shown canvas's
            v.landing.expect("third", "replace");
            emit m_rig->actions->finished("third", status);
            made(columns(0, 10), "third");
        }
        QCOMPARE(v.landed, 1);
        QCOMPARE(v.at(30), 255);
        QVERIFY(v.refused.isEmpty());
    }

    // Another canvas looked at and this one again: the view empties the selection, which is nobody's edit, whatever was selected. What the
    // person makes after that is.
    void lookingAtAnotherCanvasAndBackIsNoEdit_data() {
        QTest::addColumn<QString>("before");
        QTest::addColumn<QString>("after");
        QTest::addColumn<bool>("lands");
        QTest::newRow("nothing") << "" << "" << true;
        QTest::newRow("painted") << "paint" << "" << true;
        QTest::newRow("a rectangle") << "rectangle" << "" << true;
        QTest::newRow("a Region's rectangle, back too") << "rectangle" << "same rectangle" << true;
        QTest::newRow("painted after") << "paint" << "paint" << false;
        QTest::newRow("a rectangle after") << "" << "rectangle" << false;
    }
    void lookingAtAnotherCanvasAndBackIsNoEdit() {
        QFETCH(QString, before);
        QFETCH(QString, after);
        QFETCH(bool, lands);
        View v(m_rig->actions.get(), m_canvas);
        connect(&v.data, &CanvasViewModel::canvasChanged, &v.selection, [&] { // as the view does
            v.selection.setRectangle({});
            v.selection.reset();
        });
        const auto select = [&](const QString &how, int from) {
            if (how == "paint")
                paintColumns(v, from, from + 10);
            else if (!how.isEmpty())
                v.selection.setRectangle(QRectF(how == "same rectangle" ? 0 : from, 0, 10, kSide));
        };
        select(before, 0);
        v.landing.expect("run", "replace");
        v.data.setCanvasId({});
        v.data.setCanvasId(m_canvas);
        select(after, 70);
        made(columns(20, 60));
        QCOMPARE(v.landed, lands ? 1 : 0);
        QCOMPARE(v.refused.size(), lands ? 0 : 1);
    }

    // What the shown selection came from (#238 slice 2): a result made in an area, remembered after a landing (a changed one or not, its own
    // edit no exception) until the selection is changed by anything else.
    static QVariantMap area(int x = 10, int y = 10, int width = 60, int height = 60) {
        return {{"x", x}, {"y", y}, {"width", width}, {"height", height}};
    }
    void aResultIsRememberedWithItsAreaUntilTheSelectionIsChanged_data() {
        QTest::addColumn<QString>("change");
        QTest::addColumn<bool>("unchanged"); // the result was what was selected already: nothing was done
        QTest::newRow("nothing happens") << "" << false;
        QTest::newRow("nothing happens, an unchanged result") << "" << true;
        QTest::newRow("a stroke") << "stroke" << false;
        QTest::newRow("a stroke, an unchanged result") << "stroke" << true;
        QTest::newRow("a new rectangle") << "rectangle" << false;
        QTest::newRow("a rectangle that is not the selection") << "under" << false; // a followed Region node moved with the Graph
        QTest::newRow("a deselect") << "deselect" << false;
        QTest::newRow("an undo") << "undo" << false;
        QTest::newRow("another canvas") << "canvas" << false;
        QTest::newRow("another size") << "size" << false;
    }
    void aResultIsRememberedWithItsAreaUntilTheSelectionIsChanged() {
        QFETCH(QString, change);
        QFETCH(bool, unchanged);
        View v(m_rig->actions.get(), m_canvas);
        QVERIFY(!v.landing.resultShown());
        QVERIFY(v.landing.resultArea().isEmpty());
        QSignalSpy told(&v.landing, &SelectionLanding::resultChanged);
        if (unchanged)
            paintColumns(v, 20, 60);
        v.landing.expect("run", "replace", QVariantMap{{"x", 10}, {"y", 10}, {"width", 60}, {"height", 60}, {"selection", "sha256:a"}, {"other", 1}});
        QVERIFY(!v.landing.resultShown()); // asked for, not here yet
        made(columns(20, 60));
        QCOMPARE(v.changed, unchanged ? 0 : 1);
        QVERIFY(v.landing.resultShown());
        QCOMPARE(v.landing.resultArea(), (QVariantMap{{"x", 10}, {"y", 10}, {"width", 60}, {"height", 60}, {"selection", "sha256:a"}}));
        QCOMPARE(told.size(), 1);
        const bool kept = change.isEmpty() || change == "under";
        if (change == "stroke") {
            paintColumns(v, 80, 90);
        } else if (change == "under") {
            v.selection.setRectangle(QRectF(70, 0, 10, kSide));
        } else if (change == "rectangle") {
            v.selection.clear(); // as the view does: a rectangle drawn replaces a painted selection
            v.selection.setRectangle(QRectF(70, 0, 10, kSide));
        } else if (change == "deselect") {
            v.selection.clear();
        } else if (change == "undo") {
            v.selection.undo();
        } else if (change == "canvas") {
            v.data.setCanvasId({});
        } else if (change == "size") {
            v.selection.setImageSize(QSize(kSide + 16, kSide));
        }
        QCOMPARE(v.landing.resultShown(), kept);
        QCOMPARE(v.landing.resultArea().isEmpty(), !kept);
        QCOMPARE(told.size(), kept ? 1 : 2);
        QVERIFY(v.refused.isEmpty());
    }

    // The view answers a landing at once (a rectangle gives way to the painted selection, Ctrl+Z takes it back): no one's edit either.
    void whatTheViewDoesAboutALandingDoesNotForgetIt() {
        View v(m_rig->actions.get(), m_canvas);
        v.selection.setRectangle(QRectF(10, 10, 60, 60));
        connect(&v.landing, &SelectionLanding::landed, &v.selection, [&] { v.selection.setRectangle({}); });
        v.landing.expect("run", "replace", area());
        made(columns(20, 60));
        QCOMPARE(v.landed, 1);
        QVERIFY(v.selection.rectangle().isEmpty()); // the view did it
        QVERIFY(v.landing.resultShown());
        QCOMPARE(v.landing.resultArea(), area());
        v.selection.clear(); // the person's next rectangle is an edit
        v.selection.setRectangle(QRectF(10, 10, 60, 60));
        QVERIFY(!v.landing.resultShown());
    }

    void theWholePictureAndAnAreaAreBothRememberedAndTheLastLandingWins() {
        View v(m_rig->actions.get(), m_canvas);
        v.landing.expect("run", "replace"); // no area: the whole picture
        made(columns(20, 60));
        QVERIFY(v.landing.resultShown());
        QVERIFY(v.landing.resultArea().isEmpty());
        v.landing.expect("run", "replace", area());
        made(columns(30, 50));
        QCOMPARE(v.landing.resultArea(), area());
        v.landing.expect("run", "add", area(0, 0, 0, 20)); // a rectangle with no width is no area
        made(columns(60, 70));
        QVERIFY(v.landing.resultShown() && v.landing.resultArea().isEmpty());
        v.landing.expect("run", "add", area(5, 6, 7, 8));
        made(columns(60, 70)); // what is selected already: nothing is done, and what is shown stays what it was
        QVERIFY(v.landing.resultShown() && v.landing.resultArea().isEmpty());
    }

    // One's own selection that a join did not change is still one's own, and nothing selected is no result.
    void anUnchangedJoinOrNothingLeftIsNoResult() {
        View v(m_rig->actions.get(), m_canvas);
        v.selection.setRectangle(QRectF(10, 0, 20, kSide));
        v.landing.expect("run", "subtract");
        made(columns(60, 70)); // elsewhere
        QCOMPARE(v.landed, 1);
        QVERIFY(!v.landing.resultShown());
        v.landing.expect("run", "replace", area());
        made(columns(20, 60));
        QVERIFY(v.landing.resultShown());
        v.landing.expect("run", "subtract", area());
        made(columns(20, 60));
        QVERIFY(v.selection.isEmpty());
        QVERIFY(!v.landing.resultShown());
    }

    // A run that is refused, cancelled or failed has made no selection: the one shown, and where it was made, stay. The next landing says where
    // it was made, which the bar carried forward.
    void aRefusedCancelledOrFailedRunLeavesWhatWasRemembered() {
        View v(m_rig->actions.get(), m_canvas);
        v.landing.expect("first", "replace", area());
        made(columns(20, 60), "first");
        QCOMPARE(v.landing.resultArea(), area());
        for (const QString status : {"cancelled", "failed"}) {
            v.landing.expect("second", "replace", area(0, 0, 5, 5));
            emit m_rig->actions->finished("second", status);
            QCoreApplication::processEvents();
            QCOMPARE(v.landing.resultArea(), area());
        }
        v.landing.expect("third", "replace", area(0, 0, 5, 5));
        v.landing.setComparing(true);
        made(columns(30, 50), "third");
        QCOMPARE(v.refused.size(), 1);
        QCOMPARE(v.landing.resultArea(), area());
        v.landing.setComparing(false);
        v.landing.expect("fourth", "replace", v.landing.resultArea()); // as the bar does: trying other words in the same area
        made(columns(30, 50), "fourth");
        QCOMPARE(v.landing.resultArea(), area());
        QCOMPARE(v.landed, 2);
    }

    // A selection taken away by the person is an edit, though nothing is left of it.
    void aDeselectSinceIsAnEdit() {
        View v(m_rig->actions.get(), m_canvas);
        paintColumns(v, 0, 10);
        v.landing.expect("run", "replace");
        v.selection.clear();
        made(columns(20, 60));
        QCOMPARE(v.refused.size(), 1);
    }
};

QTEST_MAIN(TestSelectionLanding)
#include "test_selection_landing.moc"
