// CanvasStore::sweep (spec 14.5): the pictures no canvas names are taken back, and nothing a canvas (or a stored selection) names ever is.
// Safety is the whole point, so every test that sweeps compares what a kept canvas exports before and after, revision by revision, and
// the refusals compare the whole folder. Seam: engine/canvas_store.h with a folder of the test's own; file ages are set by hand
// (the sweep reads the real clock's mtimes).

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QTemporaryDir>
#include <QtTest>

#include <algorithm>
#include <atomic>
#include <functional>
#include <iterator>
#include <set>
#include <thread>

#include <fcntl.h>
#include <sys/stat.h>

#include "engine/canonical.h"
#include "engine/canvas_layer_ops.h"
#include "engine/canvas_layer_source.h"
#include "engine/canvas_store.h"
#include "engine/canvas_sweep.h"
#include "engine/canvas_tiles.h"
#include "engine/canvas_transform.h"
#include "engine/hash.h"
#include "engine/paint_file.h"

using namespace fugue;
using namespace fugue::canvas;
using namespace fugue::mask;

namespace {

constexpr qint64 day = 86400;

MaskPaint solid(int w, int h, Rgba c) {
    MaskPaint m(w, h, 4);
    m.fill(c);
    return m;
}

// A picture whose tiles all differ from each other and from any other seed's: the third channel carries the tile and the seed.
MaskPaint ramp(int w, int h, int seed) {
    std::vector<uint8_t> px;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            for (uint8_t v : {uint8_t((x * 7 + seed) % 256), uint8_t((y * 13 + seed * 3) % 256), uint8_t((x / 256 + 2 * (y / 256) + seed * 11) % 256), uint8_t(255)})
                px.push_back(v);
    return MaskPaint(w, h, px, 4);
}

MaskPaint grayBlock(int w, int h, int x0, int y0, int side, int seed) {
    std::vector<uint8_t> px(size_t(w) * h, 0);
    for (int y = y0; y < y0 + side && y < h; ++y)
        for (int x = x0; x < x0 + side && x < w; ++x)
            px[size_t(y) * w + x] = uint8_t(100 + seed);
    return MaskPaint(w, h, px, 1);
}

bool setAge(const QString &path, qint64 secondsAgo) {
    const timespec when{time_t(QDateTime::currentSecsSinceEpoch() - secondsAgo), 0};
    const timespec times[2] = {when, when};
    return utimensat(AT_FDCWD, QFile::encodeName(path).constData(), times, 0) == 0;
}

qint64 modified(const QString &path) { return QFileInfo(path).lastModified().toMSecsSinceEpoch(); }

QStringList filesUnder(const QString &root, const QString &folder) {
    QStringList found;
    QDirIterator it(root + QLatin1Char('/') + folder, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (it.hasNext())
        found << it.next();
    found.sort();
    return found;
}

// Every `sha256:` string anywhere in a JSON value.
void hashesIn(const QJsonValue &value, QSet<QString> *into) {
    if (value.isString() && fugue::isSha256(value.toString()))
        into->insert(value.toString());
    else if (value.isArray())
        for (const QJsonValue &item : value.toArray())
            hashesIn(item, into);
    else if (value.isObject())
        for (const QJsonValue &item : value.toObject())
            hashesIn(item, into);
}

QByteArray fileBytes(const QString &path) {
    QFile in(path);
    return in.open(QIODevice::ReadOnly) ? in.readAll() : QByteArray();
}

bool writeFile(const QString &path, const QByteArray &bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile out(path);
    return out.open(QIODevice::WriteOnly | QIODevice::Truncate) && out.write(bytes) == bytes.size();
}

QString hashOf(char c) { return QStringLiteral("sha256:") + QString(64, QLatin1Char(c)); }

// Every file of the store, with its size: what a refused sweep must leave exactly as it was.
QStringList listing(const QString &root) {
    QStringList found;
    QDirIterator it(root, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        found << it.filePath().mid(root.size()) + QLatin1Char(':') + QString::number(it.fileInfo().size());
    }
    found.sort();
    return found;
}

QString commitsOf(const QString &root, const QString &canvas) { return root + "/canvases/" + canvas + "/commits"; }

QStringList revisionsOf(const QString &root, const QString &canvas) {
    QStringList ids;
    for (const QString &file : QDir(commitsOf(root, canvas)).entryList({"*.json"}, QDir::Files))
        ids << QStringLiteral("sha256:") + file.chopped(5);
    ids.sort();
    return ids;
}

} // namespace

class TestCanvasSweep : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    int m_tick = 0;
    Clock clock() { return [this] { return QDateTime(QDate(2026, 12, 2), QTime(12, 0, 0), QTimeZone::utc()).addSecs(m_tick++); }; }
    CanvasStore store() { return CanvasStore(m_dir.path(), clock()); }
    QString root() const { return m_dir.path(); }

    struct Made {
        QString id;
        QString head;
        QString tree;
    };
    // A canvas of two layers: "Common" (the same pixels in every canvas, so its tile is shared) and "Own" (tiles no other seed has).
    Made make(CanvasStore &s, int seed, int size = 512) {
        PaintDocument d(size, size);
        d.loadLayer(LayerKind::Paint, "Common", true, 1, solid(size, size, {9, 9, 9, 255}));
        d.loadLayer(LayerKind::Paint, "Own", true, 1, ramp(size, size, seed));
        const Result<CanvasInfo> info = s.create(QStringLiteral("canvas %1").arg(seed), d, "test");
        if (!info) {
            QTest::qFail("create failed", __FILE__, __LINE__);
            return {};
        }
        return {info->id, info->head, s.revision(info->id, info->head)->tree};
    }
    std::set<QString> tilesOfTree(CanvasStore &s, const QString &treeHash) { return tileHashesOf(s.tree(treeHash).value()); }

    // Every revision of every canvas, exported (an .ora), and every tile its tree names read back (present and the pixels it is named for).
    void exportAll(CanvasStore &s, QMap<QString, QByteArray> *out) {
        for (const CanvasInfo &canvas : s.list()) {
            for (const QString &id : revisionsOf(root(), canvas.id)) {
                const Result<PaintDocument> doc = s.load(canvas.id, id);
                QVERIFY2(doc, qPrintable(canvas.id + " " + id + ": " + doc.error().message));
                const Result<QByteArray> ora = paintToOra(doc.value());
                QVERIFY(ora);
                out->insert(canvas.id + "@" + id, ora.value());
                const Tree tree = s.loadTree(canvas.id, id).value();
                for (const QString &hash : tileHashesOf(tree))
                    QVERIFY2(QFileInfo::exists(s.blobFile(hash)), qPrintable(hash));
            }
        }
    }
    void ageAll(qint64 secondsAgo = 10 * day) {
        for (const char *folder : {"blobs", "trees", "selections"})
            for (const QString &file : filesUnder(root(), folder))
                QVERIFY(setAge(file, secondsAgo));
    }
    QString treeFile(const QString &hash) { return root() + "/trees/" + hash.mid(7) + ".json"; }

