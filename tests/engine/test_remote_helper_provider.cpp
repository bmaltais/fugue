// The fugue-helper provider on a paired host (spec 8.8 http transport, 8.10).
//
// Seam: the Provider interface (8.11) of RemoteHelperProvider, against a fake host that
// implements the contract (`POST <address>/fugue/v1/<op>`, JSON, bearer key; results fetched
// with `GET .../result/<job>/<i>`). Nothing here talks to a real machine.

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkProxy>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QtTest>

#include "engine/helper_provider.h"
#include "engine/host_models.h"
#include "engine/providers.h"
#include "engine/remote_helper_provider.h"
#include "engine/remote_request.h"
#include "fake_http.h"
#include "fugue_version.h"
#include "provider_support.h"

using namespace fugue;
using fugue::test::await;
using fugue::test::FakeHttpServer;
using fugue::test::HttpRequest;
using fugue::test::HttpResponse;

namespace {

const QByteArray kKey = "tailnet-key-0123";

QByteArray json(const QJsonObject &object) { return QJsonDocument(object).toJson(QJsonDocument::Compact); }
QJsonObject parsed(const QByteArray &body) { return QJsonDocument::fromJson(body).object(); }

void writeFile(const QString &path, const QByteArray &bytes) {
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(bytes);
}

template <typename T> QString why(const Result<T> &result) { return result.ok() ? QString() : result.error().message; }

QByteArray readFile(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

HttpResponse failure(int status, const QString &code, const QString &message) {
    return HttpResponse{status, json({{"error", QJsonObject{{"code", code}, {"message", message}}}})};
}

// The host: answers an operation when the bearer key is right, else 401.
class Host {
public:
    Host() { server.listen(); }

    void op(const QByteArray &name, std::function<HttpResponse(const QJsonObject &)> handler) {
        server.on("POST", "/fugue/v1/" + name, [this, handler](const HttpRequest &request) {
            if (request.headers.value("authorization") != "Bearer " + kKey)
                return failure(401, QStringLiteral("unauthorized"), QStringLiteral("Bad key."));
            return handler(parsed(request.body));
        });
    }
    void file(const QByteArray &job, int index, const QByteArray &bytes) {
        server.on("GET", "/fugue/v1/result/" + job + "/" + QByteArray::number(index),
                  [this, bytes](const HttpRequest &request) {
                      if (request.headers.value("authorization") != "Bearer " + kKey)
                          return failure(401, QStringLiteral("unauthorized"), QStringLiteral("Bad key."));
                      return HttpResponse{200, bytes, "application/octet-stream"};
                  });
    }
    // GET /fugue/v1/preview/<job>: the newest sampling frame, answered with the bearer key.
    void preview(const QByteArray &job, const QByteArray &bytes) {
        server.on("GET", "/fugue/v1/preview/" + job, [bytes](const HttpRequest &request) {
            if (request.headers.value("authorization") != "Bearer " + kKey)
                return failure(401, QStringLiteral("unauthorized"), QStringLiteral("Bad key."));
            return HttpResponse{200, bytes, "image/png"};
        });
    }
    int previewRequests(const QByteArray &job) const { return int(server.requestsTo("GET", "/fugue/v1/preview/" + job).size()); }
    QJsonObject last(const QByteArray &name) const {
        const QList<HttpRequest> sent = server.requestsTo("POST", "/fugue/v1/" + name);
        return sent.isEmpty() ? QJsonObject() : parsed(sent.last().body);
    }
    int count(const QByteArray &name) const { return int(server.requestsTo("POST", "/fugue/v1/" + name).size()); }

    FakeHttpServer server;
};

QJsonObject describeBody() {
    return QJsonObject{{"protocol", 1},
                       {"engine", "sdcpp"},
                       {"shares_filesystem", false},
                       {"backend", "cuda"},
                       {"capabilities", QJsonArray{"text.encode", "latent.sample", "latent.decode", "latent.encode"}},
                       {"free_memory_bytes", 96000000000.0},
                       {"host", "gx10"}};
}

} // namespace

class TestRemoteHelperProvider : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;

    ProviderInstance instance(const Host &host, const QByteArray &key = kKey) const {
        ProviderInstance made;
        made.name = QStringLiteral("gx10");
        made.type = QStringLiteral("fugue-helper");
        made.address = QString::fromLatin1(host.server.origin());
        made.key = QString::fromLatin1(key);
        return made;
    }

    std::shared_ptr<Provider> provider(const Host &host, const QByteArray &key = kKey) const {
        const Result<std::shared_ptr<Provider>> made = createProvider(instance(host, key));
        return made ? made.value() : nullptr;
    }

    JobRequest sample(const QString &outputDir) const {
        JobRequest request;
        request.capability = QStringLiteral("latent.sample");
        request.params = QJsonObject{{"context", QJsonObject{{"diffusion_model_path", QJsonObject{{"name", "m.gguf"}, {"sha256", "sha256:ab"}}}}},
                                     {"seed", 7}};
        request.outputDir = outputDir;
        return request;
    }

    QString newDir(const QString &name) const {
        const QString path = m_dir.filePath(name);
        QDir().mkpath(path);
        return path;
    }

    JobStatus waitDone(Provider &provider, const QString &job) {
        JobStatus last;
        const bool over = QTest::qWaitFor([&] {
            const Result<JobStatus> now = await<JobStatus>([&](Reply<JobStatus> reply) { provider.status(job, reply); });
            if (now)
                last = *now;
            return last.isTerminal();
        }, 5000);
        Q_UNUSED(over);
        return last;
    }

