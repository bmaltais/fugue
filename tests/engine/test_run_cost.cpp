// What a run cost, after it (#403, spec 8.12 and 9.4): each paid job's price applied to what it used (engine/cost_estimate.h costOfJob, the sum the
// estimate before a run makes too), recorded on the node, its items and the run. Worked out by hand from the vendors' prices
// (share/providers/*-models.json: each row's source and day).
//
// Seams: costOfJob() against the estimate's own answer for the same graph (a table of the four vendors' models, no run), and the scheduler's Run
// with a fake provider instance of a paid type whose jobs the test finishes with the values used it chooses (events, run.json). No network.

#include <QJsonArray>
#include <QJsonDocument>
#include <QtTest>

#include "cost_support.h"
#include "engine/run_cost.h"

using namespace fugue;
using namespace fugue::test;

namespace {

// A paid node whose request carries the sizes written on it, as Generate Image's do: the fake provider can echo them as the values used.
class SizedKernel : public FakeGenerateKernel {
public:
    Result<JobRequest> request(const NodeContext &context, const Selection &selection) override {
        Result<JobRequest> made = FakeGenerateKernel::request(context, selection);
        for (const char *name : {"width", "height", "steps"})
            if (context.inputs.contains(QLatin1String(name)))
                made.value().params.insert(QLatin1String(name), qint64(context.input(QLatin1String(name)).number()));
        return made;
    }
    Result<Values> outputs(const NodeContext &, const Selection &, const JobResult &result) override {
        QFile file(result.outputs.value("result").toObject().value("path").toString());
        if (!file.open(QIODevice::ReadOnly))
            return makeError(QStringLiteral("node_bad_output"), QStringLiteral("The job gave no result.txt."));
        return Values{{"text", QString::fromUtf8(file.readAll())}};
    }
};

QByteArray paid(const QString &id, const QString &model, const QString &extra = {}) {
    return QStringLiteral("'%1': {'type': 'fugue/paid-run', 'inputs': {'prompt': 'x', 'model': {'resource': 'fugue/image-model', 'name': '%2'}%3}},"
                          " 's%1': {'type': 'fugue/save', 'inputs': {'value': {'from': '%1.text'}}},")
        .arg(id, model, extra.isEmpty() ? QString() : QStringLiteral(", ") + extra)
        .toUtf8();
}

// What a job used when it made what was asked: the sizes and steps of its request, which the providers report as they made them.
QJsonObject asked(const JobRequest &request) {
    QJsonObject used;
    for (const char *name : {"width", "height", "steps"})
        if (request.params.contains(QLatin1String(name)))
            used.insert(QLatin1String(name), request.params.value(QLatin1String(name)));
    return used;
}

struct Finished {
    QList<QJsonObject> events;
    QJsonObject state;
    RunOutcome outcome;
    QJsonObject cost(const QString &event, const QString &node = {}, int which = 0) const {
        int seen = 0;
        for (const QJsonObject &e : events)
            if (e.value("event").toString() == event && e.value("node").toString() == node && seen++ == which)
                return e.value("cost").toObject();
        return {};
    }
    bool happened(const QString &event, const QString &node) const {
        for (const QJsonObject &e : events)
            if (e.value("event").toString() == event && e.value("node").toString() == node)
                return true;
        return false;
    }
    bool has(const QString &event, const QString &node) const {
        for (const QJsonObject &e : events)
            if (e.value("event").toString() == event && e.value("node").toString() == node)
                return e.contains("cost");
        return false;
    }
    QJsonObject done() const { return events.last().value("cost").toObject(); }
};

class Bench2 : public Bench {
public:
    explicit Bench2(const QString &type = QStringLiteral("fal")) : Bench(type) {
        world.type("fugue/paid-run",
                   "'capabilities': ['image.generate'], 'inputs': [{'name': 'prompt', 'type': 'text'}, {'name': 'model', 'type': 'fugue/image-model', 'optional': true},"
                   " {'name': 'width', 'type': 'number', 'optional': true, 'integer': true}, {'name': 'height', 'type': 'number', 'optional': true, 'integer': true},"
                   " {'name': 'steps', 'type': 'number', 'optional': true, 'integer': true}],"
                   "'outputs': [{'name': 'text', 'type': 'text'}]",
                   nullptr);
        world.kernels.add("fugue/paid-run", std::make_shared<SizedKernel>());
        world.type("fugue/captions-run", "'deterministic': false, 'inputs': [], 'outputs': [{'name': 'items', 'type': 'text', 'list': true}]",
                   [](const NodeContext &) -> Result<Values> { return Values{{"items", Value::list({Value("a"), Value("b"), Value("c")})}}; });
    }

