// Linked jobs (#735 step 3, spec 8.7): a stage node whose inputs come from jobs queued or running on the same paired host is sent to it at
// once, naming those outputs, and the host's own queue runs it when the first ends. Each node keeps its own job, progress, cancel, error and
// cache key; the early request is used only when the request built from the real inputs is the same.
//
// Seams: runGraph() (World, tests/engine/scheduler_support.h) with fake stage kernels, and a real RemoteHelperProvider against a fake helper
// on loopback that runs its jobs in the order they came, reads {"job", "output"} inputs and can hold a job at "running" so a test sees what
// was sent while it ran. Nothing leaves loopback.

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QtTest>

#include <atomic>

#include "engine/remote_data.h"
#include "engine/remote_helper_provider.h"
#include "fake_http.h"
#include "fugue_version.h"
#include "scheduler_support.h"

using namespace fugue;
using namespace fugue::test;

namespace {

const QByteArray kKey = "tailnet-key-0123";

QByteArray compact(const QJsonObject &object) { return QJsonDocument(object).toJson(QJsonDocument::Compact); }
QString shaHex(const QByteArray &bytes) { return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()); }

// A helper that runs the three stages as text (encode "C(<prompt>)", sample "L(<conditioning>)", decode "I(<latent>)") in the order the
// jobs came, as the real one does. An input is read from {"data"}, {"blob"} or the output of an earlier job; a job whose producer failed or
// was cancelled fails with upstream_failed or upstream_cancelled. `held` keeps one job at "running" until released.
struct FakeHelper {
    struct Job {
        QJsonObject body;
        QString state = QStringLiteral("queued");
        QByteArray bytes;
        QString output;
        QString code, message;
    };

    FakeHttpServer server;
    QString host = QStringLiteral("pod-a");
    QString fork = QStringLiteral(FUGUE_ENGINE_FORK);
    QString ggml = QStringLiteral(FUGUE_ENGINE_GGML);
    bool withBuild = true;
    bool jobRefs = true;
    bool pod = false;
    QString gpu;
    QList<Job> jobs;                     // id = index + 1
    QHash<QString, QByteArray> blobs;    // sha256 hex -> bytes
    QStringList log;                     // "submit:<capability>", "result:<job>", "cancel:<job>" in the order they came
    qint64 failSeed = -1;                // a sample of this seed fails (node_failed)
    QSet<int> stalled;                   // these jobs stay queued (the host does not get to them) until they are cancelled
    QString failCapability;              // jobs of this capability fail (node_failed)
    QString oomOnce;                     // the first job of this capability fails with out_of_memory
    bool loseBlobsOnce = false;          // the first sample that reads a blob finds the store empty (blob_missing)
    bool refuseLinked = false;           // a submit that names another job is refused (400)
    int held = 0;                        // the job kept at "running" (0: none)
    int heldPolls = 0;
    int maxHeldPolls = 300;              // a job held this long is let go: a test that would wait for ever fails instead
    int atSubmit = 0;                    // when this many jobs have been submitted, onSubmits runs once
    std::function<void()> onSubmits;

    FakeHelper() {
        server.listen();
        keyed("describe", [this](const QJsonObject &) {
            QJsonObject described{{"protocol", 1}, {"engine", "sdcpp"}, {"host", host}, {"shares_filesystem", false},
                                  {"capabilities", QJsonArray{"text.encode", "latent.sample", "latent.decode"}},
                                  {"operations", jobRefs ? QJsonArray{"models", "upload", "blob", "job_refs"} : QJsonArray{"models", "upload", "blob"}}};
            if (withBuild)
                described.insert("build", QJsonObject{{"helper", "0.1.0"}, {"fork", fork}, {"ggml", ggml}, {"cutlass", QJsonValue::Null}, {"backend", "cuda"}});
            if (pod)
                described.insert("pod", true);
            if (!gpu.isEmpty())
                described.insert("gpu", gpu);
            return compact(described);
        });
        keyed("submit", [this](const QJsonObject &body) -> QByteArray {
            const QJsonObject inputs = body.value("inputs").toObject();
            for (auto it = inputs.begin(); it != inputs.end(); ++it) {
                if (refuseLinked && it.value().toObject().contains("job"))
                    return "!input_invalid";
                const int producer = it.value().toObject().value("job").toString().toInt();
                if (it.value().toObject().contains("job") && (producer < 1 || producer > jobs.size()))
                    return "!job_missing";
            }
            Job job;
            job.body = body;
            jobs.append(job);
            log.append(QStringLiteral("submit:") + body.value("capability").toString());
            if (atSubmit > 0 && jobs.size() == atSubmit && onSubmits) {
                atSubmit = 0;
                onSubmits();
            }
            return compact({{"job", QString::number(jobs.size())}});
        });
        keyed("status", [this](const QJsonObject &body) -> QByteArray {
            pump();
            const int id = body.value("job").toString().toInt();
            if (id < 1 || id > jobs.size())
                return "!input_invalid";
            if (id == held && ++heldPolls > maxHeldPolls)
                held = 0;
            const Job &job = jobs.at(id - 1);
            QJsonObject status{{"state", job.state}, {"progress", job.state == QLatin1String("done") ? 1.0 : 0.0}};
            if (job.state == QLatin1String("error"))
                status.insert("error", QJsonObject{{"code", job.code}, {"message", job.message}});
            return compact(status);
        });
        keyed("cancel", [this](const QJsonObject &body) -> QByteArray {
            const int id = body.value("job").toString().toInt();
            log.append(QStringLiteral("cancel:%1").arg(id));
            if (id >= 1 && id <= jobs.size() && (jobs.at(id - 1).state == QLatin1String("queued") || jobs.at(id - 1).state == QLatin1String("running")))
                jobs[id - 1].state = QStringLiteral("cancelled");
            return compact({{"state", id >= 1 && id <= jobs.size() ? jobs.at(id - 1).state : QString()}});
        });
        keyed("result", [this](const QJsonObject &body) -> QByteArray {
            const int id = body.value("job").toString().toInt();
            log.append(QStringLiteral("result:%1").arg(id));
            const Job &job = jobs.at(id - 1);
            QJsonObject file{{"file", 0}, {"format", job.output}, {"size", job.bytes.size()}};
            if (job.body.value("keep_outputs").toBool() && job.output != QLatin1String("result")) {
                blobs.insert(shaHex(job.bytes), job.bytes);
                file.insert("blob", shaHex(job.bytes));
            }
            return compact({{"outputs", QJsonObject{{job.output, file}}}, {"used", QJsonObject()}});
        });
        keyed("blob_keep", [this](const QJsonObject &body) {
            QJsonArray have, missing;
            for (const QJsonValue &blob : body.value("blobs").toArray())
                (blobs.contains(blob.toString()) ? have : missing).append(blob);
            return compact({{"have", have}, {"missing", missing}});
        });
        for (int job = 1; job <= 24; ++job) // the handlers are made before any request: none is added while one runs
            server.on("GET", "/fugue/v1/result/" + QByteArray::number(job) + "/0", [this, job](const HttpRequest &request) {
                if (request.headers.value("authorization") != "Bearer " + kKey || job > jobs.size())
                    return HttpResponse{401, "{}"};
                return HttpResponse{200, jobs.at(job - 1).bytes, "application/octet-stream"};
            });
    }

