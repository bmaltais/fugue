// Results by reference (#735, engine/remote_data.h): a stage file that only nodes on the same paired host read stays there, as a blob of
// the helper's store, and goes to the next stage by {"blob"}; a node here gets it downloaded; a cached one is used only while the host
// still has it.
//
// Seams: runGraph() (World, tests/engine/scheduler_support.h) with fake stage kernels, and a real RemoteHelperProvider against a fake
// helper on loopback that keeps blobs as the real one does (submit's keep_outputs, blob_keep, GET blob/<sha>). Nothing leaves loopback.

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QtTest>

#include "engine/remote_data.h"
#include "engine/remote_helper_provider.h"
#include "fake_http.h"
#include "scheduler_support.h"

using namespace fugue;
using namespace fugue::test;

namespace {

const QByteArray kKey = "tailnet-key-0123";

QByteArray compact(const QJsonObject &object) { return QJsonDocument(object).toJson(QJsonDocument::Compact); }
QString shaHex(const QByteArray &bytes) { return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()); }

// A helper that runs the three stages as text: encode writes "C(<prompt>)", sample "L(<conditioning>)", decode "I(<latent>)". It keeps
// a stage file as a blob when the submit asks (keep_outputs), and reads an input by {"blob"} or {"data"}.
struct FakeHelper {
    FakeHttpServer server;
    QString host = QStringLiteral("pod-a");
    QHash<QString, QByteArray> blobs; // sha256 hex -> bytes
    QList<QJsonObject> submits;       // in order
    QHash<QString, QJsonObject> results; // job -> outputs
    QHash<QString, QByteArray> files;    // job -> its output file's bytes
    bool loseLatentOnce = false;         // the first decode finds the latent gone (its lease ended, room was made)
    int dropAfterKeeps = 0;              // after this many blob_keep answers the host loses every blob (room was made): what comes after finds none
    int keeps = 0;

    FakeHelper() {
        server.listen();
        keyed("describe", [this](const QJsonObject &) {
            return compact({{"protocol", 1}, {"engine", "sdcpp"}, {"host", host}, {"shares_filesystem", false},
                            {"capabilities", QJsonArray{"text.encode", "latent.sample", "latent.decode"}},
                            {"operations", QJsonArray{"models", "upload", "blob"}}});
        });
        keyed("submit", [this](const QJsonObject &body) -> QByteArray {
            submits.append(body);
            const QString job = QString::number(submits.size());
            const QString capability = body.value("capability").toString();
            const auto input = [&](const QString &name) -> std::optional<QByteArray> {
                const QJsonObject in = body.value("inputs").toObject().value(name).toObject();
                if (in.contains("blob"))
                    return blobs.contains(in.value("blob").toString()) ? std::optional<QByteArray>(blobs.value(in.value("blob").toString())) : std::nullopt;
                return QByteArray::fromBase64(in.value("data").toString().toLatin1());
            };
            QString output;
            QByteArray bytes;
            if (capability == QLatin1String("text.encode")) {
                output = QStringLiteral("conditioning");
                bytes = "C(" + body.value("params").toObject().value("prompt").toString().toUtf8() + ")";
            } else {
                if (capability == QLatin1String("latent.decode") && loseLatentOnce) {
                    loseLatentOnce = false;
                    blobs.remove(body.value("inputs").toObject().value("latent").toObject().value("blob").toString());
                }
                const std::optional<QByteArray> read = input(capability == QLatin1String("latent.sample") ? QStringLiteral("conditioning") : QStringLiteral("latent"));
                if (!read)
                    return "!blob_missing";
                output = capability == QLatin1String("latent.sample") ? QStringLiteral("latent") : QStringLiteral("result");
                bytes = (output == QLatin1String("latent") ? "L(" : "I(") + *read + ")";
            }
            QJsonObject file{{"file", 0}, {"format", output}, {"size", bytes.size()}};
            if (body.value("keep_outputs").toBool() && output != QLatin1String("result")) {
                blobs.insert(shaHex(bytes), bytes);
                file.insert("blob", shaHex(bytes));
            }
            results.insert(job, QJsonObject{{output, file}});
            files.insert(job, bytes);
            return compact({{"job", job}});
        });
        keyed("status", [](const QJsonObject &) { return QByteArray(R"({"state":"done","progress":1})"); });
        keyed("result", [this](const QJsonObject &body) { return compact({{"outputs", results.value(body.value("job").toString())}, {"used", QJsonObject()}}); });
        keyed("blob_keep", [this](const QJsonObject &body) {
            QJsonArray have, missing;
            for (const QJsonValue &blob : body.value("blobs").toArray())
                (blobs.contains(blob.toString()) ? have : missing).append(blob);
            if (dropAfterKeeps > 0 && ++keeps >= dropAfterKeeps)
                blobs.clear();
            return compact({{"have", have}, {"missing", missing}});
        });
        for (int job = 1; job <= 12; ++job) // the handlers are made before any request: none is added while one runs
            server.on("GET", "/fugue/v1/result/" + QByteArray::number(job) + "/0", [this, job](const HttpRequest &request) {
                if (request.headers.value("authorization") != "Bearer " + kKey)
                    return HttpResponse{401, "{}"};
                return HttpResponse{200, files.value(QString::number(job)), "application/octet-stream"};
            });
    }