    // `describe` of a helper that names its engine build (#735 step 3, spec 8.7).
    QJsonObject buildOf(const QString &fork, const QString &ggml, const QJsonValue &host = QJsonValue::Undefined, const QString &gpu = {}, bool pod = false,
                        bool refs = true) const {
        QJsonObject body = describeBody();
        body.insert("build", QJsonObject{{"helper", "0.1.0"}, {"fork", fork}, {"ggml", ggml}, {"cutlass", QJsonValue::Null}, {"backend", "cuda"}});
        body.insert("operations", refs ? QJsonArray{"models", "upload", "blob", "job_refs"} : QJsonArray{"models", "upload", "blob"});
        if (host.isString())
            body.insert("host", host);
        if (!gpu.isEmpty())
            body.insert("gpu", gpu);
        if (pod)
            body.insert("pod", true);
        return body;
    }

    Description described(const QJsonObject &body) const {
        Host host;
        host.op("describe", [body](const QJsonObject &) { return HttpResponse{200, json(body)}; });
        const auto remote = provider(host);
        const Result<Description> got = await<Description>([&](Reply<Description> r) { remote->describe(r); });
        return got ? *got : Description();
    }

private slots:
    void initTestCase() { RemoteHelperProvider::setTimingForTest(20, 50); } // a status poll every 20 ms, a lost chunk resumed after 50 ms

    // The version handshake: `describe` names the engine build, and the engine id carries the fork's short commit.
    void describesAHostThatDoesNotShareTheFilesystem() {
        Host host;
        host.op("describe", [](const QJsonObject &) { return HttpResponse{200, json(describeBody())}; });
        const auto remote = provider(host);
        QVERIFY(remote);
        const Result<Description> described = await<Description>([&](Reply<Description> r) { remote->describe(r); });
        QVERIFY2(described.ok(), qPrintable(why(described)));
        QCOMPARE(described->engine, QStringLiteral("sdcpp@gx10")); // per host: the cache never mixes machines
        QVERIFY(!described->sharesFilesystem);
        QCOMPARE(described->freeMemoryBytes.value_or(-1), qint64(96000000000));
        for (const char *name : {"text.encode", "latent.sample", "latent.decode", "latent.encode"}) {
            const QString capability = QString::fromLatin1(name);
            const CapabilityOffer *offer = described->offer(capability);
            QVERIFY2(offer, qPrintable(capability));
            QCOMPARE(offer->models.size(), 1);
            QVERIFY(offer->models.first().handle.isEmpty());
            QCOMPARE(offer->models.first().status, ModelStatus::Ready);
        }
    }

    void aHelperOfThisBuildMatchesAndIsNamedByItsForkCommit() {
        const QString fork = QStringLiteral(FUGUE_ENGINE_FORK);
        QVERIFY2(fork.size() == 40, "CMake reads the pin from helper/CMakeLists.txt");
        const Description got = described(buildOf(fork, QStringLiteral(FUGUE_ENGINE_GGML), QStringLiteral("gx10")));
        QVERIFY(got.buildMatches());
        QVERIFY(got.jobRefs);
        QVERIFY2(QRegularExpression(QStringLiteral("^sdcpp-%1-[0-9a-f]{6}@gx10$").arg(fork.left(7))).match(got.engine).hasMatch(), qPrintable(got.engine));
        QCOMPARE(got.helperVersion, QStringLiteral("0.1.0"));
        QVERIFY(got.linkedJobsOffReason(QStringLiteral("gx10")).isEmpty());
    }

    void aHelperOfAnotherBuildDoesNotMatchAndSaysWhy() {
        const Description other = described(buildOf(QString(40, QLatin1Char('a')), QStringLiteral(FUGUE_ENGINE_GGML), QStringLiteral("gx10")));
        QVERIFY(!other.buildMatches());
        QVERIFY2(other.linkedJobsOffReason(QStringLiteral("gx10")).contains(QStringLiteral("engine build aaaaaaa")), qPrintable(other.linkedJobsOffReason(QStringLiteral("gx10"))));
        QVERIFY(other.engine.startsWith(QStringLiteral("sdcpp-aaaaaaa-"))); // a build that moved never answers from another build's results
        const Description ggml = described(buildOf(QStringLiteral(FUGUE_ENGINE_FORK), QString(40, QLatin1Char('b')), QStringLiteral("gx10")));
        QVERIFY(!ggml.buildMatches());
        // The same fork with another ggml is another engine (its id says so) and the warning names ggml, not the fork twice.
        const Description same = described(buildOf(QStringLiteral(FUGUE_ENGINE_FORK), QStringLiteral(FUGUE_ENGINE_GGML), QStringLiteral("gx10")));
        QVERIFY(same.engine != ggml.engine);
        QVERIFY2(ggml.linkedJobsOffReason(QStringLiteral("gx10")).contains(QStringLiteral("ggml bbbbbbb")), qPrintable(ggml.linkedJobsOffReason(QStringLiteral("gx10"))));
        const Description local = described(buildOf(QStringLiteral("local"), QStringLiteral(FUGUE_ENGINE_GGML), QStringLiteral("gx10"))); // an engine clone
        QVERIFY(!local.buildMatches());
        QVERIFY(local.engine.startsWith(QStringLiteral("sdcpp-local-")) && local.engine.endsWith(QStringLiteral("@gx10")));
    }

    void anOldHelperWithNoBuildKeepsItsEngineIdAndGetsNoLinks() {
        const Description old = described(describeBody());
        QCOMPARE(old.engine, QStringLiteral("sdcpp@gx10"));
        QVERIFY(!old.buildMatches());
        QVERIFY(!old.jobRefs);
        QVERIFY2(old.linkedJobsOffReason(QStringLiteral("gx10")).contains(QStringLiteral("older")), qPrintable(old.linkedJobsOffReason(QStringLiteral("gx10"))));
    }

    void aHelperThatMatchesButTakesNoJobRefsGetsNoLinks() {
        const Description got = described(buildOf(QStringLiteral(FUGUE_ENGINE_FORK), QStringLiteral(FUGUE_ENGINE_GGML), QStringLiteral("gx10"), {}, false, false));
        QVERIFY(got.buildMatches());
        QVERIFY(!got.linkedJobsOffReason(QStringLiteral("gx10")).isEmpty());
    }

