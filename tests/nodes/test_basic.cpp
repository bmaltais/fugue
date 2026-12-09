// The basic nodes (spec 14.1): Text, Number, Seed, Boolean, Load Image, Save Image, Preview, and the small text nodes (Number to Text, Text to Number,
// Replace Text, Text Contains, Save Text).
//
// Seam: a workflow document run through the real scheduler (runGraph) with the
// built-in node types and kernels, as the CLI worker does; media files are read
// back from disk, and the embedded workflow is read out of the written file by a
// chunk parser of this test's own. The real `fugue` binary is driven in
// test_basic_cli.cpp.

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QtEndian>
#include <QtTest>

#include <vips/vips8>

#include "engine/compiler.h"
#include "engine/document.h"
#include "engine/file_hashes.h"
#include "engine/media.h"
#include "engine/registry.h"
#include "engine/result_cache.h"
#include "engine/run_folder.h"
#include "engine/scheduler.h"
#include "nodes/builtin.h"
#include "nodes/save_files.h"

using namespace fugue;
using fugue::nodes::expandSaveName;
using fugue::nodes::modelLabel;

namespace {

QJsonObject json(const QByteArray &text) {
    QByteArray bytes(text);
    bytes.replace('\'', '"');
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(bytes, &error);
    if (!document.isObject())
        qFatal("bad test JSON: %s in %s", qPrintable(error.errorString()), text.constData());
    return document.object();
}

// The text of the PNG's iTXt chunk keyed `fugue`, read by walking the chunks here; null when
// there is none. A tEXt chunk does not count.
QByteArray pngWorkflowText(const QString &file) {
    QFile in(file);
    if (!in.open(QIODevice::ReadOnly))
        return {};
    const QByteArray bytes = in.readAll();
    qsizetype at = 8;
    while (at + 12 <= bytes.size()) {
        const quint32 length = qFromBigEndian<quint32>(bytes.constData() + at);
        if (bytes.mid(at + 4, 4) == "iTXt" && bytes.mid(at + 8, 6) == QByteArray("fugue\0", 6))
            return bytes.mid(at + 8 + 10, length - 10);
        at += 12 + length;
    }
    return {};
}

// The XMP packet's fugue:workflow text of a WebP file, unescaped; null when there is none.
QByteArray webpWorkflowText(const QString &file) {
    QFile in(file);
    if (!in.open(QIODevice::ReadOnly))
        return {};
    const QByteArray bytes = in.readAll();
    qsizetype at = 12;
    while (at + 8 <= bytes.size()) {
        const quint32 length = qFromLittleEndian<quint32>(bytes.constData() + at + 4);
        if (bytes.mid(at, 4) == "XMP ") {
            const QRegularExpression tag("<fugue:workflow>(.*)</fugue:workflow>", QRegularExpression::DotMatchesEverythingOption);
            QString text = tag.match(QString::fromUtf8(bytes.mid(at + 8, length))).captured(1);
            text.replace("&lt;", "<").replace("&gt;", ">").replace("&amp;", "&");
            return text.toUtf8();
        }
        at += 8 + length + (length & 1);
    }
    return {};
}

QJsonObject parsed(const QByteArray &text) {
    return QJsonDocument::fromJson(text).object();
}

struct Ran {
    RunOutcome outcome;
    QList<QJsonObject> events;
    QJsonObject state;
    QString error; // the first error, for a failure message
};

} // namespace

class TestBasic : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    Registry m_registry;
    Kernels m_kernels;
    std::unique_ptr<FileHashes> m_hashes;
    std::unique_ptr<ResultCache> m_cache;

    QString path(const QString &name) const { return m_dir.filePath(name); }

    // Runs a document given as JSON text; a node without a version gets 1.0.0. Without
    // `fromDocument` the run gets only the compiled graph, as `fugue run compiled.json` does.
    Ran run(const QByteArray &nodes, const QJsonObject &layout = {}, bool fromDocument = true) {
        QJsonObject nodeObject = json(nodes);
        for (auto it = nodeObject.begin(); it != nodeObject.end(); ++it) {
            QJsonObject node = it.value().toObject();
            node.insert("version", "1.0.0");
            it.value() = node;
        }
        QJsonObject documentJson{{"fugue", 1}, {"graph", QJsonObject{{"nodes", nodeObject}}}};
        if (!layout.isEmpty())
            documentJson.insert("layout", layout);
        const Result<Document> document = Document::fromJson(documentJson);
        if (!document)
            qFatal("bad test document");
        const Compilation compiled = compile(*document, m_registry);
        Ran ran;
        if (!compiled.ok()) {
            ran.error = compiled.errors().value(0).message;
            return ran;
        }
        const auto made = RunFolder::create(path("runs"));
        if (!made)
            qFatal("no run folder");
        RunEnvironment environment;
        environment.registry = &m_registry;
        environment.kernels = &m_kernels;
        environment.cache = m_cache.get();
        environment.hashes = m_hashes.get();
        RunOptions options;
        if (fromDocument)
            options.document = document->toJson();
        ran.outcome = runGraph(*compiled, *made, environment, options);
        ran.events = made->events();
        ran.state = made->state();
        for (const Error &error : std::as_const(ran.outcome.errors))
            if (error.severity == Error::Severity::Error) {
                ran.error = error.code + ": " + error.message;
                break;
            }
        return ran;
    }

    // A solid-colour PNG fixture, made by libvips; returns its path.
    QString makePng(const QString &name, int width, int height) {
        const vips::VImage image = vips::VImage::black(width, height, vips::VImage::option()->set("bands", 3)) + 100;
        const Result<MediaHandle> handle = MediaHandle::fromImage(image.cast(VIPS_FORMAT_UCHAR));
        if (!handle)
            qFatal("fixture image");
        const Result<MediaHandle> saved = handle->saved(path("fixtures"), name, *m_hashes);
        if (!saved)
            qFatal("fixture save");
        return saved->path();
    }

    static QList<QJsonObject> eventsOf(const Ran &ran, const QString &kind, const QString &node) {
        QList<QJsonObject> found;
        for (const QJsonObject &event : ran.events)
            if (event.value("event").toString() == kind && event.value("node").toString() == node)
                found.append(event);
        return found;
    }

