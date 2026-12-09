// Save Character and Load Character (spec 14.7): a splat kept as a folder in the documents and loaded again.
//
// Seam: the two kernels' run() with a scratch HOME (so the documents folder is the test's own). The splat is a small synthetic one
// written with the header comment a helper's file has and a fitted pose in its meta; the photo and matte are made with libvips.

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>

#include "engine/characters.h"
#include "engine/file_hashes.h"
#include "engine/file_roots.h"
#include "engine/media.h"
#include "engine/paths.h"
#include "engine/registry.h"
#include "engine/splat_file.h"
#include "engine/vips.h"
#include "nodes/builtin.h"
#include "nodes/kernels.h"
#include "nodes/pixel_io.h"

using namespace fugue;
using nodes::Pixels;

namespace {

constexpr int kWidth = 64, kHeight = 48;

const QJsonObject kPose{{"yaw", 20.0}, {"pitch", 7.5}, {"distance", 3.25}, {"width", kWidth}, {"height", kHeight},
                        {"fx", 80.5},  {"fy", 80.5},   {"cx", 31.5},       {"cy", 23.5},      {"iou", 0.93}};

QByteArray bytesOf(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

} // namespace

class TestCharacter : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    Registry m_registry;
    Kernels m_kernels;
    FileHashes m_hashes{m_dir.filePath("hashes.json")};
    int m_runs = 0;
    Value m_splat;
    MediaHandle m_photo, m_matte;

