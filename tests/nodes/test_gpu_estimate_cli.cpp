// The GPU memory estimate through `fugue validate` (#602): the bundled templates' stages are found in the check (gpuWorkOf:
// the model files up the model, latent and conditioning links, the size the check predicts) and printed per place. The
// models are not on this machine's test home, so their sizes are the workflow's recorded ones; this machine's card only
// sets the place's memory, which is not asserted.

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QtTest>

#include "../test_paths.h"

class TestGpuEstimateCli : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;

    QByteArray validate(const QString &templateId, bool json) const {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("FUGUE_HOME", m_dir.path()); // no models, no measured peaks, nothing of the person's
        env.insert("FUGUE_HELPER", fugueFakeHelper());
        env.remove("QT_QPA_PLATFORM");
        env.remove("DISPLAY");
        env.remove("WAYLAND_DISPLAY");
        QProcess process;
        process.setProcessEnvironment(env);
        QStringList args{"validate", fugueSourceDir() + "/templates/" + templateId + "/workflow.fugue"};
        if (json)
            args << "--json";
        process.start(fugueBinary(), args);
        if (!process.waitForFinished(20000))
            qWarning("fugue validate timed out");
        return process.readAllStandardOutput();
    }

    QJsonObject place(const QString &templateId) const {
        const QJsonObject data = QJsonDocument::fromJson(validate(templateId, true)).object().value("data").toObject();
        return data.value("gpu_memory").toObject().value("places").toArray().at(0).toObject();
    }

private slots:
    void aTemplateIsEstimatedStageByStage() {
        const QJsonObject here = place("flux2-klein-9b");
        QCOMPARE(here.value("kind").toString(), QString("local"));
        QStringList nodes;
        QList<int> weights;
        for (const QJsonValue &stage : here.value("stages").toArray()) {
            nodes << stage.toObject().value("node").toString();
            weights << stage.toObject().value("weights_mb").toInt();
        }
        QCOMPARE(nodes, (QStringList{"encode", "sample", "decode"}));
        QCOMPARE(weights, (QList<int>{5731, 9771, 321})); // each its own part: the text encoder, the diffusion model, the VAE
        QCOMPARE(here.value("peak_node").toString(), QString("decode"));
        QCOMPARE(here.value("peak_mb").toInt(), 18910); // the 1024 x 1024 of its Empty Latent, through the Sampler to the decode
        QVERIFY(validate("flux2-klein-9b", false).contains("GPU memory: about 18.5 GB"));
    }

    void aTooBigTemplateIsMoreThanA24GbCard() {
        const QJsonObject here = place("minimax-h3-image-text-to-image");
        QVERIFY2(here.value("need_mb").toInt() > 20 * 1024, qPrintable(QString::number(here.value("need_mb").toInt())));
        QVERIFY(here.value("peak_mb").toInt() > 24 * 1024);
    }

    void aWorkflowWithNothingOnAGpuHasNoEstimate() {
        const QJsonObject data = QJsonDocument::fromJson(validate("text-to-image-fal", true)).object().value("data").toObject();
        QVERIFY(!data.contains("gpu_memory"));
    }
};

QTEST_GUILESS_MAIN(TestGpuEstimateCli)
#include "test_gpu_estimate_cli.moc"
