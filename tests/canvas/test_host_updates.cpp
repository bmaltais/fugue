// Settings' "Update <host>" and update_hosts (settings/host_updates.h): offers only for a managed host of another build, the automatic
// update with its rollback when the new helper does not answer (tried once per host and build), and the click that then succeeds. The
// host is a scratch HOME, GitHub a loopback fake, the key a test key; no ssh is started.

#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include "pairing_fakes.h"
#include "engine/providers_file.h"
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

    void anAutomaticUpdateThatDoesNotAnswerIsPutBackOnceThenTheClickWorks() {
        bool answers = false;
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
        seams.automatic = [] { return true; };
        seams.pins = kPins;
        seams.source = [this](const std::function<bool()> &cancelled) {
            return fetchHelperMain(kPins, true, m_signer->publicPem(), cancelled, m_github->base(QStringLiteral("helper-main")));
        };
        seams.shell = [this, &shells](const ManagedHost &managed, const std::function<bool()> &) -> std::unique_ptr<RemoteShell> {
            ++shells;
            return managed.host == QLatin1String("gx10") ? std::make_unique<ScratchShell>(m_home, m_bin) : nullptr;
        };
        seams.verify = [&answers](const ProviderInstance &, std::function<void(const Errors &)> done) {
            QTimer::singleShot(0, [done, &answers] { done(answers ? Errors() : Errors{makeError(QStringLiteral("provider_unreachable"), QStringLiteral("no answer"))}); });
        };
        seams.providersPath = m_providers;
        HostUpdates updates(seams);
        QSignalSpy finished(&updates, &HostUpdates::finished);

        updates.refresh();
        // The hand-made entry is never offered, never touched.
        QVERIFY(!updates.hosts().contains(QStringLiteral("box")));
        QVERIFY(updates.hosts().value(QStringLiteral("gx10")).toMap().value("offered").toBool());
        QVERIFY(finished.wait(30000));
        QCOMPARE(finished.first().value(1).toBool(), false);
        QVariantMap gx10 = updates.hosts().value(QStringLiteral("gx10")).toMap();
        QCOMPARE(gx10.value("state").toString(), QStringLiteral("error"));
        QVERIFY2(gx10.value("text").toString().contains(QStringLiteral("put back")), qPrintable(gx10.value("text").toString()));
        QCOMPARE(hostProgramSays(), QStringLiteral("old"));
        QCOMPARE(shells, 1);

        // Asked again with the same build: the automatic update is not tried in a loop.
        updates.refresh();
        QTest::qWait(100);
        QCOMPARE(shells, 1);
        QVERIFY(!updates.running());

        // The person's click, with a helper that answers.
        answers = true;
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
};

QTEST_GUILESS_MAIN(TestHostUpdates)
#include "test_host_updates.moc"
