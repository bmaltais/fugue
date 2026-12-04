// Object select (#238 slice 4, canvas/object_select.h) at the model level, no window: the view's model, a selection, SelectionLanding and the real
// run through CanvasActions with the fake provider, whose jobs the test holds and answers. The action is a stand-in made of the real Canvas Region,
// Points in Region and Canvas Select, with the fake in the place of Segment: what Points in Region gave is the job's prompt (the click's include)
// and negative prompt (the drag's box), and the red of the picture the test answers is the object.

#include <QImage>
#include <QTemporaryDir>
#include <QtTest>

#include <memory>

#include "canvas/canvas_view_model.h"
#include "canvas/mask_layer.h"
#include "canvas/object_select.h"
#include "canvas/selection_landing.h"
#include "canvas_actions_rig.h"
#include "engine/canvas_store.h"

using namespace actions_test;

namespace {
constexpr int kSide = 128;

// What the stand-in model answers: red in these columns of the canvas, black elsewhere. Nothing red is "nothing found there".
QByteArray redColumns(int from, int to) {
    QImage image(kSide, kSide, QImage::Format_RGB32);
    image.fill(Qt::black);
    for (int y = 0; y < kSide; ++y)
        for (int x = from; x < to; ++x)
            image.setPixelColor(x, y, Qt::red);
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "PNG");
    return bytes;
}
} // namespace

