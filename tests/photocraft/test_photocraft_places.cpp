// The PhotoCraft panel's Run on (#847 slice 6, src/photocraft/photocraft_places.h): what `fugue canvas places` says read into places and said in words,
// the flags the run carries for the chosen place, the question a paid or off-computer place asks before the run, and the panel against a stand-in
// `fugue` (tests/photocraft/fake_places_fugue.sh) and the fake companion. Fugue decides placement (tests/cli/test_cli_canvas_places.cpp); here is only
// that the panel asks it, says it, and sends the person's choice on as Fugue's own flags. No window.

#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QtTest>

#include "../test_paths.h"
#include "photocraft/photocraft_panel.h"
#include "photocraft/photocraft_places.h"

using namespace fugue;
using namespace fugue::photocraft;

namespace {

template <class Done> bool soon(Done done) {
    QElapsedTimer timer;
    timer.start();
    while (!done()) {
        if (timer.elapsed() > 5000)
            return false;
        QTest::qWait(5);
    }
    return true;
}
#define SOON_VERIFY(condition) \
    do { \
        soon([&] { return (condition); }); \
        QVERIFY(condition); \
    } while (false)
#define SOON_COMPARE(actual, expected) \
    do { \
        soon([&] { return (actual) == (expected); }); \
        QCOMPARE(actual, expected); \
    } while (false)

// A `canvas places` answer: the places as JSON objects, in order, for the action Generative fill runs.
QByteArray answer(const QStringList &places, const QString &action = QStringLiteral("generative-fill")) {
    return QStringLiteral(R"({"ok": true, "data": {"action": "%1", "places": [%2]}})").arg(action, places.join(QLatin1Char(','))).toUtf8();
}

const QString kAuto = QStringLiteral(R"({"name": "", "kind": "auto", "state": "unknown", "billed": false})");
const QString kLocal = QStringLiteral(R"({"name": "local", "kind": "local", "state": "ready", "billed": false})");

QString host(const QString &state, const QString &models, const QString &reason = {}) {
    return QStringLiteral(R"({"name": "gx10", "kind": "host", "state": "%1", "billed": false%2%3})")
        .arg(state, reason.isEmpty() ? QString() : QStringLiteral(R"(, "reason": "%1")").arg(reason),
             models.isEmpty() ? QString() : QStringLiteral(R"(, "models": %1)").arg(models));
}

QString models(int total, int missing, int fetchable, int here = 0, double bytes = 8351029224.0, const QString &hostFiles = QStringLiteral("[]")) {
    return QStringLiteral(R"({"total": %1, "missing": %2, "missing_here": %3, "fetchable": %4, "size_bytes": %5, "unknown_sizes": 0, "licenses": [], "problems": [], "host_files": %6})")
        .arg(total).arg(missing).arg(here).arg(fetchable).arg(bytes, 0, 'f', 0).arg(hostFiles);
}

// The host has a file of the model's name and another size (`canvas places`, models.host_files): the one gx10 has in place of the Qwen3 text encoder.
const QString kOwnFile = QStringLiteral(
    R"([{"model": "qwen3/Qwen3-4B-Q8_0.gguf", "file": "flux2-klein-4b-sdcpp-cuda/004c5cd45fc1b6f0/Qwen3-4B-Q8_0.gguf", "size": 4280404704}])");

QString cloud(const QString &state, const QString &cost, const QString &budget, bool allowed) {
    return QStringLiteral(R"({"name": "Cloud", "kind": "cloud", "state": "ready", "billed": false, "off_machine": true, "allowed": %1%2%3})")
        .arg(allowed ? QStringLiteral("true") : QStringLiteral("false"), cost.isEmpty() ? QString() : QStringLiteral(R"(, "cost": %1)").arg(cost),
             budget.isEmpty() ? QString() : QStringLiteral(R"(, "budget": [%1])").arg(budget))
        .replace(QStringLiteral("%STATE%"), state);
}

QString figure(const QString &state, double spent, double budget, double estimate) {
    return QStringLiteral(R"({"instance": "Cloud", "state": "%1", "budget_usd": %2, "spent_usd": %3, "reserved_usd": 0, "remaining_usd": %4, "estimate_usd": %5,
                             "at_least": false, "percent": %6})")
        .arg(state).arg(budget).arg(spent).arg(std::max(0.0, budget - spent)).arg(estimate).arg(int((spent + estimate) / budget * 100));
}

