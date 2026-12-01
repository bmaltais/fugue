// Where a model is (workflow/model_whereabouts.h, #848): the merge of this computer's files with the hosts' kept lists, as a table. The
// rule of sameness is the owner's (2026-12-01): the same name is enough; sizes known on both sides must agree; hashes known on both
// sides decide (equal: the same file, different: two files); and no hash is ever computed for this, so the merge is pure.

#include <QTimeZone>
#include <QtTest>

#include "engine/providers.h"
#include "workflow/model_whereabouts.h"

using namespace fugue;

Q_DECLARE_METATYPE(fugue::PlaceFile)

namespace {

const QString kType = QStringLiteral("fugue/diffusion-model");
const QString kOther = QStringLiteral("fugue/vae");
const QString kH1 = QStringLiteral("sha256:") + QString(64, QLatin1Char('1'));
const QString kH2 = QStringLiteral("sha256:") + QString(64, QLatin1Char('2'));

PlaceFile file(const QString &name, qint64 size, const QString &hash = {}, const QString &type = kType) { return {type, name, size, hash, {}}; }

HostPlace host(const QString &name, const QList<PlaceFile> &files, bool off = false, PlaceKind kind = PlaceKind::Helper) {
    HostPlace place;
    place.name = name;
    place.kind = kind;
    place.listed = true;
    place.off = off;
    place.fetchedAt = QDateTime(QDate(2026, 11, 30), QTime(14, 2), QTimeZone::UTC);
    place.files = files;
    return place;
}

// "gx10:Hash" as the table writes a place.
QString at(const QList<ModelAt> &places) {
    static const char *states[] = {"Here", "Hash", "Name", "Unverified"};
    QStringList out;
    for (const ModelAt &each : places)
        out << (each.host.isEmpty() ? QStringLiteral("computer") : each.host) + QLatin1Char(':') + QLatin1String(states[each.state]);
    return out.join(QLatin1Char(' '));
}

} // namespace

class TestModelWhereabouts : public QObject {
    Q_OBJECT

private slots:
    // The merge rule, one row for each case the owner named. `local` is one file, `remote` the file of host "gx10"; the outcome is where
    // the local row is, and how many rows only the host has.
    void theRuleOfSameness_data() {
        QTest::addColumn<PlaceFile>("local");
        QTest::addColumn<PlaceFile>("remote");
        QTest::addColumn<QString>("localAt");
        QTest::addColumn<int>("hostOnly");

        QTest::newRow("name only, no sizes either side") << file("z.gguf", 0) << file("z.gguf", 0) << "computer:Here gx10:Name" << 0;
        QTest::newRow("name and size agree") << file("z.gguf", 100) << file("z.gguf", 100) << "computer:Here gx10:Name" << 0;
        QTest::newRow("a size unknown on the host: by name") << file("z.gguf", 100) << file("z.gguf", 0) << "computer:Here gx10:Name" << 0;
        QTest::newRow("size differs: another file") << file("z.gguf", 100) << file("z.gguf", 200) << "computer:Here" << 1;
        QTest::newRow("hash equal") << file("z.gguf", 100, kH1) << file("z.gguf", 100, kH1) << "computer:Here gx10:Hash" << 0;
        QTest::newRow("hash equal, spelt differently") << file("z.gguf", 100, kH1) << file("z.gguf", 100, kH1.mid(7).toUpper()) << "computer:Here gx10:Hash" << 0;
        QTest::newRow("hash differs: two files") << file("z.gguf", 100, kH1) << file("z.gguf", 100, kH2) << "computer:Here" << 1;
        QTest::newRow("hash equal over another size on the host: still another file") << file("z.gguf", 100, kH1) << file("z.gguf", 101, kH1) << "computer:Here" << 1;
        QTest::newRow("unverified: only this side has a hash") << file("z.gguf", 100, kH1) << file("z.gguf", 100) << "computer:Here gx10:Unverified" << 0;
        QTest::newRow("unverified: only the host has a hash") << file("z.gguf", 100) << file("z.gguf", 100, kH1) << "computer:Here gx10:Unverified" << 0;
        QTest::newRow("another name") << file("z.gguf", 100) << file("y.gguf", 100) << "computer:Here" << 1;
        QTest::newRow("another type") << file("z.gguf", 100) << file("z.gguf", 100, {}, kOther) << "computer:Here" << 1;
        QTest::newRow("the same file name in another folder") << file("sub/z.gguf", 100) << file("z.gguf", 100) << "computer:Here gx10:Name" << 0;
    }
    void theRuleOfSameness() {
        QFETCH(PlaceFile, local);
        QFETCH(PlaceFile, remote);
        QFETCH(QString, localAt);
        QFETCH(int, hostOnly);
        const PlacedModels placed = placeModels({local}, {host("gx10", {remote})});
        QCOMPARE(at(placed.local.value(0)), localAt);
        QCOMPARE(placed.hostOnly.size(), hostOnly);
        if (hostOnly == 1)
            QCOMPARE(at(placed.hostOnly.first().at), QString("gx10:Here")); // the host's own file
    }