class TestObjectSelect : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    QString m_canvas, m_head;
    std::unique_ptr<Rig> m_rig;

    // A Canvas view's parts and what Object select said.
    struct View {
        CanvasViewModel data;
        MaskLayer selection;
        SelectionLanding landing;
        ObjectSelect os;
        QStringList refused;

        View(CanvasActions *actions, const QString &canvas) {
            data.setCanvasId(canvas);
            selection.setImageSize(data.pictureSize());
            landing.setActions(actions);
            landing.setView(&data);
            landing.setSelection(&selection);
            os.setActions(actions);
            os.setView(&data);
            os.setSelection(&selection);
            os.setLanding(&landing);
            os.setArmed(true);
            QObject::connect(&os, &ObjectSelect::said, &os, [this](const QString &words, bool no) { if (no) refused << words; });
        }
        int at(int x) const { return selection.paint().at(x, kSide / 2); }
        QString markers() const {
            QStringList list;
            for (const QVariant &value : os.markers()) {
                const QVariantMap m = value.toMap();
                list << (m.value("kind").toString() == "box" ? QStringLiteral("box %1,%2,%3,%4").arg(m.value("x1").toInt()).arg(m.value("y1").toInt()).arg(m.value("x2").toInt()).arg(m.value("y2").toInt())
                                                              : QStringLiteral("%1 %2,%3").arg(m.value("sign").toString()).arg(m.value("x").toInt()).arg(m.value("y").toInt()))
                        + (m.value("hollow").toBool() ? " hollow" : "");
            }
            return list.join("; ");
        }
    };

    canvas::CanvasStore store() const { return canvas::CanvasStore::forSession(); }
    QString head() const { return store().info(m_canvas)->head; }
    // The nth job answers with the object in these columns.
    void answer(int job, int from, int to) { m_rig->onFake([&](FakeProvider &f) { f.finish(f.jobs().at(job), {{"image.png", redColumns(from, to)}}); }); }
    QString promptOf(int job) {
        QString text;
        m_rig->onFake([&](FakeProvider &f) { text = f.submitted(f.jobs().at(job)).params.value("prompt").toString(); });
        return text;
    }
    QString boxOf(int job) {
        QString text;
        m_rig->onFake([&](FakeProvider &f) { text = f.submitted(f.jobs().at(job)).params.value("negative_prompt").toString(); });
        return text;
    }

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
    }

    void init() {
        QDir(m_dir.filePath("home")).removeRecursively();
        m_rig = std::make_unique<Rig>();
        m_rig->addTemplate("select-object", selectObjectByModel());
        PaintDocument d(kSide, kSide);
        d.loadLayer(LayerKind::Paint, "Base", true, 1, solid(kSide, kSide, {255, 60, 20, 255}));
        const auto canvas = store().create("Object", d, "new");
        QVERIFY(canvas);
        m_canvas = canvas->id;
        m_head = canvas->head;
    }
    void cleanup() { m_rig.reset(); }

    // A click asks for its pixel and a drag for its box, both in the Region's picture; the result is one undo step and its marker is filled.
    void aClickAndADragAskForTheirOwnAndLandAsOneStep() {
        QVERIFY(m_rig->row("select-object").value("needsPoints").toBool());
        View v(m_rig->actions.get(), m_canvas);
        v.os.click(30, 40, "replace");
        QCOMPARE(v.os.stateName(), QString("running"));
        QCOMPARE(v.markers(), QString("+ 30,40 hollow"));
        QTRY_COMPARE(m_rig->jobs().size(), 1);
        QCOMPARE(promptOf(0), QString("30 40"));
        QCOMPARE(boxOf(0), QString());
        answer(0, 20, 60);
        QTRY_COMPARE(v.at(30), 255);
        QTRY_COMPARE(v.os.stateName(), QString("idle"));
        QCOMPARE(v.at(10), 0);
        QCOMPARE(v.markers(), QString("+ 30,40"));
        QCOMPARE(head(), m_head); // no revision
        // A New that gives the same selection is what it is made of now.
        v.os.click(31, 41, "replace");
        QTRY_COMPARE(m_rig->jobs().size(), 2);
        answer(1, 20, 60);
        QTRY_COMPARE(v.markers(), QString("+ 31,41"));
        // The box of the drag, its two pixels in any order.
        v.os.drag(70, 90, 10, 20, "replace");
        QTRY_COMPARE(m_rig->jobs().size(), 3);
        QCOMPARE(boxOf(2), QString("10 20 71 91")); // the pixels pressed and released are in it
        QCOMPARE(promptOf(2), QString());
        answer(2, 80, 100);
        QTRY_COMPARE(v.at(90), 255);
        QCOMPARE(v.at(30), 0); // New replaced the selection
        QTRY_COMPARE(v.markers(), QString("box 10,20,71,91")); // the markers may land after the mask
        v.selection.undo(); // one step: the click's result is back
        QCOMPARE(v.at(30), 255);
        QTRY_COMPARE(v.markers(), QString()); // the result they made is not shown now
        QVERIFY(v.refused.isEmpty());
    }

    // The latest New wins: what waits is dropped and what runs lands nowhere, and nothing is cancelled for it (the run goes on to its end).
    void aNewClickWhileOneRunsLandsOnlyTheLast() {
        View v(m_rig->actions.get(), m_canvas);
        v.os.click(1, 1, "replace");
        QTRY_COMPARE(m_rig->jobs().size(), 1);
        v.os.click(2, 2, "replace");
        v.os.click(3, 3, "replace"); // takes the place of the one that waits
        QCOMPARE(v.markers(), QString("+ 3,3 hollow")); // the one that runs is no longer shown
        QCOMPARE(m_rig->jobs().size(), 1);
        QVERIFY(m_rig->actions->busy()); // not cancelled
        answer(0, 0, 20);
        QTRY_COMPARE(m_rig->jobs().size(), 2);
        QCOMPARE(promptOf(1), QString("3 3"));
        QCOMPARE(v.at(10), 0); // the first run's result landed nowhere
        answer(1, 40, 60);
        QTRY_COMPARE(v.at(50), 255);
        QCOMPARE(v.at(10), 0);
        QCOMPARE(m_rig->jobs().size(), 2);
        QVERIFY(v.refused.isEmpty());
    }

    // Add and Subtract queue in the order made, each lands as its own step, and the next one starts only when the one before is in the selection
    // (a start inside the run's own event would forget its landing). At most eight wait.
    void addsAndSubtractsQueueInOrderAndEachLands() {
        View v(m_rig->actions.get(), m_canvas);
        v.os.click(10, 10, "replace");
        v.os.click(50, 10, "add");
        v.os.click(25, 10, "subtract");
        QCOMPARE(v.markers(), QString("+ 10,10 hollow; + 50,10 hollow; − 25,10 hollow"));
        QTRY_COMPARE(m_rig->jobs().size(), 1);
        answer(0, 0, 40);
        QTRY_COMPARE(m_rig->jobs().size(), 2); // started after the first landed
        QCOMPARE(v.at(10), 255);
        QCOMPARE(promptOf(1), QString("50 10"));
        answer(1, 60, 100);
        QTRY_COMPARE(m_rig->jobs().size(), 3);
        QCOMPARE(v.at(70), 255);
        QCOMPARE(v.at(10), 255);
        answer(2, 30, 80);
        QTRY_COMPARE(v.at(70), 0);
        QTRY_COMPARE(v.os.stateName(), QString("idle"));
        QCOMPARE(v.at(10), 255);
        QCOMPARE(v.at(35), 0);
        QCOMPARE(v.at(90), 255);
        QCOMPARE(v.markers(), QString("+ 10,10; + 50,10; − 25,10"));
        v.selection.undo();
        v.selection.undo();
        QCOMPARE(v.at(70), 0); // one step each: the first is what is left
        QCOMPARE(v.at(10), 255);
        QVERIFY(v.refused.isEmpty());
    }

    // The markers are the clicks the selection shown is made of: an Intersect leaves only its own (what it cut away is not marked any more).
    void anIntersectLeavesOnlyItsOwnMarker() {
        View v(m_rig->actions.get(), m_canvas);
        v.os.click(10, 10, "replace");
        v.os.click(50, 10, "add");
        v.os.click(30, 10, "intersect");
        QTRY_COMPARE(m_rig->jobs().size(), 1);
        answer(0, 0, 40);
        QTRY_COMPARE(m_rig->jobs().size(), 2);
        answer(1, 60, 100);
        QTRY_COMPARE(m_rig->jobs().size(), 3);
        QCOMPARE(v.markers(), QString("+ 10,10; + 50,10; + 30,10 hollow"));
        answer(2, 30, 80); // what is in both the selection (0..40 and 60..100) and this (30..80)
        QTRY_COMPARE(v.at(10), 0);
        QTRY_COMPARE(v.markers(), QString("+ 30,10"));
        QCOMPARE(v.at(35), 255);
        QCOMPARE(v.at(65), 255);
        QCOMPARE(v.at(90), 0);
    }

    // A template added to the library while the view is open is found at the first click, as the bar's menus find it.
    void anActionAddedLaterIsFoundAtTheClick() {
        QDir(m_rig->templatesDir + "/select-object").removeRecursively();
        m_rig->actions->refresh();
        View v(m_rig->actions.get(), m_canvas);
        QVERIFY(m_rig->row("select-object").isEmpty());
        QDir().mkpath(m_rig->templatesDir + "/select-object");
        writeFile(m_rig->templatesDir + "/select-object/template.json", R"({"title": "x", "description": "d", "category": "x"})");
        writeFile(m_rig->templatesDir + "/select-object/workflow.fugue", selectObjectByModel());
        v.os.click(30, 40, "replace"); // no refresh by the test: the click does it
        QVERIFY2(v.refused.isEmpty(), qPrintable(v.refused.join('\n')));
        QCOMPARE(v.os.stateName(), QString("running"));
        QTRY_COMPARE(m_rig->jobs().size(), 1);
    }

    void atMostEightClicksWait() {
        View v(m_rig->actions.get(), m_canvas);
        v.os.click(5, 5, "replace");
        for (int i = 0; i < ObjectSelect::most; ++i)
            v.os.click(6 + i, 5, "add");
        QVERIFY(v.refused.isEmpty());
        v.os.click(20, 5, "add");
        QCOMPARE(v.refused, QStringList{"Wait for the clicks before."});
        v.os.click(21, 5, "replace"); // a New is not queued: it takes the place of them all
        QCOMPARE(v.refused.size(), 1);
        QCOMPARE(v.markers(), QString("+ 21,5 hollow"));
    }

    // Refused at once, in words, with no run: Subtract or Intersect with nothing selected (unless a click that selects is on its way), an older
    // version, Compare, a point outside the canvas, another run going.
    void whatCannotRunIsSaidAtOnce() {
        View v(m_rig->actions.get(), m_canvas);
        v.os.click(5, 5, "subtract");
        v.os.click(5, 5, "intersect");
        QCOMPARE(v.refused, (QStringList{"Nothing is selected to take it from.", "Nothing is selected to intersect it with."}));
        QCOMPARE(m_rig->jobs().size(), 0);
        QCOMPARE(v.os.stateName(), QString("idle"));
        v.refused.clear();
        v.landing.setComparing(true);
        v.os.click(5, 5, "replace");
        QCOMPARE(v.refused, QStringList{"Turn Compare off to select an object."});
        v.landing.setComparing(false);
        v.refused.clear();
        v.os.click(500, 5, "replace");
        QCOMPARE(v.refused.size(), 1);
        QVERIFY2(v.refused.first().contains("outside the canvas"), qPrintable(v.refused.first()));
        QCOMPARE(v.os.stateName(), QString("idle"));
        v.refused.clear();
        // A Subtract behind a New that is going is let in: there will be something to take it from.
        v.os.click(5, 5, "replace");
        v.os.click(6, 5, "subtract");
        QVERIFY(v.refused.isEmpty());
        // Another run (not this tool's) holds the one queue: a click is refused at once.
        v.os.escape();
        QTRY_VERIFY(!m_rig->actions->busy());
        const QVariantMap generating = m_rig->actions->generate({{"action", "test-fill"}, {"canvas", m_canvas}, {"revision", head()}, {"prompt", "x"}, {"rect", rect(0, 0, 16, 16)}});
        QVERIFY2(generating.value("ok").toBool(), qPrintable(generating.value("reason").toString()));
        v.os.click(5, 5, "replace");
        QCOMPARE(v.refused, QStringList{"Another run is going. Click again when it is done."});
        // An older version is shown.
        PaintDocument d = store().load(m_canvas, m_head).value();
        d.loadLayer(LayerKind::Paint, "More", true, 1, solid(kSide, kSide, {10, 200, 10, 255}));
        (void)store().accept(m_canvas, store().addRevision(m_canvas, d, m_head, "test").value().id);
        v.data.refresh();
        v.data.show(m_head);
        v.refused.clear();
        v.os.click(5, 5, "replace");
        QCOMPARE(v.refused, QStringList{"Select works on the latest version."});
    }

    // Escape drops what waits and what runs, cancels the run, and the selection stays as it was; a second Escape has nothing to drop.
    void escapeDropsEverythingAndTheSelectionStaysAsItWas() {
        View v(m_rig->actions.get(), m_canvas);
        v.selection.fillRect(0, 0, 10, kSide, false);
        v.os.click(5, 5, "add");
        v.os.click(6, 5, "add");
        QTRY_COMPARE(m_rig->jobs().size(), 1);
        QVERIFY(v.os.active());
        QVERIFY(v.os.escape());
        QCOMPARE(v.markers(), QString());
        QTRY_VERIFY(!m_rig->actions->busy());
        QCOMPARE(v.os.stateName(), QString("idle"));
        QVERIFY(!v.os.active());
        QVERIFY(!v.os.escape());
        QCOMPARE(m_rig->jobs().size(), 1); // the one that waited never started
        QCOMPARE(v.at(5), 255);
        QCOMPARE(v.at(50), 0);
        QVERIFY(v.refused.isEmpty());
    }

    // A click that cannot run (no model) is held, hollow, and the bar's Select runs it once the action can; a new click takes its place.
    void aHeldClickRunsWhenSelectIsPressedAndIsReplacedByANewOne() {
        m_rig->addTemplate("select-object", selectObjectByModel(true));
        View v(m_rig->actions.get(), m_canvas);
        QSignalSpy held(&v.os, &ObjectSelect::heldChanged);
        v.os.click(30, 40, "replace");
        QCOMPARE(v.os.stateName(), QString("held"));
        QVERIFY(v.os.held());
        QCOMPARE(held.size(), 1);
        QCOMPARE(m_rig->actions->errorCode(), QString("model_missing"));
        QCOMPARE(v.markers(), QString("+ 30,40 hollow"));
        QCOMPARE(m_rig->jobs().size(), 0);
        v.os.click(31, 41, "add"); // replaces the held one, and is held too
        QCOMPARE(v.markers(), QString("+ 31,41 hollow"));
        v.os.select(); // still missing: held again
        QCOMPARE(v.os.stateName(), QString("held"));
        m_rig->addTemplate("select-object", selectObjectByModel()); // the models arrived
        v.os.select();
        QCOMPARE(v.os.stateName(), QString("running"));
        QTRY_COMPARE(m_rig->jobs().size(), 1);
        QCOMPARE(promptOf(0), QString("31 41"));
        answer(0, 20, 60);
        QTRY_COMPARE(v.at(30), 255);
        QVERIFY(!v.os.held());
        // Escape ends a held click.
        m_rig->addTemplate("select-object", selectObjectByModel(true));
        v.os.click(5, 5, "replace");
        QVERIFY(v.os.held());
        QVERIFY(v.os.escape());
        QVERIFY(!v.os.held());
        QCOMPARE(v.at(30), 255); // the selection is as it was
    }

    // Another canvas, another revision or size, the tool put down: the clicks that wait and the markers go; a run that goes lands where the
    // landing says.
    void theObjectEndsWhenThePictureOrTheToolChanges() {
        View v(m_rig->actions.get(), m_canvas);
        v.os.click(10, 10, "replace");
        v.os.click(20, 10, "add");
        QTRY_COMPARE(m_rig->jobs().size(), 1);
        v.os.setArmed(false); // another tool
        QCOMPARE(v.markers(), QString());
        QVERIFY(v.os.active()); // the run still goes: Escape would drop it
        answer(0, 0, 20);
        QTRY_VERIFY(!m_rig->actions->busy());
        QTRY_COMPARE(v.at(10), 255); // what ran lands (the landing judges); what waited never started
        QCOMPARE(m_rig->jobs().size(), 1);
        QCOMPARE(v.markers(), QString());
        v.os.setArmed(true);
        v.os.click(30, 10, "add");
        QTRY_COMPARE(m_rig->jobs().size(), 2);
        answer(1, 40, 60);
        QTRY_COMPARE(v.at(50), 255);
        QCOMPARE(v.markers(), QString("+ 30,10"));
        // The picture moves on (a layer landed): the markers are of a picture that is not shown.
        PaintDocument d = store().load(m_canvas, head()).value();
        d.loadLayer(LayerKind::Paint, "More", true, 1, solid(kSide, kSide, {10, 200, 10, 255}));
        const QString id = store().addRevision(m_canvas, d, head(), "test").value().id;
        (void)store().accept(m_canvas, id);
        v.data.refresh();
        QTRY_COMPARE(v.markers(), QString());
        // Anything else that changes the selection ends the markers of what was done.
        v.os.click(30, 10, "replace");
        QTRY_COMPARE(m_rig->jobs().size(), 3);
        answer(2, 40, 60);
        QTRY_COMPARE(v.markers(), QString("+ 30,10"));
        v.selection.fillRect(100, 0, 10, kSide, false);
        QTRY_COMPARE(v.markers(), QString());
    }

    // The model found nothing there: the words are the bar's, the clicks behind it go and the tool is ready for the next one.
    void nothingFoundEndsTheClickAndTheOnesBehindIt() {
        View v(m_rig->actions.get(), m_canvas);
        v.os.click(10, 10, "replace");
        v.os.click(20, 10, "add");
        QTRY_COMPARE(m_rig->jobs().size(), 1);
        answer(0, 0, 0); // nothing red
        QTRY_COMPARE(v.os.stateName(), QString("idle"));
        QCOMPARE(m_rig->actions->error(), QString("Nothing found there. Click nearer the middle of the object."));
        QCOMPARE(m_rig->jobs().size(), 1);
        QCOMPARE(v.markers(), QString());
        QVERIFY(v.selection.isEmpty());
        v.os.click(30, 10, "replace"); // and the next click works
        QTRY_COMPARE(m_rig->jobs().size(), 2);
    }

    // A click made after Escape, or after the bar's Cancel, while the cancelled run is still ending (the pack ignores a cancel for seconds) runs when
    // it has ended: the run that was dropped says nothing about it.
    void aClickAfterACancelRunsWhenTheCancelledRunHasEnded_data() {
        QTest::addColumn<bool>("escape");
        QTest::newRow("Escape") << true;
        QTest::newRow("the bar's Cancel") << false; // also its cancelIfBusy
    }
    void aClickAfterACancelRunsWhenTheCancelledRunHasEnded() {
        QFETCH(bool, escape);
        View v(m_rig->actions.get(), m_canvas);
        v.os.click(1, 1, "replace");
        v.os.click(9, 9, "add"); // waits, and is dropped with the run
        QTRY_COMPARE(m_rig->jobs().size(), 1);
        if (escape)
            v.os.escape();
        else
            m_rig->actions->cancel();
        QCOMPARE(v.markers(), QString());
        QVERIFY(m_rig->actions->busy()); // it has not ended
        QVERIFY(!v.os.active()); // nothing for a second Escape
        v.os.click(2, 2, "replace");
        v.os.click(3, 3, "add");
        QCOMPARE(v.markers(), QString("+ 2,2 hollow; + 3,3 hollow"));
        QTRY_COMPARE(m_rig->jobs().size(), 2);
        QCOMPARE(promptOf(1), QString("2 2"));
        answer(1, 40, 60);
        QTRY_COMPARE(m_rig->jobs().size(), 3);
        QCOMPARE(v.at(50), 255);
        QVERIFY(v.refused.isEmpty());
    }

    // The person changed the selection: the clicks that wait were meant for the one before, so they go, in words. What runs is for the landing to judge.
    void anEditDropsTheClicksThatWait() {
        View v(m_rig->actions.get(), m_canvas);
        v.os.click(1, 1, "replace");
        QTRY_COMPARE(m_rig->jobs().size(), 1);
        v.os.click(2, 2, "replace"); // waits: the first one's result is not wanted
        v.selection.fillRect(100, 0, 10, kSide, false);
        QCOMPARE(v.markers(), QString());
        QCOMPARE(v.refused, QStringList{"The selection changed, so the waiting clicks were dropped."});
        answer(0, 0, 20);
        QTRY_COMPARE(v.os.stateName(), QString("idle"));
        QCOMPARE(m_rig->jobs().size(), 1);
        QCOMPARE(v.at(105), 255);
        QCOMPARE(v.at(10), 0);
    }
    // An undo is an edit too; the Add that runs lands on the selection as it is then.
    void anUndoWhileAnAddRunsDropsTheClicksBehindIt() {
        View v(m_rig->actions.get(), m_canvas);
        v.selection.fillRect(100, 0, 10, kSide, false);
        v.os.click(1, 1, "add");
        v.os.click(2, 2, "subtract");
        QTRY_COMPARE(m_rig->jobs().size(), 1);
        v.selection.undo();
        QCOMPARE(v.markers(), QString("+ 1,1 hollow"));
        answer(0, 0, 20);
        QTRY_COMPARE(v.at(10), 255);
        QTRY_COMPARE(v.os.stateName(), QString("idle"));
        QCOMPARE(v.at(105), 0);
        QCOMPARE(m_rig->jobs().size(), 1);
    }
    // A result that was refused (the landing said why) takes the clicks behind it along.
    void aRefusedLandingDropsTheClicksBehindIt() {
        View v(m_rig->actions.get(), m_canvas);
        v.os.click(1, 1, "replace");
        v.os.click(2, 2, "add");
        QTRY_COMPARE(m_rig->jobs().size(), 1);
        v.landing.setComparing(true);
        answer(0, 0, 20);
        QTRY_COMPARE(v.os.stateName(), QString("idle"));
        QCOMPARE(m_rig->jobs().size(), 1);
        QCOMPARE(v.markers(), QString());
        QVERIFY(v.refused.isEmpty()); // the landing's words are enough
    }

    // A New that is refused drops nothing: what ran and what waited go on.
    void aRefusedNewLeavesWhatRunsAndWaits() {
        View v(m_rig->actions.get(), m_canvas);
        v.os.click(1, 1, "replace");
        v.os.click(2, 2, "add");
        QTRY_COMPARE(m_rig->jobs().size(), 1);
        v.os.click(500, 5, "replace");
        QCOMPARE(v.refused.size(), 1);
        QCOMPARE(v.markers(), QString("+ 1,1 hollow; + 2,2 hollow"));
        answer(0, 0, 20);
        QTRY_COMPARE(v.at(10), 255);
        QTRY_COMPARE(m_rig->jobs().size(), 2);
    }

    // A drag's box has the pixels of both its ends, so a straight one has an area and the last column of the canvas is in; past the canvas it is cut.
    void aDragsBoxHasBothItsEnds() {
        View v(m_rig->actions.get(), m_canvas);
        v.os.drag(70, 90, 70, 20, "replace"); // straight up
        QCOMPARE(v.markers(), QString("box 70,20,71,91 hollow"));
        v.os.drag(100, 60, 127, 60, "replace"); // straight to the last column
        QCOMPARE(v.markers(), QString("box 100,60,128,61 hollow"));
        v.os.drag(5, 5, -30, 400, "replace");
        QCOMPARE(v.markers(), QString("box 0,5,6,128 hollow"));
        QVERIFY(v.refused.isEmpty());
    }

    // A New after the tool was put down and picked again: the run from before has no marker, and its result is not wanted either.
    void aNewAfterTheObjectEndedForgetsTheRunFromBefore() {
        View v(m_rig->actions.get(), m_canvas);
        v.os.click(1, 1, "replace");
        QTRY_COMPARE(m_rig->jobs().size(), 1);
        v.os.setArmed(false);
        v.os.setArmed(true);
        v.os.click(2, 2, "replace");
        answer(0, 0, 20);
        QTRY_COMPARE(m_rig->jobs().size(), 2);
        QCOMPARE(v.at(10), 0);
    }

    // The pack is installed and not allowed: it is known when the run compiles. The click is held, each one anew (the bar offers again).
    void anUntrustedPackAtRunTimeHoldsTheClick() {
        View v(m_rig->actions.get(), m_canvas);
        QSignalSpy holding(&v.os, &ObjectSelect::holding);
        for (int i = 0; i < 2; ++i) {
            v.os.click(30 + i, 40, "replace");
            v.os.click(5, 5, "add");
            emit m_rig->service->event(m_rig->actions->lastRun(), {{"event", "run.done"}, {"status", "failed"},
                {"errors", QJsonArray{makeError("pack_untrusted", "Node cut is from the pack p 1.0.0, which you have not allowed to run.").toJson()}}});
            QCOMPARE(v.os.stateName(), QString("held"));
            QCOMPARE(v.markers(), QString("+ %1,40 hollow").arg(30 + i));
            QCOMPARE(holding.size(), i + 1);
            QVERIFY(m_rig->actions->error().contains("not allowed to run"));
        }
    }

    // A run that is not this tool's holds the one queue, a Graph's or a Batch's too: a click is refused, not landed minutes later.
    void aRunOfTheGraphRefusesAClick() {
        View v(m_rig->actions.get(), m_canvas);
        emit m_rig->service->event("graph", {{"event", "run.queued"}});
        v.os.click(5, 5, "replace");
        QCOMPARE(v.refused, QStringList{"Another run is going. Click again when it is done."});
        emit m_rig->service->event("graph", {{"event", "run.done"}, {"status", "ok"}});
        v.os.click(5, 5, "replace");
        QCOMPARE(v.refused.size(), 1);
        QCOMPARE(v.os.stateName(), QString("running"));
        emit m_rig->service->event(m_rig->actions->lastRun(), {{"event", "run.queued"}});
        v.os.click(6, 5, "add"); // its own run is none of the others
        QCOMPARE(v.refused.size(), 1);
    }

    // Two views of one canvas: the click's run lands in the view that asked, and the other has no part in it.
    void twoViewsEachHaveTheirOwnClicks() {
        View a(m_rig->actions.get(), m_canvas), b(m_rig->actions.get(), m_canvas);
        a.os.click(1, 1, "replace");
        QCOMPARE(b.os.stateName(), QString("idle"));
        QVERIFY(!b.os.escape()); // not its run
        b.os.click(2, 2, "replace");
        QCOMPARE(b.refused, QStringList{"Another run is going. Click again when it is done."});
        QTRY_COMPARE(m_rig->jobs().size(), 1);
        answer(0, 0, 20);
        QTRY_COMPARE(a.at(10), 255);
        QTRY_COMPARE(a.os.stateName(), QString("idle"));
        QCOMPARE(b.at(10), 0);
        QCOMPARE(b.markers(), QString());
    }

    // `markersChanged` says a change of the markers, not of the run's state.
    void markersChangedIsSaidOnlyWhenTheyDo() {
        View v(m_rig->actions.get(), m_canvas);
        v.selection.fillRect(100, 0, 10, kSide, false);
        QSignalSpy spy(&v.os, &ObjectSelect::markersChanged);
        QString before;
        int changes = 0;
        connect(&v.os, &ObjectSelect::markersChanged, this, [&] { changes += v.markers() != std::exchange(before, v.markers()); });
        for (int i = 0; i < 2; ++i) {
            v.os.click(i, 1, "add");
            QTRY_COMPARE(m_rig->jobs().size(), i + 1);
            answer(i, i, i + 1);
            QTRY_COMPARE(v.os.stateName(), QString("idle"));
            QTRY_VERIFY(!v.markers().contains("hollow"));
        }
        QCOMPARE(spy.size(), changes);
        QCOMPARE(v.markers(), QString("+ 0,1; + 1,1"));
    }
};

QTEST_MAIN(TestObjectSelect)
#include "test_object_select.moc"
