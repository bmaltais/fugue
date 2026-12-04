// Prompt styles (spec 14.2): what a style file may hold, how files merge, what the shipped
// ones are, and how a prompt and a style's text make one prompt.
// Seam: PromptStyles over JSON text and real folders; composeStyled() and the box rules.

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QtTest>

#include "engine/prompt_styles.h"

using namespace fugue;

namespace {

QJsonObject entry(const QString &id) {
    return QJsonObject{{"id", id}, {"label", "Label " + id}, {"category", "Painting"},
                       {"tags", QJsonArray{"one", "two"}}, {"description", "In oils."}};
}

QByteArray fileOf(const QJsonArray &styles, const QString &keep = {}) {
    QJsonObject file{{"prompt_styles", 1}, {"styles", styles}};
    if (!keep.isEmpty())
        file["keep"] = keep;
    return QJsonDocument(file).toJson(QJsonDocument::Compact);
}

void writeFile(const QString &path, const QByteArray &bytes) {
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(bytes);
}

QString composed(const QString &prompt, const QString &description, const QString &keep = {},
                 StyleUse use = StyleUse::NewPicture) {
    return composeStyled({prompt, description, keep, use});
}

} // namespace

class TestPromptStyles : public QObject {
    Q_OBJECT

private slots:
    void aNewPictureIsThePromptThenTheStyle_data() {
        QTest::addColumn<QString>("prompt");
        QTest::addColumn<QString>("description");
        QTest::addColumn<QString>("expected");
        QTest::newRow("joined") << "a red fox" << "In oils." << "a red fox. In oils.";
        QTest::newRow("its own stop") << "A fox!  " << "In oils." << "A fox! In oils.";
        QTest::newRow("stop inside quotes") << "a sign saying \"go.\"" << "In oils." << "a sign saying \"go.\" In oils.";
        QTest::newRow("a trailing comma") << "a fox, " << "In oils." << "a fox. In oils.";
        QTest::newRow("full-width stop") << QString::fromUtf8("狐。") << "In oils." << QString::fromUtf8("狐。 In oils.");
        QTest::newRow("no prompt") << "  " << "In oils." << "In oils.";
        QTest::newRow("no style") << "a red fox" << "" << "a red fox";
        QTest::newRow("neither") << "" << "" << "";
        QTest::newRow("every placeholder") << "a fox" << "Art of {prompt}, with {prompt} again {other} {{x}}"
                                           << "Art of a fox, with a fox again {other} {{x}}";
        QTest::newRow("a placeholder in the prompt") << "{prompt}" << "x {prompt} y" << "x {prompt} y";
        QTest::newRow("empty placeholder first") << "" << "{prompt}. In oils." << "In oils.";
        QTest::newRow("empty placeholder last") << "" << "A painting, {prompt}." << "A painting";
    }
    void aNewPictureIsThePromptThenTheStyle() {
        QFETCH(QString, prompt);
        QFETCH(QString, description);
        QFETCH(QString, expected);
        QCOMPARE(composed(prompt, description, "Keep the faces."), expected);
    }

    void anEditIsTheInstructionThenWhatStaysThenTheRest() {
        const StyleUse edit = StyleUse::Edit;
        QCOMPARE(composed("make it night", "Paint this photo", "Keep the faces.", edit),
                 QString("Paint this photo. Keep the faces. Also: make it night"));
        QCOMPARE(composed("", "Paint this photo.", "Keep the faces.", edit), QString("Paint this photo. Keep the faces."));
        QCOMPARE(composed("make it night", "Paint this photo.", "", edit), QString("Paint this photo. Also: make it night"));
        QCOMPARE(composed("make it night", "", "", edit), QString("make it night"));
        QCOMPARE(composed("make it night", "", "Keep the faces.", edit), QString("make it night. Keep the faces."));
        QCOMPARE(composed("a hat", "Add {prompt} in oils.", "Keep the faces.", edit),
                 QString("Add a hat in oils. Keep the faces."));
        QCOMPARE(composed("", "", "", edit), QString());
    }