    // A pod is its GPU type, not its random container name: two pods of one type share cache entries, two types do not.
    void podsOfOneGpuTypeShareAnEngineId() {
        const QString fork = QStringLiteral(FUGUE_ENGINE_FORK), ggml = QStringLiteral(FUGUE_ENGINE_GGML);
        const Description a = described(buildOf(fork, ggml, QStringLiteral("a1b2c3d4e5f6"), QStringLiteral("NVIDIA GeForce RTX 4090"), true));
        const Description b = described(buildOf(fork, ggml, QStringLiteral("9f8e7d6c5b4a"), QStringLiteral("NVIDIA GeForce RTX 4090"), true));
        const Description c = described(buildOf(fork, ggml, QStringLiteral("0011223344ff"), QStringLiteral("NVIDIA RTX A6000"), true));
        QCOMPARE(a.engine, b.engine);
        QVERIFY2(a.engine.endsWith(QStringLiteral("@runpod/NVIDIA GeForce RTX 4090")) && a.engine.startsWith(QStringLiteral("sdcpp-%1-").arg(fork.left(7))), qPrintable(a.engine));
        QVERIFY(a.engine != c.engine);
        // A machine that is not a pod keeps its host name even when it has a GPU.
        const Description box = described(buildOf(fork, ggml, QStringLiteral("gx10"), QStringLiteral("NVIDIA GB10"), false));
        QVERIFY(box.engine.endsWith(QStringLiteral("@gx10")));
    }

    // #395: the probe holds the real provider until its reply is over; letting go inside the reply deleted the reply being delivered.
    void theProbeOfARealRemoteProviderEndsCleanly() {
        Host host;
        host.op("describe", [](const QJsonObject &) { return HttpResponse{200, json(describeBody())}; });
        ProviderInstance paired;
        paired.name = QStringLiteral("gx10");
        paired.type = QStringLiteral("fugue-helper");
        paired.address = QStringLiteral("http://gx10.example:8787"); // named by the probe, but made by `make` at the fake
        const auto make = [&](const ProviderInstance &) { return createProvider(instance(host)); };
        for (int round = 0; round < 3; ++round) {
            QString got = QStringLiteral("unset");
            probePairedHelpers({paired}, [&got](const QMap<QString, Description> &answered) { got = answered.keys().join(','); }, make);
            QTRY_COMPARE_WITH_TIMEOUT(got, QStringLiteral("gx10"), 5000);
            QTest::qWait(50); // the deferred release, and any deleteLater, run
        }
    }

    void aKeyTheHostRefusesIsUnreachableWithAMessage() {
        Host host;
        host.op("describe", [](const QJsonObject &) { return HttpResponse{200, json(describeBody())}; });
        const auto remote = provider(host, "wrong");
        const Result<Description> described = await<Description>([&](Reply<Description> r) { remote->describe(r); });
        QVERIFY(!described.ok());
        QCOMPARE(described.errors().first().code, QStringLiteral("provider_unreachable"));
        QVERIFY2(described.errors().first().message.contains(QStringLiteral("key")), qPrintable(why(described)));
    }