    void keyed(const QByteArray &op, std::function<QByteArray(const QJsonObject &)> handler) {
        server.on("POST", "/fugue/v1/" + op, [handler](const HttpRequest &request) {
            if (request.headers.value("authorization") != "Bearer " + kKey)
                return HttpResponse{401, R"({"error":{"code":"unauthorized","message":"no"}})"};
            const QByteArray body = handler(QJsonDocument::fromJson(request.body).object());
            if (body.startsWith('!'))
                return HttpResponse{400, compact({{"error", QJsonObject{{"code", QString::fromLatin1(body.mid(1))}, {"message", "No such blob."}}}})};
            return HttpResponse{200, body};
        });
    }
    // GET blob/<sha> for the blobs it has now (added between runs, never while one goes).
    void serveBlobs() {
        for (auto it = blobs.cbegin(); it != blobs.cend(); ++it)
            server.on("GET", "/fugue/v1/blob/" + it.key().toLatin1(), [this, sha = it.key()](const HttpRequest &) {
                return blobs.contains(sha) ? HttpResponse{200, blobs.value(sha), "application/octet-stream"} : HttpResponse{404, "{}"};
            });
    }
    QStringList capabilities() const {
        QStringList out;
        for (const QJsonObject &each : submits)
            out.append(each.value("capability").toString());
        return out;
    }
    int gets(const QByteArray &prefix) const {
        int count = 0;
        for (const HttpRequest &request : server.requests())
            count += request.method == "GET" && request.path.startsWith(prefix);
        return count;
    }
};

// A stage kernel: `capability`, reading `input` (a data handle, sent as jobFileOf) or the prompt, giving `output`.
class StageKernel : public ProviderKernel {
public:
    StageKernel(QString capability, QString input, QString output) : m_capability(std::move(capability)), m_input(std::move(input)), m_output(std::move(output)) {}
    Requirement requirement(const NodeType &, const Values &) const override {
        Requirement requirement;
        requirement.capability = m_capability;
        return requirement;
    }
    Result<JobRequest> request(const NodeContext &context, const Selection &) override {
        JobRequest request;
        request.capability = m_capability;
        if (m_input == QLatin1String("prompt"))
            request.params = QJsonObject{{"prompt", context.input("prompt").text()}};
        else
            request.inputs.insert(m_input, jobFileOf(context.input(m_input)));
        return request;
    }
    bool keepsOnHost() const override { return true; } // one job, its file as the helper wrote it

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
};