    // The run may send to the paid service (8.2): the person allowed it.
    static RunOptions allowed() {
        RunOptions options;
        options.remoteAllowed.insert(QStringLiteral("cloud"));
        return options;
    }

    using Answer = std::function<void(FakeProvider &, const QString &job, int index)>;

    // Runs the graph to its end, answering each job as it is sent.
    Finished run(const QByteArray &nodes, const Answer &answer) {
        QByteArray text = nodes;
        text.chop(1);
        const CompiledGraph graph = world.graph("{" + text + "}");
        const RunFolder folder = world.folder();
        Run running(graph, folder, world.environment(), allowed());
        running.start();
        int answered = 0;
        while (!running.isFinished()) {
            QTest::qWait(5);
            const QStringList jobs = cloud->jobs();
            for (; answered < jobs.size(); ++answered)
                answer(*cloud, jobs.at(answered), answered);
        }
        Finished done;
        done.events = folder.events();
        done.state = folder.state();
        done.outcome = running.outcome();
        return done;
    }

    // What the run's own answer is when every job comes back as asked.
    Finished runAsAsked(const QByteArray &nodes, const QJsonObject &extraUsed = {}, const QJsonObject &stats = {}) {
        return run(nodes, [&](FakeProvider &provider, const QString &job, int) {
            QJsonObject used = asked(provider.submitted(job));
            for (auto it = extraUsed.begin(); it != extraUsed.end(); ++it)
                used.insert(it.key(), it.value());
            provider.finish(job, {{"result.txt", "x"}}, used, stats);
        });
    }
};

constexpr const char *kFlux = "fal-ai/flux/dev";

} // namespace

class TestRunCost : public QObject {
    Q_OBJECT

private slots:
    // The estimate before a run and the cost after it are one sum (costOfJob is the estimate's own function): a job that came back as asked costs
    // what the check said, for each vendor's way of billing. Worked out by hand from the tables' prices.
    void theRecordOfAJobThatCameBackAsAskedIsTheEstimate() {
        struct Row {
            const char *model;
            const char *written; // the node's inputs
            int width, height;   // what the job used: what was asked
            int steps;           // 0: none written
            qint64 nano;
            bool least;
        };
        const Row rows[] = {
            {kFlux, "'width': 1024, 'height': 1536", 1024, 1536, 0, 50000000, false},                                 // 1.5 MP billed 2 at $0.025
            {"fal-ai/flux-pro/kontext", "'width': 512, 'height': 512", 512, 512, 0, 40000000, false},                  // $0.04 a picture
            {"black-forest-labs/flux-schnell", "'width': 2048, 'height': 2048", 2048, 2048, 0, 3000000, false},        // $0.003 whatever the size
            {"gemini-3-pro-image", "'width': 4096, 'height': 4096", 4096, 4096, 0, 240000000, true},                    // 4K tier, prompt tokens billed too
            {"gemini-3-pro-image", "'width': 2048, 'height': 2048", 2048, 2048, 0, 134000000, true},                    // 2K tier
            {"@cf/black-forest-labs/flux-1-schnell", "'width': 1024, 'height': 1024, 'steps': 4", 1024, 1024, 4, 211200 + 4 * 105600, false}, // $0.0002112 + 4 steps
            {kCloudflare9b, "'width': 2048, 'height': 1024", 2048, 1024, 0, 17000000, false},                           // $0.015 first MP + $0.002
            {kCloudflare9b, "'width': 4096, 'height': 4096", 1920, 1920, 0, 15000000 + 2000000 * 3, false},            // held to 1920: 3.5 MP billed 4
            {"@cf/black-forest-labs/flux-2-dev", "'width': 1024, 'height': 1024, 'steps': 10", 1024, 1024, 10, 16000000, false},
        };
        for (const Row &row : rows) {
            Bench bench;
            const CostEstimate estimate = bench.cost(Bench::node("g", row.model, row.written));
            const Description described = pricedDescription();
            const OfferedModel *offer = nullptr;
            for (const OfferedModel &model : described.capabilities.first().models)
                if (model.handle.value("name").toString() == QLatin1String(row.model))
                    offer = &model;
            QVERIFY2(offer && offer->price, row.model);
            QJsonObject used{{"width", row.width}, {"height", row.height}};
            if (row.steps)
                used.insert("steps", row.steps);
            const JobCost cost = costOfJob(*offer->price, offer->defaults, used);
            QVERIFY2(cost.nano, row.model);
            QVERIFY2(*cost.nano == row.nano, qPrintable(QStringLiteral("%1: %2").arg(row.model).arg(*cost.nano)));
            QVERIFY2(estimate.nano == row.nano, qPrintable(QStringLiteral("estimate of %1: %2").arg(row.model).arg(estimate.nano)));
            QCOMPARE(cost.inputsUnpriced, row.least);
            QCOMPARE(estimate.atLeast(), row.least);
            QCOMPARE(cost.approximate, estimate.approximate);
        }
    }

