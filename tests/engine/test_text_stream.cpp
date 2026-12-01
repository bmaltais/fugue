// A text model's answer shown as it is written (#837, spec 9.4 `node.text`): reading the stream (serverapi::ChatStream), the scheduler's
// events and the run folder's live.jsonl, and what a face keeps of them (LiveText).
//
// Seams: ChatStream on bytes; Run with a real HttpProvider against the fake HTTP server on the loopback; LiveTexts on events. No model,
// no real network.

#include <QElapsedTimer>
#include <QSignalSpy>
#include <QtTest>

#include "engine/http_provider.h"
#include "engine/live_text.h"
#include "engine/run_times.h"
#include "engine/server_api.h"
#include "fake_http.h"
#include "scheduler_support.h"

using namespace fugue;
using namespace fugue::test;
using serverapi::ChatStream;

namespace {

QByteArray compact(const QJsonObject &object) { return QJsonDocument(object).toJson(QJsonDocument::Compact); }

QByteArray chunk(const QString &content, const char *field = "content") {
    return "data: " + compact({{"choices", QJsonArray{QJsonObject{{"delta", QJsonObject{{field, content}}}}}}}) + "\n\n";
}

const QByteArray kEnd = "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n";

// A text node: its answer is the job's, upper-cased (as a real one cleans it), and what shows of it meanwhile is upper-cased too.
// A text that holds "wait" is hidden as thinking.
class WriterKernel : public ProviderKernel {
public:
    Requirement requirement(const NodeType &, const Values &) const override {
        Requirement requirement;
        requirement.capability = QStringLiteral("text.generate");
        return requirement;
    }
    Result<JobRequest> request(const NodeContext &context, const Selection &selection) override {
        JobRequest request;
        request.capability = QStringLiteral("text.generate");
        request.model = selection.model.handle;
        request.params = QJsonObject{{"prompt", context.input("prompt").text()}};
        return request;
    }
    Result<Values> outputs(const NodeContext &, const Selection &, const JobResult &result) override {
        return Values{{"text", result.outputs.value("text").toString().toUpper()}};
    }
    std::optional<Writing> writing(const JobRequest &, const JobStatus &status) const override {
        ++asked;
        if (status.text == QLatin1String("wait"))
            return Writing{{}, true};
        return Writing{status.text.toUpper(), false};
    }
    mutable std::atomic<int> asked{0};
};

struct Bench {
    Bench() {
        server.listen();
        server.on("GET", "/v1/models", [](const HttpRequest &) { return HttpResponse{200, R"({"data":[{"id":"qwen"}]})"}; });
        server.on("POST", "/v1/chat/completions", [](const HttpRequest &) {
            HttpResponse open{200, {}, "text/event-stream"};
            open.stream = true;
            return open;
        });
        world.type("fugue/writer", "'capabilities': ['text.generate'], 'inputs': [{'name': 'prompt', 'type': 'text'}, {'name': 'max_tokens', 'type': 'number', 'optional': true}],"
                   "'outputs': [{'name': 'text', 'type': 'text'}]", nullptr);
        world.kernels.add("fugue/writer", kernel);
        ProviderInstance instance;
        instance.name = QStringLiteral("My endpoint");
        instance.type = QStringLiteral("http");
        instance.address = QString::fromLatin1(server.origin()) + "/v1";
        world.providers.append(ProviderEntry{instance, std::make_shared<HttpProvider>(instance)});
    }
    CompiledGraph graph(const QString &extra = {}) {
        return world.graph(QStringLiteral("{'g': {'type': 'fugue/writer', 'inputs': {'prompt': 'x'%1}}, 's': {'type': 'fugue/save', 'inputs': {'value': {'from': 'g.text'}}}}")
                               .arg(extra).toUtf8());
    }
    // A run going, its events kept, its stream open on the server.
    void start() {
        folder = std::make_unique<RunFolder>(world.folder());
        run = std::make_unique<Run>(graph(), *folder, world.environment());
        QObject::connect(run.get(), &Run::emitted, run.get(), [this](const QJsonObject &event) {
            events.append(event);
            texts.take(event);
            if (event.value("event") == QLatin1String("node.text"))
                said.append(event);
        });
        run->start();
        QTRY_COMPARE(server.openStreams(), 1);
    }
    QString shown() const { return texts.of("g").text; }
    QString answer() const { return run->outcome().outputs.value("g").value("text").text(); }