    // A proxy in the environment or the system must not carry a clear-text key: the helper provider reaches an http:// address directly.
    void aProxyIsNeverUsedForAClearTextHelperAddress() {
        Host host;
        host.op("describe", [](const QJsonObject &) { return HttpResponse{200, json(describeBody())}; });
        const QNetworkProxy before = QNetworkProxy::applicationProxy();
        QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::HttpProxy, QStringLiteral("127.0.0.1"), 1)); // nothing listens: any use fails
        const auto remote = provider(host);
        QVERIFY(remote);
        const Result<Description> described = await<Description>([&](Reply<Description> r) { remote->describe(r); });
        QNetworkProxy::setApplicationProxy(before);
        QVERIFY2(described.ok(), qPrintable(why(described)));
    }

    void aKeyIsNeverSentInClearToAPublicAddress() {
        ProviderInstance pod;
        pod.name = QStringLiteral("pod");
        pod.type = QStringLiteral("fugue-helper");
        pod.key = QString::fromLatin1(kKey);
        remote::setResolverForTest([](const QString &, std::function<void(const QList<QHostAddress> &)> done) { done({QHostAddress(QStringLiteral("203.0.113.5"))}); });
        for (const char *address : {"http://203.0.113.5:8787", "http://pod-8765.proxy.runpod.net", "http://spark.ts.net"}) {
            pod.address = QString::fromLatin1(address);
            const auto remote = createProvider(pod);
            QVERIFY(remote.ok());
            const Result<Description> described = await<Description>([&](Reply<Description> r) { remote.value()->describe(r); });
            QVERIFY(!described.ok());
            QCOMPARE(described.errors().first().code, QStringLiteral("insecure_address"));
            QVERIFY2(described.errors().first().message.contains(QStringLiteral("https")) || described.errors().first().hint.contains(QStringLiteral("https")),
                     qPrintable(why(described)));
        }
        remote::setResolverForTest({});
    }

    void aRedirectIsAnErrorAndNeverFollowed() {
        Host host;
        host.op("describe", [](const QJsonObject &) { return HttpResponse{302, QByteArray()}; });
        const auto remote = provider(host);
        const Result<Description> described = await<Description>([&](Reply<Description> r) { remote->describe(r); });
        QVERIFY(!described.ok());
        QVERIFY2(described.errors().first().message.contains(QStringLiteral("redirect")), qPrintable(why(described)));
    }

    void aHostThatIsNotThereIsUnreachable() {
        Host host;
        const auto remote = provider(host);
        host.server.close();
        const Result<Description> described = await<Description>([&](Reply<Description> r) { remote->describe(r); });
        QVERIFY(!described.ok());
        QCOMPARE(described.errors().first().code, QStringLiteral("provider_unreachable"));
        QVERIFY(described.errors().first().message.contains(QStringLiteral("127.0.0.1")));
        const Result<QString> submitted = await<QString>([&](Reply<QString> r) { remote->submit(sample(newDir("none")), r); });
        QCOMPARE(submitted.errors().first().code, QStringLiteral("provider_unreachable"));
    }

    void anInstanceWithoutAnAddressIsStillTheLocalHelper() {
        ProviderInstance local;
        local.name = QStringLiteral("Fugue helper");
        local.type = QStringLiteral("fugue-helper");
        const auto made = createProvider(local);
        QVERIFY(made);
        QVERIFY(!dynamic_cast<RemoteHelperProvider *>(made->get()));
        ProviderInstance remote = local;
        remote.address = QStringLiteral("http://100.84.169.13:8787");
        remote.key = QStringLiteral("k");
        const auto madeRemote = createProvider(remote);
        QVERIFY(madeRemote);
        QVERIFY(dynamic_cast<RemoteHelperProvider *>(madeRemote->get()));
    }

    void submitSendsFilesAsDataAndHandlesAsTheyAre() {
        Host host;
        host.op("submit", [](const QJsonObject &) { return HttpResponse{200, json({{"job", "j1"}})}; });
        const auto remote = provider(host);
        const QString cond = m_dir.filePath("c.bin"), latent = m_dir.filePath("l.bin"), a = m_dir.filePath("a.png"),
                      b = m_dir.filePath("b.JPG");
        writeFile(cond, "COND");
        writeFile(latent, "LATENT");
        writeFile(a, "PNGDATA");
        writeFile(b, "JPGDATA");
        JobRequest request = sample(newDir("out1"));
        request.inputs = QJsonObject{{"conditioning", QJsonObject{{"path", cond}}},
                                     {"init_latent", QJsonObject{{"path", latent}}},
                                     {"images", QJsonArray{QJsonObject{{"path", a}}, QJsonObject{{"path", b}}}}};
        request.params.insert("loras", QJsonArray{QJsonObject{{"path", QJsonObject{{"name", "l.safetensors"}, {"sha256", "sha256:cd"}, {"size", 5}}}, {"multiplier", 0.8}}});
        const Result<QString> job = await<QString>([&](Reply<QString> r) { remote->submit(request, r); });
        QVERIFY2(job.ok(), qPrintable(why(job)));
        const QJsonObject sent = host.last("submit");
        QCOMPARE(sent.value("capability").toString(), QStringLiteral("latent.sample"));
        QVERIFY(!sent.contains("output_dir"));
        QCOMPARE(sent.value("params"), request.params);
        const QJsonObject inputs = sent.value("inputs").toObject();
        const auto data = [](const QJsonObject &object) { return QByteArray::fromBase64(object.value("data").toString().toLatin1()); };
        QCOMPARE(data(inputs.value("conditioning").toObject()), QByteArray("COND"));
        QCOMPARE(inputs.value("conditioning").toObject().value("format").toString(), QStringLiteral("conditioning"));
        QCOMPARE(data(inputs.value("init_latent").toObject()), QByteArray("LATENT"));
        QCOMPARE(inputs.value("init_latent").toObject().value("format").toString(), QStringLiteral("latent"));
        const QJsonArray images = inputs.value("images").toArray();
        QCOMPARE(images.size(), 2);
        QCOMPARE(data(images.at(0).toObject()), QByteArray("PNGDATA"));
        QCOMPARE(images.at(0).toObject().value("format").toString(), QStringLiteral("png"));
        QCOMPARE(images.at(1).toObject().value("format").toString(), QStringLiteral("jpg"));
        QVERIFY(!inputs.value("conditioning").toObject().contains("path"));
    }

    void referenceImagesInTheParamsGoAsDataToo() {
        Host host;
        host.op("submit", [](const QJsonObject &) { return HttpResponse{200, json({{"job", "j1"}})}; });
        const auto remote = provider(host);
        const QString ref = m_dir.filePath("ref.png");
        writeFile(ref, "REF");
        JobRequest request = sample(newDir("out1b"));
        request.params.insert("ref_images", QJsonArray{QJsonObject{{"image", ref}}});
        QVERIFY(await<QString>([&](Reply<QString> r) { remote->submit(request, r); }).ok());
        const QJsonObject image = host.last("submit").value("params").toObject().value("ref_images").toArray().at(0).toObject().value("image").toObject();
        QCOMPARE(QByteArray::fromBase64(image.value("data").toString().toLatin1()), QByteArray("REF"));
        QCOMPARE(image.value("format").toString(), QStringLiteral("png"));
    }

    // MiniMax-H3 (#1143): the last frame is an image option alone ({"image": PATH}), and the reference video and its sound and the first
    // frame are inputs; every one reaches the host as data.
    void aLoneImageOptionAndTheVideoInputsGoAsData() {
        Host host;
        host.op("submit", [](const QJsonObject &) { return HttpResponse{200, json({{"job", "j1"}})}; });
        const auto remote = provider(host);
        const QString last = m_dir.filePath("last-frame.png"), first = m_dir.filePath("first-frame.png"), video = m_dir.filePath("ref.y4m"),
                      sound = m_dir.filePath("ref.wav");
        writeFile(last, "LAST");
        writeFile(first, "FIRST");
        writeFile(video, "VIDEO");
        writeFile(sound, "SOUND");
        JobRequest request = sample(newDir("out1d"));
        request.params.insert("end_image", QJsonObject{{"image", last}});
        request.inputs = QJsonObject{{"image", QJsonObject{{"path", first}}},
                                     {"ref_video", QJsonObject{{"path", video}}},
                                     {"ref_video_audio", QJsonObject{{"path", sound}}}};
        QVERIFY(await<QString>([&](Reply<QString> r) { remote->submit(request, r); }).ok());
        const QJsonObject sent = host.last("submit");
        const auto data = [](const QJsonObject &object) { return QByteArray::fromBase64(object.value("data").toString().toLatin1()); };
        const QJsonObject end = sent.value("params").toObject().value("end_image").toObject();
        QCOMPARE(data(end), QByteArray("LAST"));
        QCOMPARE(end.value("format").toString(), QStringLiteral("png"));
        QVERIFY(!end.contains("image"));
        const QJsonObject inputs = sent.value("inputs").toObject();
        QCOMPARE(data(inputs.value("image").toObject()), QByteArray("FIRST"));
        QCOMPARE(data(inputs.value("ref_video").toObject()), QByteArray("VIDEO"));
        QCOMPARE(inputs.value("ref_video").toObject().value("format").toString(), QStringLiteral("y4m"));
        QCOMPARE(data(inputs.value("ref_video_audio").toObject()), QByteArray("SOUND"));
        QCOMPARE(inputs.value("ref_video_audio").toObject().value("format").toString(), QStringLiteral("wav"));
    }

    void anUnreadableImageOptionFailsTheSubmit() {
        Host host;
        host.op("submit", [](const QJsonObject &) { return HttpResponse{200, json({{"job", "j1"}})}; });
        const auto remote = provider(host);
        JobRequest request = sample(newDir("out1e"));
        request.params.insert("end_image", QJsonObject{{"image", m_dir.filePath("gone.png")}});
        const Result<QString> job = await<QString>([&](Reply<QString> r) { remote->submit(request, r); });
        QVERIFY(!job.ok());
        QCOMPARE(job.errors().first().code, QStringLiteral("node_failed"));
        QCOMPARE(host.count("submit"), 0);
    }

    // #173: a sample's mask and its picture are PNG files the host reads from the job's work dir.
    void aMaskAndItsPictureGoAsPngData() {
        Host host;
        host.op("submit", [](const QJsonObject &) { return HttpResponse{200, json({{"job", "j1"}})}; });
        const auto remote = provider(host);
        const QString mask = m_dir.filePath("mask.png"), picture = m_dir.filePath("masked-image.png");
        writeFile(mask, "MASK");
        writeFile(picture, "PICTURE");
        JobRequest request = sample(newDir("out1c"));
        request.inputs = QJsonObject{{"mask", QJsonObject{{"path", mask}}}, {"image", QJsonObject{{"path", picture}}}};
        QVERIFY(await<QString>([&](Reply<QString> r) { remote->submit(request, r); }).ok());
        const QJsonObject inputs = host.last("submit").value("inputs").toObject();
        QCOMPARE(QByteArray::fromBase64(inputs.value("mask").toObject().value("data").toString().toLatin1()), QByteArray("MASK"));
        QCOMPARE(inputs.value("mask").toObject().value("format").toString(), QStringLiteral("png"));
        QCOMPARE(QByteArray::fromBase64(inputs.value("image").toObject().value("data").toString().toLatin1()), QByteArray("PICTURE"));
        QCOMPARE(inputs.value("image").toObject().value("format").toString(), QStringLiteral("png"));
    }

    void aMissingInputFileFailsTheSubmit() {
        Host host;
        host.op("submit", [](const QJsonObject &) { return HttpResponse{200, json({{"job", "j1"}})}; });
        const auto remote = provider(host);
        JobRequest request = sample(newDir("out2"));
        request.inputs = QJsonObject{{"conditioning", QJsonObject{{"path", m_dir.filePath("gone.bin")}}}};
        const Result<QString> job = await<QString>([&](Reply<QString> r) { remote->submit(request, r); });
        QVERIFY(!job.ok());
        QCOMPARE(job.errors().first().code, QStringLiteral("node_failed"));
        QCOMPARE(host.count("submit"), 0);
    }

    void progressIsPolledAndTheResultIsDownloadedIntoTheOutputFolder() {
        Host host;
        int polls = 0;
        host.op("submit", [](const QJsonObject &) { return HttpResponse{200, json({{"job", "j1"}})}; });
        host.op("status", [&polls](const QJsonObject &) {
            ++polls;
            return HttpResponse{200, json(polls < 3 ? QJsonObject{{"state", "running"}, {"progress", 0.5}, {"stage", "sampling"}}
                                                    : QJsonObject{{"state", "done"}, {"progress", 1.0}})};
        });
        host.op("result", [](const QJsonObject &) {
            return HttpResponse{200, json({{"outputs", QJsonObject{{"image", QJsonObject{{"file", 0}, {"format", "png"}, {"size", 5}}},
                                                                   {"latents", QJsonArray{QJsonObject{{"file", 1}, {"format", "latent"}, {"size", 3}}}},
                                                                   {"note", "text"}}},
                                           {"used", QJsonObject{{"seed", 7}}},
                                           {"stats", QJsonObject{{"seconds", 2.5}}}})};
        });
        host.file("j1", 0, "IMAGE");
        host.file("j1", 1, "LAT");
        const auto remote = provider(host);
        QList<JobStatus> seen;
        connect(remote.get(), &Provider::statusChanged, this, [&](const QString &, const JobStatus &status) { seen.append(status); });
        const QString out = newDir("out3");
        const Result<QString> job = await<QString>([&](Reply<QString> r) { remote->submit(sample(out), r); });
        QVERIFY(job.ok());
        const JobStatus done = waitDone(*remote, *job);
        QCOMPARE(done.state, QStringLiteral("done"));
        QVERIFY(std::any_of(seen.cbegin(), seen.cend(), [](const JobStatus &s) { return s.state == QLatin1String("running") && qFuzzyCompare(s.progress, 0.5) && s.stage == QLatin1String("sampling"); }));
        QCOMPARE(seen.last().state, QStringLiteral("done"));
        const Result<JobResult> result = await<JobResult>([&](Reply<JobResult> r) { remote->result(*job, r); });
        QVERIFY(result.ok());
        const QJsonObject image = result->outputs.value("image").toObject();
        QCOMPARE(image.value("format").toString(), QStringLiteral("png"));
        QVERIFY(image.value("path").toString().startsWith(out));
        QCOMPARE(readFile(image.value("path").toString()), QByteArray("IMAGE"));
        const QJsonObject latent = result->outputs.value("latents").toArray().at(0).toObject();
        QCOMPARE(readFile(latent.value("path").toString()), QByteArray("LAT"));
        QVERIFY(latent.value("path").toString().startsWith(out));
        QCOMPARE(result->outputs.value("note").toString(), QStringLiteral("text"));
        QCOMPARE(result->used.value("seed").toInt(), 7);
        QCOMPARE(result->stats.value("seconds").toDouble(), 2.5); // the host's own time of the job reaches the run time estimate (#603)
    }

    // Step previews of a host (8.7): the status counts the frames, the provider fetches the newest when the count grows, and an older host
    // (no count) is never asked.
    void aSamplingFrameOfAHostReachesTheJobStatus() {
        const QByteArray png = QByteArray("\x89PNG\r\n\x1a\n") + QByteArray("frame bytes"); // the signature is what is checked
        Host host;
        int polls = 0;
        host.op("submit", [](const QJsonObject &) { return HttpResponse{200, json({{"job", "j1"}})}; });
        host.op("status", [&polls](const QJsonObject &) {
            ++polls;
            return HttpResponse{200, json(polls < 6 ? QJsonObject{{"state", "running"}, {"progress", 0.5}, {"preview_seq", 1}}
                                                    : QJsonObject{{"state", "done"}, {"progress", 1.0}})};
        });
        host.op("result", [](const QJsonObject &) { return HttpResponse{200, json({{"outputs", QJsonObject()}})}; });
        host.preview("j1", png);
        const auto remote = provider(host);
        QList<JobStatus> seen;
        connect(remote.get(), &Provider::statusChanged, this, [&](const QString &, const JobStatus &status) { seen.append(status); });
        const Result<QString> job = await<QString>([&](Reply<QString> r) { remote->submit(sample(newDir("outP")), r); });
        QVERIFY(job.ok());
        QCOMPARE(waitDone(*remote, *job).state, QStringLiteral("done"));
        QVERIFY(std::any_of(seen.cbegin(), seen.cend(), [&](const JobStatus &s) { return s.preview == png; }));
        QCOMPARE(host.previewRequests("j1"), 1); // the same count is not fetched again
        const QString mode = HelperProvider::previewMode(QStringLiteral("latent.sample"));
        QCOMPARE(host.last("submit").value("preview").toString(), mode); // asked as a local helper is
    }

    void aHostWithoutFramesIsNeverAskedForOneAndABadFrameIsIgnored() {
        Host host;
        int polls = 0;
        host.op("submit", [](const QJsonObject &) { return HttpResponse{200, json({{"job", "j1"}})}; });
        host.op("status", [&polls](const QJsonObject &) {
            ++polls;
            return HttpResponse{200, json(polls < 4 ? QJsonObject{{"state", "running"}, {"progress", 0.5}} : QJsonObject{{"state", "done"}})};
        });
        host.op("result", [](const QJsonObject &) { return HttpResponse{200, json({{"outputs", QJsonObject()}})}; });
        host.preview("j1", "<html>not a picture</html>");
        const auto remote = provider(host);
        const Result<QString> job = await<QString>([&](Reply<QString> r) { remote->submit(sample(newDir("outQ")), r); });
        QVERIFY(job.ok());
        QCOMPARE(waitDone(*remote, *job).state, QStringLiteral("done"));
        QCOMPARE(host.previewRequests("j1"), 0);

        Host odd;
        int again = 0;
        odd.op("submit", [](const QJsonObject &) { return HttpResponse{200, json({{"job", "j1"}})}; });
        odd.op("status", [&again](const QJsonObject &) {
            ++again;
            return HttpResponse{200, json(again < 4 ? QJsonObject{{"state", "running"}, {"progress", 0.5}, {"preview_seq", 1}} : QJsonObject{{"state", "done"}})};
        });
        odd.op("result", [](const QJsonObject &) { return HttpResponse{200, json({{"outputs", QJsonObject()}})}; });
        odd.preview("j1", "<html>not a picture</html>");
        const auto other = provider(odd);
        QList<JobStatus> seen;
        connect(other.get(), &Provider::statusChanged, this, [&](const QString &, const JobStatus &status) { seen.append(status); });
        const Result<QString> second = await<QString>([&](Reply<QString> r) { other->submit(sample(newDir("outR")), r); });
        QVERIFY(second.ok());
        QCOMPARE(waitDone(*other, *second).state, QStringLiteral("done")); // no error from the bad frame
        QVERIFY(std::none_of(seen.cbegin(), seen.cend(), [](const JobStatus &s) { return !s.preview.isEmpty(); }));
    }

    // A video latent's decode (#105) is a video file of its own, in the engine's output folder too.
    void aDecodedVideoIsDownloadedAsAY4mFile() {
        Host host;
        host.op("submit", [](const QJsonObject &) { return HttpResponse{200, json({{"job", "j1"}})}; });
        host.op("status", [](const QJsonObject &) { return HttpResponse{200, json({{"state", "done"}, {"progress", 1.0}})}; });
        host.op("result", [](const QJsonObject &) {
            return HttpResponse{200, json({{"outputs", QJsonObject{{"video", QJsonObject{{"file", 0}, {"format", "y4m"}, {"size", 6}}}}}})};
        });
        host.file("j1", 0, "FRAMES");
        const auto remote = provider(host);
        const QString out = newDir("out-video");
        const Result<QString> job = await<QString>([&](Reply<QString> r) { remote->submit(sample(out), r); });
        QVERIFY(job.ok());
        QCOMPARE(waitDone(*remote, *job).state, QStringLiteral("done"));
        const Result<JobResult> result = await<JobResult>([&](Reply<JobResult> r) { remote->result(*job, r); });
        QVERIFY(result.ok());
        const QJsonObject video = result->outputs.value("video").toObject();
        QCOMPARE(video.value("format").toString(), QStringLiteral("y4m"));
        QVERIFY(video.value("path").toString().endsWith(QLatin1String(".y4m")));
        QCOMPARE(readFile(video.value("path").toString()), QByteArray("FRAMES"));
    }

    // A host's names are data: none makes a file outside the job's folder, none is taken without a size.
    void aHostsOutputNamesNeverLeaveTheOutputFolder() {
        Host host;
        host.op("submit", [](const QJsonObject &) { return HttpResponse{200, json({{"job", "j1"}})}; });
        host.op("status", [](const QJsonObject &) { return HttpResponse{200, json({{"state", "done"}, {"progress", 1.0}})}; });
        host.op("result", [](const QJsonObject &) {
            return HttpResponse{200, json({{"outputs", QJsonObject{{"../../escaped", QJsonObject{{"file", 0}, {"format", "../x/png"}, {"size", 3}}},
                                                                   {"/tmp/absolute", QJsonObject{{"file", 1}, {"format", "png"}, {"size", 3}}}}},
                                           {"used", QJsonObject{}}})};
        });
        host.file("j1", 0, "ONE");
        host.file("j1", 1, "TWO");
        const auto remote = provider(host);
        const QString out = newDir("out-hostile");
        const Result<QString> job = await<QString>([&](Reply<QString> r) { remote->submit(sample(out), r); });
        QVERIFY(job.ok());
        QCOMPARE(waitDone(*remote, *job).state, QStringLiteral("done"));
        const Result<JobResult> result = await<JobResult>([&](Reply<JobResult> r) { remote->result(*job, r); });
        QVERIFY(result.ok());
        for (const QString &name : result->outputs.keys()) {
            const QString path = result->outputs.value(name).toObject().value("path").toString();
            QVERIFY2(QFileInfo(path).absolutePath() == QFileInfo(out).absoluteFilePath(), qPrintable(path));
            QVERIFY(QFileInfo(path).exists());
        }
    }

    void aDownloadWithoutASizeFailsTheJob() {
        Host host;
        host.op("submit", [](const QJsonObject &) { return HttpResponse{200, json({{"job", "j1"}})}; });
        host.op("status", [](const QJsonObject &) { return HttpResponse{200, json({{"state", "done"}, {"progress", 1.0}})}; });
        host.op("result", [](const QJsonObject &) {
            return HttpResponse{200, json({{"outputs", QJsonObject{{"image", QJsonObject{{"file", 0}, {"format", "png"}}}}}, {"used", QJsonObject{}}})};
        });
        host.file("j1", 0, "IMAGE");
        const auto remote = provider(host);
        const Result<QString> job = await<QString>([&](Reply<QString> r) { remote->submit(sample(newDir("out-nosize")), r); });
        QVERIFY(job.ok());
        QCOMPARE(waitDone(*remote, *job).state, QStringLiteral("error"));
    }

    void aShortDownloadFailsTheJob() {
        Host host;
        host.op("submit", [](const QJsonObject &) { return HttpResponse{200, json({{"job", "j1"}})}; });
        host.op("status", [](const QJsonObject &) { return HttpResponse{200, json({{"state", "done"}})}; });
        host.op("result", [](const QJsonObject &) {
            return HttpResponse{200, json({{"outputs", QJsonObject{{"image", QJsonObject{{"file", 0}, {"format", "png"}, {"size", 50}}}}}})};
        });
        host.file("j1", 0, "IMAGE");
        const auto remote = provider(host);
        const Result<QString> job = await<QString>([&](Reply<QString> r) { remote->submit(sample(newDir("out4")), r); });
        const JobStatus over = waitDone(*remote, *job);
        QCOMPARE(over.state, QStringLiteral("error"));
        QCOMPARE(over.error.code, QStringLiteral("node_failed"));
    }

    // The engine's reason for a MOSS Image model given no tokenizer is about a command line (#544): Fugue says where the file goes.
    void aHostWithoutTheTokenizerSaysSoInFuguesWords() {
        Host host;
        host.op("submit", [](const QJsonObject &) { return HttpResponse{200, json({{"job", "j1"}})}; });
        host.op("status", [](const QJsonObject &) {
            return HttpResponse{200, json({{"state", "error"},
                                           {"error", QJsonObject{{"code", "node_failed"},
                                                                 {"message", "cannot load component from 'm.safetensors' (the engine said: MOSS-Image requires the official Qwen3.5 tokenizer, pass --tokenizer FILE)"}}}})};
        });
        const auto remote = provider(host);
        const Result<QString> job = await<QString>([&](Reply<QString> r) { remote->submit(sample(newDir("outTok")), r); });
        QVERIFY(job.ok());
        const JobStatus failed = waitDone(*remote, *job);
        QCOMPARE(failed.state, QStringLiteral("error"));
        QCOMPARE(failed.error.code, QStringLiteral("model_missing"));
        QVERIFY2(!failed.error.message.contains("--tokenizer"), qPrintable(failed.error.message));
        QVERIFY2(failed.error.message.contains("paired host"), qPrintable(failed.error.message));
        QVERIFY2(failed.error.hint.contains("tokenizers folder"), qPrintable(failed.error.hint));
    }

    // A host whose helper has not the operation names itself and says how to update its helper, by how it is reached.
    void aHostWithoutTheOperationNamesItselfAndHowToUpdateIt() {
        Host host;
        host.op("submit", [](const QJsonObject &) {
            return HttpResponse{200, json({{"error", QJsonObject{{"code", "input_invalid"}, {"message", "no capability \"image.reconstruct\""}}}})};
        });
        const auto remote = provider(host);
        const Result<QString> job = await<QString>([&](Reply<QString> r) { remote->submit(sample(newDir("outCap")), r); });
        QVERIFY(!job.ok());
        const Error error = job.errors().first();
        QCOMPARE(error.code, QStringLiteral("capability_unavailable"));
        QVERIFY2(error.message.contains("The helper on gx10 can't make a point cloud from a photo"), qPrintable(error.message));
        QVERIFY2(error.hint.contains("`fugue pair gx10`"), qPrintable(error.hint));
        QVERIFY2(error.hint.contains("onnxruntime-cpu"), qPrintable(error.hint));
        QVERIFY(helperLacksCapability(QStringLiteral("image.reconstruct"), QStringLiteral("box"), QStringLiteral("ssh")).hint.contains("fugue pair --ssh box --upgrade"));
        QVERIFY(helperLacksCapability(QStringLiteral("latent.sample"), QStringLiteral("pod"), QStringLiteral("runpod")).hint.contains("updates the pod"));
    }

    void modelMissingAndOutOfMemoryKeepTheirCodes() {
        Host host;
        host.op("submit", [](const QJsonObject &) { return failure(404, QStringLiteral("model_missing"), QStringLiteral("No m.gguf on gx10.")); });
        // A list kept of the host's models that had it (a new pod at the old address, #997) is dropped, so the next run asks the host.
        HostModelCache::shared().record(instance(host), QJsonObject{{"models", QJsonArray{QJsonObject{{"name", "m.gguf"}, {"size", 4}}}}});
        QVERIFY(HostModelCache::shared().cached(instance(host)).known());
        const auto remote = provider(host);
        Result<QString> job = await<QString>([&](Reply<QString> r) { remote->submit(sample(newDir("out5")), r); });
        QVERIFY(!job.ok());
        QCOMPARE(job.errors().first().code, QStringLiteral("model_missing"));
        QVERIFY(job.errors().first().message.contains(QStringLiteral("m.gguf")));
        QVERIFY(!HostModelCache::shared().cached(instance(host)).known());

        Host second;
        second.op("submit", [](const QJsonObject &) { return HttpResponse{200, json({{"job", "j2"}})}; });
        second.op("status", [](const QJsonObject &) {
            return HttpResponse{200, json({{"state", "error"}, {"error", QJsonObject{{"code", "out_of_memory"}, {"message", "No room."}}}})};
        });
        const auto other = provider(second);
        job = await<QString>([&](Reply<QString> r) { other->submit(sample(newDir("out6")), r); });
        QVERIFY(job.ok());
        const JobStatus over = waitDone(*other, *job);
        QCOMPARE(over.state, QStringLiteral("error"));
        QCOMPARE(over.error.code, QStringLiteral("out_of_memory"));

        Host third;
        third.op("submit", [](const QJsonObject &) { return failure(500, QStringLiteral("weird"), QStringLiteral("Boom.")); });
        const auto last = provider(third);
        job = await<QString>([&](Reply<QString> r) { last->submit(sample(newDir("out7")), r); });
        QCOMPARE(job.errors().first().code, QStringLiteral("node_failed"));
    }

    void cancelIsSentAndTheCancelledStatusFollows() {
        Host host;
        bool cancelled = false;
        host.op("submit", [](const QJsonObject &) { return HttpResponse{200, json({{"job", "j1"}})}; });
        host.op("cancel", [&cancelled](const QJsonObject &) {
            cancelled = true;
            return HttpResponse{200, json({{"state", "running"}})};
        });
        host.op("status", [&cancelled](const QJsonObject &) {
            return HttpResponse{200, json({{"state", cancelled ? "cancelled" : "running"}})};
        });
        const auto remote = provider(host);
        const Result<QString> job = await<QString>([&](Reply<QString> r) { remote->submit(sample(newDir("out8")), r); });
        QVERIFY(job.ok());
        const Result<QString> asked = await<QString>([&](Reply<QString> r) { remote->cancel(*job, r); });
        QVERIFY(asked.ok());
        QCOMPARE(host.last("cancel").value("job").toString(), QStringLiteral("j1"));
        QCOMPARE(waitDone(*remote, *job).state, QStringLiteral("cancelled"));
    }

    void aHostThatGoesAwayMidJobFailsTheJob() {
        Host host;
        host.op("submit", [](const QJsonObject &) { return HttpResponse{200, json({{"job", "j1"}})}; });
        host.op("status", [](const QJsonObject &) { return HttpResponse{200, json({{"state", "running"}})}; });
        const auto remote = provider(host);
        const Result<QString> job = await<QString>([&](Reply<QString> r) { remote->submit(sample(newDir("out9")), r); });
        QVERIFY(job.ok());
        host.server.close();
        const JobStatus over = waitDone(*remote, *job);
        QCOMPARE(over.state, QStringLiteral("error"));
        QCOMPARE(over.error.code, QStringLiteral("provider_unreachable"));
    }

    void unknownJobs() {
        Host host;
        const auto remote = provider(host);
        QCOMPARE(await<JobStatus>([&](Reply<JobStatus> r) { remote->status("nope", r); }).errors().first().code, QStringLiteral("unknown_run"));
        QCOMPARE(await<JobResult>([&](Reply<JobResult> r) { remote->result("nope", r); }).errors().first().code, QStringLiteral("unknown_run"));
    }
};

QTEST_GUILESS_MAIN(TestRemoteHelperProvider)
#include "test_remote_helper_provider.moc"