    void aFileIsReadWithItsKeepAsEachStylesDefault() {
        QJsonObject own = entry("own");
        own["keep"] = "Keep the sky.";
        own["edit"] = "Paint it.";
        own["negative"] = "blurry";
        const PromptStyles styles = PromptStyles::parse(fileOf({entry("plain"), own}, "Keep all."), "t");
        QVERIFY2(styles.problems().isEmpty(), qPrintable(styles.problems().join('\n')));
        QCOMPARE(styles.find("plain")->keep, QString("Keep all."));
        QCOMPARE(styles.find("plain")->tags, (QStringList{"one", "two"}));
        QCOMPARE(styles.find("own")->keep, QString("Keep the sky."));
        QCOMPARE(styles.find("own")->negative, QString("blurry"));
        QCOMPARE(styleText(*styles.find("own"), StyleUse::Edit), QString("Paint it."));
        QCOMPARE(styleText(*styles.find("own"), StyleUse::NewPicture), QString("In oils."));
        // A style with no edit text is described for an edit too.
        QCOMPARE(styleText(*styles.find("plain"), StyleUse::Edit), QString("In oils."));
    }

    void aStyleThatIsNotValidIsLeftOutAndSaid() {
        QJsonObject noLabel = entry("a");
        noLabel.remove("label");
        QJsonObject noDescription = entry("b");
        noDescription.remove("description");
        QJsonObject tooLong = entry("c");
        tooLong["description"] = QString(4001, 'x');
        const PromptStyles styles = PromptStyles::parse(
            fileOf({entry("Bad Id"), noLabel, noDescription, tooLong, entry("ok"), entry("ok")}), "mine.json");
        QCOMPARE(styles.all().size(), 1);
        QCOMPARE(styles.problems().size(), 5);
        QVERIFY2(styles.problems().at(0).startsWith("mine.json: Bad Id is left out: its id"),
                 qPrintable(styles.problems().at(0)));
        QCOMPARE(PromptStyles::parse("[]", "x.json").problems().size(), 1);
        QCOMPARE(PromptStyles::parse("{\"prompt_styles\": 1", "x.json").problems().size(), 1);
        QCOMPARE(PromptStyles::parse(QByteArray(PromptStyles::kLargestFile + 1, ' '), "x.json").problems().size(), 1);
    }

    void theUsersFilesReplaceAndHideTheBuiltInOnes() {
        const QTemporaryDir folder;
        QJsonObject mine = entry("watercolour");
        mine["label"] = "My watercolour";
        writeFile(folder.filePath("mine.json"),
                  fileOf({mine, entry("zz-new"), QJsonObject{{"id", "daguerreotype"}, {"hidden", true}}}));
        writeFile(folder.filePath("broken.json"), "{ nope");
        const PromptStyles built = PromptStyles::load(folder.filePath("none"));
        const PromptStyles styles = PromptStyles::load(folder.path());
        QCOMPARE(styles.find("watercolour")->label, QString("My watercolour"));
        // A user file with no keep of its own gets the built-in one.
        QCOMPARE(styles.find("zz-new")->keep, built.find("tintype")->keep);
        QVERIFY(!styles.find("daguerreotype"));
        QCOMPARE(styles.all().size(), built.all().size()); // one more, one hidden
        QCOMPARE(styles.problems().size(), 1);
        QVERIFY2(styles.problems().first().contains("broken.json"), qPrintable(styles.problems().first()));
    }

    void theShippedStylesAreValid() {
        const QTemporaryDir none;
        const PromptStyles styles = PromptStyles::load(none.filePath("nothing-here"));
        QVERIFY2(styles.problems().isEmpty(), qPrintable(styles.problems().join('\n')));
        QCOMPARE(styles.all().size(), 82);
        int edits = 0;
        for (const PromptStyle &style : styles.all()) {
            QVERIFY2(!style.category.isEmpty() && !style.tags.isEmpty() && !style.keep.isEmpty(), qPrintable(style.id));
            edits += style.edit.isEmpty() ? 0 : 1;
        }
        QCOMPARE(edits, 78);
    }

    void theBoxTextFollowsTheUseOnlyWhileItIsTheStylesOwn() {
        PromptStyle style;
        style.description = "In oils.";
        style.edit = "Paint it.";
        QCOMPARE(swappedStyleText(style, "In oils.", StyleUse::NewPicture, StyleUse::Edit), std::optional<QString>("Paint it."));
        QCOMPARE(swappedStyleText(style, "Paint it.", StyleUse::Edit, StyleUse::NewPicture), std::optional<QString>("In oils."));
        QVERIFY(!swappedStyleText(style, "In oils, at night.", StyleUse::NewPicture, StyleUse::Edit));
    }
};

QTEST_GUILESS_MAIN(TestPromptStyles)
#include "test_prompt_styles.moc"
