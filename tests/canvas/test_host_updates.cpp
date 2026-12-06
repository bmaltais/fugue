// Settings' "Update <host>" and update_hosts (settings/host_updates.h): offers only for a managed host of another build, the automatic
// update with its rollback when the new helper does not answer (tried once per host and build), and the click that then succeeds. The
// host is a scratch HOME, GitHub a loopback fake, the key a test key; no ssh is started.

#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include "pairing_fakes.h"
#include "engine/providers_file.h"
#include "engine/ssh_session.h"
#include "settings/host_updates.h"

using namespace fugue;
using fugue_test::FakeGitHub;
using fugue_test::ScratchShell;
using fugue_test::TestSigner;
using fugue_test::helperAssetName;
using fugue_test::helperTarball;
using fugue_test::sumLine;

namespace {
const EnginePins kPins{QString(40, QLatin1Char('f')), QString(40, QLatin1Char('9'))};
}

class TestHostUpdates : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    QString m_home, m_bin, m_providers;
    std::unique_ptr<TestSigner> m_signer;
    std::unique_ptr<FakeGitHub> m_github;

    void publish(const QString &version) {
        const QString tag = QStringLiteral("helper-main");
        const QString asset = helperAssetName() + QStringLiteral(".tar.zst");
        const QByteArray tarball = helperTarball(m_dir.path(), version);
        const QByteArray manifest = fugue_test::manifestJson(QString(40, QLatin1Char('c')), kPins.fork, kPins.ggml);
        const QByteArray sums = sumLine(tarball, asset) + sumLine(manifest, QStringLiteral("helper-main.json"));
        m_github->put(tag, asset, tarball);
        m_github->put(tag, QStringLiteral("helper-main.json"), manifest);
        m_github->put(tag, QStringLiteral("SHA256SUMS"), sums);
        m_github->put(tag, QStringLiteral("SHA256SUMS.sig"), m_signer->sign(sums, tag));
    }

    QString hostProgramSays() const {
        QProcess program;
        program.start(m_home + QStringLiteral("/.local/lib/fugue/fugue-helper-cuda"), QStringList());
        program.waitForFinished();
        return QString::fromUtf8(program.readAllStandardOutput()).trimmed();
    }

    QList<ProviderInstance> entries() const {
        const Result<QList<ProviderInstance>> loaded = loadProviderInstances(m_providers);
        return loaded ? loaded.value() : QList<ProviderInstance>();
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
        m_github = std::make_unique<FakeGitHub>();
        // `fugue pair gx10` made the entry (managed) and installed "old"; a hand-made entry sits beside it.
        publish(QStringLiteral("old"));
        const Result<SignedRelease> source = fetchHelperMain(kPins, true, m_signer->publicPem(), {}, m_github->base(QStringLiteral("helper-main")));
        QVERIFY(source.ok());
        PairOptions options;
        options.host = QStringLiteral("gx10");
        options.models = {m_home + QStringLiteral("/models")};
        options.releaseBase = source.value().base;
        options.assetSha256 = source.value().sha256;
        ScratchShell shell(m_home, m_bin);
        const PairPlan plan = planPairing(options, detectRemote(shell, options.models).value());
        QVERIFY(plan.ok());
        QVERIFY(runPairing(plan, shell, m_providers).ok);
        QList<ProviderInstance> all = entries();
        ProviderInstance hand;
        hand.name = QStringLiteral("box");
        hand.type = QStringLiteral("fugue-helper");
        hand.address = QStringLiteral("http://100.64.0.20:8765");
        all.append(hand);
        QVERIFY(saveProviderInstances(m_providers, all).isEmpty());
        publish(QStringLiteral("new"));
    }

    void automaticOnlyWhenOnAndIdleAWrongBuildIsPutBackOnceThenTheClickWorks() {
        bool automatic = false, busy = true;
        EnginePins answered{QString(40, QLatin1Char('1')), kPins.ggml}; // the new helper answers, as another build
        int shells = 0;
        HostUpdates::Seams seams;
        seams.instances = [this] { return entries(); };
        // Both hosts last said an older build.
        seams.known = [](const ProviderInstance &) {
            Description old;
            old.engineFork = QString(40, QLatin1Char('1'));
            old.engineGgml = kPins.ggml;
            return std::optional<Description>(old);
        };
        seams.automatic = [&automatic] { return automatic; };
        seams.busy = [&busy] { return busy; };
        seams.pins = kPins;
        seams.source = [this](const std::function<bool()> &cancelled) {
            return fetchHelperMain(kPins, true, m_signer->publicPem(), cancelled, m_github->base(QStringLiteral("helper-main")));
        };
        seams.shell = [this, &shells](const ManagedHost &managed, const std::function<bool()> &) -> std::unique_ptr<RemoteShell> {
            ++shells;
            return managed.host == QLatin1String("gx10") ? std::make_unique<ScratchShell>(m_home, m_bin) : nullptr;
        };
        seams.verify = [&answered](const ProviderInstance &, std::function<void(const Result<Description> &)> done) {
            QTimer::singleShot(0, [done, &answered] {
                Description said;
                said.engineFork = answered.fork;
                said.engineGgml = answered.ggml;
                done(said);
            });
        };
        seams.providersPath = m_providers;
        HostUpdates updates(seams);
        QSignalSpy finished(&updates, &HostUpdates::finished);

        // update_hosts off: offered, never started. The hand-made entry is never offered, never touched.
        updates.refresh();
        QVERIFY(!updates.hosts().contains(QStringLiteral("box")));
        QVERIFY(updates.hosts().value(QStringLiteral("gx10")).toMap().value("offered").toBool());
        QVERIFY(!updates.running());
        // On, but a run is going or waiting: still nothing.
        automatic = true;
        updates.refresh();
        QVERIFY(!updates.running());
        QCOMPARE(shells, 0);
        // Idle: it starts. The new helper answers as another build than the update installed: a failure, put back.
        busy = false;
        updates.refresh();
        QVERIFY(updates.running());
        QVERIFY(finished.wait(30000));
        QCOMPARE(finished.first().value(1).toBool(), false);
        const QVariantMap gx10 = updates.hosts().value(QStringLiteral("gx10")).toMap();
        QCOMPARE(gx10.value("state").toString(), QStringLiteral("error"));
        QVERIFY2(gx10.value("text").toString().contains(QStringLiteral("put back")), qPrintable(gx10.value("text").toString()));
        QCOMPARE(hostProgramSays(), QStringLiteral("old"));
        QCOMPARE(shells, 1);

        // Asked again with the same build: the automatic update is not tried in a loop.
        updates.refresh();
        QVERIFY(!updates.running());
        QCOMPARE(shells, 1);

        // The person's click, with a helper that answers as this build.
        answered = kPins;
        updates.update(QStringLiteral("gx10"));
        QVERIFY(updates.running());
        QVERIFY(finished.wait(30000));
        QCOMPARE(finished.last().value(1).toBool(), true);
        QCOMPARE(updates.hosts().value(QStringLiteral("gx10")).toMap().value("state").toString(), QStringLiteral("done"));
        QCOMPARE(hostProgramSays(), QStringLiteral("new"));
        // A click on the hand-made entry does nothing.
        updates.update(QStringLiteral("box"));
        QVERIFY(!updates.running());
        QCOMPARE(shells, 2);
    }

    // "Install helper" on an ssh row whose host has none: pairing's install, the entry becomes managed; a host that has one is refused.
    void installPutsTheHelperOnAnSshHostAndMarksTheEntryManaged() {
        const QString home = m_dir.path() + QStringLiteral("/spark");
        const QString providers = m_dir.path() + QStringLiteral("/providers-spark.json");
        QDir().mkpath(home + QStringLiteral("/models"));
        ProviderInstance row;
        row.name = QStringLiteral("spark");
        row.type = QStringLiteral("ssh");
        row.address = QStringLiteral("ssh://spark");
        row.settings = QJsonObject{{"models", home + QStringLiteral("/models")}}; // its cache was emptied, to turn it off
        ProviderInstance local; // not an ssh host: never installed on
        local.name = QStringLiteral("box");
        local.type = QStringLiteral("fugue-helper");
        local.address = QStringLiteral("http://100.64.0.20:8765");
        QVERIFY(saveProviderInstances(providers, {row, local}).isEmpty());
        HostUpdates::Seams seams;
        seams.instances = [providers] {
            const Result<QList<ProviderInstance>> loaded = loadProviderInstances(providers);
            return loaded ? loaded.value() : QList<ProviderInstance>();
        };
        seams.pins = kPins;
        QStringList hosts;
        seams.source = [this](const std::function<bool()> &cancelled) {
            return fetchHelperMain(kPins, true, m_signer->publicPem(), cancelled, m_github->base(QStringLiteral("helper-main")));
        };
        seams.shell = [&](const ManagedHost &managed, const std::function<bool()> &) -> std::unique_ptr<RemoteShell> {
            hosts << managed.host;
            return std::make_unique<ScratchShell>(home, m_bin);
        };
        seams.verify = [](const ProviderInstance &, std::function<void(const Result<Description> &)> done) {
            QTimer::singleShot(0, [done] {
                Description said;
                said.engineFork = kPins.fork;
                said.engineGgml = kPins.ggml;
                done(said);
            });
        };
        seams.providersPath = providers;
        HostUpdates updates(seams);
        QSignalSpy finished(&updates, &HostUpdates::finished);
        updates.install(QStringLiteral("box"));
        QVERIFY(!updates.running());
        QVERIFY(hosts.isEmpty());
        updates.install(QStringLiteral("spark"));
        QVERIFY(updates.running());
        QVERIFY(finished.wait(30000));
        QCOMPARE(finished.last().value(1).toBool(), true);
        QCOMPARE(hosts, QStringList{QStringLiteral("spark")});
        QCOMPARE(updates.hosts().value(QStringLiteral("spark")).toMap().value("state").toString(), QStringLiteral("done"));
        QVERIFY(updates.hosts().value(QStringLiteral("spark")).toMap().value("text").toString().startsWith(QStringLiteral("Installed")));
        QCOMPARE(QFileInfo(home + QStringLiteral("/.local/lib/fugue/fugue-helper-cuda")).isExecutable(), true);
        const Result<QList<ProviderInstance>> saved = loadProviderInstances(providers);
        QVERIFY(saved);
        QVERIFY(managedHost(saved.value().first()).has_value()); // updates are kept up from here
        QCOMPARE(saved.value().first().settings.value("models").toString(), home + QStringLiteral("/models"));
        QVERIFY(!saved.value().first().settings.contains("cache")); // an entry that exists keeps its (emptied) cache: the default is for new ones
        // A host that has the helper now is refused: Update does that, and nothing is changed.
        updates.install(QStringLiteral("spark"));
        QVERIFY(finished.wait(30000));
        QCOMPARE(finished.last().value(1).toBool(), false);
        QVERIFY2(updates.hosts().value(QStringLiteral("spark")).toMap().value("text").toString().contains(QStringLiteral("already installed")),
                 qPrintable(updates.hosts().value(QStringLiteral("spark")).toMap().value("text").toString()));
    }

    // The first Test of an ssh host with no helper installs it on its own: once per host in a process, a failure is shown (and not tried
    // again: the chip is the retry), a success says so in one line for the window, and a host that is not ssh is left alone.
    void installAutomaticallyOnceAFailureIsNotRetriedASuccessIsNoticed() {
        const QString home = m_dir.path() + QStringLiteral("/lab");
        const QString providers = m_dir.path() + QStringLiteral("/providers-lab.json");
        QDir().mkpath(home + QStringLiteral("/models"));
        ProviderInstance row;
        row.name = QStringLiteral("lab");
        row.type = QStringLiteral("ssh");
        row.address = QStringLiteral("ssh://lab");
        row.settings = QJsonObject{{"models", home + QStringLiteral("/models")}};
        ProviderInstance local;
        local.name = QStringLiteral("box");
        local.type = QStringLiteral("fugue-helper");
        local.address = QStringLiteral("http://100.64.0.20:8765");
        QVERIFY(saveProviderInstances(providers, {row, local}).isEmpty());
        HostUpdates::Seams seams;
        seams.instances = [providers] {
            const Result<QList<ProviderInstance>> loaded = loadProviderInstances(providers);
            return loaded ? loaded.value() : QList<ProviderInstance>();
        };
        seams.pins = kPins;
        bool signedRelease = false;
        int sources = 0;
        seams.source = [this, &signedRelease, &sources](const std::function<bool()> &cancelled) {
            ++sources;
            if (!signedRelease)
                return Result<SignedRelease>(makeError(QStringLiteral("download_failed"), QStringLiteral("no signed release")));
            return fetchHelperMain(kPins, true, m_signer->publicPem(), cancelled, m_github->base(QStringLiteral("helper-main")));
        };
        seams.shell = [&](const ManagedHost &, const std::function<bool()> &) -> std::unique_ptr<RemoteShell> { return std::make_unique<ScratchShell>(home, m_bin); };
        seams.verify = [](const ProviderInstance &, std::function<void(const Result<Description> &)> done) {
            QTimer::singleShot(0, [done] {
                Description said;
                said.engineFork = kPins.fork;
                said.engineGgml = kPins.ggml;
                done(said);
            });
        };
        seams.providersPath = providers;
        HostUpdates updates(seams);
        QSignalSpy finished(&updates, &HostUpdates::finished);
        QSignalSpy notices(&updates, &HostUpdates::automaticNotice);
        QVERIFY(!updates.installAutomatically(QStringLiteral("box"))); // not an ssh host
        QVERIFY(updates.installAutomatically(QStringLiteral("lab")));
        QVERIFY(updates.hosts().value(QStringLiteral("lab")).toMap().value("text").toString().contains(QStringLiteral("on its own")));
        QVERIFY(finished.wait(30000));
        QCOMPARE(finished.last().value(1).toBool(), false);
        QCOMPARE(updates.hosts().value(QStringLiteral("lab")).toMap().value("state").toString(), QStringLiteral("error"));
        QCOMPARE(notices.count(), 1);
        QVERIFY(notices.first().first().toString().contains(QStringLiteral("no signed release")));
        // Not tried in a loop, though the Test finds no helper again; the chip's click (install) is the retry.
        QVERIFY(!updates.installAutomatically(QStringLiteral("lab")));
        QCOMPARE(sources, 1);
        signedRelease = true;
        updates.install(QStringLiteral("lab"));
        QVERIFY(finished.wait(30000));
        QVERIFY2(finished.last().value(1).toBool(), qPrintable(updates.hosts().value(QStringLiteral("lab")).toMap().value("text").toString()));
        QCOMPARE(notices.count(), 1); // a click is not an automatic run: no notice
    }

    // Another build heard from a host (a run, a Test) starts the update at once, no Settings poll needed; the automatic run says so in
    // its notice, and a job that fails after the session was restarted for it says why.
    void aHostThatSaidAnotherBuildIsUpdatedAtOnceAndTheRestartSaysWhy() {
        const QString fork = QString(40, QLatin1Char('2'));
        ProviderInstance gx10;
        for (const ProviderInstance &each : entries())
            if (each.name == QLatin1String("gx10"))
                gx10 = each;
        QVERIFY(managedHost(gx10).has_value());
        gx10.address = QStringLiteral("http://100.64.0.30:8765"); // a paired helper (the scratch one's address is a loopback)
        HostUpdates::Seams seams;
        seams.instances = [gx10] { return QList<ProviderInstance>{gx10}; };
        seams.automatic = [] { return true; };
        seams.busy = [] { return false; };
        seams.pins = kPins;
        int sources = 0;
        seams.source = [&sources](const std::function<bool()> &) {
            ++sources;
            return Result<SignedRelease>(makeError(QStringLiteral("download_failed"), QStringLiteral("nothing here")));
        };
        HostUpdates updates(seams);
        QSignalSpy notices(&updates, &HostUpdates::automaticNotice);
        updates.refresh();
        QCOMPARE(sources, 0); // nothing remembered: not known
        Description said;
        said.engine = QStringLiteral("engine-old");
        said.engineFork = fork;
        said.engineGgml = kPins.ggml;
        rememberPairedHelper(gx10, said);
        QTRY_COMPARE_WITH_TIMEOUT(sources, 1, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(notices.count(), 1, 10000);
        QVERIFY(notices.first().first().toString().contains(QStringLiteral("Could not update")));

        const auto session = SshSession::forHost([] {
            SshHost host;
            host.name = QStringLiteral("gx10");
            host.destination = QStringLiteral("gx10");
            return host;
        }());
        QVERIFY(session->restartNote().isEmpty());
        session->restart(QStringLiteral("it was just updated"));
        QCOMPARE(session->restartNote(), QStringLiteral("it was just updated"));
    }

    // Without a way to tell the window's runs (before the run queue is read), nothing starts on its own.
    void nothingStartsBeforeTheWindowSaysItIsIdle() {
        HostUpdates::Seams seams;
        seams.instances = [this] { return entries(); };
        seams.known = [](const ProviderInstance &) { return std::optional<Description>(Description()); };
        seams.automatic = [] { return true; };
        seams.pins = kPins;
        int sources = 0;
        seams.source = [&sources](const std::function<bool()> &) {
            ++sources;
            return Result<SignedRelease>(makeError(QStringLiteral("usage"), QStringLiteral("not here")));
        };
        HostUpdates updates(seams);
        updates.refresh();
        QVERIFY(updates.hosts().value(QStringLiteral("gx10")).toMap().value("offered").toBool());
        QVERIFY(!updates.running());
        QCOMPARE(sources, 0);
    }
};

QTEST_GUILESS_MAIN(TestHostUpdates)
#include "test_host_updates.moc"
