// Keeping managed hosts up to date (engine/helper_update.h): which entries are managed, when an update is offered, where it comes from
// (a release, or helper-main whose pins match), and the update itself on a fake host from a fake GitHub on loopback: `fugue pair
// --from-main`'s path, then an update whose new helper does not answer and is put back. No ssh, no real GitHub, a test key.

#include <QJsonArray>
#include <QTemporaryDir>
#include <QUuid>
#include <QtTest>

#include "engine/helper_update.h"
#include "engine/providers_file.h"
#include "pairing_fakes.h"

using namespace fugue;
using fugue_test::FakeGitHub;
using fugue_test::ScratchShell;
using fugue_test::TestSigner;
using fugue_test::helperAssetName;
using fugue_test::helperTarball;
using fugue_test::sumLine;

namespace {

const EnginePins kPins{QString(40, QLatin1Char('f')), QString(40, QLatin1Char('9'))};

ProviderInstance paired(const QString &name, bool managed) {
    ProviderInstance instance;
    instance.name = name;
    instance.type = QStringLiteral("fugue-helper");
    instance.address = QStringLiteral("http://100.64.0.9:8765");
    if (managed)
        instance.settings.insert(QStringLiteral("managed"), QJsonObject{{"by", "fugue pair"}, {"host", "gx10"}});
    return instance;
}

Description built(const QString &fork, const QString &ggml) {
    Description description;
    description.engineFork = fork;
    description.engineGgml = ggml;
    return description;
}

QByteArray manifestFor(const EnginePins &pins) {
    return fugue_test::manifestJson(QString(40, QLatin1Char('c')), pins.fork, pins.ggml);
}

} // namespace

class TestHelperUpdate : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    QString m_home, m_bin, m_providers;
    std::unique_ptr<TestSigner> m_signer;

    // Publishes a helper-main build on `github` whose program prints `version`, signed with the test key.
    void publishMain(FakeGitHub &github, const QString &version, const EnginePins &pins = kPins) {
        const QString tag = QStringLiteral("helper-main");
        const QString asset = helperAssetName() + QStringLiteral(".tar.zst");
        const QByteArray tarball = helperTarball(m_dir.path(), version), manifest = manifestFor(pins);
        const QByteArray sums = sumLine(tarball, asset) + sumLine(manifest, QStringLiteral("helper-main.json"));
        github.put(tag, asset, tarball);
        github.put(tag, QStringLiteral("helper-main.json"), manifest);
        github.put(tag, QStringLiteral("SHA256SUMS"), sums);
        github.put(tag, QStringLiteral("SHA256SUMS.sig"), m_signer->sign(sums, tag));
    }

    QString hostProgramSays() const {
        QProcess program;
        program.start(m_home + QStringLiteral("/.local/lib/fugue/fugue-helper-cuda"), QStringList());
        program.waitForFinished();
        return QString::fromUtf8(program.readAllStandardOutput()).trimmed();
    }

    ProviderInstance savedEntry() const {
        const Result<QList<ProviderInstance>> loaded = loadProviderInstances(m_providers);
        if (loaded)
            for (const ProviderInstance &each : loaded.value())
                if (each.type == QLatin1String("fugue-helper") && each.name == QLatin1String("gx10"))
                    return each;
        return {};
    }