    void keyed(const QByteArray &op, std::function<QByteArray(const QJsonObject &)> handler) {
        server.on("POST", "/fugue/v1/" + op, [handler](const HttpRequest &request) {
            if (request.headers.value("authorization") != "Bearer " + kKey)
                return HttpResponse{401, R"({"error":{"code":"unauthorized","message":"no"}})"};
            const QByteArray body = handler(QJsonDocument::fromJson(request.body).object());
            if (body.startsWith('!'))
                return HttpResponse{400, compact({{"error", QJsonObject{{"code", QString::fromLatin1(body.mid(1))}, {"message", "No."}}}})};
            return HttpResponse{200, body};
        });
    }

    // Runs the queued jobs in order, up to the held one.
    void pump() {
        for (int id = 1; id <= jobs.size(); ++id) {
            Job &job = jobs[id - 1];
            if (job.state != QLatin1String("queued") && job.state != QLatin1String("running"))
                continue;
            if (id == held) {
                job.state = QStringLiteral("running");
                return;
            }
            if (stalled.contains(id))
                continue;
            run(job);
        }
    }

    std::optional<QByteArray> input(Job &job, const QString &name) {
        const QJsonObject in = job.body.value("inputs").toObject().value(name).toObject();
        if (in.contains("job")) {
            const Job &producer = jobs.at(in.value("job").toString().toInt() - 1);
            if (producer.state == QLatin1String("cancelled") || producer.state == QLatin1String("error")) {
                job.state = QStringLiteral("error");
                job.code = producer.state == QLatin1String("cancelled") ? QStringLiteral("upstream_cancelled") : QStringLiteral("upstream_failed");
                job.message = QStringLiteral("the job it reads did not finish");
                return std::nullopt;
            }
            return producer.bytes;
        }
        if (in.contains("blob")) {
            if (!blobs.contains(in.value("blob").toString())) {
                job.state = QStringLiteral("error");
                job.code = QStringLiteral("blob_missing");
                job.message = QStringLiteral("No such blob.");
                return std::nullopt;
            }
            return blobs.value(in.value("blob").toString());
        }
        return QByteArray::fromBase64(in.value("data").toString().toLatin1());
    }

    void run(Job &job) {
        const QString capability = job.body.value("capability").toString();
        if (!oomOnce.isEmpty() && capability == oomOnce) {
            oomOnce.clear();
            job.state = QStringLiteral("error");
            job.code = QStringLiteral("out_of_memory");
            job.message = QStringLiteral("no room");
            return;
        }
        if (loseBlobsOnce && capability == QLatin1String("latent.sample") && job.body.value("inputs").toObject().value("conditioning").toObject().contains("blob")) {
            loseBlobsOnce = false;
            blobs.clear();
        }
        if (failSeed >= 0 && capability == QLatin1String("latent.sample") && job.body.value("params").toObject().value("seed").toInteger() == failSeed) {
            job.state = QStringLiteral("error");
            job.code = QStringLiteral("node_failed");
            job.message = QStringLiteral("boom");
            return;
        }
        if (capability == failCapability) {
            job.state = QStringLiteral("error");
            job.code = QStringLiteral("node_failed");
            job.message = QStringLiteral("boom");
            return;
        }
        if (capability == QLatin1String("text.encode")) {
            job.output = QStringLiteral("conditioning");
            job.bytes = "C(" + job.body.value("params").toObject().value("prompt").toString().toUtf8() + ")";
        } else {
            const std::optional<QByteArray> read = input(job, capability == QLatin1String("latent.sample") ? QStringLiteral("conditioning") : QStringLiteral("latent"));
            if (!read)
                return;
            job.output = capability == QLatin1String("latent.sample") ? QStringLiteral("latent") : QStringLiteral("result");
            // A sample's seed tells its latents apart when it is above 0 (the default's bytes stay what they were).
            const qint64 seed = job.body.value("params").toObject().value("seed").toInteger();
            const QByteArray tag = job.output == QLatin1String("latent") && seed > 0 ? QByteArray::number(seed) : QByteArray();
            job.bytes = (job.output == QLatin1String("latent") ? "L" + tag + "(" : QByteArray("I(")) + *read + ")";
        }
        job.state = QStringLiteral("done");
    }

    // GET blob/<sha> for the blobs it has now.
    void serveBlobs() {
        for (auto it = blobs.cbegin(); it != blobs.cend(); ++it)
            server.on("GET", "/fugue/v1/blob/" + it.key().toLatin1(), [this, sha = it.key()](const HttpRequest &) {
                return blobs.contains(sha) ? HttpResponse{200, blobs.value(sha), "application/octet-stream"} : HttpResponse{404, "{}"};
            });
    }
    QStringList capabilities() const {
        QStringList out;
        for (const Job &each : jobs)
            out.append(each.body.value("capability").toString());
        return out;
    }
    int gets(const QByteArray &prefix) const {
        int count = 0;
        for (const HttpRequest &request : server.requests())
            count += request.method == "GET" && request.path.startsWith(prefix);
        return count;
    }
    QJsonObject inputOf(int job, const QString &name) const { return jobs.at(job - 1).body.value("inputs").toObject().value(name).toObject(); }
};

// A stage kernel: `capability`, reading `input` (a data handle, sent as jobFileOf) or the prompt, giving `output`. `tag` puts the input's hash
// into the request, which a file has and an output not yet made has not: the early request then differs from the real one.
class StageKernel : public ProviderKernel {
public:
    StageKernel(QString capability, QString input, QString output, bool tag = false)
        : m_capability(std::move(capability)), m_input(std::move(input)), m_output(std::move(output)), m_tag(tag) {}
    Requirement requirement(const NodeType &, const Values &) const override {
        Requirement requirement;
        requirement.capability = m_capability;
        return requirement;
    }
    Result<JobRequest> request(const NodeContext &context, const Selection &) override {
        JobRequest request;
        request.capability = m_capability;
        if (m_input == QLatin1String("prompt")) {
            request.params = QJsonObject{{"prompt", context.input("prompt").text()}};
        } else {
            request.inputs.insert(m_input, jobFileOf(context.input(m_input)));
            if (const Value seed = context.input("seed"); !seed.isEmpty())
                request.params.insert("seed", seed.json().toInteger());
            if (const QString ctx = context.input("ctx").text(); !ctx.isEmpty())
                request.params.insert("context", ctx); // the model context of the stage (8.10)
            if (m_tag)
                request.params.insert("tag", context.input(m_input).json().toObject().value("hash").toString());
        }
        return request;
    }
    bool keepsOnHost() const override { return m_output != QLatin1String("text"); }
    bool linkable() const override { return true; }

