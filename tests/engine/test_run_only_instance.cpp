// A run in the lane of one provider instance (RunOptions::onlyInstance, spec 9.2, 9.8, #849): a node that would run on another instance, or
// on this computer's GPU, ends in an error before it runs, and is never sent elsewhere. A cached result is served as ever.
//
// Seam: Run and runGraph() on the fake World (tests/engine/scheduler_support.h) with FakeProvider instances whose jobs move only when the
// test moves them; observed through the events, the outcome's errors and the jobs each fake was given.

#include <QtTest>

#include "scheduler_support.h"

using namespace fugue;
using namespace fugue::test;

namespace {

QJsonObject node(const QString &type, const QJsonObject &inputs, const QString &pin = {}) {
    QJsonObject made{{"type", type}, {"inputs", inputs}};
    if (!pin.isEmpty())
        made.insert("provider", pin);
    return made;
}
QJsonObject from(const QString &port) { return QJsonObject{{"from", port}}; }
const QMap<QString, QByteArray> picture{{"result.txt", "a picture"}};

QString codeOf(const RunOutcome &outcome, const QString &node) {
    for (const Error &error : outcome.errors)
        if (error.node == node && error.severity == Error::Severity::Error)
            return error.code;
    return {};
}

} // namespace

class TestRunOnlyInstance : public QObject {
    Q_OBJECT

    std::unique_ptr<World> m_world;
    std::shared_ptr<FakeProvider> m_pod, m_other;

    // g (generate, pinned to `pin`) into a sink.
    CompiledGraph generateOn(const QString &pin) {
        return m_world->graph(QJsonObject{{"g", node("fugue/generate", {{"prompt", "a cat"}}, pin)}, {"s", node("fugue/save", {{"value", from("g.text")}})}});
    }

    RunOptions only(const QString &instance) const {
        RunOptions options;
        options.onlyInstance = instance;
        options.remoteAllowed = {"pod", "other"};
        return options;
    }

    // Runs to the end, answering each job the fakes are given.
    Ran runAnswering(const CompiledGraph &graph, const RunOptions &options) {
        const RunFolder folder = m_world->folder();
        Run run(graph, folder, m_world->environment(), options);
        run.start();
        int podDone = 0, otherDone = 0;
        QElapsedTimer timer;
        timer.start();
        while (!run.isFinished() && timer.elapsed() < 10000) {
            QTest::qWait(5);
            for (const auto &[fake, done] : {std::pair{m_pod, &podDone}, std::pair{m_other, &otherDone}}) {
                const QStringList jobs = fake->jobs();
                for (; *done < jobs.size(); ++*done)
                    fake->finish(jobs.at(*done), picture);
            }
        }
        Ran ran;
        ran.outcome = run.outcome();
        ran.events = folder.events();
        return ran;
    }

private slots:
    void init() {
        m_world = std::make_unique<World>();
        m_pod = m_world->provider("pod", {"flux"}, "https://pod.example.ts.net");
        m_other = m_world->provider("other", {"flux"}, "https://other.example.ts.net");
    }

    // An ssh host is asked (its session started: the remote GPU held for minutes, the models loaded again) only when a node may go there.
    void anSshHostIsNotAskedWhenTheWorkflowRunsOnThisComputer() {
        ProviderInstance instance;
        instance.name = QStringLiteral("gx10");
        instance.type = QStringLiteral("ssh");
        instance.address = QStringLiteral("ssh://gx10");
        const auto ssh = std::make_shared<FakeProvider>(imageDescription({"flux"}));
        m_world->providers.append(ProviderEntry{instance, ssh});
        const QJsonObject nodes{{"g", node("fugue/generate", {{"prompt", "a cat"}}, {})}, {"s", node("fugue/save", {{"value", from("g.text")}})}};
        RunOptions options;
        options.remoteAllowed = {"pod", "other", "gx10"};
        QCOMPARE(runAnswering(m_world->graph(nodes, QStringLiteral("local")), options).outcome.status, RunStatus::Ok);
        QCOMPARE(ssh->describes(), 0);
        QVERIFY(ssh->jobs().isEmpty());
        // Automatic may use it, so it is asked as ever; so is a node pinned to it.
        QCOMPARE(runAnswering(m_world->graph(nodes), options).outcome.status, RunStatus::Ok);
        QCOMPARE(ssh->describes(), 1);
        QCOMPARE(runAnswering(generateOn("gx10"), options).outcome.status, RunStatus::Ok);
        QCOMPARE(ssh->describes(), 2);
    }

    // A RunPod pod reached over ssh is a lane (`--on`, `--provider`): its session is started and its describe asked, as for automatic
    // placement, or its capabilities are unknown and the node it was named for is refused (#977). Another ssh host stays unasked.
    void aSshLaneInstanceIsDescribedAndAnotherSshHostIsNot() {
        m_world->providers.clear();
        ProviderInstance pod;
        pod.name = QStringLiteral("RunPod");
        pod.type = QStringLiteral("runpod");
        pod.address = QStringLiteral("ssh://root@pod.example:22");
        const auto podProvider = std::make_shared<FakeProvider>(imageDescription({"flux"}));
        m_world->providers.append(ProviderEntry{pod, podProvider});
        ProviderInstance host;
        host.name = QStringLiteral("gx10");
        host.type = QStringLiteral("ssh");
        host.address = QStringLiteral("ssh://gx10");
        const auto hostProvider = std::make_shared<FakeProvider>(imageDescription({"flux"}));
        m_world->providers.append(ProviderEntry{host, hostProvider});
        RunOptions options;
        options.onlyInstance = QStringLiteral("RunPod");
        options.remoteAllowed = {"RunPod", "gx10"};
        const RunFolder folder = m_world->folder();
        Run run(generateOn("RunPod"), folder, m_world->environment(), options);
        run.start();
        QElapsedTimer timer;
        timer.start();
        int done = 0;
        while (!run.isFinished() && timer.elapsed() < 10000) {
            QTest::qWait(5);
            const QStringList jobs = podProvider->jobs();
            for (; done < jobs.size(); ++done)
                podProvider->finish(jobs.at(done), picture);
        }
        QCOMPARE(run.outcome().status, RunStatus::Ok);
        QCOMPARE(podProvider->describes(), 1);
        QCOMPARE(hostProvider->describes(), 0);
    }