    // A tree with every field that holds a tile hash filled: layer and mask, a placed layer's source and its mask, a group's child and its mask.
    static Tree fullTree() {
        const auto one = [](const QString &h) { return TileMap{{TileKey{0, 0}, h}}; };
        Tree tree;
        tree.width = tree.height = 256;
        LayerRecord layer;
        layer.name = "Placed";
        layer.tiles = one(hashOf('1'));
        layer.hasMask = true;
        layer.maskTiles = one(hashOf('2'));
        LayerSource source;
        source.width = source.height = 256;
        source.tiles = one(hashOf('3'));
        source.hasMask = true;
        source.maskTiles = one(hashOf('4'));
        source.transform = centeredPlacement(256, 256, 128, 128);
        source.rendered = renderedKey(layer.tiles, true, layer.maskTiles);
        layer.source = source;
        LayerRecord group;
        group.name = "Group";
        group.group = true;
        LayerRecord child;
        child.name = "Child";
        child.tiles = one(hashOf('5'));
        child.hasMask = true;
        child.maskTiles = one(hashOf('6'));
        group.children = {child};
        tree.layers = {layer, group};
        return tree;
    }

    // A revision written as a store this version does not know could write it: `tree` is its tree record, `note` a hash its commit holds.
    // Written by hand (a tree and a commit named by their content, the head moved to it).
    void plant(const QString &canvas, const QJsonObject &tree, const QString &note, QString *revision) {
        const QString treeHash = canonicalHash(tree);
        QVERIFY(writeFile(treeFile(treeHash), QJsonDocument(tree).toJson(QJsonDocument::Indented)));
        QJsonObject commit{{"format", storeFormat}, {"tree", treeHash}, {"parent", QJsonValue(QJsonValue::Null)}, {"producer", "plant"}, {"time", "2026-12-02T12:00:00Z"}};
        if (!note.isEmpty())
            commit.insert("note", note);
        *revision = canonicalHash(commit);
        QVERIFY(writeFile(commitsOf(root(), canvas) + "/" + revision->mid(7) + ".json", QJsonDocument(commit).toJson(QJsonDocument::Indented)));
        QVERIFY(writeFile(root() + "/canvases/" + canvas + "/head", revision->toLatin1() + "\n"));
    }

private slots:
    void init() {
        QVERIFY(m_dir.isValid());
        m_tick = 0;
    }
    void cleanup() { QDir(m_dir.path()).removeRecursively(); }

    void aDeletedCanvasPicturesGoAndAKeptOnesStay() {
        CanvasStore s = store();
        const Made kept = make(s, 1), gone = make(s, 2);
        const std::set<QString> keptTiles = tilesOfTree(s, kept.tree), goneTiles = tilesOfTree(s, gone.tree);
        std::set<QString> shared, own;
        std::set_intersection(keptTiles.begin(), keptTiles.end(), goneTiles.begin(), goneTiles.end(), std::inserter(shared, shared.end()));
        std::set_difference(goneTiles.begin(), goneTiles.end(), keptTiles.begin(), keptTiles.end(), std::inserter(own, own.end()));
        QCOMPARE(shared.size(), size_t(1)); // the Common layer: one tile, content-addressed, in both canvases
        QCOMPARE(own.size(), size_t(4));
        QVERIFY(s.remove(gone.id));
        ageAll();
        // What remove() leaves: the deleted canvas's tiles and tree are still there.
        for (const QString &hash : own)
            QVERIFY(QFileInfo::exists(s.blobFile(hash)));
        QVERIFY(QFileInfo::exists(treeFile(gone.tree)));

        QMap<QString, QByteArray> before;
        exportAll(s, &before);
        QCOMPARE(before.size(), 1);
        QSet<QString> expected;
        qint64 expectedBytes = 0;
        for (const QString &hash : own) {
            expected << "blobs/" + hash.mid(7, 2) + "/" + hash.mid(7) + ".png";
            expectedBytes += QFileInfo(s.blobFile(hash)).size();
        }
        expected << "trees/" + gone.tree.mid(7) + ".json";
        expectedBytes += QFileInfo(treeFile(gone.tree)).size();

        const QStringList filesBefore = listing(root());
        const Result<SweepReport> dry = s.sweep(day, true);
        QVERIFY2(dry, qPrintable(dry.error().message));
        QCOMPARE(listing(root()), filesBefore); // a dry run removes nothing
        QVERIFY(dry->dryRun);
        QSet<QString> listed;
        for (const SweptFile &file : dry->files)
            listed << file.path;
        QCOMPARE(listed, expected);
        QCOMPARE(dry->bytes(), expectedBytes);
        QCOMPARE(dry->canvases, 1);
        QCOMPARE(dry->revisions, 1);

        const Result<SweepReport> done = s.sweep(day, false);
        QVERIFY2(done, qPrintable(done.error().message));
        QVERIFY(done->problems.isEmpty());
        QCOMPARE(done->bytes(), expectedBytes);
        QCOMPARE(done->blobs(), 4);
        QCOMPARE(done->treeFiles(), 1);
        for (const QString &path : expected)
            QVERIFY2(!QFileInfo::exists(root() + "/" + path), qPrintable(path));
        for (const QString &hash : keptTiles)
            QVERIFY(QFileInfo::exists(s.blobFile(hash))); // the shared tile stays: the kept canvas names it too
        QVERIFY(QFileInfo::exists(treeFile(kept.tree)));
        QMap<QString, QByteArray> after;
        exportAll(s, &after);
        QCOMPARE(after, before);
        // Nothing is left to take.
        QCOMPARE(s.sweep(day, false)->files.size(), size_t(0));
    }

    void candidatesDroppedAndUndoneRevisionsKeepTheirPictures() {
        CanvasStore s = store();
        const Made c = make(s, 1);
        const auto doc = [](int seed) {
            PaintDocument d(512, 512);
            d.loadLayer(LayerKind::Paint, "Own", true, 1, ramp(512, 512, seed));
            return d;
        };
        const Result<Revision> candidate = s.addRevision(c.id, doc(20), c.head, "candidate");
        const Result<Revision> dropped = s.addRevision(c.id, doc(21), c.head, "dropped");
        QVERIFY(candidate && dropped);
        QVERIFY(s.drop(c.id, dropped->id));
        const Result<Commit> edit = s.commit(c.id, doc(22), c.head, "edit");
        QVERIFY(edit && edit->move.moved);
        QVERIFY(s.undo(c.id, edit->revision.id)->moved); // the head is back on the first revision; the edit is `undone`
        QCOMPARE(s.info(c.id)->head, c.head);
        QCOMPARE(revisionsOf(root(), c.id).size(), 4);
        // Each of the four has a tile of its own that no head's history names.
        QCOMPARE(s.candidates(c.id, true)->size(), size_t(2));
        ageAll();
        QMap<QString, QByteArray> before;
        exportAll(s, &before);
        QCOMPARE(before.size(), 4);
        const Result<SweepReport> done = s.sweep(day, false);
        QVERIFY2(done, qPrintable(done.error().message));
        QCOMPARE(done->files.size(), size_t(0));
        QCOMPARE(done->revisions, 4);
        QMap<QString, QByteArray> after;
        exportAll(s, &after);
        QCOMPARE(after, before);
        // And accepting the candidate still works on the swept store.
        QVERIFY(s.accept(c.id, candidate->id)->moved);
    }

