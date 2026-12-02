// Which lane a run goes in (engine/run_lane_choice.h, spec 9.2, 9.8, #849): a run is in the lane of an instance only when every node that may
// run is placed on that RunPod or paired HTTP helper by a pin or by the workflow's Run on, and nothing needs this computer's GPU.
// Anything else, and anything unknown, is local.
//
// Seam: laneInstanceFor() over graphs compiled by the fake World (tests/engine/scheduler_support.h) and a list of provider instances.
// Nothing is asked of a host and nothing runs. This computer's own addresses are replaced by a fixed answer, so no test depends on the
// machine's network.

#include <QHostInfo>
#include <QNetworkInterface>
#include <QtTest>

#include "engine/providers.h"
#include "engine/run_lane_choice.h"
#include "scheduler_support.h"

using namespace fugue;
using namespace fugue::test;

namespace {

// A provider node that asks for one capability, never run here.
class StageKernel : public ProviderKernel {
public:
    explicit StageKernel(QString capability) : m_capability(std::move(capability)) {}
    Requirement requirement(const NodeType &, const Values &) const override {
        Requirement requirement;
        requirement.capability = m_capability;
        return requirement;
    }
    Result<JobRequest> request(const NodeContext &, const Selection &) override { return makeError(QStringLiteral("internal"), QStringLiteral("not run")); }
    Result<Values> outputs(const NodeContext &, const Selection &, const JobResult &) override { return makeError(QStringLiteral("internal"), QStringLiteral("not run")); }

private:
    QString m_capability;
};

ProviderInstance instance(const QString &name, const QString &type, const QString &address = {}, bool enabled = true) {
    ProviderInstance made;
    made.name = name;
    made.type = type;
    made.address = address;
    made.enabled = enabled;
    return made;
}

} // namespace

class TestRunLaneChoice : public QObject {
    Q_OBJECT

    std::unique_ptr<World> m_world;

    QList<ProviderInstance> instances() const {
        return {instance("This machine", "omarchy"),
                instance("pod", "runpod", "https://abc123-8080.proxy.runpod.net"),
                instance("gx10", "fugue-helper", "http://gx10.tail1234.ts.net:8099"),
                instance("box2", "fugue-helper", "http://192.168.1.50:8099"),
                instance("sshbox", "ssh", "ssh://gx10"),
                instance("fugue helper", "fugue-helper"),
                instance("loopback", "fugue-helper", "http://127.0.0.1:8099"),
                instance("cloud", "http", "https://api.example.com"),
                instance("off-pod", "runpod", "https://def456-8080.proxy.runpod.net", false),
                instance("same-box", "fugue-helper", "http://192.168.1.77:8099"),
                instance("..", "fugue-helper", "http://192.168.1.51:8099")};
    }

    // The lane of the graph (the nodes as JSON with single quotes; a sink is needed, or nothing is part of the output), `runOn` the workflow's.
    QString laneOf(const QByteArray &nodes, const QString &runOn = {}) {
        const CompiledGraph graph = m_world->graph(json(nodes), runOn);
        return laneInstanceFor(graph, m_world->registry, m_world->kernels, instances());
    }

    static QByteArray stage(const QString &pin = {}, const QString &input = QStringLiteral("'text': 'a'")) {
        return "{'type': 'fugue/stage', " + (pin.isEmpty() ? QByteArray() : "'provider': '" + pin.toUtf8() + "', ") + "'inputs': {" + input.toUtf8() + "}}";
    }