// Detail Regions' shape: several jobs in turn, the second made from a file of the first read here (next()), so it keeps nothing on the
// host (keepsOnHost is false): an encode, then a sample of that conditioning, the sample's latent the node's output.
class TwoJobKernel : public ProviderKernel {
public:
    Requirement requirement(const NodeType &, const Values &) const override {
        Requirement requirement;
        requirement.capability = QStringLiteral("text.encode");
        return requirement;
    }
    Result<JobRequest> request(const NodeContext &context, const Selection &) override {
        JobRequest request;
        request.capability = QStringLiteral("text.encode");
        request.params = QJsonObject{{"prompt", context.input("prompt").text()}};
        return request;
    }
    Result<std::optional<JobRequest>> next(const NodeContext &, const Selection &, const JobResult &result) override {
        const QString conditioning = result.outputs.value("conditioning").toObject().value("path").toString();
        if (!result.outputs.contains("conditioning"))
            return std::optional<JobRequest>();
        if (conditioning.isEmpty() || !QFile::exists(conditioning))
            return makeError(QStringLiteral("node_failed"), QStringLiteral("The first job's file is not here."));
        JobRequest sample;
        sample.capability = QStringLiteral("latent.sample");
        sample.inputs.insert("conditioning", QJsonObject{{"path", conditioning}});
        return std::optional<JobRequest>(sample);
    }
    Result<Values> outputs(const NodeContext &, const Selection &, const JobResult &result) override {
        const Result<QJsonObject> handle = dataFromResult(result, QStringLiteral("latent"), QStringLiteral("fugue/latent"));
        if (!handle)
            return handle.errors();
        return Values{{"latent", Value(handle.value())}};
    }
};

} // namespace

class TestRemoteResults : public QObject {
    Q_OBJECT

    std::unique_ptr<World> m_world;
    std::unique_ptr<FakeHelper> m_host;

    void setUpWorld() {
        m_world = std::make_unique<World>();
        m_host = std::make_unique<FakeHelper>();
        World &world = *m_world;
        world.type("fugue/t-encode", "'inputs': [{'name': 'prompt', 'type': 'text'}], 'outputs': [{'name': 'conditioning', 'type': 'fugue/latent'}]", nullptr);
        world.type("fugue/t-sample", "'inputs': [{'name': 'conditioning', 'type': 'fugue/latent'}, {'name': 'note', 'type': 'text', 'default': ''}],"
                               "'outputs': [{'name': 'latent', 'type': 'fugue/latent'}]", nullptr);
        world.type("fugue/t-decode", "'inputs': [{'name': 'latent', 'type': 'fugue/latent'}, {'name': 'note', 'type': 'text', 'default': ''}],"
                               "'outputs': [{'name': 'text', 'type': 'text'}]", nullptr);
        world.kernels.add("fugue/t-encode", std::make_shared<StageKernel>("text.encode", "prompt", "conditioning"));
        world.kernels.add("fugue/t-sample", std::make_shared<StageKernel>("latent.sample", "conditioning", "latent"));
        world.kernels.add("fugue/t-decode", std::make_shared<StageKernel>("latent.decode", "latent", "text"));
        world.type("fugue/t-two", "'inputs': [{'name': 'prompt', 'type': 'text'}], 'outputs': [{'name': 'latent', 'type': 'fugue/latent'}]", nullptr);
        world.kernels.add("fugue/t-two", std::make_shared<TwoJobKernel>());
        ProviderInstance instance;
        instance.name = QStringLiteral("gx10");
        instance.type = QStringLiteral("fugue-helper");
        instance.address = QString::fromLatin1(m_host->server.origin());
        instance.key = QString::fromLatin1(kKey);
        // Polled every 10 ms: a job of the fake is done at once.
        world.providers.append(ProviderEntry{instance, std::make_shared<RemoteHelperProvider>(instance, 10)});
    }

