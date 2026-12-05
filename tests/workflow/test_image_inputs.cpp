// Pasting and dropping images (spec 14.1, Appendix A "images in"): the pure parts of
// workflow/image_inputs.h on a temporary inputs folder, and the same on a canvas.

#include <QBuffer>
#include <QClipboard>
#include <QCryptographicHash>
#include <QDir>
#include <QGuiApplication>
#include <QImage>
#include <QMimeData>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QUrl>
#include <QtTest>

#include "canvas/canvas_commands.h"
#include "canvas/canvas_model.h"
#include "commands/command_registry.h"
#include "engine/skills.h"
#include "engine/paths.h"
#include "engine/template_feed.h"
#include "engine/embed.h"
#include "engine/paint_document.h"
#include "engine/paint_file.h"
#include "engine/paths.h"
#include "engine/registry.h"
#include "nodes/builtin.h"
#include "workflow/image_inputs.h"
#include "workflow/workflows.h"

using namespace fugue;

namespace {

QByteArray encoded(const QImage &image, const char *format) {
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, format);
    return bytes;
}

QImage picture(QColor color = Qt::red) {
    QImage image(12, 8, QImage::Format_RGB32);
    image.fill(color);
    return image;
}

// A small painted canvas as the bytes of its .ora file (#181).
QByteArray paintBytes() {
    mask::PaintDocument d(12, 8);
    d.addLayer(mask::LayerKind::Picture, "Picture");
    d.addLayer(mask::LayerKind::Paint, "Paint");
    d.brush.color = mask::Rgba{0, 0, 255, 255};
    d.fillRect(1, 1, 4, 4);
    return mask::paintToOra(d).value();
}

bool write(const QString &path, const QByteArray &bytes) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

QByteArray read(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

QStringList names(const QString &folder) { return QDir(folder).entryList(QDir::Files, QDir::Name); }

// Each test has its own pictures folder, so its inputs folder is empty.
struct Pictures {
    QTemporaryDir dir;
    Pictures() { qputenv("XDG_PICTURES_DIR", dir.path().toUtf8()); }
    QString inputs() const { return inputsDir(); }
};

// `<folder>/skills/<name>`, its one reference file holding the name.
void writeSkill(const QString &folder, const QString &name) {
    const QString skill = folder + "/skills/" + name;
    QDir().mkpath(skill + "/references");
    write(skill + "/SKILL.md", "---\nname: " + name.toUtf8() + "\ndescription: d\n---\n");
    write(skill + "/references/r.md", name.toUtf8());
}

Document skillFlow(const QString &skill) {
    return Document::load(QStringLiteral(R"({"fugue": 1, "graph": {"nodes": {
        "w": {"type": "fugue/prompt-skill", "version": "1.0.0", "inputs": {"skill": "%1", "description": "x"}}}}})")
                              .arg(skill).toUtf8()).value();
}

QString skillOf(const Document &document) { return document.graph.nodes.value("w").inputs.value("skill").literal().toString(); }

} // namespace

class TestImageInputs : public QObject {
    Q_OBJECT

private slots:
    void sniffsTheFormatFromTheBytes() {
        QCOMPARE(sniffImage(encoded(picture(), "PNG"))->extension, QString("png"));
        QCOMPARE(sniffImage(encoded(picture(), "JPEG"))->extension, QString("jpg"));
        QCOMPARE(sniffImage(encoded(picture(), "BMP"))->extension, QString("bmp"));
        QCOMPARE(sniffImage(QByteArray("RIFF\0\0\0\0WEBPVP8 ", 16))->mime, QString("image/webp"));
        QVERIFY(!sniffImage("GIF"));
        QVERIFY(!sniffImage("<svg></svg>"));
        QVERIFY(!sniffImage({}));
    }

    void storesTheBytesAsTheyAreNamedByContent() {
        Pictures p;
        const QByteArray jpeg = encoded(picture(), "JPEG");
        const Result<QString> stored = storeImage(jpeg, p.inputs(), FileRoots::forInputs());
        QVERIFY2(stored.ok(), qPrintable(stored.error().message));
        // The real format's extension, the bytes untouched, a name with the hash in it.
        QVERIFY(QRegularExpression("/pasted-\\d{8}-\\d{6}-[0-9a-f]{10}\\.jpg$").match(stored.value()).hasMatch());
        QCOMPARE(read(stored.value()), jpeg);
        QVERIFY(names(p.inputs()).size() == 1);
    }

    void aWrongLabelDoesNotChangeTheRealFormat() {
        Pictures p;
        QMimeData data;
        data.setData("image/png", encoded(picture(), "JPEG")); // labelled PNG, really JPEG
        const Result<QByteArray> bytes = clipboardImageBytes(data);
        QVERIFY(bytes.ok());
        const Result<QString> stored = storeImage(bytes.value(), p.inputs(), FileRoots::forInputs());
        QVERIFY(stored.value().endsWith(".jpg"));
    }

    void theSameBytesAreOneFileWhateverTheyAreCalled() {
        Pictures p;
        const QByteArray png = encoded(picture(), "PNG");
        const FileRoots roots = FileRoots::forInputs();
        const Result<QString> first = storeImage(png, p.inputs(), roots, "holiday photo.png");
        const Result<QString> second = storeImage(png, p.inputs(), roots, "other-name.png");
        const Result<QString> third = storeImage(png, p.inputs(), roots);
        QVERIFY(first.ok() && second.ok() && third.ok());
        QCOMPARE(second.value(), first.value());
        QCOMPARE(third.value(), first.value());
        QCOMPARE(names(p.inputs()).size(), 1);
        QVERIFY(QFileInfo(first.value()).fileName().startsWith("holiday_photo-"));
        // Other bytes are another file.
        QVERIFY(storeImage(encoded(picture(Qt::blue), "PNG"), p.inputs(), roots, "holiday photo.png").ok());
        QCOMPARE(names(p.inputs()).size(), 2);
    }

