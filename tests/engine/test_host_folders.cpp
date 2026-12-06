// The model folders and fetch cache lines of an ssh host's row and its Test (engine/host_folders.h), from a host's list given as data:
// no host, no network.

#include <QtTest>

#include "engine/host_folders.h"

using namespace fugue;

namespace {

HostModel file(const QString &name, const QString &root) {
    HostModel model;
    model.name = name;
    model.root = root;
    return model;
}

ProviderInstance ssh(const QString &models, const QString &cache) {
    ProviderInstance instance;
    instance.name = QStringLiteral("spark");
    instance.type = QStringLiteral("ssh");
    instance.address = QStringLiteral("ssh://spark");
    if (!models.isEmpty())
        instance.settings.insert(QStringLiteral("models"), models);
    if (!cache.isEmpty())
        instance.settings.insert(QStringLiteral("cache"), cache);
    return instance;
}

HostModelList known(const QList<HostModel> &models) {
    HostModelList list;
    list.models = models;
    list.fetchedAt = QDateTime::currentDateTimeUtc();
    return list;
}

} // namespace

class TestHostFolders : public QObject {
    Q_OBJECT
private slots:
    void namedFoldersAreCountedAndTheEmptyOnesSaid() {
        const ProviderInstance instance = ssh(QStringLiteral("/data/a:~/b:/data/c"), {});
        const HostModelList list = known({file("x.safetensors", "/data/a"), file("y.gguf", "/data/a"), file("z.gguf", "/home/me/b")});
        const HostFolders folders = hostFolders(instance, list);
        QCOMPARE(folders.folders.size(), 3);
        QCOMPARE(folders.folders.at(0).files, 2);
        QCOMPARE(folders.folders.at(1).files, 1); // "~/b" is the reported "/home/me/b"
        QCOMPARE(folders.found(), 2);
        QCOMPARE(folders.empty(), QStringList{QStringLiteral("/data/c")});
        QCOMPARE(hostFoldersText(folders, list), QStringLiteral("Model folders found: 2 of 3. No models in /data/c"));
    }

    void noneSetListsTheRootsTheHostReported() {
        const HostModelList list = known({file("x.gguf", "/m/one"), file("y.gguf", "/m/two"), file("z.gguf", "/m/one"), file("w.gguf", QString())});
        const HostFolders folders = hostFolders(ssh({}, {}), list);
        QVERIFY(!folders.configured);
        QCOMPARE(folders.folders.size(), 2);
        QCOMPARE(folders.folders.at(0).files, 2);
        QCOMPARE(hostFoldersText(folders, list), QStringLiteral("Model folders found: 2 (the host's usual places)"));
        QCOMPARE(hostFoldersText(hostFolders(ssh({}, {}), known({})), known({})), QStringLiteral("No model folders found in the host's usual places"));
    }

    // The helper lists its fetch cache as a root. It is no model folder: --models must never name it (the helper refuses a cache in or
    // around a model folder), so the row neither shows it nor writes it back.
    void theFetchCacheIsNoModelFolder() {
        const HostModelList list = known({file("x.gguf", "/m/one"), file("y.gguf", "/home/me/fugue-cache"), file("z.gguf", "/data/cache")});
        for (const QString &cache : {QStringLiteral("~/fugue-cache"), QStringLiteral("/home/me/fugue-cache")}) {
            const HostFolders folders = hostFolders(ssh({}, cache), list);
            QCOMPARE(folders.folders.size(), 2);
            QCOMPARE(folders.folders.at(0).path, QStringLiteral("/m/one"));
            QCOMPARE(folders.folders.at(1).path, QStringLiteral("/data/cache"));
        }
        QCOMPARE(hostFolders(ssh({}, QStringLiteral("/data/cache")), list).folders.size(), 2);
    }

    void aHostNeverAskedOrWithAnOldHelperIsNotCountedAsNone() {
        const HostFolders unread = hostFolders(ssh(QStringLiteral("/data/a"), {}), HostModelList());
        QVERIFY(!unread.known);
        QCOMPARE(hostFoldersText(unread, HostModelList()), QString());
        HostModelList old;
        old.supported = false;
        QVERIFY(hostFoldersText(hostFolders(ssh({}, {}), old), old).contains(QStringLiteral("too old")));
    }

    void theCacheLineSaysItsRoomOrThatThereIsNone() {
        const QString none = QStringLiteral("No fetch cache: models must already be on the host");
        QCOMPARE(hostCacheText(ssh({}, {}), known({})), none); // no cache set: even before the host was asked
        QCOMPARE(hostCacheText(ssh({}, {}), HostModelList()), none);
        QCOMPARE(hostCacheText(ssh({}, QStringLiteral("~/fugue-cache")), HostModelList()), QString()); // not asked yet: nothing to say
        HostModelList list = known({});
        QCOMPARE(hostCacheText(ssh({}, QStringLiteral("~/c")), list), none); // set, but the helper runs without --cache
        list.fetchEnabled = true;
        list.fetchFreeBytes = 310'000'000'000;
        list.fetchQuotaBytes = 200'000'000'000;
        QCOMPARE(hostCacheText(ssh({}, QStringLiteral("~/c")), list), QStringLiteral("Fetch cache: 310 GB free, limit 200 GB"));
        list.fetchQuotaBytes = -1;
        list.fetchFreeBytes = 4'500'000'000;
        QCOMPARE(hostCacheText(ssh({}, QStringLiteral("~/c")), list), QStringLiteral("Fetch cache: 4.5 GB free"));
        ProviderInstance pod = ssh({}, {});
        pod.type = QStringLiteral("runpod"); // a pod has no cache setting: the list decides
        QCOMPARE(hostCacheText(pod, HostModelList()), QString());
    }
};

QTEST_GUILESS_MAIN(TestHostFolders)
#include "test_host_folders.moc"
