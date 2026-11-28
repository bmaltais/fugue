// `fugue pair` (epic #735, engine/pairing.h): the plan from a detected host, and the run through a shell that is a scratch HOME on
// this machine. No ssh is ever started.

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>

#include "engine/json.h"
#include "engine/pairing.h"
#include "engine/providers.h"
#include "test_paths.h"

using namespace fugue;

namespace {

RemoteState freshHost() {
    RemoteState state;
    state.home = QStringLiteral("/home/bob");
    state.arch = QStringLiteral("aarch64");
    state.os = QStringLiteral("Linux");
    state.nvidia = true;
    state.gpu = QStringLiteral("NVIDIA GB10");
    state.nvcc = true;
    state.tailnetIp = QStringLiteral("100.64.0.7");
    state.systemdUser = true;
    state.curl = state.zstd = state.tar = true;
    return state;
}

PairOptions releaseOptions() {
    PairOptions options;
    options.host = QStringLiteral("gx10");
    options.releaseBase = QStringLiteral("https://example.test/releases/v1");
    options.models = {QStringLiteral("/data/models")};
    return options;
}

bool hasCode(const Errors &errors, const QString &code, const QString &part = {}) {
    for (const Error &error : errors)
        if (error.code == code && (part.isEmpty() || error.message.contains(part) || error.hint.contains(part)))
            return true;
    return false;
}

QStringList commands(const PairPlan &plan) {
    QStringList all;
    for (const PairStep &step : plan.steps)
        all << step.command;
    return all;
}

void writeFile(const QString &path, const QByteArray &bytes, QFileDevice::Permissions mode = {}) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(bytes);
    file.close();
    if (mode)
        file.setPermissions(mode);
}

QByteArray readFile(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

// The host: `sh -c` in a scratch HOME with fake nvidia-smi, tailscale, systemctl and loginctl first on PATH.
class ScratchShell : public RemoteShell {
public:
    ScratchShell(const QString &home, const QString &bin) : m_home(home), m_bin(bin) {}
    RemoteResult run(const QString &command, const QByteArray &stdinBytes, const std::function<void(const QString &)> &line) override {
        QProcess process;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("HOME"), m_home);
        env.insert(QStringLiteral("PATH"), m_bin + QLatin1Char(':') + env.value(QStringLiteral("PATH")));
        env.insert(QStringLiteral("TMPDIR"), m_home);
        process.setProcessEnvironment(env);
        process.setWorkingDirectory(m_home);
        process.start(QStringLiteral("sh"), {QStringLiteral("-c"), command});
        process.write(stdinBytes);
        process.closeWriteChannel();
        process.waitForFinished(60000);
        RemoteResult result;
        result.exitCode = process.exitCode();
        result.out = process.readAllStandardOutput();
        result.err = QString::fromUtf8(process.readAllStandardError());
        seen << command;
        if (line)
            for (const QString &each : (QString::fromUtf8(result.out) + result.err).split(QLatin1Char('\n'), Qt::SkipEmptyParts))
                line(each);
        return result;
    }
    QStringList seen;

private:
    QString m_home, m_bin;
};

