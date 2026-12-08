// Where a model is (workflow/model_whereabouts.h, #848): the merge of this computer's files with the hosts' kept lists, as a table. The
// rule of sameness is the owner's (2026-12-01): the same name is enough; sizes known on both sides must agree; hashes known on both
// sides decide (equal: the same file, different: two files); and no hash is ever computed for this, so the merge is pure.

#include <QRandomGenerator>
#include <QTimeZone>
#include <QtTest>

#include <algorithm>
#include <limits>
#include <optional>

#include "engine/providers.h"
#include "workflow/model_whereabouts.h"

using namespace fugue;

Q_DECLARE_METATYPE(fugue::PlaceFile)

namespace {

const QString kType = QStringLiteral("fugue/diffusion-model");
const QString kOther = QStringLiteral("fugue/vae");
const QString kH1 = QStringLiteral("sha256:") + QString(64, QLatin1Char('1'));
const QString kH2 = QStringLiteral("sha256:") + QString(64, QLatin1Char('2'));

const QString kH3 = QStringLiteral("sha256:") + QString(64, QLatin1Char('3'));

PlaceFile file(const QString &name, qint64 size, const QString &hash = {}, const QString &type = kType) { return {type, name, size, hash, {}, 0, {}}; }

HostPlace host(const QString &name, const QList<PlaceFile> &files, bool off = false, PlaceKind kind = PlaceKind::Helper) {
    HostPlace place;
    place.name = name;
    place.kind = kind;
    place.off = off;
    place.fetchedAt = QDateTime(QDate(2026, 11, 30), QTime(14, 2), QTimeZone::UTC);
    place.files = files;
    for (int i = 0; i < place.files.size(); ++i)
        place.files[i].entry = i;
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

// The whole answer as sorted lines, "a/x.gguf 100: gx10:Name pod:Hash", with the hosts of a row by name: what must not depend on the order
// the hosts were given in.
QStringList rowsOf(const QList<PlaceFile> &local, const PlacedModels &placed) {
    const auto line = [](const PlaceFile &file, QList<ModelAt> places) {
        std::sort(places.begin(), places.end(), [](const ModelAt &a, const ModelAt &b) { return a.host < b.host; });
        return file.name + QLatin1Char(' ') + QString::number(file.size) + QStringLiteral(": ") + at(places);
    };
    QStringList here, only;
    for (qsizetype i = 0; i < local.size(); ++i)
        here << line(local.at(i), placed.local.at(i));
    for (const HostOnlyFile &row : placed.hostOnly)
        only << line(row.file, row.at) + (row.maybeHere ? QStringLiteral(" maybe here") : QString());
    only.sort();
    return here + only;
}

// What no answer may do, checked on every row: lose a file of a host, or fold files that are known to differ, or two paths of one host that
// no hash says are one.
QString broken(const QList<PlaceFile> &local, const QList<HostPlace> &hosts, const PlacedModels &placed) {
    QList<QList<ModelAt>> rows = placed.local;
    for (const HostOnlyFile &row : placed.hostOnly)
        rows << row.at;
    const auto hostNamed = [&](const QString &name) -> const HostPlace & {
        return *std::find_if(hosts.begin(), hosts.end(), [&](const HostPlace &host) { return host.name == name; });
    };
    const auto bare = [](const QString &hash) { return hash.section(QLatin1Char(':'), -1).toLower(); };
    for (qsizetype i = 0; i < rows.size(); ++i) {
        QSet<QString> hashes;
        if (i < local.size() && !local.at(i).hash.isEmpty())
            hashes << bare(local.at(i).hash);
        QSet<QString> names;
        for (const ModelAt &each : rows.at(i)) {
            if (names.contains(each.host))
                return QStringLiteral("a host twice on a row");
            names << each.host;
            if (!each.host.isEmpty())
                if (const PlaceFile &file = hostNamed(each.host).files.at(each.entry); !file.hash.isEmpty())
                    hashes << bare(file.hash);
        }
        if (hashes.size() > 1)
            return QStringLiteral("a row of two hashes: ") + at(rows.at(i));
    }
    for (const HostPlace &host : hosts)
        for (const PlaceFile &file : host.files) {
            const bool shown = std::any_of(rows.begin(), rows.end(), [&](const QList<ModelAt> &row) {
                return std::any_of(row.begin(), row.end(), [&](const ModelAt &each) {
                    return each.host == host.name
                           && (each.entry == file.entry || (!file.hash.isEmpty() && bare(host.files.at(each.entry).hash) == bare(file.hash)));
                });
            });
            if (!shown)
                return QStringLiteral("%1's %2 is in no row").arg(host.name, file.name);
        }
    return {};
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
        QTest::newRow("hash equal over another size: the hash is the content") << file("z.gguf", 100, kH1) << file("z.gguf", 101, kH1) << "computer:Here gx10:Hash" << 0;
        QTest::newRow("hash equal under another name") << file("z.gguf", 100, kH1) << file("sub/other.gguf", 100, kH1) << "computer:Here gx10:Hash" << 0;
        QTest::newRow("hash equal of another type") << file("z.gguf", 100, kH1) << file("z.gguf", 100, kH1, kOther) << "computer:Here" << 1;
        QTest::newRow("a negative size is not known") << file("z.gguf", 100) << file("z.gguf", -5) << "computer:Here gx10:Name" << 0;
        QTest::newRow("the largest size agrees with itself only") << file("z.gguf", 100) << file("z.gguf", std::numeric_limits<qint64>::max()) << "computer:Here" << 1;
        QTest::newRow("a hostile name") << file("a\nb.gguf", 100) << file("a\nb.gguf", 100) << "computer:Here gx10:Name" << 0;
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

    // Which of two local files it is the name does not say: the host's file is a row of its own, which does not say it is not here.
    void theSameNameInTwoLocalFoldersIsToldByThePathOrNotAtAll() {
        const QList<PlaceFile> local{file("a/x.gguf", 100), file("b/x.gguf", 100), file("c/x.gguf", 7)};
        PlacedModels placed = placeModels(local, {host("gx10", {file("x.gguf", 100)})});
        QCOMPARE(rowsOf(local, placed), (QStringList{"a/x.gguf 100: computer:Here", "b/x.gguf 100: computer:Here", "c/x.gguf 7: computer:Here",
                                                     "x.gguf 100: gx10:Here maybe here"}));
        placed = placeModels(local, {host("gx10", {file("b/x.gguf", 100)})});
        QCOMPARE(rowsOf(local, placed), (QStringList{"a/x.gguf 100: computer:Here", "b/x.gguf 100: computer:Here gx10:Name", "c/x.gguf 7: computer:Here"}));
    }

    // A host that lists a name twice (two roots, two folders): copies of one hash are one place; else each is a row of its own.
    void aHostWithTheSameNameTwice() {
        const QList<PlaceFile> local{file("x.gguf", 100)};
        QCOMPARE(rowsOf(local, placeModels(local, {host("gx10", {file("x.gguf", 100), file("x.gguf", 100)})})),
                 (QStringList{"x.gguf 100: computer:Here", "x.gguf 100: gx10:Here maybe here", "x.gguf 100: gx10:Here maybe here"}));
        QCOMPARE(rowsOf(local, placeModels(local, {host("gx10", {file("x.gguf", 100), file("x.gguf", 250)})})),
                 (QStringList{"x.gguf 100: computer:Here gx10:Name", "x.gguf 250: gx10:Here"}));
        QCOMPARE(rowsOf(local, placeModels(local, {host("gx10", {file("a/x.gguf", 100, kH1), file("b/x.gguf", 100, kH1)})})),
                 (QStringList{"x.gguf 100: computer:Here gx10:Unverified"}));
        // The path tells which: the other is a row.
        QCOMPARE(rowsOf(local, placeModels(local, {host("gx10", {file("x.gguf", 100), file("old/x.gguf", 100)})})),
                 (QStringList{"x.gguf 100: computer:Here gx10:Name", "old/x.gguf 100: gx10:Here maybe here"}));
        // Only on hosts: three files, three rows; and one more host's does not choose between two.
        QCOMPARE(placeModels({}, {host("gx10", {file("x.gguf", 100), file("x.gguf", 100), file("x.gguf", 250)})}).hostOnly.size(), 3);
        QCOMPARE(placeModels({}, {host("gx10", {file("a/x.gguf", 100), file("b/x.gguf", 100)}), host("pod", {file("x.gguf", 100)})}).hostOnly.size(), 3);
    }

    // The review's cases (2026-12-01): files known to differ ended in one row, so one of them was listed nowhere.
    void filesKnownToDifferAreNeverOneRow_data() {
        QTest::addColumn<QList<PlaceFile>>("local");
        QTest::addColumn<QList<HostPlace>>("hosts");
        QTest::addColumn<QStringList>("rows");
        QTest::newRow("a local file without a hash, two hashes on one host")
            << QList<PlaceFile>{file("x.gguf", 100)} << QList<HostPlace>{host("gx10", {file("a/x.gguf", 100, kH1), file("b/x.gguf", 100, kH2)})}
            << QStringList{"x.gguf 100: computer:Here", "a/x.gguf 100: gx10:Here maybe here", "b/x.gguf 100: gx10:Here maybe here"};
        QTest::newRow("a local file without a hash, two hashes on two hosts")
            << QList<PlaceFile>{file("x.gguf", 100)} << QList<HostPlace>{host("gx10", {file("x.gguf", 100, kH1)}), host("pod", {file("x.gguf", 100, kH2)})}
            << QStringList{"x.gguf 100: computer:Here", "x.gguf 100: gx10:Here maybe here", "x.gguf 100: pod:Here maybe here"};
        QTest::newRow("only on three hosts, one without a hash")
            << QList<PlaceFile>{} << QList<HostPlace>{host("a", {file("x.gguf", 100)}), host("b", {file("x.gguf", 100, kH1)}), host("c", {file("x.gguf", 100, kH2)})}
            << QStringList{"x.gguf 100: a:Here", "x.gguf 100: b:Here", "x.gguf 100: c:Here"};
        QTest::newRow("three hashes, and two without: those two are one by their name")
            << QList<PlaceFile>{file("x.gguf", 100)}
            << QList<HostPlace>{host("a", {file("x.gguf", 100, kH1)}), host("b", {file("x.gguf", 100, kH2)}), host("c", {file("x.gguf", 100, kH3)}),
                                host("d", {file("x.gguf", 100)})}
            << QStringList{"x.gguf 100: computer:Here d:Name", "x.gguf 100: a:Here maybe here", "x.gguf 100: b:Here maybe here", "x.gguf 100: c:Here maybe here"};
        QTest::newRow("one name in two subfolders of one size, each with its own on the host")
            << QList<PlaceFile>{file("depth/diffusion_pytorch_model.safetensors", 100), file("openpose/diffusion_pytorch_model.safetensors", 100)}
            << QList<HostPlace>{host("gx10", {file("openpose/diffusion_pytorch_model.safetensors", 100), file("depth/diffusion_pytorch_model.safetensors", 100)})}
            << QStringList{"depth/diffusion_pytorch_model.safetensors 100: computer:Here gx10:Name",
                           "openpose/diffusion_pytorch_model.safetensors 100: computer:Here gx10:Name"};
        QTest::newRow("one name in two subfolders, another of them on the host")
            << QList<PlaceFile>{file("depth/pytorch_lora_weights.safetensors", 100)}
            << QList<HostPlace>{host("gx10", {file("depth/pytorch_lora_weights.safetensors", 100), file("canny/pytorch_lora_weights.safetensors", 100)})}
            << QStringList{"depth/pytorch_lora_weights.safetensors 100: computer:Here gx10:Name", "canny/pytorch_lora_weights.safetensors 100: gx10:Here maybe here"};
        QTest::newRow("two subfolders of one host only")
            << QList<PlaceFile>{} << QList<HostPlace>{host("gx10", {file("depth/m.safetensors", 100), file("openpose/m.safetensors", 100)})}
            << QStringList{"depth/m.safetensors 100: gx10:Here", "openpose/m.safetensors 100: gx10:Here"};
        QTest::newRow("a join through a hash under another name would fold two paths of one host")
            << QList<PlaceFile>{} << QList<HostPlace>{host("gx10", {file("z.gguf", 100, kH1), file("x.gguf", 100)}), host("pod", {file("x.gguf", 100, kH1)})}
            << QStringList{"x.gguf 100: gx10:Here", "x.gguf 100: gx10:Hash pod:Here"};
        QTest::newRow("a size not known among two sizes")
            << QList<PlaceFile>{file("x.gguf", 100)} << QList<HostPlace>{host("a", {file("x.gguf", 200)}), host("b", {file("x.gguf", 0)})}
            << QStringList{"x.gguf 100: computer:Here", "x.gguf 0: b:Here maybe here", "x.gguf 200: a:Here"};
        QTest::newRow("one place with the name twice does not stop the others")
            << QList<PlaceFile>{file("x.gguf", 100)} << QList<HostPlace>{host("a", {file("x.gguf", 100)}), host("b", {file("p/x.gguf", 100), file("q/x.gguf", 100)})}
            << QStringList{"x.gguf 100: computer:Here a:Name", "p/x.gguf 100: b:Here maybe here", "q/x.gguf 100: b:Here maybe here"};
    }
    void filesKnownToDifferAreNeverOneRow() {
        QFETCH(QList<PlaceFile>, local);
        QFETCH(QList<HostPlace>, hosts);
        QFETCH(QStringList, rows);
        rows.sort();
        std::sort(hosts.begin(), hosts.end(), [](const HostPlace &a, const HostPlace &b) { return a.name < b.name; });
        do {
            const PlacedModels placed = placeModels(local, hosts);
            QStringList found = rowsOf(local, placed);
            found.sort();
            QCOMPARE(found, rows);
            QCOMPARE(broken(local, hosts, placed), QString());
        } while (std::next_permutation(hosts.begin(), hosts.end(), [](const HostPlace &a, const HostPlace &b) { return a.name < b.name; }));
    }

    // Two hundred made-up worlds of few names, sizes and hashes, so that they collide often: whatever the order of the hosts and of the
    // files in their lists, the rows are the same, and no row breaks the rule.
    void theRowsDoNotDependOnTheOrderOfTheHosts() {
        QRandomGenerator random(848);
        const QStringList names{"x.gguf", "a/x.gguf", "b/x.gguf", "y.gguf"}, hashes{{}, {}, kH1, kH2};
        const QList<qint64> sizes{0, 100, 100, 100, 200};
        const auto files = [&](int most) {
            QList<PlaceFile> out;
            for (int i = random.bounded(most + 1); i > 0; --i)
                out << file(names.at(random.bounded(int(names.size()))), sizes.at(random.bounded(int(sizes.size()))), hashes.at(random.bounded(int(hashes.size()))));
            return out;
        };
        for (int world = 0; world < 200; ++world) {
            const QList<PlaceFile> local = files(3);
            QList<HostPlace> hosts;
            for (const QString &name : QStringList{"a", "b", "c", "d"})
                hosts << host(name, files(3));
            std::optional<QStringList> first;
            do {
                const PlacedModels placed = placeModels(local, hosts);
                const QString problem = broken(local, hosts, placed);
                QVERIFY2(problem.isEmpty(), qPrintable(QStringLiteral("world %1: %2\n%3").arg(world).arg(problem, rowsOf(local, placed).join('\n'))));
                if (!first)
                    first = rowsOf(local, placed);
                QCOMPARE(rowsOf(local, placed), *first);
            } while (std::next_permutation(hosts.begin(), hosts.end(), [](const HostPlace &a, const HostPlace &b) { return a.name < b.name; }));
            for (HostPlace &each : hosts) // and of the files in a list
                std::reverse(each.files.begin(), each.files.end());
            QCOMPARE(rowsOf(local, placeModels(local, hosts)), *first);
        }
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

    // The place that names the row comes first, then the others as the person has them.
    void aRowsOwnHostIsFirst() {
        QCOMPARE(at(placeModels({}, {host("pod", {file("x.gguf", 100)}), host("zed", {file("x.gguf", 100)}), host("gx10", {file("x.gguf", 100)})}).hostOnly.value(0).at),
                 QString("gx10:Here pod:Name zed:Name"));
    }

    // #848: a row's handle always has its own copy's size, and a hash only from its own copy or a copy of that very size: gx10 has
    // the file unhashed, a pod has it hashed; picked on gx10, the handle still finds gx10's file by name and size.
    void aRowsHandleHasItsSizeAndOnlyAHashOfThatSize() {
        const PlacedModels placed = placeModels({}, {host("gx10", {file("x.gguf", 100)}), host("pod", {file("x.gguf", 100, kH1)})});
        QCOMPARE(placed.hostOnly.size(), 1);
        QCOMPARE(placed.hostOnly.first().file.hash, QString()); // gx10's copy names the row
        const ListedModel row = hostOnlyModel(placed.hostOnly.first());
        QCOMPARE(row.host, QString("gx10"));
        QCOMPARE(row.handle.value("hash").toString(), kH1);
        QCOMPARE(row.handle.value("size").toDouble(), 100.0);
        const ListedModel unhashed = hostOnlyModel(placeModels({}, {host("gx10", {file("x.gguf", 100)})}).hostOnly.first());
        QVERIFY(!unhashed.handle.contains("hash"));
        QCOMPARE(unhashed.handle.value("size").toDouble(), 100.0);
        // An unsized pick takes no other copy's hash: nothing says it is that file.
        const PlacedModels unsized = placeModels({}, {host("gx10", {file("x.gguf", -1)}), host("pod", {file("x.gguf", -1, kH1)})});
        QCOMPARE(unsized.hostOnly.size(), 1);
        const ListedModel bare = hostOnlyModel(unsized.hostOnly.first());
        QCOMPARE(bare.host, QString("gx10"));
        QVERIFY(!bare.handle.contains("hash"));
        QVERIFY(!bare.handle.contains("size"));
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
    // hosts; and a hostile list, 4,000 files of one name, each of another hash, beside local files of that name.
    void theWorkGrowsWithTheFilesNotWithTheirSquare() {
        QList<PlaceFile> local;
        for (int i = 0; i < 1080; ++i)
            local << file(QStringLiteral("model-%1.safetensors").arg(i), 1000 + i, i % 3 == 0 ? QStringLiteral("sha256:%1").arg(i, 64, 10, QLatin1Char('0')) : QString());
        QList<HostPlace> hosts;
        for (int h = 0; h < 3; ++h) {
            QList<PlaceFile> files;
            for (int i = 0; i < 400; ++i) // 300 the computer has, 100 only hosts have
                files << file(QStringLiteral("model-%1.safetensors").arg(i < 300 ? i * 3 + h : 5000 + i), i < 300 ? 1000 + i * 3 + h : 77);
            hosts << host(QStringLiteral("host%1").arg(h), files);
        }
        PlacedModels placed = placeModels(local, hosts);
        QCOMPARE(placed.hostOnly.size(), 100);
        QVERIFY(placed.compared >= 1080);
        QVERIFY2(placed.compared <= 10 * (1080 + 1200), qPrintable(QString::number(placed.compared)));

        QList<PlaceFile> hostile;
        for (int i = 0; i < 4000; ++i)
            hostile << file(QStringLiteral("d%1/x.gguf").arg(i), 100, QStringLiteral("sha256:%1").arg(i, 64, 10, QLatin1Char('0')));
        placed = placeModels({file("x.gguf", 100), file("e/x.gguf", 100)}, {host("gx10", hostile), host("pod", hostile)});
        QCOMPARE(placed.hostOnly.size(), 4000); // each is on both hosts
        QVERIFY2(placed.compared <= 10 * 8002, qPrintable(QString::number(placed.compared)));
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

        // #940: a root that is a type folder types what its first folder does not, the name kept whole.
        HostModelList rooted = list;
        rooted.models = {model("flux.1/y.safetensors", 2)};
        rooted.models.first().root = QStringLiteral("/mnt/windows/vae");
        const HostPlace inRoot = hostPlaceOf(instance, rooted, types);
        QCOMPARE(inRoot.files.size(), 1);
        QCOMPARE(inRoot.files.first().type, kOther);
        QCOMPARE(inRoot.files.first().name, QString("flux.1/y.safetensors"));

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