private slots:
    void initTestCase() {
        QVERIFY(m_dir.isValid());
        m_home = m_dir.path() + QStringLiteral("/host");
        m_bin = m_dir.path() + QStringLiteral("/fakebin");
        m_providers = m_dir.path() + QStringLiteral("/providers.json");
        QDir().mkpath(m_home + QStringLiteral("/models"));
        fugue_test::writeFakeHostTools(m_bin);
        m_signer = std::make_unique<TestSigner>(m_dir.path());
    }

    // --- what is managed, and when an update is offered ------------------------------------------------

    void onlyAnEntryFuguePairMadeIsManaged() {
        QVERIFY(!managedHost(paired(QStringLiteral("a"), false)));
        const std::optional<ManagedHost> managed = managedHost(paired(QStringLiteral("a"), true));
        QVERIFY(managed && managed->host == QLatin1String("gx10") && !managed->ssh);
        ProviderInstance other = paired(QStringLiteral("a"), true);
        other.settings.insert(QStringLiteral("managed"), QJsonObject{{"by", "me"}, {"host", "gx10"}});
        QVERIFY(!managedHost(other));
        other.settings.insert(QStringLiteral("managed"), QJsonObject{{"by", "fugue pair"}, {"host", "-oProxyCommand=x"}});
        QVERIFY(!managedHost(other)); // a host ssh would take for an option is no mark
        ProviderInstance ssh = paired(QStringLiteral("s"), true);
        ssh.type = QStringLiteral("ssh");
        ssh.settings.insert(QStringLiteral("jump"), QStringLiteral("bastion"));
        QVERIFY(managedHost(ssh) && managedHost(ssh)->ssh && managedHost(ssh)->jump == QLatin1String("bastion"));
        ProviderInstance runpod = paired(QStringLiteral("r"), true);
        runpod.type = QStringLiteral("runpod");
        QVERIFY(!managedHost(runpod));
    }

    void anUpdateIsOfferedForAManagedHostOfAnotherBuildOnly() {
        const Description same = built(kPins.fork, kPins.ggml), otherFork = built(QString(40, QLatin1Char('1')), kPins.ggml),
                          otherGgml = built(kPins.fork, QString(40, QLatin1Char('2'))), none;
        QVERIFY(!helperUpdateOffer(paired(QStringLiteral("gx10"), true), &same, kPins).offered);
        QVERIFY(helperUpdateOffer(paired(QStringLiteral("gx10"), true), &otherFork, kPins).offered);
        QVERIFY(helperUpdateOffer(paired(QStringLiteral("gx10"), true), &otherGgml, kPins).reason.contains(QStringLiteral("ggml")));
        QVERIFY(helperUpdateOffer(paired(QStringLiteral("gx10"), true), &none, kPins).reason.contains(QStringLiteral("older than this Fugue")));
        // Same pins, but a CUDA helper older than the ONNX Runtime it carries (#1059): offered. One that says it has it, says it has none
        // (built on the host), or is not CUDA: not.
        Description cuda = same;
        cuda.engineBackend = QStringLiteral("cuda");
        const HelperUpdateOffer onnx = helperUpdateOffer(paired(QStringLiteral("gx10"), true), &cuda, kPins);
        QVERIFY(onnx.offered && onnx.reason.contains(QStringLiteral("ONNX nodes on the GPU")));
        for (const bool carries : {true, false}) {
            cuda.onnxRuntimeCuda = carries;
            QVERIFY(!helperUpdateOffer(paired(QStringLiteral("gx10"), true), &cuda, kPins).offered);
        }
        Description vulkan = same;
        vulkan.engineBackend = QStringLiteral("vulkan");
        QVERIFY(!helperUpdateOffer(paired(QStringLiteral("gx10"), true), &vulkan, kPins).offered);
        // Another build is updated on its own, unless the helper was built on the host (#1062): then it waits for the click and says why.
        // A mark from before its `source` counts as a release.
        QVERIFY(helperUpdateOffer(paired(QStringLiteral("gx10"), true), &otherFork, kPins).automatic);
        ProviderInstance own = paired(QStringLiteral("gx10"), true);
        own.settings.insert(QStringLiteral("managed"), QJsonObject{{"by", "fugue pair"}, {"host", "gx10"}, {"source", "build"}});
        QVERIFY(managedHost(own)->built && !managedHost(paired(QStringLiteral("gx10"), true))->built);
        const HelperUpdateOffer ownBuild = helperUpdateOffer(own, &otherFork, kPins);
        QVERIFY(ownBuild.offered && !ownBuild.automatic);
        QVERIFY2(ownBuild.reason.contains(QStringLiteral("built on the host")) && ownBuild.reason.contains(QStringLiteral("`fugue pair gx10 --build`")), qPrintable(ownBuild.reason));
        // Unmanaged: never, whatever it runs. Unknown (no answer yet) or turned off: nothing either.
        const HelperUpdateOffer hand = helperUpdateOffer(paired(QStringLiteral("box"), false), &otherFork, kPins);
        QVERIFY(!hand.offered && hand.reason.contains(QStringLiteral("not set up by `fugue pair`")));
        QVERIFY(!helperUpdateOffer(paired(QStringLiteral("gx10"), true), nullptr, kPins).offered);
        ProviderInstance off = paired(QStringLiteral("gx10"), true);
        off.enabled = false;
        QVERIFY(!helperUpdateOffer(off, &otherFork, kPins).offered);
        // The hints: the command for a managed host, by hand for the others.
        QVERIFY(helperUpdateHint(paired(QStringLiteral("gx10"), true)).contains(QStringLiteral("`fugue pair gx10`")));
        QVERIFY(helperUpdateHint(paired(QStringLiteral("box"), false)).contains(QStringLiteral("by hand")));
    }

    // What a host last said keeps its build, so Settings knows it without a connection; a memo from before builds were kept is unknown.
    void theLastAnswerKeepsTheBuild() {
        // A new name each run: the memo is in the test's state folder, which a rerun keeps.
        ProviderInstance host = paired(QStringLiteral("memo-") + QUuid::createUuid().toString(QUuid::Id128), true);
        QVERIFY(!rememberedPairedHelperBuild(host));
        Description said = built(kPins.fork, kPins.ggml);
        said.engine = QStringLiteral("sdcpp@memo");
        said.helperVersion = QStringLiteral("0.1.0");
        rememberPairedHelper(host, said);
        const std::optional<Description> back = rememberedPairedHelperBuild(host);
        QVERIFY(back && back->engineFork == kPins.fork && back->engineGgml == kPins.ggml && back->helperVersion == QLatin1String("0.1.0"));
        QCOMPARE(back->engine, QStringLiteral("sdcpp@memo")); // the id as it was made, not made again from the build
        // A CUDA helper that does not say onnxruntime_cuda stays one that does not: an update is offered from the memo alone.
        said.engineBackend = QStringLiteral("cuda");
        for (const bool carries : {false, true}) {
            if (carries)
                said.onnxRuntimeCuda = true;
            rememberPairedHelper(host, said);
            const std::optional<Description> memo = rememberedPairedHelperBuild(host);
            QVERIFY(memo && helperUpdateOffer(host, &*memo, kPins).offered != carries);
        }
        Description old;
        old.engine = QStringLiteral("sdcpp@memo");
        rememberPairedHelper(host, old); // a helper older than the handshake: known, and empty
        QVERIFY(rememberedPairedHelperBuild(host) && rememberedPairedHelperBuild(host)->engineFork.isEmpty());
    }

    void helperMainIsTakenOnlyWhenItsPinsMatchForAnUpdate() {
        FakeGitHub github;
        publishMain(github, QStringLiteral("main"));
        Result<SignedRelease> got = fetchHelperMain(kPins, true, m_signer->publicPem(), {}, github.base(QStringLiteral("helper-main")));
        QVERIFY2(got.ok(), qPrintable(got.error().message));
        QVERIFY(got.value().label.contains(QStringLiteral("cccccc")));
        const EnginePins other{QString(40, QLatin1Char('1')), kPins.ggml};
        got = fetchHelperMain(other, true, m_signer->publicPem(), {}, github.base(QStringLiteral("helper-main")));
        QVERIFY(!got.ok() && got.error().message.contains(QStringLiteral("this Fugue expects 1111111")));
        // --from-main asked for it: a warning beside the value.
        got = fetchHelperMain(other, false, m_signer->publicPem(), {}, github.base(QStringLiteral("helper-main")));
        QVERIFY(got.ok() && !got.warnings().isEmpty());
        // A release build takes its own release, not helper-main.
        github.put(QStringLiteral("v9"), QStringLiteral("SHA256SUMS"), "x");
        got = fetchHelperUpdateSource(QStringLiteral("v9"), kPins, m_signer->publicPem(), {}, github.base(QStringLiteral("helper-main")), github.base(QStringLiteral("v9")));
        QVERIFY(!got.ok() && got.error().message.contains(QStringLiteral("release v9")));
    }

    void anUpdateMustAnswerWithTheExpectedBuild() {
        QVERIFY(updatedBuildProblems(QStringLiteral("gx10"), built(kPins.fork, kPins.ggml), kPins).isEmpty());
        const Errors other = updatedBuildProblems(QStringLiteral("gx10"), built(QString(40, QLatin1Char('1')), kPins.ggml), kPins);
        QVERIFY(!other.isEmpty() && other.first().message.contains(QStringLiteral("1111111")));
        QVERIFY(!updatedBuildProblems(QStringLiteral("gx10"), Description(), kPins).isEmpty());
    }

    // --- the update on a fake host --------------------------------------------------------------------

    void fromMainInstallsThenAnUpdateThatDoesNotAnswerIsPutBack() {
        FakeGitHub github;
        publishMain(github, QStringLiteral("first"));
        const Result<SignedRelease> first = fetchHelperMain(kPins, true, m_signer->publicPem(), {}, github.base(QStringLiteral("helper-main")));
        QVERIFY2(first.ok(), qPrintable(first.error().message));
        // `fugue pair <host> --from-main`: the plan and the run of a release install from the verified sums.
        PairOptions options;
        options.host = QStringLiteral("gx10");
        options.models = {m_home + QStringLiteral("/models")};
        options.releaseBase = first.value().base;
        options.releaseLabel = first.value().label;
        options.assetSha256 = first.value().sha256;
        ScratchShell shell(m_home, m_bin);
        const Result<RemoteState> state = detectRemote(shell, options.models);
        QVERIFY(state.ok());
        const PairPlan plan = planPairing(options, state.value());
        QVERIFY2(plan.ok(), qPrintable(plan.problems.value(0).message));
        QVERIFY(plan.steps.at(1).title.contains(QStringLiteral("helper-main pre-release")));
        QVERIFY(plan.steps.at(1).command.contains(QStringLiteral("--proto '=http'"))); // loopback only, in a test
        PairCallbacks answers;
        answers.verify = [](const ProviderInstance &) { return Errors(); };
        PairOutcome outcome = runPairing(plan, shell, m_providers, answers);
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        QCOMPARE(hostProgramSays(), QStringLiteral("first"));
        ProviderInstance entry = savedEntry();
        QVERIFY(managedHost(entry).has_value());

        // An update from a newer helper-main build: the host runs it, the entry keeps its mark.
        publishMain(github, QStringLiteral("second"));
        Result<SignedRelease> second = fetchHelperMain(kPins, true, m_signer->publicPem(), {}, github.base(QStringLiteral("helper-main")));
        QVERIFY(second.ok());
        outcome = updateManagedHelper(entry, helperUpdateOptions(entry, *managedHost(entry), second.value()), shell, m_providers, answers);
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        QCOMPARE(hostProgramSays(), QStringLiteral("second"));
        entry = savedEntry();
        QVERIFY(managedHost(entry).has_value());

        // The next one does not answer: it is put back without asking, and the entry is unchanged.
        publishMain(github, QStringLiteral("third"));
        second = fetchHelperMain(kPins, true, m_signer->publicPem(), {}, github.base(QStringLiteral("helper-main")));
        PairCallbacks silent;
        silent.verify = [](const ProviderInstance &) { return Errors{makeError(QStringLiteral("provider_unreachable"), QStringLiteral("no answer"))}; };
        silent.confirmRollback = [] { return false; }; // never asked on an update
        outcome = updateManagedHelper(entry, helperUpdateOptions(entry, *managedHost(entry), second.value()), shell, m_providers, silent);
        QVERIFY(!outcome.ok);
        QVERIFY(outcome.rolledBack);
        QCOMPARE(hostProgramSays(), QStringLiteral("second"));

        // A unit with arguments the rewrite would drop needs a person: nothing changes.
        const QString unitPath = m_home + QStringLiteral("/.config/systemd/user/fugue-helper.service");
        const QByteArray unit = fugue_test::readAll(unitPath);
        QByteArray extra = unit;
        extra.replace("--models", "--weird-flag --models");
        fugue_test::writeExecutable(unitPath, extra);
        outcome = updateManagedHelper(entry, helperUpdateOptions(entry, *managedHost(entry), second.value()), shell, m_providers, answers);
        QVERIFY(!outcome.ok);
        QCOMPARE(outcome.errors.value(0).code, QStringLiteral("needs_confirmation"));
        QCOMPARE(hostProgramSays(), QStringLiteral("second"));
        fugue_test::writeExecutable(unitPath, unit);

        // An address the person edited here is never undone by an update: it is refused, the host and the entry unchanged.
        {
            QList<ProviderInstance> all = loadProviderInstances(m_providers).value();
            for (ProviderInstance &each : all)
                if (each.name == entry.name)
                    each.address = QStringLiteral("http://100.64.0.77:9000");
            QVERIFY(saveProviderInstances(m_providers, all).isEmpty());
            const ProviderInstance edited = savedEntry();
            outcome = updateManagedHelper(edited, helperUpdateOptions(edited, *managedHost(edited), second.value()), shell, m_providers, answers);
            QVERIFY(!outcome.ok);
            QVERIFY2(outcome.errors.value(0).message.contains(QStringLiteral("was changed after")), qPrintable(outcome.errors.value(0).message));
            QCOMPARE(savedEntry().address, QStringLiteral("http://100.64.0.77:9000"));
            for (ProviderInstance &each : all)
                if (each.name == entry.name)
                    each.address = entry.address;
            QVERIFY(saveProviderInstances(m_providers, all).isEmpty());
        }

        // Another pairing or update of the host holds its lock: refused before the host is read.
        {
            const PairHostLock other(QStringLiteral("gx10"));
            QVERIFY(other.locked());
            const int before = shell.seen.size();
            outcome = updateManagedHelper(entry, helperUpdateOptions(entry, *managedHost(entry), second.value()), shell, m_providers, answers);
            QCOMPARE(outcome.errors.value(0).code, QStringLiteral("host_busy"));
            QCOMPARE(shell.seen.size(), before);
        }

        // A tarball swapped on GitHub after signing: the host's check against the signed line refuses it before the switch.
        github.put(QStringLiteral("helper-main"), helperAssetName() + QStringLiteral(".tar.zst"), helperTarball(m_dir.path(), QStringLiteral("evil")));
        outcome = updateManagedHelper(entry, helperUpdateOptions(entry, *managedHost(entry), second.value()), shell, m_providers, answers);
        QVERIFY(!outcome.ok);
        QCOMPARE(hostProgramSays(), QStringLiteral("second"));
    }

    // --- a RunPod pod's install (podInstallOptions, runPodInstall) -------------------------------------

    void aPodInstallIsASshReleaseInstallInThePodsLayout() {
        SignedRelease source;
        source.base = QStringLiteral("file:///release");
        source.label = QStringLiteral("release v1");
        // A pod is x86_64 whatever machine the client runs on: its asset, not this machine's (helperAssetName).
        source.sha256.insert(QStringLiteral("fugue-helper-cuda-x86_64-linux.tar.zst"), QString(64, QLatin1Char('a')));
        RunPodState pod;
        pod.podId = QStringLiteral("p1");
        const PairOptions plain = podInstallOptions(pod, source);
        QVERIFY(plain.ssh && plain.source == PairOptions::Source::Release && !plain.remove && !plain.uninstall);
        QCOMPARE(plain.releaseBase, source.base);
        QCOMPARE(plain.assetSha256, source.sha256);
        QVERIFY(plain.libDir.isEmpty()); // the default folder
        QCOMPARE(plain.models, QStringList{QStringLiteral("~/fugue/models")});
        QCOMPARE(plain.cache, QStringLiteral("~/fugue/cache"));
        pod.volumeId = QStringLiteral("vol");
        const PairOptions volume = podInstallOptions(pod, source);
        QCOMPARE(volume.libDir, QStringLiteral("/workspace/fugue/lib"));
        QCOMPARE(volume.models, QStringList{QStringLiteral("/workspace/models")});
        QCOMPARE(volume.cache, QStringLiteral("/workspace/cache"));
        // Its plan has no save step and the program goes where the options say.
        RemoteState host;
        host.home = QStringLiteral("/root");
        host.arch = QStringLiteral("x86_64");
        host.os = QStringLiteral("Linux");
        host.nvidia = host.curl = host.zstd = host.tar = true;
        const PairPlan plan = planPairing(volume, host);
        QVERIFY2(plan.ok(), qPrintable(plan.problems.value(0).message));
        QVERIFY(std::any_of(plan.steps.cbegin(), plan.steps.cend(), [](const PairStep &step) { return step.command.contains(QStringLiteral("'/workspace/fugue/lib/.stage'")); }));
        QVERIFY(detectionScript().contains(QStringLiteral("$HOME/.local/lib/fugue/fugue-helper-$b")));
        const QString custom = detectionScript(QStringLiteral("/workspace/fugue/lib"));
        QCOMPARE(custom.count(QStringLiteral("'/workspace/fugue/lib'\"/fugue-helper-$b\"")), 2); // both loops
        QVERIFY(!custom.contains(QStringLiteral(".local/lib/fugue")));
        QVERIFY(plan.provider.settings.value(QStringLiteral("helper")).toString().startsWith(QStringLiteral("/workspace/fugue/lib/")));
        PairOptions bad = volume;
        bad.libDir = QStringLiteral("relative/lib");
        QVERIFY(!planPairing(bad, host).ok());
    }

    void aPodInstallRunsWithoutAProviderAndChecksTheBuildOrPutsItBack() {
        FakeGitHub github;
        publishMain(github, QStringLiteral("pod-one"));
        const Result<SignedRelease> one = fetchHelperMain(kPins, true, m_signer->publicPem(), {}, github.base(QStringLiteral("helper-main")));
        QVERIFY(one.ok());
        const QString podHome = m_dir.path() + QStringLiteral("/pod");
        QDir().mkpath(podHome);
        const QString libDir = m_dir.path() + QStringLiteral("/volume/fugue/lib");
        RunPodState pod;
        pod.podId = QStringLiteral("p1");
        pod.volumeId = QStringLiteral("vol");
        PairOptions options = podInstallOptions(pod, one.value());
        options.libDir = libDir; // /workspace cannot be written by a test
        options.models = {m_dir.path() + QStringLiteral("/volume/models")};
        options.cache = m_dir.path() + QStringLiteral("/volume/cache");
        QDir().mkpath(options.models.first());
        ScratchShell shell(podHome, m_bin);
        const auto programSays = [&] {
            QProcess program;
            program.start(libDir + QStringLiteral("/fugue-helper-cuda"), QStringList());
            program.waitForFinished();
            return QString::fromUtf8(program.readAllStandardOutput()).trimmed();
        };
        const auto answers = [](const Description &described) { return [described](const ProviderInstance &) { return Result<Description>(described); }; };

        // A first install: in the chosen folder, not the default one, with no providers.json written.
        QString helperSeen;
        PodDescribe good = [&](const ProviderInstance &candidate) {
            helperSeen = candidate.settings.value(QStringLiteral("helper")).toString();
            return Result<Description>(built(kPins.fork, kPins.ggml));
        };
        PairOutcome outcome = runPodInstall(pod.podId, options, shell, good, kPins);
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        QCOMPARE(programSays(), QStringLiteral("pod-one"));
        QCOMPARE(helperSeen, libDir + QStringLiteral("/fugue-helper-cuda"));
        QVERIFY(!QFileInfo::exists(podHome + QStringLiteral("/.local/lib/fugue/fugue-helper-cuda")));
        QVERIFY(QDir(libDir).entryList({QStringLiteral(".switch-*")}, QDir::Files | QDir::Hidden).isEmpty()); // the marker is gone

        // The next run finds it in that folder: an upgrade. A helper of another build is put back, and the first one runs again.
        publishMain(github, QStringLiteral("pod-two"));
        const Result<SignedRelease> two = fetchHelperMain(kPins, true, m_signer->publicPem(), {}, github.base(QStringLiteral("helper-main")));
        QVERIFY(two.ok());
        PairOptions again = podInstallOptions(pod, two.value());
        again.libDir = options.libDir;
        again.models = options.models;
        again.cache = options.cache;
        outcome = runPodInstall(pod.podId, again, shell, answers(built(QString(40, QLatin1Char('1')), kPins.ggml)), kPins);
        QVERIFY(!outcome.ok);
        QVERIFY(outcome.rolledBack);
        QVERIFY2(outcome.errors.value(0).message.contains(QStringLiteral("1111111")), qPrintable(outcome.errors.value(0).message));
        QCOMPARE(programSays(), QStringLiteral("pod-one"));
        outcome = runPodInstall(pod.podId, again, shell, good, kPins);
        QVERIFY2(outcome.ok, qPrintable(outcome.errors.value(0).message));
        QCOMPARE(programSays(), QStringLiteral("pod-two"));

        // A first install whose helper does not answer is removed again (nothing was there to put back).
        QDir(libDir).removeRecursively();
        outcome = runPodInstall(pod.podId, again, shell, [](const ProviderInstance &) { return Result<Description>(makeError(QStringLiteral("provider_unreachable"), QStringLiteral("no answer"))); }, kPins);
        QVERIFY(!outcome.ok);
        QVERIFY(!QFileInfo::exists(libDir + QStringLiteral("/fugue-helper-cuda")));

        // Refused before anything is read: a build, a plan with no ssh, and a pod another install holds.
        PairOptions build = again;
        build.source = PairOptions::Source::Build;
        const int before = shell.seen.size();
        QCOMPARE(runPodInstall(pod.podId, build, shell, good, kPins).errors.value(0).code, QStringLiteral("usage"));
        build = again;
        build.ssh = false;
        QCOMPARE(runPodInstall(pod.podId, build, shell, good, kPins).errors.value(0).code, QStringLiteral("usage"));
        {
            const PairHostLock other(QStringLiteral("runpod-p1"));
            QVERIFY(other.locked());
            QCOMPARE(runPodInstall(pod.podId, again, shell, good, kPins).errors.value(0).code, QStringLiteral("host_busy"));
        }
        QCOMPARE(shell.seen.size(), before);

        // A pod whose driver is too old for CUDA 13.0 is refused after the read (the start then ends it): never given the Vulkan helper.
        const QString oldDriver = m_dir.path() + QStringLiteral("/old-driver");
        QDir().mkpath(oldDriver);
        QFile smi(oldDriver + QStringLiteral("/nvidia-smi"));
        QVERIFY(smi.open(QIODevice::WriteOnly));
        smi.write("#!/bin/sh\ncase \"$*\" in *driver_version*) echo 570.86.16 ;; *query-gpu*) echo 'Fake GPU 1' ;; esac\n");
        smi.close();
        smi.setPermissions(smi.permissions() | QFileDevice::ExeOwner);
        ScratchShell old(podHome, oldDriver + QLatin1Char(':') + m_bin);
        outcome = runPodInstall(pod.podId, again, old, good, kPins);
        QVERIFY(!outcome.ok);
        QVERIFY2(outcome.errors.value(0).message.contains(QStringLiteral("driver is 570")), qPrintable(outcome.errors.value(0).message));
        QVERIFY(QDir(libDir).entryList({QStringLiteral("fugue-helper-*")}, QDir::Files).isEmpty()); // nothing installed
    }
};

QTEST_GUILESS_MAIN(TestHelperUpdate)
#include "test_helper_update.moc"
