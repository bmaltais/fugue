// Where a node runs (#405): a mixed graph placed node by node, the targets a node can be given, the pins a selection sets, and the
// refusal before a run starts. Seam: the scheduler and the pure functions of engine/run_targets.h over fake providers; no window.

#include <QtTest>

#include "engine/hash.h"
#include "engine/helper_provider.h"
#include "engine/readiness.h"
#include "engine/remote_consent.h"
#include "engine/run_targets.h"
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

// A provider node of any capability, taking the prompt.
class CapKernel : public FakeGenerateKernel {
public:
    explicit CapKernel(QString capability) : m_capability(std::move(capability)) {}
    Requirement requirement(const NodeType &type, const Values &inputs) const override {
        Requirement requirement = FakeGenerateKernel::requirement(type, inputs);
        requirement.capability = m_capability;
        requirement.model = {};
        return requirement;
    }
    Result<JobRequest> request(const NodeContext &context, const Selection &selection) override {
        Result<JobRequest> request = FakeGenerateKernel::request(context, selection);
        request->capability = m_capability;
        return request;
    }

private:
    QString m_capability;
};

Description offering(const QString &capability, bool sharesFiles, const QString &engine) {
    Description description = imageDescription({"any"}, engine);
    description.capabilities.first().capability = capability;
    description.sharesFilesystem = sharesFiles;
    return description;
}

Candidate candidate(const QString &name, const QString &type, const QString &address, const QStringList &capabilities, bool answers = true) {
    Candidate made;
    made.instance.name = name;
    made.instance.type = type;
    made.instance.address = address;
    Description description;
    for (const QString &capability : capabilities) {
        CapabilityOffer offer;
        offer.capability = capability;
        description.capabilities.append(offer);
    }
    made.description = answers ? Result<Description>(description) : Result<Description>(makeError("provider_unreachable", "No answer."));
    return made;
}

} // namespace

class TestRunPlacement : public QObject {
    Q_OBJECT

    // t (text, an omarchy server) -> s, d (a host) -> r (this machine) -> a sink; each node is pinned by the person.
    struct Mixed {
        World world;
        std::shared_ptr<FakeProvider> server, host, here;
        Mixed() {
            for (const char *capability : {"text.generate", "latent.sample", "latent.decode", "image.restore"}) {
                const QString type = QStringLiteral("fugue/") + QString::fromLatin1(capability).replace('.', '-');
                world.type(type, "'inputs': [{'name': 'prompt', 'type': 'text'}], 'outputs': [{'name': 'text', 'type': 'text'}, {'name': 'model', 'type': 'text'}]", nullptr);
                world.kernels.add(type, std::make_shared<CapKernel>(QString::fromLatin1(capability)));
            }
            server = world.provider("Omarchy box", {"any"}, "http://box.example.ts.net:8080");
            server->setDescription(offering("text.generate", false, "fake@box"));
            host = world.provider("gx10", {"any"}, "http://gx10.example.ts.net:8787");
            world.providers.last().instance.type = QStringLiteral("fugue-helper");
            Description both = offering("latent.sample", false, "fake@gx10");
            CapabilityOffer decode = both.capabilities.first();
            decode.capability = QStringLiteral("latent.decode");
            both.capabilities.append(decode);
            host->setDescription(both);
            here = world.provider("This machine", {"any"});
            Description mine = offering("image.restore", true, "fake");
            CapabilityOffer sample = mine.capabilities.first();
            sample.capability = QStringLiteral("latent.sample"); // this machine could sample too: the pin decides
            mine.capabilities.append(sample);
            here->setDescription(mine);
        }
        CompiledGraph graph(const QString &sampleHost = QStringLiteral("gx10")) {
            return world.graph(QJsonObject{
                {"t", node("fugue/text-generate", {{"prompt", "a cat"}}, "Omarchy box")},
                {"s", node("fugue/latent-sample", {{"prompt", from("t.text")}}, sampleHost)},
                {"d", node("fugue/latent-decode", {{"prompt", from("s.text")}}, "gx10")},
                {"r", node("fugue/image-restore", {{"prompt", from("d.text")}}, "This machine")},
                {"o", node("fugue/save", {{"value", from("r.text")}})}});
        }
    };

private slots:
    void aMixedGraphPlacesEachNodeWhereItWasPinned() {
        Mixed m;
        Run run(m.graph(), m.world.folder(), m.world.environment());
        run.start();
        QTRY_COMPARE(m.server->jobs().size(), 1);
        m.server->finish(m.server->jobs().first(), picture);
        QTRY_COMPARE(m.host->jobs().size(), 1);
        m.host->finish(m.host->jobs().first(), picture);
        QTRY_COMPARE(m.host->jobs().size(), 2);
        m.host->finish(m.host->jobs().last(), picture);
        QTRY_COMPARE(m.here->jobs().size(), 1);
        m.here->finish(m.here->jobs().first(), picture);
        QTRY_VERIFY(run.isFinished());
        QCOMPARE(run.outcome().status, RunStatus::Ok);
        QCOMPARE(run.outcome().routes.value("t").instance, QStringLiteral("Omarchy box"));
        QCOMPARE(run.outcome().routes.value("s").instance, QStringLiteral("gx10"));
        QCOMPARE(run.outcome().routes.value("d").instance, QStringLiteral("gx10"));
        QCOMPARE(run.outcome().routes.value("r").instance, QStringLiteral("This machine"));
    }

