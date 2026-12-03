// A paid service's monthly budget through the command line (#403 part 4, spec 8.12, 13.1): `fugue run` says what is left and warns near the end,
// refuses a run that would pass it before a run folder is made (`budget_exceeded`), refuses a job nobody can price (`budget_unpriced`), takes
// `--over-budget <instance>` for the person's yes, and the worker holds a queued run to what the runs before it left, at its node, with no job sent.
//
// Seam: the real `fugue` and its workers as subprocesses, a scratch home, and the toy provider module of tests/provider_module_support (priced
// $0.02 a picture, jobs held by a file the test holds). The ledger is the scratch state folder's. No network.

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QtTest>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include "../test_paths.h"
#include "engine/queue.h"
#include "engine/run_folder.h"

namespace {

struct Outcome {
    int exitCode = -1;
    QByteArray out;
    QByteArray err;
    QJsonObject json() const { return QJsonDocument::fromJson(out).object(); }
    QJsonObject data() const { return json().value("data").toObject(); }
    QString firstCode() const { return json().value("errors").toArray().at(0).toObject().value("code").toString(); }
    QStringList warningCodes() const {
        QStringList codes;
        for (const QJsonValue warning : json().value("warnings").toArray())
            codes << warning.toObject().value("code").toString();
        return codes;
    }
};

// Holds the engine lock the way another Fugue does (flock) until destroyed: runs queue behind it.
struct Held {
    explicit Held(const QString &file) {
        QDir().mkpath(QFileInfo(file).path());
        fd = ::open(QFile::encodeName(file).constData(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd >= 0 && ::flock(fd, LOCK_EX | LOCK_NB) != 0) {
            ::close(fd);
            fd = -1;
        }
    }
    ~Held() { release(); }
    void release() {
        if (fd >= 0)
            ::close(fd);
        fd = -1;
    }
    int fd = -1;
};

} // namespace

class TestCliBudget : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    QString path(const QString &name) const { return m_dir.filePath(name); }
    QString runsRoot() const { return path("cache/fugue/runs"); }

    void write(const QString &file, const QByteArray &bytes) const {
        QDir().mkpath(QFileInfo(file).path());
        QFile handle(file);
        QVERIFY2(handle.open(QIODevice::WriteOnly | QIODevice::Truncate), qPrintable(file));
        handle.write(bytes);
    }

    Outcome fugue(const QStringList &args) const {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        for (const char *variable : {"FUGUE_HOME", "FUGUE_PROJECT", "FUGUE_BASE_XDG_CONFIG_HOME", "FUGUE_BASE_XDG_DATA_HOME", "FUGUE_BASE_XDG_STATE_HOME",
                                     "FUGUE_BASE_XDG_RUNTIME_DIR", "QT_QPA_PLATFORM", "DISPLAY", "WAYLAND_DISPLAY", "DBUS_SESSION_BUS_ADDRESS"})
            env.remove(QString::fromLatin1(variable));
        QDir().mkpath(path("runtime"));
        env.insert("XDG_CACHE_HOME", path("cache"));
        env.insert("XDG_STATE_HOME", path("state"));
        env.insert("XDG_CONFIG_HOME", path("config"));
        env.insert("XDG_DATA_HOME", path("data"));
        env.insert("XDG_RUNTIME_DIR", path("runtime"));
        env.insert("HOME", path("home"));
        env.insert("FUGUE_HELPER", "");
        env.insert("FAKE_MODULE_LOG", path("module.log"));
        env.insert("FAKE_MODULE_HOLD", path("hold")); // the module keeps a job running while this file exists
        if (m_unpriced)
            env.insert("FAKE_MODULE_UNPRICED", "1");
        QProcess process;
        process.setProcessEnvironment(env);
        process.setWorkingDirectory(path("home"));
        process.start(fugueBinary(), args);
        Outcome outcome;
        if (!process.waitForFinished(120000)) {
            process.kill();
            process.waitForFinished();
            qWarning("fugue timed out: %s", qPrintable(args.join(' ')));
            return outcome;
        }
        outcome.exitCode = process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -2;
        outcome.out = process.readAllStandardOutput();
        outcome.err = process.readAllStandardError();
        return outcome;
    }

    bool m_unpriced = false;

