// The models of a paired helper (#735, spec 8.7): the list the host answers to `POST /fugue/v1/models`, kept per host, refreshed
// without blocking, and read by the pickers and readiness.
//
// Seam: HostModelCache against a fake host (tests/engine/fake_http.h) that speaks the contract; no helper, no network.

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QtTest>

#include <atomic>
#include <thread>

#include "engine/host_downloads.h"
#include "engine/host_fetch.h"
#include "engine/file_hashes.h"
#include "engine/host_models.h"
#include "engine/model_library.h"
#include "engine/model_offers.h"
#include "engine/port_type.h"
#include "engine/registry.h"
#include "engine/remote_helper_provider.h"
#include "engine/upload_speed.h"
#include "engine/result_cache.h"
#include "engine/rw_lock.h"
#include "engine/run_targets.h"
#include "fake_http.h"
#include "../../helper/src/model_pick.h"
#include "provider_support.h"

using namespace fugue;
using fugue::test::FakeHttpServer;
using fugue::test::HttpRequest;
using fugue::test::HttpResponse;

namespace {

const QByteArray kKey = "tailnet-key-0123";
const QString kHash = QStringLiteral("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");

QByteArray json(const QJsonObject &object) { return QJsonDocument(object).toJson(QJsonDocument::Compact); }

QJsonObject entry(const QString &name, qint64 size, const QString &sha, const QString &family = {}) {
    return QJsonObject{{"name", name}, {"size", double(size)}, {"sha256", sha.isEmpty() ? QJsonValue() : QJsonValue(sha)},
                       {"folder", name.section('/', 0, 0)}, {"family", family.isEmpty() ? QJsonValue() : QJsonValue(family)}};
}

QJsonObject reply(const QJsonArray &models, int hashing = 0) {
    return QJsonObject{{"models", models}, {"truncated", false}, {"unhashed", 0}, {"hashing", hashing}, {"hash_started", 0}};
}

} // namespace

class TestHostModels : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    FakeHttpServer m_host;

    ProviderInstance instance(const QString &name = QStringLiteral("gx10")) const {
        ProviderInstance made;
        made.name = name;
        made.type = QStringLiteral("fugue-helper");
        made.address = QStringLiteral("http://gx10.example:8787"); // a paired host's (not this machine's) address, as isPairedHelper tells
        made.key = QString::fromLatin1(kKey);
        return made;
    }

    // How a refresh reaches the host: the same instance, at the fake.
    HostModelCache::Make reach() const {
        return [this](const ProviderInstance &paired) {
            ProviderInstance atTheFake = paired;
            atTheFake.address = QString::fromLatin1(m_host.origin());
            return createProvider(atTheFake);
        };
    }

    HostModelCache cache() const { return HostModelCache(m_dir.filePath(QStringLiteral("kept"))); }

    void answer(const QJsonObject &body, int status = 200) {
        m_host.on("POST", "/fugue/v1/models", [body, status](const HttpRequest &request) {
            if (request.headers.value("authorization") != "Bearer " + kKey)
                return HttpResponse{401, json({{"error", QJsonObject{{"code", "unauthorized"}, {"message", "no"}}}})};
            return HttpResponse{status, json(body)};
        });
    }

    HostModelList refreshed(HostModelCache &kept, bool hash = false, const QStringList &names = {}) {
        HostModelList got;
        bool done = false;
        kept.refresh(instance(), hash, names, [&](const HostModelList &list) { got = list; done = true; }, reach());
        const bool answered = fugue::test::waitUntil([&] { return done; }, 5000);
        Q_UNUSED(answered); // an unanswered refresh shows as an empty list in the caller's own checks
        return got;
    }

