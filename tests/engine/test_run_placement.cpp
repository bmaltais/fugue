// Where a node runs (#405): a mixed graph placed node by node, the targets a node can be given, the pins a selection sets, and the
// refusal before a run starts. Seam: the scheduler and the pure functions of engine/run_targets.h over fake providers; no window.

#include <QtTest>

#include "engine/hash.h"
#include "engine/helper_provider.h"
#include "engine/readiness.h"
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
        QVERIFY(hasPlacement(m.graph()));
    }

    void aStoppedTargetRefusesBeforeTheRunNamingTheNodeAndTheTarget() {
        Mixed m;
        m.host->setDescribeErrors({makeError("provider_unreachable", "No pod running.")});
        const GraphCheck check = checkGraph(m.graph(), m.world.environment());
        const Errors refused = placementRefusals(check);
        QCOMPARE(refused.size(), 2); // s and d are on gx10
        QCOMPARE(refused.first().node, QStringLiteral("s"));
        QVERIFY2(refused.first().message.contains("gx10") && refused.first().message.contains("Node s"), qPrintable(refused.first().message));
        QCOMPARE(refused.last().node, QStringLiteral("d"));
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