    // The toy module as the instance "Cloud" at an address out there (so a yes to its consent is asked for), with a monthly budget or none.
    void installCloud(const QString &budget) {
        const QString module = path("data/fugue/providers/io.example.toy");
        QDir().mkpath(module);
        QFile::remove(module + "/toy");
        QVERIFY(QFile::copy(fugueFakeModuleProvider(), module + "/toy"));
        QFile(module + "/toy").setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        write(module + "/provider.json", "{\"manifest\": 1, \"id\": \"io.example.toy\", \"version\": \"0.1.0\", \"name\": \"Toy\", \"transport\": \"stdio\", \"start\": {\"command\": [\"./toy\", \"--stdio\"]}, \"capabilities\": [\"image.generate\"]}");
        write(path("config/fugue/providers.json"),
              QStringLiteral("{\"providers\": [{\"name\": \"Cloud\", \"type\": \"io.example.toy\", \"address\": \"https://cloud.example.com/v1\"%1}]}")
                  .arg(budget.isEmpty() ? QString() : QStringLiteral(", \"monthly_budget_usd\": %1").arg(budget)).toUtf8());
    }

    // One Generate Image of the toy model: $0.02, and its prompt makes it a run of its own (nothing is served from the cache).
    QString picture(const QString &name, const QString &prompt, const QString &model = QStringLiteral("toy")) const {
        write(path(name),
              QStringLiteral("{\"fugue\": 1, \"graph\": {\"nodes\": {\"g\": {\"type\": \"fugue/generate-image\", \"version\": \"1.1.0\", \"inputs\": {\"prompt\": \"%1\", \"width\": 64, \"height\": 64,"
                             " \"model\": {\"resource\": \"fugue/image-model\", \"name\": \"%2\"}}}, \"out\": {\"type\": \"fugue/preview\", \"version\": \"1.0.0\", \"inputs\": {\"value\": {\"from\": \"g.image\"}}}}}}")
                  .arg(prompt, model).toUtf8());
        return path(name);
    }

    QString statusOf(const QString &id) const {
        const auto folder = fugue::RunFolder::open(runsRoot(), id);
        return folder.ok() ? folder->state().value("status").toString() : QString();
    }
    // The status of a run that has ended and whose worker has exited, else empty: the worker still writes after run.json says the run
    // ended (its queue entry, the file-hash memo), and init() removes those folders for the next test.
    QString endedStatus(const QString &id) const {
        const auto folder = fugue::RunFolder::open(runsRoot(), id);
        if (!folder.ok())
            return {};
        const QJsonObject state = folder->state();
        return fugue::isRunWorker(qint64(state.value("pid").toDouble()), id) ? QString() : state.value("status").toString();
    }
    int runCount() const { return QDir(runsRoot()).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size(); }
    int jobsSent() const {
        QFile log(path("module.log"));
        int sent = 0;
        if (log.open(QIODevice::ReadOnly))
            for (const QByteArray &line : log.readAll().split('\n'))
                sent += line.startsWith("submit");
        return sent;
    }
    QJsonObject spendOf(const QString &name) const {
        for (const QJsonValue entry : fugue({"provider", "list", "--json"}).data().value("providers").toArray())
            if (entry.toObject().value("name").toString() == name)
                return entry.toObject().value("spend").toObject();
        return {};
    }

private slots:
    void init() {
        QVERIFY(m_dir.isValid());
        for (const char *name : {"cache", "state", "config", "data", "home"})
            QVERIFY(QDir(path(name)).removeRecursively());
        for (const char *name : {"hold", "module.log"})
            QFile::remove(path(name));
        QDir().mkpath(path("home"));
        m_unpriced = false;
    }