private slots:
    void initTestCase() {
        QVERIFY(m_host.listen());
        RemoteHelperProvider::setTimingForTest(20, 50); // a status poll every 20 ms, a lost chunk resumed after 50 ms
    }

    void aRefreshKeepsTheHostsListAndReadsBackFromTheFile() {
        answer(reply(QJsonArray{entry("diffusion_models/z.gguf", 4000, kHash, "Z-Image"), entry("vae/ae.safetensors", 300, "")}));
        HostModelCache kept = cache();
        QVERIFY(!kept.cached(instance()).known()); // nothing yet
        const HostModelList list = refreshed(kept);
        QVERIFY(list.known());
        QVERIFY(list.error.isEmpty());
        QCOMPARE(list.models.size(), 2);
        // A second cache over the same folder (the next process) has it.
        HostModelCache again = cache();
        const HostModelList read = again.cached(instance());
        QCOMPARE(read.models.size(), 2);
        QCOMPARE(read.models.at(0).placing({"diffusion_models"}).name, QStringLiteral("z.gguf")); // relative to the type folder
        QCOMPARE(read.models.at(0).handleHash(), "sha256:" + kHash);
        QCOMPARE(read.models.at(0).family, QStringLiteral("Z-Image"));
        QVERIFY(read.models.at(1).sha256.isEmpty()); // not hashed yet: unknown, not wrong
        QVERIFY(read.byHash("sha256:" + kHash));
        QVERIFY(!read.byHash("sha256:" + QString(64, 'b')));
        QVERIFY(!read.byHash(QStringLiteral("not a hash")));
    }

    // A RunPod pod's list is that pod's (#997): a new pod at the same address has none of the old one's models. A host's model_missing
    // drops the kept list, so the next run asks instead of trusting it again.
    void aListIsThePodsAndAModelMissingDropsIt() {
        answer(reply(QJsonArray{entry("diffusion_models/z.gguf", 4000, kHash, "Z-Image")}));
        HostModelCache kept = cache();
        const HostModelList list = refreshed(kept);
        QVERIFY(list.known());
        ProviderInstance pod = instance();
        pod.pod = QStringLiteral("pod1");
        kept.record(pod, reply(QJsonArray{entry("diffusion_models/z.gguf", 4000, kHash, "Z-Image")}));
        QVERIFY(kept.cached(pod).known());
        ProviderInstance next = pod;
        next.pod = QStringLiteral("pod2");
        QVERIFY(!kept.cached(next).known());
        kept.forget(pod);
        QVERIFY(!kept.cached(pod).known());
        QVERIFY(!cache().cached(pod).known()); // the file is gone, not only this process's copy
        QVERIFY(kept.cached(instance()).known()); // the list kept with no pod named is another
    }

    void aFailureKeepsTheLastListAndWhenItWasFetched() {
        answer(reply(QJsonArray{entry("vae/ae.safetensors", 300, kHash)}));
        HostModelCache kept = cache();
        const QDateTime first = refreshed(kept).fetchedAt;
        QVERIFY(first.isValid());
        m_host.on("POST", "/fugue/v1/models", [](const HttpRequest &) {
            return HttpResponse{500, json({{"error", QJsonObject{{"code", "helper_failed"}, {"message", "boom"}}}})};
        });
        const HostModelList failed = refreshed(kept);
        QCOMPARE(failed.models.size(), 1); // the last good list
        QCOMPARE(failed.fetchedAt.toSecsSinceEpoch(), first.toSecsSinceEpoch());
        QVERIFY(failed.error.contains("boom"));
        QVERIFY(kept.cached(instance()).error.contains("boom")); // and the file says so for the picker
    }

    void anOldHelperWithoutTheOperationIsUnknownNotEmpty() {
        m_host.on("POST", "/fugue/v1/models", [](const HttpRequest &) {
            return HttpResponse{404, json({{"error", QJsonObject{{"code", "not_found"}, {"message", "HTTP 404"}}}})};
        });
        HostModelCache kept = cache();
        const HostModelList list = refreshed(kept);
        QVERIFY(!list.supported);
        QVERIFY(list.models.isEmpty());
        QVERIFY(list.known());
        QVERIFY(!kept.hostsHavingAll({instance()}, {"sha256:" + kHash}).contains("gx10"));
    }

    void hashingIsAskedForOnlyOnRequestAndNamesTheFiles() {
        answer(reply(QJsonArray{entry("diffusion_models/z.gguf", 4000, "")}, 1));
        HostModelCache kept = cache();
        refreshed(kept);
        QJsonObject body = QJsonDocument::fromJson(m_host.requestsTo("POST", "/fugue/v1/models").last().body).object();
        QVERIFY(!body.contains("hash"));
        const HostModelList list = refreshed(kept, true, {QStringLiteral("diffusion_models/z.gguf")});
        body = QJsonDocument::fromJson(m_host.requestsTo("POST", "/fugue/v1/models").last().body).object();
        QCOMPARE(body.value("hash").toBool(), true);
        QCOMPARE(body.value("names").toArray().first().toString(), QStringLiteral("diffusion_models/z.gguf"));
        QCOMPARE(list.hashing, 1); // the host says it is hashing
    }

    void staleMeansNeverFetchedOrOlderThanTheTtl() {
        HostModelList list;
        QVERIFY(HostModelCache::stale(list, 300));
        list.fetchedAt = QDateTime::currentDateTimeUtc().addSecs(-100);
        QVERIFY(!HostModelCache::stale(list, 300));
        list.fetchedAt = QDateTime::currentDateTimeUtc().addSecs(-400);
        QVERIFY(HostModelCache::stale(list, 300));
    }

    void refreshStaleAsksOnlyThePairedHelpersWhoseListIsOld() {
        answer(reply(QJsonArray{entry("vae/ae.safetensors", 300, kHash)}));
        HostModelCache kept = cache();
        QDir(m_dir.filePath("kept")).removeRecursively();
        const int before = int(m_host.requestsTo("POST", "/fugue/v1/models").size());
        ProviderInstance local; // not a paired helper: no address
        local.name = QStringLiteral("Fugue helper");
        local.type = QStringLiteral("fugue-helper");
        int changed = 0;
        kept.refreshStale({local, instance()}, 300, [&changed](const HostModelList &) { ++changed; }, reach());
        QTRY_COMPARE_WITH_TIMEOUT(changed, 1, 5000);
        QCOMPARE(int(m_host.requestsTo("POST", "/fugue/v1/models").size()), before + 1);
        kept.refreshStale({instance()}, 300, [&changed](const HostModelList &) { ++changed; }, reach()); // fresh now: no request
        QTest::qWait(50);
        QCOMPARE(int(m_host.requestsTo("POST", "/fugue/v1/models").size()), before + 1);
        QCOMPARE(changed, 1);
    }

    void aSecondRefreshWhileOneIsOutJoinsIt() {
        answer(reply(QJsonArray{entry("vae/ae.safetensors", 300, kHash)}));
        HostModelCache kept = cache();
        const int before = int(m_host.requestsTo("POST", "/fugue/v1/models").size());
        int done = 0;
        kept.refresh(instance(), false, {}, [&done](const HostModelList &) { ++done; }, reach());
        kept.refresh(instance(), false, {}, [&done](const HostModelList &) { ++done; }, reach());
        QTRY_COMPARE_WITH_TIMEOUT(done, 2, 5000);
        QCOMPARE(int(m_host.requestsTo("POST", "/fugue/v1/models").size()), before + 1);
    }

    void hostsHavingAllAreTheOnesThatListEveryHash() {
        answer(reply(QJsonArray{entry("diffusion_models/z.gguf", 4000, kHash), entry("vae/ae.safetensors", 300, QString(64, 'c'))}));
        HostModelCache kept = cache();
        refreshed(kept);
        ProviderInstance other = instance(QStringLiteral("spark")); // same address, its own list: none kept
        const QString one = "sha256:" + kHash, two = "sha256:" + QString(64, 'c');
        QCOMPARE(kept.hostsHavingAll({other, instance()}, {one, two}), QStringList{QStringLiteral("gx10")});
        QCOMPARE(kept.hostsHavingAll({instance()}, {one, "sha256:" + QString(64, 'd')}), QStringList());
        QCOMPARE(kept.availability({instance()}, {QJsonObject{{"hash", one}}}).host, QStringLiteral("gx10"));
        QCOMPARE(kept.availability({instance()}, {QJsonObject{{"name", "x"}}}).host, QString()); // no hash: no host
        ProviderInstance disabled = instance();
        disabled.enabled = false;
        QVERIFY(kept.hostsHavingAll({disabled}, {one}).isEmpty());
    }

    // #735 case a: gx10 has the diffusion model but not the VAE the same nodes need: it does not count, and says why.
    void aHostCountsOnlyWhenItHasEveryMissingModel() {
        answer(reply(QJsonArray{entry("diffusion_models/z.gguf", 4000, kHash)}));
        HostModelCache kept = cache();
        refreshed(kept);
        const QJsonObject diffusion{{"hash", "sha256:" + kHash}}, vae{{"hash", "sha256:" + QString(64, 'f')}};
        QCOMPARE(kept.availability({instance()}, {diffusion}).host, QStringLiteral("gx10"));
        const HostAvailability both = kept.availability({instance()}, {diffusion, vae});
        QVERIFY(both.host.isEmpty());
        QVERIFY2(both.why.contains("gx10 has it, but"), qPrintable(both.why));
    }

    // The host must also have the document's hashed models that are local only.
    void aHostWithoutALocalOnlyModelOfTheDocumentDoesNotCount() {
        answer(reply(QJsonArray{entry("diffusion_models/z.gguf", 4000, kHash)}));
        HostModelCache kept = cache();
        refreshed(kept);
        const QJsonObject diffusion{{"hash", "sha256:" + kHash}};
        const QJsonObject vae{{"hash", "sha256:" + QString(64, 'f')}, {"name", "ae.safetensors"}};
        const HostAvailability answer = kept.availability({instance()}, {diffusion}, {vae});
        QVERIFY(answer.host.isEmpty());
        QCOMPARE(answer.why, QStringLiteral("gx10 does not have ae.safetensors."));
    }

    // hasFunction over the kept list: by hash, and a file not hashed yet as the helper's look() finds it: in any folder (hosts use
    // ComfyUI's folder names, "loras", where Fugue's types say "lora"), by its path, its end or its file name, and by size when the handle
    // has one. A list that is unknown or whose last refresh failed says Unknown; a name a provider serves is no file.
    void hasFunctionMatchesAsTheHelperFindsAFile() {
        answer(reply(QJsonArray{entry("diffusion_models/z.gguf", 4000, kHash), entry("loras/flux.safetensors", 50, ""),
                                entry("loras/style/deep.safetensors", 60, ""), entry("plain.safetensors", 80, "")}));
        HostModelCache kept(m_dir.filePath(QStringLiteral("kept-has"))); // its own folder: nothing asked yet
        const HostHasFn has = kept.hasFunction({instance()});
        const auto file = [](const QString &resource, const QString &name, double size = -1) {
            QJsonObject handle{{"resource", resource}, {"name", name}};
            if (size >= 0)
                handle.insert("size", size);
            return handle;
        };
        QCOMPARE(has("gx10", file("fugue/lora", "flux.safetensors", 50)), HostHas::Unknown); // never asked
        refreshed(kept);
        QCOMPARE(has("gx10", QJsonObject{{"hash", "sha256:" + kHash}}), HostHas::Has);
        QCOMPARE(has("gx10", QJsonObject{{"hash", "sha256:" + QString(64, 'b')}}), HostHas::Lacks);
        QCOMPARE(has("gx10", file("fugue/lora", "flux.safetensors", 50)), HostHas::Has);         // "loras/" on the host, "lora" here
        QCOMPARE(has("gx10", file("fugue/lora", "flux.safetensors")), HostHas::Lacks);           // a name alone is not this file (#848)
        QCOMPARE(has("gx10", file("fugue/lora", "flux.safetensors", 70)), HostHas::Lacks);       // another size: not this file
        QCOMPARE(has("gx10", file("fugue/diffusion-model", "z.gguf", 4000)), HostHas::Has);      // "diffusion_models/" on the host
        QCOMPARE(has("gx10", file("fugue/lora", "deep.safetensors", 60)), HostHas::Has);         // in a subfolder, by its file name
        QCOMPARE(has("gx10", file("fugue/lora", "style/deep.safetensors", 60)), HostHas::Has);   // by the end of its path
        QCOMPARE(has("gx10", file("fugue/checkpoint", "plain.safetensors", 80)), HostHas::Has);  // straight in a root
        QCOMPARE(has("gx10", file("fugue/lora", "other.safetensors")), HostHas::Lacks);
        // #848: a pick on gx10 carrying another host's hash of its file: gx10's unhashed copy is found by the size the pick carries.
        QJsonObject podHashed = file("fugue/lora", "flux.safetensors", 50);
        podHashed.insert("hash", "sha256:" + QString(64, 'b'));
        QCOMPARE(has("gx10", podHashed), HostHas::ByName);
        podHashed.remove("size");
        QCOMPARE(has("gx10", podHashed), HostHas::Lacks); // without the size nothing says it is this file
        QCOMPARE(has("gx10", file("fugue/checkpoint", "fal-ai/flux/schnell")), HostHas::NotAHost); // a name a provider serves, no file
        QCOMPARE(has("elsewhere", file("fugue/lora", "flux.safetensors")), HostHas::NotAHost);
        m_host.on("POST", "/fugue/v1/models", [](const HttpRequest &) {
            return HttpResponse{500, json({{"error", QJsonObject{{"code", "helper_failed"}, {"message", "boom"}}}})};
        });
        refreshed(kept);
        QCOMPARE(has("gx10", file("fugue/lora", "flux.safetensors", 50)), HostHas::Unknown); // the last refresh failed: no claim
    }

    // The run thread asks a host itself (askHostsOnce) and keeps the reply with record(), while the window's thread refreshes the same cache:
    // many interleaved calls, no shared refresh state touched from two threads.
    void aRunThreadsAskAndTheWindowsRefreshInterleaveSafely() {
        answer(reply(QJsonArray{entry("diffusion_models/z.gguf", 4000, kHash)}));
        HostModelCache kept = cache();
        std::atomic<bool> stop{false};
        std::atomic<int> asks{0};
        QThread *runThread = QThread::create([&] {
            while (!stop.load()) {
                askHostsOnce({instance()}, {QStringLiteral("gx10")}, 3000, reach(), nullptr, &kept);
                ++asks;
            }
        });
        runThread->start();
        for (int i = 0; i < 20; ++i)
            refreshed(kept);
        QTRY_VERIFY(asks.load() >= 3);
        stop = true;
        // The fake host answers from this thread: it keeps running until the run thread's last ask is answered, or that ask waits out its 3 s.
        QVERIFY(fugue::test::waitUntil([&] { return runThread->isFinished(); }, 10000));
        QVERIFY(runThread->wait(10000));
        delete runThread;
        // Every ask has its answer now, so no request of this test lands in the next one's count.
        QVERIFY(kept.cached(instance()).known());
        QCOMPARE(kept.cached(instance()).models.size(), 1);
    }

    // The pre-run check's ask reaches the host's models operation once, keeps the reply, and the real hasFunction then decides on it.
    void askingAHostOnceReachesItsModelsOperationAndKeepsTheList() {
        answer(reply(QJsonArray{entry("diffusion_models/z.gguf", 4000, kHash)}));
        HostModelCache kept(m_dir.filePath(QStringLiteral("kept-ask")));
        const HostHasFn has = kept.hasFunction({instance()});
        const QJsonObject wanted{{"hash", "sha256:" + kHash}};
        QCOMPARE(has("gx10", wanted), HostHas::Unknown);
        const int before = int(m_host.requestsTo("POST", "/fugue/v1/models").size());
        askHostsOnce({instance()}, {QStringLiteral("gx10")}, 5000, reach(), nullptr, &kept);
        QCOMPARE(int(m_host.requestsTo("POST", "/fugue/v1/models").size()), before + 1);
        QCOMPARE(has("gx10", wanted), HostHas::Has);
        QCOMPARE(has("gx10", QJsonObject{{"hash", "sha256:" + QString(64, 'c')}}), HostHas::Lacks);
    }

    // A wait for a host's list does not start when the check was aborted already (a Cancel or another Run).
    void askingAHostOnceDoesNotWaitAfterAnAbort() {
        answer(reply({}));
        HostModelCache kept = cache();
        CheckAbort abort;
        abort.abort();
        const int before = int(m_host.requestsTo("POST", "/fugue/v1/models").size());
        askHostsOnce({instance()}, {QStringLiteral("gx10")}, 8000, reach(), &abort, &kept);
        QCOMPARE(int(m_host.requestsTo("POST", "/fugue/v1/models").size()), before); // the wait did not run
    }

    // Case b: a list whose last refresh failed, or older than 10 minutes, does not make a model available.
    void aListWithAnErrorOrTooOldDoesNotCount() {
        answer(reply(QJsonArray{entry("diffusion_models/z.gguf", 4000, kHash)}));
        HostModelCache kept = cache();
        refreshed(kept);
        const QJsonObject diffusion{{"hash", "sha256:" + kHash}};
        QVERIFY(kept.availability({instance()}, {diffusion}, {}, QDateTime::currentDateTimeUtc().addSecs(700)).why.contains("older than 10 minutes"));
        m_host.on("POST", "/fugue/v1/models", [](const HttpRequest &) {
            return HttpResponse{500, json({{"error", QJsonObject{{"code", "helper_failed"}, {"message", "boom"}}}})};
        });
        refreshed(kept);
        const HostAvailability failed = kept.availability({instance()}, {diffusion});
        QVERIFY(failed.host.isEmpty());
        QVERIFY2(failed.why.contains("could not be refreshed"), qPrintable(failed.why));
        QVERIFY(!HostModelCache::stale(kept.cached(instance()), 300)); // a failed try counts: a host that is down is not asked in a loop
    }

    // A request to hash that comes while a refresh is out is sent after it, never dropped.
    void aHashRequestDuringARefreshIsSentAfterIt() {
        answer(reply(QJsonArray{entry("diffusion_models/z.gguf", 4000, "")}, 0));
        HostModelCache kept = cache();
        const int before = int(m_host.requestsTo("POST", "/fugue/v1/models").size());
        int plain = 0, hashed = 0;
        kept.refresh(instance(), false, {}, [&plain](const HostModelList &) { ++plain; }, reach());
        kept.refresh(instance(), true, {QStringLiteral("diffusion_models/z.gguf")}, [&hashed](const HostModelList &) { ++hashed; }, reach());
        QTRY_VERIFY_WITH_TIMEOUT(plain == 1 && hashed == 1, 5000);
        const QList<HttpRequest> sent = m_host.requestsTo("POST", "/fugue/v1/models");
        QCOMPARE(int(sent.size()), before + 2);
        QVERIFY(!QJsonDocument::fromJson(sent.at(before).body).object().contains("hash"));
        const QJsonObject second = QJsonDocument::fromJson(sent.at(before + 1).body).object();
        QCOMPARE(second.value("hash").toBool(), true);
        QCOMPARE(second.value("names").toArray().first().toString(), QStringLiteral("diffusion_models/z.gguf"));
    }

    // What a host says is data: names that step out of a folder or carry control characters are dropped, a huge list is cut.
    void aHostsListIsSanitised() {
        QJsonArray many;
        for (const QString &bad : {QStringLiteral("../etc/passwd"), QStringLiteral("/abs/x.gguf"), QStringLiteral("a\\b.gguf"), QStringLiteral("vae/\x1b[31mred.gguf"), QString(600, 'a')})
            many.append(entry(bad, 1, kHash));
        many.append(entry("vae/ok.safetensors", 1, kHash, "Fam\x1bily"));
        const HostModelList list = HostModelList::fromJson(QJsonObject{{"models", many}});
        QCOMPARE(list.models.size(), 1);
        QCOMPARE(list.models.first().name, QStringLiteral("vae/ok.safetensors"));
        QVERIFY(!list.models.first().family.contains(QChar(0x1b)));
        QJsonArray huge;
        for (int i = 0; i < 4100; ++i)
            huge.append(entry(QStringLiteral("vae/%1.safetensors").arg(i), 1, ""));
        QCOMPARE(HostModelList::fromJson(QJsonObject{{"models", huge}}).models.size(), 4000);
        // The root that holds a file (the model library opens its folder over sftp): an absolute path that stays where it says, else none.
        const auto rootOf = [](const QString &root) {
            QJsonObject file = entry("vae/ok.safetensors", 1, kHash);
            file.insert("root", root);
            const HostModelList read = HostModelList::fromJson(HostModelList::fromJson(QJsonObject{{"models", QJsonArray{file}}}).toJson());
            return std::pair{read.models.value(0).root, read.models.value(0).rootRefused};
        };
        QCOMPARE(rootOf("/home/b/fugue-cache"), (std::pair{QString("/home/b/fugue-cache"), false}));
        // A root not said is not a root refused, and the difference survives the save and the load.
        QCOMPARE(rootOf(QString()), (std::pair{QString(), false}));
        for (const QString &bad : {QStringLiteral("models"), QStringLiteral("/m/../etc"), QStringLiteral("/m/\x1b[31m"), QStringLiteral("/m\\n")})
            QCOMPARE(rootOf(bad), (std::pair{QString(), true}));
    }

    // ---- #735 step 2: the host fetches a model by its source ----