    void aNodeOnTheLanesInstanceRuns() {
        const Ran ran = runAnswering(generateOn("pod"), only("pod"));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(m_pod->jobs().size(), 1);
        QVERIFY(m_other->jobs().isEmpty());
    }

    // A node placed elsewhere ends in an error that says so, before anything is sent, and what reads it is skipped.
    void aNodeThatWouldRunOnAnotherInstanceEndsInAnErrorBeforeItRuns() {
        const Ran ran = runAnswering(generateOn("other"), only("pod"));
        QCOMPARE(ran.outcome.status, RunStatus::Failed);
        QCOMPARE(codeOf(ran.outcome, "g"), QStringLiteral("placed_elsewhere"));
        for (const Error &error : ran.outcome.errors)
            if (error.node == "g") {
                QVERIFY2(error.message.contains("other") && error.message.contains("pod"), qPrintable(error.message));
            }
        QVERIFY(m_pod->jobs().isEmpty() && m_other->jobs().isEmpty());
        QCOMPARE(traceOf(ran.events, {"g", "s"}), (QStringList{"node.error g placed_elsewhere", "node.skipped s upstream_failed"}));
    }

    // Automatic is the first instance that can serve the node: here another one. The run does not go there.
    void anAutomaticNodeThatSelectionSendsElsewhereEndsInAnError() {
        m_world->providers.clear();
        m_other = m_world->provider("other", {"flux"}, "https://other.example.ts.net");
        m_pod = m_world->provider("pod", {"flux"}, "https://pod.example.ts.net");
        const Ran ran = runAnswering(generateOn({}), only("pod"));
        QCOMPARE(codeOf(ran.outcome, "g"), QStringLiteral("placed_elsewhere"));
        QVERIFY(m_pod->jobs().isEmpty() && m_other->jobs().isEmpty());
    }

    // Never a fall back to this computer's GPU: a node that declares needs.gpu ends in an error before its kernel is called.
    void aNodeThatNeedsThisComputersGpuEndsInAnErrorBeforeItRuns() {
        const CompiledGraph graph = m_world->graph(QJsonObject{{"a", node("fugue/gpu", {{"text", "x"}})},
                                                               {"b", node("fugue/gpu-parallel", {{"text", "y"}})},
                                                               {"t", node("fugue/text", {{"text", "z"}})},
                                                               {"s", node("fugue/save", {{"value", from("a.text")}})},
                                                               {"u", node("fugue/save", {{"value", from("b.text")}})},
                                                               {"v", node("fugue/save", {{"value", from("t.text")}})}});
        const Ran ran = runAnswering(graph, only("pod"));
        QCOMPARE(codeOf(ran.outcome, "a"), QStringLiteral("placed_elsewhere"));
        QCOMPARE(codeOf(ran.outcome, "b"), QStringLiteral("placed_elsewhere"));
        QVERIFY(m_world->calls.count("t") == 1 && m_world->calls.count("a") == 0 && m_world->calls.count("b") == 0); // the CPU node ran, neither GPU kernel was called
        // Without a limit they run, as ever.
        QCOMPARE(runAnswering(graph, {}).outcome.status, RunStatus::Ok);
    }

    // What is cached is served: nothing runs, so there is nothing to refuse.
    void aCachedResultOfANodePlacedElsewhereIsServed() {
        RunOptions free;
        free.remoteAllowed = {"pod", "other"};
        QCOMPARE(runAnswering(generateOn("other"), free).outcome.status, RunStatus::Ok);
        QCOMPARE(m_other->jobs().size(), 1);
        const Ran again = runAnswering(generateOn("other"), only("pod"));
        QCOMPARE(again.outcome.status, RunStatus::Ok);
        QCOMPARE(again.outcome.states.value("g"), NodeState::Cached);
        QCOMPARE(m_other->jobs().size(), 1);
    }

    // A node mapped over a list is placed once for all its items: it ends in the same error before any item is sent.
    void aMappedNodePlacedElsewhereEndsInAnError() {
        m_world->type("fugue/many", "'deterministic': false, 'inputs': [], 'outputs': [{'name': 'items', 'type': 'text', 'list': true}]",
                      [](const NodeContext &) -> Result<Values> { return Values{{"items", Value::list({Value(QStringLiteral("a")), Value(QStringLiteral("b"))})}}; });
        const CompiledGraph graph = m_world->graph(QJsonObject{{"m", node("fugue/many", {})},
                                                               {"g", node("fugue/generate", {{"prompt", from("m.items")}}, "other")},
                                                               {"s", node("fugue/save", {{"value", from("g.text")}})}});
        const Ran ran = runAnswering(graph, only("pod"));
        QCOMPARE(codeOf(ran.outcome, "g"), QStringLiteral("placed_elsewhere"));
        QVERIFY(m_pod->jobs().isEmpty() && m_other->jobs().isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestRunOnlyInstance)
#include "test_run_only_instance.moc"
