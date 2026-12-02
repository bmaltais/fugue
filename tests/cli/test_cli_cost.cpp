// What a run will cost, through the command line (#403, spec 8.12): `fugue validate` says "Cost: $0.003" and carries `cost` in its
// JSON for a Generate Image routed to a fal.ai instance (its describe is local: no network is reached), and says nothing of cost for
// a workflow that runs only on this computer.
// Seam: the real `fugue` subprocess with a scratch HOME and a providers.json holding a made-up key.

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QtTest>

#include <vips/vips8>

#include "../test_paths.h"
#include "engine/vips.h"

class TestCliCost : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    QString path(const QString &name) const { return m_dir.filePath(name); }

    QByteArray fugue(const QStringList &args) const {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        for (const char *variable : {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME", "XDG_RUNTIME_DIR", "XDG_PICTURES_DIR", "TMPDIR",
                                     "FUGUE_HOME", "FUGUE_PROJECT", "FUGUE_BASE_XDG_CONFIG_HOME", "FUGUE_BASE_XDG_DATA_HOME", "FUGUE_BASE_XDG_STATE_HOME",
                                     "FUGUE_BASE_XDG_RUNTIME_DIR", "QT_QPA_PLATFORM", "DISPLAY", "WAYLAND_DISPLAY", "DBUS_SESSION_BUS_ADDRESS"})
            env.remove(QString::fromLatin1(variable));
        env.insert("HOME", path("home"));
        env.insert("FUGUE_HELPER", "");
        QProcess process;
        process.setProcessEnvironment(env);
        process.setWorkingDirectory(path("home/work"));
        process.start(fugueBinary(), args);
        if (!process.waitForFinished(60000)) {
            process.kill();
            process.waitForFinished();
        }
        return process.readAllStandardOutput();
    }

    void write(const QString &name, const QByteArray &text) const {
        QFile file(path(name));
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write(text);
        file.close();
    }

    QJsonObject data(const QString &flow) const { return QJsonDocument::fromJson(fugue({"validate", flow, "--json"})).object().value("data").toObject(); }

private slots:
    void init() {
        QVERIFY(m_dir.isValid());
        QVERIFY(QDir().mkpath(path("home/work")));
        QVERIFY(QDir().mkpath(path("home/.config/fugue")));
        write("home/.config/fugue/providers.json", R"({"providers": [{"name": "fal", "type": "fal", "key": "fal-test-key-0123456789abcdef"},
          {"name": "replicate", "type": "replicate", "key": "r8_test0123456789abcdef"},
          {"name": "gemini", "type": "gemini", "key": "AIza-test-0123456789abcdef"},
          {"name": "cloudflare", "type": "cloudflare", "key": "cf-test-token-0123456789abcdef", "account_id": "0123456789abcdef"}]})");
        QFile::setPermissions(path("home/.config/fugue/providers.json"), QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        write("home/work/paid.fugue", R"({"fugue": 1, "graph": {"nodes": {
          "g": {"type": "fugue/generate-image", "version": "1.1.0", "inputs": {"prompt": "a dot", "width": 1024, "height": 1536,
                "model": {"resource": "fugue/image-model", "name": "fal-ai/flux/dev"}}},
          "out": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "g.image"}}}}}})");
        write("home/work/local.fugue", R"({"fugue": 1, "graph": {"nodes": {
          "src": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "hello"}},
          "out": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "src.text"}}}}}})");
    }

    void validateSaysWhatAPaidNodeWouldCost() {
        // FLUX.1 [dev] on fal.ai at 1024 x 1536: 1.5 megapixels, billed as 2, at $0.025 (about: fal.ai says nothing of what a megapixel is).
        const QJsonObject paid = data("paid.fugue");
        const QJsonObject cost = paid.value("cost").toObject();
        QVERIFY2(paid.contains("cost"), "the JSON has no cost");
        QCOMPARE(cost.value("usd").toDouble(), 0.05);
        QCOMPARE(cost.value("nodes").toInt(), 1);
        QCOMPARE(cost.value("known").toInt(), 1);
        QVERIFY(!cost.value("at_least").toBool());
        QVERIFY(cost.value("approximate").toBool());
        QCOMPARE(cost.value("node_usd").toObject().value("g").toDouble(), 0.05);
        QVERIFY2(fugue({"validate", "paid.fugue"}).contains("Cost: about $0.05"), "the text has no cost line");
    }

    // Every paid node of the cases people run most, in one workflow: Generate Image with no size, with a size and from a start image, Edit
    // Image with one and with three pictures, on each vendor that offers it. `usd` is worked out by hand from the vendors' prices
    // (share/providers/*-models.json and the prices file of #403): megapixels at 1024 x 1024 pixels, a megapixel billed whole where
    // the vendor rounds up or does not say; `least` when something is billed that the price does not cover (input pictures on Gemini and
    // fal's edit, the default of Replicate's klein); `unknown` when no page names what the vendor makes.