private:
    static QJsonObject withFetch(QJsonObject list, bool enabled = true, qint64 free = 50000000000, const QJsonArray &hosts = QJsonArray{"huggingface.co"}) {
        list.insert("fetch", QJsonObject{{"enabled", enabled}, {"free_bytes", double(free)}, {"quota_bytes", QJsonValue()}, {"hosts", hosts}});
        return list;
    }
    static QUrl hubSource(const QString &commit = QString(40, 'a')) {
        return QUrl(QStringLiteral("https://huggingface.co/o/r/resolve/%1/z/ae.safetensors").arg(commit));
    }

private slots:
    void aListRemembersWhatTheHostCanFetch() {
        answer(withFetch(reply(QJsonArray{}), true, 123456789));
        HostModelCache kept = cache();
        refreshed(kept);
        const HostModelList read = cache().cached(instance()); // from the file: the next process
        QVERIFY(read.fetchEnabled);
        QCOMPARE(read.fetchFreeBytes, qint64(123456789));
        QCOMPARE(read.fetchQuotaBytes, qint64(-1));
        QCOMPARE(read.fetchHosts, QStringList{"huggingface.co"});
        // A host that says nothing (an old helper, or none with --cache) fetches nothing.
        answer(reply(QJsonArray{}));
        refreshed(kept);
        QVERIFY(!cache().cached(instance()).fetchEnabled);
    }

    void aHostIsOfferedOnlyForASourceItCanFetchAndHasRoomFor() {
        answer(withFetch(reply(QJsonArray{}), true, 5000));
        HostModelCache kept = cache();
        refreshed(kept);
        const QList<ProviderInstance> hosts{instance()};
        QCOMPARE(hostFetchOffers(hosts, kept, hubSource(), 4000).size(), 1);
        QCOMPARE(hostFetchOffers(hosts, kept, hubSource(), 4000).first().host, QStringLiteral("gx10"));
        QCOMPARE(hostFetchOffers(hosts, kept, hubSource(), 6000).size(), 0); // does not fit its cache
        QCOMPARE(hostFetchOffers(hosts, kept, hubSource(), 0).size(), 0);    // no size recorded: the host checks the size
        QCOMPARE(hostFetchOffers(hosts, kept, QUrl("https://huggingface.co/o/r/resolve/main/f.safetensors"), 100).size(), 0); // a branch moves
        QCOMPARE(hostFetchOffers(hosts, kept, QUrl("http://huggingface.co/o/r/resolve/" + QString(40, 'a') + "/f.safetensors"), 100).size(), 0);
        QCOMPARE(hostFetchOffers(hosts, kept, QUrl("https://example.org/f.safetensors"), 100).size(), 0); // not in its allow-list
        answer(withFetch(reply(QJsonArray{}), true, 5000, QJsonArray{"huggingface.co", "models.example.org"}));
        refreshed(kept);
        QCOMPARE(hostFetchOffers(hosts, kept, QUrl("https://models.example.org/f.safetensors"), 100).size(), 1);
        const QUrl release("https://github.com/ZhengPeng7/BiRefNet/releases/download/v1/BiRefNet-general-epoch_244.onnx");
        QCOMPARE(hostFetchOffers(hosts, kept, release, 100).size(), 0); // a helper that does not list github.com refuses it
        answer(withFetch(reply(QJsonArray{}), true, 5000, QJsonArray{"huggingface.co", "github.com"}));
        refreshed(kept);
        QCOMPARE(hostFetchOffers(hosts, kept, release, 100).size(), 1);
        QVERIFY(isPinnedGithubReleaseSource(release));
        for (const char *bad : {"https://github.com/o/r/releases/latest/download/f.onnx", "https://github.com/o/r/releases/download/latest/f.onnx",
                                "https://github.com/o/r/releases/tag/v1", "https://github.com/o/r/raw/main/f.onnx", "https://github.com/o/r/releases/download/v1/d/f.onnx",
                                "https://github.com/o/r/releases/download/v1/f.onnx?x=1", "http://github.com/o/r/releases/download/v1/f.onnx",
                                "https://github.com:444/o/r/releases/download/v1/f.onnx", "https://www.github.com/o/r/releases/download/v1/f.onnx",
                                "https://github.com/o/r/releases/download/../f.onnx"}) {
            QVERIFY2(!isPinnedGithubReleaseSource(QUrl(bad)), bad);
            QCOMPARE(hostFetchOffers(hosts, kept, QUrl(bad), 100).size(), 0);
        }
        answer(withFetch(reply(QJsonArray{}), false));
        refreshed(kept);
        QCOMPARE(hostFetchOffers(hosts, kept, hubSource(), 100).size(), 0); // its helper has no --cache
    }

