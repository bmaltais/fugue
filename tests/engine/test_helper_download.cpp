// Installing a release's helper on a host (engine/pairing.h) on a scratch host: the download (fugue_dl) says where it is as it goes, fetches
// a big file in ranged parts and a small one in one stream, stops every curl on a failure, a cancel or its time cap, and leaves nothing
// behind; the switch and the uninstall take away the ONNX CUDA add-on folders older releases left. No ssh, no real GitHub (a file:// release
// folder), no GPU (a fake nvidia-smi).

#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QScopeGuard>
#include <QStandardPaths>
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

class TestHelperDownload : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    QString m_home, m_bin, m_release, m_helperSha;

    static QString archOfThisMachine() {
        QProcess uname;
        uname.start(QStringLiteral("uname"), {QStringLiteral("-m")});
        uname.waitForFinished();
        return QString::fromUtf8(uname.readAllStandardOutput()).trimmed();
    }
    static QString asset() { return helperAssetName() + QStringLiteral(".tar.zst"); }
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

    void setDriver(const QString &version) { QVERIFY(QFile::remove(m_home + QStringLiteral("/driver")) || true); writeText(m_home + QStringLiteral("/driver"), version + QLatin1Char('\n')); }
    static void writeText(const QString &path, const QString &text) {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(text.toUtf8());
    }

    PairOptions options() const {
        PairOptions options;
        options.host = QStringLiteral("scratch");
        options.ssh = true;
        options.releaseBase = QStringLiteral("file://") + m_release;
        options.models = {m_home + QStringLiteral("/models")};
        options.assetSha256.insert(asset(), m_helperSha);
        return options;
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
        QFile::remove(m_home + QStringLiteral("/reset.done"));
        writeExecutable(m_bin + QStringLiteral("/curl"),
                        ("#!/bin/sh\nmode=$(cat \"$HOME/dlmode\")\necho \"$*\" >> \"$HOME/curl.log\"\nfor last; do :; done\n"
                         "case \"$*\" in\n"
                         "*' -I'*) f=${last#file://}; echo \"Content-Length: $(wc -c < \"$f\")\"; exit 0 ;;\n"
                         "*'-w '*) f=${last#file://}; if [ \"$mode\" = noranges ]; then echo \"fugue-code=200\"; else echo \"Content-Range: bytes 0-0/$(wc -c < \"$f\")\"; echo; echo \"fugue-code=206\"; fi; exit 0 ;;\n"
                         "esac\n"
                         "case \"$mode:$*\" in\n"
                         "hang:*) echo $$ >> \"$HOME/curlpids\"; exec sleep 30 ;;\n"
                         "failpart:*' -r '*part2*) sleep 0.1; echo 'curl: (22) fake boom' >&2; exit 22 ;;\n"
                         "noconnect:*) echo 'curl: (7) Failed to connect' >&2; exit 7 ;;\n"
                         "reset:*.part*) if [ ! -e \"$HOME/reset.done\" ]; then : > \"$HOME/reset.done\"; echo 'curl: (92) HTTP/2 stream 1 was not closed cleanly' >&2; exit 92; fi ;;\n"
                         "failpart:*) echo $$ >> \"$HOME/curlpids\"; exec sleep 30 ;;\n"
                         "stagger:*' -r '*part2*|stagger:*' -r '*part3*) sleep 0.5 ;;\n"
                         "esac\nexec " + real + " \"$@\"\n").toUtf8());
    }
    // The plan's step that downloads the helper.
    static QString downloadCommand(const PairPlan &plan) {
        for (const PairStep &step : plan.steps)
            if (step.command.contains(QStringLiteral("fugue_dl 'Download Fugue helper'")))
                return step.command;
        return {};
    }
    static bool isRangedPart(const QString &line) { return line.contains(QStringLiteral(" -r ")) && line.contains(QStringLiteral(".tar.zst.part")); }
    QStringList curlLog() const { return QString::fromUtf8(readAll(m_home + QStringLiteral("/curl.log"))).split(QLatin1Char('\n'), Qt::SkipEmptyParts); }
    static bool alive(qint64 pid) { return QFileInfo::exists(QStringLiteral("/proc/%1").arg(pid)); }
    QList<qint64> curlPids() const {
        QList<qint64> pids;
        for (const QString &each : QString::fromUtf8(readAll(m_home + QStringLiteral("/curlpids"))).split(QLatin1Char('\n'), Qt::SkipEmptyParts))
            pids << each.toLongLong();
        return pids;
    }
    // The download's folder (beside the helper, not in $TMPDIR) is gone.
    bool noTempLeft() const { return !QFileInfo::exists(lib() + QStringLiteral("/.download")) && QDir(m_home).entryList({QStringLiteral("fugue-pair.*")}, QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty(); }
    bool allGone(const QList<qint64> &pids) const {
        for (int tries = 0; tries < 250; ++tries) {
            if (std::none_of(pids.cbegin(), pids.cend(), alive))
                return true;
            QTest::qWait(20);
        }
        return false;
    }
    // What an older release's ONNX CUDA add-on left beside the helper: the add-on and an interrupted install's folder.
    void makeLeftoverAddon() const {
        writeExecutable(lib() + QStringLiteral("/onnx-cuda/lib/libonnxruntime_providers_cuda.so"), "old");
        writeExecutable(lib() + QStringLiteral("/onnx-cuda.tmp.AbC123/dl"), "part");
    }
    bool leftoverAddonGone() const {
        return !QFileInfo::exists(lib() + QStringLiteral("/onnx-cuda")) && QDir(lib()).entryList({QStringLiteral("onnx-cuda*")}, QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty();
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
                        "#!/bin/sh\ncase \"$*\" in\n*driver_version*) cat \"$HOME/driver\" ;;\n*query-gpu*) echo 'Fake GPU 1' ;;\n*) echo '| NVIDIA-SMI 1 Driver 2 CUDA Version: 13.0 |' ;;\nesac\n");
        m_helperSha = makeHelper();
        QVERIFY(!m_helperSha.isEmpty());
        setDriver(QStringLiteral("590.48.01"));
        // fugue_dl prints a progress line and sleeps a second while curl runs, so every download would cost at least a second: poll fast.
        qputenv("FUGUE_DL_POLL", "0.05");
    }
    void cleanupTestCase() { qunsetenv("FUGUE_DL_POLL"); }

    void theDownloadSaysWhereItIsAsItGoesAndTheCheckStays() {
        // A curl whose download takes its time (the real one finishes a local file at once), so the script's loop (every FUGUE_DL_POLL s) has time to print.
        const QString real = QStandardPaths::findExecutable(QStringLiteral("curl"));
        QVERIFY(!real.isEmpty());
        writeExecutable(m_bin + QStringLiteral("/curl"), ("#!/bin/sh\ncase \"$*\" in *.part*" + asset() + ") sleep 0.3 ;; esac\nexec " + real + " \"$@\"\n").toUtf8());
        ScratchShell shell(m_home, m_bin);
        PairCallbacks callbacks;
        QStringList texts, lines;
        callbacks.progress = [&](const QString &text) { texts << text; };
        callbacks.line = [&](const QString &line) { lines << line; };
        PairOptions wrongSum = options();
        wrongSum.assetSha256.insert(asset(), QString(64, QLatin1Char('0')));
        const PairOutcome refused = runPairing(planFor(shell, wrongSum), shell, providers(), callbacks);
        const PairOutcome outcome = runPairing(planFor(shell, options()), shell, providers(), callbacks);
        QFile::remove(m_bin + QStringLiteral("/curl"));
        QVERIFY(!refused.ok); // the signed sha256 is still checked
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        QVERIFY2(std::any_of(texts.cbegin(), texts.cend(), [](const QString &t) { return t.startsWith(QStringLiteral("Download Fugue helper  ")) && t.contains(QStringLiteral(" / ")); }),
                 qPrintable(texts.join(QLatin1Char('|'))));
        QVERIFY(std::none_of(lines.cbegin(), lines.cend(), [](const QString &l) { return l.contains(QStringLiteral("fugue-progress")); })); // a progress line is never shown as a line
    }

    void aCallerThatTakesOnlyProgressStillSeesTheHelperDownload() {
        // RunPod sets `progress` and no `line`: the helper's release stage must still report.
        const QString real = QStandardPaths::findExecutable(QStringLiteral("curl"));
        QVERIFY(!real.isEmpty());
        writeExecutable(m_bin + QStringLiteral("/curl"), ("#!/bin/sh\ncase \"$*\" in *.part*" + asset() + ") sleep 0.3 ;; esac\nexec " + real + " \"$@\"\n").toUtf8());
        ScratchShell shell(m_home, m_bin);
        PairCallbacks callbacks;
        QStringList texts;
        callbacks.progress = [&](const QString &text) { texts << text; };
        const PairOutcome outcome = runPairing(planFor(shell, options()), shell, providers(), callbacks);
        QFile::remove(m_bin + QStringLiteral("/curl"));
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        QVERIFY2(std::any_of(texts.cbegin(), texts.cend(), [](const QString &t) { return t.startsWith(QStringLiteral("Download Fugue helper  ")); }), qPrintable(texts.join(QLatin1Char('|'))));
    }

    void aBigFileComesInFourRangedPartsEachFromTheOriginalUrlAndTheSignedSumStillPasses() {
        qputenv("FUGUE_DL_MIN_PARALLEL", "1");
        installFakeCurl(QStringLiteral("ok"));
        ScratchShell shell(m_home, m_bin);
        const PairOutcome outcome = runPairing(planFor(shell, options()), shell, providers());
        QFile::remove(m_bin + QStringLiteral("/curl"));
        qunsetenv("FUGUE_DL_MIN_PARALLEL");
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        QStringList ranged;
        for (const QString &line : curlLog())
            if (isRangedPart(line))
                ranged << line;
        QCOMPARE(ranged.size(), 4);
        for (const QString &line : ranged) { // each part follows the redirect itself (a late retry gets a fresh signature)
            QVERIFY2(line.contains(QStringLiteral("fsSL")), qPrintable(line));
            QVERIFY2(line.endsWith(asset()), qPrintable(line));
            QVERIFY2(line.contains(QStringLiteral("--max-filesize")), qPrintable(line));
        }
        QVERIFY(noTempLeft());
    }

    void aServerWithoutRangesGetsOneStream() {
        qputenv("FUGUE_DL_MIN_PARALLEL", "1");
        installFakeCurl(QStringLiteral("noranges"));
        ScratchShell shell(m_home, m_bin);
        const PairOutcome outcome = runPairing(planFor(shell, options()), shell, providers());
        QFile::remove(m_bin + QStringLiteral("/curl"));
        qunsetenv("FUGUE_DL_MIN_PARALLEL");
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        const QStringList log = curlLog();
        QVERIFY(std::none_of(log.cbegin(), log.cend(), isRangedPart));
        QVERIFY(std::any_of(log.cbegin(), log.cend(), [](const QString &l) { return l.contains(QStringLiteral("-o ")) && l.contains(QStringLiteral(".tar.zst.part0")); }));
    }

    void aSmallFileIsNotSplit() {
        installFakeCurl(QStringLiteral("ok")); // the default threshold is 32 MB: the fake helper is a few hundred bytes
        ScratchShell shell(m_home, m_bin);
        const PairOutcome outcome = runPairing(planFor(shell, options()), shell, providers());
        QFile::remove(m_bin + QStringLiteral("/curl"));
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        const QStringList log = curlLog();
        QVERIFY(std::none_of(log.cbegin(), log.cend(), isRangedPart));
    }

    void theProgressLinesSumTheParts() {
        qputenv("FUGUE_DL_MIN_PARALLEL", "1");
        installFakeCurl(QStringLiteral("stagger"));
        ScratchShell shell(m_home, m_bin);
        const QString command = downloadCommand(planFor(shell, options()));
        QVERIFY(!command.isEmpty());
        QStringList raw;
        const RemoteResult result = shell.run(command, {}, [&](const QString &line) { if (line.startsWith(QStringLiteral("fugue-progress:"))) raw << line; });
        QFile::remove(m_bin + QStringLiteral("/curl"));
        qunsetenv("FUGUE_DL_MIN_PARALLEL");
        QCOMPARE(result.exitCode, 0);
        const qint64 size = QFileInfo(m_release + QLatin1Char('/') + asset()).size();
        QVERIFY(!raw.isEmpty());
        QVERIFY2(raw.last().startsWith(QStringLiteral("fugue-progress: %1 %1 ").arg(size)), qPrintable(raw.last()));
        const qint64 part = (size + 3) / 4;
        QVERIFY2(std::any_of(raw.cbegin(), raw.cend(), [&](const QString &l) { return l.startsWith(QStringLiteral("fugue-progress: %1 %2 ").arg(size).arg(2 * part)); }), qPrintable(raw.join(QLatin1Char('|')))); // parts 0 and 1 done, 2 and 3 held back
    }

    void aFailingPartFailsTheStepStopsTheOthersAndLeavesNothing() {
        qputenv("FUGUE_DL_MIN_PARALLEL", "1");
        installFakeCurl(QStringLiteral("failpart"));
        ScratchShell shell(m_home, m_bin);
        const QString command = downloadCommand(planFor(shell, options()));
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
        ScratchShell shell(m_home, m_bin);
        const QString command = downloadCommand(planFor(shell, options()));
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
        PairOptions capped = options();
        capped.downloadMaxSeconds = 1;
        ScratchShell shell(m_home, m_bin);
        const QString command = downloadCommand(planFor(shell, capped));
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

    // #1059: the CUDA tarball is 1.2 GB and unpacks to 2.2 GB. Both go beside the helper (never a tmpfs /tmp), and a host without room for
    // the two is refused before anything is downloaded, saying where and how much; nothing is left behind.
    void aHostWithoutRoomForTheDownloadAndItsUnpackingIsRefusedFirst() {
        installFakeCurl(QStringLiteral("ok"));
        writeExecutable(m_bin + QStringLiteral("/df"), "#!/bin/sh\necho 'Filesystem 1024-blocks Used Available Capacity Mounted on'\necho \"fake 1000 1000 0 100% $2\"\n");
        const auto restore = qScopeGuard([this] { QFile::remove(m_bin + QStringLiteral("/df")); QFile::remove(m_bin + QStringLiteral("/curl")); });
        ScratchShell shell(m_home, m_bin);
        const QString command = downloadCommand(planFor(shell, options()));
        QVERIFY(!command.isEmpty());
        const RemoteResult result = shell.run(command, {}, {});
        QCOMPARE(result.exitCode, 7);
        QVERIFY2(result.err.contains(QStringLiteral("not enough free space in %1/.download").arg(lib())), qPrintable(result.err));
        QVERIFY2(result.err.contains(QStringLiteral("needs about 257 MB there (the download and what it unpacks to), and 0 MB are free")), qPrintable(result.err));
        const QStringList log = curlLog();
        QVERIFY(std::none_of(log.cbegin(), log.cend(), [](const QString &l) { return l.contains(QStringLiteral(".part")); })); // nothing downloaded
        QVERIFY(noTempLeft());
        QVERIFY(!QFileInfo::exists(lib() + QStringLiteral("/.stage")));
        // What the person sees (the app's helper update, `fugue pair`): one plain sentence, not the step's title, its exit code or the rerun hint.
        const PairOutcome outcome = runPairing(planFor(shell, options()), shell, providers());
        QVERIFY(!outcome.ok);
        QCOMPARE(outcome.errors.first().message,
                 QStringLiteral("The host has too little free space for the helper: it needs about 257 MB in %1/.download and has 0 MB free there, "
                                "so free some space there and try again.").arg(lib()));
        QVERIFY(outcome.errors.first().hint.isEmpty());
    }

    // curl's own exit 7 (no connection) is not a full disk: it keeps the step's message.
    void curlsOwnExitSevenIsNotTakenForAFullDisk() {
        installFakeCurl(QStringLiteral("noconnect"));
        ScratchShell shell(m_home, m_bin);
        const PairOutcome outcome = runPairing(planFor(shell, options()), shell, providers());
        QFile::remove(m_bin + QStringLiteral("/curl"));
        QVERIFY(!outcome.ok);
        QVERIFY2(outcome.errors.first().message.contains(QStringLiteral("(exit 7)")), qPrintable(outcome.errors.first().message));
        QVERIFY(!outcome.errors.first().message.contains(QStringLiteral("free space")));
    }

    // A CDN's reset of the connection (curl 92, seen on NVIDIA's) is tried again inside the cap, and the install goes on.
    void aBrokenConnectionIsTriedAgain() {
        installFakeCurl(QStringLiteral("reset"));
        ScratchShell shell(m_home, m_bin);
        const QString command = downloadCommand(planFor(shell, options()));
        QVERIFY(!command.isEmpty());
        const RemoteResult result = shell.run(command, {}, {});
        QFile::remove(m_bin + QStringLiteral("/curl"));
        QVERIFY2(result.exitCode == 0, qPrintable(result.err));
        QVERIFY2(result.err.contains(QStringLiteral("(curl status 92), trying again")), qPrintable(result.err));
        QVERIFY(noTempLeft());
    }

    void theDownloadScriptIsPlainPosixShell() {
        ScratchShell shell(m_home, m_bin);
        const QString command = downloadCommand(planFor(shell, options()));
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

    // The helper carries ONNX Runtime's CUDA libraries itself: the folders the separate add-on of older releases left (1.4 GB) go at the
    // first install or update, and with an uninstall.
    void anUpdateAndAnUninstallTakeTheOldAddonFoldersAway() {
        // The fake systemctl says every unit is active, which refuses an uninstall: this host has no service.
        writeExecutable(m_bin + QStringLiteral("/systemctl"), "#!/bin/sh\ncase \"$*\" in *is-active*) exit 3 ;; esac\ntrue\n");
        ScratchShell shell(m_home, m_bin);
        makeLeftoverAddon();
        QVERIFY(!leftoverAddonGone());
        const PairOutcome installed = runPairing(planFor(shell, options()), shell, providers());
        QVERIFY2(installed.ok, qPrintable(installed.errors.value(0).message));
        QVERIFY(leftoverAddonGone());
        makeLeftoverAddon();
        PairOptions remove = options();
        remove.remove = true;
        remove.uninstall = true;
        const PairPlan plan = planFor(shell, remove);
        QVERIFY2(plan.ok(), qPrintable(plan.problems.value(0).message));
        QVERIFY(runPairing(plan, shell, providers()).ok);
        QVERIFY(leftoverAddonGone());
    }

    void anInstallBelow580AfterTheAppsUninstallPointsTheEntryAtTheVulkanHelper() {
        if (archOfThisMachine() != QLatin1String("x86_64"))
            QSKIP("a release has a Vulkan helper for x86_64 only");
        // The app's uninstall keeps the ssh entry, whose helper is the CUDA program it took away.
        writeExecutable(m_bin + QStringLiteral("/systemctl"), "#!/bin/sh\ncase \"$*\" in *is-active*) exit 3 ;; esac\ntrue\n");
        ScratchShell shell(m_home, m_bin);
        QVERIFY(runPairing(planFor(shell, options()), shell, providers()).ok);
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
        PairOptions opts = options();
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

QTEST_GUILESS_MAIN(TestHelperDownload)
#include "test_helper_download.moc"