    // What no price covers is a floor, and a model with no figure for what was used is unknown, not free.
    void aJobWhoseSizeIsMissingFromWhatItUsedIsNotPricedAsFree() {
        const Description described = pricedDescription();
        const auto offer = [&](const char *name) -> const OfferedModel & {
            for (const OfferedModel &model : described.capabilities.first().models)
                if (model.handle.value("name").toString() == QLatin1String(name))
                    return model;
            qFatal("no such model");
        };
        // Cloudflare's FLUX.2 dev is billed by the megapixel and the step: no size and no step count in `used`, no figure.
        const OfferedModel &dev = offer("@cf/black-forest-labs/flux-2-dev");
        QVERIFY(!costOfJob(*dev.price, dev.defaults, {}).nano);
        QVERIFY(!costOfJob(*dev.price, dev.defaults, QJsonObject{{"width", 1024}, {"height", 1024}, {"steps", 0}}).nano);
        // The model's default steps are the ones used when none were sent (25 at 1 MP: $0.04).
        QCOMPARE(*costOfJob(*dev.price, dev.defaults, QJsonObject{{"width", 1024}, {"height", 1024}}).nano, NanoUsd(25 * 1600000));
        // fal's FLUX.1 [dev] with no size said and none sent: the vendor's own, 1024 x 768 (one megapixel billed).
        const OfferedModel &flux = offer(kFlux);
        QCOMPARE(*costOfJob(*flux.price, flux.defaults, {}).nano, NanoUsd(25000000));
        // An input picture on Cloudflare's klein 9B: 511 x 511 is a quarter of a megapixel, billed a whole one at $0.002; one whose size is
        // not said makes the figure a floor.
        const OfferedModel &klein = offer(kCloudflare9b);
        const QJsonObject out{{"width", 2048}, {"height", 1024}};
        QJsonObject with = out;
        with.insert("input_pictures", QJsonArray{QJsonObject{{"width", 511}, {"height", 511}}});
        QCOMPARE(*costOfJob(*klein.price, klein.defaults, with).nano, NanoUsd(19000000));
        QVERIFY(!costOfJob(*klein.price, klein.defaults, with).inputsUnpriced);
        with.insert("input_pictures", QJsonArray{QJsonObject{}});
        QCOMPARE(*costOfJob(*klein.price, klein.defaults, with).nano, NanoUsd(17000000));
        QVERIFY(costOfJob(*klein.price, klein.defaults, with).inputsUnpriced);
        // Replicate's klein is billed by the megapixels it was sent (0.25 here, a whole one at $0.001 as the rounding is not stated).
        const OfferedModel &replicate = offer("black-forest-labs/flux-2-klein-4b");
        QCOMPARE(*costOfJob(*replicate.price, replicate.defaults, QJsonObject{{"width", 512}, {"height", 512}, {"megapixels", 0.25}}).nano, NanoUsd(1000000));
        QCOMPARE(*costOfJob(*replicate.price, replicate.defaults, QJsonObject{{"width", 1448}, {"height", 1448}, {"megapixels", 2}}).nano, NanoUsd(2000000));
    }

