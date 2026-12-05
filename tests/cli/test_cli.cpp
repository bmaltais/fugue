// The `fugue` command line (spec 13), driven as the real binary.
//
// Seam: the built `fugue` executable run as a subprocess with no display
// (QT_QPA_PLATFORM, DISPLAY and WAYLAND_DISPLAY unset). Tests assert on what a
// caller sees: the JSON on stdout, stderr, and the exit code. Most tests drive
// fugue_with_fakes, not the shipped binary (which has the built-in nodes): the same
// command line, whose test-only main() seeds the registry from the folder of
// node.json files that FUGUE_NODE_MANIFESTS names (through cli::Hooks). Run folders are made with RunFolder under a temporary
// XDG_CACHE_HOME, the same files a worker writes.

#include <QCryptographicHash>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSemaphore>
#include <QTemporaryDir>
#include <QThread>
#include <QScopeGuard>
#include <QtTest>

#include "../test_paths.h"
#include "../engine/fake_http.h"
#include "cli/args.h"
#include "engine/document.h"
#include "engine/hash.h"
#include "engine/run_folder.h"

using namespace fugue;

namespace {

struct Outcome {
    int exitCode = -1;
    QByteArray out;
    QByteArray err;
    // Stdout as the single JSON object 13.2 promises; fails the test if it is not one.
    QJsonObject json() const {
        QJsonParseError parseError;
        const QJsonDocument document = QJsonDocument::fromJson(out, &parseError);
        if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
            qWarning("stdout is not exactly one JSON object: %s", out.constData());
            return {};
        }
        return document.object();
    }
    QString firstCode() const { return json().value("errors").toArray().at(0).toObject().value("code").toString(); }
    QString firstMessage() const { return json().value("errors").toArray().at(0).toObject().value("message").toString(); }
};

QString manifest(const QString &id, const QString &name, const QString &inType, const QString &outType) {
    const QJsonObject json{
        {"manifest", 1},
        {"id", id},
        {"version", "1.0.0"},
        {"name", name},
        {"description", name + "."},
        {"category", "Test/Fakes"},
        {"runtime", QJsonObject{{"kind", "command"}, {"entry", "./x.sh"}}},
        {"inputs", QJsonArray{QJsonObject{{"name", "in"}, {"type", inType}}}},
        {"outputs", QJsonArray{QJsonObject{{"name", "out"}, {"type", outType}}}},
    };
    return QString::fromUtf8(QJsonDocument(json).toJson());
}

// A template of the fake nodes (11.10), naming a model with its source.
const char *shoutyAbout = R"({"title": "Shouty", "category": "text", "description": "Says hi.", "tags": ["demo"]})";
const char *shoutyWorkflow = R"({"fugue": 1, "graph": {"nodes": {"c": {"type": "fugue/shout", "version": "1.0.0",
    "inputs": {"in": "hi"}}}}})";

QString plainManifest(const QString &id, bool sink, bool hasInput, bool hasOutput) {
    QJsonObject json{
        {"manifest", 1},
        {"id", id},
        {"version", "1.0.0"},
        {"name", id},
        {"runtime", QJsonObject{{"kind", "builtin"}}},
        {"inputs", hasInput ? QJsonArray{QJsonObject{{"name", "text"}, {"type", "text"}}} : QJsonArray()},
        {"outputs", hasOutput ? QJsonArray{QJsonObject{{"name", "text"}, {"type", "text"}}} : QJsonArray()},
    };
    if (sink)
        json.insert("sink", true);
    return QString::fromUtf8(QJsonDocument(json).toJson());
}

QByteArray flow(const char *nodes) {
    QByteArray bytes = "{\"fugue\": 1, \"graph\": {\"nodes\": {";
    bytes += nodes;
    bytes += "}}}";
    return bytes;
}

// A loopback HTTP server on its own thread, so it answers while the test waits for the
// fugue process: `files` by path.
class ServerThread : public QThread {
public:
    explicit ServerThread(QHash<QByteArray, QByteArray> files) : m_files(std::move(files)) {}
    ~ServerThread() override {
        quit();
        wait();
    }
    QByteArray origin() {
        start();
        m_ready.acquire();
        return m_origin;
    }
    int requests() const { return m_requests; }

protected:
    void run() override {
        fugue::test::FakeHttpServer server;
        for (auto it = m_files.cbegin(); it != m_files.cend(); ++it)
            server.on("GET", it.key(), [this, bytes = it.value()](const fugue::test::HttpRequest &) {
                ++m_requests;
                return fugue::test::HttpResponse{200, bytes, "application/octet-stream"};
            });
        server.listen();
        m_origin = server.origin();
        m_ready.release();
        exec();
    }

private:
    QHash<QByteArray, QByteArray> m_files;
    QByteArray m_origin;
    QSemaphore m_ready;
    std::atomic<int> m_requests{0};
};

// A workflow naming one fugue/test-lora model by `hash`, with its source.
QByteArray workflowNamingModel(const QString &hash, const QString &source) {
    const QJsonObject lora{{"resource", "fugue/test-lora"}, {"hash", hash}, {"name", "m.safetensors"}};
    QJsonObject recorded = lora;
    recorded.insert("source", source);
    const QJsonObject json{
        {"fugue", 1},
        {"graph", QJsonObject{{"nodes", QJsonObject{{"c", QJsonObject{{"type", "fugue/shout"},
                                                                     {"version", "1.0.0"},
                                                                     {"inputs", QJsonObject{{"in", "hi"}, {"x", lora}}}}}}}}},
        {"requires", QJsonObject{{"models", QJsonArray{recorded}}}}};
    return QJsonDocument(json).toJson();
}

} // namespace

class TestCli : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    QString cache() const { return m_dir.filePath("cache"); }
    QString runsRoot() const { return cache() + "/fugue/runs"; }

    void write(const QString &path, const QByteArray &bytes) const {
        QDir().mkpath(QFileInfo(path).path());
        QFile file(path);
        QVERIFY2(file.open(QIODevice::WriteOnly), qPrintable(path));
        file.write(bytes);
    }

    Outcome fugue(const QStringList &args, const QString &binary = fugueFakeBinary()) const {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.remove("QT_QPA_PLATFORM");
        env.remove("DISPLAY");
        env.remove("WAYLAND_DISPLAY");
        env.insert("XDG_CACHE_HOME", cache());
        env.insert("XDG_STATE_HOME", m_dir.filePath("state"));
        env.insert("XDG_DATA_HOME", m_dir.filePath("data")); // Fugue's models folder (8.9)
        env.insert("XDG_CONFIG_HOME", m_dir.filePath("config")); // not the developer's providers.json
        // Nor Omarchy's state: without providers.json its paired hosts are instances (8.2).
        env.insert("HOME", m_dir.filePath("home"));
        env.insert("FUGUE_NODE_MANIFESTS", m_dir.filePath("manifests"));
        env.insert("FUGUE_TEMPLATES", m_dir.filePath("templates")); // the bundled templates (11.10)
        QProcess process;
        process.setProcessEnvironment(env);
        process.start(binary, args);
        Outcome outcome;
        if (!process.waitForFinished(20000)) {
            process.kill();
            process.waitForFinished();
            qWarning("fugue timed out: %s", qPrintable(args.join(' ')));
            return outcome;
        }
        outcome.exitCode = process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -2;
        outcome.out = process.readAllStandardOutput();
        outcome.err = process.readAllStandardError();
        return outcome;
    }

    QString workflow(const QString &name = "flow.fugue") const {
        const QString path = m_dir.filePath(name);
        if (!QFile::exists(path)) {
            if (hasErrors(Document().saveFile(path)))
                qFatal("cannot write the fixture workflow");
        }
        return path;
    }

    static QStringList ids(const QJsonArray &nodes) {
        QStringList list;
        for (const QJsonValue &node : nodes)
            list << node.toObject().value("id").toString();
        return list;
    }

    // A finished run with a few events, as a worker would leave it.
    void makeRun(const QString &id, const QString &status, bool withDone = true) const {
        auto folder = RunFolder::create(runsRoot(), id);
        QVERIFY(folder.ok());
        folder->writeState(QJsonObject{{"status", status}, {"workflow", "/w/a.fugue"}});
        folder->appendEvent(QJsonObject{{"event", "run.queued"}});
        folder->appendEvent(QJsonObject{{"event", "run.started"}});
        folder->appendEvent(QJsonObject{{"event", "node.running"}, {"node", "a"}});
        folder->appendEvent(QJsonObject{{"event", "node.progress"}, {"node", "a"}, {"value", 0.5}});
        folder->appendEvent(QJsonObject{{"event", "node.done"},
                                        {"node", "a"},
                                        {"outputs", QJsonObject{{"image", QJsonObject{{"path", "/x/a.png"}}}}},
                                        {"seconds", 1.5}});
        folder->appendEvent(QJsonObject{{"event", "node.running"}, {"node", "b"}});
        if (withDone)
            folder->appendEvent(QJsonObject{{"event", "run.done"}, {"status", status}, {"errors", QJsonArray()}});
    }

