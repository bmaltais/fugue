// Groups and Frames in the window (spec 5, 12.4): Ctrl+G frames, Ctrl+Shift+E groups (asking
// about sinks first), Tab and a double-click on the body enter, Escape and the breadcrumb leave,
// Ctrl+Shift+G ungroups, a Frame's title drags it with its nodes, and the Advanced header opens
// and folds. Driven by keys and the mouse on the real Main.qml, offscreen.

#include <QDir>
#include <QFont>
#include <QQuickStyle>
#include <QScopeGuard>
#include <QUndoStack>

#include <functional>
#include <QtTest>

#include "canvas_app.h"
#include "engine/group_library.h"
#include "look.h"
#include "../test_home_guard.h"
#include "../window_grab.h"
#include "../test_shard.h"

using namespace canvas_test;

namespace {

const QByteArray kGraph = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "prompt": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a fox"}},
    "gen": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": {"from": "prompt.text"}}},
    "save": {"type": "fugue/save-image", "version": "1.0.0", "inputs": {"image": {"from": "gen.image"}}}
  }},
  "layout": {"nodes": {"prompt": {"pos": [0, 0]}, "gen": {"pos": [300, 0]}, "save": {"pos": [640, 0]}},
             "view": {"center": [400, 200], "zoom": 1}}
})";

// A group like the owner's (2026-11-27): one model feeds Encode and Sample, the picture leaves for a Save outside.
const QByteArray kModelGraph = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "loader": {"type": "fugue/load-models", "version": "1.2.0", "inputs": {}},
    "encode": {"type": "fugue/text-encode", "version": "1.2.0", "inputs": {"model": {"from": "loader.model"}, "prompt": "a fox"}},
    "sample": {"type": "fugue/sampler", "version": "1.5.0",
               "inputs": {"model": {"from": "loader.model"}, "conditioning": {"from": "encode.conditioning"}}},
    "picture": {"type": "fugue/vae-decode", "version": "1.0.0", "inputs": {"latent": {"from": "sample.latent"}}},
    "save": {"type": "fugue/save-image", "version": "1.0.0", "inputs": {"image": {"from": "picture.image"}}}
  }},
  "layout": {"nodes": {"loader": {"pos": [0, 0]}, "encode": {"pos": [300, 0], "title": "Encode"},
                       "sample": {"pos": [600, 0], "title": "Sample"}, "picture": {"pos": [900, 0], "title": "Picture"},
                       "save": {"pos": [1200, 0]}},
             "view": {"center": [600, 200], "zoom": 0.7}}
})";

} // namespace