    // Nodes a0, a1, ... each reading the one before, into a sink: `specs` are the node JSON, whose input `text` is left out (a0 gets a
    // literal, the others a link). The type `fugue/generate` reads `prompt`.
    static QByteArray chained(const QList<QByteArray> &specs) {
        QByteArray nodes;
        for (int i = 0; i < specs.size(); ++i) {
            QByteArray spec = specs.at(i);
            const QByteArray input = spec.contains("fugue/generate") ? "prompt" : "text";
            const QByteArray value = i == 0 ? "'p'" : "{'from': 'a" + QByteArray::number(i - 1) + ".text'}";
            spec.replace("'inputs': {}", "'inputs': {'" + input + "': " + value + "}");
            nodes += "'a" + QByteArray::number(i) + "': " + spec + ", ";
        }
        return "{" + nodes + "'out': {'type': 'fugue/save', 'inputs': {'value': {'from': 'a" + QByteArray::number(specs.size() - 1) + ".text'}}}}";
    }
    static QByteArray node(const QString &type, const QString &pin = {}, const QString &more = {}) {
        return "{'type': '" + type.toUtf8() + "', " + (pin.isEmpty() ? QByteArray() : "'provider': '" + pin.toUtf8() + "', ") + more.toUtf8() + "'inputs': {}}";
    }
    QString laneOfChain(const QList<QByteArray> &specs, const QString &runOn = {}) { return laneOf(chained(specs), runOn); }

private slots:
    void init() {
        m_world = std::make_unique<World>();
        m_world->type("fugue/stage", "'inputs': [{'name': 'text', 'type': 'text'}], 'outputs': [{'name': 'text', 'type': 'text'}]", nullptr);
        m_world->kernels.add("fugue/stage", std::make_shared<StageKernel>(QStringLiteral("latent.sample")));
        // A provider node whose capability the helper does not serve as a stage: the workflow's Run on never places it.
        m_world->kernels.add("fugue/generate", std::make_shared<StageKernel>(QStringLiteral("image.generate")));
        const QByteArray pick =
            "'inputs': [{'name': 'condition', 'type': 'boolean'},"
            " {'name': 'on_true', 'type': 'any', 'optional': true, 'lazy': true},"
            " {'name': 'on_false', 'type': 'any', 'optional': true, 'lazy': true}],"
            "'outputs': [{'name': 'value', 'type': 'any', 'follows': ['on_true', 'on_false']}]";
        m_world->type(
            "fugue/pick", pick, [](const NodeContext &) -> Result<Values> { return Values{}; },
            [](const Values &ready) { return QStringList{ready.value("condition").json().toBool() ? "on_true" : "on_false"}; });
        m_world->type("fugue/flag", "'inputs': [{'name': 'text', 'type': 'text'}], 'outputs': [{'name': 'flag', 'type': 'boolean'}]",
                      [](const NodeContext &) -> Result<Values> { return Values{{"flag", Value(true)}}; });
        setThisComputerForTest([](const QString &host) { return host == QLatin1String("192.168.1.77"); });
    }
    void cleanup() { setThisComputerForTest({}); }

    void everyProviderNodePinnedToOneInstanceIsItsLane() {
        QCOMPARE(laneOfChain({node("fugue/stage", "pod"), node("fugue/stage", "pod")}), QStringLiteral("pod"));
        QCOMPARE(laneOfChain({node("fugue/stage", "gx10")}), QStringLiteral("gx10"));
        QCOMPARE(laneOfChain({node("fugue/stage", "box2")}), QStringLiteral("box2"));
        // CPU nodes beside them stay here and do not matter.
        QCOMPARE(laneOfChain({node("fugue/text"), node("fugue/stage", "pod"), node("fugue/text")}), QStringLiteral("pod"));
        QCOMPARE(laneOfChain({node("fugue/stage", "..")}), QStringLiteral("..")); // any name
    }

    void anythingElseIsLocal() {
        QCOMPARE(laneOfChain({node("fugue/stage", "pod"), node("fugue/stage", "gx10")}), QString()); // two instances
        QCOMPARE(laneOfChain({node("fugue/stage", "pod"), node("fugue/stage")}), QString());         // one Automatic node
        QCOMPARE(laneOfChain({node("fugue/stage")}), QString());                                      // Automatic alone: never a lane
        QCOMPARE(laneOfChain({node("fugue/text")}), QString());                                       // no provider node at all
        QCOMPARE(laneOfChain({node("fugue/stage", "pod"), node("fugue/gpu")}), QString());            // a node on this GPU
        QCOMPARE(laneOfChain({node("fugue/gpu-parallel"), node("fugue/stage", "pod")}), QString());
        QCOMPARE(laneOfChain({node("fugue/stage", "nobody")}), QString()); // no such instance
    }

    // Only RunPod and a paired HTTP helper that is not this computer: not ssh (a session per process, two helpers on one GPU), not a
    // service, not a model server or the helper here, not a disabled instance, and not a helper that is this computer.
    void onlyRunPodAndPairedHttpHelpersAreLanes() {
        for (const QString &name : QStringList{"sshbox", "This machine", "fugue helper", "loopback", "cloud", "off-pod", "same-box"})
            QVERIFY2(laneOfChain({node("fugue/stage", name)}).isEmpty(), qPrintable(name));
    }