    void aWorkflowTargetThatCannotRunANodeLeavesItOnAutomatic() {
        Mixed m;
        // gx10 offers sampling and decoding, not restoring: with the workflow on gx10 the restore node stays where Automatic puts it.
        const CompiledGraph graph = m.world.graph(QJsonObject{{"r", node("fugue/image-restore", {{"prompt", "x"}})},
                                                             {"o", node("fugue/save", {{"value", from("r.text")}})}},
                                                  "gx10");
        const GraphCheck check = checkGraph(graph, m.world.environment());
        QVERIFY(!check.pins.contains("r"));
        QCOMPARE(check.routes.value("r").instance, QStringLiteral("This machine"));
        const CompiledGraph sampled = m.world.graph(QJsonObject{{"s", node("fugue/latent-sample", {{"prompt", "x"}})},
                                                               {"o", node("fugue/save", {{"value", from("s.text")}})}},
                                                    "gx10");
        QCOMPARE(checkGraph(sampled, m.world.environment()).routes.value("s").instance, QStringLiteral("gx10"));
    }

    void theCheckNamesEachPlacedNode() {
        Mixed m;
        const GraphCheck check = checkGraph(m.graph(), m.world.environment());
        QCOMPARE(check.pins.value("t"), QStringLiteral("Omarchy box"));
        QCOMPARE(check.pins.value("s"), QStringLiteral("gx10"));
        QCOMPARE(check.pins.value("r"), QStringLiteral("This machine"));
        QVERIFY(!check.pins.contains("o"));
        QVERIFY(placementRefusals(check).isEmpty());
        QList<ProviderInstance> instances;
        for (const ProviderEntry &entry : m.world.providers)
            instances << entry.instance;
        QVERIFY(placedElsewhere(m.graph(), instances)); // pinned to a host and a server on the network
        // A pin to this computer's own helper, or no placement, is not checked: an old workflow starts at once.
        ProviderInstance mine;
        mine.name = QStringLiteral("Fugue helper");
        mine.type = QStringLiteral("fugue-helper");
        World alone;
        alone.type("fugue/text-generate", "'inputs': [{'name': 'prompt', 'type': 'text'}], 'outputs': [{'name': 'text', 'type': 'text'}]", nullptr);
        alone.kernels.add("fugue/text-generate", std::make_shared<CapKernel>("text.generate"));
        const CompiledGraph pinnedHere = alone.graph(QJsonObject{{"t", node("fugue/text-generate", {{"prompt", "x"}}, "Fugue helper")}});
        QVERIFY(!placedElsewhere(pinnedHere, {mine}));
        QVERIFY(!placedElsewhere(alone.graph(QJsonObject{{"t", node("fugue/text-generate", {{"prompt", "x"}})}}, "local"), {mine}));
    }