QString scenePath(const QTemporaryDir &dir, const QString &name) { return dir.filePath(name); }

} // namespace

class TestPhotoCraftPlaces : public QObject {
    Q_OBJECT

    QTemporaryDir *m_dir = nullptr;

    void write(const QString &name, const QByteArray &bytes) const {
        QFile file(scenePath(*m_dir, name));
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write(bytes);
    }
    QStringList lines(const QString &name) const {
        QFile file(scenePath(*m_dir, name));
        if (!file.open(QIODevice::ReadOnly))
            return {};
        return QString::fromUtf8(file.readAll()).split('\n', Qt::SkipEmptyParts);
    }
    // The run calls of the fake companion: "start run fill ..." without their time.
    QStringList runs() const {
        QStringList out;
        for (const QString &line : lines("calls")) {
            const QStringList words = line.split(' ');
            if (words.size() > 2 && words.at(1) == QLatin1String("start") && words.at(2) == QLatin1String("run"))
                out << line.section(' ', 2);
        }
        return out;
    }

    // A panel with the fake companion, the stand-in `fugue` for the places, and the form read: Generative fill, ready to go.
    void readyPanel(PhotoCraftPanel &panel) {
        panel.setPollInterval(30);
        panel.setFugueBinary(QStringLiteral("/opt/this/fugue"));
        panel.setBundledFolder({});
        panel.setPlacesProgram(fugueSourceDir() + QStringLiteral("/tests/photocraft/fake_places_fugue.sh"));
        panel.setActive(true);
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        SOON_COMPARE(panel.actionsKind(), QStringLiteral("ready"));
    }

private slots:
    void init() {
        m_dir = new QTemporaryDir;
        QVERIFY(m_dir->isValid());
        qputenv("FAKE_PC_DIR", m_dir->path().toUtf8());
        qputenv("FUGUE_PHOTOCRAFT", (fugueSourceDir() + QStringLiteral("/tests/photocraft/fake_companion.sh")).toUtf8());
        write("fill.script", "{\"event\": \"done\", \"layer\": \"Fill\", \"document\": null, \"seconds\": {\"out\": 0.1, \"fugue\": 0.2, \"back\": 0.1}}\n");
    }
    void cleanup() {
        qunsetenv("FAKE_PC_DIR");
        qunsetenv("FUGUE_PHOTOCRAFT");
        delete m_dir;
        m_dir = nullptr;
    }

    // What Fugue says is read strictly: a wrong type, a missing key, a refusal or output that is no JSON is a reason, never a guess.
    void whatFugueSaysIsReadStrictly() {
        QString why;
        const auto list = parsePlaces(answer({kAuto, kLocal, host("ready", models(3, 2, 2)), cloud("ready", R"({"kind": "about", "amount": "$0.02"})",
                                                                                                  figure("near", 0.03, 0.05, 0.02), false)}), &why);
        QVERIFY2(list, qPrintable(why));
        QCOMPARE(list->places.size(), 4);
        QCOMPARE(list->places.at(2).name, QStringLiteral("gx10"));
        QVERIFY(list->places.at(2).models && list->places.at(2).models->missing == 2 && list->places.at(2).models->fetchable == 2);
        QCOMPARE(list->places.at(3).costAmount, QStringLiteral("$0.02"));
        QCOMPARE(list->places.at(3).budget.at(0).state, QStringLiteral("near"));
        QVERIFY(list->places.at(3).offMachine && !list->places.at(3).allowed);
        QVERIFY(!parsePlaces("not json", &why) && !why.isEmpty());
        QVERIFY(!parsePlaces("", &why) && why.contains(QStringLiteral("nothing")));
        QVERIFY(!parsePlaces(R"({"ok": false, "errors": [{"code": "x", "message": "There is no action nowhere."}]})", &why));
        QCOMPARE(why, QStringLiteral("There is no action nowhere."));
        QVERIFY(!parsePlaces(R"({"ok": true, "data": {"places": [{"name": "x"}]}})", &why));
        QVERIFY(!parsePlaces(R"({"ok": true, "data": {"places": [{"name": "x", "kind": "host", "state": "ready", "billed": "yes"}]}})", &why));
        QVERIFY(why.contains(QStringLiteral("billed")));
        QVERIFY(!parsePlaces(R"({"ok": true, "data": {"places": [{"name": "x", "kind": "host", "state": "ready", "models": {"missing": "two"}}]}})", &why));
    }

