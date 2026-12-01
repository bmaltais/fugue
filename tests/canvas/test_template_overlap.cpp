// A finished run must never make a shipped template's nodes overlap (#163). The templates are the
// bundled ones; each node that can show a picture gets the largest result slot a run can give it
// (the tallest picture) and every node its footer (#758), and no node rectangle may touch another. Also: a result slot is bounded
// (docs/canvas-look.md 4.6), whatever the picture's aspect.
//
// Node width follows the font, and CI's system font is not the developer's: this test passed on a machine with
// Liberation Sans and failed on CI with Noto Sans. So the test brings its own font (data/, a Noto Sans subset) and
// every template runs with it twice: "narrow" as it is, and "wide" stretched to 110%, which is 1.16 times Liberation
// Sans on a node's text and past Adwaita Sans (1.06-1.11). Node widths are then the same on every machine. Every
// overlap of a template is reported, not only the first.

#include <QDir>
#include <QFile>
#include <QFont>
#include <QFontDatabase>
#include <QFontInfo>
#include <QFontMetricsF>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QtTest>

#include "canvas/canvas_model.h"
#include "engine/document.h"
#include "engine/registry.h"
#include "nodes/builtin.h"

using namespace fugue;

namespace {

QVariantMap node(CanvasModel &canvas, const QString &id) {
    const QHash<int, QByteArray> roles = canvas.nodes()->roleNames();
    for (int i = 0; i < canvas.nodes()->rowCount(); ++i) {
        const QModelIndex index = canvas.nodes()->index(i, 0);
        if (canvas.nodes()->data(index, roles.key("nodeId")).toString() != id)
            continue;
        QVariantMap values;
        for (auto it = roles.begin(); it != roles.end(); ++it)
            values.insert(QString::fromUtf8(it.value()), canvas.nodes()->data(index, it.key()));
        return values;
    }
    return {};
}

QRectF rectOf(const QVariantMap &n) {
    return QRectF(n.value("posX").toDouble(), n.value("posY").toDouble(), n.value("nodeWidth").toDouble(),
                  n.value("nodeHeight").toDouble());
}

// A node shows a picture or a clip when it makes one, or is a place to look at one (a sink fed by one).
bool makesPicture(const QVariantMap &n) {
    for (const QVariant &p : n.value("outputs").toList()) {
        const QString type = p.toMap().value("type").toString();
        if (type == "image" || type == "video")
            return true;
    }
    return false;
}

const QString kFamily = QStringLiteral("Fugue Test Sans");
constexpr int kWideStretch = 110;

// Every character of `text` the font has no glyph for. Those from U+2190 up (arrows, CJK, full-width forms) are left
// out: Noto Sans has no arrows and the few prompts in Chinese need another font, and without font merging they draw
// as the font's own box, the same on every machine.
QString missingGlyphs(const QFont &font, const QString &text) {
    QString missing;
    const QFontMetricsF metrics(font);
    for (const QChar ch : text)
        if (ch.unicode() < 0x2190 && !ch.isSpace() && !metrics.inFont(ch) && !missing.contains(ch))
            missing += ch;
    return missing;
}

// The application font swapped for the test font for the life of the object: no system font to merge in, no
// hinting, so a node's text measures the same everywhere. node_size and the canvas model start from this font.
class TestFont {
public:
    explicit TestFont(int stretch) : m_saved(QGuiApplication::font()) {
        QFont font(kFamily);
        font.setStyleStrategy(QFont::NoFontMerging);
        font.setHintingPreference(QFont::PreferNoHinting);
        font.setStretch(stretch);
        QGuiApplication::setFont(font);
    }
    ~TestFont() { QGuiApplication::setFont(m_saved); }
    // Empty when it is the test font that measures, else why not.
    static QString check(const QString &text) {
        const QFont font = QGuiApplication::font();
        if (QFontInfo(font).family() != kFamily)
            return QStringLiteral("the test font did not load: %1 measures instead").arg(QFontInfo(font).family());
        const QString missing = missingGlyphs(font, text);
        return missing.isEmpty() ? QString() : QStringLiteral("the test font has no glyph for: %1").arg(missing);
    }

private:
    QFont m_saved;
};

} // namespace

class TestTemplateOverlap : public QObject {
    Q_OBJECT

    Registry m_registry;

private slots:
    void initTestCase() {
        nodes::addBuiltinNodeTypes(m_registry);
        const QString path = QFINDTESTDATA("data/FugueTestSans-Regular.ttf");
        QVERIFY2(!path.isEmpty(), "tests/canvas/data/FugueTestSans-Regular.ttf is missing");
        QVERIFY2(QFontDatabase::addApplicationFont(path) >= 0, qPrintable("the test font does not load: " + path));
    }

