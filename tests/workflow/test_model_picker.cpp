// The rows a model picker shows (workflow/model_picker.h): the engine's name as the family of a file the table has none for, and
// the line under a file the engine does not recognise (#703).

#include <QtTest>

#include "engine/model_name.h"
#include "workflow/model_picker.h"

using namespace fugue;

class TestModelPicker : public QObject {
    Q_OBJECT

    static ListedModel file(const QString &name) {
        ListedModel model;
        model.name = name;
        model.status = QStringLiteral("ready");
        model.path = QStringLiteral("/models/") + name;
        model.folder = QStringLiteral("/models");
        model.size = 10;
        return model;
    }

private slots:
    void theEnginesNameIsTheFamilyWhenTheTableHasNone() {
        const QString type = QStringLiteral("fugue/diffusion-model");
        const ListedModel mystery = file("mystery.safetensors");
        const ListedModel klein = file("flux-2-klein-9b.gguf");
        const ListedModel odd = file("odd.gguf");
        const QHash<QString, ModelMark> marks{{mystery.path, ModelMark{QStringLiteral("Qwen Image"), false, {}, false}},
                                              {klein.path, ModelMark{QStringLiteral("FLUX.2"), false, {}, false}},
                                              {odd.path, ModelMark{{}, false, {}, true}}};
        QCOMPARE(modelRow(mystery, type, marks).value("family").toString(), QStringLiteral("Qwen Image"));
        QVERIFY(!modelRow(mystery, type, marks).contains("engineNote"));
        QCOMPARE(modelRow(klein, type, marks).value("family").toString(), QStringLiteral("FLUX.2 Klein 9B")); // the table's, not the mark's
        const QVariantMap unrecognised = modelRow(odd, type, marks);
        QCOMPARE(unrecognised.value("family").toString(), QString());
        QCOMPARE(unrecognised.value("engineNote").toString(), QStringLiteral("stable-diffusion.cpp does not recognise this model"));
        QVERIFY(!modelRow(mystery, type, {}).contains("engineNote")); // no helper, no marks: as before
    }

    void aFilesRowHidesTheExtensionButKeepsTheWholeName() {
        const QString type = QStringLiteral("fugue/diffusion-model");
        const QVariantMap row = modelRow(file("flux-2-klein-9b-Q8_0.gguf"), type, {});
        QCOMPARE(row.value("title").toString(), QStringLiteral("flux-2-klein-9b-Q8_0"));
        QCOMPARE(row.value("fullName").toString(), QStringLiteral("flux-2-klein-9b-Q8_0.gguf"));
        QCOMPARE(row.value("name").toString(), QStringLiteral("flux-2-klein-9b-Q8_0.gguf")); // what matches and stores is untouched
        QCOMPARE(row.value("format").toString(), QStringLiteral("GGUF"));
        QCOMPARE(row.value("path").toString(), QStringLiteral("/models/flux-2-klein-9b-Q8_0.gguf"));
        QVERIFY(!modelRow(file("plain"), type, {}).contains("format"));
    }

    void twoFilesThatDifferOnlyByExtensionKeepIt() {
        const QString type = QStringLiteral("fugue/diffusion-model");
        QVariantList rows{modelRow(file("a.gguf"), type, {}), modelRow(file("a.safetensors"), type, {}), modelRow(file("b.gguf"), type, {})};
        keepCollidingExtensions(rows);
        QCOMPARE(rows.at(0).toMap().value("title").toString(), QStringLiteral("a.gguf"));
        QCOMPARE(rows.at(1).toMap().value("title").toString(), QStringLiteral("a.safetensors"));
        QCOMPARE(rows.at(2).toMap().value("title").toString(), QStringLiteral("b"));
    }

    void displayNames() {
        QCOMPARE(modelDisplayName("x.SafeTensors"), QStringLiteral("x"));
        QCOMPARE(modelDisplayName("x.sft"), QStringLiteral("x"));
        QCOMPARE(modelDisplayName("x.ckpt"), QStringLiteral("x.ckpt"));
        QCOMPARE(modelDisplayName(".gguf"), QStringLiteral(".gguf")); // nothing left to show
        QCOMPARE(modelFormatTag("x.sft"), QStringLiteral("safetensors"));
        QCOMPARE(modelShownName("a.gguf", {QStringLiteral("a.gguf")}), QStringLiteral("a.gguf"));
    }
};

QTEST_MAIN(TestModelPicker)
#include "test_model_picker.moc"
