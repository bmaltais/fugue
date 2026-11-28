// Run on (#405): the window's model of where the workflow and its nodes run, over a CanvasModel and fake providers (no window, no network).
//
// Seam: run/run_on_model.h with canvas/canvas_model.h. The capability rules and the pins are engine/run_targets.h's (test_run_placement);
// this proves what the window adds: one undo step per choice, the nodes a target can run, a group's pin, the badge, and the note.

#include <QSignalSpy>
#include <QUndoStack>
#include <QtTest>

#include "canvas/canvas_model.h"
#include "engine/fake_provider.h"
#include "engine/registry.h"
#include "nodes/builtin.h"
#include "run/run_on_model.h"

using namespace fugue;

namespace {

Description offering(const QStringList &capabilities, bool sharesFiles = true) {
    Description description;
    description.engine = QStringLiteral("fake");
    description.sharesFilesystem = sharesFiles;
    for (const QString &capability : capabilities) {
        CapabilityOffer offer;
        offer.capability = capability;
        OfferedModel model;
        model.status = ModelStatus::Ready;
        offer.models.append(model);
        description.capabilities.append(offer);
    }
    return description;
}

const char *mixed = R"({
  "fugue": 1,
  "graph": {"nodes": {
    "enh": {"type": "fugue/enhance-prompt", "version": "1.1.0", "inputs": {}},
    "smp": {"type": "fugue/sampler", "version": "1.5.0", "inputs": {}},
    "dec": {"type": "fugue/vae-decode", "version": "1.0.0", "inputs": {"samples": {"from": "smp.latent"}}},
    "res": {"type": "fugue/restore-image", "version": "1.0.0", "inputs": {}}}},
  "layout": {"nodes": {"enh": {"pos": [0, 0]}, "smp": {"pos": [300, 0]}, "dec": {"pos": [600, 0]}, "res": {"pos": [900, 0]}}}
})";

} // namespace

class TestRunOnModel : public QObject {
    Q_OBJECT

    Registry m_registry;
    std::unique_ptr<CanvasModel> m_canvas;
    QList<ProviderInstance> m_instances;
    std::unique_ptr<RunOnModel> m_runOn;

    void build(const char *document = mixed) {
        m_registry = Registry();
        nodes::addBuiltinNodeTypes(m_registry);
        m_canvas = std::make_unique<CanvasModel>(&m_registry);
        m_canvas->setDocument(Document::load(QByteArray(document)).value());
        ProviderInstance spark; // a model server on this machine's network
        spark.name = "Spark";
        spark.type = "omarchy";
        spark.address = "http://spark.example.ts.net:8080";
        ProviderInstance helper; // this computer's helper
        helper.name = "Fugue helper";
        helper.type = "fugue-helper";
        ProviderInstance host;
        host.name = "gx10";
        host.type = "fugue-helper";
        host.address = "http://gx10.example.ts.net:8787";
        ProviderInstance pod;
        pod.name = "Pod";
        pod.type = "runpod";
        m_instances = {spark, helper, host, pod};
        m_runOn = std::make_unique<RunOnModel>(
            m_canvas.get(), [this] { return m_instances; }, [](const ProviderInstance &instance) {
                QStringList capabilities;
                if (instance.name == "Spark")
                    capabilities = {"text.generate", "image.generate"};
                else
                    capabilities = {"latent.encode", "latent.sample", "latent.decode", "image.restore", "image.upscale", "text.encode"};
                return Result<std::shared_ptr<Provider>>(std::make_shared<FakeProvider>(offering(capabilities, instance.name == "Fugue helper")));
            });
        m_runOn->refresh(true);
        QTRY_VERIFY(!m_runOn->asking());
    }

    QStringList values(const QVariantList &entries) const {
        QStringList out;
        for (const QVariant &entry : entries)
            out << entry.toMap().value("value").toString();
        return out;
    }
    QString pinOf(const QString &node) const { return m_canvas->document().graph.nodes.value(node).provider; }

private slots:
    void theWorkflowListsAutomaticThisComputerHostsAndPodsOnlyWithTheirState() {
        build();
        const QVariantList entries = m_runOn->workflowEntries();
        QCOMPARE(values(entries), (QStringList{"auto", "local", "gx10", "Pod"}));
        QCOMPARE(entries.at(2).toMap().value("detail").toString(), QStringLiteral("ready"));
        QCOMPARE(entries.at(3).toMap().value("detail").toString(), QStringLiteral("not running")); // a pod that is not up is never asked
        QVERIFY(entries.at(3).toMap().value("dim").toBool());
    }