    // A file is reused only when its bytes are the image's, not by its name and size: a run's
    // Save Image (or anyone) may have planted a file named after the hash of a known image.
    // A symbolic link is never reused, and a planted file is never replaced.
    void aFileNamedByTheHashIsReusedOnlyWithTheSameBytes() {
        Pictures p;
        QTemporaryDir other;
        const QByteArray png = encoded(picture(), "PNG");
        const QString hash = QString::fromLatin1(QCryptographicHash::hash(png, QCryptographicHash::Sha256).toHex().left(10));
        QByteArray fake = png;
        fake[fake.size() - 5] = char(fake.at(fake.size() - 5) ^ 1); // same size, other bytes
        QVERIFY(QDir().mkpath(p.inputs()));
        const QString planted = p.inputs() + "/a-" + hash + ".png";
        QVERIFY(write(planted, fake));
        QVERIFY(write(p.inputs() + "/cat-" + hash + ".png", fake)); // the name the store would write
        QVERIFY(write(other.filePath("real.png"), png));
        QVERIFY(QFile::link(other.filePath("real.png"), p.inputs() + "/b-" + hash + ".png"));
        const FileRoots roots = FileRoots::forInputs();
        const Result<QString> stored = storeImage(png, p.inputs(), roots, "cat.png");
        QVERIFY2(stored.ok(), qPrintable(stored.error().message));
        QCOMPARE(read(stored.value()), png);
        QVERIFY(!QFileInfo(stored.value()).isSymLink());
        QCOMPARE(QFileInfo(stored.value()).absolutePath(), canonicalPath(p.inputs()));
        QCOMPARE(read(planted), fake);
        QCOMPARE(read(p.inputs() + "/cat-" + hash + ".png"), fake);
        // The real one is reused from now on, and a dropped file finds it too.
        QCOMPARE(storeImage(png, p.inputs(), roots).value(), stored.value());
        QCOMPARE(storeImageFile(other.filePath("real.png"), p.inputs(), roots).value(), stored.value());
    }

    void hostileNamesBecomePlainStems() {
        QCOMPARE(safeStem("../../etc/passwd.png"), QString("passwd"));
        QCOMPARE(safeStem("..\\..\\win\\evil.png"), QString("evil"));
        QCOMPARE(safeStem("a\nb\x01\x7f""c.png"), QString("a_b__c"));
        QCOMPARE(safeStem(".hidden.png"), QString("hidden"));
        QCOMPARE(safeStem("..."), QString("image"));
        QCOMPARE(safeStem(""), QString("image"));
        QCOMPARE(safeStem(QString(200, 'x') + ".png").size(), 48);

        Pictures p;
        const Result<QString> stored =
            storeImage(encoded(picture(), "PNG"), p.inputs(), FileRoots::forInputs(), "../../escape\n.png");
        QVERIFY(stored.ok());
        QCOMPARE(QFileInfo(stored.value()).absolutePath(), canonicalPath(p.inputs()));
        QVERIFY(!QFileInfo(p.dir.filePath("escape.png")).exists());
    }

    void refusesWhatIsNotAnImageOrIsAbsurd() {
        Pictures p;
        const FileRoots roots = FileRoots::forInputs();
        QVERIFY(!storeImage("hello", p.inputs(), roots).ok());
        QVERIFY(!storeImage({}, p.inputs(), roots).ok());
        // Right magic, damaged body.
        QVERIFY(!storeImage(QByteArray("\x89PNG\r\n\x1a\nnonsense", 16), p.inputs(), roots).ok());
        QVERIFY(!storeImage(QByteArray(maxImageBytes + 1, 'x'), p.inputs(), roots).ok());
        // A folder and a pipe are not files.
        QVERIFY(!storeImageFile(p.dir.path(), p.inputs(), roots).ok());
        QVERIFY(names(p.inputs()).isEmpty());
        // Outside the roots is permission_denied.
        const Result<QString> outside = storeImage(encoded(picture(), "PNG"), p.dir.filePath("elsewhere"), roots);
        QCOMPARE(outside.error().code, QString("permission_denied"));
    }

    void aDroppedFileIsCopiedByteForByte() {
        Pictures p;
        QTemporaryDir other;
        // A JPEG with trailing bytes a re-encode would lose.
        const QByteArray jpeg = encoded(picture(), "JPEG") + "EXTRA";
        QVERIFY(write(other.filePath("Camera 1.JPG"), jpeg));
        const Result<QString> stored = storeImageFile(other.filePath("Camera 1.JPG"), p.inputs(), FileRoots::forInputs());
        QVERIFY2(stored.ok(), qPrintable(stored.error().message));
        QCOMPARE(read(stored.value()), jpeg);
        QVERIFY(QFileInfo(stored.value()).fileName().startsWith("Camera_1-"));
        QVERIFY(stored.value().endsWith(".jpg"));
    }

    void theClipboardPrefersEncodedBytesAndOnlyThenPixels() {
        const QByteArray png = encoded(picture(), "PNG"), jpeg = encoded(picture(), "JPEG");
        QMimeData both;
        both.setData("image/jpeg", jpeg);
        both.setData("image/png", png);
        QCOMPARE(clipboardImageBytes(both).value(), png);
        QMimeData onlyJpeg;
        onlyJpeg.setData("image/jpeg", jpeg);
        QCOMPARE(clipboardImageBytes(onlyJpeg).value(), jpeg); // never re-encoded
        QMimeData pixels;
        pixels.setImageData(picture());
        const Result<QByteArray> fromPixels = clipboardImageBytes(pixels);
        QCOMPARE(sniffImage(fromPixels.value())->extension, QString("png")); // lossless
        QVERIFY(!clipboardImageBytes(QMimeData()).ok());
        QVERIFY(!clipboardHasImage(QMimeData()));
    }

