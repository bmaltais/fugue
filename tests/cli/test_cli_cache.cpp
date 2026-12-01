// `fugue cache status` and `fugue cache clear` (spec 13.1, 10.6, #141) as the real binary, over
// an XDG_CACHE_HOME of the test's own: no test reads or clears the owner's ~/.cache/fugue.
// The cache manager's rules (what is kept, the limits) are tested in tests/engine/test_cache_manager.cpp;
// here: the options, the output and the exit codes.

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>

#include "../test_paths.h"
#include "engine/file_hashes.h"
#include "engine/hash.h"
#include "engine/result_cache.h"
#include "engine/run_folder.h"

using namespace fugue;

namespace {

struct Outcome {
    int exitCode = -1;
    QByteArray out;
    QByteArray err;
    QJsonObject json() const { return QJsonDocument::fromJson(out).object(); }
    QJsonObject data() const { return json().value("data").toObject(); }
    QString firstCode() const { return json().value("errors").toArray().at(0).toObject().value("code").toString(); }
};

} // namespace

class TestCliCache : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;

    QString cache() const { return m_dir.filePath("cache/fugue"); }

    Outcome fugue(const QStringList &args, bool json = true) const {
        QProcess process;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.remove("QT_QPA_PLATFORM");
        env.insert("XDG_DATA_HOME", m_dir.filePath("data"));
        env.insert("XDG_STATE_HOME", m_dir.filePath("state"));
        env.insert("XDG_CACHE_HOME", m_dir.filePath("cache"));
        env.insert("XDG_CONFIG_HOME", m_dir.filePath("config"));
        env.insert("HOME", m_dir.filePath("home"));
        process.setProcessEnvironment(env);
        process.start(fugueBinary(), json ? QStringList(args) << "--json" : args);
        process.closeWriteChannel();
        Outcome outcome;
        if (!process.waitForFinished(60000)) {
            process.kill();
            process.waitForFinished();
            return outcome;
        }
        outcome.exitCode = process.exitCode();
        outcome.out = process.readAllStandardOutput();
        outcome.err = process.readAllStandardError();
        return outcome;
    }

    void storeResult(int n, const QString &workflow, const QString &node) {
        FileHashes hashes(m_dir.filePath("hashes.json"));
        ResultCache results(cache() + "/results");
        const QString dir = m_dir.filePath(QString("nodes/%1").arg(n));
        QDir().mkpath(dir);
        const QByteArray data = QByteArray(2000, 'a') + QByteArray::number(n);
        QFile file(dir + "/latent.bin");
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(data);
        file.close();
        const Values outputs{{"latent", QJsonObject{{"data", "fugue/latent"}, {"path", file.fileName()}, {"hash", sha256(data)}}}};
        QVERIFY(results.store(sha256(QByteArray::number(n)), "fugue/fake", outputs, dir, UsedBy{workflow, node}, hashes).ok());
    }

    void storeThumbnail(const QString &name, int bytes) {
        QDir().mkpath(cache() + "/thumbnails");
        QFile file(cache() + "/thumbnails/" + name);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArray(bytes, 'x'));
    }

    // text -> concat -> preview, all on the CPU.
    QString concatWorkflow(const QString &name = "flow.fugue") {
        const QString file = m_dir.filePath(name);
        QFile out(file);
        if (!out.open(QIODevice::WriteOnly))
            qFatal("cannot write %s", qPrintable(file));
        out.write(R"({"fugue": 1, "graph": {"nodes": {
            "hello": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "hello"}},
            "both": {"type": "fugue/text-concat", "version": "1.0.0", "inputs": {"a": {"from": "hello.text"}, "b": " world"}},
            "show": {"type": "fugue/preview", "version": "1.0.0", "inputs": {"value": {"from": "both.text"}}}}}})");
        return file;
    }
    static void rewrite(const QString &path, const std::function<void(QJsonObject &nodes)> &change) {
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadWrite));
        QJsonObject document = QJsonDocument::fromJson(file.readAll()).object();
        QJsonObject graph = document.value("graph").toObject(), nodes = graph.value("nodes").toObject();
        change(nodes);
        graph.insert("nodes", nodes);
        document.insert("graph", graph);
        file.resize(0);
        file.seek(0);
        file.write(QJsonDocument(document).toJson());
    }
    QString frozenOf(const QString &file, const QString &node) const {
        QFile in(file);
        if (!in.open(QIODevice::ReadOnly))
            return {};
        return QJsonDocument::fromJson(in.readAll()).object().value("graph").toObject().value("nodes").toObject()
            .value(node).toObject().value("frozen").toString();
    }
    bool isFrozen(const QString &key) const { return ResultCache(cache() + "/results").isFrozen(key); }
    QJsonObject frozenEntry() const { return fugue({"cache", "frozen"}).data().value("frozen").toArray().at(0).toObject(); }