    // The files a host has in place of the workflow's (`models.host_files`) are read as they are said: which model, the host's file and its size. A list that
    // is not one, or a row with no file, is a reason, never a guess; an older Fugue says none.
    void aHostsOwnFileOfAModelsNameIsRead() {
        QString why;
        const auto list = parsePlaces(answer({kAuto, kLocal, host("ready", models(3, 1, 0, 0, 0, kOwnFile))}), &why);
        QVERIFY2(list, qPrintable(why));
        const PlaceModels &read = *list->places.at(2).models;
        QCOMPARE(read.hostFiles.size(), 1);
        QCOMPARE(read.hostFiles.first().model, QStringLiteral("qwen3/Qwen3-4B-Q8_0.gguf"));
        QCOMPARE(read.hostFiles.first().file, QStringLiteral("flux2-klein-4b-sdcpp-cuda/004c5cd45fc1b6f0/Qwen3-4B-Q8_0.gguf"));
        QCOMPARE(read.hostFiles.first().size, 4280404704.0);
        const auto older = parsePlaces(answer({kAuto, kLocal, host("ready", R"({"total": 3, "missing": 1, "fetchable": 0})")}), &why);
        QVERIFY2(older && older->places.at(2).models->hostFiles.isEmpty(), qPrintable(why));
        QVERIFY(!parsePlaces(answer({kAuto, kLocal, host("ready", models(3, 1, 0, 0, 0, R"("qwen3")"))}), &why));
        QVERIFY(why.contains(QStringLiteral("host_files")));
        QVERIFY(!parsePlaces(answer({kAuto, kLocal, host("ready", models(3, 1, 0, 0, 0, R"([{"model": "qwen3/Qwen3-4B-Q8_0.gguf"}])"))}), &why));
        QVERIFY(why.contains(QStringLiteral("file")));
    }

    // The panel asks Fugue where the action that runs can go, and shows the chooser only when there is a choice to make.
    void thePlacesAreAskedOfFugueForTheActionThatRunsAndShownWhenThereIsAChoice() {
        write("places.json", answer({kAuto, kLocal}));
        PhotoCraftPanel panel;
        readyPanel(panel);
        SOON_VERIFY(!lines("places-calls").isEmpty());
        QCOMPARE(lines("places-calls").first(), QStringLiteral("canvas places generative-fill --json"));
        SOON_COMPARE(panel.places()->options().size(), 2);
        QVERIFY(!panel.places()->shown()); // nothing to choose: no row, no words, no flag
        QVERIFY(panel.places()->line().isEmpty());
        QVERIFY(panel.places()->arguments().isEmpty());
        write("places.json", answer({kAuto, kLocal, host("ready", models(3, 0, 0))}));
        panel.places()->refresh();
        SOON_VERIFY(panel.places()->shown());
        QCOMPARE(panel.places()->options().at(2).toMap().value("text").toString(), QStringLiteral("gx10"));
        QCOMPARE(panel.places()->options().at(0).toMap().value("text").toString(), QStringLiteral("Automatic"));
        QCOMPARE(panel.places()->options().at(1).toMap().value("text").toString(), QStringLiteral("This computer"));
        QCOMPARE(panel.places()->current(), QStringLiteral("auto"));
    }

    // Nothing is asked and nothing is sent until the panel is given a `fugue` to ask.
    void withNoProgramThereIsNoRunOnAndNoFlag() {
        write("places.json", answer({kAuto, kLocal, host("ready", models(3, 0, 0))}));
        PhotoCraftPanel panel;
        panel.setPollInterval(30);
        panel.setBundledFolder({});
        panel.setActive(true);
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QTest::qWait(100);
        QVERIFY(lines("places-calls").isEmpty() && !panel.places()->shown());
        panel.setPrompt(QStringLiteral("a fern"));
        QVERIFY(panel.generate());
        SOON_VERIFY(!runs().isEmpty());
        QVERIFY2(!runs().first().contains(QStringLiteral("--on")) && !runs().first().contains(QStringLiteral("--fetch-missing")), qPrintable(runs().first()));
    }

