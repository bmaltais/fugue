// The omarchy provider (spec 8.7) against a fake sd-server and fake omarchy-local-ai state
// files in a temporary directory. Nothing here reads ~ or talks to a real server.
//
// Fixture shapes follow omarchy-local-ai origin/master 703ae0c (agent_local.py model_record,
// clean_listing, remote_record; docs/engine.md "State and panel API", "Tailnet sharing") and
// sd-server at stable-diffusion.cpp 532d2c15 (examples/server/api.md, async_jobs.cpp
// make_async_job_json).

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QtTest>

#include "engine/omarchy_provider.h"
#include "engine/providers.h"
#include "fake_http.h"
#include "omarchy_fixture.h"
#include "provider_support.h"
#include "../test_shard.h"

using namespace fugue;
using fugue::test::await;
using fugue::test::FakeHttpServer;
using fugue::test::HttpRequest;
using fugue::test::HttpResponse;

namespace {

const QByteArray kKey = "local-key-0123456789";
const QString kKlein = QStringLiteral("flux2-klein-4b-sdcpp");
const QString kZImage = QStringLiteral("z-image-turbo-sdcpp");
const QString kVideoModel = QStringLiteral("minimax-h3-sdcpp");
const QString kMusicModel = QStringLiteral("ace-step-1.5-turbo-acestep");

QByteArray json(const QJsonObject &object) { return QJsonDocument(object).toJson(QJsonDocument::Compact); }

void writeFile(const QString &path, const QByteArray &bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(bytes);
}

// A status.json model row with the fields Fugue reads.
QJsonObject row(const QString &recipe, const QString &kind, const QString &unit, const QString &endpoint) {
    return QJsonObject{{"recipe", recipe}, {"kind", kind}, {"edit", false}, {"name", recipe},
                       {"vendor", ""}, {"runtime", kind == "image" ? "sdcpp" : "gufo"},
                       {"unit", unit}, {"endpoint", endpoint}, {"fits", true}, {"fit_reason", ""},
                       {"error", ""}};
}

QJsonObject capabilities() {
    return QJsonObject{
        {"supported_modes", QJsonArray{"img_gen"}},
        {"defaults_by_mode",
         QJsonObject{{"img_gen",
                      QJsonObject{{"width", 1024}, {"height", 1024}, {"seed", -1},
                                  {"sample_params",
                                   QJsonObject{{"sample_steps", 4},
                                               {"guidance", QJsonObject{{"txt_cfg", 1.0}}}}}}}}},
        {"limits", QJsonObject{{"min_width", 64}, {"max_width", 4096}, {"min_height", 64},
                               {"max_height", 4096}, {"max_batch_count", 8}, {"max_queue_size", 64}}},
        {"loras", QJsonArray{}},
    };
}

const OfferedModel *findModel(const Description &description, const QString &capability, const QString &name) {
    const CapabilityOffer *offer = description.offer(capability);
    if (!offer)
        return nullptr;
    for (const OfferedModel &model : offer->models)
        if (model.handle.value("name").toString() == name)
            return &model;
    return nullptr;
}

class Fixture {
public:
    Fixture() {
        server.listen();
        paths.stateDir = home.filePath("state");
        paths.configDir = home.filePath("config");
        writeFile(QDir(paths.configDir).filePath("key"), kKey + "\n");
        server.on("GET", "/sdcpp/v1/capabilities", [](const HttpRequest &request) {
            if (request.headers.value("authorization") != "Bearer " + kKey)
                return HttpResponse{401, "{\"error\":\"unauthorized\"}"};
            return HttpResponse{200, json(capabilities())};
        });
    }

    QString endpoint() const { return QString::fromLatin1(server.origin()) + "/v1"; }

    void writeStatus(const QJsonObject &models) {
        writeFile(QDir(paths.stateDir).filePath("status.json"),
                  json(QJsonObject{{"models", models}, {"last", QJsonValue::Null}, {"ram_total_gib", 128}}));
    }

    std::unique_ptr<OmarchyProvider> provider(ProviderInstance instance = {}) {
        if (instance.name.isEmpty())
            instance.name = QStringLiteral("This machine");
        instance.type = QStringLiteral("omarchy");
        instance.settings.insert("poll_ms", pollMs);
        return std::make_unique<OmarchyProvider>(instance, paths);
    }

    // How often the providers of this fixture poll their jobs (the `poll_ms` setting).
    static constexpr int pollMs = 10;

    // Klein (an edit model) running on the fake server.
    void runKlein() {
        QJsonObject klein = row(kKlein, "image", "active", endpoint());
        klein.insert("edit", true);
        writeStatus(QJsonObject{{kKlein, klein}});
    }

    // img_gen answers 202 with this job id (api.md "POST /sdcpp/v1/img_gen").
    void acceptJobs(const QByteArray &id) {
        server.on("POST", "/sdcpp/v1/img_gen", [id](const HttpRequest &) {
            return HttpResponse{202, json(QJsonObject{{"id", QString::fromLatin1(id)}, {"kind", "img_gen"},
                                                      {"status", "queued"}, {"created", qint64(1775401200000)},
                                                      {"poll_url", "/sdcpp/v1/jobs/" + QString::fromLatin1(id)}})};
        });
    }

    // Polls of the job get these answers in turn; after the last, 410 Gone as the server does
    // once a finished job has expired (api.md "GET /sdcpp/v1/jobs/{id}").
    void scriptJob(const QByteArray &id, QList<QJsonObject> answers) {
        auto queue = std::make_shared<QList<QJsonObject>>(std::move(answers));
        server.on("GET", "/sdcpp/v1/jobs/" + id, [queue](const HttpRequest &) {
            if (queue->isEmpty())
                return HttpResponse{410, "{\"error\":\"gone\"}"};
            return HttpResponse{200, json(queue->takeFirst())};
        });
    }

    JobRequest request(const QString &capability, const QJsonObject &params, const QJsonObject &inputs = {}) {
        JobRequest job;
        job.capability = capability;
        job.params = params;
        job.inputs = inputs;
        job.outputDir = home.filePath("out");
        QDir().mkpath(job.outputDir);
        return job;
    }

    QString writeInput(const QString &name, const QByteArray &bytes) {
        const QString path = home.filePath(name);
        writeFile(path, bytes);
        return path;
    }

    QTemporaryDir home;
    OmarchyPaths paths;
    FakeHttpServer server;
};

// A job as make_async_job_json writes it (async_jobs.cpp).
QJsonObject job(const QString &status, const QJsonObject &extra = {}) {
    QJsonObject object{{"id", "job_1"}, {"kind", "img_gen"}, {"status", status},
                       {"created", qint64(1775401200000)}, {"queue_position", 0},
                       {"result", QJsonValue::Null}, {"error", QJsonValue::Null},
                       {"progress", QJsonObject{{"stage", status == "queued" ? "queued" : "preparing"},
                                                {"detail", ""}, {"pass", 0},
                                                {"completed", QJsonValue::Null}, {"total", QJsonValue::Null},
                                                {"unit", QJsonValue::Null}}}};
    for (auto it = extra.begin(); it != extra.end(); ++it)
        object.insert(it.key(), it.value());
    return object;
}

QJsonObject sampling(int completed, int total, const QByteArray &preview = {}) {
    QJsonObject extra{{"progress", QJsonObject{{"stage", "sampling"}, {"detail", ""}, {"pass", 1},
                                               {"completed", completed}, {"total", total}, {"unit", "steps"}}}};
    if (!preview.isEmpty())
        extra.insert("preview", QJsonObject{{"pass", 1}, {"step", completed}, {"total_steps", total},
                                            {"b64_json", QString::fromLatin1(preview.toBase64())}});
    return job("generating", extra);
}

QJsonObject completed(const QByteArray &png, const QJsonObject &generationInfo) {
    return job("completed",
               {{"result", QJsonObject{{"output_format", "png"},
                                       {"images", QJsonArray{QJsonObject{
                                                      {"index", 0},
                                                      {"b64_json", QString::fromLatin1(png.toBase64())},
                                                      {"generation_info", generationInfo}}}}}}});
}

QJsonObject requestBody(const FakeHttpServer &server) {
    const auto posts = server.requestsTo("POST", "/sdcpp/v1/img_gen");
    return posts.isEmpty() ? QJsonObject{} : QJsonDocument::fromJson(posts.last().body).object();
}

QByteArray readAll(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
}

const QString kQwen = QStringLiteral("qwen3.8-27b-gufo");

// An OpenAI-compatible /v1/models answer listing the recipe (omarchy-local-ai's post-start check).
HttpResponse modelsList(const HttpRequest &request, const QString &recipe) {
    if (request.headers.value("authorization") != "Bearer " + kKey)
        return HttpResponse{401, "{\"error\":\"unauthorized\"}"};
    return HttpResponse{200, json(QJsonObject{{"object", "list"},
                                              {"data", QJsonArray{QJsonObject{{"id", recipe}, {"object", "model"}}}}})};
}

// A streamed chat completion (server-sent events): one chunk per piece of the answer, after
// one of reasoning that is not part of it, then the finish and [DONE].
QByteArray streamed(const QStringList &pieces, const QString &reasoning = {}) {
    QByteArray body;
    const auto chunk = [&body](const QJsonObject &delta, const QJsonValue &finish) {
        body += "data: " +
                json(QJsonObject{{"id", "chatcmpl-1"}, {"object", "chat.completion.chunk"},
                                 {"choices", QJsonArray{QJsonObject{{"index", 0}, {"delta", delta},
                                                                    {"finish_reason", finish}}}}}) +
                "\n\n";
    };
    chunk(QJsonObject{{"role", "assistant"}, {"content", ""}}, QJsonValue::Null);
    if (!reasoning.isEmpty())
        chunk(QJsonObject{{"reasoning_content", reasoning}}, QJsonValue::Null);
    for (const QString &piece : pieces)
        chunk(QJsonObject{{"content", piece}}, QJsonValue::Null);
    chunk(QJsonObject{}, QStringLiteral("stop"));
    return body + "data: [DONE]\n\n";
}

QJsonObject chatBody(const FakeHttpServer &server) {
    const auto posts = server.requestsTo("POST", "/v1/chat/completions");
    return posts.isEmpty() ? QJsonObject{} : QJsonDocument::fromJson(posts.last().body).object();
}

} // namespace

class TestOmarchyProvider : public QObject {
    Q_OBJECT

private slots:
    void describeRoutesImageModelsByKindAndEdit() {
        Fixture fixture;
        QJsonObject klein = row(kKlein, "image", "active", fixture.endpoint());
        klein.insert("edit", true);
        QJsonObject zimage = row(kZImage, "image", "inactive", fixture.endpoint());
        zimage.insert("fits", false);
        zimage.insert("fit_reason", "Needs 13 GiB of free memory; 6 GiB is free");
        fixture.writeStatus(QJsonObject{
            {kKlein, klein},
            {kZImage, zimage},
            {"qwen3.8-27b-gufo", row("qwen3.8-27b-gufo", "text", "active", fixture.endpoint())},
        });
        auto provider = fixture.provider();

        const auto described = await<Description>([&](auto reply) { provider->describe(reply); });
        QVERIFY(described.ok());
        QCOMPARE(described.value().engine, QStringLiteral("sdcpp"));
        QVERIFY(!findModel(described.value(), "image.generate", "qwen3.8-27b-gufo"));

        const OfferedModel *ready = findModel(described.value(), "image.generate", kKlein);
        QVERIFY(ready);
        QCOMPARE(ready->status, ModelStatus::Ready);
        QCOMPARE(ready->handle, (QJsonObject{{"resource", "fugue/image-model"}, {"name", kKlein}}));
        QCOMPARE(ready->properties.value("edit").toBool(), true);
        QCOMPARE(ready->defaults.value("steps").toInt(), 4);
        QCOMPARE(ready->defaults.value("guidance").toDouble(), 1.0);
        QCOMPARE(ready->defaults.value("width").toInt(), 1024);
        QCOMPARE(ready->limits.value("max_width").toInt(), 4096);
        QVERIFY(findModel(described.value(), "image.edit", kKlein));

        const OfferedModel *stopped = findModel(described.value(), "image.generate", kZImage);
        QVERIFY(stopped);
        QCOMPARE(stopped->status, ModelStatus::Unavailable);
        QVERIFY(stopped->reason.contains("13 GiB"));
        QVERIFY(stopped->hint.contains("omarchy-agent-local start " + kZImage));
        QVERIFY(!findModel(described.value(), "image.edit", kZImage));

        const auto asked = fixture.server.requestsTo("GET", "/sdcpp/v1/capabilities");
        QCOMPARE(asked.size(), 1); // only the running server is asked
        QCOMPARE(asked.first().headers.value("authorization"), "Bearer " + kKey);
    }

    void aStartingModelIsLoading() {
        Fixture fixture;
        fixture.writeStatus(QJsonObject{{kKlein, row(kKlein, "image", "activating", fixture.endpoint())}});
        auto provider = fixture.provider();
        const auto described = await<Description>([&](auto reply) { provider->describe(reply); });
        QCOMPARE(findModel(described.value(), "image.generate", kKlein)->status, ModelStatus::Loading);
        QCOMPARE(described.value().offer("image.generate")->status(), ModelStatus::Loading);
    }

