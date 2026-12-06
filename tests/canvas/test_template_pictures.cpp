// Not a check of the suite: the template pictures of fugue-workflows' bin/verify-templates. It skips unless
// FUGUE_PICTURES_TEMPLATES names a templates folder, then opens each template in the real window (Main.qml, offscreen), draws
// its graph fitted, with the bundled layout font and the dark look, and compares that with the golden.
//
//   FUGUE_PICTURES_OUT      where <id>.png (what the window drew) and <id>.json (the verdict) go
//   FUGUE_PICTURES_GOLDENS  the folder of <id>.png goldens and tolerances.json; none: every picture is "new"
//
// A golden is never written here: the caller copies a picture over once a person has looked at it. The software renderer draws,
// so a picture does not depend on a GPU; it does depend on Fugue's own QML and on the Qt version.

#include <QDir>
#include <QFile>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQuickStyle>
#include <QtTest>

#include "canvas/layout_font.h"
#include "workflow/readiness_sheet.h"
#include "canvas_app.h"

using namespace canvas_test;

namespace {

// A pixel differs when a channel is further off than `channel`; a picture has changed when more than `fraction` of its pixels
// differ, or its size does. tolerances.json overrides it for one template: {"<id>": {"channel": 24, "fraction": 0.00005}}.
struct Tolerance {
    int channel = 24;
    double fraction = 0.00005;
};

double differing(const QImage &a, const QImage &b, int channel) {
    qint64 count = 0;
    for (int y = 0; y < a.height(); ++y)
        for (int x = 0; x < a.width(); ++x) {
            const QRgb p = a.pixel(x, y), q = b.pixel(x, y);
            if (qAbs(qRed(p) - qRed(q)) > channel || qAbs(qGreen(p) - qGreen(q)) > channel || qAbs(qBlue(p) - qBlue(q)) > channel)
                ++count;
        }
    return double(count) / (qint64(a.width()) * a.height());
}

// The graph is drawn at this zoom (half size), so that titles, ports and values are legible and one world pixel is the same
// number of picture pixels in every template. The window takes the size the graph needs.
constexpr qreal kZoom = 0.5;
constexpr int kMargin = 40;
constexpr int kBadge = 100; // beyond the margin: the zoom badge and the canvas's edges stay out of the picture

// Every node and Frame of the open workflow, in world coordinates.
QRectF graphBounds(App &app) {
    QRectF bounds;
    const QHash<int, QByteArray> roles = app.model.nodes()->roleNames();
    for (int i = 0; i < app.model.nodes()->rowCount(); ++i) {
        const QModelIndex at = app.model.nodes()->index(i, 0);
        const auto value = [&](const char *role) { return app.model.nodes()->data(at, roles.key(role)).toDouble(); };
        bounds |= QRectF(value("posX"), value("posY"), value("nodeWidth"), value("nodeHeight"));
    }
    const QJsonArray frames = app.model.document().layout.value("frames").toArray();
    for (const QJsonValue &frame : frames) {
        const QJsonArray r = frame.toObject().value("rect").toArray();
        if (r.size() == 4)
            bounds |= QRectF(r[0].toDouble(), r[1].toDouble(), r[2].toDouble(), r[3].toDouble());
    }
    return bounds;
}

// Whether any picture in the window is still on its way.
bool loading(QQuickItem *from) {
    if (from->inherits("QQuickImageBase") && from->property("status").toInt() == 2) // Image.Loading
        return true;
    const QList<QQuickItem *> children = from->childItems();
    return std::any_of(children.begin(), children.end(), loading);
}

} // namespace

class TestTemplatePictures : public QObject {
    Q_OBJECT

    std::unique_ptr<fugue::LayoutFont> m_font;

private slots:
    void initTestCase() {
        if (qEnvironmentVariableIsEmpty("FUGUE_PICTURES_TEMPLATES"))
            QSKIP("set FUGUE_PICTURES_TEMPLATES (bin/verify-templates of fugue-workflows does)");
        QQuickStyle::setStyle("Material"); // as main() does
        m_font = std::make_unique<fugue::LayoutFont>();
        QCOMPARE(fugue::LayoutFont::error(), QString());
        qputenv("FUGUE_TEMPLATES", qgetenv("FUGUE_PICTURES_TEMPLATES"));
    }