private:
    // A fake `fetch`: queued, then running with bytes, then done (the file then in the host's list), or failed.
    struct FetchScript {
        QStringList states; // the answers of fetch_status, in order, the last one repeated
        QJsonObject failure;
        int polls = 0;
        QJsonObject fetchBody;
        bool cancelled = false;
    };
    std::shared_ptr<FetchScript> scriptFetch(const QStringList &states, const QJsonArray &listedAfter = {}) {
        auto script = std::make_shared<FetchScript>();
        script->states = states;
        m_host.on("POST", "/fugue/v1/fetch", [script](const HttpRequest &request) {
            if (request.headers.value("authorization") != "Bearer " + kKey)
                return HttpResponse{401, json({{"error", QJsonObject{{"code", "unauthorized"}, {"message", "no"}}}})};
            script->fetchBody = QJsonDocument::fromJson(request.body).object();
            return HttpResponse{200, json({{"name", script->fetchBody.value("name")}, {"state", "queued"}, {"received", 0}, {"size", script->fetchBody.value("size")}})};
        });
        m_host.on("POST", "/fugue/v1/fetch_status", [script](const HttpRequest &) {
            const QString state = script->states.value(std::min<int>(script->polls++, int(script->states.size()) - 1));
            QJsonObject out{{"name", script->fetchBody.value("name")}, {"state", state.section(':', 0, 0)}, {"size", 4000},
                            {"received", state.contains(':') ? state.section(':', 1).toInt() : 0}};
            if (state == QLatin1String("failed"))
                out.insert("error", script->failure);
            return HttpResponse{200, json(out)};
        });
        m_host.on("POST", "/fugue/v1/fetch_cancel", [script](const HttpRequest &) {
            script->cancelled = true;
            script->states = {QStringLiteral("cancelled")};
            script->polls = 0;
            return HttpResponse{200, json({{"state", "cancelled"}})};
        });
        answer(withFetch(reply(listedAfter)));
        return script;
    }
    HostFetchJob fetchJob() const {
        HostFetchJob job;
        job.name = QStringLiteral("vae/ae.safetensors");
        job.sha256 = "sha256:" + kHash;
        job.size = 4000;
        job.source = hubSource();
        return job;
    }

private slots:
    void theHostFetchesPollsItsProgressAndKeepsTheNewList() {
        const auto script = scriptFetch({"running:1000", "running:3000", "done"}, QJsonArray{entry("vae/ae.safetensors", 4000, kHash)});
        HostModelCache kept = cache();
        QList<qint64> got;
        const Errors errors = fetchOnHost(instance(), fetchJob(), [&](qint64 received, qint64) { got << received; }, [] { return false; }, reach(), 20, &kept);
        QVERIFY2(errors.isEmpty(), qPrintable(errors.isEmpty() ? QString() : errors.first().message));
        QCOMPARE(script->fetchBody.value("name").toString(), QStringLiteral("vae/ae.safetensors"));
        QCOMPARE(script->fetchBody.value("sha256").toString(), kHash); // bare hex, as the host reads it
        QCOMPARE(script->fetchBody.value("size").toInt(), 4000);
        QCOMPARE(script->fetchBody.value("source").toString(), hubSource().toString());
        QVERIFY(got.contains(1000) && got.contains(3000)); // the progress, in bytes
        // The host's list is read again at the end and kept: the file is there now.
        QVERIFY(kept.cached(instance()).byHash("sha256:" + kHash));
    }

    void aRefusalOfTheHostIsTheDownloadsError() {
        const auto script = scriptFetch({"running:10", "failed"});
        script->failure = QJsonObject{{"code", "fetch_hash_mismatch"}, {"message", "the downloaded file's sha256 is not the one asked for"}};
        const Errors errors = fetchOnHost(instance(), fetchJob(), {}, [] { return false; }, reach(), 20);
        QCOMPARE(errors.size(), 1);
        QCOMPARE(errors.first().code, QStringLiteral("download_failed"));
        QVERIFY(errors.first().message.contains("gx10") && errors.first().message.contains("sha256"));
        // A host that refuses at once (no --cache) says what to do.
        m_host.on("POST", "/fugue/v1/fetch", [](const HttpRequest &) {
            return HttpResponse{400, json({{"error", QJsonObject{{"code", "fetch_disabled"}, {"message", "this helper has no --cache folder"}}}})};
        });
        const Errors disabled = fetchOnHost(instance(), fetchJob(), {}, [] { return false; }, reach(), 20);
        QCOMPARE(disabled.size(), 1);
        QVERIFY(disabled.first().hint.contains("--cache"));
    }

    void aStatusPollThatGetsNoAnswerIsAskedAgain() {
        const auto script = scriptFetch({"running:10", "done"}, QJsonArray{entry("vae/ae.safetensors", 4000, kHash)});
        auto failures = std::make_shared<int>(0);
        m_host.on("POST", "/fugue/v1/fetch_status", [script, failures](const HttpRequest &) {
            if (++*failures <= 2) // two polls lost: a hiccup of the line
                return HttpResponse{502, json({{"error", QJsonObject{{"code", "x"}, {"message", "bad gateway"}}}})};
            const QString state = script->states.value(std::min<int>(script->polls++, int(script->states.size()) - 1));
            return HttpResponse{200, json({{"name", script->fetchBody.value("name")}, {"state", state.section(':', 0, 0)}, {"size", 4000}, {"received", 10}})};
        });
        HostModelCache kept = cache();
        QVERIFY(fetchOnHost(instance(), fetchJob(), {}, [] { return false; }, reach(), 20, &kept).isEmpty());
        // Four lost polls in a row end it.
        *failures = -100;
        m_host.on("POST", "/fugue/v1/fetch_status", [](const HttpRequest &) { return HttpResponse{502, json({{"error", QJsonObject{{"code", "x"}, {"message", "bad gateway"}}}})}; });
        QCOMPARE(fetchOnHost(instance(), fetchJob(), {}, [] { return false; }, reach(), 20, &kept).size(), 1);
    }

    void aStopAsksTheHostToCancel() {
        const auto script = scriptFetch({"running:100"});
        int calls = 0;
        const Errors errors = fetchOnHost(instance(), fetchJob(), {}, [&calls] { return ++calls > 2; }, reach(), 20);
        QVERIFY(script->cancelled);
        QCOMPARE(errors.size(), 1);
        QCOMPARE(errors.first().code, QStringLiteral("cancelled"));
    }

    // ---- #756: a file of this computer sent into the host's cache ----