    Result<Values> outputs(const NodeContext &, const Selection &, const JobResult &result) override {
        if (m_output == QLatin1String("text")) {
            QFile file(result.outputs.value("result").toObject().value("path").toString());
            if (!file.open(QIODevice::ReadOnly))
                return makeError(QStringLiteral("node_bad_output"), QStringLiteral("No result file."));
            return Values{{"text", QString::fromUtf8(file.readAll())}};
        }
        const Result<QJsonObject> handle = dataFromResult(result, m_output, QStringLiteral("fugue/latent"));
        if (!handle)
            return handle.errors();
        return Values{{m_output, Value(handle.value())}};
    }

private:
    QString m_capability, m_input, m_output;
    bool m_tag;
};

} // namespace

class TestLinkedJobs : public QObject {
    Q_OBJECT

    std::unique_ptr<World> m_world;
    std::unique_ptr<FakeHelper> m_host;

    void setUpWorld(bool tagSample = false) {
        m_world = std::make_unique<World>();
        m_host = std::make_unique<FakeHelper>();
        World &world = *m_world;
        world.type("fugue/t-encode", "'inputs': [{'name': 'prompt', 'type': 'text'}, {'name': 'note', 'type': 'text', 'default': ''}], 'outputs': [{'name': 'conditioning', 'type': 'fugue/latent'}]", nullptr);
        world.type("fugue/t-sample", "'inputs': [{'name': 'conditioning', 'type': 'fugue/latent'}, {'name': 'note', 'type': 'text', 'default': ''}, {'name': 'ctx', 'type': 'text', 'default': ''}, {'name': 'seed', 'type': 'number', 'integer': true, 'widget': 'seed', 'min': 0, 'max': 9999, 'default': 0},"
                               "{'name': 'count', 'type': 'number', 'integer': true, 'min': 1, 'max': 16, 'default': 1, 'count_of': 'seed'}],"
                               "'outputs': [{'name': 'latent', 'type': 'fugue/latent'}]", nullptr);
        world.type("fugue/t-decode", "'inputs': [{'name': 'latent', 'type': 'fugue/latent'}, {'name': 'note', 'type': 'text', 'default': ''}, {'name': 'ctx', 'type': 'text', 'default': ''}],"
                               "'outputs': [{'name': 'text', 'type': 'text'}]", nullptr);
        world.kernels.add("fugue/t-encode", std::make_shared<StageKernel>("text.encode", "prompt", "conditioning"));
        world.kernels.add("fugue/t-sample", std::make_shared<StageKernel>("latent.sample", "conditioning", "latent", tagSample));
        world.kernels.add("fugue/t-decode", std::make_shared<StageKernel>("latent.decode", "latent", "text"));
        // A node of this machine in the middle of a chain: it passes the conditioning on.
        world.type("fugue/t-pass", "'inputs': [{'name': 'conditioning', 'type': 'fugue/latent'}], 'outputs': [{'name': 'conditioning', 'type': 'fugue/latent'}]",
                   [](const NodeContext &context) -> Result<Values> { return Values{{"conditioning", context.input("conditioning")}}; });
        // A node of this machine that takes a while (so what is behind it links after the stages before it have been sent for real).
        world.type("fugue/t-late", "'inputs': [{'name': 'conditioning', 'type': 'fugue/latent'}], 'outputs': [{'name': 'text', 'type': 'text'}]",
                   [](const NodeContext &) -> Result<Values> {
                       QThread::msleep(250);
                       return Values{{"text", Value("late")}};
                   });
        ProviderInstance instance;
        instance.name = QStringLiteral("gx10");
        instance.type = QStringLiteral("fugue-helper");
        instance.address = QString::fromLatin1(m_host->server.origin());
        instance.key = QString::fromLatin1(kKey);
        world.providers.append(ProviderEntry{instance, std::make_shared<RemoteHelperProvider>(instance, 10)}); // polled every 10 ms
    }

    // One encode -> sample -> decode chain on the host, its names prefixed; the decode's text goes to a sink here.
    static QJsonObject chain(const QString &prefix = {}, const QString &prompt = QStringLiteral("a fox"), const QString &note = {}) {
        const QString encode = prefix + "encode", sample = prefix + "sample", decode = prefix + "decode";
        return QJsonObject{
            {encode, QJsonObject{{"type", "fugue/t-encode"}, {"provider", "gx10"}, {"inputs", QJsonObject{{"prompt", prompt}, {"note", note}}}}},
            {sample, QJsonObject{{"type", "fugue/t-sample"}, {"provider", "gx10"}, {"inputs", QJsonObject{{"conditioning", QJsonObject{{"from", encode + ".conditioning"}}}}}}},
            {decode, QJsonObject{{"type", "fugue/t-decode"}, {"provider", "gx10"}, {"inputs", QJsonObject{{"latent", QJsonObject{{"from", sample + ".latent"}}}}}}},
            {prefix + "save", QJsonObject{{"type", "fugue/save"}, {"inputs", QJsonObject{{"value", QJsonObject{{"from", decode + ".text"}}}}}}}};
    }
    static QJsonObject merged(QJsonObject a, const QJsonObject &b) {
        for (auto it = b.begin(); it != b.end(); ++it)
            a.insert(it.key(), it.value());
        return a;
    }

    QString textOf(const Ran &ran, const QString &node) const { return ran.outcome.outputs.value(node).value("text").text(); }
    static bool warned(const Ran &ran, const QString &code) {
        for (const Error &error : ran.outcome.errors)
            if (error.code == code)
                return true;
        return false;
    }
    static int count(const QStringList &lines, const QString &line) { return int(lines.count(line)); }

private slots:
    void init() { setUpWorld(); }