    // A hash that agrees is the answer: the other files of the name, which only the name could match, are left out.
    void aHashThatAgreesLeavesOutTheFilesOfOtherHashes() {
        // Two local files of one name in two folders: one is the host's by hash, the other has a hash of its own.
        const QList<PlaceFile> local{file("a/x.gguf", 100, kH1), file("b/x.gguf", 100, kH2), file("c/x.gguf", 100)};
        const PlacedModels placed = placeModels(local, {host("gx10", {file("x.gguf", 100, kH1)})});
        QCOMPARE(at(placed.local.at(0)), QString("computer:Here gx10:Hash"));
        QCOMPARE(at(placed.local.at(1)), QString("computer:Here")); // a hash that differs
        QCOMPARE(at(placed.local.at(2)), QString("computer:Here")); // the hash's answer wins over the name's
        QVERIFY(placed.hostOnly.isEmpty());
    }

    void theSameNameInTwoLocalFoldersIsOneHostFileForBothWhenNothingTellsThemApart() {
        const QList<PlaceFile> local{file("a/x.gguf", 100), file("b/x.gguf", 100), file("c/x.gguf", 7)};
        const PlacedModels placed = placeModels(local, {host("gx10", {file("x.gguf", 100)})});
        QCOMPARE(at(placed.local.at(0)), QString("computer:Here gx10:Name"));
        QCOMPARE(at(placed.local.at(1)), QString("computer:Here gx10:Name"));
        QCOMPARE(at(placed.local.at(2)), QString("computer:Here")); // another size
        QVERIFY(placed.hostOnly.isEmpty()); // the host's file is somewhere: it is not a row of its own
    }

    // A host that lists a name twice (two roots): the copies that are the same file are one place; a copy that is another file is a row.
    void aHostWithTheSameNameTwice() {
        const PlacedModels same = placeModels({file("x.gguf", 100)}, {host("gx10", {file("x.gguf", 100), file("x.gguf", 100)})});
        QCOMPARE(at(same.local.at(0)), QString("computer:Here gx10:Name"));
        QVERIFY(same.hostOnly.isEmpty());

        const PlacedModels other = placeModels({file("x.gguf", 100)}, {host("gx10", {file("x.gguf", 100), file("x.gguf", 250)})});
        QCOMPARE(at(other.local.at(0)), QString("computer:Here gx10:Name"));
        QCOMPARE(other.hostOnly.size(), 1);
        QCOMPARE(other.hostOnly.first().file.size, qint64(250));

        // Only on hosts: the two copies of one file are one row, the other file is another.
        const PlacedModels none = placeModels({}, {host("gx10", {file("x.gguf", 100), file("x.gguf", 100), file("x.gguf", 250)})});
        QCOMPARE(none.hostOnly.size(), 2);
        QCOMPARE(at(none.hostOnly.at(0).at), QString("gx10:Here"));
    }

    // A file only hosts have is one row, whatever hosts have it, by the same rule.
    void hostsOnlyFilesAreMergedAcrossHostsByTheSameRule() {
        const PlacedModels placed = placeModels({}, {host("gx10", {file("x.gguf", 100), file("y.gguf", 5), file("z.gguf", 9, kH1)}),
                                                      host("pod", {file("x.gguf", 100), file("y.gguf", 6), file("z.gguf", 9, kH1)}, false, PlaceKind::RunPod),
                                                      host("ssh", {file("z.gguf", 9, kH2)}, false, PlaceKind::Ssh)});
        QStringList rows;
        for (const HostOnlyFile &row : placed.hostOnly)
            rows << row.file.name + QLatin1Char('=') + at(row.at);
        QCOMPARE(rows, (QStringList{"x.gguf=gx10:Here pod:Name", "y.gguf=gx10:Here", "z.gguf=gx10:Here pod:Hash", "y.gguf=pod:Here", "z.gguf=ssh:Here"}));
    }

    void aHostThatIsOffKeepsItsPlaceWithItsDate() {
        const PlacedModels placed = placeModels({file("x.gguf", 100)}, {host("gx10", {file("x.gguf", 100)}, true)});
        QCOMPARE(placed.local.at(0).size(), 2);
        const ModelAt away = placed.local.at(0).at(1);
        QVERIFY(away.off);
        QCOMPARE(away.fetchedAt, QDateTime(QDate(2026, 11, 30), QTime(14, 2), QTimeZone::UTC));
        QVERIFY(!placed.local.at(0).at(0).off); // this computer
        QVERIFY(placeText(away).contains("offline"));
        QVERIFY(placeText(away).startsWith("gx10 (by name, offline, its list of"));
        QCOMPARE(placeText(placed.local.at(0).at(0)), QString("this computer"));
    }