    // A run's record, each place it is read: node.done, run.json (the node and the run), run.done; equal to the estimate before it.
    void aPaidNodeRecordsItsCostWhereARunIsRead() {
        Bench2 bench;
        const QByteArray nodes = paid("g", kFlux, "'width': 1024, 'height': 1536");
        const CostEstimate before = bench.cost(Bench::node("g", kFlux, "'width': 1024, 'height': 1536"));
        const Finished done = bench.runAsAsked(nodes);
        QCOMPARE(done.outcome.status, RunStatus::Ok);
        const QJsonObject cost = done.cost("node.done", "g");
        QCOMPARE(cost.value("usd").toDouble(), 0.05); // 1.5 MP billed 2 at $0.025
        QVERIFY(cost.value("estimated").toBool());
        QVERIFY(cost.value("approximate").toBool()); // fal does not say what a megapixel is
        QVERIFY(!cost.value("at_least").toBool());
        QVERIFY(!cost.value("unknown").toBool());
        QCOMPARE(done.state.value("nodes").toObject().value("g").toObject().value("cost").toObject(), cost);
        QCOMPARE(done.state.value("cost").toObject(), cost); // one node: the total is its cost
        QCOMPARE(done.done(), cost);                          // run.done
        QVERIFY2(!done.has("node.done", "sg"), "a node of no paid service has no cost");
        // Before and after are the same figure while nothing changed in between.
        QCOMPARE(before.toJson().value("usd").toDouble(), cost.value("usd").toDouble());
        QCOMPARE(before.approximate, cost.value("approximate").toBool());
        QCOMPARE(before.atLeast(), cost.value("at_least").toBool());
    }

    // The same graph again is served from the cache: no job goes out and nothing is recorded, not even a zero.
    void aCachedRerunRecordsNothing() {
        Bench2 bench;
        const QByteArray nodes = paid("g", kFlux, "'width': 1024, 'height': 1024");
        const Finished first = bench.runAsAsked(nodes);
        QCOMPARE(first.cost("node.done", "g").value("usd").toDouble(), 0.025);
        QVERIFY(first.has("node.done", "g")); // the first run did record one: what is checked below is not an absent event's absent key
        const int jobs = bench.cloud->jobs().size();
        const Finished second = bench.runAsAsked(nodes);
        QCOMPARE(second.outcome.status, RunStatus::Ok);
        QCOMPARE(bench.cloud->jobs().size(), jobs); // nothing was sent
        QVERIFY2(second.happened("node.cached", "g"), "the second run served the node from the cache");
        QVERIFY(!second.happened("node.done", "g"));
        QVERIFY(!second.has("node.cached", "g"));
        QVERIFY(second.cost("node.cached", "g").isEmpty());
        QVERIFY(!second.state.contains("cost"));
        QVERIFY(!second.state.value("nodes").toObject().value("g").toObject().contains("cost"));
        QVERIFY(!second.events.last().contains("cost"));
    }