    // The owner's case (Text Encode, Sampler and VAE Decode on the pod): all three go to the host while the first still runs, so no round
    // trip of ours sits between them, and no stage file crosses.
    void aChainIsSentBackToBackAndNoStageFileCrosses() {
        m_host->held = 1; // the encode runs until the three are on the host
        m_host->atSubmit = 3;
        m_host->onSubmits = [this] { m_host->held = 0; };
        const Ran ran = m_world->run(m_world->graph(chain()));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(textOf(ran, "decode"), QStringLiteral("I(L(C(a fox)))"));
        QCOMPARE(m_host->capabilities(), (QStringList{"text.encode", "latent.sample", "latent.decode"}));
        QCOMPARE(m_host->log.mid(0, 3), (QStringList{"submit:text.encode", "submit:latent.sample", "submit:latent.decode"})); // no result fetched in between
        QCOMPARE(m_host->inputOf(2, "conditioning"), (QJsonObject{{"job", "1"}, {"output", "conditioning"}}));
        QCOMPARE(m_host->inputOf(3, "latent"), (QJsonObject{{"job", "2"}, {"output", "latent"}}));
        for (const QString &name : {QStringLiteral("data"), QStringLiteral("blob"), QStringLiteral("path")}) { // not a byte of a stage file went with them
            QVERIFY(!m_host->jobs.at(1).body.value("inputs").toObject().value("conditioning").toObject().contains(name));
            QVERIFY(!m_host->jobs.at(2).body.value("inputs").toObject().value("latent").toObject().contains(name));
        }
        QVERIFY(m_host->jobs.at(0).body.value("keep_outputs").toBool() && m_host->jobs.at(1).body.value("keep_outputs").toBool());
        QCOMPARE(m_host->gets("/fugue/v1/result/"), 1); // only the decode's text came here
        QCOMPARE(m_host->gets("/fugue/v1/blob/"), 0);
        // Each node still has its own events, in order: queued, running, done.
        const QStringList lines = trace(ran.events);
        for (const QString &node : {QStringLiteral("encode"), QStringLiteral("sample"), QStringLiteral("decode")}) {
            QVERIFY2(lines.contains("node.running " + node), qPrintable(lines.join('\n')));
            QVERIFY2(lines.contains("node.done " + node), qPrintable(lines.join('\n')));
        }
        QVERIFY(lines.indexOf("node.done encode") < lines.indexOf("node.done sample") && lines.indexOf("node.done sample") < lines.indexOf("node.done decode"));
        QVERIFY(!warned(ran, "linked_jobs_off"));
    }


    static QJsonObject countedChain(int count, int seed = 1, const QString &sampleContext = {}, const QString &decodeContext = {}) {
        QJsonObject graph = chain();
        QJsonObject sample = graph.value("sample").toObject();
        QJsonObject inputs = sample.value("inputs").toObject();
        inputs.insert("count", count);
        inputs.insert("seed", seed); // the items are latents of seeds seed, seed + 1, ..., which the helper tells apart
        inputs.insert("ctx", sampleContext);
        sample.insert("inputs", inputs);
        graph.insert("sample", sample);
        QJsonObject decode = graph.value("decode").toObject();
        QJsonObject decodeInputs = decode.value("inputs").toObject();
        decodeInputs.insert("ctx", decodeContext);
        decode.insert("inputs", decodeInputs);
        graph.insert("decode", decode);
        return graph;
    }
    QStringList capabilitiesFrom(int first) const {
        QStringList out;
        for (int i = first; i < m_host->jobs.size(); ++i)
            out << m_host->jobs.at(i).body.value("capability").toString();
        return out;
    }
    QList<qint64> seedsFrom(int first) const {
        QList<qint64> out;
        for (int i = first; i < m_host->jobs.size(); ++i)
            if (m_host->jobs.at(i).body.value("capability").toString() == QLatin1String("latent.sample"))
                out << m_host->jobs.at(i).body.value("params").toObject().value("seed").toInteger();
        return out;
    }
    static QStringList texts(const Ran &ran, const QString &node) {
        QStringList out;
        for (const Value &item : ran.outcome.outputs.value(node).value("text").items())
            out << item.text();
        return out;
    }

    // Batches (2.7, slice 7): a Count-2 Sampler and the Decode behind it go to the host while the encode runs, item k of the decode reading
    // item k of the sampler, and the sampler's two items reading the one encode. All five jobs queue at once; no latent comes back between.
    void aMappedChainIsLinkedItemByItem() {
        m_host->held = 1;
        m_host->atSubmit = 5;
        m_host->onSubmits = [this] { m_host->held = 0; };
        const Ran ran = m_world->run(m_world->graph(countedChain(2)));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(texts(ran, "decode"), (QStringList{"I(L1(C(a fox)))", "I(L2(C(a fox)))"})); // each decode read its own item
        QVERIFY2(m_host->capabilities() == (QStringList{"text.encode", "latent.sample", "latent.sample", "latent.decode", "latent.decode"}), qPrintable(m_host->log.join(' ')));
        QCOMPARE(m_host->log.mid(0, 5).filter("submit:").size(), 5); // none of them waited for a result
        QCOMPARE(m_host->inputOf(2, "conditioning"), (QJsonObject{{"job", "1"}, {"output", "conditioning"}}));
        QCOMPARE(m_host->inputOf(3, "conditioning"), (QJsonObject{{"job", "1"}, {"output", "conditioning"}}));
        QCOMPARE(m_host->inputOf(4, "latent"), (QJsonObject{{"job", "2"}, {"output", "latent"}}));
        QCOMPARE(m_host->inputOf(5, "latent"), (QJsonObject{{"job", "3"}, {"output", "latent"}}));
        QCOMPARE(m_host->gets("/fugue/v1/result/"), 2); // only the decodes' texts came here
        QCOMPARE(m_host->gets("/fugue/v1/blob/"), 0);
        const QStringList lines = trace(ran.events);
        QVERIFY2(lines.contains("node.done decode"), qPrintable(lines.join('\n')));
        QVERIFY(!warned(ran, "linked_jobs_off"));
    }

    // Cancel while the early item jobs wait on the host behind the encode: every one of them is cancelled there.
    void cancellingWhileTheEarlyItemJobsAreStillGoingCancelsThem() {
        m_host->held = 1; // the encode runs, so the early jobs wait behind it
        m_host->atSubmit = 3; // the encode and two of the three samples are on the host
        std::atomic<bool> cancel{false};
        m_host->onSubmits = [&cancel] { cancel.store(true); };
        const RunFolder folder = m_world->folder();
        const RunOutcome outcome = runGraph(m_world->graph(countedChain(3)), folder, m_world->environment(), {}, &cancel);
        QCOMPARE(outcome.status, RunStatus::Cancelled);
        QVERIFY(m_host->jobs.size() >= 3); // those sent before the cancel was seen; each of them was still queued behind the held encode
        const auto allCancelled = [this] {
            return std::all_of(m_host->jobs.cbegin(), m_host->jobs.cend(), [](const FakeHelper::Job &job) { return job.state == QLatin1String("cancelled"); });
        };
        QTRY_VERIFY_WITH_TIMEOUT(allCancelled(), 3000);
        // Exactly the jobs that were sent were cancelled, each once, and the encode first in the order they came.
        QSet<int> cancelled;
        int cancels = 0;
        for (const QString &line : std::as_const(m_host->log))
            if (line.startsWith("cancel:")) {
                cancelled.insert(line.mid(7).toInt());
                ++cancels;
            }
        QSet<int> sent;
        for (int id = 1; id <= m_host->jobs.size(); ++id)
            sent.insert(id);
        QCOMPARE(cancelled, sent);
        QCOMPARE(cancels, int(m_host->jobs.size()));
    }

