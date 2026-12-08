// `fugue canvas places` and the placement flags of `fugue canvas act` (#847 slice 6): where an action can run, what each place says of it, and
// the yes to a consent or a monthly budget that a run placed there asks for. Seam: the real `fugue` as a subprocess over XDG folders of the
// test's own, a paired host that does not answer (a name that does not resolve), a RunPod instance with no pod, and the toy provider module of
// tests/provider_module_support (priced $0.02 a picture, an address out there so a consent is asked). The stage nodes of the bundled
// Generative fill can run on a host or a pod and not on the toy; a stand-in action of one Generate Image node is what the toy can run. No network.

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QtTest>

#include "../test_paths.h"

namespace {

struct Outcome {
    int exitCode = -1;
    QByteArray out;
    QByteArray err;
    QJsonObject json() const { return QJsonDocument::fromJson(out).object(); }
    QJsonObject data() const { return json().value("data").toObject(); }
    QJsonObject error() const { return json().value("errors").toArray().at(0).toObject(); }
    QString errorCode() const { return error().value("code").toString(); }
    QJsonObject place(const QString &name) const {
        for (const QJsonValue place : data().value("places").toArray())
            if (place.toObject().value("name").toString() == name)
                return place.toObject();
        return {};
    }
    QStringList placeNames() const {
        QStringList names;
        for (const QJsonValue place : data().value("places").toArray())
            names << place.toObject().value("name").toString();
        return names;
    }
};

// One Generate Image of the toy model as a canvas action: the prompt is the toy's prompt, the picture goes to a new canvas.
const char *kCloudCreate = R"({"fugue": 1,
 "action": {"format": 1, "name": "Stand-in cloud create", "selection": "none",
            "inputs": [{"role": "prompt", "targets": ["g.prompt"]}]},
 "graph": {"nodes": {
   "g": {"type": "fugue/generate-image", "version": "1.1.0", "inputs": {"prompt": "", "width": 64, "height": 64,
         "model": {"resource": "fugue/image-model", "name": "toy"}}},
   "new": {"type": "fugue/canvas-new", "version": "1.0.0", "inputs": {"image": {"from": "g.image"}, "name": "Cloud create"}}}}})";

} // namespace

class TestCliCanvasPlaces : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    QString path(const QString &name) const { return m_dir.filePath(name); }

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

    // The toy module as the instance "Cloud" (an address out there, so its consent is asked, with a monthly budget or none), a paired host that does
    // not answer, and a RunPod instance with no pod up.
    void installProviders(const QString &budget) {
        const QString module = path("data/fugue/providers/io.example.toy");
        QDir().mkpath(module);
        QFile::remove(module + "/toy");
        QVERIFY(QFile::copy(fugueFakeModuleProvider(), module + "/toy"));
        QFile(module + "/toy").setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        write(module + "/provider.json", "{\"manifest\": 1, \"id\": \"io.example.toy\", \"version\": \"0.1.0\", \"name\": \"Toy\", \"transport\": \"stdio\", \"start\": {\"command\": [\"./toy\", \"--stdio\"]}, \"capabilities\": [\"image.generate\"]}");
        write(path("config/fugue/providers.json"),
              QStringLiteral("{\"providers\": ["
                             "{\"name\": \"gx10\", \"type\": \"fugue-helper\", \"address\": \"http://gx10.invalid:8787\", \"key\": \"k\"},"
                             "{\"name\": \"RunPod\", \"type\": \"runpod\"},"
                             "{\"name\": \"Cloud\", \"type\": \"io.example.toy\", \"address\": \"https://cloud.example.com/v1\"%1}]}")
                  .arg(budget.isEmpty() ? QString() : QStringLiteral(", \"monthly_budget_usd\": %1").arg(budget)).toUtf8());
    }

    QString canvas() const { return fugue({"canvas", "new", "--size", "64x64", "--background", "white", "--json"}).data().value("canvas").toString(); }