    void aResultSlotIsBoundedWhateverThePicturesAspect() {
        const QByteArray json = R"({"fugue": 1, "graph": {"nodes": {
            "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {}}}},
            "layout": {"nodes": {"show": {"pos": [0, 0]}}}})";
        CanvasModel canvas(&m_registry);
        canvas.setDocument(Document::load(json).value());
        for (const qreal aspect : {0.1, 0.5, 1.0, 1.5, 4.0, 20.0}) {
            canvas.setRunState("show", {{"state", "cached"}, {"thumbnail", "file:///x.png"}, {"thumbnailAspect", aspect}});
            const QRectF slot = node(canvas, "show").value("thumbnailRect").toRectF();
            QVERIFY2(slot.height() <= slot.width() + 0.5, qPrintable(QString::number(aspect)));
            QVERIFY2(slot.height() >= slot.width() * 0.5 - 0.5, qPrintable(QString::number(aspect)));
        }
    }

    void shippedTemplatesDoNotOverlapAfterARun_data() {
        QTest::addColumn<QString>("file");
        QTest::addColumn<int>("stretch");
        const QDir root(QFINDTESTDATA("../../templates"));
        const QStringList names = root.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        int rows = 0;
        for (const QString &name : names)
            if (QFile::exists(root.filePath(name + "/workflow.fugue"))) {
                QTest::newRow(qPrintable(name)) << root.filePath(name + "/workflow.fugue") << int(QFont::Unstretched);
                QTest::newRow(qPrintable(name + "/wide")) << root.filePath(name + "/workflow.fugue") << kWideStretch;
                rows += 2;
            }
        // An empty submodule gives no rows, and QFETCH with no rows aborts the test binary: one row
        // that fails with the fix instead.
        if (rows == 0)
            QTest::newRow("no templates") << QString() << int(QFont::Unstretched);
    }
    void shippedTemplatesDoNotOverlapAfterARun() {
        QFETCH(QString, file);
        QFETCH(int, stretch);
        QVERIFY2(!file.isEmpty(), "the templates submodule is empty; run: git submodule update --init templates");
        QFile source(file);
        QVERIFY(source.open(QIODevice::ReadOnly));
        const QByteArray bytes = source.readAll();
        const TestFont font(stretch);
        QVERIFY2(TestFont::check(QString::fromUtf8(bytes)).isEmpty(), qPrintable(TestFont::check(QString::fromUtf8(bytes))));
        const Result<Document> loaded = Document::load(bytes);
        QVERIFY2(loaded.ok(), qPrintable(loaded.error().message));
        CanvasModel canvas(&m_registry);
        canvas.setDocument(loaded.value());
        const QJsonObject graph = QJsonDocument::fromJson(bytes).object().value("graph").toObject().value("nodes").toObject();
        QStringList ids;
        for (int i = 0; i < canvas.nodes()->rowCount(); ++i)
            ids << canvas.nodes()->data(canvas.nodes()->index(i, 0), canvas.nodes()->roleNames().key("nodeId")).toString();

        // Preview, Save and Compare show a picture when what feeds them makes one.
        static const QStringList sinks{"fugue/preview", "fugue/save-image", "fugue/save-video", "fugue/compare-images"};
        const auto shows = [&](const QString &id) {
            const QVariantMap n = node(canvas, id);
            if (makesPicture(n))
                return true;
            if (!sinks.contains(n.value("typeId").toString()))
                return false;
            const QJsonObject inputs = graph.value(id).toObject().value("inputs").toObject();
            for (const QJsonValue &value : inputs) {
                const QString from = value.toObject().value("from").toString().section('.', 0, 0);
                if (!from.isEmpty() && makesPicture(node(canvas, from)))
                    return true;
            }
            return false;
        };
        QStringList overlaps;
        const auto check = [&](const QString &when) {
            QList<QPair<QString, QRectF>> rects;
            for (const QString &id : ids)
                rects << qMakePair(id, rectOf(node(canvas, id)));
            for (int a = 0; a < rects.size(); ++a)
                for (int b = a + 1; b < rects.size(); ++b)
                    if (rects[a].second.adjusted(-8, -8, 8, 8).intersects(rects[b].second))
                        overlaps << QStringLiteral("%1: %2 (%3 x %4) overlaps %5 (%6 x %7)")
                                         .arg(when, rects[a].first, QString::number(rects[a].second.width()),
                                              QString::number(rects[a].second.height()), rects[b].first,
                                              QString::number(rects[b].second.width()), QString::number(rects[b].second.height()));
        };
        check("before the run");
        // The worst result a run can give: every node that shows a picture, at the tallest the slot goes, and every node a footer (#758).
        for (const QString &id : ids) {
            QVariantMap state{{"state", "cached"}, {"footer", QStringList{"Cached", "6.2 s"}}};
            if (shows(id))
                state.insert({{"thumbnail", "file:///x.png"}, {"thumbnailAspect", 3.0}});
            canvas.setRunState(id, state);
        }
        check("after the run");
        QVERIFY2(overlaps.isEmpty(), qPrintable(overlaps.join(QLatin1Char('\n'))));
    }
};

QTEST_MAIN(TestTemplateOverlap)
#include "test_template_overlap.moc"