    void sourceMaskGroupAndSelectionPicturesSurvive() {
        CanvasStore s = store();
        const Made kept = make(s, 1), gone = make(s, 2);
        // The kept canvas: a pasted picture bigger than the canvas (its source tiles), a layer mask, then a group of two layers.
        const auto grow = [&](const Made &canvas, int seed) -> QString {
            const Result<Commit> pasted = s.pasteLayer(canvas.id, canvas.head, ramp(700, 700, seed + 30), 256, 256, -1, "Photo", "test");
            if (!pasted) {
                QTest::qFail("paste failed", __FILE__, __LINE__);
                return {};
            }
            const Result<Commit> masked = s.setLayerMask(canvas.id, pasted->revision.id, 1, grayBlock(512, 512, 0, 0, 300, seed), "test");
            LayerEdit group;
            group.op = LayerOp::Group;
            group.layers = {0, 1};
            const Result<Commit> grouped = s.editLayers(canvas.id, masked->revision.id, group, "test");
            return grouped->revision.id;
        };
        const QString keptHead = grow(kept, 1);
        grow(gone, 2);
        const Tree headTree = s.loadTree(kept.id, keptHead).value();
        // The test is only worth something if the pixels hide in the places it means to protect.
        QCOMPARE(headTree.layers.size(), size_t(2)); // the group, and the pasted picture
        QVERIFY(headTree.layers[0].group);
        QCOMPARE(headTree.layers[0].children.size(), size_t(2));
        QVERIFY(headTree.layers[1].source.has_value());
        std::set<QString> shown; // tiles a layer shows, a group's children included
        std::function<void(const LayerRecord &)> shownBy = [&](const LayerRecord &layer) {
            for (const auto &entry : layer.tiles)
                shown.insert(entry.second);
            for (const auto &entry : layer.maskTiles)
                shown.insert(entry.second);
            for (const LayerRecord &child : layer.children)
                shownBy(child);
        };
        for (const LayerRecord &layer : headTree.layers)
            shownBy(layer);
        std::set<QString> onlyInSource;
        for (const auto &entry : headTree.layers[1].source->tiles)
            if (!shown.count(entry.second))
                onlyInSource.insert(entry.second);
        QVERIFY(onlyInSource.size() >= 4);
        QVERIFY(headTree.layers[0].children[1].hasMask && !headTree.layers[0].children[1].maskTiles.empty()); // the layer mask, inside the group
        // A selection nothing but a workflow names, of each canvas.
        const QString keptSelection = s.storeSelection(grayBlock(512, 512, 40, 40, 200, 1)).value();
        const QString goneSelection = s.storeSelection(grayBlock(512, 512, 90, 90, 200, 2)).value();
        // A canvas whose first revision is already a group: nothing but the group's children names their tiles.
        PaintDocument two(512, 512);
        two.loadLayer(LayerKind::Paint, "A", true, 1, ramp(512, 512, 41));
        two.loadLayer(LayerKind::Paint, "B", true, 1, ramp(512, 512, 42));
        LayerEdit firstGroup;
        firstGroup.op = LayerOp::Group;
        firstGroup.layers = {0, 1};
        const Result<CanvasInfo> grouped = s.createWithEdits("grouped", two, {firstGroup}, "test");
        QVERIFY(grouped);
        QVERIFY(s.loadTree(grouped->id, grouped->head)->layers[0].group);
        QVERIFY(s.remove(gone.id));
        ageAll();

        QMap<QString, QByteArray> before;
        exportAll(s, &before);
        QCOMPARE(before.size(), 4 + 1); // the kept canvas's four revisions and the grouped canvas's one
        QVERIFY(s.selection(keptSelection));
        const Result<SweepReport> done = s.sweep(day, false);
        QVERIFY2(done, qPrintable(done.error().message));
        QVERIFY(done->bytes() > 0); // the deleted canvas's pictures went
        QCOMPARE(done->selections, 2);
        for (const QString &hash : onlyInSource)
            QVERIFY2(QFileInfo::exists(s.blobFile(hash)), qPrintable(hash));
        QMap<QString, QByteArray> after;
        exportAll(s, &after);
        QCOMPARE(after, before);
        // Selections are named by workflows, not canvases: every one stays, tiles and all.
        QVERIFY(s.selection(keptSelection));
        QVERIFY(s.selection(goneSelection));
    }

    void aFileYoungerThanTheAgeStays() {
        CanvasStore s = store();
        const Made kept = make(s, 1);
        const Made gone = make(s, 2);
        const std::set<QString> keptTiles = tilesOfTree(s, kept.tree), goneTiles = tilesOfTree(s, gone.tree);
        std::set<QString> tiles; // the deleted canvas's own: the shared one is the kept canvas's too
        std::set_difference(goneTiles.begin(), goneTiles.end(), keptTiles.begin(), keptTiles.end(), std::inserter(tiles, tiles.end()));
        QCOMPARE(tiles.size(), size_t(4));
        QVERIFY(s.remove(gone.id));
        // Everything was written a moment ago: a day's grace keeps all of it, and says how much.
        const Result<SweepReport> fresh = s.sweep(day, false);
        QVERIFY(fresh);
        QCOMPARE(fresh->files.size(), size_t(0));
        QCOMPARE(fresh->young, 5); // four tiles and the tree
        QVERIFY(fresh->youngBytes > 0);
        // One tile of it older: only that one goes.
        const QString old = *tiles.begin();
        QVERIFY(setAge(s.blobFile(old), 3 * day));
        const Result<SweepReport> one = s.sweep(day, false);
        QVERIFY(one);
        QCOMPARE(one->files.size(), size_t(1));
        QVERIFY(!QFileInfo::exists(s.blobFile(old)));
        for (const QString &hash : tiles)
            if (hash != old)
                QVERIFY(QFileInfo::exists(s.blobFile(hash)));
        // A file from the future (a clock that was set wrong) is young too.
        const QString later = *tiles.rbegin();
        QVERIFY(setAge(s.blobFile(later), -3 * day));
        QCOMPARE(s.sweep(day, false)->files.size(), size_t(0));
        QVERIFY(QFileInfo::exists(s.blobFile(later)));
        // The age is the caller's: an hour is enough for a file that is two hours old.
        QVERIFY(setAge(s.blobFile(later), 2 * 3600));
        QCOMPARE(s.sweep(day, true)->files.size(), size_t(0));
        QCOMPARE(s.sweep(3600, true)->files.size(), size_t(1));
    }