    // A host that has the models: said once, plainly, and the run goes there with `--on` and nothing else; this computer's own models do not matter.
    void aHostThatHasTheModelsIsSaidAndTheRunGoesThereWithOnAlone() {
        write("places.json", answer({kAuto, kLocal, host("ready", models(3, 0, 0))}));
        PhotoCraftPanel panel;
        panel.setReadiness([](const QString &, const QString &) {
            ModelsReadiness missing;
            missing.kind = ModelsReadiness::Kind::Missing;
            missing.missing = 3;
            missing.size = QStringLiteral("8.9 GB");
            missing.canFetch = true;
            return missing;
        }, [](const QString &, const QString &) {});
        readyPanel(panel);
        SOON_VERIFY(panel.places()->shown());
        QCOMPARE(panel.modelsKind(), QStringLiteral("missing")); // on this computer the models are not here...
        QCOMPARE(panel.blocker(), QStringLiteral("Get the models first."));
        panel.places()->select(QStringLiteral("gx10"));
        QCOMPARE(panel.places()->line(), QStringLiteral("gx10 has the models for Generative fill."));
        QVERIFY(panel.places()->tone().isEmpty());
        QCOMPARE(panel.modelsKind(), QStringLiteral("unknown")); // ...and that is not the question for gx10
        QVERIFY(!panel.canGetReady());
        QVERIFY2(panel.blocker().contains(QStringLiteral("Describe")) || panel.canGenerate(), qPrintable(panel.blocker()));
        QCOMPARE(panel.primaryText(), QStringLiteral("Generate"));
        QVERIFY(panel.generate());
        SOON_VERIFY(!runs().isEmpty());
        QVERIFY2(runs().first().contains(QStringLiteral("--on gx10 --json")), qPrintable(runs().first()));
        QVERIFY(!runs().first().contains(QStringLiteral("--fetch-missing")));
        SOON_COMPARE(panel.resultKind(), QStringLiteral("done"));
    }

    // A host that lacks models it can get by itself: Generate becomes Download and run, says how much and from where, and sends --fetch-missing.
    void aHostThatLacksModelsItCanGetItselfDownloadsThemOnTheRun() {
        write("places.json", answer({kAuto, kLocal, host("ready", models(3, 2, 2))}));
        PhotoCraftPanel panel;
        readyPanel(panel);
        SOON_VERIFY(panel.places()->shown());
        panel.places()->select(QStringLiteral("gx10"));
        QCOMPARE(panel.places()->line(), QStringLiteral("gx10 does not have 2 of the models for Generative fill: 8.4 GB. Generate gets them there first, from where they come from. License not stated."));
        QCOMPARE(panel.places()->tone(), QStringLiteral("warn"));
        QCOMPARE(panel.primaryText(), QStringLiteral("Download and run"));
        QVERIFY(panel.canGenerate());
        QVERIFY(panel.generate());
        SOON_VERIFY(!runs().isEmpty());
        QVERIFY2(runs().first().contains(QStringLiteral("--on gx10 --fetch-missing --json")), qPrintable(runs().first()));
    }