    void aWorkflowChoiceIsOneUndoStepAndFollowsUndoAndRedo() {
        build();
        QSignalSpy changed(m_runOn.get(), &RunOnModel::workflowChanged);
        m_runOn->setWorkflow("gx10");
        QCOMPARE(m_canvas->document().graph.runOn, QStringLiteral("gx10"));
        QCOMPARE(m_runOn->workflow(), QStringLiteral("gx10"));
        QCOMPARE(m_runOn->workflowText(), QStringLiteral("gx10"));
        m_canvas->undo();
        QCOMPARE(m_canvas->document().graph.runOn, QString());
        QCOMPARE(m_runOn->workflow(), QString());
        m_canvas->redo();
        QCOMPARE(m_runOn->workflow(), QStringLiteral("gx10"));
        QCOMPARE(changed.count(), 3);
        m_runOn->setWorkflow("auto");
        QCOMPARE(m_runOn->workflow(), QString());
        QCOMPARE(m_runOn->workflowText(), QStringLiteral("Automatic"));
    }

    void aTextNodeMenuListsOnlyTheServerNotTheHelperOrThePod() {
        build();
        QCOMPARE(values(m_runOn->nodeEntries({"enh"})), (QStringList{"auto", "Spark"}));
        QCOMPARE(values(m_runOn->nodeEntries({"res"})), (QStringList{"auto", "Fugue helper", "gx10", "Pod"}));
    }

    // A model pick's pin carries a marker that later writes follow; pinning to the same host makes it the person's own, which is a change to commit.
    void pinningToTheHostAModelPickUsedCommitsTheMarkerAway() {
        build();
        Document picked = m_canvas->document();
        picked.graph.nodes["smp"].provider = QStringLiteral("gx10");
        picked.layout.insert("nodes", QJsonObject{{"smp", QJsonObject{{"pos", QJsonArray{300, 0}}, {"host_pin", QJsonObject{{"host", "gx10"}, {"by", "a.model"}}}}}});
        m_canvas->commitWhole(picked, "pick");
        QCOMPARE(m_runOn->pinNodes({"smp"}, "gx10").value("pinned").toInt(), 1);
        QCOMPARE(pinOf("smp"), QStringLiteral("gx10"));
        QVERIFY(!m_canvas->document().layout.value("nodes").toObject().value("smp").toObject().contains("host_pin"));
    }

    // Inside a group an inner node shows the pin it inherits, and says it is not its own; the menu says it is still asking.
    void aBadgeShowsAnInheritedPinAndTheMenuSaysItIsChecking() {
        build();
        const QVariantMap inherited = m_runOn->badgeFor({"image.restore"}, "gx10", m_runOn->revision(), true);
        QCOMPARE(inherited.value("target").toString(), QStringLiteral("gx10"));
        QVERIFY(inherited.value("inherited").toBool());
        QVERIFY(!inherited.value("pinned").toBool());
        QVERIFY(m_runOn->badgeFor({"image.restore"}, "gx10", m_runOn->revision()).value("pinned").toBool());
        m_runOn->refresh(true);
        QVERIFY(m_runOn->asking());
        const QVariantList asking = m_runOn->nodeEntries({"res"});
        QCOMPARE(asking.last().toMap().value("enabled").toBool(), false);
        QTRY_VERIFY(!m_runOn->asking());
        QVERIFY(m_runOn->nodeEntries({"res"}).last().toMap().value("enabled", true).toBool());
    }

    // A pin a model pick made on its own gives way to the workflow's Run on, and the card names where the node really goes.
    void anAutomaticPinGivesWayOnTheCardWhenTheWorkflowRunsSomewhere() {
        build();
        Document picked = m_canvas->document();
        picked.graph.nodes["smp"].provider = QStringLiteral("gx10");
        picked.layout.insert("nodes", QJsonObject{{"smp", QJsonObject{{"pos", QJsonArray{300, 0}}, {"host_pin", QJsonObject{{"host", "gx10"}, {"by", "a.model"}}}}},
                                                  {"res", QJsonObject{{"pos", QJsonArray{900, 0}}}}});
        picked.graph.nodes["res"].provider = QStringLiteral("gx10"); // the person's own
        m_canvas->commitWhole(picked, "pick");
        QCOMPARE(m_runOn->ownPin("smp", "gx10", 0), QStringLiteral("gx10")); // the workflow follows Automatic: the pin stands
        m_runOn->setWorkflow("Pod");
        QCOMPARE(m_runOn->ownPin("smp", "gx10", 0), QString());              // gives way
        QCOMPARE(m_runOn->ownPin("res", "gx10", 0), QStringLiteral("gx10")); // the person's own pin wins
    }

    // The cards ask for the candidates once per change, not once per node: providers.json is read once for many badges.
    void theCandidatesAreMadeOncePerChangeNotPerBadge() {
        build();
        int reads = 0;
        RunOnModel counted(m_canvas.get(), [&] { ++reads; return m_instances; }, [](const ProviderInstance &) {
            return Result<std::shared_ptr<Provider>>(std::make_shared<FakeProvider>(offering({"latent.sample"})));
        });
        counted.setWorkflow("gx10"); // the cards read the candidates to say whether the workflow's target runs them
        reads = 0;
        for (int i = 0; i < 30; ++i)
            counted.badgeFor({"image.restore"}, QString(), counted.revision());
        QVERIFY(reads <= 1); // at most once for thirty cards
        counted.refresh(true); // a menu opening asks again, and providers.json is read again
        QTRY_VERIFY(!counted.asking());
        const int afterAsk = reads;
        for (int i = 0; i < 30; ++i)
            counted.badgeFor({"latent.sample"}, QString(), counted.revision());
        QVERIFY(reads <= afterAsk + 1);
    }