    FakeHttpServer server; // outlives the run's provider
    World world;
    std::shared_ptr<WriterKernel> kernel = std::make_shared<WriterKernel>();
    std::unique_ptr<RunFolder> folder;
    std::unique_ptr<Run> run;
    QList<QJsonObject> events, said;
    LiveTexts texts;
};

} // namespace

class TestTextStream : public QObject {
    Q_OBJECT

private slots:
    // --- reading the stream ---

    // Cut anywhere, also inside a character or a line, the same answer comes out as whole.
    void aStreamCutAtAnyByteReadsTheSame() {
        const QString words = QStringLiteral("Füchse 🦊 im Schnee: „leise“");
        const QByteArray bytes = chunk(words.left(9)) + ": keep-alive\r\n\r\n" + chunk(words.mid(9)) + kEnd;
        for (const int step : {1, 2, 3, 7, int(bytes.size())}) {
            ChatStream stream;
            for (qsizetype at = 0; at < bytes.size(); at += step)
                QVERIFY(stream.feed(bytes.mid(at, step), false));
            QVERIFY(stream.feed({}, true));
            QCOMPARE(stream.text, words);
            QVERIFY(stream.finished);
        }
    }

    void aLineWithoutEndIsRefusedBeforeItFillsTheMemory() {
        ChatStream stream;
        const QByteArray block(1 << 20, 'a');
        bool fine = true;
        int fed = 0;
        for (; fine && fed < 64; ++fed)
            fine = stream.feed(block, false);
        QVERIFY(!fine);
        QVERIFY2(fed <= 9, qPrintable(QString::number(fed)));
        QVERIFY(!stream.error.isEmpty());
    }

    void theStatusCarriesTheAnswerUpToItsLimitAndSaysWhenThinkingCameApart() {
        ChatStream stream;
        JobStatus status;
        QVERIFY(stream.feed(chunk("the user wants…", "reasoning"), false));
        stream.report(status);
        QCOMPARE(status.stage, QStringLiteral("thinking"));
        QVERIFY(status.reasoned);
        QVERIFY(status.text.isEmpty());
        QVERIFY(stream.feed(chunk("A fox"), false));
        stream.report(status);
        QCOMPARE(status.text, QStringLiteral("A fox"));
        QCOMPARE(status.stage, QStringLiteral("writing"));
        QVERIFY(stream.feed(chunk(QString(JobStatus::kMaxText, u'a')), false));
        stream.report(status);
        QCOMPARE(status.text, QStringLiteral("A fox")); // stays as it was
        QCOMPARE(stream.text.size(), 5 + JobStatus::kMaxText); // the answer is whole
    }

    void theSpeedIsTheServersOwnWhenItSaysElseNothingOfAShortAnswer() {
        ChatStream brief;
        QVERIFY(brief.feed(chunk("A fox") + kEnd, true));
        QVERIFY(brief.stats().isEmpty());
        ChatStream told;
        QVERIFY(told.feed(chunk("A fox") + "data: {\"choices\":[],\"timings\":{\"predicted_n\":120,\"predicted_per_second\":40.5}}\n\n" + kEnd, true));
        QCOMPARE(told.stats().value("tokens").toDouble(), 120.0);
        QCOMPARE(told.stats().value("tokens_per_second").toDouble(), 40.5);
    }

    // --- the run ---