    // A host that has its own file of a model's name and another size (gx10's Qwen3 text encoder under the Q8_0 Klein) is not blocked: Generate asks Fugue's own
    // question, in Fugue's words, and the yes is `--use-host-files` for that run alone. Cancel sends nothing; a yes whose run could not start is not kept.
    void aHostsOwnFileOfTheModelsNameIsAskedAndTheYesIsForThatRunAlone() {
        write("places.json", answer({kAuto, kLocal, host("ready", models(3, 1, 0, 0, 0, kOwnFile))}));
        PhotoCraftPanel panel;
        readyPanel(panel);
        panel.setPrompt(QStringLiteral("a fern"));
        SOON_VERIFY(panel.places()->shown());
        panel.places()->select(QStringLiteral("gx10"));
        QVERIFY2(panel.blocker().isEmpty(), qPrintable(panel.blocker()));
        QCOMPARE(panel.places()->tone(), QStringLiteral("warn"));
        QCOMPARE(panel.primaryText(), QStringLiteral("Generate")); // nothing downloads
        QCOMPARE(panel.places()->line(),
                 QStringLiteral("gx10 has a file named flux2-klein-4b-sdcpp-cuda/004c5cd45fc1b6f0/Qwen3-4B-Q8_0.gguf (4.3 GB), not known to be the workflow's. "
                                "Generate asks whether to use it."));
        QVERIFY(panel.canGenerate());
        QVERIFY(!panel.generate()); // asks first
        QVERIFY(runs().isEmpty());
        const QVariantMap asked = panel.places()->question();
        QCOMPARE(asked.value("title").toString(), QStringLiteral("Use the files gx10 has?")); // the window's own words
        QCOMPARE(asked.value("lines").toStringList(),
                 QStringList{QStringLiteral("gx10 has a file named flux2-klein-4b-sdcpp-cuda/004c5cd45fc1b6f0/Qwen3-4B-Q8_0.gguf (4.3 GB). Use it?")});
        QCOMPARE(asked.value("yes").toString(), QStringLiteral("Use and run"));
        QVERIFY(asked.value("advice").toString().contains(QStringLiteral("The run reads the host's file, and its nodes say it is not the workflow's own.")));
        QVERIFY(asked.value("advice").toString().contains(QStringLiteral("This yes is for this run only")));
        // No: nothing is started, and no yes is left over.
        panel.places()->answer(false);
        QTest::qWait(50);
        QVERIFY(runs().isEmpty());
        QVERIFY(!panel.places()->arguments().contains(QStringLiteral("--use-host-files")));
        QVERIFY(!panel.generate()); // asked again
        // Yes: the run goes with the flag, and no --fetch-missing (nothing is downloaded).
        panel.places()->answer(true);
        SOON_VERIFY(!runs().isEmpty());
        QVERIFY2(runs().first().contains(QStringLiteral("--on gx10 --use-host-files --json")), qPrintable(runs().first()));
        QVERIFY(!runs().first().contains(QStringLiteral("--fetch-missing")));
        SOON_COMPARE(panel.resultKind(), QStringLiteral("done"));
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        write("fill.script", "{\"event\": \"done\", \"layer\": \"Fill\", \"document\": null, \"seconds\": {\"out\": 0.1, \"fugue\": 0.2, \"back\": 0.1}}\n");
        QVERIFY(!panel.generate()); // the yes was for that run: asked again, and nothing more was sent
        QCOMPARE(runs().size(), 1);
        // A yes whose run could not start (the companion gone the moment it was given) is not kept for the next.
        const QByteArray companion = qgetenv("FUGUE_PHOTOCRAFT");
        qputenv("FUGUE_PHOTOCRAFT", scenePath(*m_dir, QStringLiteral("no-companion")).toUtf8());
        panel.places()->answer(true);
        QTest::qWait(50);
        QCOMPARE(runs().size(), 1);
        qputenv("FUGUE_PHOTOCRAFT", companion);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY(!panel.generate()); // asked again
        QVERIFY(!panel.places()->question().isEmpty());
        QVERIFY(!panel.places()->arguments().contains(QStringLiteral("--use-host-files")));
    }

    // The question holds every yes the run needs: a host that also downloads models asks about its file and still sends --fetch-missing (that press is
    // the download's yes), and one yes sends both flags.
    void aHostFileAndAFetchAreOneRunAndTheYesesAreOneQuestion() {
        write("places.json", answer({kAuto, kLocal, host("ready", models(3, 2, 1, 0, 8351029224.0, kOwnFile))}));
        PhotoCraftPanel panel;
        readyPanel(panel);
        panel.setPrompt(QStringLiteral("a fern"));
        SOON_VERIFY(panel.places()->shown());
        panel.places()->select(QStringLiteral("gx10"));
        QVERIFY2(panel.blocker().isEmpty(), qPrintable(panel.blocker()));
        QCOMPARE(panel.primaryText(), QStringLiteral("Download and run"));
        QVERIFY(panel.places()->line().contains(QStringLiteral("gx10 does not have 1 of the models for Generative fill: 8.4 GB.")));
        QVERIFY(panel.places()->line().contains(QStringLiteral("Generate asks whether to use it.")));
        QVERIFY(!panel.generate());
        panel.places()->answer(true);
        SOON_VERIFY(!runs().isEmpty());
        QVERIFY2(runs().first().contains(QStringLiteral("--on gx10 --fetch-missing --use-host-files --json")), qPrintable(runs().first()));
    }