    NodeContext context(const QString &type, Values inputs) {
        const NodeType *nodeType = m_registry.nodeType(type);
        for (const InputSpec &spec : nodeType->inputs)
            if (!inputs.contains(spec.name) && !spec.defaultValue.isUndefined())
                inputs.insert(spec.name, Value(spec.defaultValue));
        NodeContext c;
        c.node = QStringLiteral("node");
        c.type = nodeType;
        c.inputs = inputs;
        c.workDir = m_dir.filePath(QString("work%1").arg(++m_runs));
        QDir().mkpath(c.workDir);
        c.hashes = &m_hashes;
        c.registry = &m_registry;
        c.roots = FileRoots::defaults(m_dir.path());
        return c;
    }
    Result<Values> save(const QString &name, Values more = {}) {
        more.insert("splat", m_splat);
        more.insert("name", Value(name));
        return m_kernels.node("fugue/save-character")->run(context("fugue/save-character", more));
    }
    Result<Values> load(const QString &name) {
        return m_kernels.node("fugue/load-character")->run(context("fugue/load-character", {{"name", Value(name)}}));
    }
    static Pixels pixels(const Value &value) {
        const Result<Pixels> read = nodes::pixelsOf(value, "picture");
        if (!read)
            qFatal("%s", qPrintable(read.errors().first().message));
        return read.value();
    }
    static QString message(const Result<Values> &made) { return made.ok() ? QString() : made.errors().first().message; }

private slots:
    void initTestCase() {
        qputenv("HOME", m_dir.filePath("home").toLocal8Bit()); // the documents folder is under it
        initVips();
        nodes::addBuiltinNodeTypes(m_registry);
        nodes::addBuiltinKernels(m_kernels);

        splats::Cloud cloud;
        for (int i = 0; i < 40; ++i) {
            cloud.xyz.insert(cloud.xyz.end(), {i / 40.0f - 0.5f, (i % 7) / 10.0f - 0.3f, (i % 5) / 20.0f});
            cloud.scale.insert(cloud.scale.end(), {0.06f, 0.05f, 0.04f});
            cloud.rotation.insert(cloud.rotation.end(), {0.9f, 0.1f, 0.2f, 0.3f});
            cloud.colour.insert(cloud.colour.end(), {0.2f + i / 60.0f, 0.5f, 0.8f - i / 60.0f});
            cloud.opacity.push_back(0.9f);
        }
        const QString path = m_dir.filePath("made.ply");
        std::string error;
        if (!splats::write(path.toStdString(), cloud, &error, {"fugue splat {\"camera\":{\"yaw\":20},\"crop\":[0,0,64,48]}", "kept in the header"}))
            qFatal("%s", error.c_str());
        m_splat = Value(QJsonObject{{"data", QStringLiteral("fugue/splat")},
                                    {"path", path},
                                    {"meta", QJsonObject{{"photo", QStringLiteral("abc123")}, {"pose", kPose}}}});

        std::vector<unsigned char> photo, matte;
        for (int y = 0; y < kHeight; ++y)
            for (int x = 0; x < kWidth; ++x) {
                const bool inside = x >= 20 && x < 44 && y >= 10 && y < 38;
                photo.insert(photo.end(), {static_cast<unsigned char>(x * 3), static_cast<unsigned char>(y * 5), 77, static_cast<unsigned char>(inside ? 255 : 90)});
                matte.push_back(inside ? 255 : 0);
            }
        const QString photoFile = m_dir.filePath("photo.png"), matteFile = m_dir.filePath("matte.png");
        vips::VImage::new_from_memory(photo.data(), photo.size(), kWidth, kHeight, 4, VIPS_FORMAT_UCHAR)
            .copy(vips::VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB))
            .write_to_file(QFile::encodeName(photoFile).constData());
        vips::VImage::new_from_memory(matte.data(), matte.size(), kWidth, kHeight, 1, VIPS_FORMAT_UCHAR)
            .copy(vips::VImage::option()->set("interpretation", VIPS_INTERPRETATION_B_W))
            .write_to_file(QFile::encodeName(matteFile).constData());
        m_photo = MediaHandle::probe(MediaType::Image, photoFile, m_hashes).value();
        m_matte = MediaHandle::probe(MediaType::Image, matteFile, m_hashes).value();
    }

    void aSavedCharacterComesBackWithItsSplatPoseAndPictures() {
        const Result<Values> saved = save("Ada 2.0", {{"photo", Value(m_photo)}, {"matte", Value(m_matte)}, {"notes", Value(QStringLiteral("front view, straightened"))}});
        QVERIFY2(saved.ok(), qPrintable(message(saved)));
        const QString folder = characterFolder("Ada 2.0");
        QCOMPARE(saved.value().value("path").text(), folder);
        for (const char *leaf : {kCharacterSplat, kCharacterPhoto, kCharacterMatte, kCharacterMeta})
            QVERIFY2(QFileInfo::exists(folder + "/" + leaf), leaf);

        const Result<Values> loaded = load("Ada 2.0");
        QVERIFY2(loaded.ok(), qPrintable(message(loaded)));
        const QJsonObject splat = loaded.value().value("splat").json().toObject();
        QCOMPARE(splat.value("data").toString(), QStringLiteral("fugue/splat"));
        QCOMPARE(bytesOf(splat.value("path").toString()), bytesOf(m_splat.json().toObject().value("path").toString()));
        QVERIFY(bytesOf(splat.value("path").toString()).contains("kept in the header"));
        QCOMPARE(splat.value("meta").toObject().value("pose").toObject(), kPose);
        QCOMPARE(splat.value("meta").toObject().value("photo").toString(), QStringLiteral("abc123"));
        QCOMPARE(pixels(loaded.value().value("photo")).data, pixels(Value(m_photo)).data);
        QCOMPARE(pixels(loaded.value().value("matte")).data, pixels(Value(m_matte)).data);
        QCOMPARE(loaded.value().value("notes").text(), QStringLiteral("front view, straightened"));

        const QJsonObject record = QJsonDocument::fromJson(bytesOf(folder + "/meta.json")).object();
        QCOMPARE(record.value("name").toString(), QStringLiteral("Ada 2.0"));
        QVERIFY(QDateTime::fromString(record.value("created").toString(), Qt::ISODate).isValid());
        QVERIFY(record.contains("fugue"));
        QCOMPARE(record.value("meta").toObject().value("pose").toObject(), kPose);
    }

    // #1096: a project's documents folder may be anywhere (/mnt/windows/fugue/test3/test3/documents): Save Character writes it,
    // so Load Character and the picker's list read it, whatever the home folder is.
    void aDocumentsFolderOutsideTheHomeSavesLoadsAndLists() {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        qputenv("FUGUE_HOME", root.path().toLocal8Bit());
        const auto restore = qScopeGuard([] { qunsetenv("FUGUE_HOME"); });
        QDir().mkpath(documentsDir());
        QVERIFY(!isInside(canonicalPath(documentsDir()), canonicalPath(QDir::homePath())));

        const Result<Values> saved = save("Outside", {{"photo", Value(m_photo)}});
        QVERIFY2(saved.ok(), qPrintable(message(saved)));
        QCOMPARE(saved.value().value("path").text(), root.path() + "/documents/characters/Outside");
        QCOMPARE(characterNames(), QStringList{"Outside"});

        const Result<Values> loaded = load("Outside");
        QVERIFY2(loaded.ok(), qPrintable(message(loaded)));
        QCOMPARE(bytesOf(loaded.value().value("splat").json().toObject().value("path").toString()),
                 bytesOf(characterFolder("Outside") + "/" + kCharacterSplat));
        QCOMPARE(bytesOf(characterFolder("Outside") + "/" + kCharacterSplat), bytesOf(m_splat.json().toObject().value("path").toString()));
        QCOMPARE(pixels(loaded.value().value("photo")).data, pixels(Value(m_photo)).data);
    }

    void aLoadedSplatRendersLikeTheOriginal() {
        QVERIFY(save("Render me").ok());
        const Result<Values> loaded = load("Render me");
        QVERIFY(loaded.ok());
        const auto render = [&](const Value &splat) {
            const Result<Values> made = m_kernels.node("fugue/render-splat")
                                            ->run(context("fugue/render-splat", {{"splat", splat}, {"azimuth", Value(25.0)}, {"elevation", Value(-10.0)}}));
            if (!made)
                qFatal("%s", qPrintable(message(made)));
            return made.value();
        };
        const Values original = render(m_splat), again = render(loaded.value().value("splat"));
        const Pixels view = pixels(original.value("view"));
        QCOMPARE(pixels(again.value("view")).data, view.data);
        QCOMPARE(pixels(again.value("mask")).data, pixels(original.value("mask")).data);
        QVERIFY(*std::max_element(view.data.begin(), view.data.end()) > 0.1f); // it drew something
    }

    void anExistingNameIsKeptUnlessOverwriteIsOn() {
        QVERIFY(save("Twice", {{"photo", Value(m_photo)}, {"notes", Value(QStringLiteral("first"))}}).ok());
        const QByteArray before = bytesOf(characterFolder("Twice") + "/meta.json");
        const Result<Values> refused = save("Twice", {{"notes", Value(QStringLiteral("second"))}});
        QVERIFY(!refused.ok());
        QCOMPARE(refused.errors().first().input, QStringLiteral("name"));
        QVERIFY(refused.errors().first().message.endsWith('.'));
        QCOMPARE(bytesOf(characterFolder("Twice") + "/meta.json"), before);

        const Result<Values> replaced = save("Twice", {{"matte", Value(m_matte)}, {"notes", Value(QStringLiteral("second"))}, {"overwrite", Value(true)}});
        QVERIFY2(replaced.ok(), qPrintable(message(replaced)));
        const Result<Values> loaded = load("Twice");
        QVERIFY(loaded.ok());
        QCOMPARE(loaded.value().value("notes").text(), QStringLiteral("second"));
        QVERIFY(loaded.value().contains("matte"));
        QVERIFY(!loaded.value().contains("photo")); // the first save's photo is not left beside the second
    }

    void aNameThatIsNotPlainIsRefusedWithASentence() {
        const QString before = QDir(charactersDir()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).join(',');
        for (const QString &name : {QString("../escape"), QString("a/b"), QString(".."), QString("a..b"), QString(".hidden"), QString("back\\slash"),
                                    QString(), QString("   "), QString("colon:name"), QString(65, QChar('x'))}) {
            const Result<Values> made = save(name);
            QVERIFY2(!made.ok(), qPrintable(name));
            QCOMPARE(made.errors().first().input, QStringLiteral("name"));
            QVERIFY2(made.errors().first().message.endsWith('.'), qPrintable(made.errors().first().message));
            QVERIFY(!load(name).ok());
        }
        QCOMPARE(QDir(charactersDir()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).join(','), before);
        QVERIFY(!QFileInfo::exists(documentsDir() + "/escape"));
        QVERIFY(save(QString(64, QChar('x'))).ok()); // the longest name
        const NodeContext c = context("fugue/save-character", {{"name", Value(QStringLiteral("a/b"))}});
        QVERIFY(!m_kernels.node("fugue/save-character")->check(c).isEmpty()); // said before a run
    }

    void aMissingCharacterIsASentenceThatNamesWhatIsKept() {
        QVERIFY(save("Kept one").ok());
        const Result<Values> made = load("Nobody");
        QVERIFY(!made.ok());
        QCOMPARE(made.errors().first().input, QStringLiteral("name"));
        QVERIFY(made.errors().first().message.endsWith('.'));
        QVERIFY(made.errors().first().hint.contains("Kept one"));
        QDir().mkpath(characterFolder("Empty folder")); // a folder with no splat is no character
        QVERIFY(!load("Empty folder").ok());
        const QStringList names = characterNames();
        QVERIFY(names.contains("Kept one"));
        QVERIFY(!names.contains("Empty folder"));
        QCOMPARE(names, [&] { QStringList sorted = names; sorted.sort(Qt::CaseInsensitive); return sorted; }());
    }

    void aCharacterWithoutPicturesGivesEmptyOutputsAndASavedOverItIsNotServedStale() {
        QVERIFY(save("Plain").ok());
        const NodeContext c = context("fugue/load-character", {{"name", Value(QStringLiteral("Plain"))}});
        const QString key = m_kernels.node("fugue/load-character")->keyExtraFor(c);
        const Result<Values> loaded = load("Plain");
        QVERIFY(loaded.ok());
        QVERIFY(!loaded.value().contains("photo"));
        QVERIFY(!loaded.value().contains("matte"));
        QCOMPARE(loaded.value().value("notes").text(), QString());
        QVERIFY(loaded.value().value("splat").json().toObject().value("meta").toObject().contains("pose"));

        QVERIFY(save("Plain", {{"notes", Value(QStringLiteral("longer notes"))}, {"photo", Value(m_photo)}, {"overwrite", Value(true)}}).ok());
        QVERIFY(m_kernels.node("fugue/load-character")->keyExtraFor(c) != key);
    }
};

QTEST_GUILESS_MAIN(TestCharacter)
#include "test_character.moc"