class TestCanvasGroupWindow : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); } // as main() does
    void keysAndClicksMakeEnterAndLeaveGroups() {
        App app(load(kGraph));
        QVERIFY(app.open());
        // Ctrl+Shift+E with a sink selected asks first; Leave outside keeps it out.
        app.model.select({"gen", "save"});
        app.key(Qt::Key_E, Qt::ControlModifier | Qt::ShiftModifier);
        QQuickItem *ask = nullptr;
        QTRY_VERIFY((ask = item(app.window->contentItem(), "groupSinksOutside")) && ask->isVisible());
        QTest::mouseClick(app.window, Qt::LeftButton, {}, ask->mapToScene(QPointF(ask->width() / 2, ask->height() / 2)).toPoint());
        QTRY_COMPARE(app.model.document().groups.size(), 1);
        const QString instance = app.model.selectedIds().value(0);
        QVERIFY(app.model.isGroup(instance));
        QVERIFY(app.model.document().graph.nodes.contains("save"));

        // Tab enters the selected group; the breadcrumb shows; Escape leaves.
        app.key(Qt::Key_Tab);
        QTRY_VERIFY(app.model.inGroup());
        QQuickItem *crumbs = item(app.window->contentItem(), "breadcrumb");
        QVERIFY(crumbs && crumbs->isVisible());
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!app.model.inGroup());
        QVERIFY(!crumbs->isVisible());

        // A double-click on the group's body enters it; the breadcrumb's first crumb leaves.
        const QPointF body = app.model.position(instance) + QPointF(40, app.model.headerHeight() + 10);
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, app.screen(body.x(), body.y()));
        QTRY_VERIFY(app.model.inGroup());
        QQuickItem *top = nullptr;
        QTRY_VERIFY((top = item(app.window->contentItem(), "crumb0")) && top->isVisible());
        QTest::mouseClick(app.window, Qt::LeftButton, {}, top->mapToScene(QPointF(top->width() / 2, top->height() / 2)).toPoint());
        QTRY_VERIFY(!app.model.inGroup());

        // Ctrl+Shift+G ungroups.
        app.model.select({instance});
        app.key(Qt::Key_G, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(app.model.document().groups.isEmpty());
        QVERIFY(app.model.document().graph.nodes.contains("gen"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #72: a selected group's ring goes around the whole stack, the second card 1u down and
    // right included, so it is accent on all four sides.
    void aSelectedGroupIsRingedAllAround() {
        App app(load(kGraph));
        QVERIFY(app.open());
        app.model.select({"prompt", "gen"});
        app.key(Qt::Key_E, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(app.model.document().groups.size(), 1);
        const QString instance = app.model.selectedIds().value(0);
        QVERIFY(app.model.isGroup(instance));
        app.workflows.dismissPendingTrust();
        app.workflows.dismissNotice();
        QTest::qWait(200);
        const NodeList *nodes = app.model.nodes();
        QRectF box;
        for (int r = 0; r < nodes->rowCount(); ++r)
            if (nodes->data(nodes->index(r), NodeList::NodeId).toString() == instance)
                box = QRectF(app.model.position(instance), QSizeF(nodes->data(nodes->index(r), NodeList::Width).toReal(),
                                                                   nodes->data(nodes->index(r), NodeList::Height).toReal()));
        QVERIFY(!box.isEmpty());
        const qreal u = app.model.unit();
        const QImage shot = test_support::grab(app.window);
        const QColor accent = app.theme.look()->property("accent").value<QColor>();
        const auto ring = [&](qreal x, qreal y) {
            const QColor c = shot.pixelColor(app.screen(x, y));
            return qAbs(c.red() - accent.red()) <= 2 && qAbs(c.green() - accent.green()) <= 2
                   && qAbs(c.blue() - accent.blue()) <= 2;
        };
        const qreal midX = box.center().x(), midY = box.center().y();
        QVERIFY(ring(box.left() - 3, midY));
        QVERIFY(ring(midX, box.top() - 3));
        QVERIFY2(ring(box.right() + u + 3, midY), "right side");
        QVERIFY2(ring(midX, box.bottom() + u + 3), "bottom side");
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #55 and #72: F2 renames the selected node, P pins it (a drag leaves it), and a
    // double-click on a group card's port renames that port on the group's face.
    void renameAndPinFromTheWindow() {
        App app(load(kGraph));
        QVERIFY(app.open());
        app.workflows.dismissPendingTrust();
        app.workflows.dismissNotice();
        QQuickItem *ask = item(app.window->contentItem(), "renameAsk");
        auto answer = [&](const QString &text) {
            QQuickItem *field = nullptr;
            QTRY_VERIFY((field = item(app.window->contentItem(), "renameField")) && field->isVisible());
            QTRY_VERIFY(field->hasActiveFocus());
            field->setProperty("text", text);
            app.key(Qt::Key_Return);
        };
        // A title is edited in place on the header (#74): Enter keeps, Esc drops.
        auto inPlace = [&](const QString &text, Qt::Key key = Qt::Key_Return) {
            QQuickItem *field = nullptr;
            QTRY_VERIFY((field = item(app.window->contentItem(), "titleEditor")) && field->isVisible());
            QTRY_VERIFY(field->hasActiveFocus());
            QCOMPARE(field->property("selectedText").toString(), field->property("text").toString());
            field->setProperty("text", text);
            app.key(key);
            QTRY_VERIFY(!item(app.window->contentItem(), "titleEditor"));
        };
        app.model.select({"gen"});
        app.key(Qt::Key_F2);
        inPlace("Hero shot");
        QTRY_COMPARE(app.model.nodeTitle("gen"), QStringLiteral("Hero shot"));
        QVERIFY(!ask || !ask->isVisible());
        app.key(Qt::Key_F2);
        inPlace("Dropped", Qt::Key_Escape);
        QCOMPARE(app.model.nodeTitle("gen"), QStringLiteral("Hero shot"));

        app.key(Qt::Key_P);
        QTRY_VERIFY(app.model.selectionAll("pinned"));
        const QPointF at = app.model.position("gen") + QPointF(40, 10);
        app.drag(Qt::LeftButton, app.screen(at.x(), at.y()), app.screen(at.x() + 80, at.y() + 40));
        QCOMPARE(app.model.position("gen"), QPointF(300, 0));
        app.key(Qt::Key_P);
        QTRY_VERIFY(!app.model.selectionAll("pinned"));

        // A double-click on a node's title renames it too.
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, app.screen(at.x(), at.y()));
        inPlace("");
        QTRY_COMPARE(app.model.nodeTitle("gen"), QStringLiteral("Generate Image"));

        // A group card's output: double-click its port, and the face shows the new label.
        app.model.select({"prompt", "gen"});
        app.key(Qt::Key_E, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(app.model.document().groups.size(), 1);
        const QString instance = app.model.selectedIds().value(0);
        const QVariantMap target = app.model.groups()->portToRename(instance, "image", true);
        QVERIFY(!target.isEmpty());
        QPointF port;
        const NodeList *nodes = app.model.nodes();
        for (int r = 0; r < nodes->rowCount(); ++r)
            if (nodes->data(nodes->index(r), NodeList::NodeId).toString() == instance)
                for (const QVariant &p : nodes->data(nodes->index(r), NodeList::Outputs).toList())
                    if (p.toMap().value("name") == QLatin1String("image"))
                        port = app.model.position(instance)
                               + QPointF(nodes->data(nodes->index(r), NodeList::Width).toReal(), p.toMap().value("y").toReal());
        QVERIFY(!port.isNull());
        QTest::mouseDClick(app.window, Qt::LeftButton, {}, app.screen(port.x(), port.y()));
        answer("Picture");
        QTRY_COMPARE(app.model.groups()->portToRename(instance, "image", true).value("label").toString(), QStringLiteral("Picture"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #72: a Frame's title zooms with the canvas, as ComfyUI's group titles do, down to 10 px on
    // screen, where it stops so it still reads; it no longer keeps its full size when zoomed out.
    void aFrameTitleShrinksWithTheZoomToTenPixels() {
        App app(load(kGraph));
        QVERIFY(app.open());
        app.model.select({"prompt"});
        app.key(Qt::Key_G, Qt::ControlModifier);
        QTRY_COMPARE(app.model.frames().size(), 1);
        auto onScreen = [&] {
            QQuickItem *title = nullptr;
            std::function<void(QQuickItem *)> walk = [&](QQuickItem *from) {
                for (QQuickItem *child : from->childItems()) {
                    if (child->objectName() == QLatin1String("frameTitleText") && child->isVisible())
                        title = child;
                    walk(child);
                }
            };
            walk(app.window->contentItem());
            if (!title)
                return -1.0;
            return title->property("font").value<QFont>().pixelSize() * item(app.window->contentItem(), "world")->scale();
        };
        const qreal full = app.theme.look()->property("frameTitleSize").toReal();
        QTRY_COMPARE(onScreen(), full);
        const QVariantMap frame = app.model.frames().first().toMap();
        app.model.setView(frame.value("x").toReal(), frame.value("y").toReal(), 0.7);
        QMetaObject::invokeMethod(app.canvas, "applyView");
        QTRY_VERIFY2(qAbs(onScreen() - full * 0.7) < 1, qPrintable(QString::number(onScreen()) + " at " + QString::number(item(app.window->contentItem(), "world")->scale())));
        app.model.setView(frame.value("x").toReal(), frame.value("y").toReal(), 0.3);
        QMetaObject::invokeMethod(app.canvas, "applyView");
        QTRY_VERIFY2(qAbs(onScreen() - 10) < 1, qPrintable(QString::number(onScreen())));
    }

    // #74: selected text reads in every field: the interface editor's fields draw their selection
    // in the theme's colors, its text at 4.5:1 on it (not Material's white on the pale accent).
    void selectedTextReadsInEveryField() {
        App app(load(kGraph));
        QVERIFY(app.open());
        app.model.select({"gen"});
        app.key(Qt::Key_E, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(app.model.document().groups.size(), 1);
        QVERIFY(app.commands.trigger("group.interface"));
        QTRY_VERIFY(app.model.inGroup());
        int fields = 0;
        std::function<void(QQuickItem *)> walk = [&](QQuickItem *from) {
            for (QQuickItem *child : from->childItems()) {
                const QVariant selection = child->property("selectionColor");
                // One nobody can select in does not count: read-only, or the label of a ComboBox
                // that is not editable.
                const QVariant editable = from->property("editable");
                const bool selectable = (!child->property("readOnly").toBool() || child->property("selectByMouse").toBool())
                                        && (!editable.isValid() || editable.toBool());
                if (child->isVisible() && selectable && selection.isValid()
                    && child->property("selectedTextColor").isValid()) {
                    ++fields;
                    const double ratio = fugue::look::contrast(child->property("selectedTextColor").value<QColor>(),
                                                               selection.value<QColor>());
                    QVERIFY2(ratio >= 4.5, qPrintable(QString("%1 %2: %3").arg(child->metaObject()->className(),
                                                                              child->objectName()).arg(ratio)));
                }
                walk(child);
            }
        };
        QQuickItem *root = app.window->contentItem();
        while (root->parentItem())
            root = root->parentItem();
        // The editor's fields are there once it has opened.
        QTRY_VERIFY((fields = 0, walk(root), fields >= 3));
        fields = 0;
        walk(root);
        QVERIFY2(fields >= 3, qPrintable(QString::number(fields)));
    }

    // #74: a dialog's highlighted button (Rename, Save) reads: its label at 4.5:1 on its fill,
    // not Material's white on the pale accent.
    void aHighlightedButtonReads() {
        if (!QFileInfo::exists("/usr/share/omarchy/themes/kanagawa"))
            QSKIP("Omarchy's themes are not installed here");
        App app(load(kGraph), {}, Look{"kanagawa"}); // a pale accent (#dcd7ba), as the owner's
        QVERIFY(app.open());
        // The port rename question (a title is renamed in place).
        QMetaObject::invokeMethod(&app.model, "portRenameRequested", Q_ARG(QString, "gen"), Q_ARG(QString, "image"),
                                  Q_ARG(bool, true));
        QQuickItem *ok = nullptr;
        QTRY_VERIFY((ok = item(app.window->contentItem(), "renameOk")) && ok->isVisible());
        // Its label is the theme's accent foreground (a ViewButton's `ink` on a primary), made to read on the accent fill.
        QVERIFY(ok->property("primary").toBool());
        const CanvasLook *look = app.theme.look();
        QCOMPARE(ok->property("ink").value<QColor>(), look->property("accentForeground").value<QColor>());
        QVERIFY(fugue::look::contrast(look->property("accentForeground").value<QColor>(),
                                      look->property("accent").value<QColor>()) >= 4.5);
        app.key(Qt::Key_Escape);
    }

    // #74: the group card's footer has an Enter button, as ComfyUI's "Enter subgraph".
    void theGroupCardsEnterButtonEntersIt() {
        App app(load(kGraph));
        QVERIFY(app.open());
        app.model.select({"prompt", "gen"});
        app.key(Qt::Key_E, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(app.model.document().groups.size(), 1);
        app.workflows.dismissPendingTrust();
        app.workflows.dismissNotice();
        QQuickItem *enter = nullptr;
        QTRY_VERIFY((enter = item(app.window->contentItem(), "enterGroupButton")) && enter->isVisible());
        QTest::qWait(100);
        QTest::mouseClick(app.window, Qt::LeftButton, {},
                          enter->mapToScene(QPointF(enter->width() / 2, enter->height() / 2)).toPoint());
        QTRY_VERIFY(app.model.inGroup());
    }

    // #74: renaming a library group's card in place asks whether to rename it in the library too.
    void renamingALibraryGroupsCardOffersTheLibrary() {
        App app(load(kGraph));
        QVERIFY(app.open());
        app.workflows.dismissPendingTrust();
        app.workflows.dismissNotice();
        app.model.select({"prompt", "gen"});
        app.key(Qt::Key_E, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(app.model.document().groups.size(), 1);
        const QString instance = app.model.selectedIds().value(0);
        QVERIFY2(app.model.groups()->saveGroupToLibrary(), qPrintable(app.model.groups()->problem()));
        const QString library = fugue::libraryDir();
        QVERIFY(QFileInfo(library + "/group/node.json").isFile());
        app.model.select({instance});
        app.key(Qt::Key_F2);
        QQuickItem *field = nullptr;
        QTRY_VERIFY((field = item(app.window->contentItem(), "titleEditor")) && field->hasActiveFocus());
        field->setProperty("text", QStringLiteral("Fox pass"));
        app.key(Qt::Key_Return);
        QQuickItem *yes = nullptr;
        QTRY_VERIFY((yes = item(app.window->contentItem(), "libraryRenameYes")) && yes->isVisible());
        QTest::qWait(100);
        QTest::mouseClick(app.window, Qt::LeftButton, {}, yes->mapToScene(QPointF(yes->width() / 2, yes->height() / 2)).toPoint());
        QTRY_VERIFY(QFileInfo(library + "/fox-pass/node.json").isFile());
        QVERIFY(!QFileInfo(library + "/group").exists());
        FUGUE_REQUIRE_TEST_HOME(library);
        QDir(library).removeRecursively();
    }

    // #74: inside a group Esc drops a title being edited, and only that: it does not leave the
    // group (whose key it is), which would keep the edit as the field loses focus.
    void escapeInATitleInsideAGroupDropsTheEdit() {
        App app(load(kGraph));
        QVERIFY(app.open());
        app.model.select({"prompt", "gen"});
        app.key(Qt::Key_E, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(app.model.document().groups.size(), 1);
        app.key(Qt::Key_Tab);
        QTRY_VERIFY(app.model.inGroup());
        app.model.select({"gen"});
        app.key(Qt::Key_F2);
        QQuickItem *field = nullptr;
        QTRY_VERIFY((field = item(app.window->contentItem(), "titleEditor")) && field->hasActiveFocus());
        field->setProperty("text", QStringLiteral("Dropped"));
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!item(app.window->contentItem(), "titleEditor"));
        QVERIFY(app.model.inGroup());
        QCOMPARE(app.model.nodeTitle("gen"), QStringLiteral("Generate Image"));
    }

    // #74: a double-click on a Frame's title edits it in place.
    void aFrameTitleIsEditedInPlace() {
        App app(load(kGraph));
        QVERIFY(app.open());
        app.model.select({"prompt"});
        app.key(Qt::Key_G, Qt::ControlModifier);
        QTRY_COMPARE(app.model.frames().size(), 1);
        const QVariantMap frame = app.model.frames().first().toMap();
        QTest::mouseDClick(app.window, Qt::LeftButton, {},
                           app.screen(frame.value("x").toReal() + 30, frame.value("y").toReal() + 8));
        QQuickItem *field = nullptr;
        QTRY_VERIFY((field = item(app.window->contentItem(), "titleEditor")) && field->hasActiveFocus());
        field->setProperty("text", QStringLiteral("Inputs"));
        app.key(Qt::Key_Return);
        QTRY_COMPARE(app.model.frames().first().toMap().value("title").toString(), QStringLiteral("Inputs"));
        QVERIFY(!item(app.window->contentItem(), "titleEditor"));
    }

    void aFrameMovesWithItsNodesAndAdvancedOpensOnClick() {
        App app(load(kGraph));
        QVERIFY(app.open());
        app.model.select({"prompt"});
        app.key(Qt::Key_G, Qt::ControlModifier);
        QTRY_COMPARE(app.model.frames().size(), 1);
        const QVariantMap frame = app.model.frames().first().toMap();
        const QPoint title = app.screen(frame.value("x").toReal() + 30, frame.value("y").toReal() + 8);
        app.drag(Qt::LeftButton, title, title + QPoint(0, 60));
        QTRY_COMPARE(app.model.position("prompt"), QPointF(0, 60));
        QCOMPARE(app.model.frames().first().toMap().value("y").toReal(), frame.value("y").toReal() + 60);
        QCOMPARE(app.model.position("gen"), QPointF(300, 0));

        // Generate Image's Advanced header: a click shows its inputs.
        QVariantMap header;
        for (int row = 0; row < app.model.nodes()->rowCount(); ++row) {
            const QModelIndex index = app.model.nodes()->index(row, 0);
            if (app.model.nodes()->data(index, NodeList::NodeId) != "gen")
                continue;
            for (const QVariant &port : app.model.nodes()->data(index, NodeList::Inputs).toList())
                if (port.toMap().value("header") == "Advanced")
                    header = port.toMap();
        }
        QVERIFY(!header.isEmpty());
        const QPointF at = app.model.position("gen") + QPointF(40, header.value("headerTop").toReal() + 6);
        QCOMPARE(app.model.advancedHeaderAt(at.x(), at.y()), QStringLiteral("gen"));
        QTest::mouseClick(app.window, Qt::LeftButton, {}, app.screen(at.x(), at.y()));
        QTRY_VERIFY(app.model.scopeDocument().layout.value("nodes").toObject().value("gen").toObject().value("advanced").toBool());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // The interface editor by keys alone (spec 5.4, docs/canvas-look.md 20.1): it opens on the name; Tab reaches a row's label;
    // an edit keeps the focus where Tab took it although the rows are made again; Alt+Down moves the row and the focus with
    // it; Escape closes.
    void theInterfaceEditorWorksByKeysAlone() {
        App app(load(kModelGraph));
        QVERIFY(app.open());
        app.workflows.dismissPendingTrust();
        app.model.select({"encode", "sample", "picture"});
        app.key(Qt::Key_E, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(app.model.document().groups.size(), 1);
        QVERIFY(app.commands.trigger("group.interface"));
        QTRY_VERIFY(app.model.inGroup());
        QVERIFY(app.model.groups()->exposeInput("sample", "seed"));
        const auto focused = [&] { return app.window->activeFocusItem() ? app.window->activeFocusItem()->objectName() : QString(); };
        QTRY_COMPARE(focused(), QStringLiteral("groupName"));
        app.key(Qt::Key_Tab); // Add an input…
        app.key(Qt::Key_Tab);
        QTRY_COMPARE(focused(), QStringLiteral("exposedLabel0"));
        for (const char letter : QByteArray("Base model"))
            QTest::keyClick(app.window, letter);
        app.key(Qt::Key_Tab);
        const auto inputs = [&] { return app.model.groups()->groupInterface().value("inputs").toList(); };
        QTRY_COMPARE(inputs().value(0).toMap().value("label").toString(), QStringLiteral("Base model"));
        QTRY_COMPARE(focused(), QStringLiteral("exposedDetails0"));
        app.key(Qt::Key_Down); // Up and Down move between labels only: on a button they do nothing
        QTRY_COMPARE(focused(), QStringLiteral("exposedDetails0"));
        app.key(Qt::Key_Tab, Qt::ShiftModifier);
        QTRY_COMPARE(focused(), QStringLiteral("exposedLabel0"));

        // Text typed and not yet kept is kept once before a row moves: by Alt+Down at once, or by a click on a row button
        // (which takes no focus).
        const int steps = app.model.undoStack()->count();
        app.key(Qt::Key_End);
        for (const char letter : QByteArray(" two"))
            QTest::keyClick(app.window, letter);
        app.key(Qt::Key_Down, Qt::AltModifier);
        QTRY_COMPARE(inputs().value(1).toMap().value("name").toString(), QStringLiteral("model"));
        QTRY_COMPARE(focused(), QStringLiteral("exposedLabel1"));
        QCOMPARE(inputs().value(1).toMap().value("label").toString(), QStringLiteral("Base model two"));
        QCOMPARE(app.model.undoStack()->count(), steps + 2); // the label, then the move
        QTest::keyClick(app.window, '!');
        QQuickItem *up = item(app.window->contentItem(), "exposedUp1");
        QVERIFY(up);
        QTest::mouseClick(app.window, Qt::LeftButton, {}, up->mapToScene(QPointF(up->width() / 2, up->height() / 2)).toPoint());
        QTRY_COMPARE(inputs().value(0).toMap().value("name").toString(), QStringLiteral("model"));
        QCOMPARE(inputs().value(0).toMap().value("label").toString(), QStringLiteral("Base model two!"));
        QCOMPARE(app.model.undoStack()->count(), steps + 4);
        QTRY_COMPARE(focused(), QStringLiteral("exposedDown0")); // Move up cannot act on the first row: its neighbour has it
        app.key(Qt::Key_Tab, Qt::ShiftModifier); // past Move up, which cannot act here
        QTRY_COMPARE(focused(), QStringLiteral("exposedDetails0"));
        app.key(Qt::Key_Tab, Qt::ShiftModifier);
        QTRY_COMPARE(focused(), QStringLiteral("exposedLabel0"));
        app.key(Qt::Key_Down);
        QTRY_COMPARE(focused(), QStringLiteral("exposedLabel1"));
        app.key(Qt::Key_Up);
        QTRY_COMPARE(focused(), QStringLiteral("exposedLabel0"));

        // Removing the last row by keys leaves the focus in the editor, so Escape still closes it.
        QQuickItem *remove = item(app.window->contentItem(), "exposedRemove1");
        QVERIFY(remove);
        remove->forceActiveFocus();
        app.key(Qt::Key_Return);
        QTRY_COMPARE(inputs().size(), 1);
        QTRY_VERIFY(!focused().isEmpty());
        QObject *editor = app.window->findChild<QObject *>("groupInterfaceEditor");
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!editor->property("visible").toBool());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // A row action keeps only what a field would keep on its own: a Name just typed under Details is saved first and the
    // button acts on the row under its new name; a half-typed number ("-") is not saved as "no limit".
    void aRowActionKeepsOnlyWhatTheFieldWouldKeep() {
        App app(load(kModelGraph));
        QVERIFY(app.open());
        app.workflows.dismissPendingTrust();
        app.model.select({"encode", "sample", "picture"});
        app.key(Qt::Key_E, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(app.model.document().groups.size(), 1);
        QVERIFY(app.commands.trigger("group.interface"));
        QTRY_VERIFY(app.model.inGroup());
        QVERIFY(app.model.groups()->exposeInput("sample", "seed"));
        QVERIFY(app.model.groups()->editExposedInput("seed", {{"name", "seed"}, {"type", "number"}, {"min", "0"}}));
        const auto inputs = [&] { return app.model.groups()->groupInterface().value("inputs").toList(); };
        const auto press = [&](const char *name) {
            QQuickItem *button = nullptr;
            QTRY_VERIFY((button = item(app.window->contentItem(), name)) && button->isVisible());
            QTest::mouseClick(app.window, Qt::LeftButton, {}, button->mapToScene(QPointF(button->width() / 2, button->height() / 2)).toPoint());
        };
        const auto typeInto = [&](const char *name, const QByteArray &text) {
            QQuickItem *field = nullptr;
            QTRY_VERIFY((field = item(app.window->contentItem(), name)) && field->isVisible());
            field->forceActiveFocus();
            QVERIFY(QMetaObject::invokeMethod(field, "selectAll"));
            for (const char letter : text)
                QTest::keyClick(app.window, letter);
        };
        QObject *editor = app.window->findChild<QObject *>("groupInterfaceEditor");
        QTRY_VERIFY(editor && editor->property("opened").toBool());
        QTest::qWait(300); // laid out, and its top edge fixed
        press("exposedDetails1");
        typeInto("exposedName1", "noise");
        press("exposedUp1");
        QTRY_COMPARE(inputs().value(0).toMap().value("name").toString(), QStringLiteral("noise"));

        // Its Details stay open under the new name, on its new place.
        typeInto("exposedMin0", "-");
        press("exposedDown0");
        QTRY_COMPARE(inputs().value(1).toMap().value("name").toString(), QStringLiteral("noise"));
        QCOMPARE(inputs().value(1).toMap().value("min").toDouble(), 0.0); // kept, not cleared
        QVERIFY(inputs().value(1).toMap().value("min").isValid());
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // Inside a group, a Seed an exposed input drives reads "Group: <value>", the value of the instance entered. With
    // FUGUE_SHOT_DIR=<folder>, pictures of it too, in tokyo-night and catppuccin-latte.
    void anExposedSeedInsideAGroupSaysWhereItIsSet() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        struct Shot {
            const char *theme;
            const char *tag;
        };
        for (const Shot &each : {Shot{"tokyo-night", "dark"}, Shot{"catppuccin-latte", "light"}}) {
            App app(load(R"({"fugue": 1, "graph": {"nodes": {
                "prompt": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "a fox"}},
                "gen": {"type": "fugue/generate-image", "version": "1.0.0", "inputs": {"prompt": {"from": "prompt.text"}, "seed": 0}}}},
              "layout": {"nodes": {"prompt": {"pos": [0, 0]}, "gen": {"pos": [300, 0]}}}})"), {}, Look{each.theme, 8});
            QVERIFY(app.open());
            app.window->resize(1100, 760);
            app.workflows.dismissPendingTrust();
            app.workflows.dismissNotice();
            app.model.select({"gen"});
            const QString instance = app.model.groups()->makeGroup();
            QVERIFY(!instance.isEmpty());
            QVERIFY(app.model.groups()->enterGroup(instance));
            QVERIFY(app.model.groups()->exposeInput("gen", "seed"));
            QVERIFY(app.model.groups()->leaveGroup());
            QVERIFY(app.model.widgets()->setValue(instance, "seed", 12345).isEmpty());
            QVERIFY(app.model.groups()->enterGroup(instance));
            app.model.setView(app.model.position("gen").x() + 120, app.model.position("gen").y() + 200, 1.2);
            QTest::qWait(300);
            QQuickItem *seed = nullptr;
            const std::function<void(QQuickItem *)> look = [&](QQuickItem *from) {
                for (QQuickItem *child : from->childItems()) {
                    if (child->objectName() == "widgetValue" && child->isVisible()
                        && child->property("text").toString().startsWith("Group: "))
                        seed = child;
                    look(child);
                }
            };
            const auto find = [&] {
                look(app.window->contentItem());
                return seed != nullptr;
            };
            QTRY_VERIFY(find());
            QCOMPARE(seed->property("text").toString(), QStringLiteral("Group: 12345"));
            // The text is the card's value, the one the run is given.
            QCOMPARE(app.model.document().graph.nodes.value(instance).inputs.value("seed").literal().toDouble(), 12345.0);
            if (!out.isEmpty()) {
                QDir().mkpath(out);
                QVERIFY(test_support::grab(app.window).save(QString("%1/inside-group-%2.png").arg(out, each.tag)));
            }
            // A click on it goes up to the group's card, selected.
            QTest::mouseClick(app.window, Qt::LeftButton, {}, seed->mapToScene(QPointF(seed->width() - 4, seed->height() / 2)).toPoint());
            QTRY_VERIFY(!app.model.inGroup());
            QCOMPARE(app.model.selectedIds(), QStringList{instance});
            QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
        }
    }

    // FUGUE_SHOT_DIR=<folder>: the interface editor of a group like the owner's (one model input that sets two nodes, one image
    // output), then with several inputs, dark, light and right to left, and the tab rename popup. Pictures only; nothing is
    // asserted.
    void theInterfaceEditorLook() {
        const QString out = qEnvironmentVariable("FUGUE_SHOT_DIR");
        if (out.isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to take the pictures");
        QDir().mkpath(out);
        struct Shot {
            const char *theme;
            const char *tag;
            Qt::LayoutDirection direction;
        };
        for (const Shot &each : {Shot{"catppuccin", "dark", Qt::LeftToRight}, Shot{"catppuccin-latte", "light", Qt::LeftToRight},
                                 Shot{"catppuccin", "rtl", Qt::RightToLeft}}) {
            const QString tag = each.tag;
            const auto restore = qScopeGuard([] { QGuiApplication::setLayoutDirection(Qt::LeftToRight); });
            App app(load(kModelGraph), {}, Look{each.theme, 8});
            QVERIFY(app.open());
            QGuiApplication::setLayoutDirection(each.direction); // after open: the window's translator sets it from the language
            app.window->resize(1100, 760);
            app.workflows.dismissPendingTrust();
            app.workflows.dismissNotice();
            app.model.select({"encode", "sample", "picture"});
            app.key(Qt::Key_E, Qt::ControlModifier | Qt::ShiftModifier);
            QTRY_COMPARE(app.model.document().groups.size(), 1);
            QVERIFY(app.commands.trigger("group.interface"));
            QTRY_VERIFY(app.model.inGroup());
            const auto shot = [&](const QString &name) {
                QTest::qWait(300);
                QVERIFY(test_support::grab(app.window).save(QString("%1/%2-%3.png").arg(out, name, tag)));
            };
            QObject *editor = app.window->findChild<QObject *>("groupInterfaceEditor");
            QVERIFY(editor);
            QTRY_VERIFY(editor->property("opened").toBool());
            shot("group-editor-one");
            if (QQuickItem *details = item(app.window->contentItem(), "exposedDetails0")) {
                QTest::mouseClick(app.window, Qt::LeftButton, {},
                                  details->mapToScene(QPointF(details->width() / 2, details->height() / 2)).toPoint());
                shot("group-editor-one-details");
            }
            app.key(Qt::Key_Escape);
            QTRY_VERIFY(!editor->property("visible").toBool());

            QVERIFY(app.model.groups()->exposeInput("encode", "prompt"));
            QVERIFY(app.model.groups()->exposeInput("sample", "seed"));
            QVERIFY(app.model.groups()->exposeInput("sample", "steps"));
            QVERIFY(app.model.groups()->editExposedInput("steps", {{"name", "steps"}, {"label", ""}, {"section", "Advanced"},
                                                                    {"type", "number"}}));
            QVERIFY(app.commands.trigger("group.interface"));
            QTRY_VERIFY(editor->property("opened").toBool());
            shot("group-editor-several");
            app.key(Qt::Key_Escape);
            QTRY_VERIFY(!editor->property("visible").toBool());

            emit app.workflows.tabRenameRequested(0);
            QQuickItem *field = nullptr;
            QTRY_VERIFY((field = item(app.window->contentItem(), "tabRenameField-0")) && field->isVisible());
            shot("tab-rename");
        }
    }
};

FUGUE_TEST_MAIN(TestCanvasGroupWindow, QGuiApplication)
#include "test_canvas_group_window.moc"