private slots:
    void initTestCase() {
        QVERIFY(m_dir.isValid());
        write(m_dir.filePath("manifests/sharpen/node.json"),
              manifest("io.github.alice.tools/sharpen", "Sharpen", "image", "image").toUtf8());
        write(m_dir.filePath("manifests/shout/node.json"),
              manifest("fugue/shout", "Shout", "text", "text").toUtf8());
        write(m_dir.filePath("manifests/note/node.json"), plainManifest("fugue/note", false, false, true).toUtf8());
        write(m_dir.filePath("manifests/show/node.json"), plainManifest("fugue/show", true, true, false).toUtf8());
        // note -> show, and a stray shout that feeds nothing.
        write(m_dir.filePath("good.fugue"),
              flow("\"a\": {\"type\": \"fugue/note\", \"version\": \"1.0.0\"},"
                   "\"b\": {\"type\": \"fugue/show\", \"version\": \"1.0.0\", \"inputs\": {\"text\": {\"from\": \"a.text\"}}},"
                   "\"c\": {\"type\": \"fugue/shout\", \"version\": \"1.0.0\", \"inputs\": {\"in\": \"hi\"}}"));
        write(m_dir.filePath("broken.fugue"),
              flow("\"b\": {\"type\": \"fugue/show\", \"version\": \"1.0.0\"},"
                   "\"x\": {\"type\": \"fugue/nope\", \"version\": \"1.0.0\"}"));
    }

    // --- the compiler behind validate, compile and run ---

    void validateRunsTheCompiler() {
        const Outcome o = fugue({"validate", m_dir.filePath("broken.fugue"), "--json"});
        QCOMPARE(o.exitCode, 1);
        QStringList codes;
        for (const QJsonValue &error : o.json().value("errors").toArray())
            codes << error.toObject().value("code").toString();
        QVERIFY(codes.contains("unknown_node_type"));
        QVERIFY(codes.contains("missing_input"));
    }

    // 10.3: validate shows the state of every node.
    void validateShowsTheStateOfEveryNode() {
        const Outcome o = fugue({"validate", m_dir.filePath("good.fugue"), "--json"});
        QCOMPARE(o.exitCode, 0);
        const QJsonObject data = o.json().value("data").toObject();
        QCOMPARE(data.value("valid").toBool(), true);
        const QJsonObject nodes = data.value("nodes").toObject();
        QCOMPARE(nodes.keys(), (QStringList{"a", "b", "c"}));
        QCOMPARE(nodes.value("a").toObject().value("state").toString(), QString("stale")); // would run
        QCOMPARE(nodes.value("b").toObject().value("state").toString(), QString("stale"));
        QCOMPARE(nodes.value("c").toObject().value("state").toString(), QString("skipped"));
        QCOMPARE(nodes.value("c").toObject().value("reason").toString(), QString("not_part_of_output"));

        // People get the same information (13.2).
        const Outcome human = fugue({"validate", m_dir.filePath("good.fugue")});
        QCOMPARE(human.exitCode, 0);
        QVERIFY2(human.out.contains("a  stale") && human.out.contains("c  skipped (not_part_of_output)"),
                 human.out.constData());
    }

    // 13.2: without --json an error still says which input and what the valid options are.
    void humanErrorsKeepTheInputAndTheValidOptions() {
        const Outcome missing = fugue({"validate", m_dir.filePath("broken.fugue")});
        QCOMPARE(missing.exitCode, 1);
        QVERIFY2(missing.err.contains("node b, input text"), missing.err.constData());
        const Outcome unknown = fugue({"nonsense"});
        QCOMPARE(unknown.exitCode, 1);
        QVERIFY2(unknown.err.contains("valid: ") && unknown.err.contains("validate") && unknown.err.contains("workflow"),
                 unknown.err.constData());
    }

    void validateAndCompilePrintWarningsOnSuccess() {
        for (const char *command : {"validate", "compile"}) {
            const Outcome o = fugue({QString(command), m_dir.filePath("good.fugue"), "--json"});
            QVERIFY2(o.exitCode == 0, qPrintable(command));
            const QJsonObject json = o.json();
            QVERIFY2(json.value("ok").toBool(), qPrintable(command));
            const QJsonArray warnings = json.value("warnings").toArray();
            QVERIFY2(warnings.size() == 1, qPrintable(command));
            QCOMPARE(warnings.at(0).toObject().value("code").toString(), QString("not_part_of_output"));
            QCOMPARE(warnings.at(0).toObject().value("node").toString(), QString("c"));
            QVERIFY2(o.err.contains("not_part_of_output"), qPrintable(command));
        }
    }

    void compilePrintsTheCompiledGraph() {
        const Outcome o = fugue({"compile", m_dir.filePath("good.fugue"), "--json"});
        const QJsonObject data = o.json().value("data").toObject();
        QCOMPARE(data.value("fugue-compiled").toInt(), 1);
        QCOMPARE(data.value("nodes").toObject().keys(), (QStringList{"a", "b"}));
        QCOMPARE(data.value("nodes").toObject().value("b").toObject().value("sink").toBool(), true);
    }

    void runCompilesWithTargetAndProviderOptions() {
        // Compile errors come first; then the options are checked against the graph.
        QCOMPARE(fugue({"run", m_dir.filePath("broken.fugue"), "--json"}).firstCode(), QString("unknown_node_type"));
        QCOMPARE(fugue({"run", m_dir.filePath("good.fugue"), "--to", "nope", "--json"}).firstCode(), QString("usage"));
        QCOMPARE(fugue({"run", m_dir.filePath("good.fugue"), "--provider", "ghost", "--json"}).firstCode(),
                 QString("unknown_provider"));
    }

    // #405: `--on` is a value option of run and of both prepare commands (a template that is not there is the error, not the option).
    void onIsAnOptionOfRunAndPrepare() {
        const Outcome prepare = fugue({"template", "prepare", "no-such-template", "--on", "gx10", "--json"});
        QCOMPARE(prepare.firstCode(), QString("usage"));
        QVERIFY(prepare.json().value("errors").toArray().first().toObject().value("message").toString().contains("no-such-template"));
        const Outcome workflow = fugue({"workflow", "prepare", m_dir.filePath("missing.fugue"), "--on", "local", "--json"});
        QVERIFY(!workflow.json().value("errors").toArray().first().toObject().value("message").toString().contains("--on"));
        // A compiled graph has nothing to act on, so --on is refused there as --provider is.
        const Outcome compiled = fugue({"compile", m_dir.filePath("good.fugue"), "--json"});
        QFile out(m_dir.filePath("good.compiled.json"));
        QVERIFY(out.open(QIODevice::WriteOnly));
        out.write(QJsonDocument(compiled.json().value("data").toObject()).toJson());
        out.close();
        const Outcome refused = fugue({"run", m_dir.filePath("good.compiled.json"), "--on", "gx10", "--json"});
        QCOMPARE(refused.firstCode(), QString("usage"));
        QVERIFY(refused.json().value("errors").toArray().first().toObject().value("message").toString().contains("--on"));
    }

    void workflowDescribeReportsSinksAndWhatIsMissing() {
        Outcome o = fugue({"workflow", "describe", m_dir.filePath("good.fugue"), "--json"});
        QCOMPARE(o.exitCode, 0);
        QJsonObject data = o.json().value("data").toObject();
        QCOMPARE(data.value("sinks").toArray().at(0).toString(), QString("b"));
        QCOMPARE(data.value("missing").toArray().size(), 0);

        o = fugue({"workflow", "describe", m_dir.filePath("broken.fugue"), "--json"});
        QCOMPARE(o.exitCode, 0); // describing is not failing
        data = o.json().value("data").toObject();
        QStringList missing;
        for (const QJsonValue &item : data.value("missing").toArray())
            missing << item.toObject().value("code").toString() + ":" + item.toObject().value("node").toString();
        QVERIFY(missing.contains("missing_input:b"));
        QVERIFY(missing.contains("unknown_node_type:x"));
    }

    // --- arguments and the envelope ---

    void unknownCommandIsAUsageErrorOnStdoutWithJson() {
        const Outcome o = fugue({"bogus", "--json"});
        QCOMPARE(o.exitCode, 1);
        const QJsonObject json = o.json();
        QCOMPARE(json.value("ok").toBool(true), false);
        QCOMPARE(o.firstCode(), QString("usage"));
        QCOMPARE(json.value("errors").toArray().at(0).toObject().value("severity").toString(), QString("error"));
    }

    void usageErrorWithoutJsonGoesToStderr() {
        const Outcome o = fugue({"bogus"});
        QCOMPARE(o.exitCode, 1);
        QVERIFY(o.out.isEmpty());
        QVERIFY(o.err.contains("usage"));
    }

    void jsonFlagMayComeAnywhere() {
        const Outcome o = fugue({"--json", "node", "list"});
        QCOMPARE(o.exitCode, 0);
        QCOMPARE(o.json().value("ok").toBool(), true);
    }

    void unknownOptionAndMissingArgumentsAreUsageErrors() {
        for (const QStringList &args : QList<QStringList>{
                 {"node", "list", "--bogus"},
                 {"node", "list", "extra"},
                 {"node", "list", "--type"},
                 {"node", "describe"},
                 {"validate"},
                 {"validate", "a", "b"},
                 {"run"},
                 {"runs"},
                 {"runs", "status"},
                 {"runs", "bogus"},
                 {"workflow"},
                 {"workflow", "bogus", "x"},
                 {"run", "x.fugue", "--set", "no-equals-sign"},
             }) {
            const Outcome o = fugue(args + QStringList{"--json"});
            QVERIFY2(o.exitCode == 1, qPrintable(args.join(' ')));
            QVERIFY2(o.firstCode() == "usage", qPrintable(args.join(' ')));
        }
    }

    void helpAndVersionPrintAndExitZero() {
        QVERIFY(fugue({"--help"}, fugueBinary()).out.contains("usage: fugue"));
        QCOMPARE(fugue({"--version"}, fugueBinary()).exitCode, 0);
    }

    void aFileArgumentOpensTheWindowAndACommandWordStaysTheCommandLine() {
        const auto wants = [](QList<QByteArray> words) {
            std::vector<char *> argv;
            for (QByteArray &word : words)
                argv.push_back(word.data());
            return fugue::cli::wantsCli(int(argv.size()), argv.data());
        };
        QVERIFY(!wants({"fugue"}));
        QVERIFY(!wants({"fugue", "demo.fugue"}));
        QVERIFY(!wants({"fugue", "DEMO.FUGUE"}));
        QVERIFY(!wants({"fugue", "/some/where/a.fugue"}));
        QVERIFY(!wants({"fugue", "-platform", "offscreen"}));
        QVERIFY(wants({"fugue", "run", "demo.fugue"}));
        QVERIFY(wants({"fugue", "nodes", "list"}));
        QVERIFY(wants({"fugue", "--help"}));
        QVERIFY(wants({"fugue", "--json"}));
        QVERIFY(wants({"fugue", "frobnicate"})); // an unknown word is still a usage error
        QVERIFY(!wants({"fugue", "photocraft"})); // the PhotoCraft panel (#847): the one word that is a window
        // An existing file with another name opens too, but never one named like a command.
        QTemporaryDir dir;
        QFile file(dir.filePath("picture.png"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QVERIFY(!wants({"fugue", dir.filePath("picture.png").toLocal8Bit()}));
    }

    // --- nodes ---

    void nodeListShowsTheRegistry() {
        const Outcome o = fugue({"node", "list", "--json"});
        QCOMPARE(o.exitCode, 0);
        const QJsonObject data = o.json().value("data").toObject();
        QCOMPARE(ids(data.value("nodes").toArray()),
                 (QStringList{"fugue/note", "fugue/shout", "fugue/show", "io.github.alice.tools/sharpen"}));
        const QJsonObject first = data.value("nodes").toArray().at(3).toObject();
        QCOMPARE(first.value("name").toString(), QString("Sharpen"));
        QCOMPARE(first.value("version").toString(), QString("1.0.0"));
    }

    void pluralIsAnAliasForNode() {
        QCOMPARE(fugue({"nodes", "list", "--json"}).out, fugue({"node", "list", "--json"}).out);
        QCOMPARE(fugue({"nodes", "describe", "fugue/shout", "--json"}).out,
                 fugue({"node", "describe", "fugue/shout", "--json"}).out);
    }

    void nodeListFiltersByPortType() {
        const Outcome o = fugue({"node", "list", "--type", "image", "--json"});
        QCOMPARE(o.exitCode, 0);
        QCOMPARE(ids(o.json().value("data").toObject().value("nodes").toArray()),
                 (QStringList{"io.github.alice.tools/sharpen"}));
        QCOMPARE(fugue({"node", "list", "--type", "not a type!", "--json"}).firstCode(), QString("usage"));
    }

    void nodeDescribeGivesFullManifestsInOrderGiven() {
        const Outcome o = fugue({"node", "describe", "io.github.alice.tools/sharpen", "fugue/shout", "--json"});
        QCOMPARE(o.exitCode, 0);
        const QJsonArray nodes = o.json().value("data").toObject().value("nodes").toArray();
        QCOMPARE(nodes.size(), 2);
        QCOMPARE(nodes.at(0).toObject().value("id").toString(), QString("io.github.alice.tools/sharpen"));
        QCOMPARE(nodes.at(0).toObject().value("inputs").toArray().at(0).toObject().value("name").toString(),
                 QString("in"));
        QCOMPARE(nodes.at(1).toObject().value("id").toString(), QString("fugue/shout"));
        // Each node's help page (#946), in the same order.
        const QJsonArray help = o.json().value("data").toObject().value("help").toArray();
        QCOMPARE(help.size(), 2);
        QVERIFY(help.at(0).toString().contains("`io.github.alice.tools/sharpen`"));
        QVERIFY(help.at(0).toString().contains("## "));
    }

    void nodeDescribeUnknownTypeNamesIt() {
        const Outcome o = fugue({"node", "describe", "fugue/shout", "fugue/nope", "--json"});
        QCOMPARE(o.exitCode, 1);
        QCOMPARE(o.firstCode(), QString("unknown_node_type"));
        QVERIFY(o.firstMessage().contains("fugue/nope"));
    }

    // The manifest folder is a test hook; the app people install does not have it.
    void theShippedBinaryLoadsNoNodeTypesFromTheEnvironment() {
        const Outcome o = fugue({"node", "list", "--json"}, fugueBinary()); // FUGUE_NODE_MANIFESTS is set
        QCOMPARE(o.exitCode, 0);
        const QStringList listed = ids(o.json().value("data").toObject().value("nodes").toArray());
        QVERIFY(!listed.contains("fugue/shout")); // a test fake, from the folder
        QVERIFY(!listed.contains("io.github.alice.tools/sharpen"));
    }

    // The built-in manifests are compiled into the binary as resources: the real `fugue`
    // knows fugue/text, so a workflow using it has no unknown_node_type.
    void theShippedBinaryKnowsTheBuiltInNodes() {
        write(m_dir.filePath("text.fugue"), flow("\"t\": {\"type\": \"fugue/text\", \"version\": \"1.0.0\", "
                                       "\"inputs\": {\"text\": \"hello\"}}"));
        const Outcome o = fugue({"validate", m_dir.filePath("text.fugue"), "--json"}, fugueBinary());
        QVERIFY2(!o.out.contains("unknown_node_type"), o.out.constData());
        const Outcome list = fugue({"node", "list", "--json"}, fugueBinary());
        QVERIFY2(ids(list.json().value("data").toObject().value("nodes").toArray()).contains("fugue/text"),
                 list.out.constData());
    }

    // A hidden row keeps its value, and `validate` and `describe` say it is not used (#429).
    void validateAndDescribeSayWhichInputsAreNotUsed() {
        write(m_dir.filePath("pad.fugue"),
              flow("\"m\": {\"type\": \"fugue/solid-mask\", \"version\": \"1.0.0\", \"inputs\": {}}, "
                   "\"p\": {\"type\": \"fugue/pad\", \"version\": \"1.2.0\", \"inputs\": "
                   "{\"image\": {\"from\": \"m.mask\"}, \"fill\": \"gray\", \"blur\": 7}}"));
        Outcome o = fugue({"validate", m_dir.filePath("pad.fugue"), "--json"}, fugueBinary());
        const QJsonArray unused = o.json().value("data").toObject().value("nodes").toObject().value("p").toObject().value("not_used").toArray();
        QVERIFY2(unused.size() == 1, o.out.constData());
        QCOMPARE(unused.at(0).toObject().value("input").toString(), QString("blur"));
        QCOMPARE(unused.at(0).toObject().value("why").toString(), QString("Applies only when Fill is edge-blur."));
        o = fugue({"validate", m_dir.filePath("pad.fugue")}, fugueBinary());
        QVERIFY2(o.out.contains("not used: blur: Applies only when Fill is edge-blur."), o.out.constData());
        o = fugue({"workflow", "describe", m_dir.filePath("pad.fugue")}, fugueBinary());
        QVERIFY2(o.out.contains("not used p.blur: Applies only when Fill is edge-blur."), o.out.constData());
    }

    // --- workflows ---

    void validateReportsDocumentErrors() {
        Outcome o = fugue({"validate", m_dir.filePath("missing.fugue"), "--json"});
        QCOMPARE(o.exitCode, 1);
        QCOMPARE(o.firstCode(), QString("file_not_found"));

        write(m_dir.filePath("bad.fugue"), "{not json");
        o = fugue({"validate", m_dir.filePath("bad.fugue"), "--json"});
        QCOMPARE(o.exitCode, 1);
        QCOMPARE(o.firstCode(), QString("invalid_json"));

        write(m_dir.filePath("future.fugue"), "{\"fugue\": 99, \"graph\": {\"nodes\": {}}}");
        o = fugue({"validate", m_dir.filePath("future.fugue"), "--json"});
        QCOMPARE(o.firstCode(), QString("unsupported_format_version"));
    }

    void validateAcceptsAGoodDocument() {
        const Outcome o = fugue({"validate", workflow(), "--json"});
        QCOMPARE(o.exitCode, 0);
        QCOMPARE(o.json().value("ok").toBool(), true);
        QCOMPARE(o.json().value("data").toObject().value("valid").toBool(), true);
        QVERIFY(!o.json().contains("warnings")); // none to report
    }

    void workflowValidateIsTheSameCommand() {
        QCOMPARE(fugue({"workflow", "validate", workflow(), "--json"}).out,
                 fugue({"validate", workflow(), "--json"}).out);
    }

    void workflowNewWritesAnEmptyDocumentAndRefusesToOverwrite() {
        const QString path = m_dir.filePath("made.fugue");
        Outcome o = fugue({"workflow", "new", path, "--json"});
        QCOMPARE(o.exitCode, 0);
        QVERIFY(QFile::exists(path));
        QCOMPARE(fugue({"validate", path, "--json"}).exitCode, 0);
        o = fugue({"workflow", "new", path, "--json"});
        QCOMPARE(o.exitCode, 1);
        QCOMPARE(o.firstCode(), QString("usage"));
    }

    // 11.10: the templates, and a new workflow made from one, for agents as for the window.
    void templatesAreListedAndANewWorkflowIsMadeFromOne() {
        write(m_dir.filePath("templates/shouty/template.json"), shoutyAbout);
        write(m_dir.filePath("templates/shouty/workflow.fugue"), shoutyWorkflow);
        Outcome o = fugue({"template", "list", "--json"});
        QCOMPARE(o.exitCode, 0);
        const QJsonArray listed = o.json().value("data").toObject().value("templates").toArray();
        QCOMPARE(listed.size(), 1);
        const QJsonObject shouty = listed.at(0).toObject();
        QCOMPARE(shouty.value("id").toString(), QString("shouty"));
        QCOMPARE(shouty.value("title").toString(), QString("Shouty"));
        QCOMPARE(shouty.value("description").toString(), QString("Says hi."));
        QCOMPARE(shouty.value("own").toBool(), false);
        QVERIFY(QFileInfo(shouty.value("folder").toString()).isDir());
        QCOMPARE(fugue({"templates", "list"}).out.contains("shouty"), true); // the plural too
        // A broken template is left out, with a warning naming it.
        write(m_dir.filePath("templates/broken/template.json"), "{ not json");
        write(m_dir.filePath("templates/broken/workflow.fugue"), shoutyWorkflow);
        o = fugue({"template", "list", "--json"});
        QCOMPARE(o.exitCode, 0);
        QCOMPARE(o.json().value("data").toObject().value("templates").toArray().size(), 1);
        const QJsonArray warnings = o.json().value("warnings").toArray();
        QCOMPARE(warnings.size(), 1);
        QVERIFY(warnings.at(0).toObject().value("message").toString().contains("broken"));

        const QString path = m_dir.filePath("from-template.fugue");
        o = fugue({"workflow", "new", path, "--template", "shouty", "--json"});
        QCOMPARE(o.exitCode, 0);
        QCOMPARE(fugue({"validate", path, "--json"}).exitCode, 0);
        o = fugue({"workflow", "new", m_dir.filePath("other.fugue"), "--template", "nope", "--json"});
        QCOMPARE(o.exitCode, 1);
        QCOMPARE(o.firstCode(), QString("usage"));
        QVERIFY(!QFile::exists(m_dir.filePath("other.fugue")));
    }

    // Spec 4.5, 11.10: the workflow's first note is the template's "How to use": `template show` prints it as written, and `template list`
    // carries it. A template whose workflow has no note says so; an unknown id is a usage error naming the valid ones.
    void aTemplateShowsItsFirstNoteAsHowToUse() {
        const QScopeGuard tidy([this] {
            for (const char *id : {"noted", "bare"})
                QDir(m_dir.filePath(QString("templates/") + id)).removeRecursively();
        });
        write(m_dir.filePath("templates/noted/template.json"), R"({"title": "Noted", "description": "Shouts."})");
        write(m_dir.filePath("templates/noted/workflow.fugue"),
              // (A `#` in a raw string makes moc read the rest as a directive and emit nothing: written as \u0023, which the JSON reader turns back.)
              R"({"fugue": 1, "graph": {"nodes": {"c": {"type": "fugue/shout", "version": "1.0.0", "inputs": {"in": "hi"}}}},
                  "layout": {"comments": [{"id": "c1", "text": "\u0023 How to use\n\n1. Type in [Shout](node:c)\u0007.\n2. Press **Run**.", "pos": [0, 0], "size": [200, 0]},
                                          {"id": "c2", "text": "Second note", "pos": [0, 100], "size": [200, 0]}]}})");
        write(m_dir.filePath("templates/bare/template.json"), R"({"title": "Bare"})");
        write(m_dir.filePath("templates/bare/workflow.fugue"), shoutyWorkflow);
        Outcome o = fugue({"template", "show", "noted", "--json"});
        QCOMPARE(o.exitCode, 0);
        const QJsonObject data = o.json().value("data").toObject();
        QCOMPARE(data.value("how_to_use").toString(), QString("# How to use\n\n1. Type in [Shout](node:c).\n2. Press **Run**."));
        QCOMPARE(data.value("title").toString(), QString("Noted"));
        o = fugue({"template", "show", "noted"});
        QVERIFY2(o.out.contains("Noted\n\nShouts.\n\n# How to use\n\n1. Type in"), o.out.constData());
        QVERIFY(!o.out.contains("Second note"));
        o = fugue({"template", "show", "bare"});
        QVERIFY(o.out.contains("No how-to-use note"));
        o = fugue({"template", "list", "--json"});
        for (const QJsonValue t : o.json().value("data").toObject().value("templates").toArray())
            if (t.toObject().value("id").toString() == "noted")
                QVERIFY(t.toObject().value("how_to_use").toString().startsWith("# How to use"));
        o = fugue({"template", "show", "nope", "--json"});
        QCOMPARE(o.exitCode, 1);
        QCOMPARE(o.firstCode(), QString("usage"));
    }

    // 11.10: `community` in `template list --json` and a mark in the plain list; one that breaks the rule is a warning, not listed.
    void aCommunityTemplateIsMarkedAndTheRuleIsKept() {
        const QScopeGuard tidy([this] { // others count templates
            for (const char *id : {"crowd", "solo", "packed"})
                QDir(m_dir.filePath(QString("templates/") + id)).removeRecursively();
        });
        write(m_dir.filePath("templates/crowd/template.json"), R"({"title": "Crowd", "community": {"author": "Ann", "issue": 5}})");
        write(m_dir.filePath("templates/crowd/workflow.fugue"), shoutyWorkflow);
        write(m_dir.filePath("templates/solo/template.json"), shoutyAbout);
        write(m_dir.filePath("templates/solo/workflow.fugue"), shoutyWorkflow);
        write(m_dir.filePath("templates/packed/template.json"), R"({"title": "Packed", "community": {"author": "Bo"}})");
        write(m_dir.filePath("templates/packed/workflow.fugue"),
              R"({"fugue": 1, "graph": {"nodes": {"c": {"type": "io.example.tools/sharpen", "version": "1.0.0"}}}})");
        Outcome o = fugue({"template", "list", "--json"});
        QCOMPARE(o.exitCode, 0);
        QJsonObject byId;
        for (const QJsonValue t : o.json().value("data").toObject().value("templates").toArray())
            byId.insert(t.toObject().value("id").toString(), t);
        QVERIFY(byId.contains("crowd") && byId.contains("solo") && !byId.contains("packed"));
        const QJsonObject crowd = byId.value("crowd").toObject().value("community").toObject();
        QCOMPARE(crowd.value("author").toString(), QString("Ann"));
        QCOMPARE(crowd.value("issue").toInt(), 5);
        QCOMPARE(crowd.value("url").toString(), QString("https://github.com/bmaltais/fugue-workflows/issues/5"));
        QCOMPARE(byId.value("solo").toObject().value("community").toBool(true), false);
        QCOMPARE(byId.value("solo").toObject().value("canvas_action").toBool(true), false);
        const QJsonArray warnings = o.json().value("warnings").toArray();
        QString packed;
        for (const QJsonValue w : warnings)
            if (w.toObject().value("message").toString().contains("Template packed"))
                packed = w.toObject().value("message").toString();
        QVERIFY2(packed.contains("io.example.tools/sharpen"), qPrintable(packed));
        QVERIFY(fugue({"template", "list"}).out.contains("[community, by Ann]"));
        // A canvas action is listed, marked.
        write(m_dir.filePath("templates/solo/workflow.fugue"),
              R"({"fugue": 1, "action": {"format": 1, "name": "Act"}, "graph": {"nodes": {"c": {"type": "fugue/shout", "version": "1.0.0", "inputs": {"text": "hi"}}}}})");
        o = fugue({"template", "list", "--json"});
        for (const QJsonValue t : o.json().value("data").toObject().value("templates").toArray())
            if (t.toObject().value("id").toString() == "solo")
                QCOMPARE(t.toObject().value("canvas_action").toBool(), true);
        QVERIFY(fugue({"template", "list"}).out.contains("[canvas action]"));
    }

    // #118: a template that carries the pack its nodes need says so; the CLI names the commands
    // that install it (with the usual question) and never installs it itself.
    void aTemplateThatCarriesAPackSaysHowToInstallIt() {
        const QScopeGuard tidy([this] { QDir(m_dir.filePath("templates/carrier")).removeRecursively(); }); // others count templates
        write(m_dir.filePath("templates/carrier/template.json"), R"({"title": "Carrier"})");
        write(m_dir.filePath("templates/carrier/workflow.fugue"),
              R"({"fugue": 1, "graph": {"nodes": {"c": {"type": "io.example.tools/sharpen", "version": "1.0.0"}}}})");
        write(m_dir.filePath("templates/carrier/packs/io.example.tools/pack.json"),
              R"({"manifest": 1, "id": "io.example.tools", "version": "1.0.0"})");
        Outcome o = fugue({"template", "list", "--json"});
        QCOMPARE(o.exitCode, 0);
        const QJsonObject listed = o.json().value("data").toObject().value("templates").toArray().at(0).toObject();
        QCOMPARE(listed.value("needed_packs").toArray().at(0).toString(), QString("io.example.tools"));
        const QJsonObject carried = listed.value("carried_packs").toArray().at(0).toObject();
        QCOMPARE(carried.value("id").toString(), QString("io.example.tools"));
        QCOMPARE(carried.value("version").toString(), QString("1.0.0"));
        QVERIFY(QFileInfo(carried.value("folder").toString() + "/pack.json").isFile());

        o = fugue({"workflow", "new", m_dir.filePath("carried.fugue"), "--template", "carrier", "--json"});
        QCOMPARE(o.exitCode, 0);
        QCOMPARE(o.json().value("data").toObject().value("carried_packs").toArray().size(), 1);
        o = fugue({"workflow", "new", m_dir.filePath("carried2.fugue"), "--template", "carrier"});
        QVERIFY2(o.out.contains("fugue pack add"), qPrintable(o.out));
    }

    // #89: the models a workflow or template names and lacks, downloaded into the model folder,
    // kept only when the hash is the handle's.
    void modelGetDownloadsWhatAWorkflowLacks() {
        const QByteArray bytes = "the model's bytes";
        ServerThread server({{"/m.safetensors", bytes}, {"/wrong.safetensors", "another file"}});
        const QString origin = QString::fromLatin1(server.origin());
        const QString path = m_dir.filePath("needs-model.fugue");
        write(path, workflowNamingModel(sha256(bytes), origin + "/m.safetensors"));

        Outcome o = fugue({"model", "get", path, "--json"});
        QVERIFY2(o.exitCode == 0, o.out.constData());
        const QJsonArray downloaded = o.json().value("data").toObject().value("downloaded").toArray();
        QCOMPARE(downloaded.size(), 1);
        const QString file = m_dir.filePath("data/fugue/models/loras/m.safetensors");
        QCOMPARE(downloaded.at(0).toObject().value("path").toString(), file);
        QFile got(file);
        QVERIFY(got.open(QIODevice::ReadOnly));
        QCOMPARE(got.readAll(), bytes);
        QVERIFY(o.err.contains("Downloading m.safetensors"));

        // Here now, by its remembered hash: nothing to fetch.
        o = fugue({"models", "get", path, "--json"});
        QCOMPARE(o.exitCode, 0);
        QCOMPARE(o.json().value("data").toObject().value("downloaded").toArray().size(), 0);
        QCOMPARE(o.json().value("data").toObject().value("here").toInt(), 1);
        QCOMPARE(server.requests(), 1);

        // Another file at the source is not kept.
        write(path, workflowNamingModel(sha256("not this"), origin + "/wrong.safetensors"));
        QFile::remove(file);
        o = fugue({"model", "get", path, "--json"});
        QCOMPARE(o.exitCode, 1);
        QCOMPARE(o.firstCode(), QString("download_mismatch"));
        QVERIFY(QDir(m_dir.filePath("data/fugue/models/loras")).isEmpty());

        // A template by its id; a folder that is not a model folder; neither file nor template.
        write(m_dir.filePath("templates/needs/template.json"), R"({"title": "Needs a model"})");
        write(m_dir.filePath("templates/needs/workflow.fugue"), workflowNamingModel(sha256(bytes), origin + "/m.safetensors"));
        o = fugue({"model", "get", "needs", "--json"});
        QVERIFY2(o.exitCode == 0, o.out.constData());
        QCOMPARE(o.json().value("data").toObject().value("downloaded").toArray().size(), 1);
        o = fugue({"model", "get", "needs", "--into", m_dir.filePath("elsewhere"), "--json"});
        QCOMPARE(o.exitCode, 1);
        QCOMPARE(o.firstCode(), QString("usage"));
        QCOMPARE(fugue({"model", "get", "nothing-by-this-name", "--json"}).firstCode(), QString("usage"));
        // The other tests share these folders.
        QDir(m_dir.filePath("data/fugue/models/loras")).removeRecursively();
        QDir(m_dir.filePath("templates/needs")).removeRecursively();
    }

    void workflowDescribeSummarisesNodesAndLinks() {
        QJsonObject doc{{"fugue", 1},
                        {"graph", QJsonObject{{"nodes", QJsonObject{
                                                   {"a", QJsonObject{{"type", "fugue/shout"}, {"version", "1.0.0"}}},
                                                   {"b", QJsonObject{{"type", "fugue/shout"},
                                                                     {"version", "1.0.0"},
                                                                     {"inputs", QJsonObject{{"in", QJsonObject{{"from", "a.out"}}}}}}}}}}}};
        write(m_dir.filePath("two.fugue"), QJsonDocument(doc).toJson());
        const Outcome o = fugue({"workflow", "describe", m_dir.filePath("two.fugue"), "--json"});
        QCOMPARE(o.exitCode, 0);
        const QJsonObject data = o.json().value("data").toObject();
        QCOMPARE(data.value("nodes").toArray().size(), 2);
        QCOMPARE(data.value("links").toArray().size(), 1);
    }

    // #91: the workflow packed to share, as File > Export for sharing writes it.
    void workflowExportWritesAPackageToShare() {
        const QString out = m_dir.filePath("shared.fuguepack");
        Outcome o = fugue({"workflow", "export", workflow(), "--share", "--no-prompts", "--no-layout", "--out", out, "--json"});
        QVERIFY2(o.exitCode == 0, o.out.constData());
        QCOMPARE(o.json().value("data").toObject().value("file").toString(), out);
        QFile zip(out);
        QVERIFY(zip.open(QIODevice::ReadOnly));
        QCOMPARE(zip.read(4), QByteArray("PK\x03\x04", 4));
        // Never over a file; only the share copy is an export.
        QCOMPARE(fugue({"workflow", "export", workflow(), "--share", "--out", out, "--json"}).exitCode, 1);
        QCOMPARE(fugue({"workflow", "export", workflow(), "--json"}).firstCode(), QString("usage"));
    }

    // --- models (8.9, 13.1) ---

    void modelListShowsTheFilesOnDiskWithAHandleOnceHashed() {
        // Fugue's own models folder, and a ComfyUI folder under Extra model folders.
        const QString comfy = m_dir.filePath("comfy");
        write(m_dir.filePath("config/fugue/settings.json"), QJsonDocument(QJsonObject{
                                                                {"model_paths", QJsonArray{comfy}}}).toJson());
        write(m_dir.filePath("data/fugue/models/loras/mine.gguf"), "abc");
        write(comfy + "/loras/style/detail.safetensors", "abc");
        write(comfy + "/loras/notes.txt", "not a model");

        const Outcome listed = fugue({"model", "list", "--type", "fugue/test-lora", "--json"});
        QCOMPARE(listed.exitCode, 0);
        const QJsonArray models = listed.json().value("data").toObject().value("models").toArray();
        QCOMPARE(models.size(), 2);
        const QJsonObject mine = models.at(0).toObject();
        QCOMPARE(mine.value("source").toString(), QString("disk"));
        QCOMPARE(mine.value("type").toString(), QString("fugue/test-lora"));
        QCOMPARE(mine.value("name").toString(), QString("mine.gguf"));
        QCOMPARE(mine.value("folder").toString(), m_dir.filePath("data/fugue/models/loras"));
        QCOMPARE(mine.value("size").toInt(), 3);
        // Listing reads no model file: no hash, so no handle yet.
        QCOMPARE(mine.value("hashed").toBool(), false);
        QVERIFY(!mine.contains("handle"));
        QCOMPARE(models.at(1).toObject().value("name").toString(), QString("style/detail.safetensors"));

        // --hash hashes each file once and gives full handles.
        const Outcome hashed = fugue({"model", "list", "--type", "fugue/test-lora", "--hash", "--json"});
        QCOMPARE(hashed.exitCode, 0);
        QVERIFY2(hashed.err.contains("Hashing"), hashed.err.constData());
        const QString abc = "sha256:ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
        const QJsonObject detail =
            hashed.json().value("data").toObject().value("models").toArray().at(1).toObject();
        QCOMPARE(detail.value("handle").toObject(),
                 (QJsonObject{{"resource", "fugue/test-lora"}, {"name", "style/detail.safetensors"}, {"hash", abc}}));
        // Remembered: the next listing has them without --hash, and reads nothing.
        const Outcome again = fugue({"model", "list", "--json"});
        QVERIFY(!again.err.contains("Hashing"));
        const QJsonArray all = again.json().value("data").toObject().value("models").toArray();
        QCOMPARE(all.at(0).toObject().value("handle").toObject().value("hash").toString(), abc);
        // For people: one line per model.
        const Outcome text = fugue({"model", "list"});
        QVERIFY2(text.out.contains("fugue/test-lora  style/detail.safetensors  sha256:ba7816bf8f01…"), text.out.constData());
        QFile::remove(m_dir.filePath("config/fugue/settings.json"));
    }

    void aFileThatCannotBeReadIsAWarningWithNoHandle() {
        const QString path = m_dir.filePath("data/fugue/models/loras/locked.safetensors");
        write(path, "abc");
        QVERIFY(QFile::setPermissions(path, QFileDevice::Permissions()));
        const Outcome o = fugue({"model", "list", "--type", "fugue/test-lora", "--hash", "--json"});
        QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        QFile::remove(path);
        QCOMPARE(o.exitCode, 0);
        const QJsonObject json = o.json();
        bool listed = false;
        for (const QJsonValue &each : json.value("data").toObject().value("models").toArray())
            if (each.toObject().value("name") == "locked.safetensors") {
                listed = true;
                QVERIFY(!each.toObject().contains("handle"));
                QCOMPARE(each.toObject().value("hashed").toBool(), false);
            }
        QVERIFY(listed);
        QCOMPARE(json.value("warnings").toArray().size(), 1);
        const QJsonObject warning = json.value("warnings").toArray().at(0).toObject();
        QCOMPARE(warning.value("code").toString(), QString("media_unreadable"));
        QCOMPARE(warning.value("severity").toString(), QString("warning"));
    }

    void modelListTakesOnlyAResourceType() {
        const Outcome o = fugue({"model", "list", "--type", "image", "--json"});
        QCOMPARE(o.exitCode, 1);
        QCOMPARE(o.firstCode(), QString("usage"));
        QCOMPARE(o.json().value("errors").toArray().at(0).toObject().value("valid").toArray(),
                 QJsonArray{"fugue/test-lora"});
    }

    // #735 step 2: `model get --on HOST` has a paired host fetch what is not here. The host named must be paired; a model its kept list has is left
    // (no request is needed for it); one that cannot be fetched (no size recorded) is said, not guessed. The fetch itself is the engine's
    // (test_host_models); a paired host is never on loopback, so no fake can stand in for it here.
    void modelGetOnAHostLeavesWhatItHasAndSaysWhatItCannotFetch() {
        const QString address = QStringLiteral("http://gx10.invalid:8787");
        const auto cleanUp = qScopeGuard([this] {
            QFile::remove(m_dir.filePath("config/fugue/providers.json"));
            QDir(m_dir.filePath("state/fugue/host_models")).removeRecursively();
        });
        const QString path = m_dir.filePath("needs-model.fugue");
        const QByteArray bytes = "the model's bytes";
        write(path, workflowNamingModel(sha256(bytes), "https://huggingface.co/o/r/resolve/" + QString(40, 'a') + "/m.safetensors"));
        // No paired host at all, and one that is not named: usage, listing the paired ones.
        Outcome o = fugue({"model", "get", path, "--on", "gx10", "--json"});
        QCOMPARE(o.exitCode, 1);
        QCOMPARE(o.firstCode(), QString("usage"));
        write(m_dir.filePath("config/fugue/providers.json"),
              QJsonDocument(QJsonObject{{"providers", QJsonArray{QJsonObject{{"name", "gx10"}, {"type", "fugue-helper"}, {"address", address}, {"key", "k"}}}}})
                  .toJson());
        o = fugue({"model", "get", path, "--on", "nope", "--json"});
        QCOMPARE(o.firstCode(), QString("usage"));
        QVERIFY2(o.out.contains("gx10"), o.out.constData()); // the paired host that exists, as `valid`
        // The host's kept list has the file: nothing to do, and nothing is downloaded here.
        const QString file = QString::fromLatin1(QCryptographicHash::hash(("gx10\n" + address).toUtf8(), QCryptographicHash::Sha256).toHex().left(24));
        write(m_dir.filePath("state/fugue/host_models/" + file + ".json"),
              QJsonDocument(QJsonObject{{"host", "gx10"}, {"supported", true}, {"fetched_at", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
                                        {"models", QJsonArray{QJsonObject{{"name", "loras/m.safetensors"}, {"size", 17}, {"sha256", sha256(bytes).mid(7)}, {"folder", "loras"}}}}})
                  .toJson());
        o = fugue({"model", "get", path, "--on", "gx10", "--json"});
        QVERIFY2(o.exitCode == 0, o.out.constData());
        QCOMPARE(o.json().value("data").toObject().value("on_host").toInt(), 1);
        QCOMPARE(o.json().value("data").toObject().value("fetched").toArray().size(), 0);
        QVERIFY(!QFileInfo::exists(m_dir.filePath("data/fugue/models/loras/m.safetensors")));
        // Another file: the workflow records no size, so the host cannot be asked to check one.
        write(path, workflowNamingModel(sha256("not this"), "https://huggingface.co/o/r/resolve/" + QString(40, 'a') + "/m.safetensors"));
        o = fugue({"model", "get", path, "--on", "gx10", "--json"});
        QCOMPARE(o.exitCode, 1);
        QCOMPARE(o.firstCode(), QString("download_failed"));
        QVERIFY2(o.out.contains("records no size"), o.out.constData());
    }

    // #735: a paired helper's kept list is in `model list`: its models as `source: host`, and `hosts` says when each list was fetched.
    // Nothing is asked of the host (the address names no machine); `--host` narrows to one helper and refuses a name that is none.
    void modelListShowsThePairedHostsKeptModels() {
        const QString address = QStringLiteral("http://gx10.example:8787");
        const auto cleanUp = qScopeGuard([this] {
            QFile::remove(m_dir.filePath("config/fugue/providers.json"));
            QDir(m_dir.filePath("state/fugue/host_models")).removeRecursively();
        });
        write(m_dir.filePath("config/fugue/providers.json"),
              QJsonDocument(QJsonObject{{"providers", QJsonArray{QJsonObject{{"name", "gx10"}, {"type", "fugue-helper"}, {"address", address}, {"key", "k"}}}}})
                  .toJson());
        const QString file = QString::fromLatin1(QCryptographicHash::hash(("gx10\n" + address).toUtf8(), QCryptographicHash::Sha256).toHex().left(24));
        const QString hash(64, 'a');
        write(m_dir.filePath("state/fugue/host_models/" + file + ".json"),
              QJsonDocument(QJsonObject{{"host", "gx10"}, {"supported", true}, {"fetched_at", "2026-11-28T10:00:00Z"},
                                        {"models", QJsonArray{QJsonObject{{"name", "loras/x.safetensors"}, {"size", 10}, {"sha256", hash}, {"folder", "loras"}}}}})
                  .toJson());
        const Outcome all = fugue({"model", "list", "--type", "fugue/test-lora", "--json"});
        QCOMPARE(all.exitCode, 0);
        const QJsonObject data = all.json().value("data").toObject();
        QCOMPARE(data.value("hosts").toArray().at(0).toObject().value("fetched_at").toString(), QString("2026-11-28T10:00:00Z"));
        bool found = false;
        for (const QJsonValue &each : data.value("models").toArray())
            if (each.toObject().value("source") == "host") {
                found = true;
                QCOMPARE(each.toObject().value("host").toString(), QString("gx10"));
                QCOMPARE(each.toObject().value("handle").toObject().value("hash").toString(), "sha256:" + hash);
            }
        QVERIFY2(found, all.out.constData());
        const Outcome only = fugue({"model", "list", "--host", "gx10", "--json"});
        QCOMPARE(only.exitCode, 0);
        for (const QJsonValue &each : only.json().value("data").toObject().value("models").toArray())
            QCOMPARE(each.toObject().value("source").toString(), QString("host")); // no files on disk, no provider's models
        const Outcome nobody = fugue({"model", "list", "--host", "nope", "--json"});
        QCOMPARE(nobody.exitCode, 1);
        QCOMPARE(nobody.firstCode(), QString("usage"));
        QCOMPARE(nobody.json().value("errors").toArray().at(0).toObject().value("valid").toArray(), QJsonArray{"gx10"});
    }

    void modelListShowsWhatProvidersOffer() {
        // omarchy-local-ai's state on a paired machine (tests/engine/data/omarchy): the paired
        // host lab is offline, so its image model is listed as unavailable with why. studio is
        // asked on a port where nothing listens, so it lists nothing.
        const QString data = (fugueSourceDir() + QStringLiteral("/tests/engine/data/omarchy/"));
        const QString state = m_dir.filePath("home/.local/state/omarchy/agent-local");
        const QString config = m_dir.filePath("home/.config/omarchy/agent-local");
        for (const char *name : {"status.json", "network.json"}) {
            QFile file(data + name);
            QVERIFY(file.open(QIODevice::ReadOnly));
            write(state + "/" + name, file.readAll().replace("https://studio.tail1234.ts.net/", "http://127.0.0.1:9/"));
        }
        write(config + "/key", "local-test-key");
        write(config + "/remotes/lab.key", "lab-test-key");
        const Outcome o = fugue({"model", "list", "--json"});
        QDir(m_dir.filePath("home/.local/state/omarchy")).removeRecursively();
        QDir(m_dir.filePath("home/.config/omarchy")).removeRecursively();
        QCOMPARE(o.exitCode, 0);
        bool lab = false;
        for (const QJsonValue &each : o.json().value("data").toObject().value("models").toArray()) {
            const QJsonObject model = each.toObject();
            if (model.value("source") == "provider" && model.value("provider") == "lab") {
                lab = true;
                QCOMPARE(model.value("type").toString(), QString("fugue/image-model"));
                QCOMPARE(model.value("status").toString(), QString("unavailable"));
                QVERIFY(model.value("note").toString().contains("lab is offline"));
                QVERIFY(model.value("handle").toObject().contains("name"));
            }
        }
        QVERIFY2(lab, o.out.constData());
    }

    // --- later milestones ---

    void laterMilestoneCommandsAreParsedAndSayNotAvailable() {
        for (const QStringList &args : QList<QStringList>{
                 {"command", "list"}, // provider list is built (#403 part 4); the plural alias of it is test_cli_budget's
             }) {
            const Outcome o = fugue(args + QStringList{"--json"});
            QVERIFY2(o.exitCode == 1, qPrintable(args.join(' ')));
            QVERIFY2(o.firstCode() == "usage", qPrintable(args.join(' ')));
            QVERIFY2(o.firstMessage().contains("not available in this version"), qPrintable(args.join(' ')));
        }
        // A wrong subcommand is still a plain usage error.
        QVERIFY(!fugue({"cache", "bogus", "--json"}).firstMessage().contains("not available"));
    }

    // --- runs ---

    void runsListIsEmptyWithNoRuns() {
        const Outcome o = fugue({"runs", "list", "--json"});
        QCOMPARE(o.exitCode, 0);
        QCOMPARE(o.json().value("data").toObject().value("runs").toArray().size(), 0);
    }

    void unknownRunIsReportedByEveryRunsCommand() {
        for (const char *sub : {"status", "events", "result", "cancel"}) {
            const Outcome o = fugue({"runs", QString(sub), "nope-1", "--json"});
            QVERIFY2(o.exitCode == 1, qPrintable(sub));
            QVERIFY2(o.firstCode() == "unknown_run", qPrintable(sub));
        }
    }

    void runsListShowsNewestFirstWithStatus() {
        makeRun("20261118-100000-000-aaaa", "ok");
        makeRun("20261119-100000-000-bbbb", "failed");
        const Outcome o = fugue({"runs", "list", "--json"});
        QCOMPARE(o.exitCode, 0);
        const QJsonArray runs = o.json().value("data").toObject().value("runs").toArray();
        QCOMPARE(runs.size(), 2);
        QCOMPARE(runs.at(0).toObject().value("id").toString(), QString("20261119-100000-000-bbbb"));
        QCOMPARE(runs.at(0).toObject().value("status").toString(), QString("failed"));
        QCOMPARE(runs.at(1).toObject().value("status").toString(), QString("ok"));
    }

    void runsStatusShowsStateAndPerNodeProgress() {
        const Outcome o = fugue({"runs", "status", "20261118-100000-000-aaaa", "--json"});
        QCOMPARE(o.exitCode, 0);
        const QJsonObject data = o.json().value("data").toObject();
        QCOMPARE(data.value("id").toString(), QString("20261118-100000-000-aaaa"));
        QCOMPARE(data.value("status").toString(), QString("ok"));
        const QJsonObject nodes = data.value("nodes").toObject();
        QCOMPARE(nodes.value("a").toObject().value("state").toString(), QString("done"));
        QCOMPARE(nodes.value("b").toObject().value("state").toString(), QString("running"));
    }

    void runsEventsReturnsEventsInOrder() {
        const Outcome o = fugue({"runs", "events", "20261118-100000-000-aaaa", "--json"});
        QCOMPARE(o.exitCode, 0);
        const QJsonArray events = o.json().value("data").toObject().value("events").toArray();
        QCOMPARE(events.size(), 7);
        QCOMPARE(events.at(0).toObject().value("event").toString(), QString("run.queued"));
        QCOMPARE(events.at(6).toObject().value("event").toString(), QString("run.done"));
    }

    void runsEventsWithoutJsonPrintsOneEventPerLine() {
        const Outcome o = fugue({"runs", "events", "20261118-100000-000-aaaa"});
        QCOMPARE(o.exitCode, 0);
        const QList<QByteArray> lines = o.out.trimmed().split('\n');
        QCOMPARE(lines.size(), 7);
        QCOMPARE(QJsonDocument::fromJson(lines.at(2)).object().value("event").toString(), QString("node.running"));
    }

    void runsEventsFollowStreamsLinesEvenWithJsonAndEndsAtRunDone() {
        const Outcome o = fugue({"runs", "events", "20261118-100000-000-aaaa", "--follow", "--json"});
        QCOMPARE(o.exitCode, 0);
        const QList<QByteArray> lines = o.out.trimmed().split('\n');
        QCOMPARE(lines.size(), 7);
        QCOMPARE(QJsonDocument::fromJson(lines.last()).object().value("event").toString(), QString("run.done"));
    }

    void runsFollowOfAFailedRunExitsOne() {
        const Outcome o = fugue({"runs", "events", "20261119-100000-000-bbbb", "--follow"});
        QCOMPARE(o.exitCode, 1);
    }

    void runsResultListsNodeOutputs() {
        const Outcome o = fugue({"runs", "result", "20261118-100000-000-aaaa", "--json"});
        QCOMPARE(o.exitCode, 0);
        const QJsonObject data = o.json().value("data").toObject();
        QCOMPARE(data.value("status").toString(), QString("ok"));
        QCOMPARE(data.value("outputs").toObject().value("a").toObject().value("image").toObject().value("path").toString(),
                 QString("/x/a.png"));
    }

    // run.done is appended once by whoever ended the run; run.json is rewritten as the run
    // goes, so a late write there must not bring an ended run back to life.
    void runDoneDecidesTheStatusWhateverRunJsonSays() {
        makeRun("20261122-100000-000-eeee", "running", false);
        auto folder = RunFolder::open(runsRoot(), "20261122-100000-000-eeee");
        folder->appendEvent(QJsonObject{{"event", "run.done"}, {"status", "cancelled"}, {"errors", QJsonArray()}});
        const Outcome o = fugue({"runs", "status", "20261122-100000-000-eeee", "--json"});
        QCOMPARE(o.json().value("data").toObject().value("status").toString(), QString("cancelled"));
    }

    // The items of a mapped node (2.7) stay a list of their own: a progress that names an item and a count does not replace it,
    // and the item a progress named is not left on the node once it is done.
    void runsStatusKeepsTheItemsOfAMappedNode() {
        makeRun("20261124-100000-000-aaaa", "ok", true);
        auto folder = RunFolder::open(runsRoot(), "20261124-100000-000-aaaa");
        for (int i = 0; i < 3; ++i) {
            folder->appendEvent(QJsonObject{{"event", "node.progress"}, {"node", "m"}, {"value", i / 3.0 + 0.1}, {"stage", "s"},
                                            {"message", ""}, {"item", i}, {"items", 3}});
            folder->appendEvent(QJsonObject{{"event", "node.item"}, {"node", "m"}, {"item", i}, {"items", 3}, {"cached", false},
                                            {"key", QString("k%1").arg(i)}, {"outputs", QJsonObject()}});
        }
        folder->appendEvent(QJsonObject{{"event", "node.done"}, {"node", "m"}, {"outputs", QJsonObject()}, {"seconds", 1.0}});
        const Outcome o = fugue({"runs", "status", "20261124-100000-000-aaaa", "--json"});
        const QJsonObject node = o.json().value("data").toObject().value("nodes").toObject().value("m").toObject();
        QCOMPARE(node.value("state").toString(), QString("done"));
        QCOMPARE(node.value("items").toArray().size(), 3);
        QCOMPARE(node.value("items").toArray().at(2).toObject().value("key").toString(), QString("k2"));
        QVERIFY(!node.contains("item"));
        QVERIFY(!node.contains("value"));
    }

    void runsCancelOfARunWithNoWorkerMarksItFailed() {
        makeRun("20261120-100000-000-cccc", "running", false);
        const Outcome o = fugue({"runs", "cancel", "20261120-100000-000-cccc", "--json"});
        QCOMPARE(o.exitCode, 1);
        QCOMPARE(o.firstCode(), QString("internal"));
        const Outcome status = fugue({"runs", "status", "20261120-100000-000-cccc", "--json"});
        QCOMPARE(status.json().value("data").toObject().value("status").toString(), QString("failed"));
        QVERIFY(!status.json().value("data").toObject().value("ended").toString().isEmpty());
    }

    void runsResultKeepsOnlyTheSinksOfTheCompiledGraph() {
        auto folder = RunFolder::create(runsRoot(), "20261121-100000-000-dddd");
        QVERIFY(folder.ok());
        folder->writeState(QJsonObject{{"status", "ok"}});
        const QJsonObject node{{"type", "fugue/show"}, {"version", "1.0.0"}, {"inputs", QJsonObject()}};
        QJsonObject sink = node;
        sink.insert("sink", true);
        folder->writeCompiled(QJsonObject{{"fugue-compiled", 1}, {"source", "sha256:" + QString(64, '0')},
                                          {"nodes", QJsonObject{{"a", node}, {"b", sink}}}, {"skipped", QJsonObject()}});
        for (const char *id : {"a", "b"})
            folder->appendEvent(QJsonObject{{"event", "node.done"}, {"node", QString(id)},
                                            {"outputs", QJsonObject{{"text", QString(id)}}}, {"seconds", 0.1}});
        const Outcome o = fugue({"runs", "result", "20261121-100000-000-dddd", "--json"});
        QCOMPARE(o.exitCode, 0);
        QCOMPARE(o.json().value("data").toObject().value("outputs").toObject().keys(), (QStringList{"b"}));
    }

    // #403: `runs result` lists each node's recorded cost so that they add up to the run's total: a node that failed after it sent a paid job is
    // one of them (its cost is on its node.error), though it made no output.
    void runsResultCostsEveryNodeThatSentAJobTheFailedOnesToo() {
        auto folder = RunFolder::create(runsRoot(), "20261121-100001-000-dddd");
        QVERIFY(folder.ok());
        folder->writeState(QJsonObject{{"status", "failed"}});
        const QJsonObject node{{"type", "fugue/show"}, {"version", "1.0.0"}, {"inputs", QJsonObject()}, {"sink", true}};
        folder->writeCompiled(QJsonObject{{"fugue-compiled", 1}, {"source", "sha256:" + QString(64, '0')},
                                          {"nodes", QJsonObject{{"a", node}, {"b", node}}}, {"skipped", QJsonObject()}});
        const QJsonObject paid{{"usd", 0.025}, {"estimated", true}, {"approximate", false}, {"at_least", false}, {"unknown", false}};
        const QJsonObject lost{{"usd", 0.0}, {"estimated", true}, {"approximate", false}, {"at_least", true}, {"unknown", true}};
        const QJsonObject total{{"usd", 0.025}, {"estimated", true}, {"approximate", false}, {"at_least", true}, {"unknown", false}};
        folder->appendEvent(QJsonObject{{"event", "node.done"}, {"node", "a"}, {"outputs", QJsonObject{{"text", "a"}}}, {"seconds", 0.1}, {"cost", paid}});
        folder->appendEvent(QJsonObject{{"event", "node.error"}, {"node", "b"}, {"error", QJsonObject{{"code", "node_failed"}, {"message", "it broke"}}}, {"cost", lost}});
        folder->appendEvent(QJsonObject{{"event", "run.done"}, {"status", "failed"}, {"errors", QJsonArray()}, {"cost", total}});
        const QJsonObject data = fugue({"runs", "result", "20261121-100001-000-dddd", "--json"}).json().value("data").toObject();
        QCOMPARE(data.value("cost").toObject(), total);
        QCOMPARE(data.value("node_cost").toObject(), (QJsonObject{{"a", paid}, {"b", lost}}));
    }

    // Run to here on a group's card (3.4): the target is the instance, and its result is what the nodes inside it made.
    void runsResultOfAGroupCardTargetListsTheNodesInsideIt() {
        auto folder = RunFolder::create(runsRoot(), "20261123-100000-000-ffff");
        QVERIFY(folder.ok());
        folder->writeState(QJsonObject{{"status", "ok"}});
        const QJsonObject node{{"type", "fugue/show"}, {"version", "1.0.0"}, {"inputs", QJsonObject()}};
        folder->writeCompiled(QJsonObject{{"fugue-compiled", 1}, {"source", "sha256:" + QString(64, '0')},
                                          {"nodes", QJsonObject{{"a", node}, {"g7/b", node}}}, {"skipped", QJsonObject()},
                                          {"target", "g7"}});
        for (const char *id : {"a", "g7/b"})
            folder->appendEvent(QJsonObject{{"event", "node.done"}, {"node", QString(id)},
                                            {"outputs", QJsonObject{{"text", QString(id)}}}, {"seconds", 0.1}});
        const Outcome o = fugue({"runs", "result", "20261123-100000-000-ffff", "--json"});
        QCOMPARE(o.exitCode, 0);
        QCOMPARE(o.json().value("data").toObject().value("outputs").toObject().keys(), (QStringList{"g7/b"}));
    }
};

QTEST_GUILESS_MAIN(TestCli)
#include "test_cli.moc"