    void noHostsOrNoFilesMakeNoPlaces() {
        const PlacedModels none = placeModels({file("x.gguf", 100)}, {});
        QCOMPARE(none.local.size(), 1);
        QCOMPARE(at(none.local.at(0)), QString("computer:Here"));
        QVERIFY(none.hostOnly.isEmpty());
        const PlacedModels empty = placeModels({file("x.gguf", 100)}, {host("gx10", {})});
        QCOMPARE(at(empty.local.at(0)), QString("computer:Here"));
    }

    // The work is counted, not timed (docs/testing.md): about a thousand local files (the owner's 1,080) and hundreds on each of three
    // hosts compare each host file with the local files of its own name only, never with every file.
    void theMergeLooksUpByNameAndComparesOnlyTheNamesItShares() {
        QList<PlaceFile> local;
        for (int i = 0; i < 1080; ++i)
            local << file(QStringLiteral("model-%1.safetensors").arg(i), 1000 + i, i % 3 == 0 ? QStringLiteral("sha256:%1").arg(i, 64, 10, QLatin1Char('0')) : QString());
        QList<HostPlace> hosts;
        qsizetype hostFiles = 0;
        for (int h = 0; h < 3; ++h) {
            QList<PlaceFile> files;
            for (int i = 0; i < 400; ++i) // 300 the computer has, 100 only hosts have
                files << file(QStringLiteral("model-%1.safetensors").arg(i < 300 ? i * 3 + h : 5000 + i), i < 300 ? 1000 + i * 3 + h : 77);
            hostFiles += files.size();
            hosts << host(QStringLiteral("host%1").arg(h), files);
        }
        const PlacedModels placed = placeModels(local, hosts);
        QCOMPARE(placed.local.size(), 1080);
        QVERIFY(!placed.hostOnly.isEmpty());
        // One comparison for a file of a name the computer has (two names never share a bucket), one for each host-only row of a name.
        QVERIFY2(placed.compared <= 2 * hostFiles, qPrintable(QString::number(placed.compared)));
        QVERIFY(placed.compared >= 300);
    }

    void aHostsListBecomesFilesOfTheTypesOfItsFolders() {
        ProviderInstance instance;
        instance.name = QStringLiteral("gx10");
        instance.type = QStringLiteral("fugue-helper");
        instance.address = QStringLiteral("http://gx10.example:8787");
        HostModelList list;
        list.supported = true;
        list.fetchedAt = QDateTime(QDate(2026, 11, 30), QTime(14, 2), QTimeZone::UTC);
        const auto model = [](const QString &name, qint64 size, const QString &sha = {}) {
            HostModel made;
            made.name = name;
            made.size = size;
            made.sha256 = sha;
            made.folder = name.section('/', 0, 0);
            return made;
        };
        list.models = {model("diffusion_models/a.gguf", 10, QString(64, 'a')), model("vae/ae.safetensors", 5), model("other/x.bin", 1), model("loose.gguf", 1)};
        const QHash<QString, QStringList> types{{"diffusion_models", {kType}}, {"vae", {kOther}}};
        const HostPlace place = hostPlaceOf(instance, list, types);
        QCOMPARE(place.files.size(), 2); // a folder no type has, and a file straight in a root, are no model of any type
        QCOMPARE(place.files.at(0).type, kType);
        QCOMPARE(place.files.at(0).name, QString("a.gguf")); // relative to the type's folder, as a handle names it
        QCOMPARE(place.files.at(0).hash, "sha256:" + QString(64, 'a'));
        QVERIFY(!place.off);
        QCOMPARE(place.kind, PlaceKind::Helper);

        list.error = QStringLiteral("connection refused");
        QVERIFY(hostPlaceOf(instance, list, types).off); // the last list stays, dimmed
        QCOMPARE(hostPlaceOf(instance, list, types).files.size(), 2);
        list.error.clear();
        QVERIFY(hostPlaceOf(instance, list, types, true).off); // no pod up
        instance.type = QStringLiteral("ssh");
        QCOMPARE(hostPlaceOf(instance, list, types).kind, PlaceKind::Ssh);
        list.supported = false; // a helper too old to list: its models are unknown, not none
        QVERIFY(hostPlaceOf(instance, list, types).files.isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestModelWhereabouts)
#include "test_model_whereabouts.moc"