    void picture_data() {
        QTest::addColumn<QString>("id");
        const QDir root(qEnvironmentVariable("FUGUE_PICTURES_TEMPLATES"));
        if (qEnvironmentVariableIsEmpty("FUGUE_PICTURES_TEMPLATES")) {
            QTest::newRow("skipped") << QString();
            return;
        }
        for (const QString &id : root.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name))
            if (QFile::exists(root.filePath(id + "/workflow.fugue")))
                QTest::newRow(qPrintable(id)) << id;
    }

    void picture() {
        QFETCH(QString, id);
        const QDir out(qEnvironmentVariable("FUGUE_PICTURES_OUT"));
        QVERIFY2(!qEnvironmentVariableIsEmpty("FUGUE_PICTURES_OUT") && out.mkpath("."), "set FUGUE_PICTURES_OUT to a folder");
        const QString file = QDir(qEnvironmentVariable("FUGUE_PICTURES_TEMPLATES")).absoluteFilePath(id + "/workflow.fugue");

        App app(load(R"({"fugue": 1, "graph": {"nodes": {}}})"), {}, Look{{}, 8, QStringLiteral("compact")});
        QVERIFY(app.open());
        app.window->resize(1600, 1000);
        QVERIFY(app.workflows.openPath(file));
        app.workflows.dismissPendingTrust();
        app.workflows.dismissNotice();
        app.model.select({});
        const QRectF bounds = graphBounds(app);
        QVERIFY(!bounds.isEmpty());
        const QSize picture(qCeil(bounds.width() * kZoom) + 2 * kMargin, qCeil(bounds.height() * kZoom) + 2 * kMargin);
        const QSize canvas = picture.expandedTo(QSize(1200, 700)) + QSize(2 * kBadge, 2 * kBadge);
        // The canvas is the window less its bars: the window follows until the canvas has the size.
        const auto sized = [&] {
            const QSize have = QSizeF(app.canvas->width(), app.canvas->height()).toSize();
            if (have != canvas)
                app.window->resize(app.window->size() + (canvas - have));
            return have == canvas;
        };
        QTRY_VERIFY(sized());
        // Settled: no Get ready sheet or banner over the graph (it opens by itself when a model is missing, once the files have
        // been looked at, and says how much disk is free), no picture loading, and the same pixels five times running.
        // Once settled it stays settled and `last` stays that picture: QTRY_VERIFY evaluates its expression again after it first
        // holds, and a window can change by then (a tooltip of the rail, 700 ms after the window shows under the pointer), which
        // failed a different template each full run (#955).
        QImage last;
        int same = 0;
        const auto settled = [&] {
            if (same >= 5)
                return true;
            if (app.workflows.readiness()->isOpen()) {
                app.workflows.readiness()->close();
                same = 0;
                return false;
            }
            app.workflows.dismissNotice();
            if (loading(app.window->contentItem())) {
                same = 0;
                return false;
            }
            app.model.moveView(bounds.center().x(), bounds.center().y(), kZoom);
            const QImage now = test_support::grab(app.window);
            same = now == last ? same + 1 : 0;
            last = now;
            return same >= 5;
        };
        QTRY_VERIFY_WITH_TIMEOUT(settled(), 15000);

        const QPoint middle = app.canvas->mapToScene(QPointF(app.canvas->width() / 2, app.canvas->height() / 2)).toPoint();
        const QImage shot = last.copy(QRect(middle - QPoint(picture.width() / 2, picture.height() / 2), picture))
                                .convertToFormat(QImage::Format_RGB32);
        QVERIFY(shot.save(out.filePath(id + ".png")));

        Tolerance tolerance;
        const QDir goldens(qEnvironmentVariable("FUGUE_PICTURES_GOLDENS"));
        const bool compare = !qEnvironmentVariableIsEmpty("FUGUE_PICTURES_GOLDENS");
        QFile overrides(goldens.filePath("tolerances.json"));
        if (compare && overrides.open(QIODevice::ReadOnly)) {
            const QJsonObject own = QJsonDocument::fromJson(overrides.readAll()).object().value(id).toObject();
            // Bounded: a checked folder's own file must not make every picture match.
            tolerance.channel = std::min(own.value("channel").toInt(tolerance.channel), 48);
            tolerance.fraction = std::min(own.value("fraction").toDouble(tolerance.fraction), 0.001);
        }
        QJsonObject verdict{{"channel", tolerance.channel}, {"fraction", tolerance.fraction}};
        QImage golden;
        if (!compare || !golden.load(goldens.filePath(id + ".png"))) {
            verdict.insert("status", "new");
        } else if (golden.size() != shot.size()) {
            verdict.insert("status", "changed");
            verdict.insert("why", QStringLiteral("size %1x%2, golden %3x%4").arg(shot.width()).arg(shot.height()).arg(golden.width()).arg(golden.height()));
        } else {
            const double changed = differing(shot, golden.convertToFormat(QImage::Format_RGB32), tolerance.channel);
            verdict.insert("differing", changed);
            verdict.insert("status", changed > tolerance.fraction ? "changed" : "match");
        }
        QFile report(out.filePath(id + ".json"));
        QVERIFY(report.open(QIODevice::WriteOnly));
        report.write(QJsonDocument(verdict).toJson(QJsonDocument::Compact));
    }
};

QTEST_MAIN(TestTemplatePictures)
#include "test_template_pictures.moc"
