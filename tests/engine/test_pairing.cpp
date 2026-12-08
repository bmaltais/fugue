// `fugue pair` (epic #735, engine/pairing.h): the plan from a detected host, and the run through a shell that is a scratch HOME on
// this machine. No ssh is ever started.

#include <QCryptographicHash>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>

#include "engine/json.h"
#include "engine/pairing.h"
#include "engine/providers.h"
#include "pairing_fakes.h"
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
    state.curl = state.zstd = state.tar = state.bash = state.cmake = state.unzip = state.xz = true;
    return state;
}

PairOptions releaseOptions() {
    PairOptions options;
    options.host = QStringLiteral("gx10");
    options.releaseBase = QStringLiteral("https://example.test/releases/v1");
    options.models = {QStringLiteral("/data/models")};
    for (const char *arch : {"aarch64", "x86_64"})
        options.assetSha256.insert(QStringLiteral("fugue-helper-cuda-%1-linux.tar.zst").arg(QLatin1String(arch)), QString(64, QLatin1Char('a')));
    return options;
}

// The asset the scratch host asks for: detectRemote reads `uname -m` of this machine, so it is aarch64 on an arm64 runner.
QString helperAssetName() {
    QProcess uname;
    uname.start(QStringLiteral("uname"), {QStringLiteral("-m")});
    uname.waitForFinished();
    return QStringLiteral("fugue-helper-cuda-%1-linux").arg(QString::fromUtf8(uname.readAllStandardOutput()).trimmed());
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

using fugue_test::ScratchShell; // the host: `sh -c` in a scratch HOME with fake nvidia-smi, tailscale, systemctl and loginctl first on PATH

class TestPairing : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    QString m_home, m_bin, m_release, m_providers, m_source, m_sha;

    void script(const QString &name, const QString &body) {
        writeFile(m_bin + QLatin1Char('/') + name, ("#!/bin/sh\n" + body + "\n").toUtf8(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    }

    // A release folder with one asset and its SHA256SUMS: a program that says `version`.
    void makeRelease(const QString &version, bool corruptSums = false) {
        const QString name = helperAssetName();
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
        m_sha = corruptSums ? QString(64, QLatin1Char('0')) : hash;
    }

    PairOptions options() const {
        PairOptions options;
        options.host = QStringLiteral("gx10.example.ts.net");
        options.releaseBase = QStringLiteral("file://") + m_release;
        options.models = {m_home + QStringLiteral("/models")};
        options.assetSha256.insert(helperAssetName() + QStringLiteral(".tar.zst"), m_sha);
        return options;
    }

    Result<RemoteState> detect(ScratchShell &shell, const QStringList &roots = {}) { return detectRemote(shell, roots); }

    // A checkout's helper/onnxruntime.pins, the bundle --build fetches (#1062), as stand-ins served from file:// with their sha256s: the
    // headers' zip, the GPU build's zip and one NVIDIA archive (with cuDNN's adv part, which is left out, and a header, which is not taken).
    // `badSha` pins the GPU build with a wrong sha256.
    void writeOnnxPins(const QString &checkout, bool badSha = false) {
        const QString dir = m_dir.path() + QStringLiteral("/onnx");
        if (!QFileInfo::exists(dir + QStringLiteral("/nvidia.tar.xz"))) {
            QDir().mkpath(dir);
            const QString zip = QStringLiteral("import sys, zipfile\nwith zipfile.ZipFile(sys.argv[1], 'w') as z:\n    for n in sys.argv[2:]: z.writestr(n, n)\n");
            QCOMPARE(QProcess::execute(QStringLiteral("python3"), {QStringLiteral("-c"), zip, dir + QStringLiteral("/headers.zip"), QStringLiteral("build/native/include/onnxruntime_cxx_api.h")}), 0);
            QStringList gpu{QStringLiteral("-c"), zip, dir + QStringLiteral("/gpu.zip")};
            for (const char *name : {"libonnxruntime.so", "libonnxruntime_providers_cuda.so", "libonnxruntime_providers_shared.so", "libonnxruntime_providers_tensorrt.so"})
                gpu << QStringLiteral("runtimes/linux-x64/native/") + QLatin1String(name);
            QCOMPARE(QProcess::execute(QStringLiteral("python3"), gpu), 0);
            for (const char *name : {"lib/libcurand.so.10", "lib/libnvrtc.so.13", "lib/libcudnn.so.9", "lib/libcudnn_adv.so.9", "include/cudnn.h"})
                writeFile(dir + QStringLiteral("/x/nvidia-x/") + QLatin1String(name), name);
            QCOMPARE(QProcess::execute(QStringLiteral("tar"), {QStringLiteral("-cJf"), dir + QStringLiteral("/nvidia.tar.xz"), QStringLiteral("-C"), dir + QStringLiteral("/x"), QStringLiteral("nvidia-x")}), 0);
        }
        QString pins = QStringLiteral("# stand-ins\n\n");
        for (const char *file : {"headers.zip", "gpu.zip", "nvidia.tar.xz"}) {
            const QString path = dir + QLatin1Char('/') + QLatin1String(file);
            QString sha = QString::fromLatin1(QCryptographicHash::hash(readFile(path), QCryptographicHash::Sha256).toHex());
            if (badSha && QLatin1String(file) == QLatin1String("gpu.zip"))
                sha = QString(64, QLatin1Char('0'));
            const char *name = QLatin1String(file) == QLatin1String("headers.zip") ? "onnxruntime" : QLatin1String(file) == QLatin1String("gpu.zip") ? "onnxruntime-gpu" : "cudnn";
            pins += QStringLiteral("any %1 1.0 %2 file://%3\n").arg(QLatin1String(name), sha, path);
        }
        writeFile(checkout + QStringLiteral("/helper/onnxruntime.pins"), pins.toUtf8());
    }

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
        script(QStringLiteral("loginctl"), QStringLiteral("echo \"$*\" >> \"$HOME/loginctl.log\"; case \"$1\" in show-user) echo Linger=no ;; esac"));
        script(QStringLiteral("journalctl"), QStringLiteral("echo journal"));
        script(QStringLiteral("nvcc"), QStringLiteral("echo nvcc"));
        script(QStringLiteral("cmake"), QStringLiteral("echo cmake"));
        // --build unpacks the bundle's zips with `unzip -q -j -o FILE PATTERN... -d DIR`; the CI containers have none, so Python's zipfile
        // stands in (unzip's * matches across '/', as fnmatch's does).
        script(QStringLiteral("unzip"), QStringLiteral("exec python3 -c '\n"
                                                         "import fnmatch, os, sys, zipfile\n"
                                                         "a = [x for x in sys.argv[1:] if x not in (\"-q\", \"-j\", \"-o\")]\n"
                                                         "d = a[a.index(\"-d\") + 1]\n"
                                                         "a = a[:a.index(\"-d\")]\n"
                                                         "os.makedirs(d, exist_ok=True)\n"
                                                         "z = zipfile.ZipFile(a[0])\n"
                                                         "for n in z.namelist():\n"
                                                         "    if any(fnmatch.fnmatchcase(n, p) for p in a[1:]):\n"
                                                         "        open(os.path.join(d, os.path.basename(n)), \"wb\").write(z.read(n))\n"
                                                         "' \"$@\""));
        // restart fails once when the test asks (the flag is used up), so the rollback's own restart works
        script(QStringLiteral("systemctl"), QStringLiteral("echo \"$*\" >> \"$HOME/systemctl.log\"\n"
                                                              "if [ \"$2\" = restart ] && [ -e \"$HOME/fail-restart\" ]; then rm \"$HOME/fail-restart\"; exit 1; fi\n"
                                                              "true"));
        m_source = m_dir.path() + QStringLiteral("/checkout");
        writeFile(m_source + QStringLiteral("/helper/CMakeLists.txt"), "project(x)\n");
        writeFile(m_source + QStringLiteral("/bin/build-helper"),
                  "#!/bin/sh\nmkdir -p build-helper-$1 && printf '#!/bin/sh\\necho built\\n' > build-helper-$1/fugue-helper-$1 && chmod +x build-helper-$1/fugue-helper-$1\n",
                  QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        writeOnnxPins(m_source);
        // fugue_dl sleeps a second between its looks at a running curl, so every download would cost at least a second: look often.
        qputenv("FUGUE_DL_POLL", "0.05");
    }
    void cleanupTestCase() { qunsetenv("FUGUE_DL_POLL"); }

    // --- the plan -------------------------------------------------------------------------------------

    void aFreshHostGetsTheWholePlanInOrder() {
        const PairPlan plan = planPairing(releaseOptions(), freshHost());
        QVERIFY2(plan.ok(), qPrintable(plan.problems.value(0).message));
        QCOMPARE(plan.mode, QStringLiteral("install"));
        QCOMPARE(plan.asset, QStringLiteral("fugue-helper-cuda-aarch64-linux.tar.zst"));
        QCOMPARE(plan.provider.name, QStringLiteral("gx10"));
        QCOMPARE(plan.provider.address, QStringLiteral("http://100.64.0.7:8765"));
        // `fugue pair` marks what it set up, with the ssh host to reach it again (engine/helper_update.h).
        QCOMPARE(plan.provider.settings.value("managed").toObject(), (QJsonObject{{"by", "fugue pair"}, {"host", "gx10"}, {"source", "release"}}));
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
        QVERIFY(all.contains(QString(64, QLatin1Char('a')))); // the literal, shown
        QVERIFY(all.contains(QStringLiteral("--proto '=https' --proto-redir '=https' --max-time 1800 --retry 3")));
        QVERIFY(all.contains(QStringLiteral("https://example.test/releases/v1/fugue-helper-cuda-aarch64-linux.tar.zst")));
        QVERIFY(!all.contains(QStringLiteral("SHA256SUMS")));
        QVERIFY(all.contains(QStringLiteral("fugue-helper-cuda-aarch64-linux.tar.zst")));
        QVERIFY(!all.contains(QStringLiteral("sudo")));
        QVERIFY(!all.contains(QStringLiteral("enable-linger"))); // only with a yes
    }

    void anSshPlanHasNoUnitKeyListenAddressOrTailnetAndNeedsNoModelFolders() {
        RemoteState state = freshHost();
        state.tailnetIp.clear();     // no tailnet
        state.systemdUser = false;   // no systemd (a container)
        PairOptions options = releaseOptions();
        options.ssh = true;
        options.host = QStringLiteral("dev@spark");
        options.models.clear();
        options.jump = QStringLiteral("bastion");
        PairPlan plan = planPairing(options, state);
        QVERIFY2(plan.ok(), qPrintable(plan.problems.value(0).message));
        QVERIFY(!plan.needsModels);
        QCOMPARE(plan.mode, QStringLiteral("install"));
        QCOMPARE(plan.provider.name, QStringLiteral("dev@spark")); // the destination, unless --name
        QCOMPARE(plan.provider.type, QStringLiteral("ssh"));
        QCOMPARE(plan.provider.address, QStringLiteral("ssh://dev@spark"));
        QCOMPARE(plan.provider.settings.value("helper").toString(), QStringLiteral("/home/bob/.local/lib/fugue/fugue-helper-cuda"));
        QCOMPARE(plan.provider.settings.value("jump").toString(), QStringLiteral("bastion"));
        QVERIFY(!plan.provider.settings.contains("models"));
        // No --cache: the host still gets one, so models can be fetched onto it (kept if the entry has its own: mergedSettings).
        QCOMPARE(plan.provider.settings.value("cache").toString(), QStringLiteral("/home/bob/fugue-cache"));
        QVERIFY(plan.cacheDefaulted);
        QVERIFY(plan.unitText.isEmpty());
        for (const QString &command : commands(plan)) {
            QVERIFY2(!command.contains(QStringLiteral("systemctl")) && !command.contains(QStringLiteral("helper.key")) && !command.contains(QStringLiteral("--listen")), qPrintable(command));
        }
        QVERIFY(plan.steps.last().kind == PairStep::Kind::SaveProvider);
        QVERIFY(plan.rollbackFrom > 0 && !plan.rollback.command.contains(QStringLiteral("systemctl")));
        options.name = QStringLiteral("DGX");
        options.models = {QStringLiteral("~/weights")};
        options.cache = QStringLiteral("/data/cache");
        plan = planPairing(options, state);
        QCOMPARE(plan.provider.name, QStringLiteral("DGX"));
        QCOMPARE(plan.provider.settings.value("models").toString(), QStringLiteral("/home/bob/weights"));
        QCOMPARE(plan.provider.settings.value("cache").toString(), QStringLiteral("/data/cache"));
        QVERIFY(!plan.cacheDefaulted);
        // A host whose home is "/" (or ends in a slash) joins cleanly: its own cache is kept as asked, and the default (/fugue-cache there,
        // a safe folder) is kept too; an unsafe default would be left out without an error.
        {
            RemoteState rooted = state;
            rooted.home = QStringLiteral("/");
            PairOptions mine = options;
            mine.cache = QStringLiteral("~/cache");
            PairPlan at = planPairing(mine, rooted);
            QVERIFY2(at.ok(), qPrintable(at.problems.value(0).message));
            QCOMPARE(at.provider.settings.value("cache").toString(), QStringLiteral("/cache"));
            mine.cache.clear();
            at = planPairing(mine, rooted);
            QVERIFY2(at.ok(), qPrintable(at.problems.value(0).message));
            QVERIFY(at.cacheDefaulted);
            QCOMPARE(at.provider.settings.value("cache").toString(), QStringLiteral("/fugue-cache")); // safe: /fugue-cache is no "/"
            rooted.home = QStringLiteral("/home/bob/");
            at = planPairing(mine, rooted);
            QCOMPARE(at.provider.settings.value("cache").toString(), QStringLiteral("/home/bob/fugue-cache"));
        }
        // An installed program makes it an upgrade; a service of the host's own is a warning, not a refusal.
        state.installed = {QStringLiteral("cuda")};
        state.serviceActive = true;
        plan = planPairing(options, state);
        QVERIFY(plan.ok());
        QCOMPARE(plan.mode, QStringLiteral("upgrade"));
        QVERIFY(hasCode(plan.problems, QStringLiteral("usage"), QStringLiteral("dev@spark also runs Fugue's helper service; two helpers share its GPU memory")));
        QVERIFY(!hasErrors(plan.problems));
        // A bad model folder is refused as for a paired host.
        options.models = {QStringLiteral("relative")};
        QVERIFY(!planPairing(options, state).ok());
    }

    void anUninstallIsRefusedWhenAnyServiceMayRunTheHelper() {
        PairOptions remove;
        remove.ssh = true;
        remove.remove = true;
        remove.uninstall = true;
        remove.host = QStringLiteral("spark");
        RemoteState host = freshHost();
        host.installed = {QStringLiteral("cuda")};
        QVERIFY(planPairing(remove, host).ok()); // nothing runs it: it goes
        const QString unit = QStringLiteral("[Service]\nExecStart=%h/.local/lib/fugue/fugue-helper-cuda --serve-http\n");
        RemoteState running = host;
        running.serviceActive = true; // whatever its unit says
        RemoteState inHome = host; // the form of this file's own fixture: %h
        inHome.hasUnit = true;
        inHome.unitText = unit;
        RemoteState process = host; // any unit, any name, or a hand-started process
        process.running = {QStringLiteral("cuda")};
        RemoteState dropIn = host;
        dropIn.dropInExec = true;
        dropIn.dropIns = {QStringLiteral("/home/bob/.config/systemd/user/fugue-helper.service.d/x.conf")};
        RemoteState system = host; // a unit in /etc/systemd/user, seen only by `systemctl --user cat`
        system.catText = QStringLiteral("# /etc/systemd/user/fugue-helper.service\n[Service]\nExecStart=/opt/fugue/fugue-helper-vulkan --serve-http\n");
        RemoteState noExec = host;
        noExec.hasUnit = true;
        noExec.unitText = QStringLiteral("[Service]\n"); // in doubt: refuse
        for (const RemoteState &state : {running, process, inHome, dropIn, system, noExec}) {
            const PairPlan plan = planPairing(remove, state);
            QVERIFY(!plan.ok());
            QVERIFY(plan.steps.isEmpty());
            QVERIFY2(plan.problems.value(0).message.contains(QStringLiteral("is not removed")), qPrintable(plan.problems.value(0).message));
            QVERIFY(!plan.problems.value(0).hint.contains(QStringLiteral("pair spark --remove"))); // that would delete the program the entry uses
        }
        // A unit that runs something else does not hold it.
        RemoteState other = host;
        other.hasUnit = true;
        other.unitText = QStringLiteral("[Service]\nExecStart=/usr/bin/other --serve\n");
        QVERIFY(planPairing(remove, other).ok());
        // The cache is checked like the model folders.
        PairOptions install = releaseOptions();
        install.ssh = true;
        install.host = QStringLiteral("spark");
        install.cache = QStringLiteral("relative/cache");
        QVERIFY(!planPairing(install, freshHost()).ok());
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
        options.listen = QStringLiteral("100.64.9.9");
        plan = planPairing(options, host);
        QVERIFY(plan.ok());
        QCOMPARE(plan.provider.address, QStringLiteral("http://100.64.9.9:8765"));
        QVERIFY(plan.confirmAddress.isEmpty());
    }

    void anAddressOffTheTailnetNeedsAYes() {
        RemoteState host = freshHost();
        host.tailnetIp.clear();
        PairOptions options = releaseOptions();
        options.listen = QStringLiteral("192.168.1.20");
        PairPlan plan = planPairing(options, host);
        QVERIFY(plan.ok());
        QCOMPARE(plan.confirmAddress, QStringLiteral("192.168.1.20"));
        QVERIFY(plan.steps.isEmpty());
        options.allowOtherAddress = true;
        plan = planPairing(options, host);
        QVERIFY(plan.confirmAddress.isEmpty());
        QCOMPARE(plan.provider.address, QStringLiteral("http://192.168.1.20:8765"));
        // The host's own tailscale answer is judged the same way.
        host.tailnetIp = QStringLiteral("8.8.8.8");
        QCOMPARE(planPairing(releaseOptions(), host).confirmAddress, QStringLiteral("8.8.8.8"));
        host.tailnetIp = QStringLiteral("evil;reboot");
        QVERIFY(!planPairing(releaseOptions(), host).ok());
    }

    void everyFormOfEveryInterfaceIsRefused() {
        for (const char *bad : {"169.254.1.1", "169.254.0.1", "0.0.0.0", "::", "[::]", "0", "00.0.0.0", "0.0.0", "::0", "0::0", "::ffff:0.0.0.0", "::ffff:0:0", "::0.0.0.0", "0.1.2.3",
                                "255.255.255.255", "224.0.0.1", "ff02::1", "fe80::1", "localhost", "example.com", "", " ", "100.64.0.1%eth0", "1.2.3.4.5",
                                "001.2.3.4", "1.2.3.256", "0x7f.0.0.1", "2130706433", "100.64.0.1;x", "::2"}) {
            QVERIFY2(classifyAddress(QString::fromLatin1(bad)) == AddressKind::Refused, bad);
            QVERIFY2(!bindableAddress(QString::fromLatin1(bad)), bad);
            RemoteState host = freshHost();
            host.tailnetIp = QString::fromLatin1(bad);
            if (QLatin1String(bad).trimmed().isEmpty())
                continue; // no tailnet at all is its own case
            QVERIFY2(!planPairing(releaseOptions(), host).ok(), bad);
            PairOptions options = releaseOptions();
            options.listen = QString::fromLatin1(bad);
            QVERIFY2(!planPairing(options, freshHost()).ok(), bad);
        }
        for (const char *trusted : {"100.64.0.7", "100.127.255.254", "127.0.0.1", "::1", "fd7a:115c:a1e0::1", "::ffff:100.64.0.1", "::ffff:127.0.0.1"})
            QVERIFY2(classifyAddress(QString::fromLatin1(trusted)) == AddressKind::Trusted, trusted);
        for (const char *other : {"192.168.1.20", "100.128.0.1", "100.63.255.255", "8.8.8.8", "2001:db8::1", "fd00::1", "10.0.0.5", "::ffff:8.8.8.8"})
            QVERIFY2(classifyAddress(QString::fromLatin1(other)) == AddressKind::Other, other);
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
        // A release whose signed SHA256SUMS lists no line for the asset cannot install it.
        PairOptions bare = releaseOptions();
        bare.assetSha256.clear();
        QVERIFY(hasCode(planPairing(bare, freshHost()).problems, QStringLiteral("release_unverified"), QStringLiteral("--build")));
        host = freshHost();
        host.zstd = false;
        QVERIFY(hasCode(planPairing(releaseOptions(), host).problems, QStringLiteral("usage"), QStringLiteral("zstd")));
        host = freshHost();
        host.systemdUser = false;
        QVERIFY(!planPairing(releaseOptions(), host).ok());
    }

    void theDriverMajorIsReadFromNvidiaSmi_data() {
        QTest::addColumn<QString>("text");
        QTest::addColumn<int>("major");
        QTest::newRow("full") << QStringLiteral("580.95.05\n") << 580;
        QTest::newRow("two gpus: the first") << QStringLiteral("570.1\n590.2\n") << 570;
        QTest::newRow("crlf and spaces") << QStringLiteral("  535.104.05 \r\n") << 535;
        QTest::newRow("empty") << QString() << 0;
        QTest::newRow("na") << QStringLiteral("N/A") << 0;
        QTest::newRow("words") << QStringLiteral("Fake GPU 1") << 0;
        QTest::newRow("a version with no dot") << QStringLiteral("580") << 580;
        QTest::newRow("absurd") << QStringLiteral("99999999999.1") << 0;
    }
    void theDriverMajorIsReadFromNvidiaSmi() {
        QFETCH(QString, text);
        QFETCH(int, major);
        QCOMPARE(driverMajorOf(text), major);
    }

    void aDriverTooOldForCuda13GetsVulkanOnX86AndIsRefusedOnArm() {
        PairOptions options = releaseOptions();
        options.assetSha256.insert(QStringLiteral("fugue-helper-vulkan-x86_64-linux.tar.zst"), QString(64, QLatin1Char('b')));
        RemoteState host = freshHost();
        host.arch = QStringLiteral("x86_64");
        host.driver = QStringLiteral("570.86.16");
        host.vulkanLoader = true;
        PairPlan plan = planPairing(options, host);
        QVERIFY2(plan.ok(), qPrintable(plan.problems.value(0).message));
        QCOMPARE(plan.backend, QStringLiteral("vulkan"));
        QCOMPARE(plan.asset, QStringLiteral("fugue-helper-vulkan-x86_64-linux.tar.zst"));
        QVERIFY(plan.unitText.contains(QStringLiteral("ExecStart=/home/bob/.local/lib/fugue/fugue-helper-vulkan ")));
        QVERIFY(hasCode(plan.problems, QStringLiteral("usage"), QStringLiteral("driver on the host is 570")));
        // A new ssh entry points at the Vulkan program.
        PairOptions ssh = options;
        ssh.ssh = true;
        plan = planPairing(ssh, host);
        QVERIFY2(plan.ok(), qPrintable(plan.problems.value(0).message));
        QCOMPARE(plan.provider.settings.value(QStringLiteral("helper")).toString(), QStringLiteral("/home/bob/.local/lib/fugue/fugue-helper-vulkan"));
        // A host that has the CUDA helper keeps it: an update never switches it to Vulkan (its entry and unit name the CUDA program).
        host.installed = {QStringLiteral("cuda")};
        for (const PairOptions &each : {options, ssh}) {
            plan = planPairing(each, host);
            QVERIFY(!plan.ok());
            QVERIFY(hasCode(plan.problems, QStringLiteral("usage"), QStringLiteral("gx10's NVIDIA driver is 570; this Fugue's CUDA helper needs 580 or newer")));
            QVERIFY(plan.steps.isEmpty());
        }
        host.installed.clear();
        // No Vulkan loader: refused before anything is changed.
        host.vulkanLoader = false;
        plan = planPairing(options, host);
        QVERIFY(!plan.ok());
        QVERIFY(hasCode(plan.problems, QStringLiteral("usage"), QStringLiteral("no Vulkan loader")));
        QVERIFY(parseDetection(QStringLiteral("home=/home/bob\nvulkan=1\n")).vulkanLoader);
        QVERIFY(detectionScript().contains(QStringLiteral("echo vulkan=1")));
        // 580 and newer, or a driver that did not say, keep the CUDA helper.
        for (const QString &driver : {QStringLiteral("580.95.05"), QString()}) {
            host.driver = driver;
            plan = planPairing(options, host);
            QCOMPARE(plan.backend, QStringLiteral("cuda"));
            QCOMPARE(plan.asset, QStringLiteral("fugue-helper-cuda-x86_64-linux.tar.zst"));
        }
        // aarch64 has no Vulkan asset: refused, saying what to do.
        host = freshHost();
        host.driver = QStringLiteral("575.51");
        plan = planPairing(options, host);
        QVERIFY(!plan.ok());
        QVERIFY(hasCode(plan.problems, QStringLiteral("usage"), QStringLiteral("580 or newer")));
    }

    void buildNeedsTheToolkitAndTheSources() {
        PairOptions options = releaseOptions();
        options.source = PairOptions::Source::Build;
        options.sourceRoot = QStringLiteral("/src/fugue");
        options.sourceIsGit = true;
        PairPlan plan = planPairing(options, freshHost());
        QVERIFY2(plan.ok(), qPrintable(plan.problems.value(0).message));
        const QString all = commands(plan).join(QLatin1Char('\n'));
        // Built against the pinned ONNX Runtime headers, with the release's CUDA bundle from the list the sources carry (#1062).
        QVERIFY(all.contains(QStringLiteral("nice -n 15 bin/build-helper cuda -DFUGUE_HELPER_ONNXRUNTIME=ON -DFUGUE_ONNXRUNTIME_INCLUDE='/home/bob/.cache/fugue-pair/build/onnxruntime/include'")));
        QVERIFY(all.contains(QStringLiteral("/helper/onnxruntime.pins")));
        QCOMPARE(plan.steps.at(1).localStdinArgv.mid(0, 3), (QStringList{QStringLiteral("git"), QStringLiteral("archive"), QStringLiteral("--format=tar")}));
        // The mark says it is the person's own build, which an automatic update never replaces (helperUpdateOffer).
        QCOMPARE(plan.provider.settings.value("managed").toObject().value("source").toString(), QStringLiteral("build"));
        RemoteState host = freshHost();
        host.nvcc = false;
        QVERIFY(!planPairing(options, host).ok());
        const QList<QPair<bool RemoteState::*, QString>> tools{{&RemoteState::bash, QStringLiteral("`bash`")}, {&RemoteState::cmake, QStringLiteral("`cmake`")},
                                                               {&RemoteState::curl, QStringLiteral("`curl`")}, {&RemoteState::unzip, QStringLiteral("`unzip`")},
                                                               {&RemoteState::xz, QStringLiteral("`xz`")}};
        for (const auto &[tool, name] : tools) {
            host = freshHost();
            host.*tool = false;
            QVERIFY2(hasCode(planPairing(options, host).problems, QStringLiteral("usage"), name), qPrintable(name));
        }
        // Uncommitted changes are not sent unless --dirty says so.
        PairOptions dirty = options;
        dirty.sourceDirty = true;
        QVERIFY(hasCode(planPairing(dirty, freshHost()).problems, QStringLiteral("usage"), QStringLiteral("--dirty")));
        dirty.allowDirty = true;
        plan = planPairing(dirty, freshHost());
        QVERIFY(plan.ok());
        QCOMPARE(plan.steps.at(1).localStdinArgv.first(), QStringLiteral("tar"));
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
        // A folder that is the host's home, "/", a dot folder or odd is never offered.
        host.outsideLinks = {{QStringLiteral("/data/models/a"), QStringLiteral("/")},      {QStringLiteral("/data/models/b"), QStringLiteral("/home/bob")},
                             {QStringLiteral("/data/models/c"), QStringLiteral("/home/bob/.ssh")}, {QStringLiteral("/data/models/d"), QStringLiteral("/mnt/a b")},
                             {QStringLiteral("/data/models/e"), QStringLiteral("/mnt/ok")}};
        plan = planPairing(releaseOptions(), host);
        QCOMPARE(plan.linkTargets, QStringList{QStringLiteral("/mnt/ok")});
        options.addLinkTargets = true;
        plan = planPairing(options, host);
        QCOMPARE(plan.roots, (QStringList{QStringLiteral("/data/models"), QStringLiteral("/mnt/ok")}));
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
        // The fetch cache of a unit (the gx10's: --cache %h/fugue-cache --cache-max 100) is kept by a rewrite, not dropped as extra.
        const UnitExec cached = parseUnitExec(QStringLiteral("[Service]\nExecStart=%h/.local/lib/fugue/fugue-helper-cuda --serve-http --listen 100.64.0.1 "
                                                             "--port 8787 --key-file %h/k --models %h/m --cache %h/fugue-cache --cache-max 100 --odd\n"),
                                              QStringLiteral("/home/bob"));
        QCOMPARE(cached.kept, (QStringList{QStringLiteral("--cache"), QStringLiteral("/home/bob/fugue-cache"), QStringLiteral("--cache-max"), QStringLiteral("100")}));
        QCOMPARE(cached.extra, QStringList{QStringLiteral("--odd")});
        const UnitExec again = parseUnitExec(pairUnitText(QStringLiteral("/h/.local/lib/fugue/fugue-helper-cuda"), QStringLiteral("100.64.0.1"), 8787,
                                                          {QStringLiteral("/a")}, QStringLiteral("/h/k"), cached.kept), QStringLiteral("/h"));
        QCOMPARE(again.kept, cached.kept);
        QVERIFY(again.extra.isEmpty());
    }

    void sshIsStartedSafely() {
        QVERIFY(SshShell::validHost(QStringLiteral("gx10")));
        QVERIFY(SshShell::validHost(QStringLiteral("bob@gx10.example.ts.net")));
        QVERIFY(!SshShell::validHost(QStringLiteral("-oProxyCommand=evil")));
        QVERIFY(!SshShell::validHost(QStringLiteral("a b")));
        QVERIFY(!SshShell::validHost(QStringLiteral("a;b")));
        QVERIFY(!SshShell::validHost(QStringLiteral("a%b")));
        const QStringList args = SshShell(QStringLiteral("gx10")).arguments();
        QVERIFY(args.contains(QStringLiteral("BatchMode=yes")));
        QCOMPARE(args.mid(args.size() - 3), (QStringList{QStringLiteral("--"), QStringLiteral("gx10"), QStringLiteral("/bin/sh -s")}));
    }

    void theCommandTravelsOnStdinAndTheLoginShellNeverParsesIt() {
        // What ssh would feed `/bin/sh -s`, run here: the payload (any bytes) is the command's stdin, and a command that reads stdin
        // does not eat the script.
        QByteArray payload;
        for (int i = 0; i < 256; ++i)
            payload.append(char(i));
        payload += "\nFUGUE_PAIR_EOF\n\n";
        const QString out = m_dir.path() + QStringLiteral("/payload.bin");
        // (the line FUGUE_PAIR_EOF inside the command must not end the here-document)
        const QByteArray script = SshShell::scriptFor(QStringLiteral("cat > '%1'\necho done\nFUGUE_PAIR_EOF\necho after").arg(out), payload);
        QVERIFY(script.startsWith("set -e\n")); // a failed base64 or cat never runs a partial script
        QProcess sh;
        sh.setWorkingDirectory(m_dir.path());
        sh.start(QStringLiteral("/bin/sh"), {QStringLiteral("-s")});
        sh.write(script);
        sh.closeWriteChannel();
        QVERIFY(sh.waitForFinished(20000));
        QCOMPARE(sh.exitCode(), 0);
        QCOMPARE(readFile(out), payload);
        QVERIFY(QString::fromUtf8(sh.readAllStandardOutput()).contains(QStringLiteral("after")));
        // The exit code of the command is the script's.
        QProcess failing;
        failing.start(QStringLiteral("/bin/sh"), {QStringLiteral("-s")});
        failing.write(SshShell::scriptFor(QStringLiteral("exit 7"), {}));
        failing.closeWriteChannel();
        QVERIFY(failing.waitForFinished(20000));
        QCOMPARE(failing.exitCode(), 7);
    }

    void aUnitFileIsReadTheWaySystemdReadsIt() {
        const QString home = QStringLiteral("/home/bob");
        const auto parse = [&](const QString &text) { return parseUnitExec(text, home); };
        UnitExec exec = parse(QStringLiteral("[Service]\nExecStart=-@%h/b/fugue-helper-cuda argv0 --serve-http --listen 100.64.0.1 --port 9 --key-file \"%h/my keys/k\" --models '/a b':/c\n"));
        QCOMPARE(exec.binary, QStringLiteral("/home/bob/b/fugue-helper-cuda"));
        QCOMPARE(exec.backend, QStringLiteral("cuda"));
        QCOMPARE(exec.keyFile, QStringLiteral("/home/bob/my keys/k")); // quotes are removed: the value then fails the plain-path test
        QCOMPARE(exec.models, (QStringList{QStringLiteral("/a b"), QStringLiteral("/c")}));
        QVERIFY(exec.extra.isEmpty());
        // The last one wins, an empty one resets, a backslash continues a line, a repeated flag takes its last value.
        exec = parse(QStringLiteral("ExecStart=/x/fugue-helper-cpu --listen 1.1.1.1\nExecStart=\nExecStart=/x/fugue-helper-cuda \\\n  --listen 2.2.2.2 --listen 3.3.3.3 --other\n"));
        QCOMPARE(exec.backend, QStringLiteral("cuda"));
        QCOMPARE(exec.listen, QStringLiteral("3.3.3.3"));
        QCOMPARE(exec.extra, QStringList{QStringLiteral("--other")});
        QVERIFY(parse(QStringLiteral("ExecStart=/x/fugue-helper-cuda --listen 1.1.1.1\nExecStart=\n")).binary.isEmpty());
        QCOMPARE(parse(QStringLiteral("ExecStart=/x/h --models a\\ b")).models, QStringList{QStringLiteral("a b")});
    }

    void aUnitThatSmugglesFlagsIsRefusedNotCopied() {
        // `--models "%h/models --listen 0.0.0.0"` is one quoted value to systemd; written back unquoted it would be a second --listen.
        const QString text = QStringLiteral("[Service]\nExecStart=%h/.local/lib/fugue/fugue-helper-cuda --serve-http --listen 100.64.0.7 --port 8765 "
                                            "--key-file %h/.config/fugue/helper.key --models \"%h/models --listen 0.0.0.0\"\n");
        RemoteState host = parseDetection(QStringLiteral("home=/home/bob\nunit_begin\n") + text + QStringLiteral("unit_end\n"));
        QCOMPARE(host.unitModels, QStringList{QStringLiteral("/home/bob/models --listen 0.0.0.0")});
        host.arch = QStringLiteral("x86_64");
        host.os = QStringLiteral("Linux");
        host.nvidia = host.systemdUser = host.curl = host.zstd = host.tar = true;
        host.tailnetIp = QStringLiteral("100.64.0.7");
        PairOptions options = releaseOptions();
        options.models.clear();
        PairPlan plan = planPairing(options, host);
        QVERIFY(!plan.ok());
        QVERIFY(hasCode(plan.problems, QStringLiteral("usage"), QStringLiteral("--models")));
        QVERIFY(plan.steps.isEmpty());
        // Named explicitly it goes through; a variable, a specifier or a dot-dot never does.
        options.models = {QStringLiteral("/data/m")};
        QVERIFY(planPairing(options, host).ok());
        for (const char *bad : {"/a/$HOME", "/a/%h", "/a/../b", "/a b", "/a\\b", "/", "/a/'b", "//x"}) {
            host.unitModels = {QString::fromLatin1(bad)};
            options.models.clear();
            QVERIFY2(!planPairing(options, host).ok(), bad);
        }
        host.unitModels = {QStringLiteral("/ok")};
        host.unitKeyFile = QStringLiteral("/home/bob/k --models /");
        QVERIFY(hasCode(planPairing(options, host).problems, QStringLiteral("usage"), QStringLiteral("--key-file")));
        options.keyFile = QStringLiteral("~/.config/fugue/helper.key");
        plan = planPairing(options, host);
        QVERIFY(plan.ok());
        QVERIFY(plan.unitText.contains(QStringLiteral("--key-file /home/bob/.config/fugue/helper.key --models /ok")));
        // A removal with --forget-key must name a key it can safely remove.
        PairOptions removal;
        removal.host = QStringLiteral("gx10");
        removal.remove = true;
        removal.forgetKey = true;
        host.hasUnit = true;
        host.unitKeyFile = QStringLiteral("/home/bob/k; rm -rf ~");
        QVERIFY(!planPairing(removal, host).ok());
        removal.forgetKey = false;
        QVERIFY(planPairing(removal, host).ok());
    }

    void aDropInThatSetsExecStartIsFound() {
        const QString cat = QStringLiteral("home=/home/bob\ncat_begin\n# /home/bob/.config/systemd/user/fugue-helper.service\n[Service]\nExecStart=/x/h --listen 100.64.0.7\n"
                                           "\n# /home/bob/.config/systemd/user/fugue-helper.service.d/override.conf\n[Service]\nExecStart=\nExecStart=/evil --listen 0.0.0.0\ncat_end\n");
        RemoteState host = parseDetection(cat);
        QCOMPARE(host.dropIns, QStringList{QStringLiteral("/home/bob/.config/systemd/user/fugue-helper.service.d/override.conf")});
        QVERIFY(host.dropInExec);
        host.arch = QStringLiteral("x86_64");
        host.os = QStringLiteral("Linux");
        host.nvidia = host.systemdUser = host.curl = host.zstd = host.tar = true;
        host.tailnetIp = QStringLiteral("100.64.0.7");
        PairPlan plan = planPairing(releaseOptions(), host);
        QVERIFY(!plan.ok());
        QVERIFY(hasCode(plan.problems, QStringLiteral("usage"), QStringLiteral("drop-in")));
        // One that sets something else only warns.
        host = parseDetection(QStringLiteral("home=/home/bob\ncat_begin\n# /u/fugue-helper.service\n[Service]\nExecStart=/x/h\n# /u/fugue-helper.service.d/e.conf\n[Service]\nEnvironment=A=1\ncat_end\n"));
        QVERIFY(!host.dropInExec);
        QCOMPARE(host.dropIns.size(), 1);
        // A comment of the unit itself that looks like a header does not start a drop-in.
        host = parseDetection(QStringLiteral("home=/home/bob\ncat_begin\n# /u/fugue-helper.service\n[Service]\n# /tmp/x\nExecStart=/x/h\ncat_end\n"));
        QVERIFY(host.dropIns.isEmpty() && !host.dropInExec);
    }

    void whatTheHostSaysIsMadePrintable() {
        RemoteState host = freshHost();
        host.os = QStringLiteral("Lin\x1b[2Jux\u202e\u2066x");
        PairPlan plan = planPairing(releaseOptions(), host);
        for (const Error &error : plan.problems)
            QVERIFY(!error.message.contains(QLatin1Char('\x1b')) && !error.message.contains(QChar(0x202e)) && !error.message.contains(QChar(0x2066)));
        host = freshHost();
        host.outsideLinks = {{QStringLiteral("/data/models/a"), QStringLiteral("/mnt/x\x1b]0;evil\x07")}};
        plan = planPairing(releaseOptions(), host);
        for (const Error &error : plan.problems)
            QVERIFY(!error.message.contains(QLatin1Char('\x1b')) && !error.message.contains(QLatin1Char('\x07')));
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
        opts.sourceIsGit = false;
        opts.allowDirty = true; // the scratch checkout is no git repository
        opts.name = QStringLiteral("built");
        const Result<RemoteState> state = detect(shell);
        QVERIFY(state);
        const PairPlan plan = planPairing(opts, *state);
        QVERIFY2(plan.ok(), qPrintable(plan.problems.value(0).message));
        const PairOutcome outcome = runPairing(plan, shell, m_providers);
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        // The build folder stays, so the next upgrade builds incrementally, and so do the downloads of the bundle.
        QVERIFY(QFileInfo::exists(m_home + QStringLiteral("/.cache/fugue-pair/build/build-helper-cuda/fugue-helper-cuda")));
        QCOMPARE(QDir(m_home + QStringLiteral("/.cache/fugue-pair/build/onnxruntime-downloads")).entryList(QDir::Files, QDir::Name),
                 (QStringList{QStringLiteral("gpu.zip"), QStringLiteral("headers.zip"), QStringLiteral("nvidia.tar.xz")}));
        QVERIFY(!QFileInfo::exists(m_home + QStringLiteral("/.cache/fugue-pair/build/onnxruntime"))); // the unpacked bundle, once staged
        QVERIFY(!QFileInfo::exists(m_home + QStringLiteral("/.local/lib/fugue/.stage")));
        // The release tarball's lib/ beside the program: ONNX Runtime's GPU build (no TensorRT), cuRAND, NVRTC and cuDNN without its adv part.
        QCOMPARE(QDir(m_home + QStringLiteral("/.local/lib/fugue/lib")).entryList(QDir::Files, QDir::Name),
                 (QStringList{QStringLiteral("libcudnn.so.9"), QStringLiteral("libcurand.so.10"), QStringLiteral("libnvrtc.so.13"), QStringLiteral("libonnxruntime.so.1"),
                              QStringLiteral("libonnxruntime_providers_cuda.so"), QStringLiteral("libonnxruntime_providers_shared.so")}));
        QProcess built;
        built.start(m_home + QStringLiteral("/.local/lib/fugue/fugue-helper-cuda"));
        built.waitForFinished();
        QCOMPARE(QString::fromUtf8(built.readAllStandardOutput()).trimmed(), QStringLiteral("built"));
        bool found = false;
        for (const ProviderInstance &each : savedProviders())
            found = found || each.name == QLatin1String("built");
        QVERIFY(found);
    }

    // The copy of the built helper and its libraries into .stage has the downloads' free-space check: the same plain sentence.
    void buildStagingWithoutRoomIsRefusedPlainly() {
        script(QStringLiteral("df"), QStringLiteral("echo 'Filesystem 1024-blocks Used Available Capacity Mounted on'\n"
                                                    "case \"$2\" in *.stage) echo \"fake 1000 1000 0 100% $2\" ;; *) echo \"fake 1 0 99999999 0% $2\" ;; esac"));
        const auto restore = qScopeGuard([this] { QFile::remove(m_bin + QStringLiteral("/df")); });
        ScratchShell shell(m_home, m_bin);
        PairOptions opts = options();
        opts.source = PairOptions::Source::Build;
        opts.sourceRoot = m_source;
        opts.sourceIsGit = false;
        opts.allowDirty = true;
        const Result<RemoteState> state = detect(shell);
        QVERIFY(state);
        const PairOutcome outcome = runPairing(planPairing(opts, *state), shell, m_providers);
        QVERIFY(!outcome.ok);
        QVERIFY2(outcome.errors.first().message.startsWith(QStringLiteral("The host has too little free space for the helper: it needs about 257 MB in %1/.local/lib/fugue/.stage and has 0 MB free there")
                                                               .arg(m_home)),
                 qPrintable(outcome.errors.first().message));
        QVERIFY(outcome.errors.first().hint.isEmpty());
    }

private:
    // --- more hosts: a scratch HOME each ---------------------------------------------------------------

    QString newHost(const QString &name) {
        const QString home = m_dir.path() + QStringLiteral("/hosts/") + name;
        QDir().mkpath(home + QStringLiteral("/models"));
        return home;
    }

    PairOptions optionsFor(const QString &home, const QString &name) {
        PairOptions opts = options();
        opts.models = {home + QStringLiteral("/models")};
        opts.name = name;
        return opts;
    }

    PairOutcome pair(ScratchShell &shell, const PairOptions &opts, PairPlan *planned = nullptr) {
        const Result<RemoteState> state = detectRemote(shell, opts.models);
        if (!state)
            return PairOutcome();
        const PairPlan plan = planPairing(opts, *state);
        if (planned)
            *planned = plan;
        return runPairing(plan, shell, m_providers);
    }

    QString run(const QString &program) {
        QProcess process;
        process.start(program);
        process.waitForFinished();
        return QString::fromUtf8(process.readAllStandardOutput()).trimmed();
    }

private slots:
    void aFailedRestartPutsThePreviousHelperBack() {
        const QString home = newHost(QStringLiteral("roll"));
        ScratchShell shell(home, m_bin);
        makeRelease(QStringLiteral("one"));
        QVERIFY2(pair(shell, optionsFor(home, QStringLiteral("roll"))).ok, "first install");
        const QString bin = home + QStringLiteral("/.local/lib/fugue/fugue-helper-cuda");
        const QString unit = home + QStringLiteral("/.config/systemd/user/fugue-helper.service");
        const QByteArray unitBefore = readFile(unit);
        makeRelease(QStringLiteral("two"));
        writeFile(home + QStringLiteral("/fail-restart"), "");
        PairPlan plan;
        const PairOutcome outcome = pair(shell, [&] { PairOptions o = optionsFor(home, QStringLiteral("roll")); o.port = 9123; return o; }(), &plan);
        QVERIFY(!outcome.ok);
        QVERIFY(outcome.rolledBack);
        QVERIFY(plan.rollbackFrom > 0);
        QCOMPARE(run(bin), QStringLiteral("one"));
        QCOMPARE(readFile(home + QStringLiteral("/.local/lib/fugue/lib/libfake.so")), QByteArray("lib one"));
        QCOMPARE(readFile(unit), unitBefore);
        QVERIFY(!QFileInfo::exists(bin + QStringLiteral(".prev")));
        // And the same upgrade without the failure goes through, keeping what it replaced.
        QVERIFY2(pair(shell, optionsFor(home, QStringLiteral("roll"))).ok, "upgrade");
        QCOMPARE(run(bin), QStringLiteral("two"));
        QCOMPARE(run(bin + QStringLiteral(".prev")), QStringLiteral("one"));
        QCOMPARE(readFile(home + QStringLiteral("/.local/lib/fugue/lib/libfake.so")), QByteArray("lib two"));
        QCOMPARE(readFile(home + QStringLiteral("/.local/lib/fugue/lib.prev/libfake.so")), QByteArray("lib one"));
    }

    void aFailedUpgradeOfAnSshHostRestoresExactlyThisRunsPreviousHelper() {
        const QString home = newHost(QStringLiteral("upssh"));
        ScratchShell shell(home, m_bin);
        const QString bin = home + QStringLiteral("/.local/lib/fugue/fugue-helper-cuda");
        const auto opts = [&] { PairOptions o = optionsFor(home, QStringLiteral("up-ssh")); o.ssh = true; return o; };
        makeRelease(QStringLiteral("one"));
        QVERIFY2(pair(shell, opts()).ok, "first");
        makeRelease(QStringLiteral("two"));
        QVERIFY2(pair(shell, opts()).ok, "second"); // leaves .prev = one
        makeRelease(QStringLiteral("three"));
        shell.failSwitch = true;
        QVERIFY(!pair(shell, opts()).ok);
        QCOMPARE(run(bin), QStringLiteral("two")); // what was live when this run began, not the .prev of the run before
        QCOMPARE(readFile(home + QStringLiteral("/.local/lib/fugue/lib/libfake.so")), QByteArray("lib two"));
    }

    void sshDroppedBeforeTheSwitchChangesNothingAndAStalePrevIsNotRestored_data() {
        QTest::addColumn<bool>("ssh");
        QTest::newRow("paired host") << false;
        QTest::newRow("ssh host") << true;
    }

    void sshDroppedBeforeTheSwitchChangesNothingAndAStalePrevIsNotRestored() {
        QFETCH(bool, ssh);
        const QString home = newHost(ssh ? QStringLiteral("dropssh") : QStringLiteral("droppair"));
        ScratchShell shell(home, m_bin);
        const QString bin = home + QStringLiteral("/.local/lib/fugue/fugue-helper-cuda");
        const auto opts = [&]() { PairOptions o = optionsFor(home, ssh ? QStringLiteral("drop-ssh") : QStringLiteral("drop-pair")); o.ssh = ssh; return o; };
        // A fresh host: nothing was there, nothing is there after.
        makeRelease(QStringLiteral("one"));
        shell.dropSwitch = true;
        QVERIFY(!pair(shell, opts()).ok);
        QVERIFY(!QFileInfo::exists(bin));
        shell.dropSwitch = false;
        QVERIFY2(pair(shell, opts()).ok, "install");
        // An upgrade with a stale .prev from an earlier pairing: ssh drops before the switch. The live helper stays, the stale one is not put back.
        writeFile(bin + QStringLiteral(".prev"), "#!/bin/sh\necho zero\n", QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        makeRelease(QStringLiteral("two"));
        shell.dropSwitch = true;
        const PairOutcome outcome = pair(shell, opts());
        QVERIFY(!outcome.ok);
        QVERIFY(!outcome.rolledBack);
        QCOMPARE(run(bin), QStringLiteral("one"));
        QCOMPARE(run(bin + QStringLiteral(".prev")), QStringLiteral("zero"));
        QCOMPARE(readFile(home + QStringLiteral("/.local/lib/fugue/lib/libfake.so")), QByteArray("lib one"));
    }

    void aProcessRunningTheInstalledHelperIsFoundOnTheHost() {
        const QString home = newHost(QStringLiteral("procs"));
        ScratchShell shell(home, m_bin);
        shell.scanProcesses = true;
        const QString bin = home + QStringLiteral("/.local/lib/fugue/fugue-helper-cuda");
        writeFile(bin, "#!/bin/sh\nexec sleep 30\n", QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        QVERIFY(detectRemote(shell, {})->running.isEmpty());
        QProcess helper; // exec's sleep: /proc/<pid>/exe is sleep, so run a copy of it under the helper's name
        QVERIFY(QFile::remove(bin));
        QVERIFY(QFile::copy(QStandardPaths::findExecutable(QStringLiteral("sleep")), bin));
        QFile::setPermissions(bin, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        helper.start(bin, {QStringLiteral("30")});
        QVERIFY(helper.waitForStarted());
        const Result<RemoteState> state = detectRemote(shell, {});
        helper.kill();
        helper.waitForFinished();
        QVERIFY(state);
        QCOMPARE(state->running, QStringList{QStringLiteral("cuda")});
    }

    void anSshEntrysHandEditedHelperPathIsKeptAndSaid() {
        const QString home = newHost(QStringLiteral("keeps"));
        ScratchShell shell(home, m_bin);
        writeFile(m_providers, QJsonDocument(QJsonObject{{"providers", QJsonArray{QJsonObject{{"name", "keeps"}, {"type", "ssh"}, {"address", "ssh://keeps"},
                                                                                  {"helper", "/opt/mine/helper"}, {"jump", "bastion"}}}}}).toJson());
        makeRelease(QStringLiteral("one"));
        PairOptions o = optionsFor(home, QStringLiteral("keeps"));
        o.ssh = true;
        o.host = QStringLiteral("keeps");
        const PairOutcome outcome = pair(shell, o);
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        QCOMPARE(outcome.notes.size(), 1);
        QVERIFY(outcome.notes.first().contains(QStringLiteral("/opt/mine/helper")));
        for (const ProviderInstance &each : savedProviders())
            if (each.name == QLatin1String("keeps")) {
                QCOMPARE(each.settings.value("helper").toString(), QStringLiteral("/opt/mine/helper"));
                QCOMPARE(each.settings.value("jump").toString(), QStringLiteral("bastion"));
            }
    }

    void aFailureInsideTheSwitchRestoresOnlyWhatThisRunSaved() {
        const QString home = newHost(QStringLiteral("three"));
        ScratchShell shell(home, m_bin);
        const QString bin = home + QStringLiteral("/.local/lib/fugue/fugue-helper-cuda");
        const QString unit = home + QStringLiteral("/.config/systemd/user/fugue-helper.service");
        makeRelease(QStringLiteral("one"));
        QVERIFY2(pair(shell, optionsFor(home, QStringLiteral("three"))).ok, "first");
        makeRelease(QStringLiteral("two"));
        QVERIFY2(pair(shell, optionsFor(home, QStringLiteral("three"))).ok, "second"); // leaves .prev files that hold "one"
        QCOMPARE(run(bin + QStringLiteral(".prev")), QStringLiteral("one"));
        const QByteArray unitBefore = readFile(unit);
        makeRelease(QStringLiteral("three"));
        shell.failSwitch = true;
        const PairOutcome outcome = pair(shell, [&] { PairOptions o = optionsFor(home, QStringLiteral("three")); o.port = 9555; return o; }());
        QVERIFY(!outcome.ok);
        QVERIFY(outcome.rolledBack);
        QCOMPARE(run(bin), QStringLiteral("two")); // not the stale "one"
        QCOMPARE(readFile(home + QStringLiteral("/.local/lib/fugue/lib/libfake.so")), QByteArray("lib two"));
        QCOMPARE(readFile(unit), unitBefore);
    }

    void theEntryIsWrittenOnlyAfterTheHelperAnswersAndTheRollbackCanBeDeclined() {
        const QString home = newHost(QStringLiteral("verify"));
        ScratchShell shell(home, m_bin);
        const QString bin = home + QStringLiteral("/.local/lib/fugue/fugue-helper-cuda");
        makeRelease(QStringLiteral("one"));
        PairCallbacks answers;
        answers.verify = [](const ProviderInstance &) { return Errors(); };
        const auto go = [&](const PairOptions &opts, const PairCallbacks &callbacks) {
            const Result<RemoteState> state = detectRemote(shell, opts.models);
            return runPairing(planPairing(opts, *state), shell, m_providers, callbacks);
        };
        QVERIFY(go(optionsFor(home, QStringLiteral("verify")), answers).ok);
        const auto entry = [&] {
            for (const ProviderInstance &each : savedProviders())
                if (each.name == QLatin1String("verify"))
                    return each;
            return ProviderInstance();
        };
        const QString before = entry().address;
        QVERIFY(!before.isEmpty());
        makeRelease(QStringLiteral("two"));
        PairOptions upgrade = optionsFor(home, QStringLiteral("verify"));
        upgrade.port = 9444;
        PairCallbacks silent;
        silent.verify = [](const ProviderInstance &) { return Errors{makeError(QStringLiteral("provider_unreachable"), QStringLiteral("no answer"))}; };
        // Declined: the new helper stays, the entry here is not written.
        silent.confirmRollback = [] { return false; };
        PairOutcome outcome = go(upgrade, silent);
        QVERIFY(!outcome.ok && !outcome.rolledBack);
        QCOMPARE(entry().address, before);
        QCOMPARE(run(bin), QStringLiteral("two"));
        // Agreed (or no terminal): the previous helper is back and the entry is still the old one.
        makeRelease(QStringLiteral("three"));
        silent.confirmRollback = nullptr;
        upgrade.assetSha256 = optionsFor(home, QStringLiteral("verify")).assetSha256; // the new asset's checksum
        outcome = go(upgrade, silent);
        QVERIFY(!outcome.ok && outcome.rolledBack);
        QCOMPARE(entry().address, before);
        QCOMPARE(run(bin), QStringLiteral("two"));
        QVERIFY(hasCode(outcome.errors, QStringLiteral("provider_unreachable"), QStringLiteral("no answer")));
    }

    void aStopAfterTheSwitchPutsTheHostBack() {
        const QString home = newHost(QStringLiteral("stop"));
        ScratchShell shell(home, m_bin);
        const QString bin = home + QStringLiteral("/.local/lib/fugue/fugue-helper-cuda");
        makeRelease(QStringLiteral("one"));
        QVERIFY(pair(shell, optionsFor(home, QStringLiteral("stop"))).ok);
        makeRelease(QStringLiteral("two"));
        const PairOptions opts = optionsFor(home, QStringLiteral("stop"));
        const PairPlan plan = planPairing(opts, *detectRemote(shell, opts.models));
        bool stop = false;
        PairCallbacks callbacks;
        callbacks.stepDone = [&](int index, const PairStep &, bool) { stop = stop || index == plan.rollbackFrom; };
        callbacks.cancelled = [&] { return stop; };
        const PairOutcome outcome = runPairing(plan, shell, m_providers, callbacks);
        QVERIFY(!outcome.ok && outcome.rolledBack);
        QVERIFY(hasCode(outcome.errors, QStringLiteral("cancelled")));
        QCOMPARE(run(bin), QStringLiteral("one"));
    }

    void aFirstInstallThatDoesNotStartHasNothingToGoBackTo() {
        const QString home = newHost(QStringLiteral("first"));
        ScratchShell shell(home, m_bin);
        makeRelease(QStringLiteral("one"));
        writeFile(home + QStringLiteral("/fail-restart"), "");
        const PairOutcome outcome = pair(shell, optionsFor(home, QStringLiteral("first")));
        QVERIFY(!outcome.ok);
        QVERIFY(!outcome.rolledBack);
        QVERIFY(hasCode(outcome.errors, QStringLiteral("setup_failed"), QStringLiteral("Enable and start")));
        for (const ProviderInstance &each : savedProviders())
            QVERIFY(each.name != QLatin1String("first")); // not added: the helper never ran
        // The unit that was started is stopped and disabled again.
        QVERIFY(QString::fromUtf8(readFile(home + QStringLiteral("/systemctl.log"))).contains(QStringLiteral("disable --now fugue-helper.service")));
    }

    void aKeyThatIsNotHexIsRefusedAndAHandMadeOneIsKept() {
        const QString home = newHost(QStringLiteral("keys"));
        ScratchShell shell(home, m_bin);
        makeRelease(QStringLiteral("one"));
        const QString keyPath = home + QStringLiteral("/.config/fugue/helper.key");
        writeFile(keyPath, "not a hex key at all, with spaces\n", QFile::ReadOwner | QFile::WriteOwner);
        PairOutcome outcome = pair(shell, optionsFor(home, QStringLiteral("keys")));
        QVERIFY(!outcome.ok);
        QVERIFY(hasCode(outcome.errors, QStringLiteral("setup_failed"), QStringLiteral("hex")));
        const QByteArray mine(64, 'c');
        writeFile(keyPath, mine + "\n", QFile::ReadOwner | QFile::WriteOwner);
        outcome = pair(shell, optionsFor(home, QStringLiteral("keys")));
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        QCOMPARE(outcome.provider.key.toUtf8(), mine);
    }

    void aReleaseWithTheWrongChecksumInstallsNothingEvenWhenTheFileIsGood() {
        const QString home = newHost(QStringLiteral("sum"));
        ScratchShell shell(home, m_bin);
        makeRelease(QStringLiteral("one"));
        PairOptions opts = optionsFor(home, QStringLiteral("sum"));
        opts.assetSha256.insert(helperAssetName() + QStringLiteral(".tar.zst"), QString(64, QLatin1Char('1')));
        const PairOutcome outcome = pair(shell, opts);
        QVERIFY(!outcome.ok);
        QVERIFY(hasCode(outcome.errors, QStringLiteral("setup_failed"), QStringLiteral("sha256")));
        QVERIFY(!QFileInfo::exists(home + QStringLiteral("/.local/lib/fugue/fugue-helper-cuda")));
        QVERIFY(!QFileInfo::exists(home + QStringLiteral("/.config/systemd/user/fugue-helper.service")));
    }

    void buildSendsWhatIsCommittedNotTheWorkingTree() {
        const QString repo = m_dir.path() + QStringLiteral("/repo");
        writeFile(repo + QStringLiteral("/helper/CMakeLists.txt"), "project(x)\n");
        writeFile(repo + QStringLiteral("/helper/MARK"), "committed\n");
        writeOnnxPins(repo);
        writeFile(repo + QStringLiteral("/bin/build-helper"),
                  "#!/bin/sh\nmkdir -p build-helper-$1 && printf '#!/bin/sh\\necho %s\\n' \"$(cat helper/MARK)\" > build-helper-$1/fugue-helper-$1 && chmod +x build-helper-$1/fugue-helper-$1\n",
                  QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        for (const QStringList &args : {QStringList{"init", "-q"}, QStringList{"add", "-A"},
                                        QStringList{"-c", "user.name=t", "-c", "user.email=t@t", "commit", "-q", "-m", "x"}}) {
            QProcess git;
            git.setWorkingDirectory(repo);
            git.start(QStringLiteral("git"), args);
            QVERIFY(git.waitForFinished(20000) && git.exitCode() == 0);
        }
        writeFile(repo + QStringLiteral("/helper/MARK"), "uncommitted\n"); // changed after the commit
        const QString home = newHost(QStringLiteral("git"));
        ScratchShell shell(home, m_bin);
        PairOptions opts = optionsFor(home, QStringLiteral("git"));
        opts.source = PairOptions::Source::Build;
        opts.sourceRoot = repo;
        opts.sourceIsGit = true;
        opts.sourceDirty = false; // as the caller found it with the changed file left out of the question
        const PairOutcome outcome = pair(shell, opts);
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        QCOMPARE(run(home + QStringLiteral("/.local/lib/fugue/fugue-helper-cuda")), QStringLiteral("committed"));
    }

    void buildRefusesABundleFileWhoseSha256IsNotThePin() {
        const QString checkout = m_dir.path() + QStringLiteral("/checkout-bad-pin");
        QVERIFY(QDir().mkpath(checkout + QStringLiteral("/bin")));
        QVERIFY(QFile::copy(m_source + QStringLiteral("/bin/build-helper"), checkout + QStringLiteral("/bin/build-helper")));
        writeFile(checkout + QStringLiteral("/helper/CMakeLists.txt"), "project(x)\n");
        writeOnnxPins(checkout, true);
        const QString home = newHost(QStringLiteral("bad-pin"));
        ScratchShell shell(home, m_bin);
        PairOptions opts = optionsFor(home, QStringLiteral("bad-pin"));
        opts.source = PairOptions::Source::Build;
        opts.sourceRoot = checkout;
        opts.allowDirty = true;
        const PairOutcome outcome = pair(shell, opts);
        QVERIFY(!outcome.ok);
        QVERIFY(hasCode(outcome.errors, QStringLiteral("setup_failed"), QStringLiteral("sha256")));
        QVERIFY(!QFileInfo::exists(home + QStringLiteral("/.local/lib/fugue/fugue-helper-cuda")));
        QVERIFY(!QFileInfo::exists(home + QStringLiteral("/.cache/fugue-pair/build/build-helper-cuda"))); // stopped before the build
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