    void aWriterThatReusesAnOldPictureTouchesIt() {
        CanvasStore s = store();
        const Made gone = make(s, 2);
        QVERIFY(s.remove(gone.id));
        ageAll();
        // Tiles stored again before any revision names them (a revision being written: the tiles come first).
        const Result<TileMap> again = s.storeLayerTiles(ramp(512, 512, 2));
        QVERIFY(again);
        const Result<SweepReport> done = s.sweep(day, false);
        QVERIFY2(done, qPrintable(done.error().message));
        QCOMPARE(done->blobs(), 1); // the Common tile, which this writer did not store again
        QCOMPARE(done->treeFiles(), 1);
        for (const auto &entry : again.value())
            QVERIFY(QFileInfo::exists(s.blobFile(entry.second)));
        // The revision that follows them lands whole.
        const Made kept = make(s, 3);
        LayerRecord layer;
        layer.name = "Late";
        layer.tiles = again.value();
        const Result<Revision> late = s.addLayerRevision(kept.id, kept.head, layer, "late");
        QVERIFY(late);
        QVERIFY(s.load(kept.id, late->id));
    }

    void aWriterThatReusesAnOldTreeTouchesTheTreeAndItsTiles() {
        CanvasStore s = store();
        const Made gone = make(s, 2);
        const std::set<QString> tiles = tilesOfTree(s, gone.tree);
        QVERIFY(s.remove(gone.id));
        ageAll();
        const qint64 recent = QDateTime::currentMSecsSinceEpoch() - day * 1000 / 2;
        QVERIFY(modified(treeFile(gone.tree)) < recent);
        const Made twin = make(s, 2); // the same pixels: a canvas made of the same tree and the same tiles
        QCOMPARE(twin.tree, gone.tree);
        QVERIFY(modified(treeFile(twin.tree)) > recent);
        for (const QString &hash : tiles)
            QVERIFY(modified(s.blobFile(hash)) > recent);
    }

    // The primitive that decides whether a file is lost: a file judged old but touched since is put back, one that is still old goes.
    void aFileTouchedAfterItWasJudgedOldIsPutBack() {
        QVERIFY(QDir().mkpath(m_dir.path()));
        const QString file = m_dir.path() + "/object.png";
        const auto write = [&](const char *bytes, qint64 ageSeconds) {
            QFile out(file);
            QVERIFY(out.open(QIODevice::WriteOnly | QIODevice::Truncate));
            out.write(bytes);
            out.close();
            QVERIFY(setAge(file, ageSeconds));
        };
        const qint64 cutoff = QDateTime::currentMSecsSinceEpoch() - day * 1000;
        qint64 bytes = 0;
        write("old", 3 * day);
        QVERIFY(removeIfStillOld(file, cutoff, &bytes) == Removal::Removed);
        QCOMPARE(bytes, qint64(3));
        QVERIFY(!QFileInfo::exists(file) && !QFileInfo::exists(file + ".sweep"));
        // Judged old a moment ago, then a writer used it again: it comes back, whole, under its own name.
        write("used again", 3 * day);
        QVERIFY(setAge(file, 0)); // the writer's touch, after the judgement and before the removal
        bytes = 0;
        QVERIFY(removeIfStillOld(file, cutoff, &bytes) == Removal::Touched);
        QCOMPARE(bytes, qint64(0));
        QCOMPARE(QFile(file).size(), qint64(10));
        QVERIFY(!QFileInfo::exists(file + ".sweep"));
        QVERIFY(removeIfStillOld(m_dir.path() + "/not-there.png", cutoff, &bytes) == Removal::Gone);
        // A link or a folder is never touched.
        QVERIFY(QDir().mkpath(m_dir.path() + "/folder.png"));
        QVERIFY(removeIfStillOld(m_dir.path() + "/folder.png", cutoff, &bytes) == Removal::Failed);
        QVERIFY(QFileInfo(m_dir.path() + "/folder.png").isDir());
    }

    // Writers that reuse old pictures while sweeps run: no revision a writer made ever loses a tile (the interleavings are the machine's).
    void sweepsRunningWhileWritersReuseOldPicturesLoseNothing() {
        CanvasStore writer = store();
        const Made kept = make(writer, 1);
        std::atomic<bool> stop{false};
        std::atomic<int> sweeps{0};
        std::thread sweeper([&] {
            CanvasStore other(m_dir.path());
            while (!stop) {
                const Result<SweepReport> done = other.sweep(day, false);
                if (!done)
                    qWarning("sweep failed: %s", qPrintable(done.error().message));
                ++sweeps;
            }
        });
        const std::set<QString> keptTiles = tilesOfTree(writer, kept.tree);
        int landed = 0;
        for (int i = 0; i < 12; ++i) {
            const Made gone = make(writer, 100 + i, 256);
            const std::set<QString> goneTiles = tilesOfTree(writer, gone.tree);
            QVERIFY(writer.remove(gone.id));
            // What the deleted canvas left alone is old, and nothing else: a file a writer touched stays younger than any running sweep's
            // cutoff, as the real clock keeps it (ageing one again would let a sweep whose mark came before its revision take it).
            setAge(treeFile(gone.tree), 10 * day);
            for (const QString &hash : goneTiles)
                if (!keptTiles.count(hash))
                    setAge(writer.blobFile(hash), 10 * day);
            // A revision made of the old pictures: its tiles are stored again before it names them.
            const Result<TileMap> again = writer.storeLayerTiles(ramp(256, 256, 100 + i));
            QVERIFY(again);
            LayerRecord layer;
            layer.name = "Reused";
            layer.tiles = again.value();
            const Result<Revision> added = writer.addLayerRevision(kept.id, kept.head, layer, "reuse");
            QVERIFY(added);
            QVERIFY2(writer.load(kept.id, added->id), qPrintable(QString("revision %1 lost a tile").arg(i)));
            ++landed;
        }
        stop = true;
        sweeper.join();
        QCOMPARE(landed, 12);
        QVERIFY(sweeps > 0);
        // Everything every revision of the kept canvas names is there.
        QMap<QString, QByteArray> all;
        exportAll(writer, &all);
        QCOMPARE(all.size(), 13);
    }

    void aSelectionStoredAgainTouchesItsTiles() {
        CanvasStore s = store();
        const MaskPaint mask = grayBlock(512, 512, 10, 10, 100, 5);
        const QString selection = s.storeSelection(mask).value();
        ageAll();
        QStringList blobs = filesUnder(root(), "blobs");
        QCOMPARE(blobs.size(), 1);
        const qint64 oldMs = modified(blobs.first());
        QCOMPARE(s.storeSelection(mask).value(), selection);
        QVERIFY(modified(blobs.first()) > oldMs + day * 1000 / 2);
    }