private slots:
    void init() {
        QDir(m_dir.path()).removeRecursively();
        QDir().mkpath(m_dir.path());
    }

    void statusOfAnEmptyCacheIsZeroes() {
        const Outcome out = fugue({"cache", "status"});
        QCOMPARE(out.exitCode, 0);
        QCOMPARE(out.data().value("total_bytes").toInt(), 0);
        QCOMPARE(out.data().value("kinds").toArray().size(), 3);
    }

    void statusShowsEachKindAndTheResultsPerWorkflowAndNode() {
        storeResult(1, "/w/one.fugue", "blur");
        storeResult(2, "/w/two.fugue", "blur");
        storeThumbnail("a-512.png", 700);
        const auto folder = RunFolder::create(cache() + "/runs", "r1");
        QVERIFY(folder.ok());
        folder.value().writeState(QJsonObject{{"status", "ok"}, {"ended", "2026-11-20T12:00:00.000Z"}});

        const Outcome out = fugue({"cache", "status"});
        QCOMPARE(out.exitCode, 0);
        const QJsonArray kinds = out.data().value("kinds").toArray();
        QCOMPARE(kinds.at(0).toObject().value("kind").toString(), QStringLiteral("results"));
        QCOMPARE(kinds.at(0).toObject().value("items").toInt(), 2);
        QCOMPARE(kinds.at(1).toObject().value("bytes").toInt(), 700);
        QCOMPARE(kinds.at(2).toObject().value("items").toInt(), 1);
        const QJsonArray workflows = out.data().value("workflows").toArray();
        QCOMPARE(workflows.size(), 2);
        QCOMPARE(workflows.at(0).toObject().value("nodes").toArray().at(0).toObject().value("node").toString(), QStringLiteral("blur"));

        const Outcome text = fugue({"cache", "status"}, false);
        QVERIFY2(text.out.contains("thumbnails"), text.out.constData());
        QVERIFY2(text.out.contains("/w/one.fugue"), text.out.constData());
    }

    void clearWithNoKindClearsTheResultsAndNothingElse() {
        storeResult(1, "/w/one.fugue", "blur");
        storeThumbnail("a-512.png", 700);
        const Outcome out = fugue({"cache", "clear"});
        QCOMPARE(out.exitCode, 0);
        QCOMPARE(out.data().value("kinds").toArray().size(), 1);
        QCOMPARE(out.data().value("removed").toInt(), 1);
        QVERIFY(QFile::exists(cache() + "/thumbnails/a-512.png"));
    }

    void dryRunRemovesNothingAndSaysWhatItWould() {
        storeResult(1, "/w/one.fugue", "blur");
        storeThumbnail("a-512.png", 700);
        const Outcome out = fugue({"cache", "clear", "--kind", "all", "--dry-run"});
        QCOMPARE(out.exitCode, 0);
        QVERIFY(out.data().value("dry_run").toBool());
        QCOMPARE(out.data().value("removed").toInt(), 2);
        QVERIFY(QFile::exists(cache() + "/thumbnails/a-512.png"));
        QCOMPARE(fugue({"cache", "status"}).data().value("kinds").toArray().at(0).toObject().value("items").toInt(), 1);
    }

    void clearTakesKindWorkflowNodeAndAge() {
        storeResult(1, "/w/one.fugue", "blur");
        storeResult(2, "/w/one.fugue", "sharpen");
        storeResult(3, "/w/two.fugue", "blur");
        QCOMPARE(fugue({"cache", "clear", "--workflow", "/w/one.fugue", "--node", "blur"}).data().value("removed").toInt(), 1);
        // Nothing is older than a day.
        QCOMPARE(fugue({"cache", "clear", "--older-than", "1d"}).data().value("removed").toInt(), 0);
        QCOMPARE(fugue({"cache", "clear", "--kind", "results", "--older-than", "1h", "--dry-run"}).data().value("removed").toInt(), 0);
        QCOMPARE(fugue({"cache", "clear", "--kind", "results"}).data().value("removed").toInt(), 2);
    }

    // Freeze (10.4, #845): a node of a file keeps the result of its last run, which Clear then leaves, until it is unfrozen.
    void freezeAndUnfreezeAFileKeepsAndLetsGoOfItsResult() {
        const QString file = concatWorkflow();
        QCOMPARE(fugue({"run", file, "--wait"}).exitCode, 0);

        const Outcome frozen = fugue({"workflow", "freeze", file, "both"});
        QVERIFY2(frozen.exitCode == 0, frozen.out + frozen.err);
        const QString key = frozen.data().value("key").toString();
        QVERIFY(key.startsWith("sha256:"));
        QCOMPARE(frozen.data().value("from").toString(), QStringLiteral("last_run"));
        QCOMPARE(frozenOf(file, "both"), key);
        QVERIFY(isFrozen(key));
        QVERIFY(fugue({"workflow", "freeze", file, "both"}).data().value("was_frozen").toBool()); // again: nothing changes

        // The cache view lists it with its workflow, and Clear leaves it.
        const QJsonArray listed = fugue({"cache", "frozen"}).data().value("frozen").toArray();
        QCOMPARE(listed.size(), 1);
        QCOMPARE(listed.at(0).toObject().value("key").toString(), key);
        QVERIFY(!listed.at(0).toObject().value("releasable").toBool());
        // What something still holds is not released without --force.
        QCOMPARE(fugue({"cache", "release", key}).firstCode(), QStringLiteral("freeze_held"));
        QVERIFY(isFrozen(key));
        fugue({"cache", "clear", "--kind", "results"});
        QVERIFY(QFile::exists(cache() + "/results/keys/" + key.mid(7) + ".json"));

        const Outcome thawed = fugue({"workflow", "unfreeze", file, "both"});
        QCOMPARE(thawed.exitCode, 0);
        QVERIFY(frozenOf(file, "both").isEmpty());
        QVERIFY(!isFrozen(key));
        QVERIFY(!fugue({"workflow", "unfreeze", file, "both"}).data().value("was_frozen").toBool());
        fugue({"cache", "clear", "--kind", "results"});
        QVERIFY(!QFile::exists(cache() + "/results/keys/" + key.mid(7) + ".json"));
    }

    // Freeze of a node that is frozen leaves it alone, whatever its newest run made; one whose result is gone takes the new one.
    void freezeAgainReplacesOnlyAResultThatIsGone() {
        const QString file = concatWorkflow();
        QCOMPARE(fugue({"run", file, "--wait"}).exitCode, 0);
        const QString key = fugue({"workflow", "freeze", file, "both"}).data().value("key").toString();
        rewrite(file, [](QJsonObject &nodes) {
            QJsonObject both = nodes.value("both").toObject();
            both.remove("frozen");
            both.insert("inputs", QJsonObject{{"a", QJsonObject{{"from", "hello.text"}}}, {"b", " there"}});
            nodes.insert("both", both);
        });
        QCOMPARE(fugue({"run", file, "--wait"}).exitCode, 0); // another result
        const auto freezeTo = [&](const QString &frozen) {
            rewrite(file, [&](QJsonObject &nodes) {
                QJsonObject both = nodes.value("both").toObject();
                both.insert("frozen", frozen);
                nodes.insert("both", both);
            });
        };
        freezeTo(key);
        const Outcome again = fugue({"workflow", "freeze", file, "both"});
        QVERIFY(again.data().value("was_frozen").toBool());
        QCOMPARE(frozenOf(file, "both"), key);
        freezeTo("sha256:" + QString(64, 'a'));
        const QString newer = fugue({"workflow", "freeze", file, "both"}).data().value("key").toString();
        QVERIFY(!newer.isEmpty() && newer != key);
        QCOMPARE(frozenOf(file, "both"), newer);
        QVERIFY(isFrozen(newer));
        QVERIFY(!isFrozen(key)); // the file holds what it names, and no more
    }

    void unfreezeReachesANodeInsideAGroup() {
        const QString file = m_dir.filePath("grouped.fugue");
        QFile out(file);
        QVERIFY(out.open(QIODevice::WriteOnly));
        out.write(QByteArray(R"({"fugue": 1, "graph": {"nodes": {"g": {"type": "local/g", "version": "1.0.0", "inputs": {}}}},
            "groups": {"local/g": {"version": "1.0.0", "name": "G", "inputs": [], "outputs": [], "nodes": {
                "in": {"type": "fugue/text", "version": "1.0.0", "inputs": {"text": "x"}, "frozen": "KEY"}}}}})").replace("KEY", "sha256:" + QByteArray(64, 'a')));
        out.close();
        const Outcome thawed = fugue({"workflow", "unfreeze", file, "g/in"});
        QVERIFY2(thawed.exitCode == 0, thawed.out + thawed.err);
        QVERIFY(fugue({"workflow", "unfreeze", file, "g/in"}).data().value("was_frozen") == QJsonValue(false));
        QCOMPARE(fugue({"workflow", "unfreeze", file, "g/nope"}).firstCode(), QStringLiteral("usage"));
    }

    // With no run record to name it, the check's key does, when the cache has that result.
    void freezeTakesTheChecksKeyWhenNoRunNamesOne() {
        const QString file = concatWorkflow();
        QCOMPARE(fugue({"run", file, "--wait"}).exitCode, 0);
        QCOMPARE(fugue({"cache", "clear", "--kind", "runs"}).exitCode, 0);
        const Outcome frozen = fugue({"workflow", "freeze", file, "both"});
        QVERIFY2(frozen.exitCode == 0, frozen.out + frozen.err);
        QCOMPARE(frozen.data().value("from").toString(), QStringLiteral("check"));
        QVERIFY(isFrozen(frozen.data().value("key").toString()));
    }

    void freezeRefusesInWordsWithItsCode() {
        const QString file = concatWorkflow();
        const Outcome before = fugue({"workflow", "freeze", file, "both"}); // never run: no result
        QCOMPARE(before.exitCode, 1);
        QCOMPARE(before.firstCode(), QStringLiteral("freeze_no_result"));
        QVERIFY(frozenOf(file, "both").isEmpty());
        QCOMPARE(fugue({"run", file, "--wait"}).exitCode, 0);
        QCOMPARE(fugue({"workflow", "freeze", file, "show"}).firstCode(), QStringLiteral("freeze_no_outputs"));
        const Outcome missing = fugue({"workflow", "freeze", file, "nope"});
        QCOMPARE(missing.firstCode(), QStringLiteral("usage"));
        QVERIFY(missing.out.contains("both"));
    }

    // 10.4: a result left by a deleted workflow can be released from the cache view.
    void aFrozenResultOfADeletedWorkflowIsListedAndReleased() {
        const QString file = concatWorkflow();
        QCOMPARE(fugue({"run", file, "--wait"}).exitCode, 0);
        const QString key = fugue({"workflow", "freeze", file, "both"}).data().value("key").toString();
        QVERIFY(QFile::remove(file));

        const QJsonObject entry = frozenEntry();
        QVERIFY(entry.value("releasable").toBool());
        QCOMPARE(entry.value("holders").toArray().at(0).toObject().value("state").toString(), QStringLiteral("file_gone"));

        const Outcome dry = fugue({"cache", "release", key.mid(7, 10), "--dry-run"});
        QCOMPARE(dry.exitCode, 0);
        QVERIFY(isFrozen(key));
        QCOMPARE(fugue({"cache", "release", "abc"}).firstCode(), QStringLiteral("usage")); // too short to name one
        QCOMPARE(fugue({"cache", "release", key.mid(7, 10)}).exitCode, 0);
        QVERIFY(!isFrozen(key));
        QVERIFY(fugue({"cache", "frozen"}).data().value("frozen").toArray().isEmpty());
    }

    void aBadOptionIsAUsageError() {
        for (const QStringList &args : {QStringList{"cache", "clear", "--kind", "pictures"},
                                        QStringList{"cache", "clear", "--older-than", "soon"},
                                        QStringList{"cache", "clear", "--kind", "thumbnails", "--workflow", "/w/a.fugue"},
                                        QStringList{"cache", "clear", "--kind", "runs", "--node", "blur"}}) {
            const Outcome out = fugue(args);
            QCOMPARE(out.exitCode, 1);
            QCOMPARE(out.firstCode(), QStringLiteral("usage"));
        }
    }
};

QTEST_GUILESS_MAIN(TestCliCache)
#include "test_cli_cache.moc"