    void theMixedGraphIsPlacedNodeByNodeEachPinTheirOwn() {
        build();
        QCOMPARE(m_runOn->pinNodes({"enh"}, "Spark").value("pinned").toInt(), 1);
        QCOMPARE(m_runOn->pinNodes({"smp", "dec"}, "gx10").value("pinned").toInt(), 2);
        QCOMPARE(m_runOn->pinNodes({"res"}, "Fugue helper").value("pinned").toInt(), 1);
        QCOMPARE(pinOf("enh"), QStringLiteral("Spark"));
        QCOMPARE(pinOf("smp"), QStringLiteral("gx10"));
        QCOMPARE(pinOf("dec"), QStringLiteral("gx10"));
        QCOMPARE(pinOf("res"), QStringLiteral("Fugue helper"));
        // The badge says where each goes, and which is the person's pin.
        const QVariantMap badge = m_runOn->badgeFor({"latent.sample"}, "gx10", m_runOn->revision());
        QVERIFY(badge.value("pinned").toBool());
        QCOMPARE(badge.value("target").toString(), QStringLiteral("gx10"));
        QCOMPARE(badge.value("kind").toString(), QStringLiteral("host"));
        QCOMPARE(m_runOn->badgeFor({"image.restore"}, "Fugue helper", 0).value("kind").toString(), QStringLiteral("local"));
        // The mixing note stands on a pinned node whose provider neighbour runs elsewhere.
        QCOMPARE(m_runOn->mixNote("dec"), QString()); // dec's provider neighbour, smp, is on gx10 too: no note
        m_runOn->pinNodes({"smp"}, "Fugue helper");
        QVERIFY(m_runOn->mixNote("dec").contains("uploaded or downloaded"));
    }

    void aSelectionIsPinnedInOneUndoStepAndTheRestAreCounted() {
        build();
        m_canvas->select({"enh", "smp", "dec", "res"}, "replace");
        const int before = m_canvas->undoStack()->count();
        const QVariantMap outcome = m_runOn->pinNodes(m_canvas->selectedIds(), "gx10");
        QCOMPARE(outcome.value("pinned").toInt(), 3);
        QCOMPARE(outcome.value("refused").toInt(), 1); // the text node: gx10 cannot run it
        QVERIFY(outcome.value("text").toString().contains("1 cannot run on gx10"));
        QCOMPARE(m_canvas->undoStack()->count(), before + 1);
        QCOMPARE(pinOf("enh"), QString());
        QCOMPARE(pinOf("res"), QStringLiteral("gx10"));
        m_canvas->undo();
        QCOMPARE(pinOf("smp"), QString());
        QCOMPARE(pinOf("res"), QString());
    }

    void followingTheWorkflowClearsThePin() {
        build();
        m_runOn->pinNodes({"res"}, "gx10");
        m_runOn->pinNodes({"res"}, "auto");
        QCOMPARE(pinOf("res"), QString());
        const int steps = m_canvas->undoStack()->count();
        m_runOn->pinNodes({"res"}, "auto"); // nothing changes: no step
        QCOMPARE(m_canvas->undoStack()->count(), steps);
    }

    void aWorkflowTargetShowsOnlyOnNodesItCanRun() {
        build();
        m_runOn->setWorkflow("gx10");
        QCOMPARE(m_runOn->badgeFor({"image.restore"}, QString(), m_runOn->revision()).value("target").toString(), QStringLiteral("gx10"));
        QCOMPARE(m_runOn->badgeFor({"text.generate"}, QString(), m_runOn->revision()).value("target").toString(), QString()); // gx10 does not offer it
        QVERIFY(!m_runOn->badgeFor({}, QString(), 0).value("placeable").toBool()); // a node no provider serves has no badge
    }

    void aGroupTakesThePinOnlyWhenEveryProviderNodeInsideCanRunThere() {
        build();
        m_canvas->select({"smp", "dec"}, "replace");
        QVERIFY(!m_canvas->groups()->makeGroup().isEmpty());
        const QStringList cards = [this] {
            QStringList out;
            for (const QString &id : m_canvas->document().graph.nodes.keys())
                if (m_canvas->isGroup(id))
                    out << id;
            return out;
        }();
        QCOMPARE(cards.size(), 1);
        QCOMPARE(m_canvas->needsOf(cards.first()).size(), 2);
        QCOMPARE(m_runOn->pinNodes(cards, "Spark").value("refused").toInt(), 1); // a text server cannot sample
        QCOMPARE(m_runOn->pinNodes(cards, "gx10").value("pinned").toInt(), 1);
        QCOMPARE(pinOf(cards.first()), QStringLiteral("gx10")); // one pin for the instance; its inner nodes inherit it
    }
};

QTEST_MAIN(TestRunOnModel)
#include "test_run_on_model.moc"