    // encode -> sample -> <last> on the host; the last's output goes to a sink here.
    CompiledGraph chain(const QString &decodeNote = {}, bool readHere = false) {
        QJsonObject nodes{
            {"encode", QJsonObject{{"type", "fugue/t-encode"}, {"provider", "gx10"}, {"inputs", QJsonObject{{"prompt", "a fox"}}}}},
            {"sample", QJsonObject{{"type", "fugue/t-sample"}, {"provider", "gx10"}, {"inputs", QJsonObject{{"conditioning", QJsonObject{{"from", "encode.conditioning"}}}}}}},
            {"save", QJsonObject{{"type", "fugue/save"}, {"inputs", QJsonObject{{"value", QJsonObject{{"from", "decode.text"}}}}}}}};
        if (readHere) // a node of this machine reads the latent: fugue/read opens its file
            nodes.insert("decode", QJsonObject{{"type", "fugue/read"}, {"inputs", QJsonObject{{"latent", QJsonObject{{"from", "sample.latent"}}}}}});
        else
            nodes.insert("decode", QJsonObject{{"type", "fugue/t-decode"}, {"provider", "gx10"},
                                               {"inputs", QJsonObject{{"latent", QJsonObject{{"from", "sample.latent"}}}, {"note", decodeNote}}}});
        return m_world->graph(nodes);
    }

    QString textOf(const Ran &ran, const QString &node) const { return ran.outcome.outputs.value(node).value("text").text(); }

private slots:
    void init() { setUpWorld(); }

    // The owner's case: every stage on the pod. The conditioning and the latent never come here or go back.
    void aChainOnOneHostSendsNoStageFileAcross() {
        const Ran ran = m_world->run(chain());
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(textOf(ran, "decode"), QStringLiteral("I(L(C(a fox)))"));
        const QList<QJsonObject> &sent = m_host->submits;
        QCOMPARE(m_host->capabilities(), (QStringList{"text.encode", "latent.sample", "latent.decode"}));
        QVERIFY(sent.at(0).value("keep_outputs").toBool() && sent.at(1).value("keep_outputs").toBool());
        QVERIFY(!sent.at(2).contains("keep_outputs")); // decode's text comes here: a sink reads it
        QCOMPARE(sent.at(1).value("inputs").toObject().value("conditioning").toObject(), (QJsonObject{{"blob", shaHex("C(a fox)")}, {"format", "conditioning"}}));
        QCOMPARE(sent.at(2).value("inputs").toObject().value("latent").toObject(), (QJsonObject{{"blob", shaHex("L(C(a fox))")}, {"format", "latent"}}));
        for (const QJsonObject &body : sent) // no stage file inline, either way
            QVERIFY(!QJsonDocument(body).toJson().contains("\"data\""));
        QCOMPARE(m_host->gets("/fugue/v1/result/"), 1); // only decode's text was downloaded
        QCOMPARE(m_host->gets("/fugue/v1/result/3/"), 1);
        QCOMPARE(m_host->gets("/fugue/v1/blob/"), 0);
        // The kept latent is a data handle with the blob's content hash, and no file here.
        const QJsonObject latent = ran.outcome.outputs.value("sample").value("latent").json().toObject();
        QCOMPARE(latent.value("hash").toString(), "sha256:" + shaHex("L(C(a fox))"));
        QVERIFY(!latent.contains("path"));
        QCOMPARE(latent.value("remote").toObject().value("engine").toString(), QStringLiteral("sdcpp@pod-a"));
    }

    // Cached on the host, then read by a node here: one download, then the node reads a local file.
    void aLocalReaderOfAKeptResultDownloadsItOnce() {
        QCOMPARE(m_world->run(chain()).outcome.status, RunStatus::Ok);
        m_host->serveBlobs();
        const int submits = int(m_host->submits.size());
        const Ran ran = m_world->run(chain({}, true));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(int(m_host->submits.size()), submits); // encode and sample are cached
        QCOMPARE(textOf(ran, "decode"), QStringLiteral("L(C(a fox))"));
        QCOMPARE(m_host->gets("/fugue/v1/blob/"), 1);
        QCOMPARE(m_host->gets("/fugue/v1/blob/" + shaHex("L(C(a fox))").toLatin1()), 1);
    }