class TestPairing : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    QString m_home, m_bin, m_release, m_providers, m_source;

    void script(const QString &name, const QString &body) {
        writeFile(m_bin + QLatin1Char('/') + name, ("#!/bin/sh\n" + body + "\n").toUtf8(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    }

    // A release folder with one asset and its SHA256SUMS: a program that says `version`.
    void makeRelease(const QString &version, bool corruptSums = false) {
        const QString name = QStringLiteral("fugue-helper-cuda-x86_64-linux");
        const QString stage = m_dir.path() + QStringLiteral("/stage/") + name;
        QDir(m_dir.path() + QStringLiteral("/stage")).removeRecursively();
        writeFile(stage + QStringLiteral("/fugue-helper-cuda"), ("#!/bin/sh\necho " + version + "\n").toUtf8(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        writeFile(stage + QStringLiteral("/lib/libfake.so"), "lib " + version.toUtf8());
        QDir().mkpath(m_release);
        const QString asset = m_release + QStringLiteral("/") + name + QStringLiteral(".tar.zst");
        QFile::remove(asset);
        QCOMPARE(QProcess::execute(QStringLiteral("tar"), {QStringLiteral("--zstd"), QStringLiteral("-cf"), asset, QStringLiteral("-C"), m_dir.path() + QStringLiteral("/stage"), name}), 0);
        QProcess sum;
        sum.start(QStringLiteral("sha256sum"), {asset});
        sum.waitForFinished();
        QString hash = QString::fromUtf8(sum.readAllStandardOutput()).split(QLatin1Char(' ')).value(0);
        if (corruptSums)
            hash = QString(64, QLatin1Char('0'));
        writeFile(m_release + QStringLiteral("/SHA256SUMS"), (hash + "  " + name + ".tar.zst\n").toUtf8());
    }

    PairOptions options() const {
        PairOptions options;
        options.host = QStringLiteral("gx10.example.ts.net");
        options.releaseBase = QStringLiteral("file://") + m_release;
        options.models = {m_home + QStringLiteral("/models")};
        return options;
    }

    Result<RemoteState> detect(ScratchShell &shell, const QStringList &roots = {}) { return detectRemote(shell, roots); }

    QList<ProviderInstance> savedProviders() const {
        const Result<QList<ProviderInstance>> loaded = loadProviderInstances(m_providers);
        return loaded ? loaded.value() : QList<ProviderInstance>();
    }

    QJsonObject providersJson() const {
        const Result<QJsonObject> read = readJsonObject(m_providers);
        return read ? read.value() : QJsonObject();
    }

private slots:
    void initTestCase() {
        QVERIFY(m_dir.isValid());
        m_home = m_dir.path() + QStringLiteral("/host");
        m_bin = m_dir.path() + QStringLiteral("/fakebin");
        m_release = m_dir.path() + QStringLiteral("/release");
        m_providers = m_dir.path() + QStringLiteral("/providers.json");
        QDir().mkpath(m_home + QStringLiteral("/models"));
        script(QStringLiteral("nvidia-smi"), QStringLiteral("case \"$*\" in *query-gpu*) echo 'Fake GPU 1' ;; *) echo '| NVIDIA-SMI 1 Driver 2 CUDA Version: 12.9 |' ;; esac"));
        script(QStringLiteral("tailscale"), QStringLiteral("echo 100.64.0.9"));
        script(QStringLiteral("systemctl"), QStringLiteral("echo \"$*\" >> \"$HOME/systemctl.log\""));
        script(QStringLiteral("loginctl"), QStringLiteral("echo \"$*\" >> \"$HOME/loginctl.log\"; case \"$1\" in show-user) echo Linger=no ;; esac"));
        script(QStringLiteral("journalctl"), QStringLiteral("echo journal"));
        script(QStringLiteral("nvcc"), QStringLiteral("echo nvcc"));
        m_source = m_dir.path() + QStringLiteral("/checkout");
        writeFile(m_source + QStringLiteral("/helper/CMakeLists.txt"), "project(x)\n");
        writeFile(m_source + QStringLiteral("/bin/build-helper"),
                  "#!/bin/sh\nmkdir -p build-helper-$1 && printf '#!/bin/sh\\necho built\\n' > build-helper-$1/fugue-helper-$1 && chmod +x build-helper-$1/fugue-helper-$1\n",
                  QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    }

    // --- the plan -------------------------------------------------------------------------------------

    void aFreshHostGetsTheWholePlanInOrder() {
        const PairPlan plan = planPairing(releaseOptions(), freshHost());
        QVERIFY2(plan.ok(), qPrintable(plan.problems.value(0).message));
        QCOMPARE(plan.mode, QStringLiteral("install"));
        QCOMPARE(plan.asset, QStringLiteral("fugue-helper-cuda-aarch64-linux.tar.zst"));
        QCOMPARE(plan.provider.name, QStringLiteral("gx10"));
        QCOMPARE(plan.provider.address, QStringLiteral("http://100.64.0.7:8765"));
        QList<PairStep::Kind> kinds;
        for (const PairStep &step : plan.steps)
            kinds << step.kind;
        QCOMPARE(kinds.last(), PairStep::Kind::SaveProvider);
        QVERIFY(kinds.contains(PairStep::Kind::ReadKey));
        QVERIFY(plan.unitText.contains(QStringLiteral("--listen 100.64.0.7 --port 8765")));
        QVERIFY(plan.unitText.contains(QStringLiteral("--models /data/models")));
        QVERIFY(plan.unitText.contains(QStringLiteral("ExecStart=/home/bob/.local/lib/fugue/fugue-helper-cuda ")));
        const QString all = commands(plan).join(QLatin1Char('\n'));
        QVERIFY(all.contains(QStringLiteral("sha256sum")));
        QVERIFY(all.contains(QStringLiteral("https://example.test/releases/v1/SHA256SUMS")));
        QVERIFY(all.contains(QStringLiteral("fugue-helper-cuda-aarch64-linux.tar.zst")));
        QVERIFY(!all.contains(QStringLiteral("sudo")));
        QVERIFY(!all.contains(QStringLiteral("enable-linger"))); // only with a yes
    }

    void lingeringIsAStepOnlyWhenAgreed() {
        PairOptions agreed = releaseOptions();
        agreed.enableLinger = true;
        QVERIFY(commands(planPairing(agreed, freshHost())).join(QLatin1Char('\n')).contains(QStringLiteral("enable-linger")));
        RemoteState lingering = freshHost();
        lingering.linger = true;
        QVERIFY(!commands(planPairing(agreed, lingering)).join(QLatin1Char('\n')).contains(QStringLiteral("enable-linger")));
    }

    void aRerunKeepsThePortTheFoldersAndTheKey() {
        RemoteState host = freshHost();
        host.hasUnit = true;
        host.unitText = QStringLiteral("[Service]\nExecStart=%h/.local/lib/fugue/fugue-helper-cuda --serve-http --listen 100.64.0.7 --port 9001 "
                                       "--key-file %h/keys/mine.key --models %h/a:/mnt/b\n");
        host.unitPort = 9001;
        host.unitListen = QStringLiteral("100.64.0.7");
        host.unitKeyFile = QStringLiteral("/home/bob/keys/mine.key");
        host.unitModels = {QStringLiteral("/home/bob/a"), QStringLiteral("/mnt/b")};
        PairOptions options = releaseOptions();
        options.models.clear();
        const PairPlan plan = planPairing(options, host);
        QVERIFY2(plan.ok(), qPrintable(plan.problems.value(0).message));
        QCOMPARE(plan.mode, QStringLiteral("upgrade"));
        QCOMPARE(plan.provider.address, QStringLiteral("http://100.64.0.7:9001"));
        QVERIFY(plan.unitText.contains(QStringLiteral("--key-file /home/bob/keys/mine.key")));
        QVERIFY(plan.unitText.contains(QStringLiteral("--models /home/bob/a:/mnt/b")));
        options.port = 9100;
        QCOMPARE(planPairing(options, host).provider.address, QStringLiteral("http://100.64.0.7:9100"));
    }

    void noTailnetRefusesUnlessAnAddressIsNamed() {
        RemoteState host = freshHost();
        host.tailnetIp.clear();
        PairPlan plan = planPairing(releaseOptions(), host);
        QVERIFY(!plan.ok());
        QVERIFY(hasCode(plan.problems, QStringLiteral("usage"), QStringLiteral("--listen")));
        PairOptions options = releaseOptions();
        options.listen = QStringLiteral("192.168.1.20");
        plan = planPairing(options, host);
        QVERIFY(plan.ok());
        QCOMPARE(plan.provider.address, QStringLiteral("http://192.168.1.20:8765"));
    }

    void everyInterfaceIsRefused() {
        RemoteState host = freshHost();
        host.tailnetIp = QStringLiteral("0.0.0.0");
        QVERIFY(!planPairing(releaseOptions(), host).ok());
        PairOptions options = releaseOptions();
        options.listen = QStringLiteral("0.0.0.0");
        QVERIFY(!planPairing(options, freshHost()).ok());
        options.listen = QStringLiteral("::");
        QVERIFY(!planPairing(options, freshHost()).ok());
        QVERIFY(!bindableAddress(QString()));
        QVERIFY(bindableAddress(QStringLiteral("100.64.0.1")));
    }

    void anUnsupportedHostIsRefusedNamingWhatExists() {
        RemoteState host = freshHost();
        host.nvidia = false;
        PairPlan plan = planPairing(releaseOptions(), host);
        QVERIFY(!plan.ok());
        QVERIFY(hasCode(plan.problems, QStringLiteral("usage"), QStringLiteral("aarch64")));
        QVERIFY(hasCode(plan.problems, QStringLiteral("usage"), QStringLiteral("x86_64")));
        host = freshHost();
        host.arch = QStringLiteral("riscv64");
        QVERIFY(!planPairing(releaseOptions(), host).ok());
        host = freshHost();
        host.zstd = false;
        QVERIFY(hasCode(planPairing(releaseOptions(), host).problems, QStringLiteral("usage"), QStringLiteral("zstd")));
        host = freshHost();
        host.systemdUser = false;
        QVERIFY(!planPairing(releaseOptions(), host).ok());
    }

    void buildNeedsTheToolkitAndTheSources() {
        PairOptions options = releaseOptions();
        options.source = PairOptions::Source::Build;
        options.sourceRoot = QStringLiteral("/src/fugue");
        PairPlan plan = planPairing(options, freshHost());
        QVERIFY2(plan.ok(), qPrintable(plan.problems.value(0).message));
        const QString all = commands(plan).join(QLatin1Char('\n'));
        QVERIFY(all.contains(QStringLiteral("nice -n 15 bin/build-helper cuda")));
        QVERIFY(all.contains(QStringLiteral(".cache/fugue-pair/build")));
        QVERIFY(!plan.steps.at(1).localStdinArgv.isEmpty());
        RemoteState host = freshHost();
        host.nvcc = false;
        QVERIFY(!planPairing(options, host).ok());
        options.sourceRoot.clear();
        QVERIFY(!planPairing(options, freshHost()).ok());
    }

    void linksThatLeaveTheRootsAreWarnedAndCanBeAdded() {
        RemoteState host = freshHost();
        host.outsideLinks = {{QStringLiteral("/data/models/a.safetensors"), QStringLiteral("/mnt/big")}};
        PairPlan plan = planPairing(releaseOptions(), host);
        QVERIFY(plan.ok());
        QCOMPARE(plan.linkTargets, QStringList{QStringLiteral("/mnt/big")});
        QVERIFY(hasCode(plan.problems, QStringLiteral("usage"), QStringLiteral("/mnt/big")));
        QCOMPARE(plan.roots, QStringList{QStringLiteral("/data/models")});
        PairOptions options = releaseOptions();
        options.addLinkTargets = true;
        plan = planPairing(options, host);
        QCOMPARE(plan.roots, (QStringList{QStringLiteral("/data/models"), QStringLiteral("/mnt/big")}));
        QVERIFY(plan.linkTargets.isEmpty());
        QVERIFY(plan.unitText.contains(QStringLiteral("--models /data/models:/mnt/big")));
    }

    void withoutModelFoldersTheCandidatesAreOffered() {
        PairOptions options = releaseOptions();
        options.models.clear();
        RemoteState host = freshHost();
        PairPlan plan = planPairing(options, host);
        QVERIFY(!plan.ok()); // none known, none found
        host.candidateFolders = {QStringLiteral("/home/bob/ComfyUI/models")};
        plan = planPairing(options, host);
        QVERIFY(plan.ok());
        QVERIFY(plan.needsModels);
        QVERIFY(plan.steps.isEmpty());
        QCOMPARE(plan.candidates, host.candidateFolders);
    }

    void aModelFolderThatTheUnitCannotCarryIsRefused() {
        PairOptions options = releaseOptions();
        options.models = {QStringLiteral("/data/my models")};
        QVERIFY(!planPairing(options, freshHost()).ok());
        options.models = {QStringLiteral("relative/dir")};
        QVERIFY(!planPairing(options, freshHost()).ok());
        options.models = {QStringLiteral("~/models")};
        QCOMPARE(planPairing(options, freshHost()).roots, QStringList{QStringLiteral("/home/bob/models")});
    }

    void removeStopsTheUnitDeletesTheFilesAndKeepsTheKeyUnlessForgotten() {
        RemoteState host = freshHost();
        host.hasUnit = true;
        host.installed = {QStringLiteral("cuda")};
        host.keyExists = true;
        PairOptions options;
        options.host = QStringLiteral("gx10");
        options.remove = true;
        PairPlan plan = planPairing(options, host);
        QVERIFY(plan.ok());
        QCOMPARE(plan.mode, QStringLiteral("remove"));
        QString all = commands(plan).join(QLatin1Char('\n'));
        QVERIFY(all.contains(QStringLiteral("disable --now fugue-helper.service")));
        QVERIFY(all.contains(QStringLiteral("fugue-helper-cuda")));
        QVERIFY(!all.contains(QStringLiteral("helper.key")));
        QCOMPARE(plan.steps.last().kind, PairStep::Kind::RemoveProvider);
        options.forgetKey = true;
        all = commands(planPairing(options, host)).join(QLatin1Char('\n'));
        QVERIFY(all.contains(QStringLiteral("rm -f '/home/bob/.config/fugue/helper.key'")));
    }

    void theHostsNameIsShortenedForTheProvider() {
        QCOMPARE(shortHostName(QStringLiteral("gx10")), QStringLiteral("gx10"));
        QCOMPARE(shortHostName(QStringLiteral("bob@gx10.tail1234.ts.net")), QStringLiteral("gx10"));
        QCOMPARE(shortHostName(QStringLiteral("100.64.0.7")), QStringLiteral("100.64.0.7"));
        PairOptions options = releaseOptions();
        options.name = QStringLiteral("spark");
        QCOMPARE(planPairing(options, freshHost()).provider.name, QStringLiteral("spark"));
    }

    void theShippedUnitFileIsReadByTheSameParser() {
        const QString unit = QString::fromUtf8(readFile(fugueSourceDir() + QStringLiteral("/helper/fugue-helper.service")));
        const UnitExec exec = parseUnitExec(unit, QStringLiteral("/home/bob"));
        QCOMPARE(exec.backend, QStringLiteral("cuda"));
        QCOMPARE(exec.port, 8765);
        QCOMPARE(exec.keyFile, QStringLiteral("/home/bob/.config/fugue/helper.key"));
        QCOMPARE(exec.models, (QStringList{QStringLiteral("/home/bob/models"), QStringLiteral("/home/bob/ComfyUI/models")}));
        // And what is written is read back whole.
        const UnitExec back = parseUnitExec(pairUnitText(QStringLiteral("/h/.local/lib/fugue/fugue-helper-cuda"), QStringLiteral("100.64.0.1"), 7000, {QStringLiteral("/a"), QStringLiteral("/b")}, QStringLiteral("/h/k")), QStringLiteral("/h"));
        QCOMPARE(back.listen, QStringLiteral("100.64.0.1"));
        QCOMPARE(back.port, 7000);
        QCOMPARE(back.models, (QStringList{QStringLiteral("/a"), QStringLiteral("/b")}));
        QCOMPARE(back.backend, QStringLiteral("cuda"));
    }

    void sshIsStartedSafely() {
        QVERIFY(SshShell::validHost(QStringLiteral("gx10")));
        QVERIFY(SshShell::validHost(QStringLiteral("bob@gx10.example.ts.net")));
        QVERIFY(!SshShell::validHost(QStringLiteral("-oProxyCommand=evil")));
        QVERIFY(!SshShell::validHost(QStringLiteral("a b")));
        QVERIFY(!SshShell::validHost(QStringLiteral("a;b")));
        const QStringList args = SshShell(QStringLiteral("gx10")).arguments(QStringLiteral("echo 'x'"));
        QVERIFY(args.contains(QStringLiteral("BatchMode=yes")));
        QCOMPARE(args.at(args.size() - 2), QStringLiteral("gx10"));
        QCOMPARE(args.last(), QStringLiteral("sh -c 'echo '\\''x'\\'''"));
    }

    // --- the run, against a scratch HOME --------------------------------------------------------------------

    void aFreshHostIsPairedEndToEnd() {
        ScratchShell shell(m_home, m_bin);
        makeRelease(QStringLiteral("one"));
        const Result<RemoteState> state = detect(shell);
        QVERIFY2(state, qPrintable(state.error().message));
        QCOMPARE(state->home, m_home);
        QVERIFY(state->nvidia && state->systemdUser && !state->hasUnit);
        QCOMPARE(state->tailnetIp, QStringLiteral("100.64.0.9"));
        PairOptions opts = options();
        const PairPlan plan = planPairing(opts, *state);
        QVERIFY2(plan.ok(), qPrintable(plan.problems.value(0).message));

        QStringList said;
        PairCallbacks callbacks;
        callbacks.line = [&said](const QString &line) { said << line; };
        const PairOutcome outcome = runPairing(plan, shell, m_providers, callbacks);
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));

        const QString bin = m_home + QStringLiteral("/.local/lib/fugue/fugue-helper-cuda");
        QVERIFY(QFileInfo(bin).isExecutable());
        QVERIFY(QFileInfo::exists(m_home + QStringLiteral("/.local/lib/fugue/lib/libfake.so")));
        const QString keyPath = m_home + QStringLiteral("/.config/fugue/helper.key");
        const QByteArray key = readFile(keyPath);
        QCOMPARE(key.size(), 64);
        QCOMPARE(QFileInfo(keyPath).permissions() & (QFile::ReadGroup | QFile::ReadOther | QFile::WriteGroup | QFile::WriteOther), QFileDevice::Permissions());
        const QString unit = QString::fromUtf8(readFile(m_home + QStringLiteral("/.config/systemd/user/fugue-helper.service")));
        QVERIFY(unit.contains(QStringLiteral("--listen 100.64.0.9 --port 8765 --key-file ") + keyPath + QStringLiteral(" --models ") + m_home + QStringLiteral("/models")));
        const QString log = QString::fromUtf8(readFile(m_home + QStringLiteral("/systemctl.log")));
        QVERIFY(log.contains(QStringLiteral("--user daemon-reload")));
        QVERIFY(log.contains(QStringLiteral("--user enable fugue-helper.service")));
        QVERIFY(log.contains(QStringLiteral("--user restart fugue-helper.service")));
        QVERIFY(!QFileInfo::exists(m_home + QStringLiteral("/loginctl.log")) || !QString::fromUtf8(readFile(m_home + QStringLiteral("/loginctl.log"))).contains(QStringLiteral("enable-linger")));

        // Here: the entry has the address and the key read back; the key is on no command line and in no line shown.
        const QList<ProviderInstance> saved = savedProviders();
        QVERIFY(!saved.isEmpty());
        const auto entry = std::find_if(saved.cbegin(), saved.cend(), [](const ProviderInstance &each) { return each.name == QLatin1String("gx10"); });
        QVERIFY(entry != saved.cend());
        QCOMPARE(entry->type, QStringLiteral("fugue-helper"));
        QCOMPARE(entry->address, QStringLiteral("http://100.64.0.9:8765"));
        QCOMPARE(entry->key.toUtf8(), key);
        QCOMPARE(QFileInfo(m_providers).permissions() & (QFile::ReadGroup | QFile::ReadOther), QFileDevice::Permissions());
        for (const QString &command : std::as_const(shell.seen))
            QVERIFY(!command.contains(QString::fromUtf8(key)));
        for (const QString &line : std::as_const(said))
            QVERIFY(!line.contains(QString::fromUtf8(key)));
    }

    void aRerunUpgradesAndKeepsTheKeyThePortAndTheFolders() {
        ScratchShell shell(m_home, m_bin);
        const QByteArray key = readFile(m_home + QStringLiteral("/.config/fugue/helper.key"));
        QVERIFY(!key.isEmpty()); // the test before
        makeRelease(QStringLiteral("two"));
        const Result<RemoteState> state = detect(shell);
        QVERIFY(state && state->hasUnit);
        PairOptions opts = options();
        opts.models.clear();
        opts.port = 0;
        const PairPlan plan = planPairing(opts, *state);
        QCOMPARE(plan.mode, QStringLiteral("upgrade"));
        QVERIFY2(runPairing(plan, shell, m_providers).ok, "run");
        const QString bin = m_home + QStringLiteral("/.local/lib/fugue/fugue-helper-cuda");
        QProcess now, prev;
        now.start(bin);
        now.waitForFinished();
        prev.start(bin + QStringLiteral(".prev"));
        prev.waitForFinished();
        QCOMPARE(QString::fromUtf8(now.readAllStandardOutput()).trimmed(), QStringLiteral("two"));
        QCOMPARE(QString::fromUtf8(prev.readAllStandardOutput()).trimmed(), QStringLiteral("one"));
        QCOMPARE(readFile(m_home + QStringLiteral("/.config/fugue/helper.key")), key);
        QVERIFY(QString::fromUtf8(readFile(m_home + QStringLiteral("/.config/systemd/user/fugue-helper.service"))).contains(QStringLiteral("--port 8765 ")));
        // One entry, not two.
        const QList<ProviderInstance> saved = savedProviders();
        int helpers = 0;
        for (const ProviderInstance &each : saved)
            helpers += each.type == QLatin1String("fugue-helper") && each.name == QLatin1String("gx10");
        QCOMPARE(helpers, 1);
    }

    void aReleaseThatFailsItsChecksumInstallsNothing() {
        ScratchShell shell(m_home, m_bin);
        const QString bin = m_home + QStringLiteral("/.local/lib/fugue/fugue-helper-cuda");
        makeRelease(QStringLiteral("three"), /*corruptSums*/ true);
        const Result<RemoteState> state = detect(shell);
        QVERIFY(state);
        const PairPlan plan = planPairing(options(), *state);
        const PairOutcome outcome = runPairing(plan, shell, m_providers);
        QVERIFY(!outcome.ok);
        QVERIFY(hasCode(outcome.errors, QStringLiteral("setup_failed"), QStringLiteral("sha256")));
        QProcess still;
        still.start(bin);
        still.waitForFinished();
        QCOMPARE(QString::fromUtf8(still.readAllStandardOutput()).trimmed(), QStringLiteral("two")); // the one that was there
        // An asset that SHA256SUMS does not list is refused too.
        writeFile(m_release + QStringLiteral("/SHA256SUMS"), "abc  other.tar.zst\n");
        QVERIFY(hasCode(runPairing(plan, shell, m_providers).errors, QStringLiteral("setup_failed"), QStringLiteral("SHA256SUMS")));
    }

    void linksOutsideTheRootsAreFoundOnTheHost() {
        ScratchShell shell(m_home, m_bin);
        QDir().mkpath(m_home + QStringLiteral("/elsewhere"));
        writeFile(m_home + QStringLiteral("/elsewhere/m.gguf"), "x");
        QVERIFY(QFile::link(m_home + QStringLiteral("/elsewhere/m.gguf"), m_home + QStringLiteral("/models/m.gguf")));
        QVERIFY(QFile::link(m_home + QStringLiteral("/models"), m_home + QStringLiteral("/models/self")));
        const Result<RemoteState> state = detect(shell, {m_home + QStringLiteral("/models")});
        QVERIFY(state);
        QCOMPARE(state->outsideLinks.size(), 1);
        QCOMPARE(state->outsideLinks.first().second, m_home + QStringLiteral("/elsewhere"));
        PairOptions opts = options();
        const PairPlan plan = planPairing(opts, *state);
        QCOMPARE(plan.linkTargets, QStringList{m_home + QStringLiteral("/elsewhere")});
        QFile::remove(m_home + QStringLiteral("/models/m.gguf"));
        QFile::remove(m_home + QStringLiteral("/models/self"));
    }

    void removeTakesTheHostAndTheEntryAway() {
        ScratchShell shell(m_home, m_bin);
        const QString keyPath = m_home + QStringLiteral("/.config/fugue/helper.key");
        PairOptions opts;
        opts.host = QStringLiteral("gx10");
        opts.remove = true;
        Result<RemoteState> state = detect(shell);
        QVERIFY(state && state->hasUnit);
        const PairOutcome outcome = runPairing(planPairing(opts, *state), shell, m_providers);
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        QVERIFY(outcome.removed);
        QVERIFY(!QFileInfo::exists(m_home + QStringLiteral("/.config/systemd/user/fugue-helper.service")));
        QVERIFY(!QFileInfo::exists(m_home + QStringLiteral("/.local/lib/fugue/fugue-helper-cuda")));
        QVERIFY(!QFileInfo::exists(m_home + QStringLiteral("/.local/lib/fugue/fugue-helper-cuda.prev")));
        QVERIFY(QFileInfo::exists(keyPath)); // kept
        QVERIFY(QString::fromUtf8(readFile(m_home + QStringLiteral("/systemctl.log"))).contains(QStringLiteral("disable --now fugue-helper.service")));
        for (const ProviderInstance &each : savedProviders())
            QVERIFY(each.name != QLatin1String("gx10"));
        // Again: nothing left to remove, still fine; --forget-key takes the key.
        opts.forgetKey = true;
        state = detect(shell);
        QVERIFY(state && !state->hasUnit);
        QVERIFY(runPairing(planPairing(opts, *state), shell, m_providers).ok);
        QVERIFY(!QFileInfo::exists(keyPath));
    }

    void buildModeCopiesTheSourcesBuildsAndInstalls() {
        ScratchShell shell(m_home, m_bin);
        PairOptions opts = options();
        opts.source = PairOptions::Source::Build;
        opts.sourceRoot = m_source;
        opts.name = QStringLiteral("built");
        const Result<RemoteState> state = detect(shell);
        QVERIFY(state);
        const PairPlan plan = planPairing(opts, *state);
        QVERIFY2(plan.ok(), qPrintable(plan.problems.value(0).message));
        const PairOutcome outcome = runPairing(plan, shell, m_providers);
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        QVERIFY(QFileInfo::exists(m_home + QStringLiteral("/.cache/fugue-pair/build/helper/CMakeLists.txt")));
        QProcess built;
        built.start(m_home + QStringLiteral("/.local/lib/fugue/fugue-helper-cuda"));
        built.waitForFinished();
        QCOMPARE(QString::fromUtf8(built.readAllStandardOutput()).trimmed(), QStringLiteral("built"));
        bool found = false;
        for (const ProviderInstance &each : savedProviders())
            found = found || each.name == QLatin1String("built");
        QVERIFY(found);
    }

    void aProviderOfAnotherTypeWithTheNameIsNotOverwritten() {
        QJsonObject doc = providersJson();
        QJsonArray list = doc.value("providers").toArray();
        list.append(QJsonObject{{"name", "taken"}, {"type", "http"}, {"address", "http://x"}});
        doc.insert("providers", list);
        writeFile(m_providers, QJsonDocument(doc).toJson());
        ScratchShell shell(m_home, m_bin);
        makeRelease(QStringLiteral("four"));
        PairOptions opts = options();
        opts.name = QStringLiteral("taken");
        const Result<RemoteState> state = detect(shell);
        const PairOutcome outcome = runPairing(planPairing(opts, *state), shell, m_providers);
        QVERIFY(!outcome.ok);
        QVERIFY(hasCode(outcome.errors, QStringLiteral("invalid_document"), QStringLiteral("taken")));
    }
};

} // namespace

QTEST_GUILESS_MAIN(TestPairing)
#include "test_pairing.moc"