private:
    // A fake host that takes models by upload: describe lists it, the chunks are kept by offset, the end says done (the file then in its list).
    struct UploadScript {
        QByteArray received;
        QJsonObject beginBody;
        QJsonObject endBody; // the end names the file it ends: the host answers done only for that name
        int chunks = 0;
        int loseChunk = 0;      // the n-th chunk (1-based) answers 502 once
        bool cancelled = false;
        int cancels = 0;        // upload_cancel requests that came
        int dropCancels = 0;    // the first n of them lose their connection unanswered
        bool holdChunks = false; // a chunk is never answered
        int held = 0;
        std::function<void()> onCancel; // runs when an upload_cancel arrives, before it is answered
        QString endCode;        // an error code for upload_end
        int hashingBegins = 0;  // the first n begins answer "hashing": the host reads a kept part again (#826)
        int begins = 0;
    };
    std::shared_ptr<UploadScript> scriptUpload(bool takesModels = true, qint64 chunkMost = 4096) {
        auto script = std::make_shared<UploadScript>();
        m_host.on("POST", "/fugue/v1/describe", [takesModels, chunkMost](const HttpRequest &) {
            QJsonArray operations{"models", "upload"};
            if (takesModels)
                operations.append("upload_model");
            return HttpResponse{200, json({{"operations", operations}, {"upload", QJsonObject{{"chunk_most", double(chunkMost)}}}})};
        });
        m_host.on("POST", "/fugue/v1/upload_begin", [script](const HttpRequest &request) {
            script->beginBody = QJsonDocument::fromJson(request.body).object();
            if (++script->begins <= script->hashingBegins)
                return HttpResponse{200, json({{"id", "model-" + script->beginBody.value("sha256").toString()}, {"state", "hashing"}, {"received", 0}, {"hashed", 0},
                                               {"size", script->beginBody.value("size")}})};
            return HttpResponse{200, json({{"id", "model-" + script->beginBody.value("sha256").toString()}, {"state", "receiving"},
                                          {"received", script->received.size()}, {"size", script->beginBody.value("size")}})};
        });
        m_host.on("POST", "/fugue/v1/upload_chunk", [script](const HttpRequest &request) {
            if (script->holdChunks) {
                ++script->held;
                HttpResponse hold;
                hold.hold = true;
                return hold;
            }
            if (script->loseChunk > 0 && ++script->chunks == script->loseChunk)
                return HttpResponse{502, json({{"error", QJsonObject{{"code", "x"}, {"message", "bad gateway"}}}})};
            if (request.query.contains("offset=" + QByteArray::number(script->received.size())))
                script->received += request.body;
            return HttpResponse{200, json({{"received", script->received.size()}})};
        });
        m_host.on("POST", "/fugue/v1/upload_status", [script](const HttpRequest &) { return HttpResponse{200, json({{"state", "receiving"}, {"received", script->received.size()}})}; });
        m_host.on("POST", "/fugue/v1/upload_end", [script](const HttpRequest &request) {
            script->endBody = QJsonDocument::fromJson(request.body).object();
            if (!script->endCode.isEmpty())
                return HttpResponse{400, json({{"error", QJsonObject{{"code", script->endCode}, {"message", "the bytes sent hash to another sha256"}}}})};
            return HttpResponse{200, json({{"state", "done"}, {"name", script->endBody.value("name")}, {"size", script->received.size()}})};
        });
        m_host.on("POST", "/fugue/v1/upload_cancel", [script](const HttpRequest &) {
            ++script->cancels;
            if (script->onCancel)
                std::exchange(script->onCancel, {})();
            if (script->dropCancels-- > 0) {
                HttpResponse lost;
                lost.drop = true;
                return lost;
            }
            script->cancelled = true;
            return HttpResponse{200, json({{"state", "cancelled"}})};
        });
        answer(withFetch(reply(QJsonArray{entry("loras/mine.safetensors", 10000, kHash)})));
        return script;
    }
    HostUploadJob uploadJob(QByteArray *bytes) const {
        *bytes = QByteArray(10000, 'u');
        for (int i = 0; i < bytes->size(); ++i)
            (*bytes)[i] = char('a' + (i * 7 + i / 13) % 26);
        QFile file(m_dir.filePath(QStringLiteral("mine.safetensors")));
        if (!file.open(QIODevice::WriteOnly) || file.write(*bytes) != bytes->size())
            qFatal("cannot write the test file");
        HostUploadJob job;
        job.name = QStringLiteral("loras/mine.safetensors");
        job.sha256 = "sha256:" + kHash;
        job.size = bytes->size();
        job.path = file.fileName();
        return job;
    }