    void anImportOfPicturesThatAreThereTouchesThem() {
        CanvasStore s = store();
        const Made c = make(s, 4);
        const Revision revision = s.revision(c.id, c.head).value();
        const auto tree = std::make_shared<const Tree>(s.tree(c.tree).value());
        QVERIFY(s.remove(c.id));
        ageAll();
        const TileFetch refuse = [](const QString &, int, int, int) -> Result<MaskPaint> { return makeError("test", "no tile should be fetched"); };
        const Result<CanvasInfo> back = s.importCanvas({}, "back", {ImportedRevision{revision, tree}}, refuse);
        QVERIFY2(back, qPrintable(back.error().message));
        for (const QString &hash : tileHashesOf(*tree))
            QVERIFY(modified(s.blobFile(hash)) > QDateTime::currentMSecsSinceEpoch() - day * 1000 / 2);
        QCOMPARE(s.sweep(day, false)->files.size(), size_t(0));
    }

    void aDryRunRemovesNothing() {
        CanvasStore s = store();
        make(s, 1);
        const Made gone = make(s, 2);
        QVERIFY(s.remove(gone.id));
        ageAll();
        const QStringList before = listing(root());
        const Result<SweepReport> first = s.sweep(day, true), second = s.sweep(day, true);
        QVERIFY(first && second);
        QVERIFY(first->files.size() > 0);
        QCOMPARE(listing(root()), before);
        QCOMPARE(second->files.size(), first->files.size());
        QCOMPARE(second->bytes(), first->bytes());
    }

    // The age is the only thing that keeps the pictures of an import that is still writing (its tiles come before its head, and nothing locks
    // the store against a sweep): below an hour it is refused by the store itself, not only by the command.
    void anAgeUnderOneHourIsRefused() {
        CanvasStore s = store();
        const Made gone = make(s, 2);
        QVERIFY(s.remove(gone.id));
        ageAll();
        const QStringList before = listing(root());
        for (const qint64 age : {qint64(-5), qint64(0), qint64(1), qint64(59), qint64(3599)}) {
            for (const bool dry : {true, false}) {
                const Result<SweepReport> refused = s.sweep(age, dry);
                QVERIFY2(!refused, qPrintable(QString::number(age)));
                QCOMPARE(refused.error().code, QString("input_invalid"));
                QVERIFY2(refused.error().message.contains("one hour"), qPrintable(refused.error().message));
            }
        }
        QCOMPARE(listing(root()), before);
        QCOMPARE(CanvasStore::minSweepAgeSeconds, qint64(3600));
        QVERIFY(s.sweep(3600, true));
    }

    // What an import that is half done has stored, written seconds ago and named by nothing yet: the smallest age keeps it, a file older than
    // the age goes. (The ages are the files' mtimes, never a short age.)
    void theSmallestAgeKeepsWhatIsBeingWritten() {
        CanvasStore s = store();
        make(s, 1);
        const Result<TileMap> tiles = s.storeLayerTiles(ramp(512, 512, 77)); // the tiles of a revision no head names yet
        QVERIFY(tiles);
        const std::set<QString> hashes = [&] {
            std::set<QString> all;
            for (const auto &entry : tiles.value())
                all.insert(entry.second);
            return all;
        }();
        QVERIFY(hashes.size() >= 4);
        for (const qint64 age : {CanvasStore::minSweepAgeSeconds, day}) {
            const Result<SweepReport> done = s.sweep(age, false);
            QVERIFY2(done, qPrintable(done.error().message));
            QCOMPARE(done->files.size(), size_t(0));
            QVERIFY(done->young >= int(hashes.size()));
            for (const QString &hash : hashes)
                QVERIFY(QFileInfo::exists(s.blobFile(hash)));
        }
        // 59 minutes old is younger than an hour; 61 minutes is not.
        const QString first = *hashes.begin(), last = *hashes.rbegin();
        QVERIFY(setAge(s.blobFile(first), 59 * 60));
        QVERIFY(setAge(s.blobFile(last), 61 * 60));
        const Result<SweepReport> done = s.sweep(CanvasStore::minSweepAgeSeconds, false);
        QVERIFY(done);
        QCOMPARE(done->files.size(), size_t(1));
        QVERIFY(QFileInfo::exists(s.blobFile(first)));
        QVERIFY(!QFileInfo::exists(s.blobFile(last)));
    }

    void aFolderWithoutCanvasJsonIsNotACanvas() {
        CanvasStore s = store();
        make(s, 1);
        const Made cut = make(s, 2);
        // remove() takes canvas.json first: a removal that stopped after that leaves a folder that is no canvas, and its pictures are unused.
        QVERIFY(QFile::remove(root() + "/canvases/" + cut.id + "/canvas.json"));
        ageAll();
        QMap<QString, QByteArray> before;
        exportAll(s, &before);
        const Result<SweepReport> done = s.sweep(day, false);
        QVERIFY2(done, qPrintable(done.error().message));
        QCOMPARE(done->canvases, 1);
        QCOMPARE(done->blobs(), 4);
        QMap<QString, QByteArray> after;
        exportAll(s, &after);
        QCOMPARE(after, before);
    }

    void onlyFilesNamedAsTheStoreNamesThemAreRemoved() {
        CanvasStore s = store();
        make(s, 1);
        const Made gone = make(s, 2);
        const QString hash = *tilesOfTree(s, gone.tree).begin();
        QVERIFY(s.remove(gone.id));
        const QString hex = hash.mid(7);
        const QString outside = m_dir.path() + "-outside.png";
        QVERIFY(QFile(outside).open(QIODevice::WriteOnly));
        const QStringList strays = {root() + "/blobs/notes.txt", root() + "/blobs/ab/readme", root() + "/trees/" + hex + ".json.part", root() + "/trees/.hidden.part",
                                    root() + "/blobs/zz/" + hex + ".png", // a hash in a folder that is not its own
                                    root() + "/trees/" + hex.left(63) + ".json"};
        for (const QString &path : strays) {
            QDir().mkpath(QFileInfo(path).absolutePath());
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("x");
        }
        // A link named like an object is never removed, and never followed.
        const QString linkHex = QString("ab").repeated(32);
        const QString linked = root() + "/blobs/ab/" + linkHex + ".png";
        QDir().mkpath(root() + "/blobs/ab");
        QVERIFY(QFile::link(outside, linked));
        ageAll();
        QVERIFY(setAge(outside, 10 * day));
        for (const QString &path : strays)
            QVERIFY(setAge(path, 10 * day));
        const Result<SweepReport> done = s.sweep(day, false);
        QVERIFY2(done, qPrintable(done.error().message));
        QVERIFY(done->files.size() > 0);
        for (const QString &path : strays)
            QVERIFY2(QFileInfo::exists(path), qPrintable(path));
        QVERIFY(QFileInfo(linked).isSymLink());
        QVERIFY(QFileInfo::exists(outside));
        QFile::remove(outside);
    }