    void whateverCodeAPlacedTargetsAnswerFailedWithRefusesTheRun() {
        Mixed m;
        m.host->setDescribeErrors({makeError("node_failed", "HTTP 401: the key was refused.")}); // an http service's failure, not a code the old list had
        const Errors refused = placementRefusals(checkGraph(m.graph(), m.world.environment()));
        QCOMPARE(refused.size(), 2);
        QVERIFY2(refused.first().message.contains("gx10") && refused.first().message.contains("401"), qPrintable(refused.first().message));
    }

    // The same node, run on a host or on this computer, is a different result: the engine the answer names is in the key (10.1).
    void theCacheKeysOfRunOnLocalAndRunOnAHostStayApart() {
        Mixed m;
        const QJsonObject nodes{{"s", node("fugue/latent-sample", {{"prompt", "x"}})}, {"o", node("fugue/save", {{"value", from("s.text")}})}};
        const GraphCheck onHost = checkGraph(m.world.graph(nodes, "gx10"), m.world.environment());
        const GraphCheck onLocal = checkGraph(m.world.graph(nodes, "local"), m.world.environment());
        QCOMPARE(onHost.routes.value("s").instance, QStringLiteral("gx10"));
        QCOMPARE(onLocal.routes.value("s").instance, QStringLiteral("This machine"));
        QVERIFY(!onHost.keys.value("s").isEmpty());
        QVERIFY(onHost.keys.value("s") != onLocal.keys.value("s"));
    }

    // 8.2: Run on a RunPod instance sends the stage's inputs to the cloud, so it asks like any service off this machine.
    void runOnARunPodInstanceAsksForConsent() {
        World world;
        world.type("fugue/latent-sample", "'inputs': [{'name': 'prompt', 'type': 'text'}], 'outputs': [{'name': 'text', 'type': 'text'}, {'name': 'model', 'type': 'text'}]", nullptr);
        world.kernels.add("fugue/latent-sample", std::make_shared<CapKernel>("latent.sample"));
        auto pod = world.provider("Pod", {"any"}, "https://abc123-8787.proxy.runpod.net");
        world.providers.last().instance.type = QStringLiteral("runpod");
        pod->setDescription(offering("latent.sample", false, "fake@pod"));
        auto here = world.provider("This machine", {"any"});
        here->setDescription(offering("latent.sample", true, "fake"));
        QList<ProviderInstance> instances;
        for (const ProviderEntry &entry : world.providers)
            instances << entry.instance;
        const QJsonObject nodes{{"s", node("fugue/latent-sample", {{"prompt", "x"}})}, {"o", node("fugue/save", {{"value", from("s.text")}})}};
        const auto asked = [&](const QString &runOn) {
            const GraphCheck check = checkGraph(world.graph(nodes, runOn), world.environment());
            QSet<QString> runs;
            for (auto it = check.states.cbegin(); it != check.states.cend(); ++it)
                if (it.value() == NodeState::Stale)
                    runs.insert(it.key());
            return notAllowed(remoteUses(check.routes, runs, instances), {});
        };
        const QList<RemoteUse> toPod = asked("Pod");
        QCOMPARE(toPod.size(), 1);
        QCOMPARE(toPod.first().instance, QStringLiteral("Pod"));
        QVERIFY(asked("local").isEmpty()); // This computer sends nothing off it
    }