    // A failed item stops the node there: the items before it stay cached (the next run makes only what is left), and the jobs of the items
    // after it that were queued are cancelled.
    void aFailedItemKeepsTheItemsBeforeItInTheCache() {
        m_host->failSeed = 2;
        m_host->stalled = {4, 5, 6, 7}; // the third sample and the decodes stay queued on the host, behind the failed item
        m_host->held = 1;
        m_host->atSubmit = 7; // the encode, the three samples and the three decodes are all on the host
        m_host->onSubmits = [this] { m_host->held = 0; };
        const Ran first = m_world->run(m_world->graph(countedChain(3)));
        QCOMPARE(first.outcome.status, RunStatus::Failed);
        const QStringList lines = trace(first.events);
        QVERIFY2(lines.contains("node.error sample node_failed"), qPrintable(lines.join('\n')));
        QVERIFY2(lines.contains("node.skipped decode upstream_failed"), qPrintable(lines.join('\n')));
        QCOMPARE(first.outcome.errors.first().item, 1);
        QVERIFY(first.outcome.errors.first().message.startsWith("Item 2 of 3:"));
        // The third sample and the decodes were still queued behind the failed one: they are cancelled, not left to run.
        const auto behindCancelled = [this] {
            for (int id = 4; id <= 7; ++id)
                if (m_host->jobs.at(id - 1).state != QLatin1String("cancelled"))
                    return false;
            return true;
        };
        QTRY_VERIFY_WITH_TIMEOUT(behindCancelled(), 3000);
        // The decode node does not run when its list's producer failed (it reads the whole list), so no decode item of it is made or cached;
        // the first sample item, which ended before the failure, is cached.
        QVERIFY(!lines.contains("node.item decode"));
        QVERIFY(lines.contains("node.item sample"));
        const int before = int(m_host->jobs.size());
        m_host->failSeed = -1;
        const Ran second = m_world->run(m_world->graph(countedChain(3)));
        QCOMPARE(second.outcome.status, RunStatus::Ok);
        QCOMPARE(texts(second, "decode"), (QStringList{"I(L1(C(a fox)))", "I(L2(C(a fox)))", "I(L3(C(a fox)))"}));
        QStringList made;
        for (int i = before; i < m_host->jobs.size(); ++i)
            made << m_host->jobs.at(i).body.value("capability").toString();
        QCOMPARE(made.filter("latent.sample").size(), 2); // seeds 2 and 3: seed 1 was kept
    }

    // Raising Count runs the new item alone, and its decode alone is sent early; the items already made are served from the cache.
    void aRaisedCountSendsOnlyTheNewItem() {
        const Ran first = m_world->run(m_world->graph(countedChain(2)));
        QCOMPARE(first.outcome.status, RunStatus::Ok);
        const int before = int(m_host->jobs.size());
        const Ran second = m_world->run(m_world->graph(countedChain(3)));
        QCOMPARE(second.outcome.status, RunStatus::Ok);
        QCOMPARE(texts(second, "decode"), (QStringList{"I(L1(C(a fox)))", "I(L2(C(a fox)))", "I(L3(C(a fox)))"}));
        QStringList made;
        for (int i = before; i < m_host->jobs.size(); ++i)
            made << m_host->jobs.at(i).body.value("capability").toString();
        QCOMPARE(made, (QStringList{"latent.sample", "latent.decode"}));
    }

    // The headline case: the sampler runs item by item (its encode is cached), and the decode behind it is sent as each sample item's job
    // is: the host's queue holds sample 0, decode 0, sample 1, decode 1.
    void aReaderIsSentAsEachItemOfARunningProducerIsSent() {
        QCOMPARE(m_world->run(m_world->graph(countedChain(1))).outcome.status, RunStatus::Ok); // the encode is cached
        const int before = int(m_host->jobs.size());
        m_host->held = before + 1; // the first sample runs until its decode is on the host
        m_host->atSubmit = before + 2;
        m_host->onSubmits = [this] { m_host->held = 0; };
        const Ran ran = m_world->run(m_world->graph(countedChain(3, 10)));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(texts(ran, "decode"), (QStringList{"I(L10(C(a fox)))", "I(L11(C(a fox)))", "I(L12(C(a fox)))"}));
        const QStringList made = capabilitiesFrom(before);
        QCOMPARE(made.mid(0, 3), (QStringList{"latent.sample", "latent.decode", "latent.sample"})); // sample 0, decode 0, sample 1
        QCOMPARE(made.filter("latent.sample").size(), 3);
        QCOMPARE(made.filter("latent.decode").size(), 3);
        QCOMPARE(m_host->inputOf(before + 2, "latent"), (QJsonObject{{"job", QString::number(before + 1)}, {"output", "latent"}})); // decode 0 reads sample 0
        QCOMPARE(m_host->gets("/fugue/v1/blob/"), 0);
    }

    // A reader whose model context is not its producer's is not interleaved with it (the helper would swap contexts about twice per item):
    // it runs per stage, after every item of the producer.
    void aReaderWithAnotherContextRunsAfterTheProducersItems() {
        QCOMPARE(m_world->run(m_world->graph(countedChain(1, 1, "a", "b"))).outcome.status, RunStatus::Ok);
        const int before = int(m_host->jobs.size());
        const Ran ran = m_world->run(m_world->graph(countedChain(3, 10, "a", "b")));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(texts(ran, "decode"), (QStringList{"I(L10(C(a fox)))", "I(L11(C(a fox)))", "I(L12(C(a fox)))"}));
        QCOMPARE(capabilitiesFrom(before), (QStringList{"latent.sample", "latent.sample", "latent.sample", "latent.decode", "latent.decode", "latent.decode"}));
        for (int id = before + 1; id <= m_host->jobs.size(); ++id)
            QVERIFY(!m_host->inputOf(id, "latent").contains("job") && !m_host->inputOf(id, "conditioning").contains("job"));
    }

    // The same context links item by item (the headline test above); a producer's item that runs out of memory is made again alone, the
    // reader sent early to it is dropped and runs per stage, and no job is sent twice for the same item.
    void anOutOfMemoryItemIsMadeAgainAndItsReaderRunsPerStage() {
        m_world->models.put(QStringLiteral("another resident model")); // something to drop, so the retry is made
        QCOMPARE(m_world->run(m_world->graph(countedChain(1))).outcome.status, RunStatus::Ok);
        const int before = int(m_host->jobs.size());
        m_host->held = before + 1;
        m_host->atSubmit = before + 2; // sample 0 and its decode are on the host
        m_host->onSubmits = [this] {
            m_host->oomOnce = QStringLiteral("latent.sample");
            m_host->held = 0;
        };
        const Ran ran = m_world->run(m_world->graph(countedChain(2, 10)));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(texts(ran, "decode"), (QStringList{"I(L10(C(a fox)))", "I(L11(C(a fox)))"}));
        QCOMPARE(seedsFrom(before), (QList<qint64>{10, 10, 11})); // item 0 twice (its first try ran out of memory), item 1 once
        // The early decode of item 0, then a decode of each item per stage.
        QCOMPARE(capabilitiesFrom(before).filter("latent.decode").size(), 3);
    }