    void aRunningServerStillLoadingItsModelIsLoading() {
        Fixture fixture;
        fixture.server.on("GET", "/sdcpp/v1/capabilities", [](const HttpRequest &) {
            return HttpResponse{503, "{\"error\":\"Model is loading\",\"code\":\"model_loading\"}"};
        });
        fixture.writeStatus(QJsonObject{{kKlein, row(kKlein, "image", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        const auto described = await<Description>([&](auto reply) { provider->describe(reply); });
        QCOMPARE(findModel(described.value(), "image.generate", kKlein)->status, ModelStatus::Loading);
    }

    void aRunningServerThatDoesNotAnswerIsUnavailable() {
        Fixture fixture;
        quint16 closed;
        {
            QTcpServer probe;
            probe.listen(QHostAddress::LocalHost, 0);
            closed = probe.serverPort();
        }
        fixture.writeStatus(QJsonObject{
            {kKlein, row(kKlein, "image", "active", QStringLiteral("http://127.0.0.1:%1/v1").arg(closed))}});
        auto provider = fixture.provider();
        const auto described = await<Description>([&](auto reply) { provider->describe(reply); });
        QVERIFY(described.ok());
        const OfferedModel *model = findModel(described.value(), "image.generate", kKlein);
        QCOMPARE(model->status, ModelStatus::Unavailable);
        QVERIFY(model->reason.contains("not answering"));
    }

    void withoutStatusJsonOmarchyIsNotSetUp() {
        Fixture fixture;
        auto provider = fixture.provider();
        const auto described = await<Description>([&](auto reply) { provider->describe(reply); });
        QVERIFY(!described.ok());
        QCOMPARE(described.errors().first().code, QStringLiteral("provider_unreachable"));
        QVERIFY(described.errors().first().hint.contains("omarchy-agent-local"));
    }

    void evenAnImmediateFailureRepliesFromTheEventLoop() {
        Fixture fixture;
        auto provider = fixture.provider();
        bool described = false;
        bool submitted = false;
        provider->describe([&](const Result<Description> &) { described = true; });
        provider->submit(fixture.request("image.generate", {{"prompt", "x"}}),
                         [&](const Result<QString> &) { submitted = true; });
        QVERIFY(!described);
        QVERIFY(!submitted);
        QTRY_VERIFY(described && submitted);
    }

    void withoutAKeyNothingCanBeAsked() {
        Fixture fixture;
        QFile::remove(QDir(fixture.paths.configDir).filePath("key"));
        fixture.writeStatus(QJsonObject{{kKlein, row(kKlein, "image", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        const auto described = await<Description>([&](auto reply) { provider->describe(reply); });
        QVERIFY(!described.ok());
        QCOMPARE(described.errors().first().code, QStringLiteral("provider_unreachable"));
        QVERIFY(described.errors().first().hint.contains("key"));
    }

    void aRefusedKeySaysSo() {
        Fixture fixture;
        fixture.writeStatus(QJsonObject{{kKlein, row(kKlein, "image", "active", fixture.endpoint())}});
        ProviderInstance instance;
        instance.key = QStringLiteral("wrong-key");
        auto provider = fixture.provider(instance);
        const auto described = await<Description>([&](auto reply) { provider->describe(reply); });
        const OfferedModel *model = findModel(described.value(), "image.generate", kKlein);
        QCOMPARE(model->status, ModelStatus::Unavailable);
        QVERIFY(model->reason.contains("key"));
        QCOMPARE(fixture.server.requests().first().headers.value("authorization"), QByteArray("Bearer wrong-key"));
    }

    // #72: sd-server reports 0 for a size it leaves to the model ("native"): that is no
    // default, not a size of 0, so it is not passed on (and a run does not fail on it).
    void aDefaultSizeOfZeroIsNoDefault() {
        Fixture fixture;
        fixture.server.on("GET", "/sdcpp/v1/capabilities", [](const HttpRequest &) {
            QJsonObject caps = capabilities();
            QJsonObject modes = caps.value("defaults_by_mode").toObject();
            QJsonObject imgGen = modes.value("img_gen").toObject();
            imgGen.insert("width", 0);
            imgGen.insert("height", 0);
            modes.insert("img_gen", imgGen);
            caps.insert("defaults_by_mode", modes);
            return HttpResponse{200, json(caps)};
        });
        fixture.writeStatus(QJsonObject{{kKlein, row(kKlein, "image", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        const auto described = await<Description>([&](auto reply) { provider->describe(reply); });
        QVERIFY(described.ok());
        const OfferedModel *model = findModel(described.value(), "image.generate", kKlein);
        QVERIFY(model);
        QVERIFY(!model->defaults.contains("width"));
        QVERIFY(!model->defaults.contains("height"));
        QCOMPARE(model->defaults.value("steps").toInt(), 4);
    }

    void aPairedHostIsReadFromNetworkJsonWithItsOwnKey() {
        Fixture fixture;
        const QByteArray remoteKey = "studio-key-0123456789";
        writeFile(QDir(fixture.paths.configDir).filePath("remotes/studio.key"), remoteKey);
        // The share proxy serves https://<dns>/local-ai/<recipe>/... (docs/engine.md "Tailnet
        // sharing"), so the server's base keeps that path.
        fixture.server.on("GET", "/local-ai/" + kKlein.toLatin1() + "/sdcpp/v1/capabilities",
                          [remoteKey](const HttpRequest &request) {
                              if (request.headers.value("authorization") != "Bearer " + remoteKey)
                                  return HttpResponse{401, "{}"};
                              return HttpResponse{200, json(capabilities())};
                          });
        const QString dns = QStringLiteral("studio.tail1234.ts.net");
        auto remote = [&](const QString &recipe, bool paired, const QString &offline) {
            QJsonObject model = row(recipe, "image", "active",
                                    QString::fromLatin1(fixture.server.origin()) + "/local-ai/" + recipe + "/v1");
            model.insert("id", "studio/" + recipe);
            model.insert("host", "studio");
            model.insert("dns", dns);
            model.insert("paired", paired);
            model.insert("offline", offline);
            model.insert("edit", true);
            model.insert("input", QJsonArray{"text"});
            return model;
        };
        // network.json is rewritten only while the agents panel is open, so its unit can be
        // stale: a model started since says inactive. The server's own answer decides.
        QJsonObject started = remote(kKlein, true, "");
        started.insert("unit", "inactive");
        // The share proxy answers 502 when the model's port refuses: it is stopped.
        fixture.server.on("GET", "/local-ai/stopped-sdcpp/sdcpp/v1/capabilities",
                          [](const HttpRequest &) { return HttpResponse{502, ""}; });
        QJsonObject other = remote("other-sdcpp", true, "");
        other.insert("dns", "other.tail1234.ts.net");
        writeFile(QDir(fixture.paths.stateDir).filePath("network.json"),
                  json(QJsonObject{{"schema", 1},
                                   {"models", QJsonObject{
                                                  {"studio/" + kKlein, started},
                                                  {"studio/stopped-sdcpp", remote("stopped-sdcpp", true, "")},
                                                  {"studio/" + kZImage, remote(kZImage, true, "offline")},
                                                  {"studio/unpaired-sdcpp", remote("unpaired-sdcpp", false, "")},
                                                  {"other/other-sdcpp", other},
                                              }}}));
        ProviderInstance instance;
        instance.name = QStringLiteral("Studio box");
        instance.address = QStringLiteral("https://") + dns;
        auto provider = fixture.provider(instance);

        const auto described = await<Description>([&](auto reply) { provider->describe(reply); });
        QVERIFY(described.ok());
        QCOMPARE(described.value().offer("image.generate")->models.size(), 3);
        QCOMPARE(findModel(described.value(), "image.generate", kKlein)->status, ModelStatus::Ready);
        QCOMPARE(findModel(described.value(), "image.edit", kKlein)->defaults.value("steps").toInt(), 4);
        const OfferedModel *offline = findModel(described.value(), "image.generate", kZImage);
        QCOMPARE(offline->status, ModelStatus::Unavailable);
        QVERIFY(offline->reason.contains("offline"));
        const OfferedModel *stopped = findModel(described.value(), "image.generate", "stopped-sdcpp");
        QCOMPARE(stopped->status, ModelStatus::Unavailable);
        QVERIFY(stopped->hint.contains("on studio: omarchy-agent-local start stopped-sdcpp"));
    }

    void theDefaultInstancesOfPairedHostsServeTheirModels() {
        // No providers.json: the instances of spec 8.2's default, on state as a real machine
        // paired with a host has it.
        QTemporaryDir home;
        FakeHttpServer server;
        server.listen();
        const OmarchyPaths paths = test::writeOmarchyState(home.path(), QString::fromLatin1(server.origin()));
        test::serveStudio(server);
        const QList<ProviderInstance> instances = defaultProviderInstances(paths);
        QCOMPARE(instances.size(), 3);

        OmarchyProvider studio(instances.at(2), paths);
        const auto described = await<Description>([&](auto reply) { studio.describe(reply); });
        QVERIFY2(described.ok(), qPrintable(described.ok() ? QString() : described.error().message));
        QCOMPARE(described.value().offer("image.generate")->models.size(), 2);
        const OfferedModel *klein = findModel(described.value(), "image.generate", "flux2-klein-4b-sdcpp-cuda");
        QCOMPARE(klein->status, ModelStatus::Ready);
        QCOMPARE(klein->title, QStringLiteral("FLUX.2 Klein 4B"));
        QVERIFY(!klein->handle.contains("title")); // display only: not part of the handle (2.5)
        QCOMPARE(described.value().offer("image.edit")->models.size(), 1);
        QVERIFY(findModel(described.value(), "image.edit", "flux2-klein-4b-sdcpp-cuda"));
        // Its text model, with what it takes and how long an answer may be (network.json).
        const OfferedModel *qwen = findModel(described.value(), "text.generate", "qwen3.5-2b-mlx-4bit-tensorfold");
        QVERIFY(qwen);
        QCOMPARE(qwen->status, ModelStatus::Ready);
        QCOMPARE(qwen->title, QStringLiteral("Qwen3.5 2B"));
        QCOMPARE(qwen->handle, (QJsonObject{{"resource", "fugue/text-model"}, {"name", "qwen3.5-2b-mlx-4bit-tensorfold"}}));
        QCOMPARE(qwen->properties.value("input").toArray(), (QJsonArray{"text", "image"}));
        QCOMPARE(qwen->limits.value("max_tokens").toInt(), 8192);
        QVERIFY(!findModel(described.value(), "image.generate", "qwen3.5-2b-mlx-4bit-tensorfold"));

        // The offline host describes itself: its last-seen model, as unavailable and why.
        OmarchyProvider lab(instances.at(1), paths);
        const auto away = await<Description>([&](auto reply) { lab.describe(reply); });
        QVERIFY(away.ok());
        const OfferedModel *zimage = findModel(away.value(), "image.generate", "z-image-turbo-sdcpp-cuda");
        QCOMPARE(zimage->status, ModelStatus::Unavailable);
        QVERIFY(zimage->reason.contains("lab is offline"));
    }

    void aPairedHostWithNoModelSaysWhyNotThatItIsUnpaired() {
        Fixture fixture;
        writeFile(QDir(fixture.paths.configDir).filePath("remotes/studio.key"), "studio-key");
        auto network = [&](const QString &state) {
            writeFile(QDir(fixture.paths.stateDir).filePath("network.json"),
                      json(QJsonObject{{"schema", 1},
                                       {"hosts", QJsonObject{{"studio", QJsonObject{{"host", "studio"},
                                                                                    {"dns", "studio.tail1234.ts.net"},
                                                                                    {"paired", true},
                                                                                    {"state", state}}}}},
                                       {"models", QJsonObject{}}}));
        };
        ProviderInstance instance;
        instance.name = QStringLiteral("studio");
        instance.address = QStringLiteral("https://studio.tail1234.ts.net");
        auto provider = fixture.provider(instance);

        network("online");
        auto described = await<Description>([&](auto reply) { provider->describe(reply); });
        QVERIFY(!described.ok());
        QCOMPARE(described.errors().first().code, QStringLiteral("provider_unreachable"));
        QCOMPARE(described.errors().first().message, QStringLiteral("studio runs no model it shares with this computer."));
        QVERIFY(described.errors().first().hint.contains("omarchy-agent-local share"));

        network("offline");
        described = await<Description>([&](auto reply) { provider->describe(reply); });
        QCOMPARE(described.errors().first().message, QStringLiteral("studio is offline."));
    }

    // A remote host's models come from network.json; a listing finding it old runs the survey first.
    void aStaleNetworkJsonIsSurveyedBeforeItIsRead() {
        Fixture fixture;
        qint64 clock = 10 * 60 * 1000;
        const QString file = QDir(fixture.paths.stateDir).filePath("network.json");
        // The state of studio decides the message: "online" says it runs nothing shared, "offline" says so.
        const auto write = [&](const QString &state, qint64 updated) {
            writeFile(file, json(QJsonObject{{"schema", 1}, {"updated_ms", updated}, {"models", QJsonObject()},
                                             {"hosts", QJsonObject{{"studio", QJsonObject{{"paired", true}, {"state", state}}}}}}));
        };
        int surveys = 0;
        bool succeed = true;
        ProviderInstance instance;
        instance.name = QStringLiteral("studio");
        instance.address = QStringLiteral("https://studio.tail1234.ts.net");
        auto provider = fixture.provider(instance);
        provider->setClock([&] { return clock; });
        provider->setSurveyRunner([&](std::function<void(bool)> finished) {
            ++surveys;
            if (succeed)
                write("offline", clock);
            QTimer::singleShot(0, [finished = std::move(finished), ok = succeed] { finished(ok); });
        });
        const auto message = [&] {
            return await<Description>([&](auto reply) { provider->describe(reply); }).errors().first().message;
        };

        // 1. Stale: one survey, and its rows are used.
        write("online", 0);
        QCOMPARE(message(), QStringLiteral("studio is offline."));
        QCOMPARE(surveys, 1);

        // 4. Another listing in the same window does not survey again, though the file is old.
        write("online", 0);
        QCOMPARE(message(), QStringLiteral("studio runs no model it shares with this computer."));
        QCOMPARE(surveys, 1);

        // 2. A fresh file: no survey, even in a later window.
        clock += 10 * 60 * 1000;
        write("online", clock - 1000);
        QCOMPARE(message(), QStringLiteral("studio runs no model it shares with this computer."));
        QCOMPARE(surveys, 1);

        // 3. A failing survey: the old file serves.
        clock += 10 * 60 * 1000;
        write("online", 0);
        succeed = false;
        QCOMPARE(message(), QStringLiteral("studio runs no model it shares with this computer."));
        QCOMPARE(surveys, 2);
    }

    void anUnpairedHostSaysHowToPair() {
        Fixture fixture;
        ProviderInstance instance;
        instance.name = QStringLiteral("Studio box");
        instance.address = QStringLiteral("https://studio.tail1234.ts.net");
        auto provider = fixture.provider(instance);
        const auto described = await<Description>([&](auto reply) { provider->describe(reply); });
        QVERIFY(!described.ok());
        QCOMPARE(described.errors().first().code, QStringLiteral("provider_unreachable"));
        QVERIFY(described.errors().first().hint.contains("omarchy-agent-local pair studio"));
    }

    void generateWritesTheImageTheMomentTheJobFinishes() {
        Fixture fixture;
        fixture.runKlein();
        fixture.acceptJobs("job_1");
        const QJsonObject info{{"seed", "123456789012"}, {"width", 1024}, {"height", 768},
                               {"sample_params", QJsonObject{{"sample_steps", 4}}}};
        // After the completed answer the job is gone (410): the image must already be on disk.
        fixture.scriptJob("job_1", {job("queued"), sampling(2, 4, "PREVIEW"), completed("PNGDATA", info)});
        auto provider = fixture.provider();
        QList<JobStatus> stream;
        connect(provider.get(), &Provider::statusChanged, this,
                [&](const QString &, const JobStatus &status) { stream.append(status); });

        const JobRequest request = fixture.request(
            "image.generate", {{"prompt", "a lighthouse"}, {"negative_prompt", "blurry"}, {"width", 1024},
                               {"height", 768}, {"steps", 4}, {"guidance", 1.0}, {"seed", -1}});
        const auto submitted = await<QString>([&](auto reply) { provider->submit(request, reply); });
        QVERIFY2(submitted.ok(), qPrintable(submitted.errors().value(0).message));
        const QString id = submitted.value();

        const QJsonObject body = requestBody(fixture.server);
        QCOMPARE(body.value("prompt").toString(), QStringLiteral("a lighthouse"));
        QCOMPARE(body.value("negative_prompt").toString(), QStringLiteral("blurry"));
        QCOMPARE(body.value("width").toInt(), 1024);
        QCOMPARE(body.value("height").toInt(), 768);
        QCOMPARE(body.value("seed").toInt(), -1);
        QCOMPARE(body.value("sample_params").toObject().value("sample_steps").toInt(), 4);
        QCOMPARE(body.value("sample_params").toObject().value("guidance").toObject().value("txt_cfg").toDouble(), 1.0);
        QCOMPARE(body.value("batch_count").toInt(), 1);
        QCOMPARE(body.value("output_format").toString(), QStringLiteral("png"));
        QCOMPARE(body.value("preview").toString(), QStringLiteral("proj"));
        QVERIFY(!body.contains("init_image"));
        QCOMPARE(fixture.server.requestsTo("POST", "/sdcpp/v1/img_gen").first().headers.value("authorization"),
                 "Bearer " + kKey);

        QTRY_VERIFY(!stream.isEmpty() && stream.last().isTerminal());
        QCOMPARE(stream.last().state, QStringLiteral("done"));
        bool sawSampling = false;
        for (const JobStatus &status : stream)
            if (status.stage == QLatin1String("sampling")) {
                sawSampling = true;
                QCOMPARE(status.state, QStringLiteral("running"));
                QCOMPARE(status.progress, 0.5);
                QCOMPARE(status.preview, QByteArray("PREVIEW"));
            }
        QVERIFY(sawSampling);

        // A provider that kept polling would ask again within one poll interval and get
        // the 410; five intervals pass and it has not.
        QTest::qWait(5 * Fixture::pollMs);
        QCOMPARE(fixture.server.requestsTo("GET", "/sdcpp/v1/jobs/job_1").size(), 3);
        const auto result = await<JobResult>([&](auto reply) { provider->result(id, reply); });
        QVERIFY(result.ok());
        const QJsonObject image = result.value().outputs.value("image").toObject();
        QCOMPARE(image.value("path").toString(), QDir(request.outputDir).filePath("image.png"));
        QCOMPARE(image.value("format").toString(), QStringLiteral("png"));
        QCOMPARE(readAll(image.value("path").toString()), QByteArray("PNGDATA"));
        const QJsonObject used = result.value().used;
        QCOMPARE(used.value("seed").toInteger(), Q_INT64_C(123456789012));
        QCOMPARE(used.value("width").toInt(), 1024);
        QCOMPARE(used.value("height").toInt(), 768);
        QCOMPARE(used.value("steps").toInt(), 4);

        // The result is handed over once; the provider then forgets the job, so a
        // long-lived process does not keep every finished job.
        QVERIFY(!await<JobStatus>([&](auto reply) { provider->status(id, reply); }).ok());
        QVERIFY(!await<JobResult>([&](auto reply) { provider->result(id, reply); }).ok());
        QCOMPARE(used.value("engine").toString(), QStringLiteral("sdcpp"));
        QCOMPARE(used.value("model").toObject().value("name").toString(), kKlein);
    }

    void startAndReferenceImagesTravelAsBase64() {
        Fixture fixture;
        fixture.runKlein();
        fixture.acceptJobs("job_1");
        fixture.scriptJob("job_1", {});
        auto provider = fixture.provider();
        const QString start = fixture.writeInput("start.png", "START");
        const QString a = fixture.writeInput("a.png", "AAA");
        const QString b = fixture.writeInput("b.png", "BBB");

        auto generate = fixture.request("image.generate", {{"prompt", "redraw"}, {"strength", 0.6}},
                                        {{"image", QJsonObject{{"path", start}}}});
        QVERIFY(await<QString>([&](auto reply) { provider->submit(generate, reply); }).ok());
        QJsonObject body = requestBody(fixture.server);
        QCOMPARE(QByteArray::fromBase64(body.value("init_image").toString().toLatin1()), QByteArray("START"));
        QCOMPARE(body.value("strength").toDouble(), 0.6);

        auto edit = fixture.request("image.edit", {{"prompt", "make it night"}},
                                    {{"images", QJsonArray{QJsonObject{{"path", a}}, QJsonObject{{"path", b}}}}});
        edit.model = QJsonObject{{"resource", "fugue/image-model"}, {"name", kKlein}};
        QVERIFY(await<QString>([&](auto reply) { provider->submit(edit, reply); }).ok());
        body = requestBody(fixture.server);
        const QJsonArray refs = body.value("ref_images").toArray();
        QCOMPARE(refs.size(), 2);
        QCOMPARE(QByteArray::fromBase64(refs.at(0).toString().toLatin1()), QByteArray("AAA"));
        QCOMPARE(QByteArray::fromBase64(refs.at(1).toString().toLatin1()), QByteArray("BBB"));
        QVERIFY(!body.contains("init_image"));
    }

    // --- a mask (14.4) ---

    // The server says it takes one in its features (api.md "features_by_mode"): the model has the
    // `inputs` property with "mask", and a mask goes out as mask_image, one channel, as the file is.
    void aServerThatListsMaskImageTakesAMask() {
        Fixture fixture;
        fixture.server.on("GET", "/sdcpp/v1/capabilities", [](const HttpRequest &) {
            QJsonObject caps = capabilities();
            caps.insert("features_by_mode", QJsonObject{{"img_gen", QJsonObject{{"init_image", true}, {"mask_image", true}}}});
            return HttpResponse{200, json(caps)};
        });
        fixture.runKlein();
        fixture.acceptJobs("job_1");
        fixture.scriptJob("job_1", {});
        auto provider = fixture.provider();
        const auto described = await<Description>([&](auto reply) { provider->describe(reply); });
        QVERIFY(described.ok());
        const OfferedModel *klein = findModel(described.value(), "image.generate", kKlein);
        QVERIFY(klein);
        QCOMPARE(klein->properties.value("inputs").toArray(), (QJsonArray{"mask"}));

        const QString start = fixture.writeInput("start.png", "START");
        const QString mask = fixture.writeInput("mask.png", "MASK");
        auto generate = fixture.request("image.generate", {{"prompt", "redraw"}, {"strength", 0.6}},
                                        {{"image", QJsonObject{{"path", start}}}, {"mask", QJsonObject{{"path", mask}}}});
        QVERIFY(await<QString>([&](auto reply) { provider->submit(generate, reply); }).ok());
        const QJsonObject body = requestBody(fixture.server);
        QCOMPARE(QByteArray::fromBase64(body.value("init_image").toString().toLatin1()), QByteArray("START"));
        QCOMPARE(QByteArray::fromBase64(body.value("mask_image").toString().toLatin1()), QByteArray("MASK"));
    }

    // Without the feature (or with it off) the model offers no mask and a job with one is refused
    // before anything is posted: never a request the server would answer with a full redraw.
    void aServerWithoutMaskImageRefusesAMask() {
        for (const bool listed : {false, true}) {
            Fixture fixture;
            if (listed) { // present and false, and the deprecated mirror alone
                fixture.server.on("GET", "/sdcpp/v1/capabilities", [](const HttpRequest &) {
                    QJsonObject caps = capabilities();
                    caps.insert("features_by_mode", QJsonObject{{"img_gen", QJsonObject{{"init_image", true}, {"mask_image", false}}}});
                    caps.insert("features", QJsonObject{{"mask_image", true}}); // the mirror of another mode
                    return HttpResponse{200, json(caps)};
                });
            }
            fixture.runKlein();
            fixture.acceptJobs("job_1");
            auto provider = fixture.provider();
            const auto described = await<Description>([&](auto reply) { provider->describe(reply); });
            QVERIFY(described.ok());
            QVERIFY(!findModel(described.value(), "image.generate", kKlein)->properties.contains("inputs"));
            const QString start = fixture.writeInput("start.png", "START");
            const QString mask = fixture.writeInput("mask.png", "MASK");
            auto generate = fixture.request("image.generate", {{"prompt", "redraw"}},
                                            {{"image", QJsonObject{{"path", start}}}, {"mask", QJsonObject{{"path", mask}}}});
            const auto submitted = await<QString>([&](auto reply) { provider->submit(generate, reply); });
            QVERIFY(!submitted.ok());
            QCOMPARE(submitted.errors().first().code, QStringLiteral("mask_unsupported"));
            QVERIFY(fixture.server.requestsTo("POST", "/sdcpp/v1/img_gen").isEmpty());

            // The same job without a mask goes, and says nothing of one.
            auto plain = fixture.request("image.generate", {{"prompt", "redraw"}}, {{"image", QJsonObject{{"path", start}}}});
            QVERIFY(await<QString>([&](auto reply) { provider->submit(plain, reply); }).ok());
            QVERIFY(!requestBody(fixture.server).contains("mask_image"));
        }
    }

    // The deprecated top-level `features` is read when the mode-aware one is not there.
    void theDeprecatedFeaturesMirrorIsReadWhenThereIsNoModeAwareOne() {
        Fixture fixture;
        fixture.server.on("GET", "/sdcpp/v1/capabilities", [](const HttpRequest &) {
            QJsonObject caps = capabilities();
            caps.insert("features", QJsonObject{{"init_image", true}, {"mask_image", true}});
            return HttpResponse{200, json(caps)};
        });
        fixture.runKlein();
        auto provider = fixture.provider();
        const auto described = await<Description>([&](auto reply) { provider->describe(reply); });
        QCOMPARE(findModel(described.value(), "image.generate", kKlein)->properties.value("inputs").toArray(),
                 (QJsonArray{"mask"}));
    }

    void aMissingInputFileIsFileNotFound() {
        Fixture fixture;
        fixture.runKlein();
        auto provider = fixture.provider();
        auto edit = fixture.request("image.edit", {{"prompt", "x"}},
                                    {{"images", QJsonArray{QJsonObject{{"path", fixture.home.filePath("nope.png")}}}}});
        const auto submitted = await<QString>([&](auto reply) { provider->submit(edit, reply); });
        QVERIFY(!submitted.ok());
        QCOMPARE(submitted.errors().first().code, QStringLiteral("file_not_found"));
        QVERIFY(fixture.server.requestsTo("POST", "/sdcpp/v1/img_gen").isEmpty());
    }

    void aRequestedModelGoesToItsOwnServer() {
        Fixture fixture;
        FakeHttpServer other;
        QVERIFY(other.listen());
        other.on("GET", "/sdcpp/v1/capabilities",
                 [](const HttpRequest &) { return HttpResponse{200, json(capabilities())}; });
        other.on("POST", "/sdcpp/v1/img_gen", [](const HttpRequest &) {
            return HttpResponse{202, json(QJsonObject{{"id", "job_9"}, {"status", "queued"}})};
        });
        QJsonObject klein = row(kKlein, "image", "active", fixture.endpoint());
        klein.insert("edit", true);
        fixture.writeStatus(QJsonObject{
            {kKlein, klein},
            {kZImage, row(kZImage, "image", "active", QString::fromLatin1(other.origin()) + "/v1")}});
        auto provider = fixture.provider();
        auto request = fixture.request("image.generate", {{"prompt", "x"}});
        request.model = QJsonObject{{"resource", "fugue/image-model"}, {"name", kZImage}};
        const auto submitted = await<QString>([&](auto reply) { provider->submit(request, reply); });
        QVERIFY(submitted.ok());
        QCOMPARE(other.requestsTo("POST", "/sdcpp/v1/img_gen").size(), 1);
        QVERIFY(fixture.server.requestsTo("POST", "/sdcpp/v1/img_gen").isEmpty());
    }

    void aRequestedModelThatIsStoppedIsModelNotRunning() {
        Fixture fixture;
        fixture.writeStatus(QJsonObject{{kZImage, row(kZImage, "image", "inactive", fixture.endpoint())}});
        auto provider = fixture.provider();
        auto request = fixture.request("image.generate", {{"prompt", "x"}});
        request.model = QJsonObject{{"resource", "fugue/image-model"}, {"name", kZImage}};
        const auto submitted = await<QString>([&](auto reply) { provider->submit(request, reply); });
        QVERIFY(!submitted.ok());
        QCOMPARE(submitted.errors().first().code, QStringLiteral("model_not_running"));
        QVERIFY(submitted.errors().first().hint.contains("omarchy-agent-local start " + kZImage));
    }

    void aRefusedSubmissionSaysWhy() {
        Fixture fixture;
        fixture.runKlein();
        fixture.server.on("POST", "/sdcpp/v1/img_gen", [](const HttpRequest &) {
            return HttpResponse{400, "{\"error\":\"width must be a multiple of 16\"}"};
        });
        auto provider = fixture.provider();
        auto request = fixture.request("image.generate", {{"prompt", "x"}, {"width", 1000}});
        const auto submitted = await<QString>([&](auto reply) { provider->submit(request, reply); });
        QVERIFY(!submitted.ok());
        QCOMPARE(submitted.errors().first().code, QStringLiteral("node_failed"));
        QVERIFY(submitted.errors().first().message.contains("multiple of 16"));
    }

    void cancelKeepsFollowingUntilTheServerSaysCancelled() {
        Fixture fixture;
        fixture.runKlein();
        fixture.acceptJobs("job_1");
        // Cooperative cancel (api.md "POST /sdcpp/v1/jobs/{id}/cancel"): still generating once
        // after the request, then cancelled.
        auto cancelled = std::make_shared<bool>(false);
        auto afterCancel = std::make_shared<int>(0);
        fixture.server.on("GET", "/sdcpp/v1/jobs/job_1", [cancelled, afterCancel](const HttpRequest &) {
            if (!*cancelled)
                return HttpResponse{200, json(sampling(1, 4))};
            return HttpResponse{200, json(++*afterCancel < 2 ? sampling(2, 4)
                                                             : job("cancelled", {{"error", QJsonObject{{"code", "cancelled"}, {"message", "job cancelled by client"}}}}))};
        });
        fixture.server.on("POST", "/sdcpp/v1/jobs/job_1/cancel", [cancelled](const HttpRequest &) {
            *cancelled = true;
            QJsonObject answer = sampling(1, 4);
            answer.insert("cancel_requested", true);
            return HttpResponse{200, json(answer)};
        });
        auto provider = fixture.provider();
        QList<JobStatus> stream;
        connect(provider.get(), &Provider::statusChanged, this,
                [&](const QString &, const JobStatus &status) { stream.append(status); });
        auto request = fixture.request("image.generate", {{"prompt", "x"}});
        const QString id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
        QTRY_VERIFY(!stream.isEmpty() && stream.last().state == QLatin1String("running"));

        const auto asked = await<QString>([&](auto reply) { provider->cancel(id, reply); });
        QVERIFY(asked.ok());
        QCOMPARE(asked.value(), QStringLiteral("running"));
        QTRY_COMPARE(stream.last().state, QStringLiteral("cancelled"));
        QVERIFY(*afterCancel >= 2);
        QVERIFY(!await<JobResult>([&](auto reply) { provider->result(id, reply); }).ok());
    }

    void aFailedJobIsAnErrorAndOutOfMemoryIsItsOwnCode() {
        Fixture fixture;
        fixture.runKlein();
        fixture.acceptJobs("job_1");
        fixture.scriptJob("job_1", {job("failed", {{"error", QJsonObject{{"code", "generation_failed"},
                                                                         {"message", "CUDA error: out of memory"}}}})});
        auto provider = fixture.provider();
        auto request = fixture.request("image.generate", {{"prompt", "x"}});
        const QString id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
        JobStatus status;
        QTRY_VERIFY((status = await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value()).isTerminal());
        QCOMPARE(status.state, QStringLiteral("error"));
        QCOMPARE(status.error.code, QStringLiteral("out_of_memory"));
        QVERIFY(status.error.message.contains("out of memory"));
    }

    // A job with no result to take (failed or cancelled) is kept as long as the server
    // keeps its own finished jobs, 600 seconds (8.6), then forgotten.
    void aFinishedJobNobodyAsksAboutIsForgottenAfterTenMinutes() {
        Fixture fixture;
        fixture.runKlein();
        fixture.acceptJobs("job_1");
        fixture.scriptJob("job_1", {job("failed", {{"error", QJsonObject{{"code", "generation_failed"}, {"message", "no"}}}})});
        auto provider = fixture.provider();
        qint64 now = 1000;
        provider->setClock([&now] { return now; });
        const QString id = await<QString>([&](auto reply) { provider->submit(fixture.request("image.generate", {{"prompt", "x"}}), reply); }).value();
        QTRY_VERIFY(await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value().isTerminal());

        now += 599 * 1000;
        QVERIFY(await<JobStatus>([&](auto reply) { provider->status(id, reply); }).ok());
        now += 2 * 1000;
        QVERIFY(!await<JobStatus>([&](auto reply) { provider->status(id, reply); }).ok());
    }

    void aServerThatDiesDuringTheJobIsUnreachable() {
        Fixture fixture;
        fixture.runKlein();
        fixture.acceptJobs("job_1");
        auto provider = fixture.provider();
        auto request = fixture.request("image.generate", {{"prompt", "x"}});
        const QString id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
        fixture.server.close();
        JobStatus status;
        QTRY_VERIFY((status = await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value()).isTerminal());
        QCOMPARE(status.state, QStringLiteral("error"));
        QCOMPARE(status.error.code, QStringLiteral("provider_unreachable"));
    }

    void aJobTheServerDroppedIsAnError() {
        Fixture fixture;
        fixture.runKlein();
        fixture.acceptJobs("job_1");
        fixture.scriptJob("job_1", {});
        auto provider = fixture.provider();
        auto request = fixture.request("image.generate", {{"prompt", "x"}});
        const QString id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
        JobStatus status;
        QTRY_VERIFY((status = await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value()).isTerminal());
        QCOMPARE(status.state, QStringLiteral("error"));
        QCOMPARE(status.error.code, QStringLiteral("node_failed"));
    }

    // Text models (kind text) serve text.generate over their OpenAI-compatible API
    // (omarchy-local-ai runtimes' api = "openai").
    void describeOffersTextModelsForTextGenerate() {
        Fixture fixture;
        fixture.server.on("GET", "/v1/models", [](const HttpRequest &request) { return modelsList(request, kQwen); });
        fixture.writeStatus(QJsonObject{
            {kQwen, row(kQwen, "text", "active", fixture.endpoint())},
            {"nemotron-3.5-bolt-tensorfold", row("nemotron-3.5-bolt-tensorfold", "text", "inactive", fixture.endpoint())},
        });
        auto provider = fixture.provider();

        const auto described = await<Description>([&](auto reply) { provider->describe(reply); });
        QVERIFY(described.ok());
        QVERIFY(!described.value().offer("image.generate"));
        QCOMPARE(described.value().offer("text.generate")->models.size(), 2);
        const OfferedModel *ready = findModel(described.value(), "text.generate", kQwen);
        QCOMPARE(ready->status, ModelStatus::Ready);
        QCOMPARE(ready->handle, (QJsonObject{{"resource", "fugue/text-model"}, {"name", kQwen}}));
        // A local row does not say what it takes (agent_local.py model_record has no input).
        QVERIFY(!ready->properties.contains("input"));
        const OfferedModel *stopped = findModel(described.value(), "text.generate", "nemotron-3.5-bolt-tensorfold");
        QCOMPARE(stopped->status, ModelStatus::Unavailable);
        QVERIFY(stopped->hint.contains("omarchy-agent-local start nemotron-3.5-bolt-tensorfold"));
        QCOMPARE(fixture.server.requestsTo("GET", "/v1/models").size(), 1);
    }

    void aTextServerStillLoadingIsLoading() {
        Fixture fixture;
        fixture.server.on("GET", "/v1/models", [](const HttpRequest &) {
            return HttpResponse{503, "{\"error\":{\"message\":\"Loading model\",\"code\":503}}"};
        });
        fixture.writeStatus(QJsonObject{{kQwen, row(kQwen, "text", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        const auto described = await<Description>([&](auto reply) { provider->describe(reply); });
        QCOMPARE(findModel(described.value(), "text.generate", kQwen)->status, ModelStatus::Loading);
    }

    void aTextJobStreamsItsAnswer() {
        Fixture fixture;
        fixture.server.on("GET", "/v1/models", [](const HttpRequest &request) { return modelsList(request, kQwen); });
        fixture.server.on("POST", "/v1/chat/completions", [](const HttpRequest &) {
            return HttpResponse{200, streamed({"A red ", "fox at dusk"}, "The user wants a fox."), "text/event-stream"};
        });
        fixture.writeStatus(QJsonObject{{kQwen, row(kQwen, "text", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        auto request = fixture.request("text.generate", {{"system", "Be brief."}, {"prompt", "fox"}, {"seed", 7},
                                                         {"max_tokens", 200}, {"temperature", 0.5}});

        const auto submitted = await<QString>([&](auto reply) { provider->submit(request, reply); });
        QVERIFY2(submitted.ok(), qPrintable(submitted.ok() ? QString() : submitted.error().message));
        JobStatus status;
        QTRY_VERIFY((status = await<JobStatus>([&](auto reply) { provider->status(submitted.value(), reply); }).value()).isTerminal());
        QCOMPARE(status.state, QStringLiteral("done"));
        const auto result = await<JobResult>([&](auto reply) { provider->result(submitted.value(), reply); });
        QVERIFY(result.ok());
        QCOMPARE(result->outputs.value("text").toString(), QStringLiteral("A red fox at dusk"));
        QCOMPARE(result->used.value("model").toObject(), (QJsonObject{{"resource", "fugue/text-model"}, {"name", kQwen}}));
        QCOMPARE(result->used.value("seed").toInt(), 7);

        const auto posts = fixture.server.requestsTo("POST", "/v1/chat/completions");
        QCOMPARE(posts.size(), 1);
        QCOMPARE(posts.first().headers.value("authorization"), "Bearer " + kKey);
        const QJsonObject body = chatBody(fixture.server);
        QCOMPARE(body.value("model").toString(), kQwen); // the served name is the recipe id
        QCOMPARE(body.value("stream").toBool(), true);
        QCOMPARE(body.value("seed").toInt(), 7);
        QCOMPARE(body.value("max_tokens").toInt(), 200);
        QCOMPARE(body.value("temperature").toDouble(), 0.5);
        QCOMPARE(body.value("messages").toArray(),
                 (QJsonArray{QJsonObject{{"role", "system"}, {"content", "Be brief."}},
                             QJsonObject{{"role", "user"}, {"content", "fox"}}}));
    }

    void aTextJobWithNoSystemPromptSendsOnlyTheUsers() {
        Fixture fixture;
        fixture.server.on("GET", "/v1/models", [](const HttpRequest &request) { return modelsList(request, kQwen); });
        fixture.server.on("POST", "/v1/chat/completions", [](const HttpRequest &) {
            return HttpResponse{200, streamed({"ok"}), "text/event-stream"};
        });
        fixture.writeStatus(QJsonObject{{kQwen, row(kQwen, "text", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        auto request = fixture.request("text.generate", {{"prompt", "fox"}});
        const QString id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
        QTRY_VERIFY(await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value().isTerminal());
        const QJsonObject body = chatBody(fixture.server);
        QCOMPARE(body.value("messages").toArray(), (QJsonArray{QJsonObject{{"role", "user"}, {"content", "fox"}}}));
        // Unset: the server's own.
        QVERIFY(!body.contains("seed"));
        QVERIFY(!body.contains("max_tokens"));
        QVERIFY(!body.contains("temperature"));
        QVERIFY(!body.contains("chat_template_kwargs")); // thinking unsaid: the model's own way
    }

    // Thinking goes out as the chat template's switch (Qwen3 templates; llama.cpp, vLLM and
    // tensorfold take it). Not OpenAI's reasoning_effort: a strict server refuses "none".
    void thinkingCanBeTurnedOff() {
        Fixture fixture;
        fixture.server.on("GET", "/v1/models", [](const HttpRequest &request) { return modelsList(request, kQwen); });
        fixture.server.on("POST", "/v1/chat/completions", [](const HttpRequest &) {
            return HttpResponse{200, streamed({"ok"}), "text/event-stream"};
        });
        fixture.writeStatus(QJsonObject{{kQwen, row(kQwen, "text", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        for (const bool thinking : {false, true}) {
            auto request = fixture.request("text.generate", {{"prompt", "fox"}, {"thinking", thinking}});
            const QString id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
            QTRY_VERIFY(await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value().isTerminal());
            const QJsonObject body = chatBody(fixture.server);
            QCOMPARE(body.value("chat_template_kwargs").toObject(), (QJsonObject{{"enable_thinking", thinking}}));
            QVERIFY(!body.contains("reasoning_effort"));
        }
    }

    void aTextJobSendsItsImageAsADataUrl() {
        Fixture fixture;
        fixture.server.on("GET", "/v1/models", [](const HttpRequest &request) { return modelsList(request, kQwen); });
        fixture.server.on("POST", "/v1/chat/completions", [](const HttpRequest &) {
            return HttpResponse{200, streamed({"a fox"}), "text/event-stream"};
        });
        fixture.writeStatus(QJsonObject{{kQwen, row(kQwen, "text", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        const QByteArray png = "\x89PNG fake bytes";
        const QString path = fixture.writeInput("photo.png", png);
        auto request = fixture.request("text.generate", {{"prompt", "Describe it."}}, {{"image", QJsonObject{{"path", path}}}});
        const QString id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
        QTRY_VERIFY(await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value().isTerminal());
        const QJsonArray messages = chatBody(fixture.server).value("messages").toArray();
        QCOMPARE(messages.size(), 1);
        QCOMPARE(messages.first().toObject().value("content").toArray(),
                 (QJsonArray{QJsonObject{{"type", "text"}, {"text", "Describe it."}},
                             QJsonObject{{"type", "image_url"},
                                         {"image_url", QJsonObject{{"url", "data:image/png;base64," +
                                                                               QString::fromLatin1(png.toBase64())}}}}}));
    }

    void aServerThatDoesNotStreamStillAnswers() {
        Fixture fixture;
        fixture.server.on("GET", "/v1/models", [](const HttpRequest &request) { return modelsList(request, kQwen); });
        fixture.server.on("POST", "/v1/chat/completions", [](const HttpRequest &) {
            return HttpResponse{200, json(QJsonObject{{"choices", QJsonArray{QJsonObject{
                                                                       {"index", 0},
                                                                       {"message", QJsonObject{{"role", "assistant"}, {"content", "plain answer"}}},
                                                                       {"finish_reason", "stop"}}}}})};
        });
        fixture.writeStatus(QJsonObject{{kQwen, row(kQwen, "text", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        auto request = fixture.request("text.generate", {{"prompt", "fox"}});
        const QString id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
        QTRY_VERIFY(await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value().isTerminal());
        const auto result = await<JobResult>([&](auto reply) { provider->result(id, reply); });
        QVERIFY(result.ok());
        QCOMPARE(result->outputs.value("text").toString(), QStringLiteral("plain answer"));
    }

    void aRefusedTextJobSaysWhy() {
        Fixture fixture;
        fixture.server.on("GET", "/v1/models", [](const HttpRequest &request) { return modelsList(request, kQwen); });
        fixture.server.on("POST", "/v1/chat/completions", [](const HttpRequest &) {
            return HttpResponse{400, "{\"error\":{\"message\":\"the request exceeds the context size\",\"type\":\"exceed_context_size_error\"}}"};
        });
        fixture.writeStatus(QJsonObject{{kQwen, row(kQwen, "text", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        auto request = fixture.request("text.generate", {{"prompt", "fox"}});
        const QString id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
        JobStatus status;
        QTRY_VERIFY((status = await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value()).isTerminal());
        QCOMPARE(status.state, QStringLiteral("error"));
        QCOMPARE(status.error.code, QStringLiteral("node_failed"));
        QVERIFY2(status.error.message.contains("exceeds the context size"), qPrintable(status.error.message));
    }

    void cancellingATextJobStopsIt() {
        Fixture fixture;
        fixture.server.on("GET", "/v1/models", [](const HttpRequest &request) { return modelsList(request, kQwen); });
        fixture.server.on("POST", "/v1/chat/completions", [](const HttpRequest &) {
            HttpResponse working;
            working.hold = true;
            return working;
        });
        fixture.writeStatus(QJsonObject{{kQwen, row(kQwen, "text", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        auto request = fixture.request("text.generate", {{"prompt", "fox"}});
        const QString id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
        QTRY_COMPARE(fixture.server.requestsTo("POST", "/v1/chat/completions").size(), 1);
        QCOMPARE(await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value().state, QStringLiteral("running"));
        const auto cancelled = await<QString>([&](auto reply) { provider->cancel(id, reply); });
        QVERIFY(cancelled.ok());
        QCOMPARE(cancelled.value(), QStringLiteral("cancelled"));
        QCOMPARE(await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value().state, QStringLiteral("cancelled"));
    }

    // The answer so far is in the status as it comes (#837), and a cancel in the middle closes the request: the server sees it at once.
    void aTextJobsAnswerGrowsInItsStatusAndCancelEndsTheStream() {
        Fixture fixture;
        fixture.server.on("GET", "/v1/models", [](const HttpRequest &request) { return modelsList(request, kQwen); });
        fixture.server.on("POST", "/v1/chat/completions", [](const HttpRequest &) {
            HttpResponse open{200, {}, "text/event-stream"};
            open.stream = true;
            return open;
        });
        fixture.writeStatus(QJsonObject{{kQwen, row(kQwen, "text", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        QString text;
        connect(provider.get(), &Provider::statusChanged, this, [&text](const QString &, const JobStatus &status) { text = status.text; });
        const QString id = await<QString>([&](auto reply) { provider->submit(fixture.request("text.generate", {{"prompt", "fox"}}), reply); }).value();
        QTRY_COMPARE(fixture.server.openStreams(), 1);
        const QByteArray pieces = streamed({"A red ", "fox"});
        const qsizetype first = pieces.indexOf("fox");
        fixture.server.push(pieces.left(first)); // cut inside a line
        QTRY_COMPARE(text, QStringLiteral("A red "));
        fixture.server.push(pieces.mid(first, 40));
        fixture.server.push(pieces.mid(first + 40, pieces.indexOf("\n\n", first) + 2 - first - 40));
        QTRY_COMPARE(text, QStringLiteral("A red fox"));
        QCOMPARE(await<QString>([&](auto reply) { provider->cancel(id, reply); }).value(), QStringLiteral("cancelled"));
        QTRY_COMPARE(fixture.server.openStreams(), 0);
        QVERIFY(text.isEmpty()); // a job that ended has no text in progress
    }

    // The node says what the picture is (MediaHandle::format, from its bytes); the name may not.
    void aTextJobsImageTypeIsTheOneTheNodeSays() {
        Fixture fixture;
        fixture.server.on("GET", "/v1/models", [](const HttpRequest &request) { return modelsList(request, kQwen); });
        fixture.server.on("POST", "/v1/chat/completions", [](const HttpRequest &) {
            return HttpResponse{200, streamed({"a fox"}), "text/event-stream"};
        });
        fixture.writeStatus(QJsonObject{{kQwen, row(kQwen, "text", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        const QString path = fixture.writeInput("photo.jfif", "\xff\xd8 jpeg bytes");
        auto request = fixture.request("text.generate", {{"prompt", "Describe it."}},
                                       {{"image", QJsonObject{{"path", path}, {"format", "jpeg"}}}});
        const QString id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
        QTRY_VERIFY(await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value().isTerminal());
        const QString url = chatBody(fixture.server).value("messages").toArray().first().toObject().value("content")
                                .toArray().at(1).toObject().value("image_url").toObject().value("url").toString();
        QVERIFY2(url.startsWith("data:image/jpeg;base64,"), qPrintable(url.left(40)));
    }

    // A stream that ends without its finish ([DONE] or a finish_reason) was cut off: the server
    // died or the proxy dropped it. Half an answer is not an answer.
    void aStreamCutOffMidwayIsAnError() {
        Fixture fixture;
        fixture.server.on("GET", "/v1/models", [](const HttpRequest &request) { return modelsList(request, kQwen); });
        fixture.server.on("POST", "/v1/chat/completions", [](const HttpRequest &) {
            QByteArray cut = streamed({"A red ", "fox"});
            cut.truncate(cut.indexOf("fox") + 10); // inside the second piece's chunk, no finish
            cut.truncate(cut.lastIndexOf("data:"));
            return HttpResponse{200, cut, "text/event-stream"};
        });
        fixture.writeStatus(QJsonObject{{kQwen, row(kQwen, "text", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        auto request = fixture.request("text.generate", {{"prompt", "fox"}});
        const QString id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
        JobStatus status;
        QTRY_VERIFY((status = await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value()).isTerminal());
        QCOMPARE(status.state, QStringLiteral("error"));
        QCOMPARE(status.error.code, QStringLiteral("provider_unreachable"));
        QVERIFY2(status.error.message.contains("stopped in the middle"), qPrintable(status.error.message));
    }

    // The last line of a stream may have no line end.
    void theLastChunkCountsWithoutALineEnd() {
        Fixture fixture;
        fixture.server.on("GET", "/v1/models", [](const HttpRequest &request) { return modelsList(request, kQwen); });
        fixture.server.on("POST", "/v1/chat/completions", [](const HttpRequest &) {
            QByteArray body = streamed({"A red fox"});
            body.chop(QByteArray("data: [DONE]\n\n").size());
            return HttpResponse{200, body.trimmed(), "text/event-stream"}; // ends on the finish chunk
        });
        fixture.writeStatus(QJsonObject{{kQwen, row(kQwen, "text", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        auto request = fixture.request("text.generate", {{"prompt", "fox"}});
        const QString id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
        JobStatus status;
        QTRY_VERIFY((status = await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value()).isTerminal());
        QCOMPARE(status.state, QStringLiteral("done"));
        QCOMPARE(await<JobResult>([&](auto reply) { provider->result(id, reply); })->outputs.value("text").toString(),
                 QStringLiteral("A red fox"));
    }

    void aTextModelOutOfMemoryIsNotToldToMakeASmallerImage() {
        Fixture fixture;
        fixture.server.on("GET", "/v1/models", [](const HttpRequest &request) { return modelsList(request, kQwen); });
        fixture.server.on("POST", "/v1/chat/completions", [](const HttpRequest &) {
            return HttpResponse{500, "{\"error\":{\"message\":\"CUDA error: out of memory\"}}"};
        });
        fixture.writeStatus(QJsonObject{{kQwen, row(kQwen, "text", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        auto request = fixture.request("text.generate", {{"prompt", "fox"}});
        const QString id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
        JobStatus status;
        QTRY_VERIFY((status = await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value()).isTerminal());
        QCOMPARE(status.error.code, QStringLiteral("out_of_memory"));
        QVERIFY2(!status.error.hint.contains("image"), qPrintable(status.error.hint));
    }

    // --- video (video.generate, sd-server vid_gen) and music (audio.generate, ace-server) ---

    void videoAndMusicRowsAreOfferedAsTheirOwnCapabilities() {
        Fixture fixture;
        fixture.server.on("GET", "/sdcpp/v1/capabilities", [](const HttpRequest &) {
            QJsonObject caps = capabilities();
            caps.insert("supported_modes", QJsonArray{"vid_gen"});
            caps.insert("defaults_by_mode",
                        QJsonObject{{"vid_gen", QJsonObject{{"width", 832}, {"height", 480}, {"fps", 16},
                                                            {"sample_params", QJsonObject{{"sample_steps", 4}}}}}});
            return HttpResponse{200, json(caps)};
        });
        fixture.server.on("GET", "/health", [](const HttpRequest &) { return HttpResponse{200, "{\"status\":\"ok\"}"}; });
        fixture.writeStatus(QJsonObject{{kVideoModel, row(kVideoModel, "video", "active", fixture.endpoint())},
                                        {kMusicModel, row(kMusicModel, "music", "active", fixture.endpoint())},
                                        {kKlein, row(kKlein, "image", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        const auto described = await<Description>([&](auto reply) { provider->describe(reply); });
        QVERIFY(described.ok());

        const OfferedModel *video = findModel(described.value(), "video.generate", kVideoModel);
        QVERIFY(video);
        QCOMPARE(video->handle.value("resource").toString(), QStringLiteral("fugue/video-model"));
        QCOMPARE(video->status, ModelStatus::Ready);
        QCOMPARE(video->defaults.value("width").toInt(), 832);
        QCOMPARE(video->defaults.value("fps").toInt(), 16);
        QCOMPARE(video->defaults.value("steps").toInt(), 4);

        const OfferedModel *music = findModel(described.value(), "audio.generate", kMusicModel);
        QVERIFY(music);
        QCOMPARE(music->handle.value("resource").toString(), QStringLiteral("fugue/music-model"));
        QCOMPARE(music->status, ModelStatus::Ready);
        QCOMPARE(music->limits.value("max_duration").toInt(), 600);

        // Neither is an image model, and the image model is neither.
        QVERIFY(!findModel(described.value(), "image.generate", kVideoModel));
        QVERIFY(!findModel(described.value(), "audio.generate", kVideoModel));
    }

    // What MiniMax H3's server reported on the DGX (identifiers and paths removed): only vid_gen,
    // though the model family has image variants. A model is offered for the modes its server
    // lists, so this one stays a video model.
    void aVideoOnlyServerOffersNoImageCapability() {
        Fixture fixture;
        fixture.server.on("GET", "/sdcpp/v1/capabilities", [](const HttpRequest &) {
            QJsonObject caps = capabilities();
            caps.insert("supported_modes", QJsonArray{"vid_gen"});
            caps.insert("current_mode", "vid_gen");
            caps.insert("features_by_mode",
                        QJsonObject{{"vid_gen", QJsonObject{{"init_image", true}, {"end_image", true},
                                                            {"ref_images", true}}}});
            caps.insert("defaults_by_mode", QJsonObject{{"vid_gen", QJsonObject{{"sample_params", QJsonObject{{"sample_steps", 4}}}}}});
            return HttpResponse{200, json(caps)};
        });
        fixture.writeStatus(QJsonObject{{kVideoModel, row(kVideoModel, "video", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        const auto described = await<Description>([&](auto reply) { provider->describe(reply); });
        QVERIFY(described.ok());
        QVERIFY(findModel(described.value(), "video.generate", kVideoModel));
        QVERIFY(!findModel(described.value(), "image.generate", kVideoModel));
        QVERIFY(!findModel(described.value(), "image.edit", kVideoModel));
    }

    // A server that serves img_gen and vid_gen offers its model for both, whichever kind its row
    // has; reference images (features_by_mode.img_gen.ref_images) make it an edit model.
    void aModelIsOfferedForEveryModeItsServerServes() {
        Fixture fixture;
        fixture.server.on("GET", "/sdcpp/v1/capabilities", [](const HttpRequest &) {
            QJsonObject caps = capabilities();
            caps.insert("supported_modes", QJsonArray{"img_gen", "vid_gen"});
            caps.insert("features_by_mode", QJsonObject{{"img_gen", QJsonObject{{"init_image", true}, {"ref_images", true}}},
                                                        {"vid_gen", QJsonObject{{"init_image", true}}}});
            caps.insert("defaults_by_mode",
                        QJsonObject{{"img_gen", QJsonObject{{"width", 1024}, {"height", 1024}}},
                                    {"vid_gen", QJsonObject{{"width", 832}, {"height", 480}, {"fps", 24}}}});
            return HttpResponse{200, json(caps)};
        });
        fixture.acceptJobs("img_1");
        fixture.writeStatus(QJsonObject{{kVideoModel, row(kVideoModel, "video", "active", fixture.endpoint())},
                                        {kKlein, row(kKlein, "image", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        const auto described = await<Description>([&](auto reply) { provider->describe(reply); });
        QVERIFY(described.ok());

        const OfferedModel *video = findModel(described.value(), "video.generate", kVideoModel);
        QVERIFY(video);
        QCOMPARE(video->handle.value("resource").toString(), QStringLiteral("fugue/video-model"));
        QCOMPARE(video->defaults.value("width").toInt(), 832);
        const OfferedModel *image = findModel(described.value(), "image.generate", kVideoModel);
        QVERIFY(image);
        QCOMPARE(image->handle.value("resource").toString(), QStringLiteral("fugue/image-model"));
        QCOMPARE(image->defaults.value("width").toInt(), 1024);
        QVERIFY(findModel(described.value(), "image.edit", kVideoModel));
        // The image row that serves vid_gen is a video model too; it is not an edit model (its
        // row says edit is false and it has no ref_images of its own: the row decides).
        QVERIFY(findModel(described.value(), "video.generate", kKlein));
        QVERIFY(findModel(described.value(), "image.generate", kKlein));
        QVERIFY(!findModel(described.value(), "image.edit", kKlein));

        // A job for the image capability goes to img_gen with that model.
        JobRequest request = fixture.request("image.generate", {{"prompt", "a cat"}});
        request.model = image->handle;
        const auto submitted = await<QString>([&](auto reply) { provider->submit(request, reply); });
        QVERIFY2(submitted.ok(), "submit failed");
        QCOMPARE(fixture.server.requestsTo("POST", "/sdcpp/v1/img_gen").size(), 1);
        QCOMPARE(fixture.server.requestsTo("POST", "/sdcpp/v1/vid_gen").size(), 0);
    }

    // An edit job for a video row's image mode sends the reference images to img_gen, never to vid_gen.
    void anEditJobOnAVideoRowGoesToImgGenWithReferenceImages() {
        Fixture fixture;
        fixture.server.on("GET", "/sdcpp/v1/capabilities", [](const HttpRequest &) {
            QJsonObject caps = capabilities();
            caps.insert("supported_modes", QJsonArray{"img_gen", "vid_gen"});
            caps.insert("features_by_mode", QJsonObject{{"img_gen", QJsonObject{{"ref_images", true}}}});
            return HttpResponse{200, json(caps)};
        });
        fixture.acceptJobs("img_1");
        fixture.writeStatus(QJsonObject{{kVideoModel, row(kVideoModel, "video", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        const auto described = await<Description>([&](auto reply) { provider->describe(reply); });
        QVERIFY(described.ok());
        const OfferedModel *model = findModel(described.value(), "image.edit", kVideoModel);
        QVERIFY(model);
        const QString a = fixture.writeInput("a.png", "AAA");
        auto edit = fixture.request("image.edit", {{"prompt", "make it night"}},
                                    {{"images", QJsonArray{QJsonObject{{"path", a}}}}});
        edit.model = model->handle;
        QVERIFY(await<QString>([&](auto reply) { provider->submit(edit, reply); }).ok());
        QCOMPARE(fixture.server.requestsTo("POST", "/sdcpp/v1/vid_gen").size(), 0);
        QCOMPARE(requestBody(fixture.server).value("ref_images").toArray().size(), 1);
    }

    // img_gen without ref_images: a generate model, not an edit model.
    void aVideoRowServingImgGenWithoutReferenceImagesIsNoEditModel() {
        Fixture fixture;
        fixture.server.on("GET", "/sdcpp/v1/capabilities", [](const HttpRequest &) {
            QJsonObject caps = capabilities();
            caps.insert("supported_modes", QJsonArray{"img_gen", "vid_gen"});
            return HttpResponse{200, json(caps)};
        });
        fixture.writeStatus(QJsonObject{{kVideoModel, row(kVideoModel, "video", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        const auto described = await<Description>([&](auto reply) { provider->describe(reply); });
        QVERIFY(described.ok());
        QVERIFY(findModel(described.value(), "image.generate", kVideoModel));
        QVERIFY(!findModel(described.value(), "image.edit", kVideoModel));
    }

    // sd-server lists its LoRA folder with its subfolders, each by its path in the folder (runtime.cpp refresh_lora_cache).
    static void serveLoras(Fixture &fixture) {
        fixture.server.on("GET", "/sdcpp/v1/capabilities", [](const HttpRequest &) {
            QJsonObject caps = capabilities();
            caps.insert("loras", QJsonArray{QJsonObject{{"name", "turbo"}, {"path", "turbo.safetensors"}},
                                            QJsonObject{{"name", "orbit"}, {"path", "extra/orbit.safetensors"}}});
            return HttpResponse{200, json(caps)};
        });
    }

    // A job that picks no LoRA sends the server's own, the ones at the top of its folder (8.7): MiniMax H3's few-step LoRA,
    // never one a person put in a subfolder. Both frames go along.
    void aVideoJobSendsTheServersOwnLorasAndBothFramesAndKeepsTheClipAsAFile() {
        Fixture fixture;
        serveLoras(fixture);
        const QByteArray webm = "\x1a\x45\xdf\xa3 pretend webm";
        fixture.server.on("POST", "/sdcpp/v1/vid_gen", [](const HttpRequest &) {
            return HttpResponse{202, json(QJsonObject{{"id", "vid_1"}, {"kind", "vid_gen"}, {"status", "queued"}})};
        });
        fixture.server.on("GET", "/sdcpp/v1/jobs/vid_1", [webm](const HttpRequest &) {
            return HttpResponse{200, json(job("completed",
                                              {{"result", QJsonObject{{"output_format", "webm"}, {"mime_type", "video/webm"},
                                                                      {"fps", 24}, {"frame_count", 53},
                                                                      {"b64_json", QString::fromLatin1(webm.toBase64())}}}}))};
        });
        fixture.writeStatus(QJsonObject{{kVideoModel, row(kVideoModel, "video", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        const QString frame = fixture.writeInput("frame.png", "first frame bytes");
        const QString last = fixture.writeInput("last.png", "last frame bytes");
        auto request = fixture.request("video.generate",
                                       {{"prompt", "a fox runs"}, {"negative_prompt", "blur"}, {"width", 864}, {"height", 480},
                                        {"video_frames", 48}, {"fps", 24}, {"steps", 4}, {"guidance", 1.5}, {"seed", 9}},
                                       {{"image", QJsonObject{{"path", frame}}}, {"end_image", QJsonObject{{"path", last}}}});
        const QString id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
        JobStatus status;
        QTRY_VERIFY((status = await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value()).isTerminal());
        QCOMPARE(status.state, QStringLiteral("done"));

        const QJsonObject body = QJsonDocument::fromJson(fixture.server.requestsTo("POST", "/sdcpp/v1/vid_gen").first().body).object();
        QCOMPARE(body.value("prompt").toString(), QStringLiteral("a fox runs"));
        QCOMPARE(body.value("negative_prompt").toString(), QStringLiteral("blur"));
        QCOMPARE(body.value("width").toInt(), 864);
        QCOMPARE(body.value("video_frames").toInt(), 48);
        QCOMPARE(body.value("fps").toInt(), 24);
        QCOMPARE(body.value("seed").toInt(), 9);
        QCOMPARE(body.value("output_format").toString(), QStringLiteral("webm"));
        QCOMPARE(body.value("vae_tiling_params").toObject().value("enabled").toBool(), true);
        QCOMPARE(body.value("sample_params").toObject().value("sample_steps").toInt(), 4);
        QCOMPARE(body.value("sample_params").toObject().value("guidance").toObject().value("txt_cfg").toDouble(), 1.5);
        QCOMPARE(body.value("init_image").toString(), QString::fromLatin1(QByteArray("first frame bytes").toBase64()));
        QCOMPARE(body.value("end_image").toString(), QString::fromLatin1(QByteArray("last frame bytes").toBase64()));
        QCOMPARE(body.value("lora").toArray(), (QJsonArray{QJsonObject{{"path", "turbo.safetensors"}, {"multiplier", 1.0}}}));

        const auto result = await<JobResult>([&](auto reply) { provider->result(id, reply); });
        QVERIFY(result.ok());
        const QJsonObject video = result->outputs.value("video").toObject();
        QCOMPARE(video.value("format").toString(), QStringLiteral("webm"));
        QCOMPARE(readAll(video.value("path").toString()), webm);
        QCOMPARE(result->used.value("seed").toInt(), 9);
        QCOMPARE(result->used.value("frames").toInt(), 53);
        QCOMPARE(result->used.value("engine").toString(), QStringLiteral("sdcpp"));
    }

    // Every listed LoRA is a model of video.lora, named by its path. Picked rows go exactly, each at its strength, and
    // rows that are all off send none; a LoRA the server does not list is refused on its row before anything is sent.
    void aVideoJobSendsItsRowsExactlyAndAnUnlistedLoraIsRefused() {
        Fixture fixture;
        serveLoras(fixture);
        fixture.server.on("POST", "/sdcpp/v1/vid_gen", [](const HttpRequest &) {
            return HttpResponse{202, json(QJsonObject{{"id", "vid_1"}, {"kind", "vid_gen"}, {"status", "queued"}})};
        });
        fixture.writeStatus(QJsonObject{{kVideoModel, row(kVideoModel, "video", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        const auto described = await<Description>([&](auto reply) { provider->describe(reply); });
        QVERIFY(described.ok());
        const OfferedModel *orbit = findModel(described.value(), "video.lora", "extra/orbit.safetensors");
        QVERIFY(orbit && findModel(described.value(), "video.lora", "turbo.safetensors"));
        QCOMPARE(orbit->handle.value("resource").toString(), QStringLiteral("fugue/video-lora"));
        QCOMPARE(orbit->properties.value("model").toString(), kVideoModel);
        QVERIFY(!findModel(described.value(), "video.generate", "turbo.safetensors"));

        const auto sent = [&](const QJsonArray &rows) {
            const auto id = await<QString>([&](auto reply) {
                provider->submit(fixture.request("video.generate", {{"prompt", "x"}, {"loras", rows}}), reply);
            });
            return id.ok() ? QJsonDocument::fromJson(fixture.server.requestsTo("POST", "/sdcpp/v1/vid_gen").last().body).object()
                           : QJsonObject{{"refused", id.error().toJson()}};
        };
        QCOMPARE(sent({QJsonObject{{"name", "extra/orbit.safetensors"}, {"strength", 0.8}, {"input", "lora_2"}},
                       QJsonObject{{"name", "turbo.safetensors"}, {"strength", 1.0}, {"input", "lora_3"}}})
                     .value("lora")
                     .toArray(),
                 (QJsonArray{QJsonObject{{"path", "extra/orbit.safetensors"}, {"multiplier", 0.8}},
                             QJsonObject{{"path", "turbo.safetensors"}, {"multiplier", 1.0}}}));
        QVERIFY(!sent(QJsonArray{}).contains("lora"));

        const qsizetype posts = fixture.server.requestsTo("POST", "/sdcpp/v1/vid_gen").size();
        const Error refused = Error::fromJson(sent({QJsonObject{{"name", "gone.safetensors"}, {"strength", 1.0}, {"input", "lora_1"}}})
                                                  .value("refused")
                                                  .toObject());
        QCOMPARE(refused.code, QStringLiteral("model_missing"));
        QCOMPARE(refused.input, QStringLiteral("lora_1"));
        QVERIFY(refused.message.contains("gone.safetensors"));
        QCOMPARE(refused.valid, (QJsonArray{"turbo.safetensors", "extra/orbit.safetensors"}));
        QCOMPARE(fixture.server.requestsTo("POST", "/sdcpp/v1/vid_gen").size(), posts);
    }

    void aVideoJobWithoutFirstFrameOrLorasSendsNeither() {
        Fixture fixture;
        fixture.server.on("POST", "/sdcpp/v1/vid_gen", [](const HttpRequest &) {
            return HttpResponse{400, json(QJsonObject{{"error", "this model needs a first frame"}})};
        });
        fixture.writeStatus(QJsonObject{{kVideoModel, row(kVideoModel, "video", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        auto request = fixture.request("video.generate", {{"prompt", "a fox runs"}});
        const auto refused = await<QString>([&](auto reply) { provider->submit(request, reply); });
        QVERIFY(!refused.ok());
        QVERIFY2(refused.error().message.contains("needs a first frame"), qPrintable(refused.error().message));
        const QJsonObject body = QJsonDocument::fromJson(fixture.server.requestsTo("POST", "/sdcpp/v1/vid_gen").first().body).object();
        QVERIFY(!body.contains("init_image"));
        QVERIFY(!body.contains("lora"));
    }

    // ace-server's two jobs in turn (Fantasi's makeSong): /lm writes the song, /synth renders it
    // as it was written, and the first part of the multipart answer is the song.
    void aSongIsWrittenThenRenderedAndItsFirstPartIsTheAudio() {
        Fixture fixture;
        fixture.server.on("GET", "/health", [](const HttpRequest &) { return HttpResponse{200, "{\"status\":\"ok\"}"}; });
        fixture.server.on("POST", "/lm", [](const HttpRequest &) { return HttpResponse{200, "{\"id\":\"1\"}"}; });
        fixture.server.on("GET", "/job?id=1", [](const HttpRequest &) { return HttpResponse{200, "{\"status\":\"done\"}"}; });
        const QJsonObject written{{"caption", "a calm piano piece"}, {"lyrics", "[Verse]\nla la"}, {"bpm", 80}, {"seed", 4242},
                                  {"audio_codes", "1,2,3"}};
        fixture.server.on("GET", "/job?id=1&result=1", [written](const HttpRequest &) {
            return HttpResponse{200, QJsonDocument(QJsonArray{written}).toJson(QJsonDocument::Compact)};
        });
        fixture.server.on("POST", "/synth", [](const HttpRequest &) { return HttpResponse{200, "{\"id\":\"2\"}"}; });
        fixture.server.on("GET", "/job?id=2", [](const HttpRequest &) { return HttpResponse{200, "{\"status\":\"done\"}"}; });
        const QByteArray mp3 = "ID3 pretend mp3 \r\n bytes";
        fixture.server.on("GET", "/job?id=2&result=1", [mp3](const HttpRequest &) {
            return HttpResponse{200,
                                "--B7\r\nContent-Type: audio/mpeg\r\n\r\n" + mp3 + "\r\n--B7\r\nContent-Type: application/octet-stream\r\n\r\nLATENT\r\n--B7--\r\n",
                                "multipart/mixed; boundary=B7"};
        });
        fixture.writeStatus(QJsonObject{{kMusicModel, row(kMusicModel, "music", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        auto request = fixture.request("audio.generate", {{"prompt", "a calm piano piece"}, {"lyrics", ""}, {"duration", 40},
                                                          {"language", "en"}, {"seed", 4242}});
        const QString id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
        JobStatus status;
        QTRY_VERIFY((status = await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value()).isTerminal());
        QCOMPARE(status.state, QStringLiteral("done"));

        const QJsonObject lm = QJsonDocument::fromJson(fixture.server.requestsTo("POST", "/lm").first().body).object();
        QCOMPARE(lm.value("caption").toString(), QStringLiteral("a calm piano piece"));
        QCOMPARE(lm.value("lyrics").toString(), QString());
        QCOMPARE(lm.value("duration").toInt(), 40);
        QCOMPARE(lm.value("vocal_language").toString(), QStringLiteral("en"));
        QCOMPARE(lm.value("seed").toInt(), 4242);
        QJsonObject sent = QJsonDocument::fromJson(fixture.server.requestsTo("POST", "/synth").first().body).object();
        QCOMPARE(sent.take("output_format").toString(), QStringLiteral("mp3"));
        QCOMPARE(sent, written);

        const auto result = await<JobResult>([&](auto reply) { provider->result(id, reply); });
        QVERIFY(result.ok());
        QCOMPARE(readAll(result->outputs.value("audio").toObject().value("path").toString()), mp3);
        QCOMPARE(result->outputs.value("lyrics").toString(), QStringLiteral("[Verse]\nla la"));
        QCOMPARE(result->used.value("seed").toInt(), 4242);
    }

    // Remix Song and Repaint Song: one /synth job with the request and the audio as a multipart form
    // (the parts ace-server reads: `request` and `audio`); the LM job is skipped.
    void aSongRemixGoesStraightToSynthAsAMultipartWithTheSourceAudio() {
        Fixture fixture;
        fixture.server.on("GET", "/health", [](const HttpRequest &) { return HttpResponse{200, "{\"status\":\"ok\"}"}; });
        fixture.server.on("POST", "/synth", [](const HttpRequest &) { return HttpResponse{200, "{\"id\":\"7\"}"}; });
        fixture.server.on("GET", "/job?id=7", [](const HttpRequest &) { return HttpResponse{200, "{\"status\":\"done\"}"}; });
        const QByteArray mp3 = "ID3 remixed bytes";
        fixture.server.on("GET", "/job?id=7&result=1", [mp3](const HttpRequest &) {
            return HttpResponse{200, "--B9\r\nContent-Type: audio/mpeg\r\n\r\n" + mp3 + "\r\n--B9\r\nContent-Type: application/octet-stream\r\n\r\nLATENT\r\n--B9--\r\n",
                                "multipart/mixed; boundary=B9"};
        });
        fixture.writeStatus(QJsonObject{{kMusicModel, row(kMusicModel, "music", "active", fixture.endpoint())}});
        const QString source = fixture.writeInput("source.mp3", "SOURCE-AUDIO-BYTES");
        auto provider = fixture.provider();
        auto request = fixture.request("audio.generate", {{"prompt", "jazz"}, {"lyrics", "[Instrumental]"}, {"task", "repaint"},
                                                          {"start", 1.5}, {"end", 6.0}, {"seed", 5}},
                                         QJsonObject{{"audio", QJsonObject{{"path", source}}}});
        const QString id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
        JobStatus status;
        QTRY_VERIFY((status = await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value()).isTerminal());
        QCOMPARE(status.state, QStringLiteral("done"));

        QVERIFY(fixture.server.requestsTo("POST", "/lm").isEmpty());
        const HttpRequest sent = fixture.server.requestsTo("POST", "/synth").first();
        QVERIFY(sent.headers.value("content-type").startsWith("multipart/form-data; boundary="));
        QVERIFY(sent.body.contains("name=\"request\""));
        QVERIFY(sent.body.contains("name=\"audio\""));
        QVERIFY(sent.body.contains("SOURCE-AUDIO-BYTES"));
        QVERIFY(sent.body.contains("\"task_type\":\"repaint\""));
        QVERIFY(sent.body.contains("\"repainting_start\":1.5"));
        QVERIFY(sent.body.contains("\"repainting_end\":6"));
        QVERIFY(sent.body.contains("\"output_format\":\"mp3\""));
        const auto result = await<JobResult>([&](auto reply) { provider->result(id, reply); });
        QVERIFY(result.ok());
        QCOMPARE(readAll(result->outputs.value("audio").toObject().value("path").toString()), mp3);
        QCOMPARE(result->used.value("seed").toInt(), 5);
    }

    // Extend Song (#255) is a repaint whose region lies outside the song: a negative start (before) or an end beyond
    // its length (after) go to /synth as the server's own repainting_start and repainting_end.
    void anExtendSendsARegionOutsideTheSong() {
        Fixture fixture;
        fixture.server.on("GET", "/health", [](const HttpRequest &) { return HttpResponse{200, "{\"status\":\"ok\"}"}; });
        fixture.server.on("POST", "/synth", [](const HttpRequest &) { return HttpResponse{200, "{\"id\":\"7\"}"}; });
        fixture.server.on("GET", "/job?id=7", [](const HttpRequest &) { return HttpResponse{200, "{\"status\":\"done\"}"}; });
        fixture.server.on("GET", "/job?id=7&result=1", [](const HttpRequest &) {
            return HttpResponse{200, "--B9\r\nContent-Type: audio/mpeg\r\n\r\nID3 longer\r\n--B9--\r\n", "multipart/mixed; boundary=B9"};
        });
        fixture.writeStatus(QJsonObject{{kMusicModel, row(kMusicModel, "music", "active", fixture.endpoint())}});
        const QString source = fixture.writeInput("source.mp3", "SOURCE-AUDIO-BYTES");
        auto provider = fixture.provider();
        for (const auto &[start, end] : {std::pair{-6.0, 0.0}, std::pair{30.0, 42.5}}) {
            auto request = fixture.request("audio.generate", {{"prompt", "outro"}, {"lyrics", "[Instrumental]"}, {"task", "repaint"},
                                                              {"start", start}, {"end", end}},
                                             QJsonObject{{"audio", QJsonObject{{"path", source}}}});
            const QString id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
            JobStatus status;
            QTRY_VERIFY((status = await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value()).isTerminal());
            QCOMPARE(status.state, QStringLiteral("done"));
        }
        const QList<HttpRequest> sent = fixture.server.requestsTo("POST", "/synth");
        QCOMPARE(sent.size(), 2);
        QVERIFY(sent.at(0).body.contains("\"repainting_start\":-6"));
        QVERIFY(sent.at(0).body.contains("\"repainting_end\":0"));
        QVERIFY(sent.at(1).body.contains("\"repainting_start\":30"));
        QVERIFY(sent.at(1).body.contains("\"repainting_end\":42.5"));
    }

    // Describe Song (#254): one /understand job (multipart with the song as `audio`), no /lm and no /synth; the answer
    // is the first part, a JSON array of one request, read into caption, lyrics, tempo, key, time signature, language.
    void aSongIsUnderstoodWithOneJobAndAnswersInText() {
        Fixture fixture;
        fixture.server.on("GET", "/health", [](const HttpRequest &) { return HttpResponse{200, "{\"status\":\"ok\"}"}; });
        fixture.server.on("POST", "/understand", [](const HttpRequest &) { return HttpResponse{200, "{\"id\":\"5\"}"}; });
        fixture.server.on("GET", "/job?id=5", [](const HttpRequest &) { return HttpResponse{200, "{\"status\":\"done\"}"}; });
        const QJsonObject heard{{"caption", "a calm piano piece"}, {"lyrics", "[Verse]\nla la"}, {"bpm", 84}, {"keyscale", "C major"},
                                {"timesignature", "4"}, {"vocal_language", "en"}, {"task_type", "text2music"}};
        fixture.server.on("GET", "/job?id=5&result=1", [heard](const HttpRequest &) {
            return HttpResponse{200,
                                "--B3\r\nContent-Type: application/json\r\n\r\n" + QJsonDocument(QJsonArray{heard}).toJson(QJsonDocument::Compact) +
                                    "\r\n--B3\r\nContent-Type: application/octet-stream\r\n\r\nLATENT\r\n--B3--\r\n",
                                "multipart/mixed; boundary=B3"};
        });
        fixture.writeStatus(QJsonObject{{kMusicModel, row(kMusicModel, "music", "active", fixture.endpoint())}});
        const QString source = fixture.writeInput("heard.mp3", "SOURCE-AUDIO-BYTES");
        auto provider = fixture.provider();
        auto request = fixture.request("audio.generate", {{"task", "understand"}}, QJsonObject{{"audio", QJsonObject{{"path", source}}}});
        const QString id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
        JobStatus status;
        QTRY_VERIFY((status = await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value()).isTerminal());
        QCOMPARE(status.state, QStringLiteral("done"));
        QVERIFY(fixture.server.requestsTo("POST", "/lm").isEmpty());
        QVERIFY(fixture.server.requestsTo("POST", "/synth").isEmpty());
        const HttpRequest sent = fixture.server.requestsTo("POST", "/understand").first();
        QVERIFY(sent.headers.value("content-type").startsWith("multipart/form-data; boundary="));
        QVERIFY(sent.body.contains("name=\"audio\""));
        QVERIFY(sent.body.contains("SOURCE-AUDIO-BYTES"));
        const auto result = await<JobResult>([&](auto reply) { provider->result(id, reply); });
        QVERIFY(result.ok());
        QCOMPARE(result->outputs.value("caption").toString(), QStringLiteral("a calm piano piece"));
        QCOMPARE(result->outputs.value("lyrics").toString(), QStringLiteral("[Verse]\nla la"));
        QCOMPARE(result->outputs.value("bpm").toInt(), 84);
        QCOMPARE(result->outputs.value("key").toString(), QStringLiteral("C major"));
        QCOMPARE(result->outputs.value("time_signature").toString(), QStringLiteral("4"));
        QCOMPARE(result->outputs.value("language").toString(), QStringLiteral("en"));
    }

    // Quality (#258): lossless asks for a 24-bit WAV and saves audio.wav, mp3-320 asks for the mp3 at 320 kb/s; the
    // default sends no bitrate (the server's own 128) and still saves audio.mp3.
    void aSongIsSavedInTheQualityAskedFor_data() {
        QTest::addColumn<QString>("quality");
        QTest::addColumn<QString>("format");
        QTest::addColumn<int>("bitrate");
        QTest::addColumn<QString>("extension");
        QTest::newRow("default") << QString() << "mp3" << 0 << "mp3";
        QTest::newRow("mp3") << "mp3" << "mp3" << 0 << "mp3";
        QTest::newRow("high mp3") << "mp3-320" << "mp3" << 320 << "mp3";
        QTest::newRow("lossless") << "lossless" << "wav24" << 0 << "wav";
    }

    void aSongIsSavedInTheQualityAskedFor() {
        QFETCH(QString, quality);
        QFETCH(QString, format);
        QFETCH(int, bitrate);
        QFETCH(QString, extension);
        Fixture fixture;
        fixture.server.on("GET", "/health", [](const HttpRequest &) { return HttpResponse{200, "{}"}; });
        fixture.server.on("POST", "/lm", [](const HttpRequest &) { return HttpResponse{200, "{\"id\":\"1\"}"}; });
        fixture.server.on("GET", "/job?id=1", [](const HttpRequest &) { return HttpResponse{200, "{\"status\":\"done\"}"}; });
        fixture.server.on("GET", "/job?id=1&result=1", [](const HttpRequest &) {
            return HttpResponse{200, "[{\"caption\":\"x\",\"lyrics\":\"\"}]"};
        });
        fixture.server.on("POST", "/synth", [](const HttpRequest &) { return HttpResponse{200, "{\"id\":\"2\"}"}; });
        fixture.server.on("GET", "/job?id=2", [](const HttpRequest &) { return HttpResponse{200, "{\"status\":\"done\"}"}; });
        const QByteArray audio = "RIFF pretend wav";
        fixture.server.on("GET", "/job?id=2&result=1", [audio](const HttpRequest &) {
            return HttpResponse{200, "--B7\r\nContent-Type: audio/wav\r\n\r\n" + audio + "\r\n--B7--\r\n", "multipart/mixed; boundary=B7"};
        });
        fixture.writeStatus(QJsonObject{{kMusicModel, row(kMusicModel, "music", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        QJsonObject params{{"prompt", "x"}, {"lyrics", ""}, {"duration", 30}};
        if (!quality.isEmpty())
            params.insert("quality", quality);
        const QString id = await<QString>([&](auto reply) { provider->submit(fixture.request("audio.generate", params), reply); }).value();
        JobStatus status;
        QTRY_VERIFY((status = await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value()).isTerminal());
        QCOMPARE(status.state, QStringLiteral("done"));
        const QJsonObject sent = QJsonDocument::fromJson(fixture.server.requestsTo("POST", "/synth").first().body).object();
        QCOMPARE(sent.value("output_format").toString(), format);
        QCOMPARE(sent.value("mp3_bitrate").toInt(0), bitrate);
        const auto result = await<JobResult>([&](auto reply) { provider->result(id, reply); });
        QVERIFY(result.ok());
        const QJsonObject file = result->outputs.value("audio").toObject();
        QVERIFY2(file.value("path").toString().endsWith("audio." + extension), qPrintable(file.value("path").toString()));
        QCOMPARE(file.value("format").toString(), extension);
        QCOMPARE(readAll(file.value("path").toString()), audio);
    }

    // The same choice on Remix Song and Repaint Song, whose /synth job is a multipart form.
    void aRemixedSongIsSavedInTheQualityAskedFor() {
        Fixture fixture;
        fixture.server.on("GET", "/health", [](const HttpRequest &) { return HttpResponse{200, "{}"}; });
        fixture.server.on("POST", "/synth", [](const HttpRequest &) { return HttpResponse{200, "{\"id\":\"7\"}"}; });
        fixture.server.on("GET", "/job?id=7", [](const HttpRequest &) { return HttpResponse{200, "{\"status\":\"done\"}"}; });
        fixture.server.on("GET", "/job?id=7&result=1", [](const HttpRequest &) {
            return HttpResponse{200, "--B9\r\nContent-Type: audio/wav\r\n\r\nWAVBYTES\r\n--B9--\r\n", "multipart/mixed; boundary=B9"};
        });
        fixture.writeStatus(QJsonObject{{kMusicModel, row(kMusicModel, "music", "active", fixture.endpoint())}});
        const QString source = fixture.writeInput("source.mp3", "SOURCE");
        auto provider = fixture.provider();
        auto request = fixture.request("audio.generate", {{"prompt", "jazz"}, {"lyrics", ""}, {"task", "cover"}, {"quality", "lossless"}},
                                       QJsonObject{{"audio", QJsonObject{{"path", source}}}});
        const QString id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
        JobStatus status;
        QTRY_VERIFY((status = await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value()).isTerminal());
        QVERIFY(fixture.server.requestsTo("POST", "/synth").first().body.contains("\"output_format\":\"wav24\""));
        const auto result = await<JobResult>([&](auto reply) { provider->result(id, reply); });
        QVERIFY(result.ok());
        QVERIFY(result->outputs.value("audio").toObject().value("path").toString().endsWith("audio.wav"));
    }

    // A style reference (#259): the recording goes to /synth as the multipart part `ref_audio`, beside the request, for a
    // new song (after /lm wrote it) and for a remix (beside the source `audio`). With none, a new song's /synth stays JSON.
    void aStyleReferenceGoesToSynthAsARefAudioPart() {
        Fixture fixture;
        fixture.server.on("GET", "/health", [](const HttpRequest &) { return HttpResponse{200, "{}"}; });
        fixture.server.on("POST", "/lm", [](const HttpRequest &) { return HttpResponse{200, "{\"id\":\"1\"}"}; });
        fixture.server.on("GET", "/job?id=1", [](const HttpRequest &) { return HttpResponse{200, "{\"status\":\"done\"}"}; });
        fixture.server.on("GET", "/job?id=1&result=1", [](const HttpRequest &) {
            return HttpResponse{200, "[{\"caption\":\"x\",\"lyrics\":\"la\",\"bpm\":90}]"};
        });
        fixture.server.on("POST", "/synth", [](const HttpRequest &) { return HttpResponse{200, "{\"id\":\"2\"}"}; });
        fixture.server.on("GET", "/job?id=2", [](const HttpRequest &) { return HttpResponse{200, "{\"status\":\"done\"}"}; });
        fixture.server.on("GET", "/job?id=2&result=1", [](const HttpRequest &) {
            return HttpResponse{200, "--B1\r\nContent-Type: audio/mpeg\r\n\r\nSONG\r\n--B1--\r\n", "multipart/mixed; boundary=B1"};
        });
        fixture.writeStatus(QJsonObject{{kMusicModel, row(kMusicModel, "music", "active", fixture.endpoint())}});
        const QString reference = fixture.writeInput("voice.wav", "VOICE-BYTES");
        auto provider = fixture.provider();
        auto request = fixture.request("audio.generate", {{"prompt", "x"}, {"lyrics", ""}, {"duration", 30}},
                                       QJsonObject{{"ref_audio", QJsonObject{{"path", reference}}}});
        const QString id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
        JobStatus status;
        QTRY_VERIFY((status = await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value()).isTerminal());
        QCOMPARE(status.state, QStringLiteral("done"));
        // The LM job is told nothing of the reference: it writes the song; the renderer takes the voice.
        QVERIFY(!fixture.server.requestsTo("POST", "/lm").first().body.contains("ref_audio"));
        const HttpRequest sent = fixture.server.requestsTo("POST", "/synth").first();
        QVERIFY(sent.headers.value("content-type").startsWith("multipart/form-data; boundary="));
        QVERIFY(sent.body.contains("name=\"request\""));
        QVERIFY(sent.body.contains("\"bpm\":90"));
        QVERIFY(sent.body.contains("name=\"ref_audio\"; filename=\"voice.wav\""));
        QVERIFY(sent.body.contains("VOICE-BYTES"));
        QVERIFY(!sent.body.contains("name=\"audio\""));

        // A remix carries both: the song to work on and the voice to give it.
        fixture.server.on("POST", "/synth", [](const HttpRequest &) { return HttpResponse{200, "{\"id\":\"7\"}"}; });
        fixture.server.on("GET", "/job?id=7", [](const HttpRequest &) { return HttpResponse{200, "{\"status\":\"done\"}"}; });
        fixture.server.on("GET", "/job?id=7&result=1", [](const HttpRequest &) {
            return HttpResponse{200, "--B2\r\nContent-Type: audio/mpeg\r\n\r\nREMIX\r\n--B2--\r\n", "multipart/mixed; boundary=B2"};
        });
        const QString source = fixture.writeInput("source.mp3", "SOURCE-BYTES");
        auto remix = fixture.request("audio.generate", {{"prompt", "jazz"}, {"lyrics", ""}, {"task", "cover"}},
                                     QJsonObject{{"audio", QJsonObject{{"path", source}}}, {"ref_audio", QJsonObject{{"path", reference}}}});
        const QString remixId = await<QString>([&](auto reply) { provider->submit(remix, reply); }).value();
        QTRY_VERIFY((status = await<JobStatus>([&](auto reply) { provider->status(remixId, reply); }).value()).isTerminal());
        const HttpRequest second = fixture.server.requestsTo("POST", "/synth").last();
        QVERIFY(second.body.contains("name=\"audio\"; filename=\"source.mp3\""));
        QVERIFY(second.body.contains("SOURCE-BYTES"));
        QVERIFY(second.body.contains("name=\"ref_audio\""));
        QVERIFY(second.body.contains("VOICE-BYTES"));
    }

    void aStyleReferenceThatCannotBeReadIsRefusedBeforeAnythingIsSent() {
        Fixture fixture;
        fixture.server.on("GET", "/health", [](const HttpRequest &) { return HttpResponse{200, "{}"}; });
        fixture.writeStatus(QJsonObject{{kMusicModel, row(kMusicModel, "music", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        const QString source = fixture.writeInput("source.mp3", "SOURCE");
        for (const bool edit : {false, true}) {
            QJsonObject inputs{{"ref_audio", QJsonObject{{"path", fixture.home.filePath("gone.wav")}}}};
            QJsonObject params{{"prompt", "x"}, {"lyrics", ""}, {"duration", 30}};
            if (edit) {
                inputs.insert("audio", QJsonObject{{"path", source}});
                params.insert("task", "cover");
            }
            const auto refused = await<QString>([&](auto reply) { provider->submit(fixture.request("audio.generate", params, inputs), reply); });
            QVERIFY(!refused.ok());
            QCOMPARE(refused.error().code, QStringLiteral("file_not_found"));
            QVERIFY(refused.error().message.contains("style reference"));
        }
        QVERIFY(fixture.server.requestsTo("POST", "/lm").isEmpty());
        QVERIFY(fixture.server.requestsTo("POST", "/synth").isEmpty());
    }

    // Adapters (#260): ace-server lists the files of its adapters folder in GET /props. They are offered as models of
    // their own capability (a picker lists them; a job never takes one as its music model). A server with no /props, or
    // no adapters, offers none.
    void aMusicServersAdaptersAreOfferedAsAnAdapterCapability() {
        Fixture fixture;
        fixture.server.on("GET", "/health", [](const HttpRequest &) { return HttpResponse{200, "{}"}; });
        fixture.server.on("GET", "/props", [](const HttpRequest &) {
            return HttpResponse{200, json(QJsonObject{{"version", "973517b"},
                                                      {"adapters", QJsonArray{"singer-v2.safetensors", QJsonObject{{"name", "folk"}}, ""}}})};
        });
        fixture.writeStatus(QJsonObject{{kMusicModel, row(kMusicModel, "music", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        const auto described = await<Description>([&](auto reply) { provider->describe(reply); });
        QVERIFY(described.ok());
        const CapabilityOffer *offer = described->offer("audio.adapter");
        QVERIFY(offer);
        QCOMPARE(offer->models.size(), qsizetype(2));
        const OfferedModel *singer = findModel(described.value(), "audio.adapter", "singer-v2.safetensors");
        QVERIFY(singer);
        QCOMPARE(singer->handle.value("resource").toString(), QStringLiteral("fugue/music-adapter"));
        QCOMPARE(singer->status, ModelStatus::Ready);
        QVERIFY(findModel(described.value(), "audio.adapter", "folk"));
        // The music model stays the only model of audio.generate.
        QCOMPARE(described->offer("audio.generate")->models.size(), qsizetype(1));

        Fixture plain; // no /props: a server of an older build
        plain.server.on("GET", "/health", [](const HttpRequest &) { return HttpResponse{200, "{}"}; });
        plain.writeStatus(QJsonObject{{kMusicModel, row(kMusicModel, "music", "active", plain.endpoint())}});
        auto older = plain.provider();
        const auto olderDescribed = await<Description>([&](auto reply) { older->describe(reply); });
        QVERIFY(olderDescribed.ok());
        QVERIFY(!olderDescribed->offer("audio.adapter"));
        QVERIFY(olderDescribed->offer("audio.generate"));

        Fixture empty; // ace-server with an adapters folder with nothing in it
        empty.server.on("GET", "/health", [](const HttpRequest &) { return HttpResponse{200, "{}"}; });
        empty.server.on("GET", "/props", [](const HttpRequest &) { return HttpResponse{200, "{\"adapters\":[]}"}; });
        empty.writeStatus(QJsonObject{{kMusicModel, row(kMusicModel, "music", "active", empty.endpoint())}});
        auto none = empty.provider();
        const auto noneDescribed = await<Description>([&](auto reply) { none->describe(reply); });
        QVERIFY(noneDescribed.ok() && !noneDescribed->offer("audio.adapter"));
    }

    // The adapter and its strength go to /synth (where the DiT is loaded), for a new song and for a remix; the LM
    // job is not told. One the server does not list is refused before anything is sent.
    void anAdapterGoesToSynthAndAnUnlistedOneIsRefused() {
        Fixture fixture;
        fixture.server.on("GET", "/health", [](const HttpRequest &) { return HttpResponse{200, "{}"}; });
        fixture.server.on("GET", "/props", [](const HttpRequest &) { return HttpResponse{200, "{\"adapters\":[\"singer-v2.safetensors\"]}"}; });
        fixture.server.on("POST", "/lm", [](const HttpRequest &) { return HttpResponse{200, "{\"id\":\"1\"}"}; });
        fixture.server.on("GET", "/job?id=1", [](const HttpRequest &) { return HttpResponse{200, "{\"status\":\"done\"}"}; });
        fixture.server.on("GET", "/job?id=1&result=1", [](const HttpRequest &) { return HttpResponse{200, "[{\"caption\":\"x\",\"lyrics\":\"\"}]"}; });
        fixture.server.on("POST", "/synth", [](const HttpRequest &) { return HttpResponse{200, "{\"id\":\"2\"}"}; });
        fixture.server.on("GET", "/job?id=2", [](const HttpRequest &) { return HttpResponse{200, "{\"status\":\"done\"}"}; });
        fixture.server.on("GET", "/job?id=2&result=1", [](const HttpRequest &) {
            return HttpResponse{200, "--B1\r\nContent-Type: audio/mpeg\r\n\r\nSONG\r\n--B1--\r\n", "multipart/mixed; boundary=B1"};
        });
        fixture.writeStatus(QJsonObject{{kMusicModel, row(kMusicModel, "music", "active", fixture.endpoint())}});
        auto provider = fixture.provider();

        const auto refused = await<QString>([&](auto reply) {
            provider->submit(fixture.request("audio.generate", {{"prompt", "x"}, {"lyrics", ""}, {"duration", 30}, {"adapter", "other.safetensors"}, {"adapter_scale", 1.0}}), reply);
        });
        QVERIFY(!refused.ok());
        QCOMPARE(refused.error().code, QStringLiteral("model_missing"));
        QVERIFY(refused.error().message.contains("other.safetensors"));
        QCOMPARE(refused.error().valid, QJsonArray{"singer-v2.safetensors"});
        QVERIFY(fixture.server.requestsTo("POST", "/lm").isEmpty());

        const QString id = await<QString>([&](auto reply) {
            provider->submit(fixture.request("audio.generate", {{"prompt", "x"}, {"lyrics", ""}, {"duration", 30}, {"adapter", "singer-v2.safetensors"}, {"adapter_scale", 0.6}}), reply);
        }).value();
        JobStatus status;
        QTRY_VERIFY((status = await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value()).isTerminal());
        QCOMPARE(status.state, QStringLiteral("done"));
        QVERIFY(!fixture.server.requestsTo("POST", "/lm").first().body.contains("adapter"));
        const QJsonObject synth = QJsonDocument::fromJson(fixture.server.requestsTo("POST", "/synth").first().body).object();
        QCOMPARE(synth.value("adapter").toString(), QStringLiteral("singer-v2.safetensors"));
        QCOMPARE(synth.value("adapter_scale").toDouble(), 0.6);

        // No adapter: the request has none of the two fields (the server's own defaults).
        const QString plainId = await<QString>([&](auto reply) {
            provider->submit(fixture.request("audio.generate", {{"prompt", "x"}, {"lyrics", ""}, {"duration", 30}}), reply);
        }).value();
        QTRY_VERIFY((status = await<JobStatus>([&](auto reply) { provider->status(plainId, reply); }).value()).isTerminal());
        const QJsonObject plain = QJsonDocument::fromJson(fixture.server.requestsTo("POST", "/synth").last().body).object();
        QVERIFY(!plain.contains("adapter") && !plain.contains("adapter_scale"));

        // A remix: the fields are in the form's request part.
        const QString source = fixture.writeInput("source.mp3", "SOURCE");
        const QString remixId = await<QString>([&](auto reply) {
            provider->submit(fixture.request("audio.generate", {{"prompt", "x"}, {"lyrics", ""}, {"task", "cover"}, {"adapter", "singer-v2.safetensors"}, {"adapter_scale", 1.0}},
                                             QJsonObject{{"audio", QJsonObject{{"path", source}}}}), reply);
        }).value();
        QTRY_VERIFY((status = await<JobStatus>([&](auto reply) { provider->status(remixId, reply); }).value()).isTerminal());
        const HttpRequest form = fixture.server.requestsTo("POST", "/synth").last();
        QVERIFY(form.body.contains("\"adapter\":\"singer-v2.safetensors\""));
        QVERIFY(form.body.contains("\"adapter_scale\":1"));
    }

    // The song's tempo, key, time signature, creativity and "keep my description" reach /lm as ace-server's
    // own fields (use_cot_caption is the opposite of keeping the description).
    void aSongsOwnSettingsReachTheModelThatWritesIt() {
        Fixture fixture;
        fixture.server.on("GET", "/health", [](const HttpRequest &) { return HttpResponse{200, "{}"}; });
        fixture.server.on("POST", "/lm", [](const HttpRequest &) { return HttpResponse{200, "{\"id\":\"1\"}"}; });
        fixture.server.on("GET", "/job?id=1", [](const HttpRequest &) { return HttpResponse{200, "{\"status\":\"running\"}"}; });
        fixture.writeStatus(QJsonObject{{kMusicModel, row(kMusicModel, "music", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        auto request = fixture.request("audio.generate", {{"prompt", "x"}, {"lyrics", ""}, {"duration", 30}, {"bpm", 96}, {"key", "F# minor"},
                                                          {"time_signature", "3"}, {"creativity", 0.4}, {"keep_description", true}});
        await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
        const QJsonObject lm = QJsonDocument::fromJson(fixture.server.requestsTo("POST", "/lm").first().body).object();
        QCOMPARE(lm.value("bpm").toInt(), 96);
        QCOMPARE(lm.value("keyscale").toString(), QStringLiteral("F# minor"));
        QCOMPARE(lm.value("timesignature").toString(), QStringLiteral("3"));
        QCOMPARE(lm.value("lm_temperature").toDouble(), 0.4);
        QCOMPARE(lm.value("use_cot_caption").toBool(true), false);
    }

    void aSongThatFailsAndACancelledSongSayWhere() {
        Fixture fixture;
        fixture.server.on("GET", "/health", [](const HttpRequest &) { return HttpResponse{200, "{}"}; });
        fixture.server.on("POST", "/lm", [](const HttpRequest &) { return HttpResponse{200, "{\"id\":\"1\"}"}; });
        auto state = std::make_shared<QString>("running");
        fixture.server.on("GET", "/job?id=1", [state](const HttpRequest &) {
            return HttpResponse{200, json(QJsonObject{{"status", *state}})};
        });
        fixture.server.on("POST", "/job?id=1&cancel=1", [state](const HttpRequest &) {
            *state = "cancelled";
            return HttpResponse{200, "{\"status\":\"cancelled\"}"};
        });
        fixture.writeStatus(QJsonObject{{kMusicModel, row(kMusicModel, "music", "active", fixture.endpoint())}});
        auto provider = fixture.provider();
        auto request = fixture.request("audio.generate", {{"prompt", "x"}, {"lyrics", ""}, {"duration", 30}});
        QString id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
        QTRY_COMPARE(await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value().stage, QStringLiteral("writing"));
        QCOMPARE(await<QString>([&](auto reply) { provider->cancel(id, reply); }).value(), QStringLiteral("cancelled"));
        QCOMPARE(fixture.server.requestsTo("POST", "/job?id=1&cancel=1").size(), 1);

        *state = "failed";
        id = await<QString>([&](auto reply) { provider->submit(request, reply); }).value();
        JobStatus status;
        QTRY_VERIFY((status = await<JobStatus>([&](auto reply) { provider->status(id, reply); }).value()).isTerminal());
        QCOMPARE(status.state, QStringLiteral("error"));
        QCOMPARE(status.error.code, QStringLiteral("node_failed"));
    }
};

FUGUE_TEST_MAIN(TestOmarchyProvider, QCoreApplication)
#include "test_omarchy_provider.moc"