    void aFileSetAsideByAnEarlierSweepIsPutBackOrCleared() {
        CanvasStore s = store();
        const Made kept = make(s, 1), gone = make(s, 2);
        const std::set<QString> keptTiles = tilesOfTree(s, kept.tree), goneTiles = tilesOfTree(s, gone.tree);
        std::set<QString> keptOwn, goneOwn;
        std::set_difference(keptTiles.begin(), keptTiles.end(), goneTiles.begin(), goneTiles.end(), std::inserter(keptOwn, keptOwn.end()));
        std::set_difference(goneTiles.begin(), goneTiles.end(), keptTiles.begin(), keptTiles.end(), std::inserter(goneOwn, goneOwn.end()));
        QVERIFY(s.remove(gone.id));
        ageAll();
        QMap<QString, QByteArray> before;
        exportAll(s, &before);
        // A crash between the rename and the delete: a tile a canvas names under the set-aside name, and a garbage tile.
        const QString live = *keptOwn.begin(), garbage = *goneOwn.begin();
        QVERIFY(QFile::rename(s.blobFile(live), s.blobFile(live) + ".sweep"));
        QVERIFY(QFile::rename(s.blobFile(garbage), s.blobFile(garbage) + ".sweep"));
        // A dry run changes nothing and says it would put the tile back.
        const QStringList files = listing(root());
        const Result<SweepReport> dry = s.sweep(day, true);
        QVERIFY(dry);
        QCOMPARE(listing(root()), files);
        QVERIFY(!dry->problems.isEmpty());
        const Result<SweepReport> done = s.sweep(day, false);
        QVERIFY2(done, qPrintable(done.error().message));
        QVERIFY(QFileInfo::exists(s.blobFile(live)));
        QVERIFY(!QFileInfo::exists(s.blobFile(live) + ".sweep"));
        QVERIFY(!QFileInfo::exists(s.blobFile(garbage) + ".sweep"));
        QMap<QString, QByteArray> after;
        exportAll(s, &after);
        QCOMPARE(after, before);
    }

    void aStoreWithPicturesButNoCanvasFolderIsNotSwept() {
        CanvasStore s = store();
        make(s, 1);
        ageAll();
        QVERIFY(QDir(root() + "/canvases").removeRecursively());
        const QStringList before = listing(root());
        const Result<SweepReport> refused = s.sweep(day, false);
        QVERIFY(!refused);
        QCOMPARE(refused.error().code, QString("canvas_corrupt"));
        QCOMPARE(listing(root()), before);
        // An empty store is nothing to sweep, not an error, and neither is one with only the empty folders a sweep leaves.
        QTemporaryDir empty;
        QCOMPARE(CanvasStore(empty.path()).sweep(day, false)->files.size(), size_t(0));
        QVERIFY(QDir().mkpath(empty.path() + "/blobs/ab"));
        QVERIFY(QDir().mkpath(empty.path() + "/trees"));
        QVERIFY(CanvasStore(empty.path()).sweep(day, false));
    }