private slots:
    void init() {
        QVERIFY(m_dir.isValid());
        for (const char *name : {"cache", "state", "config", "data", "home"})
            QDir(path(name)).removeRecursively();
        QFile::remove(path("module.log"));
        QDir().mkpath(path("home"));
    }

    // The places are the window's Run on (Automatic, This computer, each paired host and RunPod instance in the person's order), each with whether it
    // answers and why not, and a pod's bill. A cloud service is no place for stage nodes it cannot run. A host that does not answer has no model list.
    void aPlaceIsListedWithWhetherItAnswers() {
        installProviders(QString());
        const Outcome listed = fugue({"canvas", "places", "generative-fill", "--json"});
        QVERIFY2(listed.exitCode == 0, listed.out.constData());
        QCOMPARE(listed.placeNames(), (QStringList{"", "local", "gx10", "RunPod"}));
        const QJsonObject host = listed.place("gx10");
        QCOMPARE(host.value("kind").toString(), QString("host"));
        QCOMPARE(host.value("state").toString(), QString("not_answering"));
        QVERIFY2(!host.value("reason").toString().isEmpty(), "a host that does not answer says why");
        QVERIFY(!host.contains("models"));
        QVERIFY(!host.value("billed").toBool());
        const QJsonObject pod = listed.place("RunPod");
        QCOMPARE(pod.value("kind").toString(), QString("runpod"));
        QCOMPARE(pod.value("state").toString(), QString("not_running"));
        QVERIFY(pod.value("billed").toBool());
        QVERIFY2(pod.value("reason").toString().contains("pod"), qPrintable(pod.value("reason").toString()));
        // A pod is off this computer as the run's consent check judges it: the panel asks before a run sends the picture there.
        QVERIFY(pod.value("off_machine").toBool());
        QVERIFY(!pod.value("allowed").toBool());
        QVERIFY(!listed.place("local").contains("off_machine"));
        // This computer has no Fugue helper here (FUGUE_HELPER is set empty): not ready, and Automatic says where it goes instead (owner's test,
        // 2026-12-08: a worktree with none was called ready while Automatic sent the run to a host).
        QCOMPARE(listed.place("local").value("state").toString(), QString("no_helper"));
        QCOMPARE(listed.place("local").value("reason").toString(), QString("This computer has no Fugue helper installed."));
        QVERIFY(listed.place("").value("reason").toString().contains("Automatic runs AI work on a host or service"));
        // An action that is not there is named back with the ones that are.
        QCOMPARE(fugue({"canvas", "places", "nowhere", "--json"}).errorCode(), QString("file_not_found"));
    }

    // `--set` is `canvas act`'s, read by the same code: the panel sends the Model chooser's file as `--set model=<name>` so each place speaks of the model
    // that will run. A name Fugue does not list is refused with the names it does, as the run refuses it; an input the action has not, likewise.
    void theValuesOfTheRunAreReadAsCanvasActReadsThem() {
        installProviders(QString());
        const Outcome unknown = fugue({"canvas", "places", "generative-fill", "--set", "model=not-a-model.gguf", "--json"});
        QCOMPARE(unknown.errorCode(), QString("usage"));
        QVERIFY2(unknown.error().value("message").toString().contains("not-a-model.gguf"), unknown.out.constData());
        const Outcome noInput = fugue({"canvas", "places", "generative-fill", "--set", "nope=1", "--json"});
        QCOMPARE(noInput.errorCode(), QString("usage"));
        QVERIFY(noInput.error().value("valid").toArray().contains(QJsonValue("model")));
        const Outcome noNode = fugue({"canvas", "places", "generative-fill", "--set", "nowhere.steps=2", "--json"});
        QCOMPARE(noNode.errorCode(), QString("usage"));
    }

    // A cloud service that can run every provider node of the action is a place (it is pinned with --provider), with what the run would cost there and
    // the month's budget against it: the figures `fugue run` decides on.
    void aCloudServiceThatCanRunTheWholeActionIsAPlaceWithItsCostAndBudget() {
        installProviders("0.05");
        write(path("home/cloud.fugue"), kCloudCreate);
        const Outcome listed = fugue({"canvas", "places", path("home/cloud.fugue"), "--json"});
        QVERIFY2(listed.exitCode == 0, listed.out.constData());
        const QJsonObject cloud = listed.place("Cloud");
        QCOMPARE(cloud.value("kind").toString(), QString("cloud"));
        QCOMPARE(cloud.value("state").toString(), QString("ready"));
        QVERIFY(cloud.value("off_machine").toBool()); // its address is out there: the pictures leave this computer
        QVERIFY(!cloud.value("allowed").toBool());    // and the person has not said yes to that
        QCOMPARE(cloud.value("cost").toObject().value("usd").toDouble(), 0.02);
        const QJsonObject month = cloud.value("budget").toArray().at(0).toObject();
        QCOMPARE(month.value("instance").toString(), QString("Cloud"));
        QCOMPARE(month.value("budget_usd").toDouble(), 0.05);
        QCOMPARE(month.value("estimate_usd").toDouble(), 0.02);
        QCOMPARE(month.value("state").toString(), QString("ok"));
        // A budget this picture would pass is "over", before anything is run.
        installProviders("0.01");
        QCOMPARE(fugue({"canvas", "places", path("home/cloud.fugue"), "--json"}).place("Cloud").value("budget").toArray().at(0).toObject().value("state").toString(),
                 QString("over"));
        // No budget, no figure: the estimate is still there.
        installProviders(QString());
        const QJsonObject free = fugue({"canvas", "places", path("home/cloud.fugue"), "--json"}).place("Cloud");
        QVERIFY(!free.contains("budget"));
        QCOMPARE(free.value("cost").toObject().value("usd").toDouble(), 0.02);
    }

    // `--on` reaches the place it names: a host that does not answer refuses the run, in its words and before anything is made, whatever the local files
    // are (none here: the host's list is the question there, not this computer's models); without it the missing models here are the refusal.
    void aRunPlacedOnAHostThatDoesNotAnswerIsRefusedInItsWords() {
        installProviders(QString());
        const QString id = canvas();
        QVERIFY(!id.isEmpty());
        const Outcome away = fugue({"canvas", "act", id, "generative-fill", "--rect", "8,8,24,24", "--on", "gx10", "--wait", "--json"});
        QCOMPARE(away.exitCode, 1);
        QCOMPARE(away.errorCode(), QString("provider_unreachable"));
        QVERIFY2(away.error().value("message").toString().contains("gx10"), qPrintable(away.error().value("message").toString()));
        const Outcome here = fugue({"canvas", "act", id, "generative-fill", "--rect", "8,8,24,24", "--on", "local", "--json"});
        QCOMPARE(here.errorCode(), QString("model_missing"));
        QCOMPARE(fugue({"canvas", "act", id, "generative-fill", "--rect", "8,8,24,24", "--json"}).errorCode(), QString("model_missing"));
    }

    // This computer's "Run AI nodes on" (#941): without --on an action goes there, so a host that does not answer refuses the run in its words
    // (nothing runs elsewhere), `--on auto` is still Automatic, and the places say where Automatic goes. A name that is no provider is said and
    // read as Automatic.
    void thisComputersDefaultPlacesARunAndAPlaceThatIsDownRefusesIt() {
        installProviders(QString());
        write(path("config/fugue/settings.json"), R"({"run_on": "gx10"})");
        const QString id = canvas();
        const QStringList act{"canvas", "act", id, "generative-fill", "--rect", "8,8,24,24", "--json"};
        const Outcome away = fugue(act + QStringList{"--wait"});
        QCOMPARE(away.errorCode(), QString("provider_unreachable"));
        QVERIFY2(away.error().value("message").toString().contains("gx10"), away.out.constData());
        QCOMPARE(fugue(act + QStringList{"--on", "auto"}).errorCode(), QString("model_missing"));
        const QJsonObject automatic = fugue({"canvas", "places", "generative-fill", "--json"}).place("");
        QCOMPARE(automatic.value("default").toString(), QString("gx10"));
        QCOMPARE(automatic.value("default_by").toString(), QString("computer"));
        // With no Fugue helper here, Automatic's reason names the place the setting sends the work to.
        QVERIFY2(automatic.value("reason").toString().endsWith("Automatic runs AI work on gx10."), qPrintable(automatic.value("reason").toString()));
        write(path("config/fugue/settings.json"), R"({"run_on": "gone"})");
        QCOMPARE(fugue(act).errorCode(), QString("model_missing"));
        QVERIFY(!fugue({"canvas", "places", "generative-fill", "--json"}).place("").contains("default"));
        const Outcome listed = fugue({"settings", "list", "--json"});
        QVERIFY2(listed.out.contains("run_on") && listed.out.contains("Automatic is used"), listed.out.constData());
    }

    // The consent and the monthly budget of a run placed on a cloud service are asked of the caller as `fugue run` does: a refusal that names its way
    // past, and the person's yes for this run alone (`--allow-remote`, `--over-budget`).
    void theConsentAndTheBudgetAreAnsweredPerRun() {
        installProviders("0.01");
        write(path("home/cloud.fugue"), kCloudCreate);
        const QString id = canvas(), action = path("home/cloud.fugue");
        const QStringList act{"canvas", "act", id, action, "--prompt", "a dot", "--provider", "Cloud", "--wait", "--json"};
        // The budget comes first, with the estimate, and names the flag (Settings alone, before).
        const Outcome over = fugue(act);
        QCOMPARE(over.errorCode(), QString("budget_exceeded"));
        QVERIFY2(over.error().value("hint").toString().contains("--over-budget Cloud"), qPrintable(over.error().value("hint").toString()));
        // A name that is no instance is named back.
        QCOMPARE(fugue(act + QStringList{"--over-budget", "Nowhere"}).errorCode(), QString("unknown_provider"));
        // With room in the month, the consent is the question.
        installProviders("1");
        QCOMPARE(fugue(act).errorCode(), QString("consent_needed"));
        // Both said, it runs on the service and makes the picture.
        const Outcome ran = fugue(act + QStringList{"--allow-remote", "Cloud"});
        QVERIFY2(ran.exitCode == 0, ran.out + ran.err);
        QVERIFY2(!ran.data().value("canvases").toArray().isEmpty(), ran.out.constData());
        // The yes to the budget is for that run: past it, `--over-budget` lets one go.
        // (another prompt: the same picture would be served from the cache, which costs nothing and asks nothing)
        installProviders("0.03");
        QStringList next = act;
        next[next.indexOf("a dot")] = "another dot";
        QCOMPARE(fugue(next + QStringList{"--allow-remote", "Cloud"}).errorCode(), QString("budget_exceeded"));
        const Outcome past = fugue(next + QStringList{"--allow-remote", "Cloud", "--over-budget", "Cloud"});
        QVERIFY2(past.exitCode == 0, past.out + past.err);
    }
};

QTEST_GUILESS_MAIN(TestCliCanvasPlaces)
#include "test_cli_canvas_places.moc"