private:
    struct Case {
        QString id, node, model;
        QJsonObject inputs;
        qint64 nano; // -1: cannot be priced
        bool least = false;
    };

    static QJsonObject picture(const QString &from) { return QJsonObject{{"from", from}}; }

private slots:

    void everyPaidNodeOfTheUsualCasesIsPricedByHandOrSaidToBeUnknown() {
        QVERIFY(fugue::initVips());
        vips::VImage::black(1000, 600).write_to_file(path("home/work/a.png").toUtf8().constData()); // fitted: 1344 x 768
        vips::VImage::black(1024, 1024).write_to_file(path("home/work/b.png").toUtf8().constData());
        vips::VImage::black(1500, 1000).write_to_file(path("home/work/c.png").toUtf8().constData()); // fitted: 1280 x 832, a little over a megapixel
        const QJsonObject three{{"images", QJsonArray{picture("la.image"), picture("lb.image"), picture("lc.image")}}};
        const QJsonObject one{{"images", QJsonArray{picture("la.image")}}};
        const QJsonObject start{{"image", picture("la.image")}};
        const auto sized = [](int w, int h) { return QJsonObject{{"width", w}, {"height", h}}; };
        const auto join = [](QJsonObject a, const QJsonObject &b) {
            for (auto it = b.begin(); it != b.end(); ++it)
                a.insert(it.key(), it.value());
            return a;
        };
        const QString generate = "fugue/generate-image", edit = "fugue/edit-image";
        const QList<Case> cases{
            // fal.ai: $0.025 per megapixel, rounded up; with no size sent its own landscape_4_3 (1024 x 768, one megapixel) is made.
            {"fal-dev-none", generate, "fal-ai/flux/dev", {}, 25000000},
            {"fal-dev-size", generate, "fal-ai/flux/dev", sized(1024, 1536), 50000000},
            {"fal-z-none", generate, "fal-ai/z-image/turbo", {}, 5000000},
            {"fal-kontext-1", edit, "fal-ai/flux-pro/kontext", one, 40000000},
            {"fal-kontext-3", edit, "fal-ai/flux-pro/kontext", three, 40000000},
            // The size follows the first picture (1344 x 768, one megapixel) and input pictures are not priced: at least.
            {"fal-klein-edit-1", edit, "fal-ai/flux-2/klein/4b/edit", one, 10000000, true},
            {"fal-klein-edit-3", edit, "fal-ai/flux-2/klein/4b/edit", three, 10000000, true},
            // Replicate: a fixed price per picture; klein is per output megapixel and bills input pictures it does not say how.
            {"rep-schnell-none", generate, "black-forest-labs/flux-schnell", {}, 3000000},
            {"rep-qwen-none", generate, "qwen/qwen-image", {}, 25000000},
            {"rep-kontext-1", edit, "black-forest-labs/flux-kontext-dev", one, 25000000},
            {"rep-qwen-edit-3", edit, "qwen/qwen-image-edit", three, 30000000},
            {"rep-klein-none", generate, "black-forest-labs/flux-2-klein-4b", {}, -1},
            {"rep-klein-size", generate, "black-forest-labs/flux-2-klein-4b", sized(1024, 1024), 1000000},
            // With a picture in, no count of megapixels is sent (the aspect follows the picture) and the vendor's own size applies: no page names it.
            {"rep-klein-start", generate, "black-forest-labs/flux-2-klein-4b", start, -1},
            {"rep-klein-edit-3", edit, "black-forest-labs/flux-2-klein-4b", three, -1},
            // Gemini: a price per size tier, 1K by default for the Gemini 3 models; the prompt (and a picture that goes in) is billed by tokens on top: always at least.
            {"gem-pro-none", generate, "gemini-3-pro-image", {}, 134000000, true},
            {"gem-pro-2k", generate, "gemini-3-pro-image", sized(2048, 2048), 134000000, true},
            {"gem-pro-4k", generate, "gemini-3-pro-image", sized(4096, 4096), 240000000, true},
            {"gem-pro-start", generate, "gemini-3-pro-image", start, 134000000, true},
            {"gem-pro-edit-1", edit, "gemini-3-pro-image", one, 134000000, true},
            {"gem-pro-edit-3", edit, "gemini-3-pro-image", three, 134000000, true},
            {"gem-flash-none", generate, "gemini-3.1-flash-image", {}, 67000000, true},
            {"gem-21-none", generate, "gemini-nano-banana-2.1", {}, -1},
            {"gem-21-4k", generate, "gemini-nano-banana-2.1", sized(4096, 4096), 113000000, true},
            {"gem-25-none", generate, "gemini-2.5-flash-image", {}, 39000000, true},
            // Cloudflare: 9B is $0.015 the first megapixel, $0.002 each after and $0.002 an input megapixel; every picture goes within
            // 511 x 511 (a quarter of a megapixel, billed as one); a side is held to 256..1920 (2048 x 2560 is made 1920 x 1920: 3.5 megapixels, billed 4, not 5).
            {"cf-9b-none", generate, "@cf/black-forest-labs/flux-2-klein-9b", {}, -1},
            {"cf-9b-size", generate, "@cf/black-forest-labs/flux-2-klein-9b", sized(1024, 1024), 15000000},
            {"cf-9b-clamped", generate, "@cf/black-forest-labs/flux-2-klein-9b", sized(2048, 2560), 21000000},
            {"cf-9b-start", generate, "@cf/black-forest-labs/flux-2-klein-9b", start, 17000000},
            {"cf-9b-edit-1", edit, "@cf/black-forest-labs/flux-2-klein-9b", one, 17000000},
            {"cf-9b-edit-3", edit, "@cf/black-forest-labs/flux-2-klein-9b", three, 21000000},
            {"cf-4b-start", generate, "@cf/black-forest-labs/flux-2-klein-4b", start, 1436000},
            {"cf-4b-edit-3", edit, "@cf/black-forest-labs/flux-2-klein-4b", three, 1908000},
            {"cf-dev-edit-1", edit, "@cf/black-forest-labs/flux-2-dev", one, 40000000, true},
            // FLUX.1 schnell: four 512 tiles at $0.0000528 and the 4 steps it is sent at $0.0001056.
            {"cf-schnell-none", generate, "@cf/black-forest-labs/flux-1-schnell", {}, 633600},
        };
        QJsonObject nodes{{"la", QJsonObject{{"type", "fugue/load-image"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"file", "a.png"}}}}},
                          {"lb", QJsonObject{{"type", "fugue/load-image"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"file", "b.png"}}}}},
                          {"lc", QJsonObject{{"type", "fugue/load-image"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"file", "c.png"}}}}}};
        for (const Case &c : cases) {
            QJsonObject inputs = join(c.inputs, QJsonObject{{"model", QJsonObject{{"resource", "fugue/image-model"}, {"name", c.model}}}});
            inputs.insert(c.node == generate ? "prompt" : "instruction", "a dot");
            nodes.insert(c.id, QJsonObject{{"type", c.node}, {"version", c.node == generate ? "1.1.0" : "1.0.0"}, {"inputs", inputs}});
            nodes.insert("out-" + c.id, QJsonObject{{"type", "fugue/preview"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"value", picture(c.id + ".image")}}}});
        }
        write("home/work/matrix.fugue", QJsonDocument(QJsonObject{{"fugue", 1}, {"graph", QJsonObject{{"nodes", nodes}}}}).toJson());
        const QJsonObject cost = data("matrix.fugue").value("cost").toObject();
        const QJsonObject each = cost.value("node_usd").toObject();
        QStringList unknown, least;
        for (const QJsonValue &id : cost.value("unknown").toArray())
            unknown << id.toString();
        for (const QJsonValue &id : cost.value("inputs_unpriced").toArray())
            least << id.toString();
        QStringList wrong; // every case is told, not only the first that fails
        for (const Case &c : cases) {
            if (c.nano < 0) {
                if (!unknown.contains(c.id))
                    wrong << c.id + " was priced, but no page names what the vendor makes";
            } else if (!each.contains(c.id)) {
                wrong << c.id + " has no price";
            } else if (const qint64 got = qRound64(each.value(c.id).toDouble() * 1e9); got != c.nano) {
                wrong << QStringLiteral("%1 costs %2 nano-dollars, not %3").arg(c.id).arg(got).arg(c.nano);
            } else if (least.contains(c.id) != c.least) {
                wrong << c.id + (c.least ? " is not \"at least\"" : " is \"at least\"");
            }
        }
        QVERIFY2(wrong.isEmpty(), qPrintable("\n" + wrong.join("\n")));
        QCOMPARE(unknown.size(), 5); // klein on Replicate with no size and with a picture (3); Cloudflare 9B with no size; Nano Banana 2.1 with no size
    }

    // The size a service makes is its own: Replicate's FLUX schnell is asked for 8192 x 8192 and makes another size, so a check downstream cannot say
    // that Upscale Image x4 of it is past 16384 on a side. The node says no size before a run, and says nothing of the sort.
    void aSizeAskedForIsNoSizeForTheCheckDownstream() {
        write("home/work/asked.fugue", R"({"fugue": 1, "graph": {"nodes": {
          "g": {"type": "fugue/generate-image", "version": "1.1.0", "inputs": {"prompt": "a dot", "width": 8192, "height": 8192,
                "model": {"resource": "fugue/image-model", "name": "black-forest-labs/flux-schnell"}}},
          "up": {"type": "fugue/upscale-image", "version": "1.0.0", "inputs": {"image": {"from": "g.image"}, "scale": 4}},
          "out": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "up.image"}}}}}})");
        const QJsonObject report = QJsonDocument::fromJson(fugue({"validate", "asked.fugue", "--json"})).object();
        QVERIFY2(report.value("warnings").toArray().isEmpty(), qPrintable(QJsonDocument(report.value("warnings").toArray()).toJson()));
        const QJsonObject data = report.value("data").toObject();
        QVERIFY(!data.value("nodes").toObject().value("g").toObject().contains("sizes")); // the node says no size
        QCOMPARE(data.value("cost").toObject().value("usd").toDouble(), 0.003); // the price of a picture on Replicate, whatever its size
    }

    void aWorkflowThatStaysOnThisComputerHasNoCost() {
        QVERIFY(!data("local.fugue").contains("cost"));
        QVERIFY(!fugue({"validate", "local.fugue"}).contains("Cost"));
    }
};

QTEST_GUILESS_MAIN(TestCliCost)
#include "test_cli_cost.moc"
