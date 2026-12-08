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
#include "engine/runpod.h"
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
    static QString textOf(const QVariantList &entries, const QString &value) {
        for (const QVariant &entry : entries)
            if (entry.toMap().value("value").toString() == value)
                return entry.toMap().value("text").toString();
        return {};
    }
    QString pinOf(const QString &node) const { return m_canvas->document().graph.nodes.value(node).provider; }

private slots:
    void theWorkflowListsAutomaticThisComputerHostsAndPodsOnlyWithTheirState() {
        build();
        const QVariantList entries = m_runOn->workflowEntries();
        QCOMPARE(values(entries), (QStringList{"auto", "local", "gx10", "Pod", "", "start:Pod"})); // a pod with none up offers its Start
        QCOMPARE(entries.at(2).toMap().value("detail").toString(), QStringLiteral("ready"));
        QCOMPARE(entries.at(3).toMap().value("detail").toString(), QStringLiteral("not running")); // a pod that is not up is never asked
        QVERIFY(entries.at(3).toMap().value("dim").toBool());
    }

    // Each line names its machine as Settings > Providers groups it (#1000), the entry's name kept as the value: a paired helper, an ssh host,
    // and two RunPod entries, which go by their own names under the one RunPod account.
    void eachLineNamesItsMachineAndKeepsTheEntryNameAsItsValue() {
        build();
        ProviderInstance ssh;
        ssh.name = "box-ssh";
        ssh.type = "ssh";
        ssh.address = "ssh://me@box.example.ts.net";
        ProviderInstance second;
        second.name = "Pod B";
        second.type = "runpod";
        m_instances << ssh << second;
        m_runOn->refresh(true);
        QTRY_VERIFY(!m_runOn->asking());
        const QVariantList entries = m_runOn->workflowEntries();
        QCOMPARE(values(entries).mid(0, 5), (QStringList{"auto", "local", "gx10", "Pod", "box-ssh"}));
        QCOMPARE(textOf(entries, "local"), QStringLiteral("This computer"));
        QCOMPARE(textOf(entries, "gx10"), QStringLiteral("gx10 · Fugue helper"));
        QCOMPARE(textOf(entries, "box-ssh"), QStringLiteral("box · Fugue helper over ssh"));
        QCOMPARE(textOf(entries, "Pod"), QStringLiteral("RunPod · Pod"));
        QCOMPARE(textOf(entries, "Pod B"), QStringLiteral("RunPod · Pod B"));
        QCOMPARE(textOf(m_runOn->nodeEntries({"res"}), "gx10"), QStringLiteral("gx10 · Fugue helper")); // the node menu says it the same way
    }

    // Automatic says where the scheduler would send the work now (selectProvider), and nothing when that is not known yet.
    void automaticSaysWhereItGoesWhenThatIsKnown() {
        build();
        QCOMPARE(textOf(m_runOn->workflowEntries(), "auto"), QStringLiteral("Automatic (This computer)")); // the local helper comes first
        m_instances[1].enabled = false; // no helper here: the paired host takes the work
        m_runOn->refresh(true);
        QTRY_VERIFY(!m_runOn->asking());
        QCOMPARE(textOf(m_runOn->workflowEntries(), "auto"), QStringLiteral("Automatic (gx10)"));
        RunOnModel unasked(m_canvas.get(), [this] { return m_instances; }, {}); // nothing has answered yet
        QCOMPARE(textOf(unasked.workflowEntries(), "auto"), QStringLiteral("Automatic"));
    }

    // Where a node's model picker opens (#848): the node's own pin, else the workflow's Run on, else where Automatic goes; this computer's
    // helper is this computer (empty).
    void runsOnFollowsThePinTheWorkflowAndAutomatic() {
        build();
        QCOMPARE(m_runOn->runsOn({"smp"}), QString()); // Automatic: the local helper comes first
        m_runOn->setWorkflow("gx10");
        QCOMPARE(m_runOn->runsOn({"smp"}), QStringLiteral("gx10"));
        QCOMPARE(m_runOn->runsOn({}), QStringLiteral("gx10")); // no provider node yet: the workflow's
        m_runOn->setWorkflow("local");
        QCOMPARE(m_runOn->runsOn({"smp"}), QString());
        m_runOn->pinNodes({"smp"}, "gx10");
        QCOMPARE(m_runOn->runsOn({"smp"}), QStringLiteral("gx10"));
        m_runOn->setWorkflow("auto");
        m_runOn->pinNodes({"smp"}, "auto");
        m_instances[1].enabled = false; // no helper here: Automatic sends the work to the host
        m_runOn->refresh(true);
        QTRY_VERIFY(!m_runOn->asking());
        QCOMPARE(m_runOn->runsOn({"smp"}), QStringLiteral("gx10"));
    }

    // #848: the banner re-reads the models when where nodes run changes (targetsChanged), not on every edit: a move changes no target, a pin
    // and Run on do.
    void anEditThatMovesNoTargetDoesNotTellTheTargetsChanged() {
        build();
        QSignalSpy targets(m_runOn.get(), &RunOnModel::targetsChanged);
        QSignalSpy summary(m_runOn.get(), &RunOnModel::summaryChanged);
        Document moved = m_canvas->document();
        QJsonObject layout = moved.layout.value("nodes").toObject();
        layout.insert("smp", QJsonObject{{"pos", QJsonArray{120, 40}}});
        moved.layout.insert("nodes", layout);
        m_canvas->commit(moved, "Move");
        QVERIFY(summary.count() > 0);
        QCOMPARE(targets.count(), 0);
        m_runOn->pinNodes({"smp"}, "gx10");
        QCOMPARE(targets.count(), 1);
        m_runOn->setWorkflow("gx10");
        QCOMPARE(targets.count(), 2);
    }

    // A pod that is up says what it costs an hour, as runpod.json kept it at its start.
    void aRunningPodSaysItsHourlyPrice() {
        build();
        QDir().mkpath(QFileInfo(runPodStatePath()).absolutePath());
        RunPodState state;
        state.state = "ready";
        state.pricePerHour = 0.4;
        QFile file(runPodStatePath());
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QJsonDocument(QJsonObject{{"Pod", state.toJson()}}).toJson());
        file.close();
        m_instances[3].address = "ssh://root@203.0.113.5:22"; // the pod is up
        m_runOn->refresh(true);
        QTRY_VERIFY(!m_runOn->asking());
        const QVariantList entries = m_runOn->workflowEntries();
        QString detail;
        for (const QVariant &entry : entries)
            if (entry.toMap().value("value").toString() == "Pod")
                detail = entry.toMap().value("detail").toString();
        QFile::remove(runPodStatePath());
        QCOMPARE(detail, QStringLiteral("ready · $0.40/h"));
    }

    // A pod that is not running says so with an action (spec 8.12): the pick starts nothing and places nothing; the window opens its Start,
    // which asks with the price first.
    void aPodThatIsNotRunningOffersItsStartAndPlacesNothing() {
        build();
        QSignalSpy asked(m_runOn.get(), &RunOnModel::startPodRequested);
        QCOMPARE(m_runOn->workflowEntries().last().toMap().value("text").toString(), QStringLiteral("Start pod: Pod\u2026"));
        m_runOn->setWorkflow("start:Pod");
        QCOMPARE(asked.count(), 1);
        QCOMPARE(asked.takeFirst().at(0).toString(), QStringLiteral("Pod"));
        QCOMPARE(m_canvas->document().graph.runOn, QString());
        m_runOn->pinNodes({"res"}, "start:Pod");
        QCOMPARE(asked.count(), 1);
        QCOMPARE(pinOf("res"), QString());
        m_runOn->makeDefault({"res"}, "start:Pod");
        QCOMPARE(asked.count(), 2);
        QCOMPARE(m_canvas->document().graph.runOn, QString());
        m_instances.removeLast(); // no RunPod instance: no row
        m_runOn->refresh(true);
        QTRY_VERIFY(!m_runOn->asking());
        QVERIFY(!values(m_runOn->workflowEntries()).contains("start:Pod"));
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

    // The default omarchy entry keeps its stored name "This machine" (workflows pin it), and the window says "This computer" (#1003).
    void aPinToTheStoredThisMachineNameSaysThisComputer() {
        build();
        ProviderInstance local; // as engine/providers.cpp makes it with no providers.json
        local.name = "This machine";
        local.type = "omarchy";
        m_instances.prepend(local);
        m_runOn->refresh(true);
        QTRY_VERIFY(!m_runOn->asking());
        m_runOn->setWorkflow("This machine");
        QCOMPARE(m_runOn->workflow(), QStringLiteral("This machine")); // the pin resolves by its stored name
        QCOMPARE(m_runOn->workflowText(), QStringLiteral("This computer (omarchy-local-ai)"));
        QCOMPARE(textOf(m_runOn->nodeEntries({"res"}), "This machine"), QStringLiteral("This computer (omarchy-local-ai)"));
    }

    void aTextNodeMenuListsOnlyTheServerNotTheHelperOrThePod() {
        build();
        QCOMPARE(values(m_runOn->nodeEntries({"enh"})), (QStringList{"auto", "Spark"})); // the pod cannot run it: no Start row either
        QCOMPARE(values(m_runOn->nodeEntries({"res"})), (QStringList{"auto", "Fugue helper", "gx10", "Pod", "", "start:Pod"}));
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

    // The run bar's summary: the default, and how many nodes are not on it; the list names them (docs/ui-ergonomics.md, 2026-11-28).
    void theSummaryNamesTheDefaultAndCountsTheNodesNotOnIt() {
        build();
        QSignalSpy summary(m_runOn.get(), &RunOnModel::summaryChanged);
        QCOMPARE(m_runOn->summaryText(), QStringLiteral("Automatic")); // quiet: nothing differs from Automatic
        QCOMPARE(m_runOn->summaryKind(), QString());
        QVERIFY(m_runOn->differing().isEmpty());
        QVERIFY(!m_runOn->billed());
        m_runOn->setWorkflow("gx10"); // the text node cannot run there: it stays on this computer
        QCOMPARE(m_runOn->summaryText(), QStringLiteral("gx10 · 1 differs"));
        QCOMPARE(m_runOn->summaryKind(), QStringLiteral("host"));
        QCOMPARE(m_runOn->differing().size(), 1);
        QCOMPARE(m_runOn->differing().first().toMap().value("node").toString(), QStringLiteral("enh"));
        QCOMPARE(m_runOn->differing().first().toMap().value("text").toString(), QStringLiteral("This computer"));
        m_runOn->pinNodes({"res"}, "Fugue helper"); // a pin to a local helper is another place than the host
        QCOMPARE(m_runOn->summaryText(), QStringLiteral("gx10 · 2 differ"));
        m_runOn->pinNodes({"res"}, "gx10"); // a pin to the default itself differs from nothing
        QCOMPARE(m_runOn->summaryText(), QStringLiteral("gx10 · 1 differs"));
        m_canvas->undo();
        QCOMPARE(m_runOn->summaryText(), QStringLiteral("gx10 · 2 differ")); // an undo is a change of the summary too
        QVERIFY(summary.count() >= 4);
    }

    void aBadgeSaysWhetherItDiffersWhereItComesFromAndWhetherItBills() {
        build();
        m_runOn->setWorkflow("gx10");
        const int revision = m_runOn->revision();
        const QVariantMap follows = m_runOn->badgeFor({"image.restore"}, QString(), revision);
        QVERIFY(!follows.value("differs").toBool());
        QCOMPARE(follows.value("source").toString(), QStringLiteral("default"));
        QVERIFY(!follows.value("billed").toBool());
        const QVariantMap cannot = m_runOn->badgeFor({"text.generate"}, QString(), revision); // gx10 does not offer it: it stays here
        QVERIFY(cannot.value("differs").toBool());
        QCOMPARE(cannot.value("source").toString(), QStringLiteral("default"));
        QCOMPARE(cannot.value("kind").toString(), QStringLiteral("local"));
        const QVariantMap own = m_runOn->badgeFor({"image.restore"}, "Fugue helper", revision);
        QVERIFY(own.value("differs").toBool());
        QCOMPARE(own.value("source").toString(), QStringLiteral("pin"));
        QVERIFY(!m_runOn->badgeFor({"image.restore"}, "gx10", revision).value("differs").toBool()); // pinned to the default itself
        const QVariantMap group = m_runOn->badgeFor({"image.restore"}, "Fugue helper", revision, true);
        QCOMPARE(group.value("source").toString(), QStringLiteral("group"));
        QVERIFY(!group.value("differs").toBool()); // a group's inner node is a follower
        const QVariantMap model = m_runOn->badgeFor({"image.restore"}, "Fugue helper", revision, false, true);
        QCOMPARE(model.value("source").toString(), QStringLiteral("model"));
        QVERIFY(!model.value("differs").toBool());
        const QVariantMap pod = m_runOn->badgeFor({"image.restore"}, "Pod", revision);
        QVERIFY(pod.value("billed").toBool());
        QCOMPARE(pod.value("kind").toString(), QStringLiteral("cloud"));
        m_runOn->setWorkflow("Pod");
        QVERIFY(m_runOn->billed());
        QCOMPARE(m_runOn->summaryKind(), QStringLiteral("cloud"));
    }

    void theNodeMenuStartsWithTheDefaultAndEndsWithMakeItTheDefault() {
        build();
        QCOMPARE(m_runOn->nodeEntries({"res"}).first().toMap().value("text").toString(), QStringLiteral("Workflow default (Automatic)"));
        QVERIFY(!values(m_runOn->nodeEntries({"res"})).last().startsWith("default:")); // it follows: nothing to make
        m_runOn->pinNodes({"res"}, "gx10");
        const QVariantList entries = m_runOn->nodeEntries({"res"});
        QCOMPARE(entries.last().toMap().value("value").toString(), QStringLiteral("default:gx10"));
        QCOMPARE(entries.last().toMap().value("text").toString(), QStringLiteral("Make gx10 the workflow default"));
        m_runOn->setWorkflow("gx10");
        QVERIFY(!values(m_runOn->nodeEntries({"res"})).last().startsWith("default:")); // already the default
    }

    void makingATargetTheDefaultIsOneUndoStepAndTheNodeFollowsIt() {
        build();
        m_runOn->pinNodes({"res"}, "gx10");
        m_runOn->pinNodes({"dec"}, "Fugue helper");
        const int before = m_canvas->undoStack()->count();
        m_runOn->makeDefault({"res"}, "gx10");
        QCOMPARE(m_canvas->undoStack()->count(), before + 1);
        QCOMPARE(m_runOn->workflow(), QStringLiteral("gx10"));
        QCOMPARE(pinOf("res"), QString());                              // it follows the default now
        QCOMPARE(pinOf("dec"), QStringLiteral("Fugue helper")); // another node's pin is left alone
        m_canvas->undo();
        QCOMPARE(m_runOn->workflow(), QString());
        QCOMPARE(pinOf("res"), QStringLiteral("gx10"));
    }
};

QTEST_MAIN(TestRunOnModel)
#include "test_run_on_model.moc"