    // Anything the mark cannot read stops the sweep with every file where it was.
    void aDamagedStoreIsNeverSwept_data() {
        QTest::addColumn<QString>("damage");
        for (const char *name : {"a commit that is not its name", "a tree that is not its name", "a head that names no revision", "a missing parent revision", "a canvas.json that is not the canvas's",
                                 "a folder with a canvas.json and a bad name", "a stored selection that is not its name", "a commit file named as no revision", "a commits folder that cannot be listed",
                                 "a canvas folder that cannot be opened", "a canvas folder that is a link to nothing", "a canvas.json that is a link to nothing"})
            QTest::newRow(name) << QString(name);
    }
    void aDamagedStoreIsNeverSwept() {
        QFETCH(QString, damage);
        QTemporaryDir elsewhere; // where a canvas that is "moved out of the store" goes
        QVERIFY(elsewhere.isValid());
        CanvasStore s = store();
        const Made kept = make(s, 1, 256), gone = make(s, 2, 256);
        // Two revisions, so a revision has a parent to lose.
        PaintDocument next(256, 256);
        next.loadLayer(LayerKind::Paint, "Own", true, 1, ramp(256, 256, 7));
        const Result<Commit> second = s.commit(kept.id, next, kept.head, "edit");
        QVERIFY(second && second->move.moved);
        const QString selection = s.storeSelection(grayBlock(256, 256, 10, 10, 100, 5)).value();
        QVERIFY(s.remove(gone.id));
        ageAll();
        const QStringList pristine = listing(root());
        const QString dir = root() + "/canvases/" + kept.id;
        const auto overwrite = [](const QString &path, const QByteArray &bytes) {
            QFile file(path);
            return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size();
        };
        bool restorePermissions = false;
        QString folderToRestore;
        if (damage == "a commit that is not its name")
            QVERIFY(overwrite(commitsOf(root(), kept.id) + "/" + second->revision.id.mid(7) + ".json", "{\"format\":1}"));
        else if (damage == "a tree that is not its name")
            QVERIFY(overwrite(treeFile(second->revision.tree), "{\"format\":1}"));
        else if (damage == "a head that names no revision")
            QVERIFY(overwrite(dir + "/head", QByteArray("sha256:") + QByteArray(64, 'a') + "\n"));
        else if (damage == "a missing parent revision")
            QVERIFY(QFile::remove(commitsOf(root(), kept.id) + "/" + kept.head.mid(7) + ".json"));
        else if (damage == "a canvas.json that is not the canvas's")
            QVERIFY(overwrite(dir + "/canvas.json", "{\"id\":\"canvas-other\"}"));
        else if (damage == "a folder with a canvas.json and a bad name") {
            QVERIFY(QDir().mkpath(root() + "/canvases/Backup copy"));
            QVERIFY(QFile::copy(dir + "/canvas.json", root() + "/canvases/Backup copy/canvas.json"));
        } else if (damage == "a stored selection that is not its name")
            QVERIFY(overwrite(root() + "/selections/" + selection.mid(7) + ".json", "{\"format\":1}"));
        else if (damage == "a commit file named as no revision")
            QVERIFY(overwrite(commitsOf(root(), kept.id) + "/notes.json", "{}"));
        else if (damage == "a commits folder that cannot be listed") {
            folderToRestore = commitsOf(root(), kept.id);
            QVERIFY(QFile::setPermissions(folderToRestore, QFileDevice::Permissions()));
            restorePermissions = true;
        } else if (damage == "a canvas folder that cannot be opened") {
            folderToRestore = dir;
            QVERIFY(QFile::setPermissions(folderToRestore, QFileDevice::Permissions()));
            restorePermissions = true;
        } else if (damage == "a canvas folder that is a link to nothing") { // a volume that is not mounted, a folder moved off by hand
            QVERIFY(QDir().rename(dir, elsewhere.path() + "/moved"));
            QVERIFY(QFile::link(elsewhere.path() + "/nothing", dir));
        } else if (damage == "a canvas.json that is a link to nothing") {
            QVERIFY(QFile::rename(dir + "/canvas.json", elsewhere.path() + "/canvas.json"));
            QVERIFY(QFile::link(elsewhere.path() + "/nothing", dir + "/canvas.json"));
        }
        if (restorePermissions && QDir(folderToRestore).isReadable()) {
            QFile::setPermissions(folderToRestore, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
            QSKIP("this user can read a folder with no permissions (root)");
        }
        const QStringList before = restorePermissions ? pristine : listing(root()); // a folder with no permissions cannot be listed
        const Result<SweepReport> refused = s.sweep(day, false);
        const Result<SweepReport> dry = s.sweep(day, true);
        if (restorePermissions)
            QFile::setPermissions(folderToRestore, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        QVERIFY2(!refused, "the sweep went on over a store it could not read");
        QVERIFY(!dry);
        QCOMPARE(refused.error().code, QString("canvas_corrupt"));
        QVERIFY2(refused.error().message.startsWith("Nothing was removed"), qPrintable(refused.error().message));
        QCOMPARE(listing(root()), before); // every file is where it was, the deleted canvas's pictures included
    }

    // The mark covers each field that holds a tile hash: a tree built with all of them names every one (a field added to Tree and left
    // out of tileHashesOf would make a sweep take pictures a canvas needs).
    void tileHashesOfNamesEveryTileField() {
        const Tree tree = fullTree();
        QCOMPARE(tileHashesOf(tree).size(), size_t(6));
        for (char c : {'1', '2', '3', '4', '5', '6'})
            QVERIFY(tileHashesOf(tree).count(hashOf(c)));
    }

    // The mark keeps every hash it finds in what it reads, whatever the field is called: a newer Fugue's field is never swept.
    void aHashUnderAFieldThisVersionDoesNotKnowIsKept() {
        CanvasStore s = store();
        const Made c = make(s, 1), gone = make(s, 2);
        QVERIFY(s.remove(gone.id));
        QJsonObject tree = QJsonDocument::fromJson(fileBytes(treeFile(c.tree))).object();
        tree.insert("later", QJsonObject{{"tile", hashOf('a')}, {"list", QJsonArray{hashOf('b'), QJsonObject{{"deep", hashOf('c')}}}}, {hashOf('d'), 1}});
        QJsonArray layers = tree.value("layers").toArray();
        QJsonObject first = layers.at(0).toObject();
        first.insert("future", hashOf('e'));
        layers[0] = first;
        tree.insert("layers", layers);
        QString revision;
        plant(c.id, tree, hashOf('f'), &revision); // 'f': in the commit, and there is a tree of that name too
        QVERIFY(!revision.isEmpty());
        // A stored selection with a field of its own.
        const QString stored = s.storeSelection(grayBlock(512, 512, 10, 10, 100, 5)).value();
        QJsonObject selection = QJsonDocument::fromJson(fileBytes(root() + "/selections/" + stored.mid(7) + ".json")).object();
        selection.insert("later", hashOf('7'));
        QVERIFY(writeFile(root() + "/selections/" + canonicalHash(selection).mid(7) + ".json", QJsonDocument(selection).toJson(QJsonDocument::Indented)));
        // Objects of those names (their content is nothing the sweep reads), and a pair that nothing names.
        for (const char name : {'a', 'b', 'c', 'd', 'e', 'f', '7', '9'})
            QVERIFY(writeFile(s.blobFile(hashOf(name)), "x"));
        for (const char name : {'f', '9'})
            QVERIFY(writeFile(treeFile(hashOf(name)), "{}"));
        ageAll();
        const Result<SweepReport> done = s.sweep(day, false);
        QVERIFY2(done, qPrintable(done.error().message));
        for (const char name : {'a', 'b', 'c', 'd', 'e', 'f', '7'})
            QVERIFY2(QFileInfo::exists(s.blobFile(hashOf(name))), qPrintable(QString(name)));
        QVERIFY(QFileInfo::exists(treeFile(hashOf('f'))));
        QVERIFY(!QFileInfo::exists(s.blobFile(hashOf('9'))));
        QVERIFY(!QFileInfo::exists(treeFile(hashOf('9'))));
        QVERIFY(done->bytes() > 0); // and the deleted canvas's pictures went all the same
    }

    // Every hash treeToJson writes is kept by the mark, whether tileHashesOf names its field or not.
    void everyHashOfATreeRecordIsKept() {
        CanvasStore s = store();
        const Made c = make(s, 1);
        const QJsonObject record = treeToJson(fullTree());
        QSet<QString> all;
        hashesIn(record, &all);
        QVERIFY(all.size() >= 6);
        QString revision;
        plant(c.id, record, {}, &revision);
        for (const QString &hash : all)
            QVERIFY(writeFile(s.blobFile(hash), "x"));
        QVERIFY(writeFile(s.blobFile(hashOf('9')), "x"));
        ageAll();
        const Result<SweepReport> done = s.sweep(day, false);
        QVERIFY2(done, qPrintable(done.error().message));
        for (const QString &hash : all)
            QVERIFY2(QFileInfo::exists(s.blobFile(hash)), qPrintable(hash));
        QVERIFY(!QFileInfo::exists(s.blobFile(hashOf('9'))));
    }

    // The old canvas's pictures, said to be used by the copy while the copy has no canvas.json and the old canvas is going.
    void aDuplicateTouchesWhatItsRevisionsName() {
        CanvasStore s = store();
        const Made a = make(s, 1);
        const std::set<QString> tiles = tilesOfTree(s, a.tree);
        PaintDocument next(512, 512);
        next.loadLayer(LayerKind::Paint, "Own", true, 1, ramp(512, 512, 8));
        const Result<Commit> second = s.commit(a.id, next, a.head, "edit"); // a second revision, with a tree and tiles of its own
        QVERIFY(second && second->move.moved);
        const std::set<QString> moreTiles = tilesOfTree(s, second->revision.tree);
        ageAll();
        const qint64 recent = QDateTime::currentMSecsSinceEpoch() - day * 1000 / 2;
        QVERIFY(modified(treeFile(a.tree)) < recent && modified(treeFile(second->revision.tree)) < recent);
        const Result<CanvasInfo> b = s.duplicate(a.id, "twin");
        QVERIFY2(b, qPrintable(b.error().message));
        for (const QString &tree : {a.tree, second->revision.tree})
            QVERIFY(modified(treeFile(tree)) > recent);
        for (const std::set<QString> *set : {&tiles, &moreTiles})
            for (const QString &hash : *set)
                QVERIFY2(modified(s.blobFile(hash)) > recent, qPrintable(hash));
    }

    // The interleaving that lost pictures: a sweep marks while the copy is no canvas yet (canvas.json is its last file) and the person has
    // deleted the old canvas, so no canvas names them, and the pictures are old.
    void aSweepThatMarksBetweenTheCopyAndItsCanvasJsonLosesNothing() {
        CanvasStore s = store();
        const Made a = make(s, 1);
        make(s, 2);
        ageAll();
        const Result<PaintDocument> shown = s.load(a.id, a.head);
        QVERIFY(shown);
        const QByteArray expected = paintToOra(shown.value()).value();
        const Result<CanvasInfo> b = s.duplicate(a.id, "twin");
        QVERIFY2(b, qPrintable(b.error().message));
        const QString json = root() + "/canvases/" + b->id + "/canvas.json";
        const QByteArray written = fileBytes(json);
        QVERIFY(!written.isEmpty() && QFile::remove(json)); // as that sweep listed canvases/: the copy had everything else
        QVERIFY(s.remove(a.id));
        const Result<SweepReport> done = s.sweep(day, false);
        QVERIFY2(done, qPrintable(done.error().message));
        QCOMPARE(done->canvases, 1); // the other canvas: neither the old canvas nor the copy was one
        QVERIFY(writeFile(json, written)); // the copy's last write
        const Result<PaintDocument> twin = s.load(b->id, b->head);
        QVERIFY2(twin, qPrintable(twin.error().message));
        QCOMPARE(paintToOra(twin.value()).value(), expected);
    }

    // A killed sweep can leave a tree under its `.sweep` name: the next sweep puts it back before it marks, so it can read the tree, and
    // removes a set-aside file whose name holds the same bytes again.
    void aTreeSetAsideByAKilledSweepIsPutBackBeforeTheMark() {
        CanvasStore s = store();
        const Made kept = make(s, 1), gone = make(s, 2);
        QVERIFY(s.remove(gone.id));
        ageAll();
        QMap<QString, QByteArray> before;
        exportAll(s, &before);
        std::set<QString> keptOwn;
        const std::set<QString> keptTiles = tilesOfTree(s, kept.tree), goneTiles = tilesOfTree(s, gone.tree);
        std::set_difference(keptTiles.begin(), keptTiles.end(), goneTiles.begin(), goneTiles.end(), std::inserter(keptOwn, keptOwn.end()));
        const QString twice = s.blobFile(*keptOwn.begin());
        QVERIFY(QFile::rename(treeFile(kept.tree), treeFile(kept.tree) + ".sweep")); // a tree a canvas names
        QVERIFY(QFile::rename(treeFile(gone.tree), treeFile(gone.tree) + ".sweep")); // and one nothing names
        QVERIFY(QFile::copy(twice, twice + ".sweep"));                                // a tile written again after it was set aside
        const QStringList files = listing(root());
        // A dry run cannot put anything back: it stops, and says what to do.
        const Result<SweepReport> dry = s.sweep(day, true);
        QVERIFY(!dry);
        QCOMPARE(dry.error().code, QString("canvas_corrupt"));
        QVERIFY2(dry.error().message.contains("set aside"), qPrintable(dry.error().message));
        QCOMPARE(listing(root()), files);
        const Result<SweepReport> done = s.sweep(day, false);
        QVERIFY2(done, qPrintable(done.error().message));
        QCOMPARE(done->putBack, 2);
        QVERIFY(QFileInfo::exists(treeFile(kept.tree)));
        QVERIFY(!QFileInfo::exists(treeFile(gone.tree))); // put back, found unused, removed
        for (const char *folder : {"blobs", "trees"})
            for (const QString &file : filesUnder(root(), folder))
                QVERIFY2(!file.endsWith(".sweep"), qPrintable(file));
        QVERIFY(QFileInfo::exists(twice));
        QMap<QString, QByteArray> after;
        exportAll(s, &after);
        QCOMPARE(after, before);
        QCOMPARE(s.sweep(day, false)->putBack, 0);
    }

    // An import reads a tile that is there and writes one that is not. A sweep that has set the name aside at that moment is "not there",
    // not damage: the import goes on and writes it again, whenever the two meet.
    void anImportThatMeetsASweepsRenameWritesTheTileAgain() {
        CanvasStore s = store();
        const Made c = make(s, 4);
        const Revision revision = s.revision(c.id, c.head).value();
        const auto tree = std::make_shared<const Tree>(s.tree(c.tree).value());
        std::map<QString, MaskPaint> pixels; // what the archive the import reads from holds
        for (const LayerRecord &layer : tree->layers)
            for (const auto &[key, hash] : layer.tiles) {
                const IRect rect = tileRect(key, tree->width, tree->height);
                pixels.emplace(hash, s.tilePixels(hash, rect.width, rect.height, 4).value());
            }
        QVERIFY(pixels.size() >= 5);
        const TileFetch fetch = [&pixels](const QString &hash, int, int, int) -> Result<MaskPaint> { return pixels.at(hash); };
        std::atomic<bool> stop{false};
        std::thread flicker([&] { // what a sweep does to a file it judges and keeps: aside, and back
            qint64 bytes = 0;
            while (!stop)
                for (const auto &entry : pixels)
                    removeIfStillOld(s.blobFile(entry.first), 1, &bytes);
        });
        int failed = 0;
        QString why;
        for (int i = 0; i < 40; ++i) {
            const Result<CanvasInfo> made = s.importCanvas({}, "again", {ImportedRevision{revision, tree}}, fetch);
            if (made) {
                QVERIFY(s.remove(made->id));
            } else {
                ++failed;
                why = made.error().message;
            }
        }
        stop = true;
        flicker.join();
        QVERIFY2(failed == 0, qPrintable(QString("%1 imports failed: %2").arg(failed).arg(why)));
        for (const auto &entry : pixels)
            QVERIFY(QFileInfo::exists(s.blobFile(entry.first)));
    }

    // One sweep at a time in a store: the second says so, and nothing it does touches the first's files.
    void aSecondSweepIsToldASweepIsGoing() {
        CanvasStore s = store();
        make(s, 1);
        const Made gone = make(s, 2);
        QVERIFY(s.remove(gone.id));
        ageAll();
        QVERIFY(!s.sweepGoing());
        QLockFile other(root() + "/sweep.lock"); // the first sweep's
        other.setStaleLockTime(0);
        QVERIFY(other.tryLock(0));
        QVERIFY(s.sweepGoing());
        const QStringList files = listing(root());
        const Result<SweepReport> refused = s.sweep(day, false);
        QVERIFY(!refused);
        QCOMPARE(refused.error().code, QString("cache_busy"));
        QVERIFY2(refused.error().message.contains("sweep is already going"), qPrintable(refused.error().message));
        QCOMPARE(listing(root()), files);
        QVERIFY(s.sweep(day, true)); // a dry run reads only and takes no lock
        other.unlock();
        QVERIFY(!s.sweepGoing());
        QVERIFY(s.sweep(day, false)->files.size() > 0);
        QVERIFY(!QFileInfo::exists(root() + "/sweep.lock")); // nothing is left behind
    }
};

QTEST_GUILESS_MAIN(TestCanvasSweep)
#include "test_canvas_sweep.moc"