    // A file the host has that cannot stand in (Fugue says why, in `problems`), or models it cannot get besides it, stay blocked: no question is offered.
    void aHostFileBesideModelsTheHostCannotGetStaysBlocked() {
        write("places.json", answer({kAuto, kLocal, host("ready", models(3, 2, 0, 0, 0, kOwnFile))}));
        PhotoCraftPanel panel;
        readyPanel(panel);
        panel.setPrompt(QStringLiteral("a fern"));
        SOON_VERIFY(panel.places()->shown());
        panel.places()->select(QStringLiteral("gx10"));
        QCOMPARE(panel.blocker(), QStringLiteral("gx10 lacks models it cannot get."));
        QCOMPARE(panel.places()->tone(), QStringLiteral("error"));
        QVERIFY(!panel.generate());
        QVERIFY(panel.places()->question().isEmpty());
    }

    // This computer with no Fugue helper (owner's test, 2026-12-08): Run on says so and blocks Generate there, and Automatic says where it goes instead.
    void thisComputerWithNoHelperSaysSo() {
        write("places.json", answer({R"({"name": "", "kind": "auto", "state": "unknown", "billed": false, "reason": "This computer has no Fugue helper installed, so Automatic runs AI work on a host or service that can."})",
                                     R"({"name": "local", "kind": "local", "state": "no_helper", "billed": false, "reason": "This computer has no Fugue helper installed."})",
                                     host("ready", models(3, 0, 0))}));
        PhotoCraftPanel panel;
        readyPanel(panel);
        panel.setPrompt(QStringLiteral("a fern"));
        SOON_VERIFY(panel.places()->shown());
        QVERIFY(panel.places()->line().startsWith(QStringLiteral("This computer has no Fugue helper installed, so Automatic runs AI work on a host")));
        panel.places()->select(QStringLiteral("local"));
        QCOMPARE(panel.places()->line(), QStringLiteral("This computer has no Fugue helper installed."));
        QCOMPARE(panel.places()->tone(), QStringLiteral("error"));
        QCOMPARE(panel.blocker(), QStringLiteral("This computer has no Fugue helper installed."));
        QVERIFY(!panel.generate());
        QVERIFY(runs().isEmpty());
    }

    // Models a host cannot get itself block Generate, in words; so does a host that does not answer, and a RunPod pod that is not up, which bills.
    void aPlaceThatCannotRunItBlocksGenerateInWords() {
        write("places.json", answer({kAuto, kLocal, host("ready", models(3, 2, 1)),
                                     R"({"name": "RunPod", "kind": "runpod", "state": "not_running", "billed": true, "reason": "RunPod has no pod up."})"}));
        PhotoCraftPanel panel;
        readyPanel(panel);
        panel.setPrompt(QStringLiteral("a fern"));
        SOON_VERIFY(panel.places()->shown());
        panel.places()->select(QStringLiteral("gx10"));
        QCOMPARE(panel.blocker(), QStringLiteral("gx10 lacks models it cannot get."));
        QCOMPARE(panel.places()->tone(), QStringLiteral("error"));
        QVERIFY(!panel.generate());
        panel.places()->select(QStringLiteral("RunPod"));
        QCOMPARE(panel.blocker(), QStringLiteral("RunPod has no pod up."));
        QVERIFY(panel.places()->line().contains(QStringLiteral("RunPod bills while its pod is up.")));
        QVERIFY(panel.places()->line().contains(QStringLiteral("fugue runpod start")));
        write("places.json", answer({kAuto, kLocal, host("not_answering", {}, "gx10 did not answer: Connection refused")}));
        panel.places()->select(QStringLiteral("gx10"));
        panel.places()->refresh();
        SOON_COMPARE(panel.blocker(), QStringLiteral("gx10 is not answering."));
        QCOMPARE(panel.places()->line(), QStringLiteral("gx10 is not answering. gx10 did not answer: Connection refused"));
        QVERIFY(!panel.generate());
        QVERIFY(runs().isEmpty()); // nothing was started
        // Back to this computer: the run goes as it always did, no flag.
        panel.places()->select(QStringLiteral("auto"));
        QVERIFY(panel.generate());
        SOON_VERIFY(!runs().isEmpty());
        QVERIFY(!runs().first().contains(QStringLiteral("--on")));
    }

