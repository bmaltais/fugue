// The pure decisions of installing the ONNX CUDA add-on on a host (engine/onnx_addon.h): the driver text, and where the host stands.

#include <QtTest>

#include "engine/onnx_addon.h"

using namespace fugue;

namespace {

OnnxAddonHost gpuHost(int driver = 590) {
    OnnxAddonHost host;
    host.os = QStringLiteral("Linux");
    host.arch = QStringLiteral("aarch64");
    host.nvidia = true;
    host.driverMajor = driver;
    return host;
}

const QString kSha(64, QLatin1Char('a'));

} // namespace

class TestOnnxAddon : public QObject {
    Q_OBJECT
private slots:
    void theAssetFollowsTheArchitecture() {
        QCOMPARE(onnxAddonAsset(QStringLiteral("x86_64")), QStringLiteral("fugue-helper-onnx-cuda-x86_64-linux.tar.zst"));
        QCOMPARE(onnxAddonAsset(QStringLiteral("aarch64")), QStringLiteral("fugue-helper-onnx-cuda-aarch64-linux.tar.zst"));
        QVERIFY(onnxAddonAsset(QStringLiteral("riscv64")).isEmpty());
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

    void aSuitableHostWithNoAddonInstallsIt() {
        const OnnxAddonDecision decision = decideOnnxAddon(gpuHost(), kSha);
        QVERIFY(decision.install);
        QCOMPARE(decision.state, OnnxAddonState::NotInstalled);
        QCOMPARE(decision.asset, QStringLiteral("fugue-helper-onnx-cuda-aarch64-linux.tar.zst"));
        QCOMPARE(decision.sha256, kSha);
        QVERIFY(decision.note.isEmpty());
        QCOMPARE(onnxAddonStatusText(decision), QStringLiteral("ONNX CUDA add-on: not installed"));
    }

    void noGpuSkipsQuietly() {
        OnnxAddonHost host = gpuHost();
        host.nvidia = false;
        host.driverMajor = 0;
        const OnnxAddonDecision decision = decideOnnxAddon(host, kSha);
        QVERIFY(!decision.install);
        QCOMPARE(decision.state, OnnxAddonState::NotNeeded);
        QVERIFY(decision.note.isEmpty());
        QCOMPARE(onnxAddonStatusText(decision), QStringLiteral("ONNX CUDA add-on: not needed (no GPU)"));
    }

    void anOldDriverSkipsWithAPlainNote() {
        const OnnxAddonDecision decision = decideOnnxAddon(gpuHost(570), kSha);
        QVERIFY(!decision.install);
        QCOMPARE(decision.state, OnnxAddonState::DriverTooOld);
        QCOMPARE(decision.note, QStringLiteral("driver 570 is too old for the ONNX CUDA add-on (needs 580)"));
        QCOMPARE(onnxAddonStatusText(decision), QStringLiteral("ONNX CUDA add-on: driver too old (570; needs 580)"));
        QVERIFY(decideOnnxAddon(gpuHost(580), kSha).install); // 580 itself runs CUDA 13
    }

    void anUnreadableDriverSkipsWithoutAnInvention() {
        const OnnxAddonDecision decision = decideOnnxAddon(gpuHost(0), kSha);
        QVERIFY(!decision.install);
        QVERIFY(decision.note.isEmpty());
        QCOMPARE(decision.state, OnnxAddonState::NotInstalled);
    }

    void theSameBuildIsNotDownloadedAgain() {
        OnnxAddonHost host = gpuHost();
        host.installed = true;
        host.installedSha = kSha;
        host.installedVersion = QStringLiteral("1, ONNX Runtime 1.32.0");
        const OnnxAddonDecision decision = decideOnnxAddon(host, kSha);
        QVERIFY(!decision.install);
        QCOMPARE(decision.state, OnnxAddonState::Installed);
        QCOMPARE(onnxAddonStatusText(decision), QStringLiteral("ONNX CUDA add-on: installed v1, ONNX Runtime 1.32.0"));
    }

    void anOlderOrUnstampedBuildIsReplaced() {
        OnnxAddonHost host = gpuHost();
        host.installed = true;
        host.installedSha = QString(64, QLatin1Char('b'));
        host.installedVersion = QStringLiteral("1, ONNX Runtime 1.31.0");
        OnnxAddonDecision decision = decideOnnxAddon(host, kSha);
        QVERIFY(decision.install);
        QCOMPARE(decision.state, OnnxAddonState::Outdated);
        host.installedSha.clear(); // unpacked by hand
        QVERIFY(decideOnnxAddon(host, kSha).install);
    }

    void aReleaseWithoutTheAssetInstallsNothingAndSaysSo() {
        const OnnxAddonDecision decision = decideOnnxAddon(gpuHost(), QString());
        QVERIFY(!decision.install);
        QCOMPARE(decision.state, OnnxAddonState::NotInRelease);
        QVERIFY(decision.note.contains(QStringLiteral("no ONNX CUDA add-on")));
    }

    void anInstalledOldAddonIsKeptWhenTheReleaseHasNoNewOne() {
        OnnxAddonHost host = gpuHost();
        host.installed = true;
        host.installedSha = kSha;
        host.installedVersion = QStringLiteral("1");
        const OnnxAddonDecision decision = decideOnnxAddon(host, QString());
        QVERIFY(!decision.install);
        QCOMPARE(decision.state, OnnxAddonState::Installed);
    }

    void theSpaceNeededDependsOnWhetherAnOldOneIsKept() {
        QCOMPARE(decideOnnxAddon(gpuHost(), kSha).needKb, kOnnxAddonFreshKb);
        OnnxAddonHost host = gpuHost();
        host.installed = true;
        host.installedSha = QString(64, QLatin1Char('b'));
        QCOMPARE(decideOnnxAddon(host, kSha).needKb, kOnnxAddonReplaceKb);
        QCOMPARE(decideOnnxAddon(gpuHost(570), kSha).needKb, qint64(0));
    }

    void otherSystemsNeedNone() {
        OnnxAddonHost host = gpuHost();
        host.os = QStringLiteral("Darwin");
        QCOMPARE(decideOnnxAddon(host, kSha).state, OnnxAddonState::NotNeeded);
        host = gpuHost();
        host.arch = QStringLiteral("riscv64");
        QCOMPARE(decideOnnxAddon(host, kSha).state, OnnxAddonState::NotNeeded);
    }
};

QTEST_GUILESS_MAIN(TestOnnxAddon)
#include "test_onnx_addon.moc"