    // The same bytes and the same cache keys as stage by stage: a helper that takes no job refs is the other mode.
    void theResultsAndKeysAreThoseOfAStagePerStageRun() {
        m_host->held = 1;
        m_host->atSubmit = 3;
        m_host->onSubmits = [this] { m_host->held = 0; };
        const Ran linked = m_world->run(m_world->graph(chain()));
        QCOMPARE(linked.outcome.status, RunStatus::Ok);
        QVERIFY(m_host->jobs.at(1).body.value("inputs").toObject().value("conditioning").toObject().contains("job"));
        setUpWorld();
        m_host->jobRefs = false;
        const Ran perStage = m_world->run(m_world->graph(chain()));
        QCOMPARE(perStage.outcome.status, RunStatus::Ok);
        QVERIFY(!m_host->jobs.at(1).body.value("inputs").toObject().value("conditioning").toObject().contains("job"));
        QCOMPARE(textOf(perStage, "decode"), textOf(linked, "decode"));
        QCOMPARE(perStage.outcome.keys, linked.outcome.keys);
        for (const QString &node : {QStringLiteral("encode"), QStringLiteral("sample")})
            QCOMPARE(perStage.outcome.outputs.value(node).value(node == "encode" ? "conditioning" : "latent").json().toObject().value("hash"),
                     linked.outcome.outputs.value(node).value(node == "encode" ? "conditioning" : "latent").json().toObject().value("hash"));
    }

    // A producer that fails ends the nodes that read it (per node, as before); nothing of theirs runs on the host.
    void aProducerThatFailsEndsItsConsumers() {
        m_host->failCapability = QStringLiteral("text.encode");
        const Ran ran = m_world->run(m_world->graph(chain()));
        QCOMPARE(ran.outcome.status, RunStatus::Failed);
        const QStringList lines = trace(ran.events);
        QVERIFY2(lines.contains("node.error encode node_failed"), qPrintable(lines.join('\n')));
        QVERIFY2(lines.contains("node.skipped sample upstream_failed"), qPrintable(lines.join('\n')));
        QVERIFY2(lines.contains("node.skipped decode upstream_failed"), qPrintable(lines.join('\n')));
        for (const FakeHelper::Job &job : m_host->jobs)
            if (job.body.value("capability").toString() != QLatin1String("text.encode"))
                QVERIFY2(job.state == QLatin1String("error") || job.state == QLatin1String("cancelled") || job.state == QLatin1String("queued"), qPrintable(job.state));
        // The consumers are not blamed with errors of their own: the failure is the encode's.
        int errors = 0;
        for (const Error &error : ran.outcome.errors)
            errors += error.severity == Error::Severity::Error;
        QCOMPARE(errors, 1);
    }

    // Cancelling the run cancels the linked jobs on the host too, and the run ends cancelled.
    void aCancelledRunCancelsTheLinkedJobs() {
        m_host->held = 1;
        m_host->atSubmit = 3;
        std::atomic<bool> cancel{false};
        m_host->onSubmits = [&cancel] { cancel.store(true); };
        const RunFolder folder = m_world->folder();
        const RunOutcome outcome = runGraph(m_world->graph(chain()), folder, m_world->environment(), {}, &cancel);
        QCOMPARE(outcome.status, RunStatus::Cancelled);
        QCOMPARE(m_host->jobs.size(), 3);
        const auto allCancelled = [this] { // the host hears of each job's cancel soon after the run has ended
            return std::all_of(m_host->jobs.cbegin(), m_host->jobs.cend(), [](const FakeHelper::Job &job) { return job.state == QLatin1String("cancelled"); });
        };
        QTRY_VERIFY_WITH_TIMEOUT(allCancelled(), 3000);
    }

    // The early request is not the one the real inputs make (here: the sampler's request carries the hash of the conditioning file, which
    // an output not yet made has not): the linked jobs are cancelled and every stage runs per stage, to the same result.
    void anEarlyRequestThatDoesNotMatchFallsBackToStagePerStage() {
        setUpWorld(true);
        m_host->held = 1;
        m_host->atSubmit = 3;
        m_host->onSubmits = [this] { // the encode ends; the early sampler then waits on the host, where the real one finds it still to cancel
            m_host->held = 2;
            m_host->heldPolls = 0;
        };
        const Ran ran = m_world->run(m_world->graph(chain()));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(textOf(ran, "decode"), QStringLiteral("I(L(C(a fox)))"));
        QCOMPARE(m_host->capabilities(), (QStringList{"text.encode", "latent.sample", "latent.decode", "latent.sample", "latent.decode"}));
        QVERIFY(m_host->inputOf(2, "conditioning").contains("job"));
        QVERIFY(!m_host->inputOf(4, "conditioning").contains("job") && m_host->inputOf(4, "conditioning").contains("blob")); // by reference, as per stage
        QVERIFY(m_host->inputOf(5, "latent").contains("blob"));
        // The early sampler was cancelled, and the decode that read it ended with it (upstream_cancelled) or was cancelled too.
        QVERIFY2(m_host->log.contains("cancel:2"), qPrintable(m_host->log.join(' ')));
        QVERIFY2(m_host->jobs.at(2).state == QLatin1String("cancelled") || m_host->jobs.at(2).code == QLatin1String("upstream_cancelled"), qPrintable(m_host->jobs.at(2).state));
    }

    // Another engine build, a helper that reports none, and one that does not take job refs: every stage runs per stage, with one warning.
    void aVersionMismatchDisablesLinking_data() {
        QTest::addColumn<QString>("fork");
        QTest::addColumn<bool>("withBuild");
        QTest::addColumn<bool>("jobRefs");
        QTest::addColumn<QString>("said");
        QTest::newRow("another fork") << QString(40, QLatin1Char('a')) << true << true << QStringLiteral("engine build aaaaaaa");
        QTest::newRow("an old helper") << QString() << false << false << QStringLiteral("older than this Fugue");
        QTest::newRow("no job refs") << QStringLiteral(FUGUE_ENGINE_FORK) << true << false << QStringLiteral("cannot take a job");
    }
    void aVersionMismatchDisablesLinking() {
        QFETCH(QString, fork);
        QFETCH(bool, withBuild);
        QFETCH(bool, jobRefs);
        QFETCH(QString, said);
        if (withBuild)
            m_host->fork = fork;
        m_host->withBuild = withBuild;
        m_host->jobRefs = jobRefs;
        m_host->held = 1; // the first job runs a while, so the chain has its chance to be linked (and is refused)
        m_host->maxHeldPolls = 15;
        const Ran ran = m_world->run(m_world->graph(merged(chain(), chain("b", "a cat"))));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(textOf(ran, "decode"), QStringLiteral("I(L(C(a fox)))"));
        QCOMPARE(textOf(ran, "bdecode"), QStringLiteral("I(L(C(a cat)))"));
        for (const FakeHelper::Job &job : m_host->jobs)
            for (const QString &name : {QStringLiteral("conditioning"), QStringLiteral("latent")})
                QVERIFY(!job.body.value("inputs").toObject().value(name).toObject().contains("job"));
        int warnings = 0;
        for (const Error &error : ran.outcome.errors)
            if (error.code == QLatin1String("linked_jobs_off")) {
                ++warnings;
                QVERIFY2(error.message.contains(said), qPrintable(error.message));
                QVERIFY(error.severity == Error::Severity::Warning);
                // The host here was not set up by `fugue pair`: the hint says to upgrade it by hand (a managed one names the command).
                QVERIFY2(error.hint.contains(QLatin1String("by hand")), qPrintable(error.hint));
            }
        QCOMPARE(warnings, 1); // said once for the host, not once for each chain
    }

