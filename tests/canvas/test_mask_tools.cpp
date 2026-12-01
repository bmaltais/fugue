// The mask tools' model (#511): one tool order for every surface, less what a surface does not have, and what the shared
// commands do to the tool and the brush. No window.

#include <QtTest>

#include "canvas/mask_tools.h"

using fugue::MaskTools;

class TestMaskTools : public QObject {
    Q_OBJECT

    static QVariantMap words(const QStringList &tools) {
        QVariantMap map;
        for (const QString &tool : tools)
            map[tool] = QVariantMap{{"name", tool.toUpper()}, {"tip", tool + " tip"}};
        return map;
    }

private slots:
    void oneOrderWhateverTheSurfaceHas() {
        MaskTools tools;
        tools.setWords(words({"brush", "eraser", "lasso", "region", "zoom", "hand"}));
        QStringList order, gaps;
        for (const QVariant &value : tools.strip()) {
            const QVariantMap entry = value.toMap();
            order << entry["tool"].toString();
            if (entry["gap"].toBool())
                gaps << entry["tool"].toString();
            QVERIFY(entry["command"].toString().startsWith("canvas-view.tool-"));
            QCOMPARE(entry["tip"].toString(), entry["tool"].toString() + " tip");
            QCOMPARE(tools.toolOf(entry["command"].toString()), entry["tool"].toString());
        }
        QCOMPARE(order, (QStringList{"hand", "zoom", "region", "lasso", "brush", "eraser"}));
        QCOMPARE(gaps, (QStringList{"region", "lasso"}));
        QCOMPARE(tools.toolName(), QString("BRUSH"));
        // A tool the surface lacks is neither a command of it nor settable.
        QVERIFY(!tools.run("canvas-view.tool-move"));
        tools.setTool("selbrush");
        QCOMPARE(tools.tool(), QString("brush"));
        QVERIFY(tools.run("canvas-view.tool-lasso"));
        QCOMPARE(tools.tool(), QString("lasso"));
        QVERIFY(tools.shaping() && !tools.brushing());
        QVERIFY(!tools.run("canvas-view.undo")); // the surface's own
    }

    void xSwapsTheBrushAndEraserOnly() {
        MaskTools tools;
        tools.setWords(words({"hand", "brush", "eraser"}));
        for (const char *after : {"eraser", "brush"}) {
            QVERIFY(tools.run("canvas-view.brush-swap"));
            QCOMPARE(tools.tool(), QString(after));
        }
        tools.setTool("hand");
        QVERIFY(tools.run("canvas-view.brush-swap"));
        QCOMPARE(tools.tool(), QString("hand"));
    }

    void theBrushStepsAndStaysInRange() {
        MaskTools tools;
        tools.setImageSize(QSize(100, 300));
        QCOMPARE(tools.maxBrush(), 300.0);
        tools.run("canvas-view.brush-larger");
        QCOMPARE(tools.brushSize(), 80.0);
        tools.setBrushSize(9999);
        QCOMPARE(tools.brushSize(), 300.0);
        tools.setBrushSize(1);
        tools.run("canvas-view.brush-smaller");
        QCOMPARE(tools.brushSize(), 1.0);
        tools.run("canvas-view.brush-larger"); // a quarter of 1 is nothing: at least a pixel
        QCOMPARE(tools.brushSize(), 2.0);
        tools.run("canvas-view.brush-softer");
        QCOMPARE(tools.brushHardness(), 0.7);
        for (int i = 0; i < 5; ++i)
            tools.run("canvas-view.brush-harder");
        QCOMPARE(tools.brushHardness(), 1.0);
        tools.setBrushOpacity(0);
        QCOMPARE(tools.brushOpacity(), 0.01); // a stroke always covers something
        tools.setImageSize(QSize(9000, 10));
        QCOMPARE(tools.maxBrush(), 2048.0);
    }
};

QTEST_GUILESS_MAIN(TestMaskTools)
#include "test_mask_tools.moc"
