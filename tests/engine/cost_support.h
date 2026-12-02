#pragma once

// The paid services of #403 in a fake world: an instance of a paid type offering every shipped model of the four tables with its price
// (`pricedDescription`), a node type that routes to it (`fugue/paid`), and a checked graph's estimate (`Bench::cost`). Shared by the estimate's
// tests (before a run) and the record's (after it).

#include <QJsonArray>

#include <functional>

#include "engine/cloudflare_provider.h"
#include "engine/cost_estimate.h"
#include "engine/fal_provider.h"
#include "engine/gemini_provider.h"
#include "engine/replicate_provider.h"
#include "scheduler_support.h"

namespace fugue::test {


template <typename Model> inline OfferedModel offered(const Model &model, const QJsonObject &defaults) {
    OfferedModel offer = offeredModel(model.id);
    offer.price = model.price.price;
    offer.defaults = defaults;
    return offer;
}

inline Description pricedDescription() {
    Description description;
    description.engine = QStringLiteral("cloud");
    CapabilityOffer offer;
    offer.capability = QStringLiteral("image.generate");
    for (const FalModel &model : falShippedModels())
        offer.models.append(offered(model, model.defaults));
    for (const ReplicateModel &model : replicateShippedModels())
        offer.models.append(offered(model, model.defaults));
    for (const CloudflareModel &model : cloudflareShippedModels())
        offer.models.append(offered(model, model.defaults));
    for (const GeminiModel &model : geminiShippedModels())
        offer.models.append(offered(model, {}));
    offer.models.append(offeredModel(QStringLiteral("my-org/my-model"))); // one the person added: no price
    OfferedModel broken = offeredModel(QStringLiteral("acme/broken"));
    broken.priceRefused = QStringLiteral("The price of acme/broken is not usable: the amount of term 1: it is not a number.");
    offer.models.append(broken);
    description.capabilities.append(offer);
    return description;
}

inline const char *kCloudflare9b = "@cf/black-forest-labs/flux-2-klein-9b";

class Bench {
public:
    // `type` is the instance's provider type: a service on the internet by default (the world's own are omarchy, this computer's).
    explicit Bench(const QString &type = QStringLiteral("fal")) {
        world.type("fugue/paid",
                   "'capabilities': ['image.generate'], 'inputs': [{'name': 'prompt', 'type': 'text'}, {'name': 'model', 'type': 'fugue/image-model', 'optional': true},"
                   " {'name': 'width', 'type': 'number', 'optional': true, 'integer': true}, {'name': 'height', 'type': 'number', 'optional': true, 'integer': true},"
                   " {'name': 'steps', 'type': 'number', 'optional': true, 'integer': true}, {'name': 'image', 'type': 'image', 'optional': true},"
                   " {'name': 'images', 'type': 'image', 'list': true, 'optional': true}],"
                   "'outputs': [{'name': 'image', 'type': 'image'}, {'name': 'text', 'type': 'text'}]",
                   nullptr);
        world.kernels.add("fugue/paid", std::make_shared<FakeGenerateKernel>());
        const auto none = [](const NodeContext &) -> Result<Values> { return Values{}; };
        world.type("fugue/photo", "'inputs': [], 'outputs': [{'name': 'pic', 'type': 'image'}]", none);
        world.type("fugue/captions", "'deterministic': false, 'inputs': [], 'outputs': [{'name': 'items', 'type': 'text', 'list': true}]", none);
        cloud = world.provider("cloud", {});
        world.providers.last().instance.type = type;
        cloud->setDescription(pricedDescription());
    }

    // A paid node `g` on `model` with `extra` inputs ("'width': 2048, ..."), a sink after it, and what else the graph holds.
    static QByteArray node(const QString &id, const QString &model, const QString &extra = {}) {
        return QStringLiteral("'%1': {'type': 'fugue/paid', 'inputs': {'prompt': 'x', 'model': {'resource': 'fugue/image-model', 'name': '%2'}%3}},"
                              " 's%1': {'type': 'fugue/save', 'inputs': {'value': {'from': '%1.image'}}},")
            .arg(id, model, extra.isEmpty() ? QString() : QStringLiteral(", ") + extra)
            .toUtf8();
    }

    // Checks the graph (`nodes` without its braces), lets `edit` change the check, and estimates.
    CostEstimate cost(QByteArray nodes, const std::function<void(GraphCheck &)> &edit = {}) {
        nodes.chop(1); // the last comma
        graph = world.graph("{" + nodes + "}");
        check = checkGraph(graph, world.environment(), {});
        if (edit)
            edit(check);
        return estimateCost(graph, check, world.registry, check.described);
    }

    World world;
    std::shared_ptr<FakeProvider> cloud;
    CompiledGraph graph;
    GraphCheck check;
};



// A run of a paid node whose jobs the test answers (#403 part 2 and 4): `fugue/paid-run` on the instance `cloud`, whose request carries the
// sizes written on the node and so can echo them back as the values used. Shared by the tests of the record and of the monthly budget.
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

inline QByteArray paid(const QString &id, const QString &model, const QString &extra = {}) {
    return QStringLiteral("'%1': {'type': 'fugue/paid-run', 'inputs': {'prompt': 'x', 'model': {'resource': 'fugue/image-model', 'name': '%2'}%3}},"
                          " 's%1': {'type': 'fugue/save', 'inputs': {'value': {'from': '%1.text'}}},")
        .arg(id, model, extra.isEmpty() ? QString() : QStringLiteral(", ") + extra)
        .toUtf8();
}

// What a job used when it made what was asked: the sizes and steps of its request, which the providers report as they made them.
inline QJsonObject asked(const JobRequest &request) {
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

    // The run may send to the paid service (8.2): the person allowed it. Its month's ledger is the test's own (in the world's folder): a run that
    // used the state folder's would leave a ledger in the test's home, to count in the next run of the test (#403 part 4).
    RunOptions allowed() const {
        RunOptions options;
        options.remoteAllowed.insert(QStringLiteral("cloud"));
        options.spendPath = ledgerFile();
        return options;
    }
    QString ledgerFile() const { return world.dir.filePath("spend.json"); }

    using Answer = std::function<void(FakeProvider &, const QString &job, int index)>;

    // Runs the graph to its end, answering each job as it is sent.
    Finished run(const QByteArray &nodes, const Answer &answer) { return run(nodes, answer, allowed()); }
    Finished run(const QByteArray &nodes, const Answer &answer, const RunOptions &options) {
        QByteArray text = nodes;
        text.chop(1);
        const CompiledGraph graph = world.graph("{" + text + "}");
        const RunFolder folder = world.folder();
        Run running(graph, folder, world.environment(), options);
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

inline constexpr const char *kFlux = "fal-ai/flux/dev";



} // namespace fugue::test