    // On a pod the hint is about the image, not about `fugue pair`.
    void aPodThatDoesNotMatchSaysItsImageIsOlder() {
        m_host->pod = true;
        m_host->gpu = QStringLiteral("NVIDIA GeForce RTX 4090");
        m_host->fork = QString(40, QLatin1Char('a'));
        m_host->held = 1;
        m_host->maxHeldPolls = 15;
        const Ran ran = m_world->run(m_world->graph(chain()));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QVERIFY(m_host->jobs.size() == 3 && !m_host->inputOf(2, "conditioning").contains("job"));
        for (const Error &error : ran.outcome.errors)
            if (error.code == QLatin1String("linked_jobs_off")) {
                QVERIFY2(error.hint.contains(QLatin1String("image")), qPrintable(error.hint));
                QVERIFY(!error.hint.contains(QLatin1String("fugue pair")));
                return;
            }
        QFAIL("no linked_jobs_off warning");
    }

    // One conditioning feeds two samplers: both are linked to the encode, and each decode to its sampler.
    void aFanOutLinksBothReaders() {
        QJsonObject nodes = chain();
        nodes.insert("sample2", QJsonObject{{"type", "fugue/t-sample"}, {"provider", "gx10"}, {"inputs", QJsonObject{{"conditioning", QJsonObject{{"from", "encode.conditioning"}}}, {"note", "second"}}}});
        nodes.insert("decode2", QJsonObject{{"type", "fugue/t-decode"}, {"provider", "gx10"}, {"inputs", QJsonObject{{"latent", QJsonObject{{"from", "sample2.latent"}}}}}});
        nodes.insert("save2", QJsonObject{{"type", "fugue/save"}, {"inputs", QJsonObject{{"value", QJsonObject{{"from", "decode2.text"}}}}}});
        m_host->held = 1;
        m_host->atSubmit = 5;
        m_host->onSubmits = [this] { m_host->held = 0; };
        const Ran ran = m_world->run(m_world->graph(nodes));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(textOf(ran, "decode"), QStringLiteral("I(L(C(a fox)))"));
        QCOMPARE(textOf(ran, "decode2"), QStringLiteral("I(L(C(a fox)))"));
        QCOMPARE(m_host->jobs.size(), 5);
        int readers = 0;
        for (int job = 2; job <= 5; ++job) {
            const QJsonObject conditioning = m_host->inputOf(job, "conditioning");
            readers += conditioning.value("job").toString() == QLatin1String("1");
        }
        QCOMPARE(readers, 2); // both samplers read the encode's job
        QCOMPARE(m_host->log.mid(0, 5).count(QStringLiteral("submit:latent.decode")) + m_host->log.mid(0, 5).count(QStringLiteral("submit:latent.sample")), 4);
    }

    // A node of this machine between two stages: what it reads is not a job on the host, so the sampler after it waits for it and runs per
    // stage, with its input by data; the decode behind the sampler is linked to it.
    void aLocalNodeInTheMiddleSplitsTheChain() {
        QJsonObject nodes = chain();
        nodes.insert("pass", QJsonObject{{"type", "fugue/t-pass"}, {"inputs", QJsonObject{{"conditioning", QJsonObject{{"from", "encode.conditioning"}}}}}});
        QJsonObject sample = nodes.value("sample").toObject();
        sample.insert("inputs", QJsonObject{{"conditioning", QJsonObject{{"from", "pass.conditioning"}}}});
        nodes.insert("sample", sample);
        const Ran ran = m_world->run(m_world->graph(nodes));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(textOf(ran, "decode"), QStringLiteral("I(L(C(a fox)))"));
        QCOMPARE(m_host->capabilities(), (QStringList{"text.encode", "latent.sample", "latent.decode"}));
        QVERIFY(m_host->inputOf(2, "conditioning").contains("data")); // the encode's file came here and went back: the local node read it
        QVERIFY(!m_host->inputOf(2, "conditioning").contains("job"));
        QCOMPARE(m_host->inputOf(3, "latent"), (QJsonObject{{"job", "2"}, {"output", "latent"}})); // the decode was linked to the sampler
    }

    // A host with linked jobs waiting is busy for the other nodes until they end: the second chain's first job is sent after the first
    // chain's last one is done, as on the helper's own queue.
    void aLinkedJobKeepsTheHostBusyForOtherNodes() {
        m_host->held = 1;
        m_host->atSubmit = 3;
        m_host->onSubmits = [this] { m_host->held = 0; };
        const Ran ran = m_world->run(m_world->graph(merged(chain(), chain("b", "a cat"))));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(textOf(ran, "decode"), QStringLiteral("I(L(C(a fox)))"));
        QCOMPARE(textOf(ran, "bdecode"), QStringLiteral("I(L(C(a cat)))"));
        QCOMPARE(m_host->jobs.size(), 6);
        // Whichever chain went first, its decode's result was fetched before the other chain's first job was sent.
        const int secondEncode = int(m_host->log.indexOf(QStringLiteral("submit:text.encode"), m_host->log.indexOf(QStringLiteral("submit:text.encode")) + 1));
        QVERIFY(secondEncode > m_host->log.indexOf(QStringLiteral("result:3")));
        // And the second chain was linked as the first was.
        QVERIFY(m_host->inputOf(5, "conditioning").contains("job"));
        QVERIFY(m_host->inputOf(6, "latent").contains("job"));
    }

    // An encode that is made again but gives the bytes the sampler had been made from: the sampler's key is then a hit, so its linked job is
    // not needed and the nodes after it are served from the cache.
    void aLinkedNodeThatTurnsOutCachedIsServedFromTheCache() {
        QCOMPARE(m_world->run(m_world->graph(chain({}, "a fox", "first"))).outcome.status, RunStatus::Ok);
        m_host->serveBlobs();
        const int before = int(m_host->jobs.size());
        m_host->held = before + 1; // the second run's encode runs until its two readers are on the host
        m_host->heldPolls = 0;
        m_host->atSubmit = before + 3;
        m_host->onSubmits = [this] { m_host->held = 0; };
        const Ran ran = m_world->run(m_world->graph(chain({}, "a fox", "second"))); // another note: the encode's key changes, its bytes do not
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(textOf(ran, "decode"), QStringLiteral("I(L(C(a fox)))"));
        const QStringList lines = trace(ran.events);
        QVERIFY2(lines.contains("node.done encode"), qPrintable(lines.join('\n')));
        QVERIFY2(lines.contains("node.cached sample") && lines.contains("node.cached decode"), qPrintable(lines.join('\n')));
        QVERIFY(!lines.contains("node.running sample"));
        // The early jobs were sent (they are wasted work), and no stage was run per stage after them.
        QCOMPARE(m_host->jobs.size(), before + 3);
        QVERIFY(m_host->inputOf(before + 2, "conditioning").contains("job"));
        QCOMPARE(m_host->capabilities().count(QStringLiteral("text.encode")), 2);
    }