private slots:
    void theLastUploadsSpeedGivesTheNextEstimate() {
        const QString path = m_dir.filePath(QStringLiteral("speeds.json"));
        QVERIFY(!lastUploadSpeed("gx10", path));
        recordUploadSpeed("gx10", 5000, 10, path); // too little to say anything
        recordUploadSpeed("gx10", 100 << 20, 0.2, path);
        QVERIFY(!lastUploadSpeed("gx10", path));
        recordUploadSpeed("gx10", qint64(100) << 20, 10, path);
        recordUploadSpeed("pod", qint64(10) << 20, 10, path);
        QCOMPARE(*lastUploadSpeed("gx10", path), double(10 << 20));
        QCOMPARE(*lastUploadSpeed("pod", path), double(1 << 20)); // each host its own
        recordUploadSpeed("gx10", qint64(50) << 20, 10, path);
        QCOMPARE(*lastUploadSpeed("gx10", path), double(5 << 20)); // the last one counts
        // 7.7 GB at 3 MB/s is about 43 minutes.
        QCOMPARE(uploadTimeText(7700000000, 3e6), QStringLiteral("about 45 minutes"));
        QCOMPARE(uploadTimeText(50000000, 3e6), QStringLiteral("under a minute"));
        QCOMPARE(uploadTimeText(7700000000, 1e6), QStringLiteral("about 2 h 10 min"));
        QVERIFY(uploadTimeText(1, 0).isEmpty());
    }

    void aListSaysWhetherTheHostTakesUploadedModels() {
        QJsonObject list = withFetch(reply(QJsonArray{}));
        QJsonObject fetch = list.value("fetch").toObject();
        fetch.insert("upload", true);
        list.insert("fetch", fetch);
        answer(list);
        HostModelCache kept = cache();
        refreshed(kept);
        QVERIFY(cache().cached(instance()).uploadModels); // from the file: the next process
        answer(withFetch(reply(QJsonArray{})));
        refreshed(kept);
        QVERIFY(!cache().cached(instance()).uploadModels); // an older helper says nothing
    }

    void theHostGetsTheFileInChunksAndTheNewListIsKept() {
        const auto script = scriptUpload();
        QByteArray bytes;
        const HostUploadJob job = uploadJob(&bytes);
        HostModelCache kept = cache();
        QList<qint64> got;
        const Errors errors = uploadOnHost(instance(), job, [&](qint64 sent, qint64 total) { got << sent; QCOMPARE(total, qint64(10000)); }, [] { return false; }, reach(), 20, &kept);
        QVERIFY2(errors.isEmpty(), qPrintable(errors.isEmpty() ? QString() : errors.first().message));
        QCOMPARE(script->received, bytes);
        QCOMPARE(script->endBody.value("name").toString(), QStringLiteral("loras/mine.safetensors"));
        QCOMPARE(script->beginBody.value("kind").toString(), QStringLiteral("model"));
        QCOMPARE(script->beginBody.value("name").toString(), QStringLiteral("loras/mine.safetensors"));
        QCOMPARE(script->beginBody.value("sha256").toString(), kHash); // bare hex
        QCOMPARE(script->beginBody.value("size").toInt(), 10000);
        QVERIFY(got.contains(4096) && got.last() == 10000);
        QVERIFY(kept.cached(instance()).byHash("sha256:" + kHash)); // listed on the host now
    }

    // A host that reads a kept part again answers "hashing" to begin (#826): the upload asks again, with a wait, and then goes on from its count.
    void beginIsAskedAgainWhileTheHostIsHashing() {
        const auto script = scriptUpload();
        script->hashingBegins = 3;
        QByteArray bytes;
        const HostUploadJob job = uploadJob(&bytes);
        HostModelCache kept = cache();
        QVERIFY(uploadOnHost(instance(), job, {}, [] { return false; }, reach(), 20, &kept).isEmpty());
        QCOMPARE(script->begins, 4);
        QCOMPARE(script->received, bytes);
    }

    void aLostChunkResumesFromTheHostsCount() {
        const auto script = scriptUpload();
        script->loseChunk = 2;
        QByteArray bytes;
        const HostUploadJob job = uploadJob(&bytes);
        HostModelCache kept = cache();
        QVERIFY(uploadOnHost(instance(), job, {}, [] { return false; }, reach(), 20, &kept).isEmpty());
        QCOMPARE(script->received, bytes); // no byte twice, none missing
    }

    void aStopAsksTheHostToDropThePart() {
        const auto script = scriptUpload(true, 100); // a hundred chunks: the stop comes while they go
        QByteArray bytes;
        const HostUploadJob job = uploadJob(&bytes);
        HostModelCache kept = cache();
        const Errors errors = uploadOnHost(instance(), job, {}, [&] { return script->received.size() > 0; }, reach(), 20, &kept);
        QCOMPARE(errors.size(), 1);
        QCOMPARE(errors.first().code, QStringLiteral("cancelled"));
        QTRY_VERIFY(script->cancelled);
        QVERIFY(script->received.size() < bytes.size());
    }

    // The aborted chunk's connection closes the cancel queued behind it: the cancel is sent again, and only until the cap.
    void aLostCancelIsSentAgainUntilTheCap() {
        for (const int dropped : {1, 1000}) {
            const auto script = scriptUpload(true, 100);
            script->dropCancels = dropped;
            QByteArray bytes;
            const HostUploadJob job = uploadJob(&bytes);
            HostModelCache kept = cache();
            const Errors errors = uploadOnHost(instance(), job, {}, [&] { return script->received.size() > 0; }, reach(), 20, &kept);
            QCOMPARE(errors.size(), 1);
            QCOMPARE(errors.first().code, QStringLiteral("cancelled")); // also when the host never answered
            // A cancel can also be lost for real (the aborted chunk's connection), and that one never reaches the host: at most the cap came.
            QVERIFY(script->cancels <= 4);
            QCOMPARE(script->cancelled, dropped == 1);
            if (dropped == 1)
                QVERIFY(script->cancels >= 2);
        }
    }

    // The upload's id is its content's hash: a stop and a start again at once must not have the resend of the first cancel drop the new part.
    void aResendDoesNotDropAnUploadBegunAgain() {
        const auto script = scriptUpload(true, 1000);
        script->dropCancels = 1000;
        QByteArray bytes;
        const HostUploadJob job = uploadJob(&bytes);
        auto provider = std::dynamic_pointer_cast<RemoteHelperProvider>(reach()(instance()).value());
        QVERIFY(provider);
        bool first = false;
        std::function<void()> stop;
        stop = provider->uploadModel(job.path, job.name, job.sha256, job.size, [&](qint64 sent) {
            if (sent > 0 && stop)
                std::exchange(stop, {})(); // stopped at the first chunk
        }, [&](const Result<Nothing> &) { first = true; });
        // The same file is sent again the moment the first cancel arrives (and is lost): the new upload is going on (held on a chunk) when the resend is due.
        script->onCancel = [&] {
            script->holdChunks = true;
            provider->uploadModel(job.path, job.name, job.sha256, job.size, [](qint64) {}, [](const Result<Nothing> &) {});
        };
        QTRY_VERIFY(script->held > 0);
        QTRY_VERIFY(first); // the first upload ended as cancelled without sending it again
        QTest::qWait(200); // a resend would have come by now
        QCOMPARE(script->cancels, 1);
        QVERIFY(!script->cancelled);
    }

    void aHostWithoutUploadOrWithAMismatchSaysWhy() {
        QByteArray bytes;
        const HostUploadJob job = uploadJob(&bytes);
        scriptUpload(false); // describe does not list upload_model
        const Errors old = uploadOnHost(instance(), job, {}, [] { return false; }, reach(), 20);
        QCOMPARE(old.size(), 1);
        QCOMPARE(old.first().code, QStringLiteral("upload_failed"));
        QVERIFY(old.first().message.contains("too old"));
        const auto script = scriptUpload();
        script->endCode = QStringLiteral("upload_hash_mismatch");
        const Errors bad = uploadOnHost(instance(), job, {}, [] { return false; }, reach(), 20);
        QCOMPARE(bad.size(), 1);
        QCOMPARE(bad.first().code, QStringLiteral("upload_failed"));
        QVERIFY(bad.first().message.contains("gx10") && bad.first().message.contains("sha256"));
    }

    // The picker's group: files under one of the type's folders, as remote rows with the handle a pick stores.
    void theModelPickerListsTheHostsFilesOfTheTypeAsRemoteRows() {
        answer(reply(QJsonArray{entry("diffusion_models/z-image-turbo-Q8_0.gguf", 4000, kHash), entry("vae/ae.safetensors", 300, ""),
                                entry("loras/x.safetensors", 10, QString(64, 'e'))}));
        HostModelCache kept = cache();
        refreshed(kept);
        Registry registry;
        for (const auto &[id, folders] : {std::pair{"fugue/diffusion-model", QStringList{"diffusion_models", "unet"}}, std::pair{"fugue/vae", QStringList{"vae"}}}) {
            DeclaredPortType declared;
            declared.type = *PortType::parse(QString::fromLatin1(id));
            declared.kind = PortKind::Resource;
            declared.name = QStringLiteral("A model");
            declared.folders = folders;
            QVERIFY(registry.add(declared).isEmpty());
        }
        const ModelLibrary library({m_dir.filePath("models")}, &registry);
        // The one rule for both pickers: a host file with a hash that a local file has is left out, an unhashed one with a local file's
        // name and size says "Also here".
        ListedModel here;
        here.name = QStringLiteral("z-image-turbo-Q8_0.gguf");
        here.size = 4000;
        here.handle = QJsonObject{{"hash", "sha256:" + kHash}};
        QCOMPARE(listHostModels({instance()}, kept, library, *PortType::parse("fugue/diffusion-model"), {here}).size(), 0); // same hash: local wins
        ListedModel sameName = here;
        sameName.handle = QJsonObject{{"hash", "sha256:" + QString(64, '9')}};
        QCOMPARE(listHostModels({instance()}, kept, library, *PortType::parse("fugue/diffusion-model"), {sameName}).size(), 1); // another content: both stay
        ListedModel unhashedHere;
        unhashedHere.name = QStringLiteral("ae.safetensors");
        unhashedHere.size = 300;
        const QList<ListedModel> also = listHostModels({instance()}, kept, library, *PortType::parse("fugue/vae"), {unhashedHere});
        QCOMPARE(also.size(), 1);
        QVERIFY(also.first().note.contains("Also here"));
        const QList<ListedModel> unets = listHostModels({instance()}, kept, library, *PortType::parse("fugue/diffusion-model"));
        QCOMPARE(unets.size(), 1);
        QVERIFY(unets.first().remote);
        QCOMPARE(unets.first().host, QStringLiteral("gx10"));
        QCOMPARE(unets.first().name, QStringLiteral("z-image-turbo-Q8_0.gguf"));
        QCOMPARE(unets.first().handle.value("hash").toString(), "sha256:" + kHash);
        QCOMPARE(unets.first().handle.value("resource").toString(), QStringLiteral("fugue/diffusion-model"));
        QVERIFY(!unets.first().family.isEmpty()); // the table names it from the file name
        const QList<ListedModel> vaes = listHostModels({instance()}, kept, library, *PortType::parse("fugue/vae"));
        QCOMPARE(vaes.size(), 1);
        QVERIFY(!vaes.first().handle.contains("hash")); // not hashed on the host yet
        QVERIFY(vaes.first().note.contains("hashed"));
    }

    // #940: a root that is itself a type folder ("/mnt/windows/lora" holding family folders) gives its files their type; the name stays
    // whole, so the handle of a pick is the name the host lists and finds.
    void aRootThatIsATypeFolderGivesItsFilesTheirType() {
        const auto at = [](const QString &root, const QString &name, qint64 size, const QString &sha) {
            QJsonObject made = entry(name, size, sha);
            made.insert("folder", name.contains('/') ? name.section('/', 0, 0) : QString());
            made.insert("root", root);
            return made;
        };
        const QString lora = QStringLiteral("/mnt/windows/lora/"); // a trailing slash as typed in --models
        const QString models = QStringLiteral("/mnt/windows/models");
        QJsonObject noRoot = entry("krea/old-helper.safetensors", 7, QString(64, '7')); // a helper that says no root: as before
        answer(reply(QJsonArray{at(lora, "flux.1/x.safetensors", 11, kHash), at(lora, "loose.safetensors", 12, QString(64, 'b')),
                                at(lora, "vae/ae.safetensors", 13, QString(64, 'c')), at(models, "lora/own.safetensors", 14, QString(64, 'd')),
                                at(models, "flux1/other.safetensors", 15, QString(64, 'e')), noRoot}));
        HostModelCache kept = cache();
        refreshed(kept);
        Registry registry;
        for (const auto &[id, folders] : {std::pair{"fugue/lora", QStringList{"lora", "loras"}}, std::pair{"fugue/vae", QStringList{"vae"}}}) {
            DeclaredPortType declared;
            declared.type = *PortType::parse(QString::fromLatin1(id));
            declared.kind = PortKind::Resource;
            declared.name = QStringLiteral("A model");
            declared.folders = folders;
            QVERIFY(registry.add(declared).isEmpty());
        }
        const ModelLibrary library({m_dir.filePath("models")}, &registry);
        const HostModelCache reread = cache(); // from the kept file: the root survives
        const QList<ListedModel> loras = listHostModels({instance()}, reread, library, *PortType::parse("fugue/lora"));
        QStringList names;
        for (const ListedModel &model : loras)
            names << model.name;
        QCOMPARE(names, (QStringList{"flux.1/x.safetensors", "loose.safetensors", "own.safetensors"}));
        const QList<ListedModel> vaes = listHostModels({instance()}, reread, library, *PortType::parse("fugue/vae"));
        QCOMPARE(vaes.size(), 1); // a known first folder wins over the root's name
        QCOMPARE(vaes.first().name, QStringLiteral("ae.safetensors"));

        // The picked handle on that host: found by hash, and by name and size as the helper's own exact-name rule reads it.
        const HostModelList list = reread.cached(instance());
        const QJsonObject handle = loras.first().handle;
        QCOMPARE(list.match(handle, 11).kind, HostFileMatch::Hash);
        QCOMPARE(list.match(handle, 11).file.name, handle.value("name").toString());
        QCOMPARE(reread.hasFunction({instance()})(QStringLiteral("gx10"), handle), HostHas::Has);
    }

    // #814: a file of the workflow's name and exact size that the host has not hashed is there (used at once, not verified); another size is
    // asked about; the same name and size hashed to another content is not the file; a name the host lacks is a download as before.
    void aFileOfTheNameAndSizeNotHashedIsThereButNotVerified() {
        const QString other(64, 'd');
        answer(reply(QJsonArray{entry("diffusion_models/minimax.safetensors", 2000, ""), entry("vae/ae.safetensors", 300, ""),
                                entry("text_encoders/qwen.safetensors", 900, other)}));
        HostModelCache kept(m_dir.filePath(QStringLiteral("kept-byname")));
        refreshed(kept);
        const HostModelList list = kept.cached(instance());
        const QJsonObject diffusion{{"resource", "fugue/diffusion-model"}, {"hash", "sha256:" + kHash}, {"name", "minimax.safetensors"}};
        const QJsonObject encoder{{"resource", "fugue/text-encoder"}, {"hash", "sha256:" + QString(64, 'b')}, {"name", "qwen.safetensors"}};
        const QJsonObject absent{{"resource", "fugue/vae"}, {"hash", "sha256:" + QString(64, 'e')}, {"name", "flux-vae.safetensors"}};
        const HostFileMatch exact = list.match(diffusion, 2000);
        QCOMPARE(exact.kind, HostFileMatch::NameAndSize);
        QCOMPARE(exact.file.name, QStringLiteral("diffusion_models/minimax.safetensors"));
        QCOMPARE(list.match(diffusion, 2100).kind, HostFileMatch::OtherSize);
        QCOMPARE(list.match(diffusion, -1).kind, HostFileMatch::OtherSize); // no size to compare: asked, never taken as the file
        QCOMPARE(list.match(encoder, 900).kind, HostFileMatch::Differs);
        QCOMPARE(list.match(absent, 300).kind, HostFileMatch::None);
        // The same over the kept lists, as Get ready, the pre-run plan and the scheduler's readers ask.
        const HostHasFn has = kept.hasFunction({instance()});
        QCOMPARE(has("gx10", withRecordedSize(diffusion, 2000)), HostHas::ByName);
        QCOMPARE(has("gx10", diffusion), HostHas::Lacks); // no recorded size: not matched by name alone
        QCOMPARE(has("gx10", withRecordedSize(encoder, 900)), HostHas::Lacks);
        QCOMPARE(kept.fileFunction({instance()})("gx10", diffusion, 2000)->kind, HostFileMatch::NameAndSize);
        QVERIFY(!kept.fileFunction({instance()})("elsewhere", diffusion, 2000));
        QCOMPARE(kept.availability({instance()}, {withRecordedSize(diffusion, 2000)}).host, QStringLiteral("gx10"));
        QCOMPARE(kept.availability({instance()}, {diffusion}).host, QString());
    }

    // #814: the host is asked to hash only the named files; a list with the hash that matches makes the file an ordinary one and forgets
    // the use; one that differs drops the results made with it (by their mark) and says so once.
    void aHashThatArrivesSettlesTheFileAndDropsTheResultsOfAnotherFile() {
        const QString name = QStringLiteral("diffusion_models/minimax.safetensors");
        answer(reply(QJsonArray{entry(name, 2000, ""), entry("vae/ae.safetensors", 300, "")}));
        HostModelCache kept(m_dir.filePath(QStringLiteral("kept-settle")));
        const QString results = m_dir.filePath(QStringLiteral("results-settle"));
        kept.setResultsRoot(results);
        const int before = int(m_host.requestsTo("POST", "/fugue/v1/models").size());
        askHostsToHash({instance()}, {{QStringLiteral("gx10"), {name}}}, 5000, reach(), &kept);
        QCOMPARE(int(m_host.requestsTo("POST", "/fugue/v1/models").size()), before + 1);
        const QJsonObject body = QJsonDocument::fromJson(m_host.requestsTo("POST", "/fugue/v1/models").last().body).object();
        QCOMPARE(body.value("hash").toBool(), true);
        QCOMPARE(body.value("names").toArray(), QJsonArray{name});

        HostModel file;
        file.name = name;
        file.size = 2000;
        const QJsonObject standIn = hostFileHandle("fugue/diffusion-model", "gx10", file, "sha256:" + kHash);
        UnverifiedUse use;
        use.name = name;
        use.size = 2000;
        use.expects = "sha256:" + kHash;
        use.model = QStringLiteral("minimax.safetensors");
        use.nodes = {QStringLiteral("sampler")};
        QCOMPARE(use.mark("gx10"), hostFileMark(standIn));
        kept.addUnverified(instance(), use);
        // A result made with the host's file, and one made with nothing of it.
        ResultCache cache(results);
        FileHashes hashes(m_dir.filePath(QStringLiteral("hashes-settle.json")));
        QVERIFY(cache.store("sha256:" + QString(64, '1'), "fugue/x", {{"text", Value(QJsonValue("made with it"))}}, m_dir.path(), {}, hashes,
                            hostFileMarks(QJsonObject{{"derived", QJsonObject{{"base", standIn}}}})).ok());
        QVERIFY(cache.store("sha256:" + QString(64, '2'), "fugue/x", {{"text", Value(QJsonValue("other"))}}, m_dir.path(), {}, hashes).ok());

        // Still not hashed: nothing settles.
        refreshed(kept);
        QVERIFY(kept.takeSettled().isEmpty());
        QCOMPARE(kept.unverified(instance()).size(), 1);
        // The hash arrives and differs: warned once, the marked result dropped, the other kept.
        answer(reply(QJsonArray{entry(name, 2000, QString(64, 'f')), entry("vae/ae.safetensors", 300, "")}));
        refreshed(kept);
        const QList<SettledUse> settled = kept.takeSettled();
        QCOMPARE(settled.size(), 1);
        QVERIFY(!settled.first().matches);
        QCOMPARE(settled.first().dropped, 1);
        QCOMPARE(settled.first().use.nodes, QStringList{QStringLiteral("sampler")});
        QVERIFY(!cache.contains("sha256:" + QString(64, '1')));
        QVERIFY(cache.contains("sha256:" + QString(64, '2')));
        QVERIFY(kept.unverified(instance()).isEmpty());
        QVERIFY(kept.takeSettled().isEmpty());

        // Another use of a file whose hash arrives and matches: verified, an ordinary file from then on, its results kept.
        const QString vae = QStringLiteral("vae/ae.safetensors");
        use.name = vae;
        use.size = 300;
        kept.addUnverified(instance(), use);
        QVERIFY(cache.store("sha256:" + QString(64, '3'), "fugue/x", {{"text", Value(QJsonValue("vae"))}}, m_dir.path(), {}, hashes,
                            {use.mark("gx10")}).ok());
        answer(reply(QJsonArray{entry(name, 2000, QString(64, 'f')), entry(vae, 300, kHash)}));
        refreshed(kept);
        const QList<SettledUse> verified = kept.takeSettled();
        QCOMPARE(verified.size(), 1);
        QVERIFY(verified.first().matches);
        QVERIFY(cache.contains("sha256:" + QString(64, '3')));
        QVERIFY(kept.unverified(instance()).isEmpty());
        const QJsonObject ae{{"resource", "fugue/vae"}, {"hash", "sha256:" + kHash}, {"name", "ae.safetensors"}};
        QCOMPARE(kept.hasFunction({instance()})("gx10", withRecordedSize(ae, 300)), HostHas::Has);
    }

    // #814, cache safety: the handle a run reads for a host's file it has not verified has no hash, so a result made with it is keyed apart
    // from the workflow's handle and can never be found under the key that names the template's hash (spec 10.1).
    void aResultMadeWithAnUnverifiedFileNeverSatisfiesThePinnedKey() {
        const QJsonObject pinned{{"resource", "fugue/diffusion-model"}, {"hash", "sha256:" + kHash}, {"name", "minimax.safetensors"}};
        HostModel file;
        file.name = QStringLiteral("diffusion_models/minimax.safetensors");
        file.size = 2000;
        const QJsonObject standIn = hostFileHandle("fugue/diffusion-model", "gx10", file, "sha256:" + kHash);
        QVERIFY(!standIn.contains("hash"));
        const auto keyOf = [](const QJsonObject &handle) {
            KeyParts parts;
            parts.type = QStringLiteral("fugue/sample");
            parts.inputs = QJsonObject{{"model", Value(QJsonValue(handle)).identity()}, {"seed", 7}};
            return cacheKey(parts);
        };
        QVERIFY(resourceIdentity(standIn) != resourceIdentity(pinned));
        QVERIFY(keyOf(standIn) != keyOf(pinned));
        // The same file on another host, or of another size, is keyed apart too.
        QVERIFY(keyOf(standIn) != keyOf(hostFileHandle("fugue/diffusion-model", "spark", file, "sha256:" + kHash)));
        HostModel bigger = file;
        bigger.size = 2001;
        QVERIFY(keyOf(standIn) != keyOf(hostFileHandle("fugue/diffusion-model", "gx10", bigger, "sha256:" + kHash)));
        ResultCache cache(m_dir.filePath(QStringLiteral("results-key")));
        FileHashes hashes(m_dir.filePath(QStringLiteral("hashes-key.json")));
        QVERIFY(cache.store(keyOf(standIn), "fugue/sample", {{"text", Value(QJsonValue("unverified"))}}, m_dir.path(), {}, hashes,
                            {hostFileMark(standIn)}).ok());
        QVERIFY(cache.peek(keyOf(standIn), hashes).has_value());
        QVERIFY(!cache.peek(keyOf(pinned), hashes).has_value());
    }

    // #814 review: two listed files of one name and size (two roots, or two folders) are never used at once: the helper could load one and
    // the host hash the other. The person is asked; and the helper reads a listed file's exact relative name first (model_pick.h), so a
    // job reads the very file the host is asked to hash.
    void twoFilesOfTheNameAndSizeAreAskedAboutAndTheHelperReadsTheListedOne() {
        HostModelList list;
        list.fetchedAt = QDateTime::currentDateTimeUtc();
        HostModel first; // the first root's, hashed: another content of the same size
        first.name = QStringLiteral("checkpoints/x.safetensors");
        first.size = 2000;
        first.sha256 = QString(64, 'd');
        HostModel second; // the second root's, not hashed
        second.name = QStringLiteral("x.safetensors");
        second.size = 2000;
        list.models = {first, second};
        const QJsonObject handle{{"resource", "fugue/checkpoint"}, {"hash", "sha256:" + kHash}, {"name", "x.safetensors"}};
        const HostFileMatch matched = list.match(handle, 2000);
        QCOMPARE(matched.kind, HostFileMatch::OtherSize);
        QCOMPARE(matched.file.name, QStringLiteral("x.safetensors"));
        list.models = {second};
        QCOMPARE(list.match(handle, 2000).kind, HostFileMatch::NameAndSize); // alone, it is used at once

        // The helper's side: its files in the roots' order; the name the stand-in carries is the listed one.
        struct File {
            std::string rel;
            std::uintmax_t size;
            int root;
        };
        const std::vector<File> files{{"checkpoints/x.safetensors", 2000, 1}, {"x.safetensors", 2000, 2}};
        const auto any = [](const File &) { return true; };
        const File *read = fugue_helper::exactListed(files, "x.safetensors", 2000, any);
        QVERIFY(read);
        QCOMPARE(read->root, 2);
        QCOMPARE(fugue_helper::exactListed(files, "checkpoints/x.safetensors", 2000, any)->root, 1);
        QVERIFY(!fugue_helper::exactListed(files, "x.safetensors", 2001, any)); // another size: the usual search
        QVERIFY(!fugue_helper::exactListed(files, "x.safetensors", std::nullopt, [](const File &f) { return f.root != 2; }));
    }

    // Two runs at once (two processes, or two lanes) each add their own use: the read, change and write back of the kept uses
    // is one step, so one does not write over what the other added between. A lock file beside the uses, held by the test as the
    // other process would, keeps the add from starting until it is let go.
    void aUseIsAddedWhileNoOtherProcessIsChangingTheKeptUses() {
        const QString folder = m_dir.filePath(QStringLiteral("kept-locked"));
        HostModelCache kept(folder);
        UnverifiedUse use;
        use.name = QStringLiteral("diffusion_models/one.safetensors");
        use.size = 20;
        use.expects = "sha256:" + kHash;
        kept.addUnverified(instance(), use);
        const QStringList locks = QDir(folder).entryList({QStringLiteral("*.unverified.json.lock")}, QDir::Files);
        QCOMPARE(locks.size(), 1);
        const auto kept_uses = [&] { // the file as it is, with no lock of the cache's own
            QFile file(folder + "/" + locks.first().chopped(5));
            return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object().value("uses").toArray().size() : -1;
        };
        QCOMPARE(kept_uses(), 1);

        RwLock other(folder + "/" + locks.first());
        QVERIFY(other.tryExclusive());
        UnverifiedUse second = use;
        second.name = QStringLiteral("diffusion_models/two.safetensors");
        std::thread adding([&] { kept.addUnverified(instance(), second); });
        QTest::qWait(300);
        QCOMPARE(kept_uses(), 1); // it waits for the other
        other.release();
        adding.join();
        QCOMPARE(kept_uses(), 2);
    }

    // #814 review: a hash that differs arrives before the node stores its result (a small file): the mark stays dropped, so the record is not
    // kept. A frozen result made with it is kept and the note says so. Hashes compare in any case. A use kept too long with no hash is
    // forgotten, and its results go with it.
    void aMarkDroppedBeforeTheStoreKeepsNothingAndAFrozenResultIsKeptAndSaid() {
        const QString name = QStringLiteral("diffusion_models/small.safetensors");
        answer(reply(QJsonArray{entry(name, 20, ""), entry("vae/old.safetensors", 30, "")}));
        HostModelCache kept(m_dir.filePath(QStringLiteral("kept-race")));
        const QString results = m_dir.filePath(QStringLiteral("results-race"));
        kept.setResultsRoot(results);
        ResultCache cache(results);
        FileHashes hashes(m_dir.filePath(QStringLiteral("hashes-race.json")));
        UnverifiedUse use;
        use.name = name;
        use.size = 20;
        use.expects = "sha256:" + kHash.toUpper(); // a workflow may write its hash in capitals
        use.model = QStringLiteral("small.safetensors");
        kept.addUnverified(instance(), use);
        const QString mark = use.mark("gx10");
        QVERIFY(cache.store("sha256:" + QString(64, '4'), "fugue/x", {{"text", Value(QJsonValue("frozen"))}}, m_dir.path(), {}, hashes, {mark}).ok());
        QVERIFY(cache.hold("sha256:" + QString(64, '4'), {"me", {}}));
        // The hash comes back first, and differs.
        answer(reply(QJsonArray{entry(name, 20, QString(64, 'f')), entry("vae/old.safetensors", 30, "")}));
        refreshed(kept);
        const QList<SettledUse> settled = kept.takeSettled();
        QCOMPARE(settled.size(), 1);
        QVERIFY(!settled.first().matches);
        QCOMPARE(settled.first().frozenKept, 1);
        QVERIFY(cache.contains("sha256:" + QString(64, '4')));
        QVERIFY2(differsNote(settled.first()).contains("frozen result(s) made with it are kept"), qPrintable(differsNote(settled.first())));
        // Then the node ends and stores: not kept.
        QVERIFY(cache.store("sha256:" + QString(64, '5'), "fugue/x", {{"text", Value(QJsonValue("late"))}}, m_dir.path(), {}, hashes, {mark}).ok());
        QVERIFY(!cache.contains("sha256:" + QString(64, '5')));
        QVERIFY(cache.isDropped(mark));

        // The same hash in another case matches.
        const QString vae = QStringLiteral("vae/old.safetensors");
        use.name = vae;
        use.size = 30;
        use.expects = "sha256:" + kHash.toUpper();
        kept.addUnverified(instance(), use);
        answer(reply(QJsonArray{entry(name, 20, QString(64, 'f')), entry(vae, 30, kHash)}));
        refreshed(kept);
        const QList<SettledUse> verified = kept.takeSettled();
        QCOMPARE(verified.size(), 1);
        QVERIFY(verified.first().matches);

        // A use that waited longer than its time with no hash is forgotten, and its results dropped.
        const QString lost = QStringLiteral("diffusion_models/lost.safetensors");
        answer(reply(QJsonArray{entry(lost, 40, "")}));
        use.name = lost;
        use.size = 40;
        use.since = QDateTime::currentDateTimeUtc().addDays(-ResultCache::kDroppedDays - 1);
        kept.addUnverified(instance(), use);
        QVERIFY(cache.store("sha256:" + QString(64, '6'), "fugue/x", {{"text", Value(QJsonValue("old"))}}, m_dir.path(), {}, hashes, {use.mark("gx10")}).ok());
        refreshed(kept);
        QVERIFY(kept.unverified(instance()).isEmpty());
        QVERIFY(!cache.contains("sha256:" + QString(64, '6')));
    }

    // A size another machine says is kept in [0, 2^53]: no conversion overflows, and what is not a size is not known (0).
    void aHostsSizesAreKeptInRange() {
        const auto sizeOf = [](const QJsonValue &size) { return HostModel::fromJson(QJsonObject{{"name", "vae/a.gguf"}, {"size", size}}).size; };
        QCOMPARE(sizeOf(42.0), qint64(42));
        QCOMPARE(sizeOf(-5.0), qint64(0));
        QCOMPARE(sizeOf(-1e300), qint64(0));
        QCOMPARE(sizeOf(1e300), qint64(1) << 53);
        QCOMPARE(sizeOf(QJsonValue()), qint64(0));
        QCOMPARE(sizeOf(QStringLiteral("9")), qint64(0));
        QCOMPARE(HostModel::fromJson(HostModel::fromJson(QJsonObject{{"name", "vae/a.gguf"}, {"size", 1e300}}).toJson()).size, qint64(1) << 53);
    }

    // #848: a RunPod instance with no pod up has no address, and its list is kept under the address its last pod had; the panel lists
    // what it last reported, from the newest list of its name. Another instance's list, and a helper with no address, are never taken.
    void aPodThatIsNotUpKeepsItsLastReport() {
        HostModelCache kept(m_dir.filePath(QStringLiteral("pods"))); // a folder of its own: it counts the lists in it
        const auto pod = [](const QString &name, const QString &address) {
            ProviderInstance made;
            made.name = name;
            made.type = QStringLiteral("runpod");
            made.address = address;
            return made;
        };
        const ProviderInstance first = pod("pod", "https://aaaa-8765.proxy.runpod.net"), second = pod("pod", "https://bbbb-8765.proxy.runpod.net"),
                               other = pod("elsewhere", "https://cccc-8765.proxy.runpod.net");
        kept.record(first, reply(QJsonArray{entry("diffusion_models/old.gguf", 10, kHash)}));
        kept.record(other, reply(QJsonArray{entry("diffusion_models/other.gguf", 11, kHash)}));
        kept.record(second, reply(QJsonArray{entry("diffusion_models/new.gguf", 12, kHash)}));
        // The first pod's list is the oldest on disk, the other instance's in the middle.
        const QDir folder(m_dir.filePath(QStringLiteral("pods")));
        const QStringList files = folder.entryList({QStringLiteral("*.json")}, QDir::Files);
        QCOMPARE(files.size(), 3);
        const QDateTime now = QDateTime::currentDateTimeUtc();
        for (const QString &name : files) {
            QFile file(folder.filePath(name));
            QVERIFY(file.open(QIODevice::ReadWrite));
            const QByteArray text = file.readAll();
            if (text.contains("old.gguf"))
                QVERIFY(file.setFileTime(now.addSecs(-3600), QFileDevice::FileModificationTime));
            else if (text.contains("other.gguf"))
                QVERIFY(file.setFileTime(now.addSecs(-1800), QFileDevice::FileModificationTime));
        }

        const ProviderInstance down = pod("pod", QString());
        QVERIFY(!kept.cached(down).known()); // no address, no file of its own
        const HostModelList last = kept.lastKept(down);
        QVERIFY(last.known());
        QCOMPARE(last.host, QStringLiteral("pod"));
        QCOMPARE(last.models.size(), 1);
        QCOMPARE(last.models.first().name, QStringLiteral("diffusion_models/new.gguf")); // the newest of its name
        // A pod that is up reads its own list, as cached does; a helper with no address and an instance never listed read nothing.
        QCOMPARE(kept.lastKept(first).models.first().name, QStringLiteral("diffusion_models/old.gguf"));
        ProviderInstance helper = down;
        helper.type = QStringLiteral("fugue-helper");
        QVERIFY(!kept.lastKept(helper).known());
        QVERIFY(!kept.lastKept(pod("never", QString())).known());
    }
};

QTEST_MAIN(TestHostModels)
#include "test_host_models.moc"