    // A place that bills asks first: past the budget or off this computer. No is the end of it, nothing started; yes starts the run with the flags for
    // that run alone, and the next run asks again.
    void aPaidPlaceAsksBeforeTheRunAndTheYesIsForThatRunAlone() {
        const QString over = cloud("ready", R"({"kind": "about", "amount": "$0.02"})", figure("over", 0.04, 0.05, 0.02), false);
        write("places.json", answer({kAuto, kLocal, over}));
        PhotoCraftPanel panel;
        readyPanel(panel);
        panel.setPrompt(QStringLiteral("a fern"));
        SOON_VERIFY(panel.places()->shown());
        panel.places()->select(QStringLiteral("Cloud"));
        QVERIFY(panel.places()->line().contains(QStringLiteral("This run costs about $0.02.")));
        QVERIFY(panel.places()->line().contains(QStringLiteral("Sends your picture and words to Cloud.")));
        QVERIFY(!panel.places()->line().contains(QStringLiteral("has used"))); // an over budget is the question's, not a line
        QVERIFY(!panel.generate());
        QVERIFY(runs().isEmpty());
        QCOMPARE(panel.places()->question().value("title").toString(), QStringLiteral("This run would go past a monthly budget"));
        // One question for all the yes the run needs: the budget, and the sending, so a yes to one is never a silent yes to the other.
        const QStringList asked = panel.places()->question().value("lines").toStringList();
        QCOMPARE(asked.size(), 2);
        QVERIFY(asked.first().contains(QStringLiteral("Cloud: this run costs $0.020, and $0.040 of the month's $0.050 is spent or held.")));
        QCOMPARE(asked.at(1), QStringLiteral("Generative fill would send your picture and words to Cloud, which is not on this computer."));
        QCOMPARE(panel.places()->question().value("yes").toString(), QStringLiteral("Send and run"));
        QVERIFY(panel.places()->question().value("advice").toString().contains(QStringLiteral("This yes is for this run only")));
        panel.places()->answer(false);
        QVERIFY(panel.places()->question().isEmpty());
        QTest::qWait(50);
        QVERIFY(runs().isEmpty());
        QVERIFY(!panel.generate());
        panel.places()->answer(true); // the yes starts the run, with the flags
        SOON_VERIFY(!runs().isEmpty());
        QVERIFY2(runs().first().contains(QStringLiteral("--provider Cloud --allow-remote Cloud --over-budget Cloud --json")), qPrintable(runs().first()));
        SOON_COMPARE(panel.resultKind(), QStringLiteral("done"));
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        write("fill.script", "{\"event\": \"done\", \"layer\": \"Fill\", \"document\": null, \"seconds\": {\"out\": 0.1, \"fugue\": 0.2, \"back\": 0.1}}\n");
        QVERIFY(!panel.generate()); // asked again: the yes was for that run
        QCOMPARE(runs().size(), 1);
    }

    // A yes whose run could not start (the companion gone the moment it was given) is not kept: the next Generate asks again and sends no yes.
    void aYesWhoseRunCouldNotStartIsNotKeptForTheNext() {
        write("places.json", answer({kAuto, kLocal, cloud("ready", R"({"kind": "about", "amount": "$0.02"})", figure("over", 0.04, 0.05, 0.02), false)}));
        PhotoCraftPanel panel;
        readyPanel(panel);
        panel.setPrompt(QStringLiteral("a fern"));
        SOON_VERIFY(panel.places()->shown());
        panel.places()->select(QStringLiteral("Cloud"));
        QVERIFY(!panel.generate());
        QVERIFY(!panel.places()->question().isEmpty());
        const QByteArray companion = qgetenv("FUGUE_PHOTOCRAFT");
        qputenv("FUGUE_PHOTOCRAFT", scenePath(*m_dir, QStringLiteral("no-companion")).toUtf8());
        panel.places()->answer(true); // the run cannot start: no companion
        QTest::qWait(50);
        QVERIFY(runs().isEmpty());
        qputenv("FUGUE_PHOTOCRAFT", companion);
        panel.refresh();
        SOON_COMPARE(panel.phaseName(), QStringLiteral("ready"));
        QVERIFY(!panel.generate()); // asked again
        QVERIFY(!panel.places()->question().isEmpty());
        QVERIFY(runs().isEmpty());
        QVERIFY(!panel.places()->arguments().contains(QStringLiteral("--allow-remote")));
    }