    void theAnswerGrowsInTheEventsAndOnlyTheWholeIsKept() {
        Bench bench;
        bench.start();
        bench.server.push(chunk("A red "));
        QTRY_COMPARE(bench.shown(), QStringLiteral("A RED "));
        bench.server.push(chunk("fox"));
        QTRY_COMPARE(bench.shown(), QStringLiteral("A RED FOX"));
        QCOMPARE(bench.said.last().value("text").toString(), QStringLiteral("FOX")); // what came since, not the whole again
        QVERIFY(QFile::exists(bench.folder->livePath()));
        qint64 offset = 0;
        QCOMPARE(bench.folder->live(&offset).size(), bench.said.size());
        QVERIFY(bench.folder->live(&offset).isEmpty()); // read once
        bench.server.push(chunk(" in snow.") + kEnd);
        bench.server.endStreams();
        QTRY_VERIFY(bench.run->isFinished());
        QCOMPARE(bench.run->outcome().status, RunStatus::Ok);
        QCOMPARE(bench.answer(), QStringLiteral("A RED FOX IN SNOW."));
        QVERIFY(bench.texts.isEmpty());
        // Nothing of it stays beside the answer: no event of events.jsonl, no live file.
        QVERIFY(!QFile::exists(bench.folder->livePath()));
        for (const QJsonObject &event : bench.folder->events())
            QVERIFY(event.value("event").toString() != QLatin1String("node.text"));
        // The same answer, sent whole by a server that ignores `stream`, is the same result: a hit of neither, the same words.
        QCOMPARE(bench.run->outcome().outputs.value("g").value("text").json(), QJsonValue("A RED FOX IN SNOW."));
    }