    // The nodes that may run: a literal Switch is followed, and what only its declined side feeds does not count. With a linked
    // condition both sides may run.
    void aLiteralSwitchIsFollowedAndALinkedOneIsNot() {
        const auto switched = [](const QByteArray &condition, const QByteArray &declinedBranch) {
            return "{'t': " + node("fugue/stage", "pod").replace("'inputs': {}", "'inputs': {'text': 'a'}") + ", 'f': " + declinedBranch +
                   ", 'c': {'type': 'fugue/text', 'inputs': {'text': 'x'}}, 'flag': {'type': 'fugue/flag', 'inputs': {'text': {'from': 'c.text'}}},"
                   " 'sw': {'type': 'fugue/pick', 'inputs': {'condition': " + condition + ", 'on_true': {'from': 't.text'}, 'on_false': {'from': 'f.text'}}},"
                   " 'out': {'type': 'fugue/save', 'inputs': {'value': {'from': 'sw.value'}}}}";
        };
        const QByteArray gpuBranch = "{'type': 'fugue/gpu', 'inputs': {'text': 'y'}}";
        const QByteArray elsewhere = "{'type': 'fugue/stage', 'provider': 'gx10', 'inputs': {'text': 'y'}}";
        QCOMPARE(laneOf(switched("true", gpuBranch)), QStringLiteral("pod"));      // the GPU node is on the side that cannot be taken
        QCOMPARE(laneOf(switched("true", elsewhere)), QStringLiteral("pod"));      // so is the node on another host
        QCOMPARE(laneOf(switched("false", gpuBranch)), QString());                 // the side taken
        QCOMPARE(laneOf(switched("{'from': 'flag.flag'}", gpuBranch)), QString()); // a condition that is a link: both may run
        QCOMPARE(laneOf(switched("{'from': 'flag.flag'}", elsewhere)), QString());
    }

    // The workflow's Run on places a stage a helper can run (the same rule as the scheduler's), and a node's own pin wins.
    void theWorkflowsRunOnPlacesAHelperStage() {
        QCOMPARE(laneOfChain({node("fugue/stage")}, "pod"), QStringLiteral("pod"));
        QCOMPARE(laneOfChain({node("fugue/stage")}, "gx10"), QStringLiteral("gx10"));
        QCOMPARE(laneOfChain({node("fugue/stage")}, "local"), QString());      // This computer
        QCOMPARE(laneOfChain({node("fugue/stage", "pod"), node("fugue/stage", "gx10")}, "pod"), QString()); // the pin of the second wins
        QCOMPARE(laneOfChain({node("fugue/stage", "pod"), node("fugue/stage")}, "pod"), QStringLiteral("pod"));
        // A node that is no helper stage stays on Automatic: Run on never places it, so the run is not in a lane.
        QCOMPARE(laneOfChain({node("fugue/stage"), node("fugue/generate")}, "pod"), QString());
        QCOMPARE(laneOfChain({node("fugue/generate", "pod")}, "pod"), QStringLiteral("pod"));
    }

    // A frozen node counts by its pin as any provider node does.
    void aFrozenProviderNodeCountsByItsPin() {
        const QString frozen = "'frozen': 'sha256:0000000000000000000000000000000000000000000000000000000000000000', ";
        QCOMPARE(laneOfChain({node("fugue/stage", "pod"), node("fugue/stage", "gx10", frozen)}), QString());
        QCOMPARE(laneOfChain({node("fugue/stage", "gx10", frozen)}), QStringLiteral("gx10"));
    }

    // This computer's own addresses (the real ones): loopback, an interface's, the host name; another machine's address is not.
    void thisComputersOwnAddressesAreThisMachine() {
        setThisComputerForTest({});
        QVERIFY(isThisComputer("127.0.0.1"));
        QVERIFY(isThisComputer("::1"));
        QVERIFY(isThisComputer("localhost"));
        QVERIFY(isThisComputer("0.0.0.0"));
        QVERIFY(isThisComputer(QHostInfo::localHostName()));
        QVERIFY(!isThisComputer("192.0.2.1")); // TEST-NET-1: nobody's
        int own = 0;
        for (const QHostAddress &address : QNetworkInterface::allAddresses()) {
            QVERIFY2(isThisComputer(address.toString()), qPrintable(address.toString()));
            ++own;
        }
        QVERIFY(own > 0);
    }
};

QTEST_GUILESS_MAIN(TestRunLaneChoice)
#include "test_run_lane_choice.moc"