    // Moving a workflow's inputs never points a node at a name it did not write: a symbolic
    // link (even one that leads nowhere) holds the name, so the copy takes another.
    void movingInputsNeverTakesANameALinkHolds() {
        Pictures p;
        QTemporaryDir place;
        const QByteArray png = encoded(picture(), "PNG");
        const Result<QString> stored = storeImage(png, p.inputs(), FileRoots::forInputs(), "cat.png");
        QVERIFY(stored.ok());
        const QString name = QFileInfo(stored.value()).fileName();
        QVERIFY(QDir().mkpath(place.filePath("inputs")));
        QVERIFY(QFile::link(place.filePath("nowhere.png"), place.filePath("inputs/" + name)));
        Registry registry;
        nodes::addBuiltinNodeTypes(registry);
        Document document = Document::load(QStringLiteral(R"({"fugue": 1, "graph": {"nodes": {
            "src": {"type": "fugue/load-image", "version": "1.0.0", "inputs": {"file": "%1"}}}}})")
                                               .arg(stored.value()).toUtf8()).value();
        const Errors errors = relocateInputs(document, registry, {}, place.filePath("flow.fugue"));
        QVERIFY2(!hasErrors(errors), qPrintable(errors.isEmpty() ? QString() : errors.first().message));
        const QString literal = document.graph.nodes.value("src").inputs.value("file").literal().toString();
        QVERIFY2(literal.startsWith("inputs/") && literal != "inputs/" + name, qPrintable(literal));
        QVERIFY(!QFileInfo(place.filePath(literal)).isSymLink());
        QCOMPARE(read(place.filePath(literal)), png);
        QVERIFY(QFileInfo(place.filePath("inputs/" + name)).isSymLink());
    }

    // A painted mask is an input file as a picture is (#174): saving the workflow to another folder
    // copies it into `inputs/` beside the file and the `mask` input names it there, relative.
    void aPaintedMaskIsCarriedIntoTheInputsFolderOnSave() {
        Pictures p;
        QTemporaryDir place;
        QImage gray(12, 8, QImage::Format_Grayscale8);
        gray.fill(255);
        const QByteArray png = encoded(picture(), "PNG");
        const QByteArray maskPng = encoded(gray, "PNG");
        const Result<QString> photo = storeImage(png, p.inputs(), FileRoots::forInputs(), "cat.png");
        const Result<QString> mask = storeImage(maskPng, p.inputs(), FileRoots::forInputs(), "cat-mask");
        QVERIFY(photo.ok() && mask.ok());
        Registry registry;
        nodes::addBuiltinNodeTypes(registry);
        Document document = Document::load(QStringLiteral(R"({"fugue": 1, "graph": {"nodes": {
            "src": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {"file": "%1", "mask": "%2"}},
            "paint": {"type": "fugue/paint-mask", "version": "1.0.0", "inputs": {"image": {"from": "src.image"}, "mask": "%2"}}}}})")
                                               .arg(photo.value(), mask.value()).toUtf8()).value();
        const Errors errors = relocateInputs(document, registry, {}, place.filePath("flow.fugue"));
        QVERIFY2(!hasErrors(errors), qPrintable(errors.isEmpty() ? QString() : errors.first().message));
        const QString name = QFileInfo(mask.value()).fileName();
        QCOMPARE(document.graph.nodes.value("src").inputs.value("mask").literal().toString(), "inputs/" + name);
        QCOMPARE(document.graph.nodes.value("paint").inputs.value("mask").literal().toString(), "inputs/" + name);
        QCOMPARE(read(place.filePath("inputs/" + name)), maskPng);
        // The picture's file is untouched: the same bytes under the same name.
        QCOMPARE(read(photo.value()), png);
        QCOMPARE(read(place.filePath("inputs/" + QFileInfo(photo.value()).fileName())), png);
    }

    // Relative paths become full ones so a copy of the workflow elsewhere names the same files, the
    // mask's too.
    void aRelativeMaskPathBecomesFullWhenMadeAbsolute() {
        QTemporaryDir place;
        QVERIFY(QDir().mkpath(place.filePath("inputs")));
        const QString where = QDir(place.path()).canonicalPath();
        QVERIFY(write(where + "/inputs/m.png", encoded(picture(), "PNG")));
        Registry registry;
        nodes::addBuiltinNodeTypes(registry);
        Document document = Document::load(QByteArray(R"({"fugue": 1, "graph": {"nodes": {
            "paint": {"type": "fugue/paint-mask", "version": "1.0.0", "inputs": {"mask": "inputs/m.png"}}}}})")).value();
        makeInputsAbsolute(document, registry, where + "/flow.fugue");
        QCOMPARE(document.graph.nodes.value("paint").inputs.value("mask").literal().toString(), where + "/inputs/m.png");
    }

    // The same for a `paint` input (#181): its .ora file is carried into `inputs/` on save.
    void aPaintFileIsCarriedIntoTheInputsFolderOnSave() {
        Pictures p;
        QTemporaryDir place;
        const QByteArray ora = paintBytes();
        const Result<QString> stored = storeImage(ora, p.inputs(), FileRoots::forInputs(), "sketch");
        QVERIFY2(stored.ok(), qPrintable(stored.error().message));
        QVERIFY(stored.value().endsWith(".ora"));
        QCOMPARE(read(stored.value()), ora);
        // The same bytes again are the same file.
        QCOMPARE(storeImage(ora, p.inputs(), FileRoots::forInputs(), "other").value(), stored.value());
        Registry registry;
        nodes::addBuiltinNodeTypes(registry);
        Document document = Document::load(QStringLiteral(R"({"fugue": 1, "graph": {"nodes": {
            "p": {"type": "fugue/paint", "version": "1.0.0", "inputs": {"width": 12, "height": 8, "paint": "%1"}}}}})")
                                               .arg(stored.value()).toUtf8()).value();
        const Errors errors = relocateInputs(document, registry, {}, place.filePath("flow.fugue"));
        QVERIFY2(!hasErrors(errors), qPrintable(errors.isEmpty() ? QString() : errors.first().message));
        const QString name = QFileInfo(stored.value()).fileName();
        QCOMPARE(document.graph.nodes.value("p").inputs.value("paint").literal().toString(), "inputs/" + name);
        QCOMPARE(read(place.filePath("inputs/" + name)), ora);
    }

    // #372: a picture given to a group instance's input is taken in like a Load Image's, through one
    // group or a group in a group; an input wired to no file input, a missing definition and a group that
    // contains itself are left alone.
    void aGroupInstancesPictureIsTakenIn() {
        Pictures p;
        QTemporaryDir folder;
        QVERIFY(QDir().mkpath(folder.filePath("inputs")));
        const QString root = QDir(folder.path()).canonicalPath();
        const QByteArray png = encoded(picture(), "PNG");
        QVERIFY(write(root + "/inputs/a.png", png));
        QVERIFY(write(root + "/inputs/b.png", png));
        QVERIFY(write(root + "/inputs/c.png", png));
        Registry registry;
        nodes::addBuiltinNodeTypes(registry);
        Result<Document> loaded = Document::load(QByteArray(R"({"fugue": 1, "graph": {"nodes": {
            "one": {"type": "local/ref", "version": "1.0.0", "inputs": {"file": "inputs/a.png", "note": "inputs/c.png"}},
            "two": {"type": "local/outer", "version": "1.0.0", "inputs": {"pic": "inputs/b.png"}},
            "gone": {"type": "local/missing", "version": "1.0.0", "inputs": {"file": "inputs/c.png"}},
            "loop": {"type": "local/loop", "version": "1.0.0", "inputs": {"file": "inputs/c.png"}}}},
          "groups": {
            "local/ref": {"version": "1.0.0", "name": "Ref",
              "inputs": [{"name": "file", "targets": ["load.file"]}, {"name": "note", "targets": ["t.text"]}],
              "outputs": [], "nodes": {"load": {"type": "fugue/load-image", "version": "1.1.0", "inputs": {}},
                                       "t": {"type": "fugue/text", "version": "1.0.0", "inputs": {}}}},
            "local/outer": {"version": "1.0.0", "name": "Outer",
              "inputs": [{"name": "pic", "targets": ["inner.file"]}],
              "outputs": [], "nodes": {"inner": {"type": "local/ref", "version": "1.0.0", "inputs": {}}}},
            "local/loop": {"version": "1.0.0", "name": "Loop",
              "inputs": [{"name": "file", "targets": ["me.file"]}],
              "outputs": [], "nodes": {"me": {"type": "local/loop", "version": "1.0.0", "inputs": {}}}}}})"));
        QVERIFY2(loaded.ok(), qPrintable(loaded.errors().isEmpty() ? QString() : loaded.errors().first().message));
        Document document = loaded.value();
        makeInputsAbsolute(document, registry, root + "/flow.fugue");
        const auto text = [&](const char *node, const char *input) {
            return document.graph.nodes.value(node).inputs.value(input).literal().toString();
        };
        QCOMPARE(text("one", "file"), root + "/inputs/a.png");
        QCOMPARE(text("two", "pic"), root + "/inputs/b.png");
        QCOMPARE(text("one", "note"), QString("inputs/c.png"));
        QCOMPARE(text("gone", "file"), QString("inputs/c.png"));
        QCOMPARE(text("loop", "file"), QString("inputs/c.png"));
        const Errors errors = takeInputsFrom(document, registry, root);
        QVERIFY2(!hasErrors(errors), qPrintable(errors.isEmpty() ? QString() : errors.first().message));
        QVERIFY(text("one", "file").startsWith(p.inputs() + "/"));
        QVERIFY(text("two", "pic").startsWith(p.inputs() + "/"));
        QCOMPARE(read(text("one", "file")), png);
        QCOMPARE(read(text("two", "pic")), png);
    }

    void aTemplatesPaintFileIsTakenIn() {
        Pictures p;
        QTemporaryDir folder;
        QVERIFY(QDir().mkpath(folder.filePath("inputs")));
        const QString root = QDir(folder.path()).canonicalPath();
        const QByteArray ora = paintBytes();
        QVERIFY(write(root + "/inputs/sketch.ora", ora));
        Registry registry;
        nodes::addBuiltinNodeTypes(registry);
        Document document = Document::load(QStringLiteral(R"({"fugue": 1, "graph": {"nodes": {
            "p": {"type": "fugue/paint", "version": "1.0.0", "inputs": {"paint": "%1/inputs/sketch.ora"}}}}})")
                                               .arg(root).toUtf8()).value();
        const Errors errors = takeInputsFrom(document, registry, folder.path());
        QVERIFY2(!hasErrors(errors), qPrintable(errors.isEmpty() ? QString() : errors.first().message));
        const QString paint = document.graph.nodes.value("p").inputs.value("paint").literal().toString();
        QVERIFY2(paint.startsWith(p.inputs() + "/") && paint.endsWith(".ora"), qPrintable(paint));
        QCOMPARE(read(paint), ora);
    }

    void aZipThatLooksLikeAPaintFileButIsNotOneIsNotStored() {
        Pictures p;
        QByteArray fake = paintBytes();
        fake.truncate(fake.size() / 2); // the header says paint, the zip is cut
        QVERIFY(!storeImage(fake, p.inputs(), FileRoots::forInputs(), "cut").ok());
        QVERIFY(names(p.inputs()).isEmpty());
    }

    // A template's skills (14.2, Prompt Skill) are kept in a store of the inputs folder when it opens, and a save puts the
    // ones its nodes name into `skills` beside the workflow, never over another skill of the name. A node holds the name.
    void skillsAreTakenInWithATemplateAndSavedBesideTheWorkflow() {
        Pictures p;
        QTemporaryDir folder, place;
        const QString root = QDir(folder.path()).canonicalPath();
        writeSkill(root, "new");
        writeSkill(root, "edit");
        Registry registry;
        nodes::addBuiltinNodeTypes(registry);
        Document document = skillFlow("edit");
        QVERIFY(!hasErrors(takeInputsFrom(document, registry, root, true)));
        QCOMPARE(skillOf(document), QString("edit"));
        const QString store = skillHome({}, document.extra);
        QVERIFY2(store.startsWith(p.inputs() + "/skills-"), qPrintable(store));
        QCOMPARE(skillNames(store), (QStringList{"edit", "new"}));
        QCOMPARE(skillHome({}, document.toJson()), store); // as a run is told it

        QVERIFY(QDir().mkpath(place.filePath("skills/edit")));
        QVERIFY(write(place.filePath("skills/edit/SKILL.md"), "---\nname: mine\ndescription: d\n---\n"));
        QVERIFY(relocateInputs(document, registry, {}, place.filePath("flow.fugue")).isEmpty());
        QCOMPARE(skillOf(document), QString("edit-2"));
        QCOMPARE(read(place.filePath("skills/edit-2/references/r.md")), QByteArray("edit"));
        QVERIFY(!QFileInfo::exists(place.filePath("skills/new"))); // no node names it
        QVERIFY(!document.toJson().contains(kSkillStoreKey));

        // Saved elsewhere again, it comes along; in the same folder nothing moves.
        QTemporaryDir other;
        QVERIFY(relocateInputs(document, registry, place.filePath("flow.fugue"), other.filePath("copy.fugue")).isEmpty());
        QCOMPARE(skillOf(document), QString("edit-2"));
        QVERIFY(QFile::exists(other.filePath("skills/edit-2/SKILL.md")));
        QVERIFY(relocateInputs(document, registry, other.filePath("copy.fugue"), other.filePath("two.fugue")).isEmpty());
        QCOMPARE(QDir(other.filePath("skills")).entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden), QStringList{"edit-2"});
    }

    // A path in a template stays a path no one can follow: nothing outside the template's folder is taken in or resolved.
    void aTemplateThatPointsOutsideItsFolderGetsNoSkill() {
        Pictures p;
        QTemporaryDir dir;
        const QString root = QDir(dir.path()).canonicalPath();
        writeSkill(root + "/private", "secret");
        QVERIFY(QDir().mkpath(root + "/template/skills"));
        QVERIFY(QFile::link(root + "/private/skills/secret", root + "/template/skills/linked"));
        Registry registry;
        nodes::addBuiltinNodeTypes(registry);
        for (const QString &named : {QStringLiteral("../private/skills/secret"), QStringLiteral("linked")}) {
            Document document = skillFlow(named);
            makeInputsAbsolute(document, registry, root + "/template/workflow.fugue");
            QCOMPARE(skillOf(document), named);
            document.extra.insert(kSkillStoreKey, "0123456789"); // nor does it choose its own store
            QVERIFY(!hasErrors(takeInputsFrom(document, registry, root + "/template", true)));
            QCOMPARE(skillOf(document), named);
            QVERIFY(skillHome({}, document.extra).isEmpty());
            QVERIFY(!findSkill(root + "/template", named).ok());
        }
        QVERIFY(!QFileInfo::exists(p.inputs()));
        QVERIFY(skillHome({}, QJsonObject{{kSkillStoreKey, "../../.claude"}}).isEmpty());
    }

    void aSkillThatCannotBeReadIsSaidAndTheSaveGoesOn() {
        Pictures p;
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("old/skills/bad")));
        QVERIFY(write(dir.filePath("old/skills/bad/SKILL.md"), "no frontmatter"));
        QVERIFY(QDir().mkpath(dir.filePath("new")));
        Registry registry;
        nodes::addBuiltinNodeTypes(registry);
        Document document = skillFlow("bad");
        const Errors errors = relocateInputs(document, registry, dir.filePath("old/w.fugue"), dir.filePath("new/w.fugue"));
        QVERIFY(!hasErrors(errors));
        QCOMPARE(errors.value(0).code, QString("skill_invalid"));
        QCOMPARE(errors.value(0).node, QString("w"));
        QCOMPARE(skillOf(document), QString("bad"));
    }

    // A name means the workflow's own skill, else the person's, else the built-in one. One that is refused where it is
    // found is not passed over. A save leaves the last two by name unless the new folder has another of the name.
    void aSkillIsFoundBesideTheWorkflowThenAmongThePersonsThenBuiltIn() {
        Pictures p;
        QTemporaryDir dir, data;
        const QByteArray before = qgetenv("XDG_DATA_HOME");
        qputenv("XDG_DATA_HOME", data.path().toUtf8());
        const auto restore = qScopeGuard([&before] { qputenv("XDG_DATA_HOME", before); });
        const QString root = QDir(dir.path()).canonicalPath();
        const QString home = root + "/flow";
        const QString mine = userSkillsDir();
        QVERIFY(QDir().mkpath(home));
        const auto source = [&home](const QString &name) {
            const Result<FoundSkill> found = locateSkill(home, name);
            return found ? int(found->source) : -1;
        };
        const QString name = "h3-image-edit";
        QCOMPARE(source(name), int(SkillSource::BuiltIn));
        for (const SkillChoice &choice : skillChoices(QString())) {
            QCOMPARE(choice.source, SkillSource::BuiltIn);
            const Result<Skill> skill = readSkill(*findSkill({}, choice.name));
            QVERIFY2(skill.ok(), qPrintable(choice.name));
            QCOMPARE(skill->name, choice.name);
        }
        QCOMPARE(skillChoices(QString()).size(), 6);

        // The person's: a link out of Fugue's data folder is refused, and the built-in one does not stand in.
        writeSkill(root + "/elsewhere", name);
        QVERIFY(QDir().mkpath(mine));
        QVERIFY(QFile::link(root + "/elsewhere/skills/" + name, mine + "/" + name));
        QCOMPARE(source(name), -1);
        QCOMPARE(skillChoices(home).size(), 5);
        QVERIFY(QFile::remove(mine + "/" + name));
        writeSkill(QFileInfo(mine).path() + "/x", name);
        QVERIFY(QDir().rename(QFileInfo(mine).path() + "/x/skills/" + name, mine + "/" + name));
        QCOMPARE(source(name), int(SkillSource::Person));
        // The workflow's own comes first, and a broken or linked one is not passed over either.
        QVERIFY(QDir().mkpath(home + "/skills"));
        QVERIFY(QFile::link(root + "/elsewhere/skills/" + name, home + "/skills/" + name));
        QCOMPARE(source(name), -1);
        QVERIFY(QFile::remove(home + "/skills/" + name));

        // A save into a folder with nothing of the name copies nothing; "Copy to this workflow" does.
        Registry registry;
        nodes::addBuiltinNodeTypes(registry);
        Document document = skillFlow(name);
        QVERIFY(relocateInputs(document, registry, home + "/w.fugue", root + "/to/w.fugue").isEmpty());
        QVERIFY(!QFileInfo::exists(root + "/to/skills"));
        // The copy takes a name of its own: a workflow beside this one still means the person's by the old name.
        const Result<QString> copy = copySkillHere(home, name);
        QVERIFY(copy.ok());
        QCOMPARE(*copy, name + "-2");
        QCOMPARE(source(*copy), int(SkillSource::Workflow));
        QCOMPARE(source(name), int(SkillSource::Person));
        QCOMPARE(read(home + "/skills/" + *copy + "/references/r.md"), name.toUtf8());
        // A built-in one meant, another of its name already there: the built-in one comes along under a new name.
        Document builtIn = skillFlow("h3-image-new-picture");
        writeSkill(root + "/other", "h3-image-new-picture");
        QVERIFY(relocateInputs(builtIn, registry, home + "/w.fugue", root + "/other/w.fugue").isEmpty());
        QCOMPARE(skillOf(builtIn), QString("h3-image-new-picture-2"));
        QVERIFY(read(root + "/other/skills/h3-image-new-picture-2/SKILL.md").contains("MiniMax-H3-Image"));
        // Two workflows in one folder: saving a stranger's, with its own skill under a built-in name, does not change
        // what the name means to the other.
        const QString built = "ming-image-new-picture";
        writeSkill(root + "/stranger", built);
        QVERIFY(QDir().mkpath(root + "/shared"));
        Document stranger = skillFlow(built);
        QVERIFY(relocateInputs(stranger, registry, root + "/stranger/w.fugue", root + "/shared/theirs.fugue").isEmpty());
        QCOMPARE(skillOf(stranger), built + "-2");
        QCOMPARE(locateSkill(root + "/shared", built)->source, SkillSource::BuiltIn);
        // No copy is written through a `skills` that leads elsewhere.
        QVERIFY(QDir().mkpath(root + "/away"));
        QVERIFY(QFile::link(root + "/elsewhere", root + "/away/skills"));
        QVERIFY(!copySkillHere(root + "/away", "h3-image-new-picture").ok());
        QVERIFY(!QFileInfo::exists(root + "/elsewhere/h3-image-new-picture"));
    }

    // Built-in skills are the templates' `skills/`: the fetched online copy's, then the installed one's. A fetched one that
    // cannot be read or leads out does not hide the installed one, and with fetch_templates off only that one counts.
    void aBuiltInSkillComesFromTheFetchedTemplatesThenTheInstalledOnes() {
        QTemporaryDir dir;
        const QString root = QDir(dir.path()).canonicalPath();
        const QByteArray home = qgetenv("FUGUE_HOME"), data = qgetenv("XDG_DATA_HOME"), config = qgetenv("XDG_CONFIG_HOME");
        const auto restore = qScopeGuard([&] {
            const auto put = [](const char *name, const QByteArray &was) { was.isNull() ? qunsetenv(name) : qputenv(name, was); };
            put("FUGUE_HOME", home);
            put("XDG_DATA_HOME", data);
            put("XDG_CONFIG_HOME", config);
        });
        // A root of its own reads its own store, as an installed Fugue reads the shared one.
        qputenv("FUGUE_HOME", root.toUtf8());
        qputenv("XDG_DATA_HOME", (root + "/data").toUtf8());
        qputenv("XDG_CONFIG_HOME", (root + "/config").toUtf8());
        const QString sha(40, 'a');
        const QString store = TemplateFeed::storeDir();
        const QString name = "h3-image-edit";
        QVERIFY(locateSkill({}, name)->commit.isEmpty()); // nothing fetched yet
        writeSkill(store + "/" + sha, name);
        writeSkill(store + "/" + sha, "only-online");
        QVERIFY(write(store + "/current", sha.toLatin1() + "\n"));

        Result<FoundSkill> found = locateSkill({}, name);
        QCOMPARE(found->source, SkillSource::BuiltIn);
        QCOMPARE(found->commit, sha);
        QVERIFY(skillOrigin(*found).contains(sha.left(7)));
        QCOMPARE(skillRecord(name, *found, "v").value("commit").toString(), sha);
        QCOMPARE(locateSkill({}, "only-online")->commit, sha);
        QCOMPARE(skillChoices({}).size(), 7);

        const QString fetched = store + "/" + sha + "/skills/" + name;
        QVERIFY(write(fetched + "/SKILL.md", "no frontmatter"));
        found = locateSkill({}, name);
        QVERIFY(found->commit.isEmpty());
        QVERIFY(readSkill(found->folder).ok());
        QVERIFY(QDir(fetched).removeRecursively());
        writeSkill(root + "/elsewhere", name);
        QVERIFY(QFile::link(root + "/elsewhere/skills/" + name, fetched));
        QVERIFY(locateSkill({}, name)->commit.isEmpty());
        // One only the fetched copy has says why it cannot be read.
        QVERIFY(write(store + "/" + sha + "/skills/only-online/SKILL.md", "no frontmatter"));
        QCOMPARE(locateSkill({}, "only-online")->commit, sha);

        QVERIFY(QDir().mkpath(configDir()));
        QVERIFY(write(configDir() + "/settings.json", R"({"fetch_templates": false})"));
        QVERIFY(!locateSkill({}, "only-online").ok());
        QCOMPARE(skillChoices({}).size(), 6);
    }

    // What a node last ran with is remembered outside the workflow; a changed skill is said, and the old text can be kept.
    void aChangedSkillIsSaidAndThePreviousVersionKept() {
        QTemporaryDir dir, data, state;
        const QByteArray before = qgetenv("XDG_DATA_HOME"), stateBefore = qgetenv("XDG_STATE_HOME");
        qputenv("XDG_DATA_HOME", data.path().toUtf8());
        qputenv("XDG_STATE_HOME", state.path().toUtf8());
        const auto restore = qScopeGuard([&] {
            qputenv("XDG_DATA_HOME", before);
            stateBefore.isNull() ? qunsetenv("XDG_STATE_HOME") : qputenv("XDG_STATE_HOME", stateBefore);
        });
        const QString root = QDir(dir.path()).canonicalPath();
        const QString file = root + "/w.fugue";
        QVERIFY(write(file, "{}"));
        writeSkill(root + "/x", "poster");
        QVERIFY(QDir().mkpath(userSkillsDir()));
        QVERIFY(QDir().rename(root + "/x/skills/poster", userSkillsDir() + "/poster"));
        const auto ran = [&file](const QString &name) {
            const Result<FoundSkill> found = locateSkill(skillHome(file, {}), name);
            const QString version = skillHash(*readSkill(found->folder));
            rememberSkill(file, "g/w", "skill", name, *found, version);
            return version;
        };
        const QString first = ran("poster");
        QVERIFY(!changedSkill(file, "g/w", "skill", "poster"));
        QVERIFY(write(userSkillsDir() + "/poster/references/r.md", "new"));
        std::optional<SkillChange> change = changedSkill(file, "g/w", "skill", "poster");
        QVERIFY(change && change->kept);
        QCOMPARE(change->version, first);
        QVERIFY(!changedSkill(file, "g/w", "skill", "other"));
        QVERIFY(!changedSkill(file, "w", "skill", "poster"));
        QVERIFY(!changedSkill({}, "g/w", "skill", "poster"));

        const Result<QString> kept = keepPreviousSkill(file, "g/w", "skill", "poster");
        QVERIFY(kept.ok());
        QCOMPARE(*kept, QString("poster-2"));
        QCOMPARE(read(root + "/skills/poster-2/references/r.md"), QByteArray("poster"));
        QCOMPARE(read(file), QByteArray("{}")); // nothing is written into the workflow

        // The next run forgets the old text; a skill of the workflow's own is not tracked.
        ran("poster");
        const QString texts = state.path() + "/fugue/skill-memory/texts/";
        QVERIFY(!QFileInfo::exists(texts + first));
        ran("poster-2");
        QVERIFY(!changedSkill(file, "g/w", "skill", "poster"));
        QVERIFY(QDir(texts).entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
    }

    // Nothing a save finds beside the new file is removed or written through: neither a folder of a likely temporary
    // name nor a `skills` that leads elsewhere.
    void savingASkillRemovesAndWritesNothingThroughALink() {
        Pictures p;
        QTemporaryDir dir;
        const QString root = QDir(dir.path()).canonicalPath();
        writeSkill(root + "/old", "foo");
        QVERIFY(QDir().mkpath(root + "/victim"));
        QVERIFY(write(root + "/victim/keep.txt", "keep"));
        QVERIFY(QDir().mkpath(root + "/new/skills"));
        QVERIFY(QFile::link(root + "/victim", root + "/new/skills/foo.part"));
        QVERIFY(QDir().mkpath(root + "/away"));
        QVERIFY(QFile::link(root + "/victim", root + "/away/skills"));
        Registry registry;
        nodes::addBuiltinNodeTypes(registry);

        Document document = skillFlow("foo");
        QVERIFY(relocateInputs(document, registry, root + "/old/w.fugue", root + "/new/w.fugue").isEmpty());
        QCOMPARE(read(root + "/victim/keep.txt"), QByteArray("keep"));
        QCOMPARE(read(root + "/new/skills/foo/references/r.md"), QByteArray("foo"));

        const Errors refused = relocateInputs(document, registry, root + "/old/w.fugue", root + "/away/w.fugue");
        QCOMPARE(refused.value(0).code, QString("skill_invalid"));
        QCOMPARE(QDir(root + "/victim").entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden), QStringList{"keep.txt"});
    }

    // `skills` beside a workflow opens no folder to the file inputs, wherever it leads.
    void aSkillsLinkOpensNoReadRoot() {
        QTemporaryDir dir;
        QVERIFY(QFile::link("/", dir.filePath("skills")));
        QVERIFY(!FileRoots::defaults(dir.path(), dir.filePath("w.fugue")).allowsRead("/etc/hostname"));
    }

    // A template that ships a video (or a song) keeps it where it is: only pictures are taken in.
    void aTemplatesVideoIsNotTakenInAsAnImage() {
        Pictures p;
        QTemporaryDir folder;
        QVERIFY(QDir().mkpath(folder.filePath("inputs")));
        const QString video = QDir(folder.path()).canonicalPath() + "/inputs/clip.mp4";
        QVERIFY(write(video, QByteArray("\0\0\0\x18" "ftypmp42", 12) + QByteArray(100, 'x')));
        Registry registry;
        nodes::addBuiltinNodeTypes(registry);
        Document document = Document::load(QStringLiteral(R"({"fugue": 1, "graph": {"nodes": {
            "src": {"type": "fugue/load-video", "version": "1.0.0", "inputs": {"file": "%1"}}}}})")
                                               .arg(video).toUtf8()).value();
        const Errors errors = takeInputsFrom(document, registry, folder.path());
        QVERIFY2(!hasErrors(errors), qPrintable(errors.isEmpty() ? QString() : errors.first().message));
        QCOMPARE(document.graph.nodes.value("src").inputs.value("file").literal().toString(), video);
        QVERIFY(names(p.inputs()).isEmpty());
    }

    // A file manager's copy also offers decoded pixels: the file, byte for byte, is taken
    // before them (Appendix A: encoded bytes, then files, then pixels).
    void aCopiedFileIsTakenBeforeDecodedPixels() {
        Pictures p;
        QTemporaryDir other;
        const QByteArray jpeg = encoded(picture(), "JPEG") + "EXTRA";
        QVERIFY(write(other.filePath("photo.jpg"), jpeg));
        Registry registry;
        nodes::addBuiltinNodeTypes(registry);
        CanvasModel canvas(&registry);
        ImageInputs inputs(&canvas, &registry);
        QMimeData data;
        data.setImageData(picture(Qt::blue));
        data.setUrls({QUrl::fromLocalFile(other.filePath("photo.jpg"))});
        QVERIFY(inputs.paste(data));
        const Nodes nodes = canvas.document().graph.nodes;
        QCOMPARE(nodes.size(), 1);
        const QString file = nodes.cbegin()->inputs.value("file").literal().toString();
        QVERIFY2(file.endsWith(".jpg"), qPrintable(file));
        QCOMPARE(read(file), jpeg);
    }

    // The media browser's "Send to Load Image" (#133): a new node, or the one selected.
    void aFileSentFromTheBrowserBecomesALoadImage() {
        Pictures p;
        QTemporaryDir other;
        const QByteArray png = encoded(picture(), "PNG");
        QVERIFY(write(other.filePath("out.png"), png));
        QVERIFY(write(other.filePath("note.txt"), "text"));
        Registry registry;
        nodes::addBuiltinNodeTypes(registry);
        CanvasModel canvas(&registry);
        ImageInputs inputs(&canvas, &registry);
        QSignalSpy said(&inputs, &ImageInputs::message);
        QVERIFY(inputs.sendFile(other.filePath("out.png")));
        QCOMPARE(canvas.document().graph.nodes.size(), 1);
        const QString first = canvas.document().graph.nodes.cbegin()->inputs.value("file").literal().toString();
        QVERIFY(first.startsWith(p.inputs())); // a copy in the inputs folder, the original untouched
        QCOMPARE(read(first), png);
        QVERIFY(QFileInfo::exists(other.filePath("out.png")));
        // The new node is selected, so the next image goes into it instead of a second node.
        QVERIFY(inputs.sendFile(other.filePath("out.png")));
        QCOMPARE(canvas.document().graph.nodes.size(), 1);
        said.clear();
        QVERIFY(!inputs.sendFile(other.filePath("note.txt")));
        QCOMPARE(canvas.document().graph.nodes.size(), 1);
        QVERIFY(!said.isEmpty());
    }

    // The picker's thumbnails are file URLs made from the path: #, ? and % are the name.
    void recentInputsCarryAFileUrlOfTheirPath() {
        Pictures p;
        QVERIFY(QDir().mkpath(p.inputs()));
        const QString path = p.inputs() + "/c#1 %41?.png";
        QVERIFY(write(path, encoded(picture(), "PNG")));
        Registry registry;
        nodes::addBuiltinNodeTypes(registry);
        CanvasModel canvas(&registry);
        ImageInputs inputs(&canvas, &registry);
        const QVariantList recent = inputs.recent();
        QCOMPARE(recent.size(), 1);
        QCOMPARE(recent.first().toMap().value("url").toUrl().toLocalFile(), path);
    }

    void recentInputsAreNewestFirstAndCapped() {
        Pictures p;
        const FileRoots roots = FileRoots::forInputs();
        for (int i = 0; i < 60; ++i) {
            const Result<QString> stored = storeImage(encoded(picture(QColor(i, 0, 0)), "PNG"), p.inputs(), roots, "n");
            QVERIFY(stored.ok());
            QFile file(stored.value());
            QVERIFY(file.open(QIODevice::ReadWrite));
            file.setFileTime(QDateTime::fromSecsSinceEpoch(1700000000 + i), QFileDevice::FileModificationTime);
        }
        const QList<RecentInput> recent = recentInputs(48);
        QCOMPARE(recent.size(), 48);
        QVERIFY(recent.first().modified > recent.last().modified);
        QCOMPARE(recent.first().modified, qint64(1700000059) * 1000);
    }
};

QTEST_MAIN(TestImageInputs)
#include "test_image_inputs.moc"