    // The host evicted the kept latent: the cached Sampler runs again (its conditioning is still there), with a warning.
    void anEvictedKeptResultRunsItsNodeAgain() {
        QCOMPARE(m_world->run(chain()).outcome.status, RunStatus::Ok);
        m_host->blobs.remove(shaHex("L(C(a fox))"));
        const Ran ran = m_world->run(chain(QStringLiteral("again")));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(m_host->capabilities(), (QStringList{"text.encode", "latent.sample", "latent.decode", "latent.sample", "latent.decode"}));
        QCOMPARE(m_host->submits.at(3).value("inputs").toObject().value("conditioning").toObject().value("blob").toString(), shaHex("C(a fox)"));
        bool warned = false;
        for (const Error &error : ran.outcome.errors)
            warned = warned || (error.code == QLatin1String("kept_result_missing") && error.node == QLatin1String("sample"));
        QVERIFY(warned);
        QCOMPARE(textOf(ran, "decode"), QStringLiteral("I(L(C(a fox)))"));
    }

    // Another pod (another host name, an empty store): every stage's entry is another one, so all run again; nothing is taken for
    // the old pod's.
    void anotherPodMakesTheKeptEntriesStale() {
        QCOMPARE(m_world->run(chain()).outcome.status, RunStatus::Ok);
        m_host->host = QStringLiteral("pod-b");
        m_host->blobs.clear();
        const Ran ran = m_world->run(chain());
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(m_host->capabilities().mid(3), (QStringList{"text.encode", "latent.sample", "latent.decode"}));
        QCOMPARE(ran.outcome.outputs.value("sample").value("latent").json().toObject().value("remote").toObject().value("engine").toString(),
                 QStringLiteral("sdcpp@pod-b"));
    }

    // A kernel of several jobs that reads its first job's file here keeps nothing on the host, also in a chain all on it (#735 review).
    void aKernelOfSeveralJobsKeepsNothingOnTheHost() {
        const QJsonObject nodes{
            {"two", QJsonObject{{"type", "fugue/t-two"}, {"provider", "gx10"}, {"inputs", QJsonObject{{"prompt", "a fox"}}}}},
            {"decode", QJsonObject{{"type", "fugue/t-decode"}, {"provider", "gx10"}, {"inputs", QJsonObject{{"latent", QJsonObject{{"from", "two.latent"}}}}}}},
            {"save", QJsonObject{{"type", "fugue/save"}, {"inputs", QJsonObject{{"value", QJsonObject{{"from", "decode.text"}}}}}}}};
        const Ran ran = m_world->run(m_world->graph(nodes));
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(textOf(ran, "decode"), QStringLiteral("I(L(C(a fox)))"));
        QCOMPARE(m_host->capabilities(), (QStringList{"text.encode", "latent.sample", "latent.decode"}));
        for (const QJsonObject &body : m_host->submits)
            QVERIFY(!body.contains("keep_outputs"));
    }

    // The kept latent is gone when the decode comes (a lease ended in a long wait): the Sampler runs again in the same run.
    void aKeptFileGoneMidRunIsMadeAgainInTheRun() {
        m_host->loseLatentOnce = true;
        const Ran ran = m_world->run(chain());
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(m_host->capabilities(), (QStringList{"text.encode", "latent.sample", "latent.decode", "latent.sample", "latent.decode"}));
        QCOMPARE(textOf(ran, "decode"), QStringLiteral("I(L(C(a fox)))"));
        bool warned = false;
        for (const Error &error : ran.outcome.errors)
            warned = warned || (error.code == QLatin1String("kept_result_missing") && error.node == QLatin1String("sample"));
        QVERIFY(warned);
    }