    // The Model chooser's file is the one the run sends (`--set model=`), so it is the one the places are asked about: the host line and Download and
    // run describe the model that will really run (#899). While the place is asked again for it, a run there waits.
    void thePlacesAreAskedForTheModelTheRunWillUse() {
        write("actions.json", R"([{"name": "fill", "fugue_action": "generative-fill", "selection": "required", "prompt": "required", "seed": true, "result": "layer",
                                   "inputs": [{"name": "model", "choices": [], "default": "", "model": true, "advanced": true}]}])");
        write("places.json", answer({kAuto, kLocal, host("ready", models(3, 0, 0))}));
        PhotoCraftPanel panel;
        panel.setModelChoices([](const QString &) {
            return QVariantList{QVariantMap{{"value", ""}, {"title", "flux-2-klein-4b-fp8"}, {"here", true}, {"own", true}},
                                QVariantMap{{"value", "flux-2-klein-4b-Q8_0.gguf"}, {"title", "FLUX.2 Klein 4B (Q8_0)"}, {"here", false}, {"own", false}}};
        });
        readyPanel(panel);
        panel.setPrompt(QStringLiteral("a fern"));
        SOON_VERIFY(panel.places()->shown());
        QCOMPARE(lines("places-calls").last(), QStringLiteral("canvas places generative-fill --json")); // the action's own model: nothing set
        panel.places()->select(QStringLiteral("gx10"));
        QCOMPARE(panel.places()->line(), QStringLiteral("gx10 has the models for Generative fill."));
        write("places.delay", "0.3");
        write("places.json", answer({kAuto, kLocal, host("ready", models(3, 1, 1))}));
        panel.setInput(QStringLiteral("model"), QStringLiteral("flux-2-klein-4b-Q8_0.gguf"));
        QCOMPARE(panel.blocker(), QStringLiteral("Fugue is checking where this can run."));
        QVERIFY(!panel.generate());
        SOON_COMPARE(panel.primaryText(), QStringLiteral("Download and run"));
        QCOMPARE(lines("places-calls").last(), QStringLiteral("canvas places generative-fill --set model=flux-2-klein-4b-Q8_0.gguf --json"));
        QVERIFY(panel.places()->line().startsWith(QStringLiteral("gx10 does not have 1 of the models for Generative fill")));
        QVERIFY(panel.generate());
        SOON_VERIFY(!runs().isEmpty());
        QVERIFY2(runs().first().contains(QStringLiteral("--input model=flux-2-klein-4b-Q8_0.gguf --on gx10 --fetch-missing --json")), qPrintable(runs().first()));
    }

    // A service that is allowed already and within its budget needs no question: the line says what the month holds.
    void aPaidPlaceWithinItsBudgetAsksNothingAndSaysTheMonth() {
        write("places.json", answer({kAuto, kLocal, cloud("ready", R"({"kind": "exact", "amount": "$0.02"})", figure("ok", 0.01, 0.05, 0.02), true)}));
        PhotoCraftPanel panel;
        readyPanel(panel);
        panel.setPrompt(QStringLiteral("a fern"));
        SOON_VERIFY(panel.places()->shown());
        panel.places()->select(QStringLiteral("Cloud"));
        QVERIFY(panel.places()->line().contains(QStringLiteral("This run costs $0.02.")));
        QVERIFY(panel.places()->line().contains(QStringLiteral("Cloud has used $0.010 of its $0.050 for the month; this run takes it to 60%.")));
        QVERIFY(panel.generate());
        SOON_VERIFY(!runs().isEmpty());
        QVERIFY2(runs().first().contains(QStringLiteral("--provider Cloud --json")), qPrintable(runs().first()));
        QVERIFY(!runs().first().contains(QStringLiteral("--allow-remote")) && !runs().first().contains(QStringLiteral("--over-budget")));
    }

    // Fugue that cannot say where the action runs (an older one, a file that does not read) leaves the panel as it was: Automatic, no Run on.
    void fugueThatCannotSayLeavesThePanelAsItWas() {
        PhotoCraftPanel panel; // no places.json: the stand-in refuses
        readyPanel(panel);
        SOON_VERIFY(!panel.places()->problem().isEmpty());
        QCOMPARE(panel.places()->problem(), QStringLiteral("There is no action nowhere."));
        QVERIFY(!panel.places()->shown() && panel.places()->line().isEmpty());
        panel.setPrompt(QStringLiteral("a fern"));
        QVERIFY(panel.generate());
        SOON_VERIFY(!runs().isEmpty());
        QVERIFY(!runs().first().contains(QStringLiteral("--on")));
    }
};

QTEST_MAIN(TestPhotoCraftPlaces)
#include "test_photocraft_places.moc"