    // A run that fits says what is left of the month and goes; one near the end is warned about; one past it is refused before a run folder
    // is made, with the code and the way past it; the person's yes (`--over-budget`) sends it, for that run only.
    void aRunIsHeldToTheBudgetFromTheCommandLine() {
        installCloud("0.05");
        const Outcome first = fugue({"run", picture("a.fugue", "a dot"), "--allow-remote", "Cloud", "--json"});
        QVERIFY2(first.exitCode == 0, first.out.constData());
        const QJsonObject figure = first.data().value("budget").toArray().at(0).toObject();
        QCOMPARE(figure.value("instance").toString(), QString("Cloud"));
        QCOMPARE(figure.value("budget_usd").toDouble(), 0.05);
        QCOMPARE(figure.value("remaining_usd").toDouble(), 0.05);
        QCOMPARE(figure.value("estimate_usd").toDouble(), 0.02);
        QCOMPARE(figure.value("percent").toInt(), 40);
        QCOMPARE(figure.value("state").toString(), QString("ok"));
        QVERIFY(first.warningCodes().isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(endedStatus(first.data().value("run").toString()), QString("ok"), 90000);
        QCOMPARE(spendOf("Cloud").value("spent_usd").toDouble(), 0.02);
        QCOMPARE(spendOf("Cloud").value("remaining_usd").toDouble(), 0.03);

        // 0.04 of 0.05 is the warning's 80%: the run goes and says so.
        const Outcome second = fugue({"run", picture("b.fugue", "another dot"), "--allow-remote", "Cloud", "--json"});
        QVERIFY2(second.exitCode == 0, second.out.constData());
        QCOMPARE(second.data().value("budget").toArray().at(0).toObject().value("state").toString(), QString("near"));
        QCOMPARE(second.warningCodes(), QStringList{"budget_near"});
        QTRY_COMPARE_WITH_TIMEOUT(endedStatus(second.data().value("run").toString()), QString("ok"), 90000);

        // A third would make it 0.06: refused before anything is made.
        const int runs = runCount(), jobs = jobsSent();
        const Outcome third = fugue({"run", picture("c.fugue", "a third dot"), "--allow-remote", "Cloud", "--json"});
        QCOMPARE(third.exitCode, 1);
        QCOMPARE(third.firstCode(), QString("budget_exceeded"));
        const QJsonObject error = third.json().value("errors").toArray().at(0).toObject();
        QVERIFY2(error.value("message").toString().contains("Cloud") && error.value("message").toString().contains("$0.05"), qPrintable(error.value("message").toString()));
        QVERIFY2(error.value("hint").toString().contains("--over-budget Cloud"), qPrintable(error.value("hint").toString()));
        QCOMPARE(runCount(), runs);
        QCOMPARE(jobsSent(), jobs);
        // An instance that is none is named back.
        QCOMPARE(fugue({"run", picture("c.fugue", "a third dot"), "--allow-remote", "Cloud", "--over-budget", "Nowhere", "--json"}).firstCode(), QString("unknown_provider"));
        // The yes: it goes, and the month then holds six cents of a five cent budget.
        const Outcome past = fugue({"run", picture("c.fugue", "a third dot"), "--allow-remote", "Cloud", "--over-budget", "Cloud", "--json"});
        QVERIFY2(past.exitCode == 0, past.out.constData());
        QTRY_COMPARE_WITH_TIMEOUT(endedStatus(past.data().value("run").toString()), QString("ok"), 90000);
        QCOMPARE(spendOf("Cloud").value("spent_usd").toDouble(), 0.06);
        QCOMPARE(spendOf("Cloud").value("remaining_usd").toDouble(), 0.0);
        // And the next without the flag is refused again: the yes was for that run.
        QCOMPARE(fugue({"run", picture("d.fugue", "a fourth dot"), "--allow-remote", "Cloud", "--json"}).firstCode(), QString("budget_exceeded"));
    }

    // A service with no budget is never refused, and what it spends is kept for the day one is set.
    void aServiceWithNoBudgetIsNotHeldToOne() {
        installCloud(QString());
        for (const char *prompt : {"one", "two", "three"}) {
            const Outcome run = fugue({"run", picture("n.fugue", prompt), "--allow-remote", "Cloud", "--json"});
            QVERIFY2(run.exitCode == 0, run.out.constData());
            QVERIFY(!run.data().contains("budget"));
            QTRY_COMPARE_WITH_TIMEOUT(endedStatus(run.data().value("run").toString()), QString("ok"), 90000);
        }
        const QJsonObject spend = spendOf("Cloud");
        QCOMPARE(spend.value("spent_usd").toDouble(), 0.06);
        QVERIFY(!spend.contains("budget_usd"));
    }

    // A model that says no price cannot be kept to a budget: refused with its own code, sent with the yes, its cost then unknown, never zero.
    void aJobWithNoPriceIsRefusedUnderABudgetAndSentWithTheYes() {
        m_unpriced = true;
        installCloud("1");
        const QString flow = picture("u.fugue", "no price", "toy-unpriced");
        const Outcome refused = fugue({"run", flow, "--allow-remote", "Cloud", "--json"});
        QCOMPARE(refused.exitCode, 1);
        QCOMPARE(refused.firstCode(), QString("budget_unpriced"));
        QVERIFY(refused.json().value("errors").toArray().at(0).toObject().value("message").toString().contains("g"));
        QCOMPARE(jobsSent(), 0);
        const Outcome sent = fugue({"run", flow, "--allow-remote", "Cloud", "--over-budget", "Cloud", "--json"});
        QVERIFY2(sent.exitCode == 0, sent.out.constData());
        QTRY_COMPARE_WITH_TIMEOUT(endedStatus(sent.data().value("run").toString()), QString("ok"), 90000);
        QCOMPARE(spendOf("Cloud").value("unknown_jobs").toInt(), 1);
        QCOMPARE(spendOf("Cloud").value("spent_usd").toDouble(), 0.0);
    }

    // Two runs queued behind another one both pass the check made when they are started (nothing is spent yet); the worker holds the second to what
    // the first spent when its turn comes, at its node, and sends nothing. This is what the reservation is for: a check before the run cannot see
    // what the runs ahead of it will spend.
    void aQueuedRunIsHeldToWhatTheOnesBeforeItSpentAtItsTurn() {
        installCloud("0.03"); // room for one picture of two cents
        QString first, second;
        {
            Held engine(path("state/fugue/engine.lock"));
            QVERIFY(engine.fd >= 0);
            QFile hold(path("hold"));
            QVERIFY(hold.open(QIODevice::WriteOnly)); // the first run's job will stay in flight
            hold.close();
            const Outcome a = fugue({"run", picture("a.fugue", "first"), "--allow-remote", "Cloud", "--json"});
            const Outcome b = fugue({"run", picture("b.fugue", "second"), "--allow-remote", "Cloud", "--json"});
            QVERIFY2(a.exitCode == 0 && b.exitCode == 0, (a.out + b.out).constData()); // both pass: nothing is spent or held yet
            first = a.data().value("run").toString();
            second = b.data().value("run").toString();
        } // the engine lock is let go: the first run takes its turn
        QTRY_COMPARE_WITH_TIMEOUT(jobsSent(), 1, 90000);
        QCOMPARE(statusOf(first), QString("running"));
        QCOMPARE(spendOf("Cloud").value("reserved_usd").toDouble(), 0.02); // held while the job is out
        QCOMPARE(statusOf(second), QString("queued"));
        // A run started now, from another process, sees what the first holds: the check before the run counts it, though nothing is spent yet.
        const Outcome third = fugue({"run", picture("c.fugue", "third"), "--allow-remote", "Cloud", "--json"});
        QCOMPARE(third.firstCode(), QString("budget_exceeded"));
        QVERIFY(QFile::remove(path("hold"))); // the job ends
        QTRY_COMPARE_WITH_TIMEOUT(endedStatus(first), QString("ok"), 90000);
        QTRY_COMPARE_WITH_TIMEOUT(endedStatus(second), QString("failed"), 90000);
        QCOMPARE(jobsSent(), 1); // the second sent nothing
        const QJsonObject state = fugue::RunFolder::open(runsRoot(), second)->state();
        QCOMPARE(state.value("errors").toArray().at(0).toObject().value("code").toString(), QString("budget_exceeded"));
        QCOMPARE(spendOf("Cloud").value("spent_usd").toDouble(), 0.02);
        QCOMPARE(spendOf("Cloud").value("reserved_usd").toDouble(), 0.0);
    }

    // The budget is decided first, with the estimate: a run past it is refused for that, before the consent is asked (and so before any model is
    // fetched or any file sent to a host, which come after the consent). The consent was asked first, and said consent_needed, before.
    void theBudgetIsDecidedBeforeTheConsentIsAsked() {
        installCloud("0.01");
        const int runs = runCount();
        const Outcome refused = fugue({"run", picture("a.fugue", "a dot"), "--json"}); // no --allow-remote: it would send a prompt off this machine
        QCOMPARE(refused.firstCode(), QString("budget_exceeded"));
        QCOMPARE(runCount(), runs);
        // With room in the month the consent is the question, as ever.
        installCloud("1");
        QCOMPARE(fugue({"run", picture("a.fugue", "a dot"), "--json"}).firstCode(), QString("consent_needed"));
    }

    // A ledger that does not read keeps no month: with a budget set the run is refused before a run folder is made, the message naming the file
    // (the worker failed at its node, after a run folder and a worker were made, before).
    void aLedgerThatDoesNotReadRefusesTheRunBeforeAFolderIsMade() {
        installCloud("5");
        write(path("state/fugue/spend.json"), "{not json");
        const int runs = runCount();
        const Outcome refused = fugue({"run", picture("a.fugue", "a dot"), "--allow-remote", "Cloud", "--json"});
        QCOMPARE(refused.exitCode, 1);
        QCOMPARE(refused.firstCode(), QString("invalid_json"));
        const QString message = refused.json().value("errors").toArray().at(0).toObject().value("message").toString();
        QVERIFY2(message.contains("spend.json") && message.contains("Cloud"), qPrintable(message));
        QCOMPARE(runCount(), runs);
        QCOMPARE(jobsSent(), 0);
        // No budget, no ledger kept: the same file is no concern of a service with none.
        installCloud(QString());
        const Outcome free = fugue({"run", picture("b.fugue", "a dot"), "--allow-remote", "Cloud", "--json"});
        QVERIFY2(free.exitCode == 0, free.out.constData());
        QTRY_COMPARE_WITH_TIMEOUT(endedStatus(free.data().value("run").toString()), QString("ok"), 90000);
    }

    // A budget in providers.json that cannot be one ("five") is no budget, and says so: a warning when providers are registered, and an invalid budget
    // in `provider list`, where it said "no budget" before.
    void aBudgetThatCannotBeOneIsSaidNotGuessed() {
        installCloud("\"five\"");
        const Outcome listed = fugue({"provider", "list", "--json"});
        const QJsonObject spend = listed.data().value("providers").toArray().at(0).toObject().value("spend").toObject();
        QVERIFY(!spend.contains("budget_usd"));
        QVERIFY2(spend.value("budget_problem").toString().contains("five"), qPrintable(spend.value("budget_problem").toString()));
        QVERIFY2(fugue({"provider", "list"}).out.contains("budget invalid"), "provider list says it");
        const Outcome run = fugue({"run", picture("a.fugue", "a dot"), "--allow-remote", "Cloud", "--json"});
        QVERIFY2(run.exitCode == 0, run.out.constData());
        QTRY_COMPARE_WITH_TIMEOUT(endedStatus(run.data().value("run").toString()), QString("ok"), 90000);
        const QJsonObject state = fugue::RunFolder::open(runsRoot(), run.data().value("run").toString())->state(); // the worker registers the providers, and says it
        QStringList codes;
        for (const QJsonValue &error : state.value("errors").toArray())
            codes << error.toObject().value("code").toString() + ":" + error.toObject().value("message").toString();
        QVERIFY2(codes.join(' ').contains("invalid_document:monthly_budget_usd of Cloud"), qPrintable(QJsonDocument(state).toJson()));
    }

    // `fugue provider list` says where each instance runs and, for a paid one, its budget and the month: it asks no provider anything.
    void providerListSaysTheBudgetAndTheMonth() {
        installCloud("5.50");
        const Outcome listed = fugue({"provider", "list", "--json"});
        QVERIFY2(listed.exitCode == 0, listed.out.constData());
        const QJsonObject cloud = listed.data().value("providers").toArray().at(0).toObject();
        QCOMPARE(cloud.value("name").toString(), QString("Cloud"));
        QCOMPARE(cloud.value("placement").toString(), QString("cloud"));
        QCOMPARE(cloud.value("spend").toObject().value("budget_usd").toDouble(), 5.5);
        QCOMPARE(cloud.value("spend").toObject().value("remaining_usd").toDouble(), 5.5);
        QVERIFY(fugue({"provider", "list"}).out.contains("$5.50"));
        QCOMPARE(fugue({"providers", "list", "--json"}).data().value("providers").toArray().size(), 1); // the plural is the same command (13.1)
        QVERIFY(!QFile::exists(path("module.log"))); // the module was never started
    }
};

QTEST_GUILESS_MAIN(TestCliBudget)
#include "test_cli_budget.moc"