    // A run in the lane of one instance (RunOptions::onlyInstance, #849): what the host lost is made again only where the run may go.
    // The lane is the host's own: the Sampler runs again, as in any run.
    void aLaneRunMakesAKeptResultItsHostLostAgainOnThatHost() {
        QCOMPARE(m_world->run(chain()).outcome.status, RunStatus::Ok);
        m_host->blobs.remove(shaHex("L(C(a fox))"));
        RunOptions lane;
        lane.onlyInstance = QStringLiteral("gx10");
        const Ran ran = m_world->run(chain(QStringLiteral("again")), lane);
        QCOMPARE(ran.outcome.status, RunStatus::Ok);
        QCOMPARE(m_host->capabilities().mid(3), (QStringList{"latent.sample", "latent.decode"}));
        m_host->loseLatentOnce = true; // and a file gone mid-run is made again in the run, as ever
        const Ran midRun = m_world->run(chain(QStringLiteral("once more")), lane);
        QCOMPARE(midRun.outcome.status, RunStatus::Ok);
    }

    // The lane is another instance's: the cached Sampler whose file the host lost would run again on the host, so it ends in an error
    // before anything is sent, and what reads it is skipped.
    void aLaneRunDoesNotMakeAKeptResultAgainOnAnotherHost() {
        QCOMPARE(m_world->run(chain()).outcome.status, RunStatus::Ok);
        const int submits = int(m_host->submits.size());
        m_host->blobs.remove(shaHex("L(C(a fox))"));
        RunOptions lane;
        lane.onlyInstance = QStringLiteral("pod");
        const Ran ran = m_world->run(chain(QStringLiteral("again")), lane);
        QCOMPARE(ran.outcome.status, RunStatus::Failed);
        QCOMPARE(int(m_host->submits.size()), submits);
        QCOMPARE(ran.outcome.states.value("sample"), NodeState::Error);
        bool refused = false;
        for (const Error &error : ran.outcome.errors)
            refused = refused || (error.code == QLatin1String("placed_elsewhere") && error.node == QLatin1String("sample"));
        QVERIFY(refused);
    }

    // The file is lost after the host said it had it, as a node here reads it: the node that made it (a cached one, whose result no lane
    // check has seen) is not made again on a host the lane does not go to.
    void aLaneRunDoesNotRemakeWhatAHostLostWhileALocalNodeReadsIt() {
        QCOMPARE(m_world->run(chain()).outcome.status, RunStatus::Ok);
        m_host->serveBlobs();
        const int submits = int(m_host->submits.size());
        m_host->dropAfterKeeps = 2; // the Encode's file and the Sampler's are found; the Sampler's goes before the Read node here asks for it
        RunOptions lane;
        lane.onlyInstance = QStringLiteral("pod");
        const Ran ran = m_world->run(chain({}, true), lane);
        QCOMPARE(int(m_host->submits.size()), submits); // nothing was sent again
        QCOMPARE(ran.outcome.status, RunStatus::Failed);
        bool refused = false;
        for (const Error &error : ran.outcome.errors)
            refused = refused || (error.code == QLatin1String("placed_elsewhere") && error.node == QLatin1String("sample"));
        QVERIFY2(refused, qPrintable(World::dump(ran.outcome.errors)));
    }

    // What reads a kept file keeps its cache key: the content hash is the blob's, the same as a downloaded file's.
    void aKeptFileHasTheIdentityOfTheSameFileHere() {
        const QJsonObject kept{{"data", "fugue/latent"}, {"hash", "sha256:ab"}, {"remote", QJsonObject{{"instance", "gx10"}, {"blob", "ab"}}}};
        const QJsonObject here{{"data", "fugue/latent"}, {"hash", "sha256:ab"}, {"path", "/tmp/latent.bin"}};
        QCOMPARE(Value(kept).identity(), Value(here).identity());
        QVERIFY(isRemoteData(Value(kept)) && !isRemoteData(Value(here)));
        QCOMPARE(jobFileOf(Value(kept)), (QJsonObject{{"blob", "ab"}})); // the provider adds the format, as for an upload
    }
};

QTEST_GUILESS_MAIN(TestRemoteResults)
#include "test_remote_results.moc"