    // A producer that runs again (an out-of-memory retry) while a node is linked to it: the link is dropped, the host it held is let go and
    // the producer starts again, instead of both waiting on each other for ever; the reader then runs per stage.
    void anOutOfMemoryRetryOfAProducerWithALinkedReaderDoesNotHang() {
        m_world->models.put(QStringLiteral("another resident model")); // something to drop, so the retry is made
        QJsonObject nodes = chain();
        nodes.insert("pass", QJsonObject{{"type", "fugue/t-pass"}, {"inputs", QJsonObject{{"conditioning", QJsonObject{{"from", "encode.conditioning"}}}}}});
        QJsonObject sample = nodes.value("sample").toObject();
        sample.insert("inputs", QJsonObject{{"conditioning", QJsonObject{{"from", "pass.conditioning"}}}});
        nodes.insert("sample", sample); // the sampler runs per stage, the decode is linked to it
        m_host->held = 2;
        m_host->atSubmit = 3;
        m_host->onSubmits = [this] {
            m_host->oomOnce = QStringLiteral("latent.sample");
            m_host->held = 0;
        };
        const Ran ran = m_world->run(m_world->graph(nodes));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(textOf(ran, "decode"), QStringLiteral("I(L(C(a fox)))"));
        QCOMPARE(m_host->capabilities().count(QStringLiteral("latent.sample")), 2); // tried again
        QVERIFY(m_host->inputOf(3, "latent").contains("job")); // the decode had been linked to the first try
        QVERIFY(!m_host->jobs.last().body.value("inputs").toObject().value("latent").toObject().contains("job")); // and ran per stage after it
    }

    // A kept file that is gone when a stage is sent for real makes its producer run again; a node linked to the stage must not keep the
    // producer from starting (it held the host).
    void aBlobMissingRemakeWithALinkedReaderDoesNotHang() {
        setUpWorld(true); // the sampler's early request never matches: it runs per stage, by blob
        m_host->held = 1;
        m_host->atSubmit = 3;
        m_host->onSubmits = [this] {
            m_host->loseBlobsOnce = true;
            m_host->held = 0;
        };
        const Ran ran = m_world->run(m_world->graph(chain()));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(textOf(ran, "decode"), QStringLiteral("I(L(C(a fox)))"));
        QCOMPARE(m_host->capabilities().count(QStringLiteral("text.encode")), 2); // the encode was made again
        QVERIFY(warned(ran, "kept_result_missing"));
    }

    // A second reader of a stage that was sent early and then sent again (its early request did not match): it names the job that runs now,
    // not the early one, and gets the right latent.
    void aReaderThatLinksAfterAFallbackNamesTheJobThatRuns() {
        setUpWorld(true);
        QJsonObject nodes = chain();
        nodes.insert("late", QJsonObject{{"type", "fugue/t-late"}, {"inputs", QJsonObject{{"conditioning", QJsonObject{{"from", "encode.conditioning"}}}}}});
        nodes.insert("pdecode", QJsonObject{{"type", "fugue/t-decode"}, {"provider", "gx10"},
                                            {"inputs", QJsonObject{{"latent", QJsonObject{{"from", "sample.latent"}}}, {"note", QJsonObject{{"from", "late.text"}}}}}});
        nodes.insert("psave", QJsonObject{{"type", "fugue/save"}, {"inputs", QJsonObject{{"value", QJsonObject{{"from", "pdecode.text"}}}}}});
        m_host->held = 1;
        m_host->atSubmit = 3;
        m_host->onSubmits = [this] { // the encode ends; the sampler that runs for real (job 4) is held until the late reader has been sent
            m_host->held = 4;
            m_host->heldPolls = 0;
            m_host->atSubmit = 5;
            m_host->onSubmits = [this] { m_host->held = 0; };
        };
        const Ran ran = m_world->run(m_world->graph(nodes));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(textOf(ran, "decode"), QStringLiteral("I(L(C(a fox)))"));
        QCOMPARE(textOf(ran, "pdecode"), QStringLiteral("I(L(C(a fox)))"));
        QCOMPARE(m_host->jobs.at(3).body.value("capability").toString(), QStringLiteral("latent.sample")); // job 4: the sampler sent for real
        QVERIFY(!m_host->inputOf(4, "conditioning").contains("job"));
        QCOMPARE(m_host->inputOf(5, "latent"), (QJsonObject{{"job", "4"}, {"output", "latent"}})); // not the early sampler's job 2
    }

    // A linked job the provider refused (a 400 on the way) is not taken over: its node runs per stage.
    void aLinkedJobTheHostRefusedRunsPerStage() {
        m_host->refuseLinked = true;
        m_host->held = 1;
        m_host->maxHeldPolls = 15;
        const Ran ran = m_world->run(m_world->graph(chain()));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(textOf(ran, "decode"), QStringLiteral("I(L(C(a fox)))"));
        QCOMPARE(m_host->capabilities(), (QStringList{"text.encode", "latent.sample", "latent.decode"}));
        QVERIFY(!m_host->inputOf(2, "conditioning").contains("job") && !m_host->inputOf(3, "latent").contains("job"));
    }

    // A randomized seed on a linked sampler is drawn once: the early request carries it, the real one reuses it, and the job is taken over.
    void aRandomizedSeedOfALinkedSamplerIsDrawnOnce() {
        QJsonObject nodes = chain();
        QJsonObject sample = nodes.value("sample").toObject();
        QJsonObject inputs = sample.value("inputs").toObject();
        inputs.insert("seed", QJsonObject{{"auto", "random"}});
        sample.insert("inputs", inputs);
        nodes.insert("sample", sample);
        m_host->held = 1;
        m_host->atSubmit = 3;
        m_host->onSubmits = [this] { m_host->held = 0; };
        const qint64 first = m_world->nextSeed;
        const Ran ran = m_world->run(m_world->graph(nodes));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(m_host->jobs.size(), 3); // taken over: nothing was sent again
        QCOMPARE(m_host->jobs.at(1).body.value("params").toObject().value("seed").toInteger(), first);
        QCOMPARE(m_world->nextSeed, first + 1);
        QCOMPARE(ran.state.value("auto").toObject().value("sample").toObject().value("seed").toInteger(), first);
    }
};

QTEST_GUILESS_MAIN(TestLinkedJobs)
#include "test_linked_jobs.moc"