private slots:
    void initTestCase() {
        QVERIFY(m_dir.isValid());
        nodes::addBuiltinNodeTypes(m_registry);
        nodes::addBuiltinKernels(m_kernels);
        m_hashes = std::make_unique<FileHashes>(path("hashes.json"));
        m_cache = std::make_unique<ResultCache>(path("results"));
    }

    void previewReportsItsValueInTheRunEvents() {
        const Ran ran = run("{'t': {'type': 'fugue/text', 'inputs': {'text': 'shown text'}},"
                            " 'p': {'type': 'fugue/preview', 'inputs': {'value': {'from': 't.text'}}}}");
        QVERIFY2(ran.error.isEmpty(), qPrintable(ran.error));
        const QList<QJsonObject> done = eventsOf(ran, "node.done", "p");
        QCOMPARE(done.size(), 1);
        QCOMPARE(done.first().value("shown").toObject().value("value").toString(), QString("shown text"));
        // run.json carries it too, so `runs status` needs no replay.
        QCOMPARE(ran.state.value("nodes").toObject().value("p").toObject().value("shown").toObject().value("value").toString(),
                 QString("shown text"));
    }

    void aCachedPreviewStillShowsItsValue() {
        const QByteArray nodes = "{'t': {'type': 'fugue/text', 'inputs': {'text': 'cached shown'}},"
                                 " 'p': {'type': 'fugue/preview', 'inputs': {'value': {'from': 't.text'}}}}";
        run(nodes);
        const Ran again = run(nodes);
        const QList<QJsonObject> cached = eventsOf(again, "node.cached", "p");
        QCOMPARE(cached.size(), 1);
        QCOMPARE(cached.first().value("shown").toObject().value("value").toString(), QString("cached shown"));
    }

    void previewShowsANumberAndAnImage() {
        const QString file = makePng("pv", 6, 4);
        const Ran ran = run(QByteArray("{'l': {'type': 'fugue/load-image', 'inputs': {'file': '") + file.toUtf8() + "'}},"
                            " 'w': {'type': 'fugue/preview', 'inputs': {'value': {'from': 'l.width'}}},"
                            " 'i': {'type': 'fugue/preview', 'inputs': {'value': {'from': 'l.image'}}}}");
        QVERIFY2(ran.error.isEmpty(), qPrintable(ran.error));
        QCOMPARE(eventsOf(ran, "node.done", "w").first().value("shown").toObject().value("value").toInt(), 6);
        const QJsonObject image = eventsOf(ran, "node.done", "i").first().value("shown").toObject().value("value").toObject();
        QCOMPARE(image.value("type").toString(), QString("image"));
        QCOMPARE(image.value("path").toString(), file);
    }

    // Seed (ComfyUI's seed primitive): a randomized seed is drawn once per run, recorded as a Sampler's is, and the same
    // number reaches every node it is linked to; the next run draws a new one.
    void aRandomSeedNodeHandsOneRecordedSeedToEveryLink() {
        const QByteArray nodes = "{'s': {'type': 'fugue/seed', 'inputs': {'seed': {'auto': 'random'}}},"
                                 " 'a': {'type': 'fugue/preview', 'inputs': {'value': {'from': 's.seed'}}},"
                                 " 'b': {'type': 'fugue/preview', 'inputs': {'value': {'from': 's.seed'}}}}";
        const auto shown = [](const Ran &ran, const QString &node) {
            return eventsOf(ran, "node.done", node).value(0).value("shown").toObject().value("value").toInteger(-1);
        };
        const Ran first = run(nodes);
        QVERIFY2(first.error.isEmpty(), qPrintable(first.error));
        const qint64 drawn = first.state.value("auto").toObject().value("s").toObject().value("seed").toInteger(-1);
        QVERIFY(drawn >= 0);
        QCOMPARE(shown(first, "a"), drawn);
        QCOMPARE(shown(first, "b"), drawn);
        const Ran second = run(nodes);
        QVERIFY2(second.error.isEmpty(), qPrintable(second.error));
        QVERIFY(shown(second, "a") != drawn);
    }

    // The small value and text nodes (spec 14.2), each through the scheduler with one node and its inputs.
    // The node's `port` goes to a Preview, which is what makes a run reach it.
    Ran runOne(const QString &type, const QString &inputs, const QString &port) {
        return run(("{'n': {'type': '" + type + "', 'inputs': " + inputs + "}, 'p': {'type': 'fugue/preview', 'inputs': {'value': {'from': 'n." + port + "'}}}}").toUtf8());
    }
    static Error firstError(const Ran &ran) { return ran.outcome.errors.value(0); }
    static QJsonValue shownOf(const Ran &ran) {
        // A Preview that shows what an earlier test already showed is a cache hit.
        const QList<QJsonObject> events = eventsOf(ran, "node.done", "p") + eventsOf(ran, "node.cached", "p");
        return events.value(0).value("shown").toObject().value("value");
    }

    void booleanHandsOnItsValue() {
        const Ran on = runOne("fugue/boolean", "{'value': true}", "value");
        QVERIFY2(on.error.isEmpty(), qPrintable(on.error));
        QVERIFY(shownOf(on).isBool());
        QCOMPARE(shownOf(on).toBool(), true);
        QCOMPARE(shownOf(runOne("fugue/boolean", "{'value': false}", "value")).toBool(true), false);
    }

    void numberToTextIsShortestUnlessDecimalsAreSet() {
        const auto text = [this](const QString &value, int decimals) {
            return shownOf(runOne("fugue/number-to-text", QString("{'value': %1, 'decimals': %2}").arg(value).arg(decimals), "text")).toString();
        };
        QCOMPARE(text("7", -1), QString("7"));
        QCOMPARE(text("0.25", -1), QString("0.25"));
        QCOMPARE(text("-3", -1), QString("-3"));
        QCOMPARE(text("1234567890123", -1), QString("1234567890123"));
        QCOMPARE(text("0.5", 2), QString("0.50"));
        QCOMPARE(text("2.567", 0), QString("3"));
    }

    void textToNumberReadsNumbersAndNamesWhatIsNot() {
        const auto number = [this](const QString &text) { return runOne("fugue/text-to-number", "{'text': '" + text + "'}", "value"); };
        QCOMPARE(shownOf(number("  -0.5 ")).toDouble(), -0.5);
        QCOMPARE(shownOf(number("1e3")).toDouble(), 1000.0);
        for (const QString bad : {"abc", "", "1,5", "inf", "12 px"}) {
            const Ran ran = number(bad);
            QVERIFY2(ran.error.startsWith("input_invalid"), qPrintable(bad + ": " + ran.error));
            QVERIFY(ran.error.contains("is not a number"));
        }
        const Error error = firstError(number("abc"));
        QCOMPARE(error.input, QString("text"));
    }

    void replaceTextIsPlainUnlessRegexIsOn() {
        const auto replaced = [this](const QString &find, const QString &with, bool regex) {
            return shownOf(runOne("fugue/replace-text", QString("{'text': 'a.b a.b Ab', 'find': '%1', 'replace': '%2', 'regex': %3}")
                                                             .arg(find, with, regex ? "true" : "false"), "text"))
                .toString();
        };
        QCOMPARE(replaced("a.b", "X", false), QString("X X Ab"));
        QCOMPARE(replaced("a.b", "X", true), QString("X X Ab")); // . matches the dot here too
        QCOMPARE(replaced("[ab]", "-", false), QString("a.b a.b Ab"));
        QCOMPARE(replaced("[ab]", "-", true), QString("-.- -.- A-"));
        QCOMPARE(replaced("(a)\\\\.(b)", "\\\\2\\\\1", true), QString("ba ba Ab"));
        QCOMPARE(replaced("", "X", false), QString("a.b a.b Ab")); // an empty Find finds nothing
        QCOMPARE(replaced("a.b", "", false), QString("  Ab"));
        const Ran bad = runOne("fugue/replace-text", "{'text': 'x', 'find': '(', 'regex': true}", "text");
        QVERIFY(bad.error.startsWith("input_invalid"));
        QCOMPARE(firstError(bad).input, QString("find"));
        // Not an error while Regex is off.
        QVERIFY(runOne("fugue/replace-text", "{'text': 'x', 'find': '(', 'regex': false}", "text").error.isEmpty());
    }

    void textContainsAnswersABooleanWithOrWithoutCase() {
        const auto contains = [this](const QString &find, bool matchCase) {
            return shownOf(runOne("fugue/text-contains", QString("{'text': 'A red Cat', 'find': '%1', 'case_sensitive': %2}")
                                                              .arg(find, matchCase ? "true" : "false"), "result"));
        };
        QVERIFY(contains("red", true).isBool());
        QCOMPARE(contains("red", true).toBool(), true);
        QCOMPARE(contains("cat", true).toBool(), false);
        QCOMPARE(contains("cat", false).toBool(), true);
        QCOMPARE(contains("dog", false).toBool(), false);
    }

    // Save Text takes Save Image's name and folder rules: tokens and subfolders, and a name already taken gets the next number.
    void saveTextWritesUnderTheNamesTheSaveNodesShare() {
        const QString folder = path("texts");
        const QByteArray save = "'type': 'fugue/save-text', 'inputs': {'name': 'sub/note', 'folder': '" + folder.toUtf8() + "', 'text': ";
        const Ran ran = run("{'a': {" + save + "'one'}}, 'b': {" + save + "'two é'}}}");
        QVERIFY2(ran.error.isEmpty(), qPrintable(ran.error));
        QStringList written;
        for (const QString node : {"a", "b"})
            written << ran.outcome.outputs.value(node).value("path").text();
        written.sort();
        QCOMPARE(written, (QStringList{folder + "/sub/note-2.txt", folder + "/sub/note.txt"}));
        QStringList contents;
        for (const QString &file : written) {
            QFile in(file);
            QVERIFY(in.open(QIODevice::ReadOnly));
            contents << QString::fromUtf8(in.readAll());
        }
        contents.sort();
        QCOMPARE(contents, (QStringList{"one", "two é"}));
        // A name that cannot be a file name is told before a run, as Save Image's is.
        const Ran bad = run("{'a': {'type': 'fugue/save-text', 'inputs': {'name': '../x', 'folder': '" + folder.toUtf8() + "', 'text': 'x'}}}");
        QVERIFY(bad.error.startsWith("node_failed"));
    }

    void loadImageGivesTheImageAndItsSize() {
        const QString file = makePng("load", 7, 5);
        const Ran ran = run(QByteArray("{'l': {'type': 'fugue/load-image', 'inputs': {'file': '") + file.toUtf8() + "'}},"
                            " 'p': {'type': 'fugue/preview', 'inputs': {'value': {'from': 'l.image'}}}}");
        QVERIFY2(ran.error.isEmpty(), qPrintable(ran.error));
        const Values out = ran.outcome.outputs.value("l");
        QCOMPARE(out.value("width").number(), 7.0);
        QCOMPARE(out.value("height").number(), 5.0);
        QVERIFY(out.value("image").isMedia());
        QCOMPARE(out.value("image").media().hash(), m_hashes->hash(file));
    }

    void loadImageIsKeyedByContentNotPath() {
        const QString first = makePng("same-a", 3, 3);
        const QString second = path("fixtures/same-b.png");
        QVERIFY(QFile::copy(first, second));
        auto flow = [](const QString &file) {
            return QByteArray("{'l': {'type': 'fugue/load-image', 'inputs': {'file': '") + file.toUtf8() + "'}},"
                   " 'p': {'type': 'fugue/preview', 'inputs': {'value': {'from': 'l.width'}}}}";
        };
        QVERIFY(run(flow(first)).outcome.ran.contains("l"));
        // Another path, same bytes: a hit, so the kernel does not run.
        const Ran again = run(flow(second));
        QVERIFY2(again.error.isEmpty(), qPrintable(again.error));
        QVERIFY(!again.outcome.ran.contains("l"));
        // Same path, other bytes: it runs again.
        QVERIFY(QFile::remove(second));
        const QString changed = makePng("same-b", 4, 4);
        QCOMPARE(changed, second);
        QVERIFY(run(flow(second)).outcome.ran.contains("l"));
    }

    // A painted mask (Load Image's `mask` input) is read by path and keyed by its content, as the picture is
    // (#174): the same bytes under another path are a hit, other bytes under the same path a miss.
    void loadImageMaskIsKeyedByItsContent() {
        const QString file = makePng("masked", 4, 4);
        const auto grayPng = [&](const QString &name, double level) {
            const QString where = path("fixtures/" + name);
            (vips::VImage::black(4, 4) + level).cast(VIPS_FORMAT_UCHAR).write_to_file(where.toUtf8().constData());
            return where;
        };
        const auto flow = [&](const QString &mask) {
            return QByteArray("{'l': {'type': 'fugue/load-image', 'inputs': {'file': '") + file.toUtf8() + "', 'mask': '" + mask.toUtf8()
                   + "'}}, 'p': {'type': 'fugue/preview', 'inputs': {'value': {'from': 'l.mask'}}}}";
        };
        const QString first = grayPng("mask-a.png", 255);
        const Ran made = run(flow(first));
        QVERIFY2(made.error.isEmpty(), qPrintable(made.error));
        QVERIFY(made.outcome.ran.contains("l"));
        QVERIFY(made.outcome.outputs.value("l").value("mask").isMedia());
        const QString copy = path("fixtures/mask-copy.png");
        QVERIFY(QFile::copy(first, copy));
        QVERIFY(!run(flow(copy)).outcome.ran.contains("l"));
        QVERIFY(QFile::remove(copy));
        grayPng("mask-copy.png", 100);
        QVERIFY(run(flow(copy)).outcome.ran.contains("l"));
    }

    // "~/..." is the home folder, and the file there is keyed by its content like any other:
    // the same file by its absolute path is a hit, other bytes under the same "~" path a miss.
    void loadImageUnderHomeIsKeyedByContent() {
        const QByteArray home = qgetenv("HOME");
        QVERIFY(QDir().mkpath(path("home")));
        qputenv("HOME", path("home").toUtf8());
        auto restore = qScopeGuard([&] { qputenv("HOME", home); });
        const QString file = path("home/tilde.png");
        QVERIFY(QFile::copy(makePng("tilde-a", 13, 3), file));
        auto flow = [](const QString &where) {
            return QByteArray("{'l': {'type': 'fugue/load-image', 'inputs': {'file': '") + where.toUtf8() + "'}},"
                   " 'p': {'type': 'fugue/preview', 'inputs': {'value': {'from': 'l.width'}}}}";
        };
        const Ran first = run(flow(file));
        QVERIFY2(first.error.isEmpty(), qPrintable(first.error));
        QVERIFY(first.outcome.ran.contains("l"));
        const Ran tilde = run(flow("~/tilde.png"));
        QVERIFY2(tilde.error.isEmpty(), qPrintable(tilde.error));
        QVERIFY2(!tilde.outcome.ran.contains("l"), "the same file under ~ was not a cache hit");
        // Other bytes at the same path: not the cached result.
        QVERIFY(QFile::remove(file));
        QVERIFY(QFile::copy(makePng("tilde-b", 15, 5), file));
        const Ran changed = run(flow("~/tilde.png"));
        QVERIFY2(changed.error.isEmpty(), qPrintable(changed.error));
        QVERIFY(changed.outcome.ran.contains("l"));
        QCOMPARE(changed.outcome.outputs.value("l").value("width").number(), 15.0);
    }

    // A photo with an EXIF orientation is upright everywhere (as Fantasi's prepareBase): Load
    // Image reports the size it is seen at, and Save Image writes it that way up.
    void aRotatedPhotoIsUprightWhenLoadedAndSaved() {
        QVERIFY(QDir().mkpath(path("fixtures")));
        const QString photo = path("fixtures/turned.jpg");
        vips::VImage pixels = (vips::VImage::black(18, 6, vips::VImage::option()->set("bands", 3)) + 90).cast(VIPS_FORMAT_UCHAR).copy();
        pixels.set("orientation", 6); // to be turned 90 degrees clockwise when shown
        pixels.jpegsave(photo.toUtf8().constData());
        const Ran ran = run(QByteArray("{'l': {'type': 'fugue/load-image', 'inputs': {'file': '") + photo.toUtf8() + "'}},"
                            " 's': {'type': 'fugue/save-image', 'inputs': {'image': {'from': 'l.image'}, 'name': 'upright',"
                            " 'embed': 'none', 'folder': '" + outDir().toUtf8() + "'}}}");
        QVERIFY2(ran.error.isEmpty(), qPrintable(ran.error));
        const Values loaded = ran.outcome.outputs.value("l");
        QCOMPARE(loaded.value("width").number(), 6.0);
        QCOMPARE(loaded.value("height").number(), 18.0);
        QCOMPARE(loaded.value("image").media().width(), 6);
        const vips::VImage saved = vips::VImage::new_from_file((outDir() + "/upright.png").toUtf8().constData());
        QCOMPARE(saved.width(), 6);
        QCOMPARE(saved.height(), 18);
        QVERIFY(saved.get_typeof("orientation") == 0 || saved.get_int("orientation") == 1);
    }

    // --- Save Image ---

    // load -> save, with the given inputs of the save node (JSON object text without braces).
    QByteArray saveFlow(const QString &source, const QString &saveInputs) {
        return QByteArray("{'l': {'type': 'fugue/load-image', 'inputs': {'file': '") + source.toUtf8() + "'}},"
               " 't': {'type': 'fugue/text', 'inputs': {'text': 'a secret prompt'}},"
               " 'p': {'type': 'fugue/preview', 'inputs': {'value': {'from': 't.text'}}},"
               " 's': {'type': 'fugue/save-image', 'inputs': {'image': {'from': 'l.image'}, " + saveInputs.toUtf8() + "}}}";
    }

    QString outDir() { return path("out"); }

    void saveImageWritesAPngWithTheWorkflowEmbedded() {
        const QString source = makePng("src-full", 8, 6);
        const QJsonObject layout = json("{'nodes': {'l': {'pos': [10, 20]}}}");
        const Ran ran = run(saveFlow(source, "'name': 'fox', 'folder': '" + outDir() + "'"), layout);
        QVERIFY2(ran.error.isEmpty(), qPrintable(ran.error));
        const QString file = outDir() + "/fox.png";
        QVERIFY(QFileInfo::exists(file));
        // The output is the written file, with its size.
        const QJsonObject written = ran.outcome.outputs.value("s").value("file").media().toJson();
        QCOMPARE(written.value("path").toString(), file);
        QCOMPARE(written.value("width").toInt(), 8);

        const QByteArray text = pngWorkflowText(file);
        QVERIFY2(!text.isEmpty(), "no iTXt chunk keyed fugue");
        const QJsonObject workflow = parsed(text);
        QCOMPARE(workflow.value("fugue").toInt(), 1);
        // The graph, as it was run, and the layout.
        const QJsonObject nodes = workflow.value("graph").toObject().value("nodes").toObject();
        QCOMPARE(nodes.value("t").toObject().value("inputs").toObject().value("text").toString(), QString("a secret prompt"));
        QCOMPARE(workflow.value("layout").toObject().value("nodes").toObject().value("l").toObject().value("pos").toArray().at(0).toInt(), 10);
        // Absolute local paths are gone: the loaded file is a bare name, and the folder too.
        QCOMPARE(nodes.value("l").toObject().value("inputs").toObject().value("file").toString(), QString("src-full.png"));
        QCOMPARE(nodes.value("s").toObject().value("inputs").toObject().value("folder").toString(), QString("out"));
        QVERIFY2(!text.contains(m_dir.path().toUtf8()), "a local path was embedded");
        // The run section exists (it holds what was used; nothing here was randomized).
        QVERIFY(workflow.contains("run"));
    }

    // A path typed in a Text node that feeds Load Image's file is still a local path (11.7).
    void aPathLinkedFromATextNodeIsNotEmbedded() {
        const QString source = makePng("src-linked", 6, 3);
        const Ran ran = run(QByteArray("{'t': {'type': 'fugue/text', 'inputs': {'text': '") + source.toUtf8() + "'}},"
                            " 'l': {'type': 'fugue/load-image', 'inputs': {'file': {'from': 't.text'}}},"
                            " 's': {'type': 'fugue/save-image', 'inputs': {'image': {'from': 'l.image'}, 'name': 'linked',"
                            " 'folder': '" + outDir().toUtf8() + "'}}}");
        QVERIFY2(ran.error.isEmpty(), qPrintable(ran.error));
        const QByteArray text = pngWorkflowText(outDir() + "/linked.png");
        QVERIFY(!text.isEmpty());
        QVERIFY2(!text.contains(m_dir.path().toUtf8()), text.constData());
        const QJsonObject nodes = parsed(text).value("graph").toObject().value("nodes").toObject();
        QCOMPARE(nodes.value("t").toObject().value("inputs").toObject().value("text").toString(), QString("src-linked.png"));
    }

    // The folder is trimmed before it is used, and before it is judged a local path.
    void aFolderWithSpacesAroundItIsNotEmbedded() {
        const QString source = makePng("src-spaced", 5, 3);
        const Ran ran = run(saveFlow(source, "'name': 'spaced', 'folder': '  " + outDir() + " '"));
        QVERIFY2(ran.error.isEmpty(), qPrintable(ran.error));
        const QByteArray text = pngWorkflowText(outDir() + "/spaced.png");
        QVERIFY(!text.isEmpty());
        QVERIFY2(!text.contains(m_dir.path().toUtf8()), text.constData());
    }

    void embedNoPromptsBlanksTheTextButKeepsTheGraph() {
        const QString source = makePng("src-np", 4, 4);
        const Ran ran = run(saveFlow(source, "'name': 'np', 'embed': 'no-prompts', 'folder': '" + outDir() + "'"));
        QVERIFY2(ran.error.isEmpty(), qPrintable(ran.error));
        const QByteArray text = pngWorkflowText(outDir() + "/np.png");
        QVERIFY(!text.isEmpty());
        QVERIFY(!text.contains("a secret prompt"));
        const QJsonObject nodes = parsed(text).value("graph").toObject().value("nodes").toObject();
        QVERIFY(nodes.contains("t"));
        QCOMPARE(nodes.value("t").toObject().value("inputs").toObject().value("text").toString(), QString());
    }

    void embedNoneWritesAPlainImage() {
        const QString source = makePng("src-none", 4, 4);
        const Ran ran = run(saveFlow(source, "'name': 'plain', 'embed': 'none', 'folder': '" + outDir() + "'"));
        QVERIFY2(ran.error.isEmpty(), qPrintable(ran.error));
        QVERIFY(QFileInfo::exists(outDir() + "/plain.png"));
        QVERIFY(pngWorkflowText(outDir() + "/plain.png").isEmpty());
    }

    // A run from a compiled graph has no document to embed (11.7): the image is saved and the
    // run says why it holds no workflow, on the node, as a warning.
    void aRunFromACompiledGraphWarnsThatNothingWasEmbedded() {
        const QString source = makePng("src-compiled", 4, 4);
        const Ran ran = run(saveFlow(source, "'name': 'compiled', 'folder': '" + outDir() + "'"), {}, false);
        QVERIFY2(ran.error.isEmpty(), qPrintable(ran.error));
        QVERIFY(QFileInfo::exists(outDir() + "/compiled.png"));
        QVERIFY(pngWorkflowText(outDir() + "/compiled.png").isEmpty());
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(ran.outcome.errors.size(), 1);
        const Error warning = ran.outcome.errors.first();
        QCOMPARE(warning.code, QString("workflow_not_embedded"));
        QVERIFY(warning.severity == Error::Severity::Warning);
        QCOMPARE(warning.node, QString("s"));
        QVERIFY2(warning.message.contains("compiled graph"), qPrintable(warning.message));
        // run.done carries it, as it does every warning of the run.
        const QJsonArray done = ran.events.last().value("errors").toArray();
        QCOMPARE(done.size(), 1);
        QCOMPARE(done.at(0).toObject().value("code").toString(), QString("workflow_not_embedded"));
        QCOMPARE(done.at(0).toObject().value("severity").toString(), QString("warning"));
    }

    // Embedding none is the node's own setting: nothing to warn about.
    void embedNoneFromACompiledGraphDoesNotWarn() {
        const QString source = makePng("src-compiled-none", 4, 4);
        const Ran ran = run(saveFlow(source, "'name': 'compiled-none', 'embed': 'none', 'folder': '" + outDir() + "'"), {},
                            false);
        QVERIFY2(ran.error.isEmpty(), qPrintable(ran.error));
        QVERIFY(ran.outcome.errors.isEmpty());
    }

    void saveImageWritesAWebpWithTheWorkflowInXmp() {
        const QString source = makePng("src-webp", 9, 7);
        const Ran ran = run(saveFlow(source, "'name': 'wp', 'format': 'webp', 'folder': '" + outDir() + "'"));
        QVERIFY2(ran.error.isEmpty(), qPrintable(ran.error));
        const QString file = outDir() + "/wp.webp";
        QVERIFY(QFileInfo::exists(file));
        const vips::VImage decoded = vips::VImage::new_from_file(file.toUtf8().constData());
        QCOMPARE(decoded.width(), 9);
        QCOMPARE(decoded.height(), 7);
        const QJsonObject workflow = parsed(webpWorkflowText(file));
        QVERIFY(workflow.value("graph").toObject().value("nodes").toObject().contains("s"));
        QCOMPARE(ran.outcome.outputs.value("s").value("file").media().toJson().value("format").toString(), QString("webp"));
    }

    void saveImageFromAFileThatAlreadyHasAWorkflowKeepsOne() {
        const QString source = makePng("src-twice", 4, 4);
        run(saveFlow(source, "'name': 'again', 'folder': '" + outDir() + "'"));
        // Load the saved image and save it again: one chunk, from the second workflow.
        const Ran ran = run(saveFlow(outDir() + "/again.png", "'name': 'again2', 'folder': '" + outDir() + "'"));
        QVERIFY2(ran.error.isEmpty(), qPrintable(ran.error));
        QFile in(outDir() + "/again2.png");
        QVERIFY(in.open(QIODevice::ReadOnly));
        QCOMPARE(in.readAll().count("iTXt"), 1);
    }

    void aSecondSaveWithNewContentGetsANewNameAndNeverOverwrites() {
        const QString a = makePng("src-n1", 4, 4);
        const QString b = makePng("src-n2", 5, 5);
        run(saveFlow(a, "'name': 'shot', 'folder': '" + outDir() + "'"));
        const Ran second = run(saveFlow(b, "'name': 'shot', 'folder': '" + outDir() + "'"));
        QVERIFY2(second.error.isEmpty(), qPrintable(second.error));
        QVERIFY(QFileInfo::exists(outDir() + "/shot.png"));
        QVERIFY(QFileInfo::exists(outDir() + "/shot-2.png"));
        QCOMPARE(second.outcome.outputs.value("s").value("file").media().path(), outDir() + "/shot-2.png");
        QCOMPARE(vips::VImage::new_from_file((outDir() + "/shot.png").toUtf8().constData()).width(), 4);
    }

    void anUnchangedSaveDoesNotWriteADuplicateButARemovedFileIsWrittenAgain() {
        const QString source = makePng("src-dup", 4, 4);
        const QByteArray flow = saveFlow(source, "'name': 'once', 'folder': '" + outDir() + "'");
        QVERIFY(run(flow).outcome.ran.contains("s"));
        const Ran again = run(flow);
        QVERIFY(!again.outcome.ran.contains("s"));
        QVERIFY(!QFileInfo::exists(outDir() + "/once-2.png"));
        QCOMPARE(again.outcome.outputs.value("s").value("file").media().path(), outDir() + "/once.png");
        // The file is gone: the cached result is not valid any more, so the node writes it.
        QVERIFY(QFile::remove(outDir() + "/once.png"));
        QVERIFY(run(flow).outcome.ran.contains("s"));
        QVERIFY(QFileInfo::exists(outDir() + "/once.png"));
    }

    // Save nodes run in parallel: several with one name and folder each get a name of their
    // own, and none overwrites another's file.
    void parallelSavesWithOneNameNeverOverwriteEachOther_data() {
        QTest::addColumn<QString>("format");
        QTest::addRow("png") << "png";
        QTest::addRow("webp") << "webp";
    }
    void parallelSavesWithOneNameNeverOverwriteEachOther() {
        QFETCH(QString, format);
        const QString folder = path("race-" + format);
        QByteArray nodes = "{";
        const int saves = 8;
        for (int i = 0; i < saves; ++i) {
            const QString source = makePng(QString("src-race-%1-%2").arg(format).arg(i), 10 + i, 3);
            nodes += QString("'l%1': {'type': 'fugue/load-image', 'inputs': {'file': '%2'}},"
                             " 's%1': {'type': 'fugue/save-image', 'inputs': {'image': {'from': 'l%1.image'},"
                             " 'name': 'race', 'format': '%3', 'embed': 'none', 'folder': '%4'}}%5")
                         .arg(i)
                         .arg(source, format, folder, i + 1 < saves ? "," : "}")
                         .toUtf8();
        }
        const Ran ran = run(nodes);
        QVERIFY2(ran.error.isEmpty(), qPrintable(ran.error));
        QSet<QString> files;
        QSet<int> widths;
        for (int i = 0; i < saves; ++i) {
            const QString file = ran.outcome.outputs.value(QString("s%1").arg(i)).value("file").media().path();
            files.insert(file);
            widths.insert(vips::VImage::new_from_file(file.toUtf8().constData()).width());
        }
        QCOMPARE(files.size(), saves);
        QCOMPARE(widths.size(), saves); // every source's pixels are in a file of their own
        QCOMPARE(QDir(folder).entryList(QDir::Files | QDir::Hidden).size(), saves); // no partial file left
    }

    // The name tokens, pure: date and time in the stated shapes, the model's file name without its
    // extension and made safe, and "unknown" when no model is known.
    void nameTokensAreFilledIn() {
        const QDateTime now(QDate(2026, 11, 23), QTime(14, 5, 9));
        const auto expand = [&](const QString &name, const QString &model = "m") { return expandSaveName(name, now, model, "png"); };
        QCOMPARE(expand("{date}/{model}_{time}").value(), QString("2026-11-23/m_14-05-09"));
        QCOMPARE(expand(" plain {x} ").value(), QString("plain {x}")); // no token: as typed, trimmed
        const auto label = [](const char *name) { return modelLabel(QJsonObject{{"name", name}}); };
        QCOMPARE(label("flux-2-klein-9b.Q8_0.gguf"), QString("flux-2-klein-9b.Q8_0"));
        QCOMPARE(label("Klein\\..\\a/b:c*.safetensors"), QString("b_c_"));
        QCOMPARE(label("z-image-1.5"), QString("z-image-1.5")); // not an extension
        QCOMPARE(label("..hidden.gguf"), QString("hidden"));
        QCOMPARE(modelLabel({}), QString("unknown"));
    }

    // A `/` makes a folder inside the one saved to, and the tokens fill in.
    void saveImageMakesASubfolderFromTheNameTokens() {
        const QString source = makePng("src-sub", 4, 4);
        const Ran ran = run(saveFlow(source, "'name': '{date}/{model}_{time}', 'embed': 'none', 'folder': '" + outDir() + "'"));
        QVERIFY2(ran.error.isEmpty(), qPrintable(ran.error));
        const QString written = ran.outcome.outputs.value("s").value("file").media().path();
        // No model ran in this graph.
        const QRegularExpression shape("^" + QRegularExpression::escape(outDir()) + "/\\d{4}-\\d\\d-\\d\\d/unknown_\\d\\d-\\d\\d-\\d\\d\\.png$");
        QVERIFY2(shape.match(written).hasMatch(), qPrintable(written));
        QVERIFY(QFileInfo::exists(written));
    }

    // A name that tries to leave the folder writes nothing outside it, no file and no folder: not
    // `..`, not an absolute path, not a backslash, not a link below the folder that leads out (also
    // with new folders after it), and no control character.
    void saveImageNeverWritesOutsideTheFolderForAName() {
        const QString source = makePng("src-escape", 4, 4);
        const QString inside = path("jail");
        const QString outside = path("elsewhere"); // outside the jail; the real /tmp is never touched
        QVERIFY(QDir().mkpath(inside));
        QVERIFY(QDir().mkpath(outside));
        QVERIFY(QFile::link(outside, inside + "/link"));
        const QStringList bad{"a/../../escape", "../escape", outside + "/x", "a//b", "a/", "sub\\escape", ".hidden/x",
                              "link/escape", "link/new/escape", "link/../../escape", QString("nul\u0001ctl"), QString("a/b\u007f")};
        for (const QString &name : bad) {
            const QByteArray array = QJsonDocument(QJsonArray{name}).toJson(QJsonDocument::Compact);
            const QString quoted = QString::fromUtf8(array.mid(1, array.size() - 2)); // the JSON string
            const Ran ran = run(saveFlow(source, "'name': " + quoted + ", 'embed': 'none', 'folder': '" + inside + "'"));
            QVERIFY2(!ran.error.isEmpty(), qPrintable(name + " was saved"));
            QCOMPARE(ran.outcome.errors.value(0).input, QString("name"));
        }
        QVERIFY(QDir(outside).isEmpty()); // no file, no new folder
        QCOMPARE(QDir(inside).entryList(QDir::AllEntries | QDir::NoDotAndDotDot), QStringList{"link"});
        QVERIFY(!QFileInfo::exists(path("escape.png")));
    }

    // The dot check refuses what the folder check would let through: `.` and `..` that stay inside,
    // and a hidden folder.
    void aNameWithADotPartIsRefusedEvenWhenItStaysInside() {
        const QDateTime now = QDateTime::currentDateTime();
        for (const char *name : {"a/../b", "./b", "a/.hidden/b", ".b"})
            QVERIFY2(!expandSaveName(name, now, "m", "png"), name);
        QVERIFY(expandSaveName("a.b/c.d", now, "m", "png"));
    }

    // A folder in the name that cannot be made (a file stands there) is the name's fault, and a
    // link loop under the name is said to loop.
    void aNameWhoseFolderCannotBeMadeBlamesTheNameInput() {
        const QString source = makePng("src-blame", 4, 4);
        const QString inside = path("blame");
        QVERIFY(QDir().mkpath(inside));
        QFile file(inside + "/fox.png");
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.close();
        QVERIFY(QFile::link("loop-b", inside + "/loop-a"));
        QVERIFY(QFile::link("loop-a", inside + "/loop-b"));
        for (const QString &name : {QString("fox.png/x"), QString("loop-a/x")}) {
            const Ran ran = run(saveFlow(source, "'name': '" + name + "', 'embed': 'none', 'folder': '" + inside + "'"));
            QVERIFY2(!ran.error.isEmpty(), qPrintable(name));
            QCOMPARE(ran.outcome.errors.value(0).input, QString("name"));
            if (name.startsWith("loop"))
                QVERIFY2(ran.error.contains("loop"), qPrintable(ran.error));
        }
    }

    // A model name with separators, `..` and a leading dot gives one safe name part, through the
    // real save path (a context with the run's upstream model).
    void anUnsafeModelNameStaysInsideTheFolder() {
        QVERIFY(QDir().mkpath(path("modeljail")));
        const QString inside = QDir(path("modeljail")).canonicalPath();
        NodeContext context;
        context.upstreamModel = QJsonObject{{"resource", "fugue/diffusion-model"}, {"name", "../../.evil/..\\sub.v2.gguf"}};
        context.inputs = Values{{"name", Value(QString("{date}/{model}"))}, {"folder", Value(inside)}};
        const Result<fugue::nodes::SaveLocation> where = fugue::nodes::saveLocation(context, "png");
        QVERIFY2(where.ok(), where.ok() ? "" : qPrintable(where.errors().value(0).message));
        QVERIFY(where->folder.startsWith(inside + "/"));
        QCOMPARE(where->name, QString("sub.v2"));
        QCOMPARE(QDir(inside).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size(), 1);
    }

    // A name as long as a file name may be is saved; a longer one is refused on the name input,
    // saying why.
    void saveImageTakesANameUpToTheLimitAndSaysWhenItIsTooLong() {
        const QString source = makePng("src-long", 4, 3);
        const QString longest = QString(251, 'l');
        const Ran ran = run(saveFlow(source, "'name': '" + longest + "', 'embed': 'none', 'folder': '" + outDir() + "'"));
        QVERIFY2(ran.error.isEmpty(), qPrintable(ran.error));
        QVERIFY(QFileInfo::exists(outDir() + "/" + longest + ".png"));
        // The same name again (another embed, so no cache hit) takes `-2`, and the stem gives way to it.
        const Ran again = run(saveFlow(source, "'name': '" + longest + "', 'embed': 'full', 'folder': '" + outDir() + "'"));
        QVERIFY2(again.error.isEmpty(), qPrintable(again.error));
        QVERIFY(QFileInfo::exists(outDir() + "/" + longest.left(249) + "-2.png"));
        const Ran tooLong = run(saveFlow(source, "'name': '" + QString(300, 'l') + "', 'embed': 'none', 'folder': '" + outDir() + "'"));
        QVERIFY(tooLong.error.startsWith("node_failed"));
        QCOMPARE(tooLong.outcome.errors.value(0).input, QString("name"));
        QVERIFY2(tooLong.error.contains("too long"), qPrintable(tooLong.error));
    }

    // A folder that cannot be made says why, by the 13.3 code of its cause: a file standing
    // where a folder should be is file_not_found (ENOTDIR), not a blanket permission_denied.
    void aFolderThatCannotBeMadeSaysWhy() {
        const QString source = makePng("src-nofolder", 4, 3);
        QFile blocker(path("blocker"));
        QVERIFY(blocker.open(QIODevice::WriteOnly));
        blocker.close();
        const Ran ran = run(saveFlow(source, "'name': 'x', 'embed': 'none', 'folder': '" + path("blocker/sub") + "'"));
        QVERIFY2(ran.error.startsWith("file_not_found"), qPrintable(ran.error));
        QVERIFY2(ran.error.contains(path("blocker/sub")), qPrintable(ran.error));
        QCOMPARE(ran.outcome.errors.value(0).input, QString("folder"));
    }

    // Without roots nothing is limited, but the folder still means what the system makes of
    // it: `link/..` is the folder above where the link leads, for making it and writing in it.
    void aFolderThroughALinkAndDotDotIsWhereTheSystemSaysItIs() {
        QTemporaryDir other;
        QVERIFY(other.isValid());
        QVERIFY(QDir().mkpath(other.filePath("deep")));
        QVERIFY(QDir().mkpath(outDir()));
        QVERIFY(QFile::link(other.filePath("deep"), outDir() + "/wl"));
        const QString source = makePng("src-wl", 3, 7);
        const Ran ran = run(saveFlow(source, "'name': 'wl', 'embed': 'none', 'folder': '" + outDir() + "/wl/../wout'"));
        QVERIFY2(ran.error.isEmpty(), qPrintable(ran.error));
        const QString written = ran.outcome.outputs.value("s").value("file").media().path();
        QCOMPARE(written, QDir(other.path()).canonicalPath() + "/wout/wl.png");
        QVERIFY(QFileInfo::exists(written));
        QVERIFY(!QFileInfo::exists(outDir() + "/wout"));
    }

    void aRelativeFolderIsUnderTheOutputFolder() {
        const QString source = makePng("src-rel", 4, 4);
        qputenv("XDG_PICTURES_DIR", path("pictures").toUtf8());
        const Ran ran = run(saveFlow(source, "'name': 'rel', 'folder': 'sub'"));
        QVERIFY2(ran.error.isEmpty(), qPrintable(ran.error));
        qunsetenv("XDG_PICTURES_DIR");
        QCOMPARE(ran.outcome.outputs.value("s").value("file").media().path(), path("pictures/Fugue/sub/rel.png"));
    }

    void loadImageNamesAMissingFile() {
        const Ran ran = run("{'l': {'type': 'fugue/load-image', 'inputs': {'file': '/nonexistent/none.png'}},"
                            " 'p': {'type': 'fugue/preview', 'inputs': {'value': {'from': 'l.width'}}}}");
        QVERIFY(ran.error.startsWith("file_not_found"));
        QVERIFY(ran.error.contains("/nonexistent/none.png"));
    }

    void loadImageRejectsAFileThatIsNotAnImage() {
        QFile file(path("notimage.png"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("this is text");
        file.close();
        const Ran ran = run(QByteArray("{'l': {'type': 'fugue/load-image', 'inputs': {'file': '") + path("notimage.png").toUtf8() +
                            "'}}, 'p': {'type': 'fugue/preview', 'inputs': {'value': {'from': 'l.width'}}}}");
        QVERIFY(ran.error.startsWith("media_unreadable"));
    }
};

QTEST_GUILESS_MAIN(TestBasic)
#include "test_basic.moc"