    // A mapped node adds up its items, and says each item's own (node.item, run.json); a figure per item can differ with the size it came back at.
    void aMappedNodeSumsItsItems() {
        Bench2 bench;
        const QByteArray nodes = "'m': {'type': 'fugue/captions-run'},"
                                 " 'g': {'type': 'fugue/paid-run', 'inputs': {'prompt': {'from': 'm.items'}, 'model': {'resource': 'fugue/image-model', 'name': 'fal-ai/flux/dev'}}},"
                                 " 'sg': {'type': 'fugue/save', 'inputs': {'value': {'from': 'g.text'}}},";
        // Three pictures of 1, 2 and 2 megapixels (the sizes a job reports): $0.025 + $0.05 + $0.05.
        const int widths[] = {1024, 1536, 2048};
        const Finished done = bench.run(nodes, [&](FakeProvider &provider, const QString &job, int index) {
            provider.finish(job, {{"result.txt", "x"}}, QJsonObject{{"width", widths[index]}, {"height", 1024}});
        });
        QCOMPARE(done.outcome.status, RunStatus::Ok);
        QCOMPARE(done.cost("node.item", "g", 0).value("usd").toDouble(), 0.025);
        QCOMPARE(done.cost("node.item", "g", 1).value("usd").toDouble(), 0.05);
        QCOMPARE(done.cost("node.item", "g", 2).value("usd").toDouble(), 0.05);
        QCOMPARE(done.cost("node.done", "g").value("usd").toDouble(), 0.125);
        const QJsonArray items = done.state.value("nodes").toObject().value("g").toObject().value("items").toArray();
        QCOMPARE(items.at(1).toObject().value("cost").toObject().value("usd").toDouble(), 0.05);
        QCOMPARE(done.state.value("cost").toObject().value("usd").toDouble(), 0.125);
    }

    // A job that failed after it was sent has a cost nobody knows: unknown (never $0), and the total is "at least" what the others cost.
    // A job the vendor does not bill (JobStatus::notBilled) is exactly nothing.
    void aFailedJobIsUnknownUnlessTheVendorDoesNotBillIt() {
        Bench2 bench;
        const QByteArray nodes = paid("g", kFlux, "'width': 1024, 'height': 1024") + paid("h", kFlux, "'width': 1024, 'height': 1024, 'steps': 2");
        const Finished done = bench.run(nodes, [](FakeProvider &provider, const QString &job, int) {
            if (!provider.submitted(job).params.contains("steps")) // g
                provider.finish(job, {{"result.txt", "x"}}, QJsonObject{{"width", 1024}, {"height", 1024}});
            else // h
                provider.fail(job, makeError(QStringLiteral("node_failed"), QStringLiteral("it broke")));
        });
        QCOMPARE(done.outcome.status, RunStatus::Failed);
        const QJsonObject failed = done.state.value("nodes").toObject().value("h").toObject().value("cost").toObject();
        QVERIFY(failed.value("unknown").toBool());
        QVERIFY(failed.value("at_least").toBool());
        QCOMPARE(failed.value("usd").toDouble(), 0.0);
        QCOMPARE(done.cost("node.error", "h"), failed);
        const QJsonObject total = done.state.value("cost").toObject();
        QCOMPARE(total.value("usd").toDouble(), 0.025);
        QVERIFY(total.value("at_least").toBool()); // never lower than the bill without saying so
        QVERIFY(!total.value("unknown").toBool());
        QCOMPARE(done.done(), total);

        Bench2 free;
        const Finished zero = free.run(paid("g", kFlux, "'width': 1024, 'height': 1024"), [](FakeProvider &provider, const QString &job, int) {
            provider.fail(job, makeError(QStringLiteral("node_failed"), QStringLiteral("fal had an error (HTTP 503)")), true);
        });
        const QJsonObject nothing = zero.done();
        QCOMPARE(nothing.value("usd").toDouble(), 0.0);
        QVERIFY(!nothing.value("unknown").toBool());
        QVERIFY(!nothing.value("at_least").toBool());
        QVERIFY(nothing.value("estimated").toBool());
    }

    // A job cancelled after it was sent is unknown too.
    void aCancelledJobIsUnknown() {
        Bench2 bench;
        const QByteArray nodes = paid("g", kFlux, "'width': 1024, 'height': 1024");
        QByteArray text = nodes;
        text.chop(1);
        const RunFolder folder = bench.world.folder();
        Run running(bench.world.graph("{" + text + "}"), folder, bench.world.environment(), Bench2::allowed());
        running.start();
        QTRY_VERIFY(!bench.cloud->jobs().isEmpty());
        running.cancel();
        QTRY_VERIFY(running.isFinished());
        const QJsonObject cost = folder.state().value("cost").toObject();
        QVERIFY(cost.value("unknown").toBool());
        QVERIFY(cost.value("at_least").toBool());
    }

