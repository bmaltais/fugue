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
};

QTEST_GUILESS_MAIN(TestHelperUpdate)
#include "test_helper_update.moc"
