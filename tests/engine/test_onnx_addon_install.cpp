// Installing the ONNX CUDA add-on on a host (engine/pairing.h, engine/onnx_addon.h) on a scratch host: the detection reads the driver and
// the add-on in place, the plan adds a download step only for a host that wants it, the script verifies the signed sha256, unpacks into a
// folder of its own and replaces onnx-cuda atomically, and a failure is a note, never the end of the helper install. No ssh, no real
// GitHub (a file:// release folder), no GPU (a fake nvidia-smi).

#include <QCryptographicHash>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>

#include "engine/helper_update.h"
#include "engine/pairing.h"
#include "engine/providers_file.h"
#include "pairing_fakes.h"

using namespace fugue;
using fugue_test::ScratchShell;
using fugue_test::helperAssetName;
using fugue_test::readAll;
using fugue_test::writeExecutable;

class TestOnnxAddonInstall : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    QString m_home, m_bin, m_release, m_helperSha, m_addonSha;

    static QString archOfThisMachine() {
        QProcess uname;
        uname.start(QStringLiteral("uname"), {QStringLiteral("-m")});
        uname.waitForFinished();
        return QString::fromUtf8(uname.readAllStandardOutput()).trimmed();
    }
    QString addonAsset() const { return onnxAddonAsset(archOfThisMachine()); }
    QString lib() const { return m_home + QStringLiteral("/.local/lib/fugue"); }

    static QString shaOf(const QString &path) { return QString::fromLatin1(QCryptographicHash::hash(readAll(path), QCryptographicHash::Sha256).toHex()); }

    // The release's helper tarball of `backend` in m_release; its sha256.
    QString makeHelper(const QString &backend = QStringLiteral("cuda")) {
        const QString name = QStringLiteral("fugue-helper-%1-%2-linux").arg(backend, archOfThisMachine());
        const QString stage = m_dir.path() + QStringLiteral("/stage-helper");
        QDir(stage).removeRecursively();
        writeExecutable(stage + QLatin1Char('/') + name + QStringLiteral("/fugue-helper-") + backend, "#!/bin/sh\necho helper\n");
        writeExecutable(stage + QLatin1Char('/') + name + QStringLiteral("/lib/libfake.so"), "lib");
        const QString out = m_release + QLatin1Char('/') + name + QStringLiteral(".tar.zst");
        QDir().mkpath(m_release);
        QFile::remove(out);
        if (QProcess::execute(QStringLiteral("tar"), {QStringLiteral("--zstd"), QStringLiteral("-cf"), out, QStringLiteral("-C"), stage, name}) != 0)
            return {};
        return shaOf(out);
    }

    // An add-on tarball as bin/package-onnx-cuda lays it out; `marker` makes a build differ from another. `valid` false leaves out the CUDA provider.
    QString makeAddon(const QString &marker, bool valid = true) {
        const QString name = QStringLiteral("fugue-helper-onnx-cuda-%1-linux").arg(archOfThisMachine());
        const QString stage = m_dir.path() + QStringLiteral("/stage-addon");
        QDir(stage).removeRecursively();
        const QString root = stage + QLatin1Char('/') + name;
        writeExecutable(root + QStringLiteral("/lib/libonnxruntime.so.1"), "ort " + marker.toUtf8());
        if (valid)
            writeExecutable(root + QStringLiteral("/lib/libonnxruntime_providers_cuda.so"), "cuda " + marker.toUtf8());
        writeExecutable(root + QStringLiteral("/manifest.json"),
                        "{\n  \"addon\": \"onnx-cuda\",\n  \"addon_version\": 1,\n  \"arch\": \"x\",\n  \"cuda_major\": 13,\n  \"onnxruntime\": \"1.32.0\",\n  \"marker\": \"" +
                            marker.toUtf8() + "\"\n}\n");
        const QString out = m_release + QLatin1Char('/') + addonAsset();
        QFile::remove(out);
        if (QProcess::execute(QStringLiteral("tar"), {QStringLiteral("--zstd"), QStringLiteral("-cf"), out, QStringLiteral("-C"), stage, name}) != 0)
            return {};
        return shaOf(out);
    }

    void setDriver(const QString &version) { QVERIFY(QFile::remove(m_home + QStringLiteral("/driver")) || true); writeText(m_home + QStringLiteral("/driver"), version + QLatin1Char('\n')); }
    static void writeText(const QString &path, const QString &text) {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(text.toUtf8());
    }

    PairOptions options(const QString &addonSha) const {
        PairOptions options;
        options.host = QStringLiteral("scratch");
        options.ssh = true;
        options.releaseBase = QStringLiteral("file://") + m_release;
        options.models = {m_home + QStringLiteral("/models")};
        options.assetSha256.insert(helperAssetName() + QStringLiteral(".tar.zst"), m_helperSha);
        if (!addonSha.isEmpty())
            options.assetSha256.insert(addonAsset(), addonSha);
        return options;
    }

    bool hasAddonStep(const PairPlan &plan) const {
        return std::any_of(plan.steps.cbegin(), plan.steps.cend(), [](const PairStep &step) { return step.optional; });
    }

    PairPlan planFor(ScratchShell &shell, const PairOptions &options) {
        const Result<RemoteState> state = detectRemote(shell, {}, {}, {});
        if (!state.ok())
            return {};
        return planPairing(options, state.value());
    }

    QString providers() const { return m_dir.path() + QStringLiteral("/providers.json"); }

    // A fake curl for the parallel download: a HEAD answers the size of the file:// target, the one-byte range probe answers 206 (200 in mode
    // "noranges"), every other call logs itself and goes to the real curl, except by mode: "stagger" holds back parts 2 and 3 for 0.5 s,
    // "hang" never finishes (it logs its pid), "failpart" fails part 2 after a moment while the others hang.
    void installFakeCurl(const QString &mode) {
        const QString real = QStandardPaths::findExecutable(QStringLiteral("curl"));
        QVERIFY(!real.isEmpty());
        writeText(m_home + QStringLiteral("/dlmode"), mode);
        QFile::remove(m_home + QStringLiteral("/curl.log"));
        QFile::remove(m_home + QStringLiteral("/curlpids"));
        writeExecutable(m_bin + QStringLiteral("/curl"),
                        ("#!/bin/sh\nmode=$(cat \"$HOME/dlmode\")\necho \"$*\" >> \"$HOME/curl.log\"\nfor last; do :; done\n"
                         "case \"$*\" in\n"
                         "*' -I'*) f=${last#file://}; echo \"Content-Length: $(wc -c < \"$f\")\"; exit 0 ;;\n"
                         "*'-w '*) f=${last#file://}; if [ \"$mode\" = noranges ]; then echo \"fugue-code=200\"; else echo \"Content-Range: bytes 0-0/$(wc -c < \"$f\")\"; echo; echo \"fugue-code=206\"; fi; exit 0 ;;\n"
                         "esac\n"
                         "case \"$mode:$*\" in\n"
                         "hang:*) echo $$ >> \"$HOME/curlpids\"; exec sleep 30 ;;\n"
                         "failpart:*' -r '*part2*) sleep 0.1; echo 'curl: (22) fake boom' >&2; exit 22 ;;\n"
                         "failpart:*) echo $$ >> \"$HOME/curlpids\"; exec sleep 30 ;;\n"
                         "stagger:*' -r '*part2*|stagger:*' -r '*part3*) sleep 0.5 ;;\n"
                         "esac\nexec " + real + " \"$@\"\n").toUtf8());
    }
    QString addonCommand(const PairPlan &plan) const {
        for (const PairStep &step : plan.steps)
            if (step.optional)
                return step.command;
        return {};
    }
    QStringList curlLog() const { return QString::fromUtf8(readAll(m_home + QStringLiteral("/curl.log"))).split(QLatin1Char('\n'), Qt::SkipEmptyParts); }
    static bool alive(qint64 pid) { return QFileInfo::exists(QStringLiteral("/proc/%1").arg(pid)); }
    QList<qint64> curlPids() const {
        QList<qint64> pids;
        for (const QString &each : QString::fromUtf8(readAll(m_home + QStringLiteral("/curlpids"))).split(QLatin1Char('\n'), Qt::SkipEmptyParts))
            pids << each.toLongLong();
        return pids;
    }
    bool noTempLeft() const { return QDir(lib()).entryList({QStringLiteral("onnx-cuda.tmp.*")}, QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty(); }
    bool allGone(const QList<qint64> &pids) const {
        for (int tries = 0; tries < 250; ++tries) {
            if (std::none_of(pids.cbegin(), pids.cend(), alive))
                return true;
            QTest::qWait(20);
        }
        return false;
    }

private slots:
    void initTestCase() {
        QVERIFY(m_dir.isValid());
        m_home = m_dir.path() + QStringLiteral("/host");
        m_bin = m_dir.path() + QStringLiteral("/fakebin");
        m_release = m_dir.path() + QStringLiteral("/release");
        QDir().mkpath(m_home + QStringLiteral("/models"));
        fugue_test::writeFakeHostTools(m_bin);
        // The card's driver is whatever $HOME/driver says (the shared fake answers one GPU name to every query).
        writeExecutable(m_bin + QStringLiteral("/nvidia-smi"),
                        "#!/bin/sh\ncase \"$*\" in\n*driver_version*) cat \"$HOME/driver\" ;;\n*query-gpu*) echo 'Fake GPU 1' ;;\n*) echo '| NVIDIA-SMI 1 Driver 2 CUDA Version: 12.9 |' ;;\nesac\n");
        m_helperSha = makeHelper();
        QVERIFY(!m_helperSha.isEmpty());
        setDriver(QStringLiteral("590.48.01"));
        // fugue_dl prints a progress line and sleeps a second while curl runs, so every download would cost at least a second: poll fast.
        qputenv("FUGUE_DL_POLL", "0.05");
    }
    void cleanupTestCase() { qunsetenv("FUGUE_DL_POLL"); }

    void detectionReadsTheDriverAndTheAddonInPlace() {
        ScratchShell shell(m_home, m_bin);
        const Result<RemoteState> before = detectRemote(shell, {}, {}, {});
        QVERIFY(before.ok());
        QCOMPARE(before.value().driver, QStringLiteral("590.48.01"));
        QVERIFY(!before.value().addonInstalled);
        QVERIFY(detectionScript(QStringLiteral("/workspace/fugue/lib")).contains(QStringLiteral("'/workspace/fugue/lib'/onnx-cuda")));
    }

    void aSuitableHostGetsTheAddonAfterTheHelperAndTheInstallIsVerifiedAndStamped() {
        m_addonSha = makeAddon(QStringLiteral("one"));
        QVERIFY(!m_addonSha.isEmpty());
        ScratchShell shell(m_home, m_bin);
        const PairPlan plan = planFor(shell, options(m_addonSha));
        QVERIFY2(plan.ok(), qPrintable(plan.problems.value(0).message));
        QVERIFY(hasAddonStep(plan));
        QCOMPARE(plan.onnxAddon.state, OnnxAddonState::NotInstalled);
        int helperAt = -1, addonAt = -1, switchAt = -1;
        for (int i = 0; i < plan.steps.size(); ++i) {
            if (plan.steps.at(i).title.startsWith(QLatin1String("Download fugue-helper-cuda"))) helperAt = i;
            if (plan.steps.at(i).optional) addonAt = i;
            if (plan.steps.at(i).title.startsWith(QLatin1String("Switch"))) switchAt = i;
        }
        QVERIFY(helperAt >= 0 && switchAt > helperAt);
        QCOMPARE(addonAt, int(plan.steps.size()) - 1); // the last step: after the helper is live and checked
        QVERIFY(plan.steps.at(addonAt).title.contains(QStringLiteral("0.7 GB")));
        const PairOutcome outcome = runPairing(plan, shell, providers());
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        QVERIFY(outcome.notes.isEmpty());
        QCOMPARE(outcome.onnxAddon.state, OnnxAddonState::Installed);
        QVERIFY(QFileInfo::exists(lib() + QStringLiteral("/onnx-cuda/lib/libonnxruntime_providers_cuda.so")));
        QCOMPARE(QString::fromUtf8(readAll(lib() + QStringLiteral("/onnx-cuda/.tarball-sha256"))).trimmed(), m_addonSha);
        QVERIFY(QDir(lib()).entryList({QStringLiteral("onnx-cuda.tmp.*")}, QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty());
    }

    void aHostWithThisBuildIsReadAndNotDownloadedAgain() {
        ScratchShell shell(m_home, m_bin);
        const Result<RemoteState> state = detectRemote(shell, {}, {}, {});
        QVERIFY(state.ok());
        QVERIFY(state.value().addonInstalled);
        QCOMPARE(state.value().addonSha, m_addonSha);
        QCOMPARE(state.value().addonVersion, QStringLiteral("1, ONNX Runtime 1.32.0"));
        const PairPlan plan = planPairing(options(m_addonSha), state.value());
        QVERIFY(!hasAddonStep(plan));
        QCOMPARE(plan.onnxAddon.state, OnnxAddonState::Installed);
        QCOMPARE(onnxAddonStatusText(plan.onnxAddon), QStringLiteral("ONNX CUDA add-on: installed v1, ONNX Runtime 1.32.0"));
    }

    void aNewerBuildReplacesTheOldOneInOneMove() {
        const QString sha = makeAddon(QStringLiteral("two"));
        ScratchShell shell(m_home, m_bin);
        const PairPlan plan = planFor(shell, options(sha));
        QCOMPARE(plan.onnxAddon.state, OnnxAddonState::Outdated);
        QVERIFY(std::find_if(plan.steps.cbegin(), plan.steps.cend(), [](const PairStep &s) { return s.optional; })->title.startsWith(QLatin1String("Update")));
        const PairOutcome outcome = runPairing(plan, shell, providers());
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        QVERIFY(QString::fromUtf8(readAll(lib() + QStringLiteral("/onnx-cuda/manifest.json"))).contains(QStringLiteral("\"two\"")));
        QCOMPARE(QString::fromUtf8(readAll(lib() + QStringLiteral("/onnx-cuda/.tarball-sha256"))).trimmed(), sha);
        QVERIFY(QDir(lib()).entryList({QStringLiteral("onnx-cuda.tmp.*")}, QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty());
        m_addonSha = sha;
    }

    void aWrongSignedSumKeepsTheInstalledAddonAndIsOnlyANote() {
        makeAddon(QStringLiteral("three")); // the signed line says another sha: the tarball is refused after the download
        ScratchShell shell(m_home, m_bin);
        const PairPlan plan = planFor(shell, options(QString(64, QLatin1Char('c'))));
        QVERIFY(hasAddonStep(plan));
        const PairOutcome outcome = runPairing(plan, shell, providers());
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message)); // the helper install goes on
        QCOMPARE(outcome.notes.size(), 1);
        QVERIFY2(outcome.notes.first().contains(QStringLiteral("was not installed")) && outcome.notes.first().contains(QStringLiteral("sha256")), qPrintable(outcome.notes.first()));
        QCOMPARE(outcome.onnxAddon.state, OnnxAddonState::Outdated);
        QVERIFY(QString::fromUtf8(readAll(lib() + QStringLiteral("/onnx-cuda/manifest.json"))).contains(QStringLiteral("\"two\""))); // the previous one is still there
        QVERIFY(QDir(lib()).entryList({QStringLiteral("onnx-cuda.tmp.*")}, QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty());
    }

    void aTarballThatIsNoAddonIsRefusedBeforeItReplacesAnything() {
        const QString sha = makeAddon(QStringLiteral("broken"), false);
        ScratchShell shell(m_home, m_bin);
        const PairPlan plan = planFor(shell, options(sha));
        const PairOutcome outcome = runPairing(plan, shell, providers());
        QVERIFY(outcome.ok);
        QVERIFY(outcome.notes.value(0).contains(QStringLiteral("is not the ONNX CUDA add-on")));
        QVERIFY(QString::fromUtf8(readAll(lib() + QStringLiteral("/onnx-cuda/manifest.json"))).contains(QStringLiteral("\"two\"")));
    }

    void aDriverThatIsTooOldLeavesTheCudaHelperAndItsAddonAsTheyAre() {
        setDriver(QStringLiteral("570.86.16"));
        const auto restore = qScopeGuard([this] { setDriver(QStringLiteral("590.48.01")); }); // a failure must not leave it for the next test
        ScratchShell shell(m_home, m_bin);
        PairOptions opts = options(makeAddon(QStringLiteral("four")));
        opts.assetSha256.insert(QStringLiteral("fugue-helper-vulkan-x86_64-linux.tar.zst"), QString(64, QLatin1Char('b')));
        const PairPlan plan = planFor(shell, opts);
        // The helper itself is CUDA 13.0 too. The host has the CUDA helper (an earlier test installed it): an update below 580 is refused
        // on x86_64 rather than switching it to Vulkan, and aarch64 has no Vulkan asset at all. The add-on's own driver check: test_onnx_addon.
        QVERIFY(!plan.ok());
        QVERIFY(!hasAddonStep(plan));
        if (archOfThisMachine() == QLatin1String("x86_64"))
            QVERIFY2(plan.problems.value(0).message.contains(QStringLiteral("NVIDIA driver is 570; this Fugue's CUDA helper needs 580 or newer")), qPrintable(plan.problems.value(0).message));
    }

    void aReleaseWithoutTheAddonInstallsNothing() {
        ScratchShell shell(m_home, m_bin);
        QCOMPARE(planFor(shell, options(QString())).onnxAddon.state, OnnxAddonState::Installed); // one is there already: it stays
        QDir(lib() + QStringLiteral("/onnx-cuda")).removeRecursively();
        const PairPlan none = planFor(shell, options(QString()));
        QVERIFY(!hasAddonStep(none));
        QCOMPARE(none.onnxAddon.state, OnnxAddonState::NotInRelease);
    }

    void aSwapThatFailsHalfwayPutsTheOldAddonBack() {
        // Install a good one, then make the second rename fail: the first is undone and the old add-on is whole.
        ScratchShell shell(m_home, m_bin);
        QVERIFY(runPairing(planFor(shell, options(makeAddon(QStringLiteral("old")))), shell, providers()).ok);
        const QString sha = makeAddon(QStringLiteral("new"));
        writeExecutable(m_bin + QStringLiteral("/mv"), "#!/bin/sh\ncase \"$1\" in */new) [ \"$2\" = onnx-cuda ] && { echo 'mv: injected failure' >&2; exit 1; } ;; esac\nexec /usr/bin/mv \"$@\"\n");
        const PairOutcome outcome = runPairing(planFor(shell, options(sha)), shell, providers());
        QFile::remove(m_bin + QStringLiteral("/mv"));
        QVERIFY(outcome.ok);
        QCOMPARE(outcome.notes.size(), 1);
        QVERIFY2(outcome.notes.first().contains(QStringLiteral("the add-on already there stays in use")), qPrintable(outcome.notes.first()));
        QVERIFY(QString::fromUtf8(readAll(lib() + QStringLiteral("/onnx-cuda/manifest.json"))).contains(QStringLiteral("\"old\"")));
        QVERIFY(QFileInfo::exists(lib() + QStringLiteral("/onnx-cuda/lib/libonnxruntime_providers_cuda.so")));
        QVERIFY(QDir(lib()).entryList({QStringLiteral("onnx-cuda.tmp.*")}, QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty());
        m_addonSha = shaOf(QString()); // not used again
    }

    void tooLittleFreeSpaceSkipsTheDownloadWithAPlainNote() {
        QDir(lib() + QStringLiteral("/onnx-cuda")).removeRecursively();
        writeExecutable(m_bin + QStringLiteral("/df"), "#!/bin/sh\necho 'Filesystem 1024-blocks Used Available Capacity Mounted'\necho '/dev/x 100000 99000 1000 99% /'\n");
        ScratchShell shell(m_home, m_bin);
        const PairOutcome outcome = runPairing(planFor(shell, options(makeAddon(QStringLiteral("big")))), shell, providers());
        QFile::remove(m_bin + QStringLiteral("/df"));
        QVERIFY(outcome.ok); // the helper is installed all the same
        QCOMPARE(outcome.notes.size(), 1);
        QVERIFY2(outcome.notes.first().contains(QStringLiteral("not enough free space: needs about 4 GB")) && outcome.notes.first().contains(QStringLiteral("ONNX ops run on the processor")),
                 qPrintable(outcome.notes.first()));
        QVERIFY(!QFileInfo::exists(lib() + QStringLiteral("/onnx-cuda")));
        QVERIFY(QDir(lib()).entryList({QStringLiteral("onnx-cuda.tmp.*")}, QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty());
    }

    void aCallerCanDeferTheStepAndRunItLater() {
        ScratchShell shell(m_home, m_bin);
        PairCallbacks callbacks;
        callbacks.deferOptional = true;
        PairOutcome outcome = runPairing(planFor(shell, options(makeAddon(QStringLiteral("late")))), shell, providers(), callbacks);
        QVERIFY(outcome.ok);
        QCOMPARE(outcome.deferred.size(), 1);
        QVERIFY(!QFileInfo::exists(lib() + QStringLiteral("/onnx-cuda"))); // nothing ran yet: the helper alone is installed
        runOptionalSteps(outcome.deferred, shell, outcome, {});
        QVERIFY(outcome.notes.isEmpty());
        QCOMPARE(outcome.onnxAddon.state, OnnxAddonState::Installed);
        QVERIFY(QString::fromUtf8(readAll(lib() + QStringLiteral("/onnx-cuda/manifest.json"))).contains(QStringLiteral("\"late\"")));
    }

    void aHelperOfAnotherCudaIsNotGivenTheAddon() {
        // The add-on uses the helper's cudart and cuBLAS: a helper lib/ with libcublas.so.12 (an x86_64 tarball before CUDA 13) gets no download.
        QDir(lib() + QStringLiteral("/onnx-cuda")).removeRecursively();
        ScratchShell shell(m_home, m_bin);
        PairCallbacks callbacks;
        callbacks.deferOptional = true;
        PairOutcome outcome = runPairing(planFor(shell, options(makeAddon(QStringLiteral("cuda12")))), shell, providers(), callbacks);
        QVERIFY(outcome.ok);
        QCOMPARE(outcome.deferred.size(), 1);
        writeExecutable(lib() + QStringLiteral("/lib/libcublas.so.12"), "old");
        const auto restore = qScopeGuard([this] { QFile::remove(lib() + QStringLiteral("/lib/libcublas.so.12")); });
        runOptionalSteps(outcome.deferred, shell, outcome, {});
        QCOMPARE(outcome.notes.size(), 1);
        QVERIFY2(outcome.notes.first().contains(QStringLiteral("older than the ONNX CUDA add-on")) && outcome.notes.first().contains(QStringLiteral("libcublas.so.13")),
                 qPrintable(outcome.notes.first()));
        QVERIFY(!QFileInfo::exists(lib() + QStringLiteral("/onnx-cuda")));
        QVERIFY(QDir(lib()).entryList({QStringLiteral("onnx-cuda.tmp.*")}, QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty());
    }

    void theDownloadSaysWhereItIsAsItGoesAndTheCheckStays() {
        // A curl whose download takes its time (the real one finishes a local file at once), so the script's loop (every FUGUE_DL_POLL s) has time to print.
        const QString real = QStandardPaths::findExecutable(QStringLiteral("curl"));
        QVERIFY(!real.isEmpty());
        writeExecutable(m_bin + QStringLiteral("/curl"), ("#!/bin/sh\ncase \"$*\" in *.part*" + addonAsset() + ") sleep 0.3 ;; esac\nexec " + real + " \"$@\"\n").toUtf8());
        const QString sha = makeAddon(QStringLiteral("slow"));
        ScratchShell shell(m_home, m_bin);
        PairCallbacks callbacks;
        QStringList texts, lines;
        callbacks.progress = [&](const QString &text) { texts << text; };
        callbacks.line = [&](const QString &line) { lines << line; };
        PairOutcome outcome = runPairing(planFor(shell, options(sha)), shell, providers(), callbacks);
        QFile::remove(m_bin + QStringLiteral("/curl"));
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        QVERIFY(outcome.notes.isEmpty());
        QVERIFY(!texts.isEmpty());
        QVERIFY2(std::any_of(texts.cbegin(), texts.cend(), [](const QString &t) { return t.startsWith(QStringLiteral("Download ONNX CUDA add-on  ")) && t.contains(QStringLiteral(" / ")); }),
                 qPrintable(texts.join(QLatin1Char('|'))));
        QVERIFY(std::none_of(lines.cbegin(), lines.cend(), [](const QString &l) { return l.contains(QStringLiteral("fugue-progress")); })); // a progress line is never shown as a line
        QCOMPARE(QString::fromUtf8(readAll(lib() + QStringLiteral("/onnx-cuda/.tarball-sha256"))).trimmed(), sha); // the signed sha256 was still checked and stamped
    }

    void aCallerThatTakesOnlyProgressStillSeesTheHelperDownload() {
        // RunPod sets `progress` and no `line`: the helper's release stage must still report.
        const QString real = QStandardPaths::findExecutable(QStringLiteral("curl"));
        QVERIFY(!real.isEmpty());
        writeExecutable(m_bin + QStringLiteral("/curl"), ("#!/bin/sh\ncase \"$*\" in *.part*" + helperAssetName() + ".tar.zst) sleep 0.3 ;; esac\nexec " + real + " \"$@\"\n").toUtf8());
        ScratchShell shell(m_home, m_bin);
        PairCallbacks callbacks;
        QStringList texts;
        callbacks.progress = [&](const QString &text) { texts << text; };
        const PairOutcome outcome = runPairing(planFor(shell, options(makeAddon(QStringLiteral("quiet")))), shell, providers(), callbacks);
        QFile::remove(m_bin + QStringLiteral("/curl"));
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        QVERIFY2(std::any_of(texts.cbegin(), texts.cend(), [](const QString &t) { return t.startsWith(QStringLiteral("Download Fugue helper  ")); }), qPrintable(texts.join(QLatin1Char('|'))));
    }

    void aBigFileComesInFourRangedPartsEachFromTheOriginalUrlAndTheSignedSumStillPasses() {
        qputenv("FUGUE_DL_MIN_PARALLEL", "1");
        installFakeCurl(QStringLiteral("ok"));
        const QString sha = makeAddon(QStringLiteral("ranged"));
        ScratchShell shell(m_home, m_bin);
        const PairOutcome outcome = runPairing(planFor(shell, options(sha)), shell, providers());
        QFile::remove(m_bin + QStringLiteral("/curl"));
        qunsetenv("FUGUE_DL_MIN_PARALLEL");
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        QVERIFY(outcome.notes.isEmpty());
        QCOMPARE(QString::fromUtf8(readAll(lib() + QStringLiteral("/onnx-cuda/.tarball-sha256"))).trimmed(), sha);
        QStringList ranged;
        for (const QString &line : curlLog())
            if (line.contains(QStringLiteral(" -r ")) && line.contains(QStringLiteral("dl.part")))
                ranged << line;
        QCOMPARE(ranged.size(), 4);
        for (const QString &line : ranged) { // each part follows the redirect itself (a late retry gets a fresh signature)
            QVERIFY2(line.contains(QStringLiteral("fsSL")), qPrintable(line));
            QVERIFY2(line.endsWith(addonAsset()), qPrintable(line));
            QVERIFY2(line.contains(QStringLiteral("--max-filesize")), qPrintable(line));
        }
        QVERIFY(noTempLeft());
    }

    void aServerWithoutRangesGetsOneStream() {
        qputenv("FUGUE_DL_MIN_PARALLEL", "1");
        installFakeCurl(QStringLiteral("noranges"));
        const QString sha = makeAddon(QStringLiteral("plain"));
        ScratchShell shell(m_home, m_bin);
        const PairOutcome outcome = runPairing(planFor(shell, options(sha)), shell, providers());
        QFile::remove(m_bin + QStringLiteral("/curl"));
        qunsetenv("FUGUE_DL_MIN_PARALLEL");
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        QCOMPARE(QString::fromUtf8(readAll(lib() + QStringLiteral("/onnx-cuda/.tarball-sha256"))).trimmed(), sha);
        const QStringList log = curlLog();
        QVERIFY(std::none_of(log.cbegin(), log.cend(), [](const QString &l) { return l.contains(QStringLiteral(" -r ")) && l.contains(QStringLiteral("dl.part")); }));
        QVERIFY(std::any_of(log.cbegin(), log.cend(), [](const QString &l) { return l.contains(QStringLiteral("-o ")) && l.contains(QStringLiteral("dl.part0")); }));
    }

    void aSmallFileIsNotSplit() {
        installFakeCurl(QStringLiteral("ok")); // the default threshold is 32 MB: the fake add-on is a few hundred bytes
        const QString sha = makeAddon(QStringLiteral("small"));
        ScratchShell shell(m_home, m_bin);
        const PairOutcome outcome = runPairing(planFor(shell, options(sha)), shell, providers());
        QFile::remove(m_bin + QStringLiteral("/curl"));
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        const QStringList log = curlLog();
        QVERIFY(std::none_of(log.cbegin(), log.cend(), [](const QString &l) { return l.contains(QStringLiteral(" -r ")) && l.contains(QStringLiteral("dl.part")); }));
    }

    void theProgressLinesSumTheParts() {
        qputenv("FUGUE_DL_MIN_PARALLEL", "1");
        installFakeCurl(QStringLiteral("stagger"));
        const QString sha = makeAddon(QStringLiteral("staggered"));
        ScratchShell shell(m_home, m_bin);
        const QString command = addonCommand(planFor(shell, options(sha)));
        QVERIFY(!command.isEmpty());
        QStringList raw;
        const RemoteResult result = shell.run(command, {}, [&](const QString &line) { if (line.startsWith(QStringLiteral("fugue-progress:"))) raw << line; });
        QFile::remove(m_bin + QStringLiteral("/curl"));
        qunsetenv("FUGUE_DL_MIN_PARALLEL");
        QCOMPARE(result.exitCode, 0);
        const qint64 size = QFileInfo(m_release + QLatin1Char('/') + addonAsset()).size();
        QVERIFY(!raw.isEmpty());
        QVERIFY2(raw.last().startsWith(QStringLiteral("fugue-progress: %1 %1 ").arg(size)), qPrintable(raw.last()));
        const qint64 part = (size + 3) / 4;
        QVERIFY2(std::any_of(raw.cbegin(), raw.cend(), [&](const QString &l) { return l.startsWith(QStringLiteral("fugue-progress: %1 %2 ").arg(size).arg(2 * part)); }), qPrintable(raw.join(QLatin1Char('|')))); // parts 0 and 1 done, 2 and 3 held back
    }

    void aFailingPartFailsTheStepStopsTheOthersAndLeavesNothing() {
        qputenv("FUGUE_DL_MIN_PARALLEL", "1");
        installFakeCurl(QStringLiteral("failpart"));
        const QString sha = makeAddon(QStringLiteral("broken"));
        ScratchShell shell(m_home, m_bin);
        const PairPlan plan = planFor(shell, options(sha));
        const QString command = addonCommand(plan);
        QVERIFY(!command.isEmpty());
        const RemoteResult result = shell.run(command, {}, {});
        QFile::remove(m_bin + QStringLiteral("/curl"));
        qunsetenv("FUGUE_DL_MIN_PARALLEL");
        QCOMPARE(result.exitCode, 22);
        QVERIFY2(result.err.contains(QStringLiteral("fake boom")), qPrintable(result.err));
        QVERIFY2(result.err.contains(QStringLiteral("curl status 22")), qPrintable(result.err));
        QCOMPARE(curlPids().size(), 3);
        QVERIFY(allGone(curlPids()));
        QVERIFY(noTempLeft());
    }

    void aCancelKillsEveryPartCurlAndRemovesTheParts() {
        qputenv("FUGUE_DL_MIN_PARALLEL", "1");
        installFakeCurl(QStringLiteral("hang"));
        const QString sha = makeAddon(QStringLiteral("cancelled"));
        ScratchShell shell(m_home, m_bin);
        const QString command = addonCommand(planFor(shell, options(sha)));
        QVERIFY(!command.isEmpty());
        QProcess process;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("HOME"), m_home);
        env.insert(QStringLiteral("PATH"), m_bin + QLatin1Char(':') + env.value(QStringLiteral("PATH")));
        env.insert(QStringLiteral("TMPDIR"), m_home);
        process.setProcessEnvironment(env);
        process.setWorkingDirectory(m_home);
        process.start(QStringLiteral("sh"), {QStringLiteral("-c"), command});
        QVERIFY(process.waitForStarted());
        for (int tries = 0; tries < 500 && curlPids().size() < 4; ++tries)
            QTest::qWait(20);
        const QList<qint64> pids = curlPids();
        QCOMPARE(pids.size(), 4);
        process.terminate(); // what a closed ssh does to the script
        QVERIFY(process.waitForFinished(10000));
        QFile::remove(m_bin + QStringLiteral("/curl"));
        qunsetenv("FUGUE_DL_MIN_PARALLEL");
        QVERIFY(allGone(pids));
        QVERIFY(noTempLeft());
    }

    // #1029: the cap is the whole download's, retries included (curl's --max-time bounds one attempt): past it every curl is stopped, so an
    // install never outlives the age its lock is trusted for.
    void aDownloadPastItsCapIsStoppedWithEveryCurl() {
        installFakeCurl(QStringLiteral("hang"));
        PairOptions capped = options(makeAddon(QStringLiteral("slow")));
        capped.addonMaxSeconds = 1;
        ScratchShell shell(m_home, m_bin);
        const QString command = addonCommand(planFor(shell, capped));
        QVERIFY(!command.isEmpty());
        QElapsedTimer took;
        took.start();
        const RemoteResult result = shell.run(command, {}, {});
        QFile::remove(m_bin + QStringLiteral("/curl"));
        QCOMPARE(result.exitCode, 28);
        QVERIFY2(result.err.contains(QStringLiteral("took longer than 1 s")), qPrintable(result.err));
        QVERIFY(took.elapsed() < 10000);
        QVERIFY(allGone(curlPids()));
        QVERIFY(noTempLeft());
    }

    void theDownloadScriptIsPlainPosixShell() {
        ScratchShell shell(m_home, m_bin);
        const QString command = addonCommand(planFor(shell, options(makeAddon(QStringLiteral("syntax")))));
        QVERIFY(!command.isEmpty());
        QCOMPARE(QProcess::execute(QStringLiteral("sh"), {QStringLiteral("-n"), QStringLiteral("-c"), command}), 0);
        for (const QString &name : {QStringLiteral("dash"), QStringLiteral("busybox")}) {
            const QString exe = QStandardPaths::findExecutable(name);
            if (exe.isEmpty())
                continue;
            const QStringList args = name == QLatin1String("dash") ? QStringList{QStringLiteral("-n"), QStringLiteral("-c"), command} : QStringList{QStringLiteral("sh"), QStringLiteral("-n"), QStringLiteral("-c"), command};
            QCOMPARE(QProcess::execute(exe, args), 0);
        }
        QVERIFY(!command.contains(QStringLiteral("<(")) && !command.contains(QStringLiteral("[[")));
    }

    void uninstallTakesTheAddonToo() {
        // The fake systemctl says every unit is active, which refuses an uninstall: this host has no service.
        writeExecutable(m_bin + QStringLiteral("/systemctl"), "#!/bin/sh\ncase \"$*\" in *is-active*) exit 3 ;; esac\ntrue\n");
        ScratchShell shell(m_home, m_bin);
        const PairPlan install = planFor(shell, options(makeAddon(QStringLiteral("six"))));
        QVERIFY(runPairing(install, shell, providers()).ok);
        QVERIFY(QFileInfo::exists(lib() + QStringLiteral("/onnx-cuda")));
        PairOptions remove = options({});
        remove.remove = true;
        remove.uninstall = true;
        const PairPlan plan = planFor(shell, remove);
        QVERIFY2(plan.ok(), qPrintable(plan.problems.value(0).message));
        QVERIFY(runPairing(plan, shell, providers()).ok);
        QVERIFY(!QFileInfo::exists(lib() + QStringLiteral("/onnx-cuda")));
    }

    void anInstallBelow580AfterTheAppsUninstallPointsTheEntryAtTheVulkanHelper() {
        if (archOfThisMachine() != QLatin1String("x86_64"))
            QSKIP("a release has a Vulkan helper for x86_64 only");
        // The app's uninstall keeps the ssh entry, whose helper is the CUDA program it took away.
        writeExecutable(m_bin + QStringLiteral("/systemctl"), "#!/bin/sh\ncase \"$*\" in *is-active*) exit 3 ;; esac\ntrue\n");
        ScratchShell shell(m_home, m_bin);
        QVERIFY(runPairing(planFor(shell, options({})), shell, providers()).ok);
        const auto entry = [this] {
            const Result<QList<ProviderInstance>> saved = loadProviderInstances(providers());
            for (const ProviderInstance &each : saved.value())
                if (each.name == QLatin1String("scratch"))
                    return each;
            return ProviderInstance();
        };
        QCOMPARE(entry().settings.value(QStringLiteral("helper")).toString(), lib() + QStringLiteral("/fugue-helper-cuda"));
        QVERIFY(uninstallHelper(entry(), ManagedHost{QStringLiteral("scratch"), true, {}}, shell).ok);
        QVERIFY(!QFileInfo::exists(lib() + QStringLiteral("/fugue-helper-cuda")));
        QCOMPARE(entry().settings.value(QStringLiteral("helper")).toString(), lib() + QStringLiteral("/fugue-helper-cuda"));

        // Install below 580 plans Vulkan: the check runs the program it installed, and the entry is saved pointing at it.
        setDriver(QStringLiteral("570.86.16"));
        const auto restore = qScopeGuard([this] { setDriver(QStringLiteral("590.48.01")); });
        PairOptions opts = options({});
        opts.assetSha256.insert(QStringLiteral("fugue-helper-vulkan-x86_64-linux.tar.zst"), makeHelper(QStringLiteral("vulkan")));
        PairCallbacks callbacks;
        callbacks.verify = [](const ProviderInstance &candidate) {
            const QString helper = candidate.settings.value(QStringLiteral("helper")).toString();
            return QFileInfo::exists(helper) ? Errors() : Errors{makeError(QStringLiteral("provider_unreachable"), QStringLiteral("no helper at ") + helper)};
        };
        const PairOutcome outcome = runPairing(planFor(shell, opts), shell, providers(), callbacks);
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        QVERIFY(outcome.notes.isEmpty());
        QCOMPARE(entry().settings.value(QStringLiteral("helper")).toString(), lib() + QStringLiteral("/fugue-helper-vulkan"));
    }
};

QTEST_GUILESS_MAIN(TestOnnxAddonInstall)
#include "test_onnx_addon_install.moc"