    // Gemini's tokens are kept beside the figure, not priced; the figure is a floor (the prompt's tokens are billed on top).
    void geminiTokensAreKeptBesideTheFigure() {
        Bench2 bench;
        const QJsonObject usage{{"prompt_tokens", 12}, {"output_tokens", 1290}, {"total_tokens", 1302}};
        const Finished done = bench.runAsAsked(paid("g", "gemini-3-pro-image", "'width': 4096, 'height': 4096"), {}, QJsonObject{{"usage", usage}});
        const QJsonObject cost = done.cost("node.done", "g");
        QCOMPARE(cost.value("usd").toDouble(), 0.24); // the 4K tier
        QVERIFY(cost.value("at_least").toBool());
        QCOMPARE(cost.value("tokens").toObject(), usage);
        QCOMPARE(done.state.value("cost").toObject().value("tokens").toObject(), usage);
    }

    // A node that bills nothing records no cost at all, and so has no total: this computer's own provider (whatever it says of itself, prices too),
    // and a provider module that runs here and states no price (a free local module is not "cost unknown").
    void aNodeThatBillsNothingRecordsNoCost() {
        struct Row {
            const char *type;
            bool priced; // what its describe says of itself
        };
        for (const Row &row : {Row{"omarchy", true}, Row{"io.example.free", false}}) {
            Bench2 bench(QString::fromLatin1(row.type));
            if (!row.priced)
                bench.cloud->setDescription(imageDescription({"free-model"}));
            const Finished done = bench.runAsAsked(paid("g", row.priced ? kFlux : "free-model", "'width': 1024, 'height': 1024"));
            QVERIFY2(done.outcome.status == RunStatus::Ok, row.type);
            QVERIFY2(!bench.cloud->jobs().isEmpty(), row.type); // the job went out
            QVERIFY2(done.happened("node.done", "g"), row.type);
            QVERIFY2(!done.has("node.done", "g"), row.type);
            QVERIFY2(!done.state.contains("cost"), row.type);
            QVERIFY2(!done.events.last().contains("cost"), row.type);
        }
    }

    // A provider module that runs here and states a price is paid, and one placed off this machine is paid with no price at all (unknown, never
    // free): the rule is placement or a stated price, the same for the estimate before the run.
    void aModuleIsPaidWhenItStatesAPriceOrRunsOffThisMachine() {
        {
            Bench2 bench("io.example.charging"); // here, with the shipped prices
            const Finished done = bench.runAsAsked(paid("g", kFlux, "'width': 1024, 'height': 1024"));
            QCOMPARE(done.cost("node.done", "g").value("usd").toDouble(), 0.025);
            QCOMPARE(done.done().value("usd").toDouble(), 0.025);
            QVERIFY(bench.cost(Bench::node("g", kFlux, "'width': 1024, 'height': 1024")).hasEstimate());
        }
        for (const bool here : {true, false}) {
            Bench2 bench("io.example.mystery"); // no price at all
            bench.cloud->setDescription(imageDescription({"mystery-model"}));
            if (!here)
                bench.world.providers.last().instance.address = QStringLiteral("https://cloud.example.com/v1");
            const Finished done = bench.runAsAsked(paid("g", "mystery-model"));
            QCOMPARE(done.outcome.status, RunStatus::Ok);
            QCOMPARE(done.has("node.done", "g"), !here);
            QCOMPARE(done.state.contains("cost"), !here);
            if (!here) {
                QVERIFY(done.cost("node.done", "g").value("unknown").toBool());
                QVERIFY(done.done().value("unknown").toBool());
            }
            const CostEstimate estimate = bench.cost(Bench::node("g", "mystery-model"));
            QCOMPARE(estimate.hasEstimate(), !here);
            QCOMPARE(estimate.unknown, here ? QStringList{} : QStringList{"g"});
        }
    }