    // A placed node whose host's fresh list lacks a model it reads is refused naming node, model and host; an unknown list is asked once.
    void aHostThatLacksAModelRefusesTheNodeThatReadsIt() {
        Mixed m;
        m.world.type("fugue/with-model",
                     "'inputs': [{'name': 'prompt', 'type': 'text', 'optional': true}, {'name': 'model', 'type': 'fugue/lora', 'optional': true}],"
                     "'outputs': [{'name': 'text', 'type': 'text'}]",
                     nullptr);
        m.world.kernels.add("fugue/with-model", std::make_shared<CapKernel>("latent.sample"));
        const QJsonObject handle{{"resource", "fugue/lora"}, {"hash", "sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}, {"name", "a.safetensors"}};
        const CompiledGraph graph = m.world.graph(QJsonObject{{"s", node("fugue/with-model", {{"model", handle}}, "gx10")},
                                                              {"o", node("fugue/save", {{"value", from("s.text")}})}});
        const GraphCheck check = checkGraph(graph, m.world.environment());
        const QList<HostModelNeed> needs = hostModelNeeds(graph, m.world.registry, check.pins);
        QCOMPARE(needs.size(), 1);
        QCOMPARE(needs.first().host, QStringLiteral("gx10"));
        QCOMPARE(needs.first().model, QStringLiteral("a.safetensors"));

        HostHas answer = HostHas::Lacks;
        const HostHasFn hostHas = [&](const QString &, const QJsonObject &) { return answer; };
        const Errors refused = hostModelRefusals(needs, hostHas);
        QCOMPARE(refused.size(), 1);
        QCOMPARE(refused.first().code, QStringLiteral("model_missing"));
        QCOMPARE(refused.first().node, QStringLiteral("s"));
        for (const QString word : {"Node s", "gx10", "a.safetensors"})
            QVERIFY2(refused.first().message.contains(word), qPrintable(refused.first().message));
        answer = HostHas::Has;
        QVERIFY(hostModelRefusals(needs, hostHas).isEmpty());
        answer = HostHas::Unknown;
        QStringList unknown;
        QVERIFY(hostModelRefusals(needs, hostHas, &unknown).isEmpty()); // no guess either way
        QCOMPARE(unknown, QStringList{"gx10"});

        // The whole check asks the host once when its list is unknown, then decides on what it says.
        QList<ProviderInstance> instances;
        for (const ProviderEntry &entry : m.world.providers)
            instances << entry.instance;
        int asked = 0;
        const HostHasFn after = [&](const QString &, const QJsonObject &) { return asked ? HostHas::Lacks : HostHas::Unknown; };
        const HostModelCache::Make make = [&](const ProviderInstance &) {
            ++asked;
            return Result<std::shared_ptr<Provider>>(makeError("provider_unreachable", "No answer."));
        };
        const Errors all = preRunRefusals(graph, check, m.world.registry, instances, after, make);
        QCOMPARE(asked, 1);
        QCOMPARE(all.size(), 1);
        QCOMPARE(all.first().code, QStringLiteral("model_missing"));
    }

    void aStoppedTargetRefusesBeforeTheRunNamingTheNodeAndTheTarget() {
        Mixed m;
        m.host->setDescribeErrors({makeError("provider_unreachable", "No pod running.")});
        const GraphCheck check = checkGraph(m.graph(), m.world.environment());
        const Errors refused = placementRefusals(check);
        QCOMPARE(refused.size(), 2); // s and d are on gx10
        QCOMPARE(refused.first().node, QStringLiteral("d")); // in node order
        QCOMPARE(refused.last().node, QStringLiteral("s"));
        QVERIFY2(refused.last().message.contains("gx10") && refused.last().message.contains("Node s"), qPrintable(refused.last().message));
        QCOMPARE(m.host->jobs().size(), 0);
    }

    void anUnplacedNodeThatFailsIsNotARefusal() {
        World world;
        world.type("fugue/text-generate", "'inputs': [{'name': 'prompt', 'type': 'text'}], 'outputs': [{'name': 'text', 'type': 'text'}]", nullptr);
        world.kernels.add("fugue/text-generate", std::make_shared<CapKernel>("text.generate"));
        const GraphCheck check = checkGraph(world.graph(QJsonObject{{"t", node("fugue/text-generate", {{"prompt", "x"}})},
                                                                      {"o", node("fugue/save", {{"value", from("t.text")}})}}),
                                            world.environment());
        QVERIFY(!check.warnings.isEmpty()); // nothing serves it
        QVERIFY(placementRefusals(check).isEmpty());
    }

    // --- the targets a node's menu lists ---

    void aTextNodeListsServersAndCloudTextOnlyNotTheHelper() {
        const QList<Candidate> all{candidate("This machine", "omarchy", {}, {"text.generate", "image.generate"}),
                                   candidate("gx10", "fugue-helper", "http://gx10.example:8787", {"latent.sample", "image.restore"}),
                                   candidate("Pod", "runpod", "http://pod.example:8787", {"image.restore"}),
                                   candidate("fal", "fal", "https://fal.run", {"image.generate", "image.restore"})};
        QStringList names;
        for (const RunTarget &target : nodeTargets(all, "text.generate"))
            names << target.name;
        QCOMPARE(names, (QStringList{"", "This machine"}));
    }

    void aRestoreNodeListsTheHelperPodsAndCloudThatOfferIt() {
        const QList<Candidate> all{candidate("This machine", "omarchy", {}, {"text.generate"}),
                                   candidate("Fugue helper", "fugue-helper", {}, {"image.restore"}),
                                   candidate("gx10", "fugue-helper", "http://gx10.example:8787", {"image.restore"}),
                                   candidate("Pod", "runpod", {}, {}, false), // no pod up: it says what a helper serves
                                   candidate("fal", "fal", "https://fal.run", {"image.restore"})};
        QStringList names;
        for (const RunTarget &target : nodeTargets(all, "image.restore"))
            names << target.name + ":" + target.kind + ":" + target.state;
        QCOMPARE(names, (QStringList{":auto:unknown", "Fugue helper:local:ready", "gx10:host:ready", "Pod:runpod:not_running", "fal:cloud:ready"}));
    }

    void aDisabledInstanceIsNotATarget() {
        Candidate off = candidate("gx10", "fugue-helper", "http://gx10.example:8787", {"image.restore"});
        off.instance.enabled = false;
        QCOMPARE(nodeTargets({off}, "image.restore").size(), 1); // Automatic only
    }

    void theWorkflowListsLocalAndHelperHostsOnly() {
        const QList<Candidate> all{candidate("This machine", "omarchy", {}, {"text.generate"}),
                                   candidate("gx10", "fugue-helper", "http://gx10.example:8787", {}, false),
                                   candidate("Pod", "runpod", {}, {}, false), candidate("fal", "fal", "https://fal.run", {})};
        QStringList names;
        for (const RunTarget &target : workflowTargets(all))
            names << target.name + ":" + target.state;
        QCOMPARE(names, (QStringList{":unknown", "local:ready", "gx10:not_answering", "Pod:not_running"}));
    }

    // --- pins ---

    void aSelectionPinsTheNodesTheTargetCanRunAndSaysTheRest() {
        Document document;
        for (const char *id : {"a", "b", "c"}) {
            Node n;
            n.type = QStringLiteral("t");
            document.graph.nodes.insert(id, n);
        }
        const QList<Candidate> all{candidate("gx10", "fugue-helper", "http://gx10.example:8787", {"image.restore"})};
        const CapabilitiesOf capabilities = [](const QString &id) {
            return id == QLatin1String("c") ? QList<QStringList>{{"text.generate"}} : QList<QStringList>{{"image.restore"}};
        };
        const PinOutcome outcome = pinNodes(document, {"a", "b", "c"}, "gx10", all, capabilities);
        QCOMPARE(outcome.pinned, (QStringList{"a", "b"}));
        QCOMPARE(outcome.refused, (QStringList{"c"}));
        QCOMPARE(document.graph.nodes.value("a").provider, QStringLiteral("gx10"));
        QVERIFY(document.graph.nodes.value("c").provider.isEmpty());
    }

    void followingTheWorkflowClearsThePinAndThePersonsPinHasNoMarker() {
        Document document;
        Node n;
        n.type = QStringLiteral("t");
        n.provider = QStringLiteral("gx10");
        document.graph.nodes.insert("a", n);
        document.layout = QJsonObject{{"nodes", QJsonObject{{"a", QJsonObject{{"host_pin", QJsonObject{{"host", "gx10"}, {"by", "m.model"}}}}}}}};
        const QList<Candidate> all{candidate("gx10", "fugue-helper", "http://gx10.example:8787", {"image.restore"}),
                                   candidate("Pod", "runpod", "http://pod.example:8787", {"image.restore"})};
        const CapabilitiesOf capabilities = [](const QString &) { return QList<QStringList>{{"image.restore"}}; };
        pinNodes(document, {"a"}, "Pod", all, capabilities);
        QCOMPARE(document.graph.nodes.value("a").provider, QStringLiteral("Pod"));
        QVERIFY(!document.layout.value("nodes").toObject().value("a").toObject().contains("host_pin"));
        pinNodes(document, {"a"}, {}, all, capabilities);
        QVERIFY(document.graph.nodes.value("a").provider.isEmpty());
    }

    void aGroupTakesThePinOnlyWhenEveryInnerNodeCanRunThere() {
        Document document;
        Node n;
        n.type = QStringLiteral("g");
        document.graph.nodes.insert("grp", n);
        const QList<Candidate> all{candidate("gx10", "fugue-helper", "http://gx10.example:8787", {"image.restore"})};
        const CapabilitiesOf mixed = [](const QString &) { return QList<QStringList>{{"image.restore"}, {"text.generate"}}; };
        QCOMPARE(pinNodes(document, {"grp"}, "gx10", all, mixed).refused, (QStringList{"grp"}));
        const CapabilitiesOf alike = [](const QString &) { return QList<QStringList>{{"image.restore"}, {"latent.sample", "image.restore"}}; };
        QCOMPARE(pinNodes(document, {"grp"}, "gx10", all, alike).pinned, (QStringList{"grp"}));
    }

    void requestForReadsWhichPinsTakeEachModel() {
        World world;
        world.type("fugue/staged2",
                   "'capabilities': ['text.encode'],"
                   "'inputs': [{'name': 'prompt', 'type': 'text', 'optional': true}, {'name': 'model', 'type': 'fugue/lora', 'optional': true}],"
                   "'outputs': [{'name': 'text', 'type': 'text'}]",
                   nullptr);
        const QJsonObject onHost{{"resource", "fugue/lora"}, {"hash", "sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}, {"name", "a.safetensors"}};
        const QJsonObject both{{"resource", "fugue/lora"}, {"hash", "sha256:bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"}, {"name", "b.safetensors"}};
        const QJsonObject followed{{"resource", "fugue/lora"}, {"hash", "sha256:cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc"}, {"name", "c.safetensors"}};
        const auto stage = [](const QJsonObject &handle, const QString &pin) {
            QJsonObject made = node("fugue/staged2", {{"model", handle}}, pin);
            made.insert("version", "1.0.0");
            return made;
        };
        const Result<Document> document = Document::fromJson(QJsonObject{
            {"fugue", 1}, {"graph", QJsonObject{{"nodes", QJsonObject{{"a", stage(onHost, "gx10")}, {"b", stage(both, "gx10")}, {"c", stage(both, QString())},
                                                                      {"d", stage(followed, QString())}}}}}});
        QVERIFY2(document.ok(), document.ok() ? "" : qPrintable(document.errors().first().message));
        const ReadinessRequest request = requestFor(*document, world.registry);
        QCOMPARE(request.uses.value("sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa").pins, QStringList{"gx10"});
        QVERIFY(!request.uses.value("sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa").unpinned);
        QCOMPARE(request.uses.value("sha256:bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb").pins, QStringList{"gx10"});
        QVERIFY(request.uses.value("sha256:bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb").unpinned); // used on gx10 and by a node that follows the workflow
        QVERIFY(request.uses.value("sha256:cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc").pins.isEmpty());
    }

    // A node whose result is cached sends nothing, so it needs nothing on the host.
    void aCachedNodeNeedsNothingOnItsHost() {
        Mixed m;
        m.world.type("fugue/with-model",
                     "'inputs': [{'name': 'prompt', 'type': 'text', 'optional': true}, {'name': 'model', 'type': 'fugue/lora', 'optional': true}],"
                     "'outputs': [{'name': 'text', 'type': 'text'}]",
                     nullptr);
        m.world.kernels.add("fugue/with-model", std::make_shared<CapKernel>("latent.sample"));
        const QJsonObject handle{{"resource", "fugue/lora"}, {"hash", "sha256:" + QString(64, 'a')}, {"name", "a.safetensors"}};
        const CompiledGraph graph = m.world.graph(QJsonObject{{"s", node("fugue/with-model", {{"model", handle}}, "gx10")},
                                                              {"o", node("fugue/save", {{"value", from("s.text")}})}});
        GraphCheck check = checkGraph(graph, m.world.environment());
        QList<ProviderInstance> instances;
        for (const ProviderEntry &entry : m.world.providers)
            instances << entry.instance;
        const HostHasFn lacks = [](const QString &, const QJsonObject &) { return HostHas::Lacks; };
        QCOMPARE(preRunRefusals(graph, check, m.world.registry, instances, lacks).size(), 1);
        check.states.insert("s", NodeState::Cached);
        QVERIFY(preRunRefusals(graph, check, m.world.registry, instances, lacks).isEmpty());
    }

    // A file picked here has no hash: the run on a pod resolves it by name and size, so the check asks that, and the run is refused before it starts.
    void anUnhashedFileTheHostLacksRefusesTheRun() {
        Mixed m;
        m.world.type("fugue/with-model",
                     "'inputs': [{'name': 'prompt', 'type': 'text', 'optional': true}, {'name': 'model', 'type': 'fugue/lora', 'optional': true}],"
                     "'outputs': [{'name': 'text', 'type': 'text'}]",
                     nullptr);
        m.world.kernels.add("fugue/with-model", std::make_shared<CapKernel>("latent.sample"));
        const QJsonObject picked{{"resource", "fugue/lora"}, {"name", "flux-2-klein-4b.safetensors"}, {"size", 7751105712.0}};
        const CompiledGraph graph = m.world.graph(QJsonObject{{"s", node("fugue/with-model", {{"model", picked}})},
                                                              {"o", node("fugue/save", {{"value", from("s.text")}})}},
                                                  "gx10");
        const GraphCheck check = checkGraph(graph, m.world.environment());
        QCOMPARE(check.pins.value("s"), QStringLiteral("gx10")); // Run on sends it there
        QList<ProviderInstance> instances;
        for (const ProviderEntry &entry : m.world.providers)
            instances << entry.instance;
        QJsonObject asked;
        const HostHasFn lacks = [&](const QString &, const QJsonObject &handle) {
            asked = handle;
            return handle.value("hash").toString().isEmpty() ? HostHas::Lacks : HostHas::Has;
        };
        const Errors refused = preRunRefusals(graph, check, m.world.registry, instances, lacks);
        QCOMPARE(refused.size(), 1);
        QVERIFY2(refused.first().message.contains("flux-2-klein-4b.safetensors") && refused.first().message.contains("gx10"), qPrintable(refused.first().message));
        QCOMPARE(asked.value("size").toDouble(), 7751105712.0);
    }

    // The compiler's pin rules: an inner node's own pin wins over its instance's, a nested group inherits the outer pin, and a pin a model pick
    // made on its own (the layout marker) is kept apart, for Run on to override.
    void requestForFollowsTheCompilersPins() {
        World world;
        world.type("fugue/staged2",
                   "'capabilities': ['text.encode'],"
                   "'inputs': [{'name': 'prompt', 'type': 'text', 'optional': true}, {'name': 'model', 'type': 'fugue/lora', 'optional': true}],"
                   "'outputs': [{'name': 'text', 'type': 'text'}]",
                   nullptr);
        const auto handle = [](QChar c) {
            return QJsonObject{{"resource", "fugue/lora"}, {"hash", "sha256:" + QString(64, c)}, {"name", QString(c) + ".safetensors"}};
        };
        const auto stage = [&](QChar c, const QString &pin) {
            QJsonObject made{{"type", "fugue/staged2"}, {"version", "1.0.0"}, {"inputs", QJsonObject{{"model", handle(c)}}}};
            if (!pin.isEmpty())
                made.insert("provider", pin);
            return made;
        };
        const auto group = [](const QJsonObject &nodes) {
            return QJsonObject{{"version", "1.0.0"}, {"name", "G"}, {"inputs", QJsonArray()}, {"outputs", QJsonArray()}, {"nodes", nodes}};
        };
        const auto instance = [](const QString &type, const QString &pin) {
            QJsonObject made{{"type", type}, {"version", "1.0.0"}, {"inputs", QJsonObject()}};
            if (!pin.isEmpty())
                made.insert("provider", pin);
            return made;
        };
        const Result<Document> document = Document::fromJson(QJsonObject{
            {"fugue", 1},
            {"groups", QJsonObject{{"local/solo", group(QJsonObject{{"q", stage('e', {})}})},
                                   {"local/inner", group(QJsonObject{{"k", stage('c', {})}})},
                                   {"local/outer", group(QJsonObject{{"i", stage('a', "Pod")}, {"j", stage('b', {})}, {"n", instance("local/inner", {})}})}}},
            {"graph", QJsonObject{{"nodes", QJsonObject{{"g", instance("local/outer", "gx10")}, {"m", stage('d', "gx10")}, {"gs", instance("local/solo", "gx10")}}}}},
            {"layout", QJsonObject{{"nodes", QJsonObject{{"m", QJsonObject{{"host_pin", QJsonObject{{"host", "gx10"}, {"by", "q.model"}}}}},
                                                          {"gs", QJsonObject{{"host_pin", QJsonObject{{"host", "gx10"}, {"by", "q.model"}}}}}}}}}});
        QVERIFY2(document.ok(), document.ok() ? "" : qPrintable(document.errors().first().message));
        const ReadinessRequest request = requestFor(*document, world.registry);
        const auto use = [&](QChar c) { return request.uses.value("sha256:" + QString(64, c)); };
        QCOMPARE(use('a').pins, QStringList{"Pod"});  // the inner node's own pin wins
        QCOMPARE(use('b').pins, QStringList{"gx10"}); // an inner node with none takes its instance's
        QCOMPARE(use('c').pins, QStringList{"gx10"}); // and so does a nested group's
        QVERIFY(!use('c').unpinned);
        QVERIFY(use('d').pins.isEmpty());             // the model pick's own pin gives way to Run on
        QCOMPARE(use('d').autoPins, QStringList{"gx10"});
        QVERIFY(use('e').pins.isEmpty()); // a group instance's automatic pin gives way too, for what inherits it
        QCOMPARE(use('e').autoPins, QStringList{"gx10"});
        QVERIFY(request.usesKnown);
    }

    void describeCandidatesAsksEveryEnabledInstanceAndNotAStoppedPod() {
        QList<ProviderInstance> instances;
        ProviderInstance a;
        a.name = "box";
        a.type = "omarchy";
        ProviderInstance pod;
        pod.name = "Pod";
        pod.type = "runpod";
        ProviderInstance off;
        off.name = "off";
        off.type = "omarchy";
        off.enabled = false;
        instances << a << pod << off;
        int asked = 0;
        QList<Candidate> got;
        describeCandidates(instances, [&got](QList<Candidate> list) { got = list; },
                           [&asked](const ProviderInstance &) {
                               ++asked;
                               return Result<std::shared_ptr<Provider>>(std::make_shared<FakeProvider>(offering("text.generate", true, "fake")));
                           });
        QTRY_COMPARE(got.size(), 3);
        QCOMPARE(asked, 1);
        QVERIFY(got.at(0).description.ok());
        QCOMPARE(targetState(got.at(1)), QStringLiteral("not_running"));
    }
};

QTEST_GUILESS_MAIN(TestRunPlacement)
#include "test_run_placement.moc"