    void aServerThatAnswersWholeShowsNothingBeforeAndTheSameAnswer() {
        Bench bench;
        bench.server.on("POST", "/v1/chat/completions", [](const HttpRequest &) {
            return HttpResponse{200, compact({{"choices", QJsonArray{QJsonObject{{"message", QJsonObject{{"content", "A red fox in snow."}}}}}}})};
        });
        const RunFolder folder = bench.world.folder();
        Run run(bench.graph(), folder, bench.world.environment());
        int said = 0;
        connect(&run, &Run::emitted, &run, [&](const QJsonObject &event) { said += event.value("event") == QLatin1String("node.text"); });
        run.start();
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().outputs.value("g").value("text").text(), QStringLiteral("A RED FOX IN SNOW."));
        QCOMPARE(said, 0);
        QVERIFY(!QFile::exists(folder.livePath()));
    }

    void cancelClosesTheStreamAtOnceAndKeepsNothing() {
        Bench bench;
        bench.start();
        bench.server.push(chunk("A red "));
        QTRY_COMPARE(bench.shown(), QStringLiteral("A RED "));
        bench.run->cancel();
        QTRY_COMPARE(bench.server.openStreams(), 0); // the server sees it closed, with nothing more sent
        QTRY_VERIFY(bench.run->isFinished());
        QCOMPARE(bench.run->outcome().status, RunStatus::Cancelled);
        QVERIFY(bench.texts.isEmpty());
        QVERIFY(!QFile::exists(bench.folder->livePath()));
        QFile events(bench.folder->eventsPath());
        QVERIFY(events.open(QIODevice::ReadOnly));
        QVERIFY(!events.readAll().contains("A RED"));
        // Not cached: the node would run again.
        QCOMPARE(checkGraph(bench.graph(), bench.world.environment()).states.value("g"), NodeState::Stale);
    }

    void aStreamThatBreaksFailsTheNodeAndIsNoShortAnswer() {
        Bench bench;
        bench.start();
        bench.server.push(chunk("A red "));
        QTRY_COMPARE(bench.shown(), QStringLiteral("A RED "));
        bench.server.endStreams(); // no [DONE], no finish
        QTRY_VERIFY(bench.run->isFinished());
        QCOMPARE(bench.run->outcome().status, RunStatus::Failed);
        QCOMPARE(bench.run->outcome().errors.first().code, QStringLiteral("provider_unreachable"));
        QVERIFY(bench.texts.isEmpty());
        QVERIFY(!QFile::exists(bench.folder->livePath()));
        QCOMPARE(checkGraph(bench.graph(), bench.world.environment()).states.value("g"), NodeState::Stale);
    }

    // Many pieces, few events: a face redraws at most ten times a second, and a burst is cut into pieces of a bounded size. The words of an
    // answer are no progress, so they add no event to the run's file.
    void manyPiecesMakeFewEvents() {
        Bench bench;
        bench.start();
        QElapsedTimer clock;
        clock.start();
        for (int i = 0; i < 200; ++i) {
            bench.server.push(chunk("word "));
            if (i % 10 == 0)
                QTest::qWait(2);
        }
        bench.server.push(chunk(QString(40 * 1024, u'a')));
        QTRY_COMPARE(bench.shown().size(), 1000 + 40 * 1024);
        QVERIFY2(bench.said.size() <= 2 + clock.elapsed() / 100, qPrintable(QStringLiteral("%1 events in %2 ms").arg(bench.said.size()).arg(clock.elapsed())));
        for (const QJsonObject &event : std::as_const(bench.said))
            QVERIFY(event.value("text").toString().size() <= 16 * 1024);
        int progress = 0;
        for (const QJsonObject &event : bench.folder->events())
            progress += event.value("event") == QLatin1String("node.progress");
        QVERIFY2(progress <= 3, qPrintable(QString::number(progress)));
        // Idle: nothing more is asked of the kernel.
        const int asked = bench.kernel->asked;
        QTest::qWait(250);
        QCOMPARE(bench.kernel->asked.load(), asked);
        bench.run->cancel();
        QTRY_VERIFY(bench.run->isFinished());
    }

    void thinkingIsSaidAndWhatShowsMayStartAgain() {
        Bench bench;
        bench.start();
        bench.server.push(chunk("wait"));
        QTRY_VERIFY(bench.texts.of("g").thinking);
        QVERIFY(bench.shown().isEmpty());
        bench.server.push(chunk("ed"));
        QTRY_COMPARE(bench.shown(), QStringLiteral("WAITED"));
        QVERIFY(!bench.texts.of("g").thinking);
        bench.run->cancel();
        QTRY_VERIFY(bench.run->isFinished());
    }

    // A text node that never ran on this model is expected to write what its type writes, at the model's speed there.
    void theSpeedOfAnAnswerMakesAnEstimateForTheSameModel() {
        Bench bench;
        bench.server.on("POST", "/v1/chat/completions", [](const HttpRequest &) {
            return HttpResponse{200, chunk("A fox") + "data: {\"choices\":[],\"timings\":{\"predicted_n\":400,\"predicted_per_second\":40}}\n\n" + kEnd, "text/event-stream"};
        });
        RunTimes store(bench.world.dir.filePath("run_times.json"));
        RunEnvironment environment = bench.world.environment();
        environment.times = &store;
        QCOMPARE(runGraph(bench.graph(), bench.world.folder(), environment).status, RunStatus::Ok);
        QCOMPARE(store.expected(textRateKey("My endpoint", "qwen")), std::optional<double>(40));
        const auto estimated = [&](const QString &extra, const QString &from) {
            RunTimes known(bench.world.dir.filePath(from));
            known.recordAll({{textTokensKey("fugue/writer"), 400}, {textRateKey("My endpoint", "qwen"), 40}});
            environment.times = &known;
            const CompiledGraph graph = bench.graph(extra);
            return estimateRunTime(graph, checkGraph(graph, environment), bench.world.registry, known).perNode.value("g", -1);
        };
        QCOMPARE(estimated(", 'max_tokens': 4000", "a.json"), 10.0);
        QCOMPARE(estimated(", 'max_tokens': 80", "b.json"), 2.0); // it writes no more than it may
    }

    // --- the faces ---

    void aFaceKeepsTheTextOfEachNodeUntilItsEnd() {
        LiveTexts texts;
        const auto take = [&](const char *kind, const QString &node, QJsonObject more = {}) {
            more.insert("event", kind);
            more.insert("node", node);
            return texts.take(more);
        };
        take("node.text", "grp/enhance", {{"text", "A "}});
        take("node.text", "say", {{"text", "B"}});
        take("node.text", "grp/enhance", {{"text", "fox"}});
        QCOMPARE(texts.of("grp").text, QStringLiteral("A fox")); // a group's card shows its inside's
        QCOMPARE(texts.of("say").text, QStringLiteral("B"));
        QCOMPARE(texts.newest().text, QStringLiteral("A fox"));
        take("node.text", "say", {{"text", "C"}, {"reset", true}});
        QCOMPARE(texts.of("say").text, QStringLiteral("C"));
        QCOMPARE(take("node.done", "say"), QStringLiteral("say"));
        QVERIFY(texts.of("say").isEmpty());
        QCOMPARE(take("node.progress", "grp/enhance"), QString());
        take("run.done", {});
        QVERIFY(texts.isEmpty());
        LiveText fox;
        fox.take({{"text", QStringLiteral("a🦊b")}});
        QCOMPARE(fox.tail(2), QStringLiteral("b")); // never half a character
    }
};

QTEST_GUILESS_MAIN(TestTextStream)
#include "test_text_stream.moc"