    // A worker that dies with a paid job in flight leaves run.json as it was written last: the job was sent and has not ended, so it is counted as
    // unknown, and what a run closed from outside copies to run.done (RunFolder::finish) says "at least", not a lower figure with no word of it.
    void aJobInFlightIsUnknownInRunJsonUntilItEnds() {
        Bench2 bench;
        const QByteArray nodes = paid("g", kFlux, "'width': 1024, 'height': 1024") + paid("h", kFlux, "'width': 1024, 'height': 1024, 'steps': 2");
        QByteArray text = nodes;
        text.chop(1);
        const RunFolder folder = bench.world.folder();
        Run running(bench.world.graph("{" + text + "}"), folder, bench.world.environment(), Bench2::allowed());
        running.start();
        QString first;
        QTRY_VERIFY((first = bench.cloud->jobs().value(0)) != QString());
        // g goes first and h waits for its turn: let g come back, h goes out and stays in flight.
        bench.cloud->finish(first, {{"result.txt", "x"}}, QJsonObject{{"width", 1024}, {"height", 1024}});
        QTRY_COMPARE(bench.cloud->jobs().size(), 2);
        QJsonObject cost;
        QTRY_VERIFY((cost = folder.state().value("cost").toObject()).value("usd").toDouble() > 0); // g's, which ended
        QCOMPARE(cost.value("usd").toDouble(), 0.025);
        QVERIFY(cost.value("at_least").toBool()); // h's job went out and has not ended: counted unknown, so the total is a floor
        QVERIFY(!cost.value("unknown").toBool());
        QJsonObject open; // the node whose job is in flight is the one that is running
        const QJsonObject states = folder.state().value("nodes").toObject();
        for (const char *id : {"g", "h"})
            if (states.value(id).toObject().value("state").toString() == QLatin1String("running"))
                open = states.value(id).toObject().value("cost").toObject();
        QVERIFY(open.value("unknown").toBool());
        // Closed from outside, as endDeadRuns does: the total is copied as run.json has it.
        folder.finish(RunStatus::Failed, {}, QDateTime::currentDateTimeUtc());
        const QJsonObject copied = folder.events().last().value("cost").toObject();
        QCOMPARE(copied, cost);
        running.cancel();
        QTRY_VERIFY(running.isFinished());
    }

    // A model the price tables do not know is unknown, never free; its run total says "unknown".
    void aModelWithNoPriceIsUnknown() {
        Bench2 bench;
        const Finished done = bench.runAsAsked(paid("g", "my-org/my-model"));
        const QJsonObject cost = done.cost("node.done", "g");
        QVERIFY(cost.value("unknown").toBool());
        QVERIFY(cost.value("at_least").toBool());
        QCOMPARE(done.done(), cost);
    }

    // The words a person reads, and what the window gets for a History row.
    void aRecordIsWordedNeverLowerThanTheBillWithoutSayingSo() {
        const auto record = [](double usd, bool approximate, bool least, bool unknown) {
            return *costFromJson(QJsonObject{{"usd", usd}, {"approximate", approximate}, {"at_least", least}, {"unknown", unknown}});
        };
        QCOMPARE(record(0.0423, false, false, false).line(), QStringLiteral("$0.0423"));
        QCOMPARE(record(0.0423, true, false, false).line(), QStringLiteral("about $0.0423"));
        QCOMPARE(record(0.04239, false, false, false).amount(), QStringLiteral("$0.0424")); // up: never below the bill
        QCOMPARE(record(0.04239, false, true, false).line(), QStringLiteral("at least $0.0423")); // down: never above
        QCOMPARE(record(0, false, true, true).line(), QStringLiteral("unknown"));
        // A job the vendor does not bill beside one nobody can price: nothing priced is above zero, so "cost unknown", never "at least $0".
        CostRecord mixed = CostRecord::free();
        mixed.add(CostRecord::unknownJob());
        QCOMPARE(mixed.line(), QStringLiteral("unknown"));
        QCOMPARE(mixed.kind(), QStringLiteral("unknown"));
        QVERIFY(mixed.toJson().value("unknown").toBool());
        // With a priced job above zero it is a floor.
        mixed.add(*costFromJson(QJsonObject{{"usd", 0.0423}}));
        QCOMPARE(mixed.line(), QStringLiteral("at least $0.0423"));
        QVERIFY(!mixed.toJson().value("unknown").toBool());
        QCOMPARE(record(0.0423, true, true, false).kind(), QStringLiteral("at_least"));
        QVERIFY(!costFromJson(QJsonObject{}));
    }
};

QTEST_GUILESS_MAIN(TestRunCost)
#include "test_run_cost.moc"
