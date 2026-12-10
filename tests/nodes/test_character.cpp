// Save Character, Load Character and Add View (spec 14.7): a splat kept as a folder in the documents and loaded again, and training views added to a folder.
//
// Seam: the two kernels' run() with a scratch HOME (so the documents folder is the test's own). The splat is a small synthetic one
// written with the header comment a helper's file has and a fitted pose in its meta; the photo and matte are made with libvips.

#include <QDir>
#include <QFile>
#include <QJsonArray>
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
#include "nodes/camera_view.h"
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
    Result<Values> addView(const QString &name, const MediaHandle &picture, Values more = {}) {
        more.insert("character", Value(name));
        more.insert("picture", Value(picture));
        return m_kernels.node("fugue/add-view")->run(context("fugue/add-view", more));
    }
    // A small picture with an alpha channel that differs with `seed`.
    MediaHandle viewPicture(int seed) {
        std::vector<unsigned char> rgba;
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x)
                rgba.insert(rgba.end(), {static_cast<unsigned char>(x * 9 + seed), static_cast<unsigned char>(y * 7), static_cast<unsigned char>(seed * 40),
                                         static_cast<unsigned char>(x > 3 && y > 3 ? 255 : 0)});
        const QString file = m_dir.filePath(QString("view%1.png").arg(seed));
        vips::VImage::new_from_memory(rgba.data(), rgba.size(), 16, 16, 4, VIPS_FORMAT_UCHAR)
            .copy(vips::VImage::option()->set("interpretation", VIPS_INTERPRETATION_sRGB))
            .write_to_file(QFile::encodeName(file).constData());
        return MediaHandle::probe(MediaType::Image, file, m_hashes).value();
    }
    static QJsonArray viewList(const QString &name) { return QJsonDocument::fromJson(bytesOf(characterFolder(name) + "/views.json")).array(); }
    static QStringList pngsOf(const QString &name) { return QDir(characterFolder(name) + "/views").entryList({"*.png"}, QDir::Files, QDir::Name); }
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
        // The scheduler fails a node that returns nothing for an output that is not optional: a character saved without them must load.
        const NodeType *type = m_registry.nodeType(QStringLiteral("fugue/load-character"));
        QVERIFY(type->output(QStringLiteral("photo"))->optional && type->output(QStringLiteral("matte"))->optional);
        QCOMPARE(loaded.value().value("notes").text(), QString());
        QVERIFY(loaded.value().value("splat").json().toObject().value("meta").toObject().contains("pose"));

        QVERIFY(save("Plain", {{"notes", Value(QStringLiteral("longer notes"))}, {"photo", Value(m_photo)}, {"overwrite", Value(true)}}).ok());
        QVERIFY(m_kernels.node("fugue/load-character")->keyExtraFor(c) != key);
    }
    void threeViewsAddedOneTwiceWithAChangedWeightAreStillThreeAndReadBack() {
        const MediaHandle a = viewPicture(1), b = viewPicture(2), c = viewPicture(3);
        const Values front{{"azimuth", Value(0.0)}, {"weight", Value(1.0)}};
        const Values side{{"azimuth", Value(90.0)}, {"elevation", Value(-10.0)}, {"distance", Value(0.8)}, {"x", Value(0.25)}, {"w", Value(0.5)}, {"weight", Value(2.0)}};
        const Values back{{"azimuth", Value(180.0)}, {"roll", Value(5.0)}, {"target_y", Value(0.1)}, {"lens", Value(1.5)}, {"fade_bottom", Value(0.3)}, {"enabled", Value(false)}};
        QVERIFY(!QFileInfo::exists(characterFolder("Fresh")));
        Result<Values> made = addView("Fresh", a, front);
        QVERIFY2(made.ok(), qPrintable(message(made)));
        QCOMPARE(made.value().value("character").text(), QStringLiteral("Fresh")); // chains into the next Add View
        QVERIFY(addView(made.value().value("character").text(), b, side).ok());
        QVERIFY(addView("Fresh", c, back).ok());
        QCOMPARE(viewList("Fresh").size(), 3);
        QVERIFY(addView("Fresh", a, {{"azimuth", Value(0.0)}, {"weight", Value(4.0)}, {"fade_bottom", Value(0.2)}}).ok()); // the first again, weight changed
        QVERIFY(!QFileInfo::exists(characterFolder("Fresh") + "/" + kCharacterSplat)); // a folder of views only
        QVERIFY(!characterNames().contains("Fresh"));

        const QJsonArray list = viewList("Fresh");
        QCOMPARE(list.size(), 3);
        const std::array<MediaHandle, 3> pictures{a, b, c};
        const std::array<double, 3> azimuths{0, 90, 180}, weights{4, 2, 1};
        QCOMPARE(pngsOf("Fresh").size(), 3);
        for (int i = 0; i < 3; ++i) {
            const QJsonObject entry = list.at(i).toObject();
            QCOMPARE(entry.value("id").toString().size(), 12);
            QCOMPARE(entry.value("file").toString(), QString("views/%1.png").arg(entry.value("id").toString()));
            QCOMPARE(entry.value("camera").toObject().value("azimuth").toDouble(), azimuths[i]);
            QCOMPARE(entry.value("weight").toDouble(), weights[i]);
            const MediaHandle stored = MediaHandle::probe(MediaType::Image, characterFolder("Fresh") + "/" + entry.value("file").toString(), m_hashes).value();
            const Pixels got = pixels(Value(stored));
            QCOMPARE(got.channels, 4);
            QCOMPARE(got.data, pixels(Value(pictures[i])).data);
        }
        const QJsonObject side1 = list.at(1).toObject();
        QCOMPARE(side1.value("camera").toObject(), (QJsonObject{{"azimuth", 90}, {"elevation", -10}, {"roll", 0}, {"distance", 0.8}, {"target_x", 0}, {"target_y", 0}, {"target_z", 0}, {"lens", 1}}));
        QCOMPARE(side1.value("window").toObject(), (QJsonObject{{"x", 0.25}, {"y", 0}, {"w", 0.5}, {"h", 1}}));
        QCOMPARE(list.at(0).toObject().value("fade_bottom").toDouble(), 0.2);
        QVERIFY(list.at(0).toObject().value("enabled").toBool());
        QVERIFY(!list.at(2).toObject().value("enabled").toBool());
        QCOMPARE(list.at(2).toObject().value("camera").toObject().value("lens").toDouble(), 1.5);
        QCOMPARE(list.at(2).toObject().value("fade_bottom").toDouble(), 0.3);
    }

    void aViewAddedToASavedCharacterLeavesItsFilesAlone() {
        QVERIFY(save("Kept").ok());
        const QByteArray meta = bytesOf(characterFolder("Kept") + "/meta.json"), splat = bytesOf(characterFolder("Kept") + "/splat.ply");
        QVERIFY(addView("Kept", viewPicture(4)).ok());
        QCOMPARE(bytesOf(characterFolder("Kept") + "/meta.json"), meta);
        QCOMPARE(bytesOf(characterFolder("Kept") + "/splat.ply"), splat);
        QVERIFY(load("Kept").ok());
        QCOMPARE(viewList("Kept").size(), 1);
    }

    // What Remove Background makes: color with a mask joined as the fourth band is a "multiband" image, for which VImage::has_alpha()
    // says no. Four bands are a picture with alpha all the same.
    void aPictureWithFourBandsButNoColourInterpretationHasAlpha() {
        std::vector<unsigned char> rgba;
        for (int i = 0; i < 16 * 16; ++i)
            rgba.insert(rgba.end(), {10, 20, 30, static_cast<unsigned char>(i % 16 > 3 ? 255 : 0)});
        const vips::VImage joined = vips::VImage::new_from_memory(rgba.data(), rgba.size(), 16, 16, 4, VIPS_FORMAT_UCHAR)
                                        .copy(vips::VImage::option()->set("interpretation", VIPS_INTERPRETATION_MULTIBAND));
        QVERIFY(!joined.has_alpha()); // the premise: libvips would have refused it
        const Result<MediaHandle> held = MediaHandle::fromImage(joined);
        QVERIFY(held.ok());
        const Result<Values> made = addView("Cutout", held.value());
        QVERIFY2(made.ok(), qPrintable(message(made)));
        QCOMPARE(viewList("Cutout").size(), 1);
    }

    void aViewThatIsNotValidIsRefusedWithASentenceAndMakesNothing() {
        const MediaHandle good = viewPicture(5);
        const auto refused = [&](const QString &name, const MediaHandle &picture, const Values &more, const QString &input) {
            const Result<Values> made = addView(name, picture, more);
            QVERIFY2(!made.ok(), qPrintable(input));
            QCOMPARE(made.errors().first().input, input);
            QVERIFY2(made.errors().first().message.endsWith('.'), qPrintable(made.errors().first().message));
            QVERIFY(!QFileInfo::exists(characterFolder("Never")));
        };
        refused("Never", m_matte, {}, "picture");                                      // no alpha
        refused("Never", good, {{"weight", Value(0.0)}}, "weight");
        refused("Never", good, {{"weight", Value(-1.0)}}, "weight");
        refused("Never", good, {{"fade_bottom", Value(1.0)}}, "fade_bottom");
        refused("Never", good, {{"x", Value(0.6)}, {"w", Value(0.5)}}, "w");
        refused("Never", good, {{"h", Value(0.0)}}, "h");
        const QString before = QDir(charactersDir()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).join(',');
        for (const QString &name : {QString("../escape"), QString("a/b"), QString(".."), QString(), QString(65, QChar('x'))})
            refused(name, good, {}, "character");
        QCOMPARE(QDir(charactersDir()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).join(','), before);
        const NodeContext c = context("fugue/add-view", {{"character", Value(QStringLiteral("a/b"))}});
        QVERIFY(!m_kernels.node("fugue/add-view")->check(c).isEmpty()); // said before a run
    }

    void linksInTheCharacterFolderAreNotFollowed() {
        QTemporaryDir outside;
        QVERIFY(outside.isValid());
        QDir().mkpath(characterFolder("Linked"));
        QVERIFY(QFile::link(outside.path(), characterFolder("Linked") + "/views"));
        QVERIFY(!addView("Linked", viewPicture(6)).ok());
        QVERIFY(QDir(outside.path()).isEmpty());

        QVERIFY(QFile::link(outside.path(), characterFolder("Redirected")));
        QVERIFY(!addView("Redirected", viewPicture(6)).ok());
        QVERIFY(QDir(outside.path()).isEmpty());
    }

    void aListThatCannotBeReadIsKeptAndSaidSo() {
        QVERIFY(addView("Broken list", viewPicture(7)).ok());
        QFile list(characterFolder("Broken list") + "/views.json");
        QVERIFY(list.open(QIODevice::WriteOnly | QIODevice::Truncate));
        list.write("{not a list");
        list.close();
        const Result<Values> made = addView("Broken list", viewPicture(8));
        QVERIFY(!made.ok());
        QVERIFY(made.errors().first().message.contains("views.json"));
        QCOMPARE(bytesOf(list.fileName()), QByteArray("{not a list"));
    }

    // #1109: a linked camera is the view's camera and window, over the node's own numbers: the entry (and so its id) is what the same
    // numbers typed in make; a window outside the view is refused from the camera too, and not judged before the camera is known.
    void aLinkedCameraReplacesTheViewsOwnCameraAndWindow() {
        view3d::Camera camera;
        camera.azimuth = 30;
        camera.elevation = -5;
        camera.roll = 2;
        camera.distance = 0.8;
        camera.targetX = 0.1;
        camera.targetY = 0.2;
        camera.targetZ = -0.1;
        camera.lens = 1.5;
        const view3d::Window window{0.1, 0.2, 0.5, 0.6};
        const Result<Value> value = nodes::writeCameraValue(m_dir.path(), camera, window);
        QVERIFY(value.ok());
        const MediaHandle picture = viewPicture(61);
        QVERIFY(addView("ViaCamera", picture, {{"camera", value.value()}, {"azimuth", Value(99.0)}, {"w", Value(0.25)}}).ok());
        QVERIFY(addView("Typed", picture, {{"azimuth", Value(30.0)}, {"elevation", Value(-5.0)}, {"roll", Value(2.0)}, {"distance", Value(0.8)}, {"target_x", Value(0.1)},
                                           {"target_y", Value(0.2)}, {"target_z", Value(-0.1)}, {"lens", Value(1.5)}, {"x", Value(0.1)}, {"y", Value(0.2)},
                                           {"w", Value(0.5)}, {"h", Value(0.6)}}).ok());
        const QJsonObject via = viewList("ViaCamera").first().toObject(), typed = viewList("Typed").first().toObject();
        QCOMPARE(via, typed);
        QCOMPARE(via.value("camera").toObject().value("azimuth").toDouble(), 30.0);

        const view3d::Window outside{0.8, 0.0, 0.5, 1.0}; // 0.8 + 0.5 is past the view's edge
        const Result<Value> wide = nodes::writeCameraValue(m_dir.path(), camera, outside);
        const Result<Values> refused = addView("ViaCamera", picture, {{"camera", wide.value()}});
        QVERIFY(!refused.ok());
        QCOMPARE(refused.errors().first().input, QStringLiteral("camera")); // the window is the camera's, not this node's input
        QStringList written = value.value().json().toObject().value("meta").toObject().keys(), named = nodes::cameraNumberNames();
        written.sort();
        named.sort();
        QCOMPARE(written, named); // the one list of the numbers a camera value carries
        NodeContext check = context("fugue/add-view", {{"character", Value(QStringLiteral("ViaCamera"))}, {"x", Value(5.0)}});
        QVERIFY(!m_kernels.node("fugue/add-view")->check(check).isEmpty()); // its own window is judged...
        check.linkedInputs.insert("camera");
        QVERIFY(m_kernels.node("fugue/add-view")->check(check).isEmpty()); // ... until a camera that will replace it is wired in
        QVERIFY(m_kernels.node("fugue/add-view")->unkeyedInputs(check).isEmpty()); // a camera with no value yet replaces nothing: the numbers are keyed
        check.inputs.insert("camera", wide.value());
        QVERIFY(m_kernels.node("fugue/add-view")->unkeyedInputs(check).contains("azimuth")); // a linked camera replaces the numbers: not in the key
        const Result<Values> notCamera = addView("ViaCamera", picture, {{"camera", m_splat}});
        QVERIFY(!notCamera.ok());
        QCOMPARE(notCamera.errors().first().input, QStringLiteral("camera"));
    }

    // #1100: Add View x3, then Save (over the views-only folder, no Overwrite), then Load: the pictures, cameras, weights and order come back.
    void threeViewsSavedAndLoadedComeBackWithTheirCamerasWeightsAndOrder() {
        const std::array<MediaHandle, 3> pictures{viewPicture(11), viewPicture(12), viewPicture(13)};
        const std::array<Values, 3> more{Values{{"azimuth", Value(0.0)}, {"weight", Value(1.5)}},
                                         Values{{"azimuth", Value(90.0)}, {"elevation", Value(-10.0)}, {"distance", Value(0.8)}, {"x", Value(0.25)}, {"w", Value(0.5)}, {"fade_bottom", Value(0.3)}},
                                         Values{{"azimuth", Value(180.0)}, {"roll", Value(5.0)}, {"target_y", Value(0.1)}, {"lens", Value(1.5)}, {"weight", Value(3.0)}}};
        for (int i = 0; i < 3; ++i)
            QVERIFY(addView("Viewed", pictures[i], more[i]).ok());
        QVERIFY(!characterNames().contains("Viewed")); // views only: not listed, not loadable
        QVERIFY(!load("Viewed").ok());
        const QByteArray list = bytesOf(characterFolder("Viewed") + "/views.json");

        const Result<Values> saved = save("Viewed"); // no Overwrite: a folder with no splat is not a saved character yet
        QVERIFY2(saved.ok(), qPrintable(message(saved)));
        QCOMPARE(bytesOf(characterFolder("Viewed") + "/views.json"), list);
        QCOMPARE(pngsOf("Viewed").size(), 3);
        QVERIFY(characterNames().contains("Viewed"));
        const Result<Values> refused = save("Viewed"); // now it is saved, and needs Overwrite
        QVERIFY(!refused.ok());
        QCOMPARE(refused.errors().first().input, QStringLiteral("name"));

        const auto expectViews = [&](const Result<Values> &loaded) {
            QVERIFY2(loaded.ok(), qPrintable(message(loaded)));
            const Value views = loaded.value().value("views");
            QVERIFY(views.isList());
            QCOMPARE(views.items().size(), 3);
            for (int i = 0; i < 3; ++i)
                QCOMPARE(pixels(views.items().at(i)).data, pixels(Value(pictures[i])).data);
            const QJsonArray settings = QJsonDocument::fromJson(loaded.value().value("views_json").text().toUtf8()).array();
            QCOMPARE(settings.size(), 3);
            const std::array<double, 3> azimuths{0, 90, 180}, weights{1.5, 1, 3}, fades{0, 0.3, 0};
            for (int i = 0; i < 3; ++i) {
                const QJsonObject entry = settings.at(i).toObject();
                QCOMPARE(entry.keys(), (QStringList{"camera", "fade_bottom", "weight", "window"}));
                QCOMPARE(entry.value("camera").toObject().value("azimuth").toDouble(), azimuths[i]);
                QCOMPARE(entry.value("weight").toDouble(), weights[i]);
                QCOMPARE(entry.value("fade_bottom").toDouble(), fades[i]);
            }
            QCOMPARE(settings.at(1).toObject().value("window").toObject(), (QJsonObject{{"x", 0.25}, {"y", 0}, {"w", 0.5}, {"h", 1}}));
            QCOMPARE(settings.at(1).toObject().value("camera").toObject(),
                     (QJsonObject{{"azimuth", 90}, {"elevation", -10}, {"roll", 0}, {"distance", 0.8}, {"target_x", 0}, {"target_y", 0}, {"target_z", 0}, {"lens", 1}}));
            QCOMPARE(settings.at(2).toObject().value("camera").toObject().value("lens").toDouble(), 1.5);
            QCOMPARE(settings.at(2).toObject().value("camera").toObject().value("roll").toDouble(), 5.0);
        };
        expectViews(load("Viewed"));
        QVERIFY(load("Viewed").value().contains("splat"));

        // Overwrite replaces the character but never the views.
        QVERIFY(save("Viewed", {{"notes", Value(QStringLiteral("again"))}, {"overwrite", Value(true)}}).ok());
        QCOMPARE(bytesOf(characterFolder("Viewed") + "/views.json"), list);
        QCOMPARE(pngsOf("Viewed").size(), 3);
        expectViews(load("Viewed"));
    }

    void aDisabledViewIsLeftOutAndTheOthersKeepTheirOrder() {
        const MediaHandle a = viewPicture(21), b = viewPicture(22), c = viewPicture(23);
        QVERIFY(addView("Some off", a, {{"azimuth", Value(10.0)}}).ok());
        QVERIFY(addView("Some off", b, {{"azimuth", Value(20.0)}, {"enabled", Value(false)}}).ok());
        QVERIFY(addView("Some off", c, {{"azimuth", Value(30.0)}}).ok());
        QVERIFY(save("Some off").ok());
        const Result<Values> loaded = load("Some off");
        QVERIFY2(loaded.ok(), qPrintable(message(loaded)));
        QCOMPARE(loaded.value().value("views").items().size(), 2);
        QCOMPARE(pixels(loaded.value().value("views").items().at(1)).data, pixels(Value(c)).data);
        const QJsonArray settings = QJsonDocument::fromJson(loaded.value().value("views_json").text().toUtf8()).array();
        QCOMPARE(settings.size(), 2);
        QCOMPARE(settings.at(0).toObject().value("camera").toObject().value("azimuth").toDouble(), 10.0);
        QCOMPARE(settings.at(1).toObject().value("camera").toObject().value("azimuth").toDouble(), 30.0);
    }

    void aCharacterWithNoViewsGivesAnEmptyListAndEmptyText() {
        QVERIFY(save("No views").ok());
        const Result<Values> loaded = load("No views");
        QVERIFY2(loaded.ok(), qPrintable(message(loaded)));
        QVERIFY(loaded.value().value("views").isList());
        QVERIFY(loaded.value().value("views").items().isEmpty());
        QCOMPARE(loaded.value().value("views_json").text(), QStringLiteral("[]"));
    }

    void aViewListOrPictureThatCannotBeReadIsAnErrorNamingTheFile() {
        QVERIFY(addView("Damaged", viewPicture(31)).ok());
        QVERIFY(save("Damaged").ok());
        const QString picture = characterFolder("Damaged") + "/" + viewList("Damaged").at(0).toObject().value("file").toString();
        QVERIFY(QFile::remove(picture));
        Result<Values> loaded = load("Damaged");
        QVERIFY(!loaded.ok());
        QVERIFY2(loaded.errors().first().message.contains(picture), qPrintable(loaded.errors().first().message));

        QFile list(characterFolder("Damaged") + "/views.json");
        QVERIFY(list.open(QIODevice::WriteOnly | QIODevice::Truncate));
        list.write("{not a list");
        list.close();
        loaded = load("Damaged");
        QVERIFY(!loaded.ok());
        QVERIFY(loaded.errors().first().message.contains("views.json"));

        QVERIFY(list.open(QIODevice::WriteOnly | QIODevice::Truncate));
        list.write(R"([{"file": "../../etc/passwd", "enabled": true}])");
        list.close();
        QVERIFY(!load("Damaged").ok());
    }

    void addingAViewChangesLoadCharactersKey() {
        QVERIFY(save("Keyed").ok());
        const NodeContext c = context("fugue/load-character", {{"name", Value(QStringLiteral("Keyed"))}});
        const Kernels &kernels = m_kernels;
        const QString none = kernels.node("fugue/load-character")->keyExtraFor(c);
        QVERIFY(addView("Keyed", viewPicture(41)).ok());
        const QString one = kernels.node("fugue/load-character")->keyExtraFor(c);
        QVERIFY(one != none);
        QVERIFY(addView("Keyed", viewPicture(42)).ok());
        const QString two = kernels.node("fugue/load-character")->keyExtraFor(c);
        QVERIFY(two != one);
        // views.json changed alone (a weight): the key follows, even when the new text is the same size.
        QTest::qWait(10);
        QVERIFY(addView("Keyed", viewPicture(41), {{"weight", Value(2.0)}}).ok());
        QVERIFY(kernels.node("fugue/load-character")->keyExtraFor(c) != two);
    }
};

QTEST_GUILESS_MAIN(TestCharacter)
#include "test_character.moc"
