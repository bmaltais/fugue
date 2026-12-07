#include "canvas_store.h"

#include <algorithm>
#include <optional>
#include <set>

#include <fcntl.h>
#include <sys/stat.h>

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QSet>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLockFile>
#include <QRegularExpression>
#include <QUuid>

#include "engine/atomic_file.h"
#include "engine/canonical.h"
#include "engine/canvas_layer_merge.h"
#include "engine/canvas_tree_resize.h"
#include "engine/canvas_layer_ops.h"
#include "engine/canvas_resize.h"
#include "engine/canvas_transform.h"
#include "engine/hash.h"
#include "engine/new_canvas.h"
#include "engine/paint_file.h"
#include "engine/paths.h"

namespace fugue::canvas {

using mask::LayerKind;
using mask::MaskPaint;
using mask::PaintDocument;

namespace {

Error corrupt(const QString &what) {
    return makeError(QStringLiteral("canvas_corrupt"), QStringLiteral("The canvas store is damaged: %1.").arg(what),
                     QStringLiteral("The files under the store folder are written once and never changed; restore them from a backup, or export the canvas from another copy."));
}

Error notFound(const QString &what) {
    return makeError(QStringLiteral("canvas_not_found"), QStringLiteral("There is no %1.").arg(what),
                     QStringLiteral("A canvas belongs to the project (or the Default) it was made in: open that one, or make one here with `fugue canvas new` or `fugue canvas import` (add `--project <name>` to put it in a project), which prints its id."));
}

QString kindName(LayerKind kind) {
    return kind == LayerKind::Mask ? QStringLiteral("mask") : kind == LayerKind::Picture ? QStringLiteral("picture") : QStringLiteral("paint");
}

bool kindFromName(const QString &name, LayerKind *kind) {
    if (name == QLatin1String("paint"))
        *kind = LayerKind::Paint;
    else if (name == QLatin1String("mask"))
        *kind = LayerKind::Mask;
    else if (name == QLatin1String("picture"))
        *kind = LayerKind::Picture;
    else
        return false;
    return true;
}

QString hexOf(const QString &hash) { return hash.mid(QStringLiteral("sha256:").size()); }

bool readFile(const QString &path, QByteArray *bytes) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    *bytes = file.readAll();
    return true;
}

QByteArray jsonBytes(const QJsonObject &object) { return QJsonDocument(object).toJson(QJsonDocument::Indented); }

// Says that an object that is already stored is used now: its mtime becomes the present. A sweep (canvas_sweep.cpp) removes only
// files older than its age, so a revision that names a tile or tree a deleted canvas left is safe from the moment it is written,
// as one that wrote a new file is. False when the file is not there (or cannot be touched): the caller writes it.
// The name is looked at again after the touch: utimensat finds the file by its name before it sets the time, so a sweep can rename
// it aside in between, judge it still old, and delete it while the touch reports success. Still under its name after the touch, it
// was either touched before any rename (the sweep then sees it young and puts it back) or has been put back already.
bool touchObject(const QString &path) {
    const QByteArray name = QFile::encodeName(path);
    struct stat info {};
    return utimensat(AT_FDCWD, name.constData(), nullptr, 0) == 0 && ::lstat(name.constData(), &info) == 0 && S_ISREG(info.st_mode);
}

// Writes an object once: an existing file of this name is the same content, since the name is its hash.
Errors writeOnce(const QString &path, const QByteArray &bytes, const QString &what) {
    if (touchObject(path))
        return {};
    return replaceFile(path, bytes, what);
}

} // namespace

bool isCanvasId(const QString &text) {
    static const QRegularExpression pattern(QStringLiteral("^[a-z0-9][a-z0-9_-]{0,63}$"));
    return pattern.match(text).hasMatch();
}

int groupDepth(const LayerRecord &layer) {
    if (!layer.group)
        return 0;
    int deepest = 0;
    for (const LayerRecord &child : layer.children)
        deepest = std::max(deepest, groupDepth(child));
    return deepest + 1;
}

bool treeHasGroup(const Tree &tree) {
    return std::any_of(tree.layers.begin(), tree.layers.end(), [](const LayerRecord &l) { return l.group; });
}

int LayerRecord::tileCount() const {
    int count = int(tiles.size());
    if (source)
        count += source->tileCount();
    for (const LayerRecord &child : children)
        count += child.tileCount();
    return count;
}

int Tree::tileCount() const {
    int count = 0;
    for (const LayerRecord &layer : layers)
        count += layer.tileCount();
    return count;
}

namespace {

QJsonObject layerToJson(const LayerRecord &layer) {
    QJsonObject tiles;
    for (const auto &[key, hash] : layer.tiles)
        tiles.insert(key.text(), hash);
    // A group is kind "group" with its children; a store from before groups reads it as an unknown kind (canvas_corrupt) rather than as an empty layer.
    QJsonObject item{{"name", layer.name}, {"kind", layer.group ? QStringLiteral("group") : kindName(layer.kind)}, {"visible", layer.visible}, {"opacity", layer.opacity}, {"tiles", tiles}};
    // Only what differs from the default, so a tree from before these existed has the same hash.
    if (layer.group) {
        QJsonArray children;
        for (const LayerRecord &child : layer.children)
            children.append(layerToJson(child));
        item.insert("children", children);
    }
    if (!layer.compositeOp.isEmpty())
        item.insert("blend", layer.compositeOp);
    if (layer.locked)
        item.insert("locked", true);
    if (layer.source)
        item.insert("source", sourceToJson(*layer.source));
    if (layer.hasMask) {
        QJsonObject maskTiles;
        for (const auto &[key, hash] : layer.maskTiles)
            maskTiles.insert(key.text(), hash);
        item.insert("mask", QJsonObject{{"enabled", layer.maskEnabled}, {"tiles", maskTiles}});
    }
    if (!layer.producer.isEmpty() || !layer.created.isEmpty())
        item.insert("origin", QJsonObject{{"producer", layer.producer}, {"time", layer.created}});
    return item;
}

Result<LayerRecord> layerFromJson(const QJsonObject &item, int width, int height, int depth) {
    LayerRecord layer;
    const QString kind = item.value("kind").toString();
    layer.group = kind == QLatin1String("group");
    if (layer.group)
        layer.kind = LayerKind::Paint;
    if ((!layer.group && !kindFromName(kind, &layer.kind)) || !item.value("name").isString() || !item.value("visible").isBool() ||
        !item.value("opacity").isDouble())
        return corrupt(QStringLiteral("a layer of a tree is not well formed"));
    layer.name = item.value("name").toString();
    layer.visible = item.value("visible").toBool();
    layer.opacity = item.value("opacity").toDouble();
    const QJsonObject tiles = item.value("tiles").toObject();
    if ((layer.kind == LayerKind::Picture || layer.group) && !tiles.isEmpty())
        return corrupt(QStringLiteral("a picture layer or a group has tiles"));
    const auto readTiles = [width, height](const QJsonObject &from, TileMap *to) {
        for (auto it = from.begin(); it != from.end(); ++it) {
            TileKey key;
            if (!TileKey::parse(it.key(), &key) || key.x >= tilesAcross(width) || key.y >= tilesDown(height) || !isSha256(it.value().toString()))
                return false;
            to->emplace(key, it.value().toString());
        }
        return true;
    };
    if (!readTiles(tiles, &layer.tiles))
        return corrupt(QStringLiteral("a tile of a tree is not well formed"));
    if (layer.group) {
        const QJsonArray children = item.value("children").toArray();
        if (children.isEmpty() || depth >= maxGroupDepth)
            return corrupt(QStringLiteral("a group of a tree is empty or nested too deep"));
        for (const QJsonValue &value : children) {
            Result<LayerRecord> child = layerFromJson(value.toObject(), width, height, depth + 1);
            if (!child)
                return child;
            if (!child->group && child->kind != LayerKind::Paint)
                return corrupt(QStringLiteral("a group holds a mask or picture layer"));
            layer.children.push_back(std::move(child.value()));
        }
    }
    if (item.contains("blend")) {
        layer.compositeOp = item.value("blend").toString();
        if (layer.compositeOp.isEmpty() || layer.compositeOp.size() > 64)
            return corrupt(QStringLiteral("a layer's blend is not well formed"));
    }
    if (item.contains("mask")) {
        const QJsonObject mask = item.value("mask").toObject();
        if (layer.kind == LayerKind::Mask || !mask.value("enabled").isBool() || !readTiles(mask.value("tiles").toObject(), &layer.maskTiles))
            return corrupt(QStringLiteral("a layer's mask is not well formed"));
        layer.hasMask = true;
        layer.maskEnabled = mask.value("enabled").toBool();
    }
    if (item.contains("locked")) {
        if (!item.value("locked").isBool())
            return corrupt(QStringLiteral("a layer's lock is not well formed"));
        layer.locked = item.value("locked").toBool();
    }
    if (item.contains("source")) {
        if (layer.group || layer.kind != LayerKind::Paint)
            return corrupt(QStringLiteral("a group, mask or picture layer has an original"));
        Result<LayerSource> source = sourceFromJson(item.value("source").toObject());
        if (!source)
            return Result<LayerRecord>(source.errors());
        layer.source = std::move(source.value());
    }
    if (item.contains("origin")) {
        const QJsonObject origin = item.value("origin").toObject();
        layer.producer = origin.value("producer").toString();
        layer.created = origin.value("time").toString();
    }
    return layer;
}

// Counts the layers (groups' children included) and tiles (masks included) of a JSON layer list; false past a cap or too deep.
bool withinCaps(const QJsonArray &layers, int depth, int *layerTotal, int *tileTotal) {
    if (depth > maxGroupDepth && !layers.isEmpty())
        return false;
    for (const QJsonValue &value : layers) {
        const QJsonObject item = value.toObject();
        *layerTotal += 1;
        *tileTotal += item.value("tiles").toObject().size() + item.value("mask").toObject().value("tiles").toObject().size() +
                      item.value("source").toObject().value("tiles").toObject().size() +
                      item.value("source").toObject().value("mask").toObject().value("tiles").toObject().size();
        if (*layerTotal > maxTreeLayers || *tileTotal > maxTreeTiles)
            return false;
        if (!withinCaps(item.value("children").toArray(), depth + 1, layerTotal, tileTotal))
            return false;
    }
    return true;
}

} // namespace

QJsonObject treeToJson(const Tree &tree) {
    QJsonArray layers;
    for (const LayerRecord &layer : tree.layers)
        layers.append(layerToJson(layer));
    return QJsonObject{{"format", storeFormat}, {"width", tree.width}, {"height", tree.height}, {"layers", layers}};
}

Result<Tree> treeFromJson(const QJsonObject &object) {
    if (object.value("format").toInt() != storeFormat)
        return corrupt(QStringLiteral("a tree has an unknown format"));
    Tree tree;
    tree.width = object.value("width").toInt();
    tree.height = object.value("height").toInt();
    if (tree.width < 1 || tree.height < 1 || qint64(tree.width) * tree.height > mask::paintFileMaxPixels)
        return corrupt(QStringLiteral("a tree has a size that cannot be"));
    // A tree comes from files that may be someone else's: its size is bounded before it is walked. Layers and tiles are
    // counted through the groups' children too (to the depth a tree may have), masks included.
    const QJsonArray layerList = object.value("layers").toArray();
    int layerTotal = 0, tileTotal = 0;
    if (!withinCaps(layerList, 0, &layerTotal, &tileTotal))
        return corrupt(layerTotal > maxTreeLayers ? QStringLiteral("a tree has more than %1 layers").arg(maxTreeLayers)
                                                  : tileTotal > maxTreeTiles ? QStringLiteral("a tree has more than %1 tiles").arg(maxTreeTiles)
                                                                             : QStringLiteral("a tree has groups nested too deep"));
    for (const QJsonValue &value : layerList) {
        Result<LayerRecord> layer = layerFromJson(value.toObject(), tree.width, tree.height, 0);
        if (!layer)
            return Result<Tree>(layer.errors());
        tree.layers.push_back(std::move(layer.value()));
    }
    return tree;
}

Result<Tree> treeOf(const PaintDocument &document, const TileSink &consume) {
    Tree tree;
    tree.width = document.width();
    tree.height = document.height();
    for (int position = 0; position < document.layerCount(); ++position) {
        const mask::LayerInfo info = document.layer(position);
        LayerRecord layer;
        layer.name = info.name;
        layer.kind = info.kind;
        layer.visible = info.visible;
        layer.opacity = info.opacity;
        layer.compositeOp = info.compositeOp;
        layer.locked = info.locked;
        layer.producer = info.producer;
        layer.created = info.created;
        if (const MaskPaint *mask = document.maskPixels(info.id)) {
            Result<TileMap> tiles = cutLayer(*mask, consume);
            if (!tiles)
                return Result<Tree>(tiles.errors());
            layer.hasMask = true;
            layer.maskEnabled = info.maskEnabled;
            layer.maskTiles = std::move(tiles.value());
        }
        if (info.kind != LayerKind::Picture) {
            const MaskPaint *pixels = document.pixels(info.id);
            if (!pixels)
                return corrupt(QStringLiteral("a layer has no pixels"));
            Result<TileMap> tiles = cutLayer(*pixels, consume);
            if (!tiles)
                return Result<Tree>(tiles.errors());
            layer.tiles = std::move(tiles.value());
        }
        tree.layers.push_back(std::move(layer));
    }
    return tree;
}

CanvasStore::CanvasStore(QString root, Clock clock) : m_root(QDir::cleanPath(std::move(root))), m_clock(std::move(clock)) {}

CanvasStore CanvasStore::forSession() { return CanvasStore(dataDir() + QStringLiteral("/canvases")); }

QString CanvasStore::canvasDir(const QString &canvasId) const { return m_root + QStringLiteral("/canvases/") + canvasId; }
QString CanvasStore::blobPath(const QString &hash) const {
    const QString hex = hexOf(hash);
    return m_root + QStringLiteral("/blobs/") + hex.left(2) + QLatin1Char('/') + hex + QStringLiteral(".png");
}
QString CanvasStore::treePath(const QString &hash) const { return m_root + QStringLiteral("/trees/") + hexOf(hash) + QStringLiteral(".json"); }

Errors CanvasStore::storeBlob(const QString &hash, const MaskPaint &tile) {
    const QString path = blobPath(hash);
    if (touchObject(path))
        return {};
    const Result<QByteArray> png = tileToPng(tile);
    if (!png)
        return png.errors();
    return replaceFile(path, png.value(), QStringLiteral("a canvas tile"));
}

std::optional<Result<MaskPaint>> CanvasStore::readStoredBlob(const QString &hash, int width, int height, int channels) const {
    QByteArray png;
    if (!readFile(blobPath(hash), &png))
        return std::nullopt;
    Result<MaskPaint> tile = tileFromPng(png, channels);
    if (!tile)
        return Result<MaskPaint>(corrupt(QStringLiteral("the tile %1 does not decode").arg(hash)));
    const QString actual = tileHash(tile->width(), tile->height(), tile->channels(), tileBytes(*tile, mask::IRect{0, 0, tile->width(), tile->height()}));
    if (actual != hash || tile->width() != width || tile->height() != height)
        return Result<MaskPaint>(corrupt(QStringLiteral("the tile %1 does not hold the pixels it is named for").arg(hash)));
    return tile;
}

Result<MaskPaint> CanvasStore::readBlob(const QString &hash, int width, int height, int channels) const {
    const std::optional<Result<MaskPaint>> found = readStoredBlob(hash, width, height, channels);
    return found ? *found : Result<MaskPaint>(corrupt(QStringLiteral("the tile %1 is missing").arg(hash)));
}

Result<QString> CanvasStore::storeTree(const PaintDocument &document) {
    const Result<Tree> tree = treeOf(document, [this](const TileKey &, const QString &hash, const MaskPaint &tile) { return storeBlob(hash, tile); });
    if (!tree)
        return Result<QString>(tree.errors());
    return storeTreeRecord(tree.value());
}

Result<QString> CanvasStore::treeHashOf(const PaintDocument &document) {
    const Result<Tree> tree = treeOf(document);
    if (!tree)
        return Result<QString>(tree.errors());
    const QString hash = canonicalHash(treeToJson(tree.value()));
    if (hash.isEmpty())
        return corrupt(QStringLiteral("a tree has no canonical form"));
    return hash;
}

Result<Tree> CanvasStore::tree(const QString &treeHash) const {
    QByteArray bytes;
    if (!isSha256(treeHash) || !readFile(treePath(treeHash), &bytes))
        return notFound(QStringLiteral("stored tree %1").arg(treeHash));
    const QJsonObject json = QJsonDocument::fromJson(bytes).object();
    if (canonicalHash(json) != treeHash)
        return corrupt(QStringLiteral("the tree %1 is not the content it is named for").arg(treeHash));
    return treeFromJson(json);
}

Result<Revision> CanvasStore::addRevision(const QString &canvasId, const PaintDocument &document, const QString &parent, const QString &producer) {
    if (!isCanvasId(canvasId) || !QFileInfo::exists(canvasDir(canvasId) + QStringLiteral("/canvas.json")))
        return notFound(QStringLiteral("canvas %1").arg(canvasId));
    if (!parent.isEmpty() && !revision(canvasId, parent))
        return notFound(QStringLiteral("revision %1 in canvas %2").arg(parent, canvasId));
    const Result<QString> treeHash = storeTree(document);
    if (!treeHash)
        return Result<Revision>(treeHash.errors());
    return addCommit(canvasId, treeHash.value(), parent, producer);
}

namespace {

QJsonObject commitRecord(const Revision &made) {
    return QJsonObject{{"format", storeFormat},
                       {"tree", made.tree},
                       {"parent", made.parent.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(made.parent)},
                       {"producer", made.producer},
                       {"time", made.time}};
}

} // namespace

Revision CanvasStore::makeRevision(const QString &tree, const QString &parent, const QString &producer, const QString &time) {
    Revision made;
    made.tree = tree;
    made.parent = parent;
    made.producer = producer;
    made.time = time;
    made.id = canonicalHash(commitRecord(made));
    return made;
}

Result<Revision> CanvasStore::addCommit(const QString &canvasId, const QString &treeHash, const QString &parent, const QString &producer) {
    const Revision made = makeRevision(treeHash, parent, producer, isoTime(utcNow(m_clock)));
    const Errors written = writeOnce(canvasDir(canvasId) + QStringLiteral("/commits/") + hexOf(made.id) + QStringLiteral(".json"), jsonBytes(commitRecord(made)),
                                     QStringLiteral("a canvas revision"));
    if (hasErrors(written))
        return Result<Revision>(written);
    return made;
}

Result<QString> CanvasStore::storeTreeRecord(const Tree &tree) {
    for (const LayerRecord &layer : tree.layers)
        if (groupDepth(layer) > maxGroupDepth)
            return Result<QString>(makeError(QStringLiteral("input_invalid"), QStringLiteral("Groups nest at most %1 deep.").arg(maxGroupDepth),
                                             QStringLiteral("Ungroup one of the outer groups first.")));
    const QJsonObject json = treeToJson(tree);
    // The caps treeFromJson enforces on reading: a tree past them would be stored and then read back as canvas_corrupt.
    int layerTotal = 0, tileTotal = 0;
    if (!withinCaps(json.value("layers").toArray(), 0, &layerTotal, &tileTotal))
        return Result<QString>(makeError(QStringLiteral("input_invalid"),
                                         layerTotal > maxTreeLayers ? QStringLiteral("The canvas would have more than %1 layers (groups' layers included), which is the most it can hold.").arg(maxTreeLayers)
                                         : tileTotal > maxTreeTiles ? QStringLiteral("The canvas would have more than %1 tiles, which is the most it can hold.").arg(maxTreeTiles)
                                                                    : QStringLiteral("Groups nest at most %1 deep.").arg(maxGroupDepth),
                                         QStringLiteral("Delete or merge layers, or make the canvas smaller.")));
    const QString hash = canonicalHash(json);
    if (hash.isEmpty())
        return corrupt(QStringLiteral("a tree has no canonical form"));
    const Errors written = writeOnce(treePath(hash), jsonBytes(json), QStringLiteral("a canvas tree"));
    if (hasErrors(written))
        return Result<QString>(written);
    return hash;
}

Result<Revision> CanvasStore::revision(const QString &canvasId, const QString &revisionId) const {
    QByteArray bytes;
    if (!isCanvasId(canvasId) || !isSha256(revisionId) ||
        !readFile(canvasDir(canvasId) + QStringLiteral("/commits/") + hexOf(revisionId) + QStringLiteral(".json"), &bytes))
        return notFound(QStringLiteral("revision %1 in canvas %2").arg(revisionId, canvasId));
    const QJsonObject json = QJsonDocument::fromJson(bytes).object();
    if (canonicalHash(json) != revisionId || json.value("format").toInt() != storeFormat || !isSha256(json.value("tree").toString()) ||
        !json.value("producer").isString() || !json.value("time").isString() || !(json.value("parent").isNull() || isSha256(json.value("parent").toString())))
        return corrupt(QStringLiteral("the revision %1 is not the record it is named for").arg(revisionId));
    Revision found;
    found.id = revisionId;
    found.tree = json.value("tree").toString();
    found.parent = json.value("parent").toString();
    found.producer = json.value("producer").toString();
    found.time = json.value("time").toString();
    return found;
}

Result<CanvasInfo> CanvasStore::info(const QString &canvasId) const {
    QByteArray bytes;
    if (!isCanvasId(canvasId) || !readFile(canvasDir(canvasId) + QStringLiteral("/canvas.json"), &bytes))
        return notFound(QStringLiteral("canvas %1").arg(canvasId));
    const QJsonObject json = QJsonDocument::fromJson(bytes).object();
    if (json.value("id").toString() != canvasId)
        return corrupt(QStringLiteral("canvas.json of %1 names another canvas").arg(canvasId));
    CanvasInfo found;
    found.id = canvasId;
    found.name = json.value("name").toString();
    found.created = json.value("created").toString();
    QByteArray head;
    if (readFile(canvasDir(canvasId) + QStringLiteral("/head"), &head))
        found.head = QString::fromLatin1(head).trimmed();
    return found;
}

Result<CanvasInfo> CanvasStore::rename(const QString &canvasId, const QString &name) {
    const Result<CanvasInfo> canvas = info(canvasId);
    if (!canvas)
        return canvas;
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty())
        return makeError(QStringLiteral("input_invalid"), QStringLiteral("A canvas needs a name."));
    const QJsonObject record{{"format", storeFormat}, {"id", canvasId}, {"name", trimmed}, {"created", canvas->created}};
    const Errors written = replaceFile(canvasDir(canvasId) + QStringLiteral("/canvas.json"), jsonBytes(record), QStringLiteral("canvas.json"));
    if (hasErrors(written))
        return Result<CanvasInfo>(written);
    return info(canvasId);
}

Result<GuideSet> CanvasStore::guides(const QString &canvasId) const {
    if (!isCanvasId(canvasId) || !QFileInfo::exists(canvasDir(canvasId) + QStringLiteral("/canvas.json")))
        return notFound(QStringLiteral("canvas %1").arg(canvasId));
    QByteArray bytes;
    if (!readFile(canvasDir(canvasId) + QStringLiteral("/guides.json"), &bytes))
        return GuideSet{};
    return guidesFromJson(bytes);
}

Errors CanvasStore::setGuides(const QString &canvasId, const GuideSet &set) {
    if (!isCanvasId(canvasId) || !QFileInfo::exists(canvasDir(canvasId) + QStringLiteral("/canvas.json")))
        return {notFound(QStringLiteral("canvas %1").arg(canvasId))};
    if (set.guides.size() > size_t(maxGuides))
        return {makeError(QStringLiteral("input_invalid"), QStringLiteral("A canvas holds at most %1 guides.").arg(maxGuides))};
    return replaceFile(canvasDir(canvasId) + QStringLiteral("/guides.json"), guidesToJson(set), QStringLiteral("the canvas's guides"));
}

void CanvasStore::touchObjectsOfCommits(const QString &canvasId) const {
    std::set<QString> trees, tiles;
    QDirIterator it(canvasDir(canvasId) + QStringLiteral("/commits"), {QStringLiteral("*.json")}, QDir::Files);
    while (it.hasNext()) {
        const Result<Revision> found = revision(canvasId, QStringLiteral("sha256:") + QFileInfo(it.next()).completeBaseName());
        if (!found || !trees.insert(found->tree).second)
            continue;
        (void)touchObject(treePath(found->tree));
        if (const Result<Tree> stored = tree(found->tree))
            for (const QString &hash : tileHashesOf(stored.value()))
                if (tiles.insert(hash).second)
                    (void)touchObject(blobPath(hash));
    }
}

Result<CanvasInfo> CanvasStore::duplicate(const QString &canvasId, const QString &name) {
    const Result<CanvasInfo> canvas = info(canvasId);
    if (!canvas)
        return canvas;
    const QString id = QStringLiteral("canvas-") + QUuid::createUuid().toString(QUuid::Id128).left(12);
    const QString from = canvasDir(canvasId), to = canvasDir(id);
    const auto fail = [&to](const Errors &errors) {
        QDir(to).removeRecursively(); // a copy that was never complete: only this call knew it
        return Result<CanvasInfo>(errors);
    };
    const Errors folder = makeFolder(to);
    if (hasErrors(folder))
        return fail(folder);
    // The head is read under its lock, so a move that is under way is either in the copy or not.
    QLockFile lock(from + QStringLiteral("/head.lock"));
    lock.setStaleLockTime(30000);
    if (!lock.tryLock(10000))
        return fail({makeError(QStringLiteral("node_failed"), QStringLiteral("Another process holds the lock of canvas %1.").arg(canvasId))});
    // A remove() that took the lock first has deleted canvas.json by now, and what is left of the folder is no canvas to copy.
    if (const Result<CanvasInfo> still = info(canvasId); !still)
        return fail(still.errors());
    for (const QString &sub : {QStringLiteral("commits"), QStringLiteral("resolved")}) {
        const Errors made = makeFolder(to + QLatin1Char('/') + sub);
        if (hasErrors(made))
            return fail(made);
        QDirIterator it(from + QLatin1Char('/') + sub, QDir::Files);
        while (it.hasNext()) {
            it.next();
            if (!QFile::copy(it.filePath(), to + QLatin1Char('/') + sub + QLatin1Char('/') + it.fileName()))
                return fail({makeError(QStringLiteral("node_failed"), QStringLiteral("A canvas file could not be copied: %1").arg(it.fileName()))});
        }
    }
    QByteArray head;
    if (readFile(from + QStringLiteral("/head"), &head)) {
        const Errors written = replaceFile(to + QStringLiteral("/head"), head, QStringLiteral("the canvas head"));
        if (hasErrors(written))
            return fail(written);
    }
    // The copy names the trees and tiles of every revision it holds, and they are the old canvas's: say they are used now, before the
    // copy is a canvas (canvas.json is last) and while the lock keeps remove() from deleting the old one. A sweep that is marking meanwhile
    // sees neither canvas (the old one gone, the new one with no canvas.json yet), and would take them as unused.
    touchObjectsOfCommits(id);
    lock.unlock();
    if (QByteArray guideBytes; readFile(from + QStringLiteral("/guides.json"), &guideBytes)) { // the guides go with it (#253)
        const Errors copied = replaceFile(to + QStringLiteral("/guides.json"), guideBytes, QStringLiteral("the canvas's guides"));
        if (hasErrors(copied))
            return fail(copied);
    }
    const QString copyName = name.trimmed().isEmpty() ? canvas->name + QStringLiteral(" copy") : name.trimmed();
    const QJsonObject record{{"format", storeFormat}, {"id", id}, {"name", copyName}, {"created", isoTime(utcNow(m_clock))}};
    const Errors written = replaceFile(to + QStringLiteral("/canvas.json"), jsonBytes(record), QStringLiteral("canvas.json"));
    if (hasErrors(written))
        return fail(written);
    return info(id);
}

Result<QString> CanvasStore::remove(const QString &canvasId) {
    const Result<CanvasInfo> canvas = info(canvasId);
    if (!canvas)
        return Result<QString>(canvas.errors());
    QLockFile lock(canvasDir(canvasId) + QStringLiteral("/head.lock"));
    lock.setStaleLockTime(30000);
    if (!lock.tryLock(10000))
        return makeError(QStringLiteral("node_failed"), QStringLiteral("Another process holds the lock of canvas %1.").arg(canvasId));
    // canvas.json goes first: a canvas without it is not one (info, list), whatever the rest of the removal does.
    QFile::remove(canvasDir(canvasId) + QStringLiteral("/canvas.json"));
    lock.unlock();
    if (!QDir(canvasDir(canvasId)).removeRecursively())
        return makeError(QStringLiteral("node_failed"), QStringLiteral("Canvas %1 could not be fully removed.").arg(canvasId));
    return canvasId;
}

Result<Commit> CanvasStore::clear(const QString &canvasId, const QString &expected, const QString &producer) {
    const Result<CanvasInfo> canvas = info(canvasId);
    if (!canvas)
        return Result<Commit>(canvas.errors());
    if (canvas->head != expected)
        return Commit{Revision{}, HeadMove{false, canvas->head}};
    const Result<Revision> base = revision(canvasId, expected);
    if (!base)
        return Result<Commit>(base.errors());
    const Result<Tree> baseTree = tree(base->tree);
    if (!baseTree)
        return Result<Commit>(baseTree.errors());
    const Result<mask::PaintDocument> blank = mask::blankCanvas(baseTree->width, baseTree->height, mask::CanvasBackground{});
    if (!blank)
        return Result<Commit>(blank.errors());
    return commit(canvasId, blank.value(), expected, producer);
}

Result<Commit> CanvasStore::resize(const QString &canvasId, const QString &expected, const mask::IRect &to, edgefill::Mode fill, int blur, const QString &producer) {
    const Result<CanvasInfo> canvas = info(canvasId);
    if (!canvas)
        return Result<Commit>(canvas.errors());
    if (canvas->head != expected)
        return Commit{Revision{}, HeadMove{false, canvas->head}};
    // At the tree level, so a group stays one: every layer and every child of a group is moved and re-tiled.
    const TileReader read = [this](const QString &hash, int width, int height, int channels) { return readBlob(hash, width, height, channels); };
    const TileSink sink = [this](const TileKey &, const QString &hash, const MaskPaint &tile) { return storeBlob(hash, tile); };
    return commitTree(canvasId, expected, [&](const Tree &tree) { return resizedTree(tree, to, fill, blur, read, sink); }, producer, true, true);
}

std::vector<CanvasInfo> CanvasStore::list() const {
    std::vector<CanvasInfo> found;
    const QDir folder(m_root + QStringLiteral("/canvases"));
    for (const QString &name : folder.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        const Result<CanvasInfo> canvas = info(name);
        if (canvas)
            found.push_back(canvas.value());
    }
    std::sort(found.begin(), found.end(), [](const CanvasInfo &a, const CanvasInfo &b) { return a.created != b.created ? a.created > b.created : a.id < b.id; });
    return found;
}

Result<HeadMove> CanvasStore::moveHead(const QString &canvasId, const QString &expected, const QString &revisionId) {
    const Result<CanvasInfo> canvas = info(canvasId);
    if (!canvas)
        return Result<HeadMove>(canvas.errors());
    if (!revision(canvasId, revisionId))
        return notFound(QStringLiteral("revision %1 in canvas %2").arg(revisionId, canvasId));
    QLockFile lock(canvasDir(canvasId) + QStringLiteral("/head.lock"));
    lock.setStaleLockTime(30000);
    if (!lock.tryLock(10000))
        return makeError(QStringLiteral("node_failed"), QStringLiteral("Another process holds the lock of canvas %1.").arg(canvasId));
    QByteArray head; // read under the lock
    readFile(canvasDir(canvasId) + QStringLiteral("/head"), &head);
    const QString current = QString::fromLatin1(head).trimmed();
    if (current != expected)
        return HeadMove{false, current};
    const Errors written = replaceFile(canvasDir(canvasId) + QStringLiteral("/head"), revisionId.toLatin1() + '\n', QStringLiteral("the canvas head"));
    if (hasErrors(written))
        return Result<HeadMove>(written);
    return HeadMove{true, revisionId};
}

Result<Commit> CanvasStore::commit(const QString &canvasId, const PaintDocument &document, const QString &expectedHead, const QString &producer) {
    const Result<Revision> added = addRevision(canvasId, document, expectedHead, producer);
    if (!added)
        return Result<Commit>(added.errors());
    const Result<HeadMove> moved = moveHead(canvasId, expectedHead, added->id);
    if (!moved)
        return Result<Commit>(moved.errors());
    return Commit{added.value(), moved.value()};
}

Result<CanvasInfo> CanvasStore::create(const QString &name, const PaintDocument &document, const QString &producer) {
    return createWithEdits(name, document, {}, producer);
}

Result<Tree> CanvasStore::loadTree(const QString &canvasId, const QString &revisionId) const {
    const Result<Revision> found = revision(canvasId, revisionId);
    if (!found)
        return Result<Tree>(found.errors());
    return tree(found->tree);
}

Result<Tree> CanvasStore::editedTreeOf(const PaintDocument &document, const std::vector<LayerEdit> &edits) {
    Result<Tree> start = treeOf(document);
    if (!start)
        return start;
    Tree current = start.value();
    for (const LayerEdit &edit : edits) {
        Result<Tree> next = applyLayerEdit(current, edit);
        if (!next)
            return next;
        current = next.value();
    }
    return current;
}

QString CanvasStore::editInFolder(const QString &canvasId) const { return isCanvasId(canvasId) ? canvasDir(canvasId) + QStringLiteral("/edit-in") : QString(); }

Result<Commit> CanvasStore::commitWithEdits(const QString &canvasId, const PaintDocument &document, const std::vector<LayerEdit> &edits, const QString &expectedHead, const QString &producer,
                                            const std::function<void(Tree &)> &adjust) {
    Result<Tree> edited = editedTreeOf(document, edits);
    if (!edited)
        return Result<Commit>(edited.errors());
    if (adjust)
        adjust(edited.value());
    // Checked before a tile is stored, as commitTree does: a head that is not the expected one stores nothing.
    const Result<CanvasInfo> canvas = info(canvasId);
    if (!canvas)
        return Result<Commit>(canvas.errors());
    if (canvas->head != expectedHead) {
        const Result<Revision> from = revision(canvasId, expectedHead);
        if (!from)
            return Result<Commit>(from.errors());
        return Commit{from.value(), HeadMove{false, canvas->head}};
    }
    // The document's tiles are stored first, then the edited tree (the groups hold the same tiles) is the new revision.
    const Result<Tree> stored = treeOf(document, [this](const TileKey &, const QString &hash, const MaskPaint &tile) { return storeBlob(hash, tile); });
    if (!stored)
        return Result<Commit>(stored.errors());
    return commitTree(canvasId, expectedHead, [&edited](const Tree &) { return edited; }, producer, true);
}

Result<CanvasInfo> CanvasStore::createWithEdits(const QString &name, const PaintDocument &document, const std::vector<LayerEdit> &edits, const QString &producer) {
    // A document with edits is checked before anything is made on disk.
    std::optional<Tree> edited;
    if (!edits.empty()) {
        Result<Tree> done = editedTreeOf(document, edits);
        if (!done)
            return Result<CanvasInfo>(done.errors());
        edited = done.value();
    }
    const QString id = QStringLiteral("canvas-") + QUuid::createUuid().toString(QUuid::Id128).left(12);
    const QString dir = canvasDir(id);
    const Errors folder = makeFolder(dir + QStringLiteral("/commits"));
    if (hasErrors(folder))
        return Result<CanvasInfo>(folder);
    const auto fail = [&dir](const Errors &errors) {
        QDir(dir).removeRecursively(); // a canvas that was never complete: only this call knew it
        return Result<CanvasInfo>(errors);
    };
    const QJsonObject record{{"format", storeFormat}, {"id", id}, {"name", name}, {"created", isoTime(utcNow(m_clock))}};
    const Errors written = replaceFile(dir + QStringLiteral("/canvas.json"), jsonBytes(record), QStringLiteral("canvas.json"));
    if (hasErrors(written))
        return fail(written);
    Result<Commit> first = Result<Commit>(makeError(QStringLiteral("node_failed"), QStringLiteral("The new canvas has no revision.")));
    if (!edited) {
        first = commit(id, document, QString(), producer);
    } else {
        // The tiles of the document are stored, then the edited tree names them: the groups hold the same tiles.
        const Result<Tree> stored = treeOf(document, [this](const TileKey &, const QString &hash, const MaskPaint &tile) { return storeBlob(hash, tile); });
        const Result<QString> treeHash = stored ? storeTreeRecord(*edited) : Result<QString>(stored.errors());
        const Result<Revision> added = treeHash ? addCommit(id, treeHash.value(), QString(), producer) : Result<Revision>(treeHash.errors());
        if (!added) {
            first = Result<Commit>(added.errors());
        } else {
            const Result<HeadMove> moved = moveHead(id, QString(), added->id);
            first = moved ? Result<Commit>(Commit{added.value(), moved.value()}) : Result<Commit>(moved.errors());
        }
    }
    if (!first || !first->move.moved)
        return fail(first ? Errors{makeError(QStringLiteral("node_failed"), QStringLiteral("The new canvas's head could not be set."))} : first.errors());
    return info(id);
}

Result<CanvasInfo> CanvasStore::importCanvas(const QString &wantedId, const QString &name, const std::vector<ImportedRevision> &chain, const TileFetch &fetch) {
    const auto invalid = [](const QString &why) { return Result<CanvasInfo>(makeError(QStringLiteral("input_invalid"), why)); };
    const QString title = name.simplified();
    if (title.isEmpty() || title.size() > 200)
        return invalid(QStringLiteral("A canvas needs a name of 1 to 200 characters."));
    if (chain.empty())
        return invalid(QStringLiteral("A canvas needs at least one revision."));
    // Checked first, with nothing written: the chain and every distinct tree (once, whatever the number of revisions).
    QString previous;
    QSet<const Tree *> checked;
    for (const ImportedRevision &item : chain) {
        const Revision &rev = item.revision;
        if (!item.tree || !isSha256(rev.id) || !isSha256(rev.tree) || (!rev.parent.isEmpty() && !isSha256(rev.parent)) || rev.producer.size() > 200 || rev.time.size() > 64)
            return invalid(QStringLiteral("A revision of the canvas is not well formed."));
        if (rev.parent != previous)
            return invalid(QStringLiteral("The revisions of the canvas are not one line of parents."));
        if (makeRevision(rev.tree, rev.parent, rev.producer, rev.time).id != rev.id)
            return corrupt(QStringLiteral("the revision %1 is not the record it is named for").arg(rev.id));
        if (!checked.contains(item.tree.get())) {
            if (canonicalHash(treeToJson(*item.tree)) != rev.tree)
                return corrupt(QStringLiteral("the tree %1 is not the content it is named for").arg(rev.tree));
            checked.insert(item.tree.get());
        }
        previous = rev.id;
    }
    // The folder is claimed with a plain mkdir, which fails when it exists: two imports of one id cannot share it, and a
    // failure removes only a folder this call made.
    QDir().mkpath(m_root + QStringLiteral("/canvases"));
    QString id, dir;
    bool claimed = false;
    for (int attempt = 0; attempt < 8 && !claimed; ++attempt) {
        id = attempt == 0 && isCanvasId(wantedId) ? wantedId : QStringLiteral("canvas-") + QUuid::createUuid().toString(QUuid::Id128).left(12);
        dir = canvasDir(id);
        claimed = QDir().mkdir(dir);
    }
    if (!claimed)
        return Result<CanvasInfo>(makeError(QStringLiteral("permission_denied"), QStringLiteral("Fugue could not make a folder for the canvas in %1.").arg(m_root)));
    const auto fail = [&dir](const Errors &errors) {
        QDir(dir).removeRecursively(); // a canvas that was never complete: only this call knew it
        return Result<CanvasInfo>(errors);
    };
    if (const Errors folder = makeFolder(dir + QStringLiteral("/commits")); hasErrors(folder))
        return fail(folder);
    // Each distinct tile (hash and place) is verified once; a hash placed where its pixels do not fit is refused, as is
    // one that is stored already but is not the pixels it is named for.
    QSet<QString> verified;
    QSet<const Tree *> stored;
    for (const ImportedRevision &item : chain) {
        const Tree &tree = *item.tree;
        if (!stored.contains(item.tree.get())) {
            stored.insert(item.tree.get());
            const auto storeTiles = [&](const TileMap &tiles, int channels, int width = -1, int height = -1) {
                for (const auto &[key, hash] : tiles) {
                    const mask::IRect rect = tileRect(key, width < 0 ? tree.width : width, height < 0 ? tree.height : height);
                    const QString place = QStringLiteral("%1|%2|%3|%4").arg(hash).arg(rect.width).arg(rect.height).arg(channels);
                    if (verified.contains(place))
                        continue;
                    // A tile that is stored and whole is touched (used now, so a sweep that is judging it leaves it). One that cannot be opened is
                    // not stored: it is fetched and written, as it is when a sweep has set it aside at this very moment. Only a file that is there
                    // and wrong is refused.
                    if (const std::optional<Result<MaskPaint>> have = readStoredBlob(hash, rect.width, rect.height, channels)) {
                        if (!*have)
                            return have->errors();
                        if (touchObject(blobPath(hash))) {
                            verified.insert(place);
                            continue;
                        }
                    }
                    const Result<MaskPaint> tile = fetch(hash, rect.width, rect.height, channels);
                    if (!tile)
                        return tile.errors();
                    if (tile->width() != rect.width || tile->height() != rect.height || tile->channels() != channels ||
                        tileHash(rect.width, rect.height, channels, tileBytes(*tile, mask::IRect{0, 0, rect.width, rect.height})) != hash)
                        return Errors{makeError(QStringLiteral("canvas_corrupt"), QStringLiteral("The tile %1 does not hold the pixels it is named for.").arg(hash))};
                    if (const Errors put = storeBlob(hash, *tile); hasErrors(put))
                        return put;
                    verified.insert(place);
                }
                return Errors{};
            };
            // Through a group's children too (#252).
            const std::function<Errors(const LayerRecord &)> storeLayer = [&](const LayerRecord &layer) -> Errors {
                for (const Errors &problems : {storeTiles(layer.tiles, layer.channels()), storeTiles(layer.maskTiles, 1)})
                    if (hasErrors(problems))
                        return problems;
                if (layer.source) { // the original of a placed or transformed layer (#236): its tiles are the source's size
                    for (const Errors &problems : {storeTiles(layer.source->tiles, 4, layer.source->width, layer.source->height),
                                                   storeTiles(layer.source->maskTiles, 1, layer.source->width, layer.source->height)})
                        if (hasErrors(problems))
                            return problems;
                }
                for (const LayerRecord &child : layer.children)
                    if (const Errors problems = storeLayer(child); hasErrors(problems))
                        return problems;
                return Errors{};
            };
            for (const LayerRecord &layer : tree.layers)
                if (const Errors problems = storeLayer(layer); hasErrors(problems))
                    return fail(problems);
            const Result<QString> put = storeTreeRecord(tree);
            if (!put)
                return fail(put.errors());
        }
        const Errors written = writeOnce(dir + QStringLiteral("/commits/") + hexOf(item.revision.id) + QStringLiteral(".json"), jsonBytes(commitRecord(item.revision)),
                                         QStringLiteral("a canvas revision"));
        if (hasErrors(written))
            return fail(written);
    }
    const Errors head = replaceFile(dir + QStringLiteral("/head"), chain.back().revision.id.toLatin1() + '\n', QStringLiteral("the canvas head"));
    if (hasErrors(head))
        return fail(head);
    const QJsonObject record{{"format", storeFormat}, {"id", id}, {"name", title}, {"created", isoTime(utcNow(m_clock))}};
    const Errors written = replaceFile(dir + QStringLiteral("/canvas.json"), jsonBytes(record), QStringLiteral("canvas.json"));
    if (hasErrors(written))
        return fail(written);
    return info(id);
}

Result<QString> CanvasStore::resolve(const QString &canvasId, const QString &ref) const {
    const Result<CanvasInfo> canvas = info(canvasId);
    if (!canvas)
        return Result<QString>(canvas.errors());
    if (ref.isEmpty() || ref == QLatin1String("head")) {
        if (canvas->head.isEmpty())
            return notFound(QStringLiteral("head: canvas %1 has no revision yet").arg(canvasId));
        return canvas->head;
    }
    if (isSha256(ref))
        return revision(canvasId, ref) ? Result<QString>(ref) : Result<QString>(notFound(QStringLiteral("revision %1 in canvas %2").arg(ref, canvasId)));
    const QString prefix = ref.startsWith(QLatin1String("sha256:")) ? hexOf(ref) : ref;
    static const QRegularExpression hex(QStringLiteral("^[0-9a-f]{8,63}$"));
    if (!hex.match(prefix).hasMatch())
        return notFound(QStringLiteral("revision %1: write \"head\", a full hash, or at least 8 hex digits of one").arg(ref));
    QStringList found;
    QDirIterator it(canvasDir(canvasId) + QStringLiteral("/commits"), {prefix + QLatin1Char('*') + QStringLiteral(".json")}, QDir::Files);
    while (it.hasNext())
        found << QFileInfo(it.next()).completeBaseName();
    if (found.size() == 1)
        return QStringLiteral("sha256:") + found.first();
    return found.isEmpty() ? Result<QString>(notFound(QStringLiteral("revision starting %1 in canvas %2").arg(ref, canvasId)))
                           : Result<QString>(makeError(QStringLiteral("canvas_ambiguous"), QStringLiteral("%1 starts more than one revision of canvas %2.").arg(ref, canvasId),
                                                       QStringLiteral("Write more of the hash.")));
}

Result<std::vector<Revision>> CanvasStore::log(const QString &canvasId, const QString &from, int limit) const {
    const Result<QString> start = resolve(canvasId, from);
    if (!start)
        return Result<std::vector<Revision>>(start.errors());
    std::vector<Revision> entries;
    QString at = start.value();
    while (!at.isEmpty() && int(entries.size()) < limit) {
        const Result<Revision> found = revision(canvasId, at);
        if (!found)
            return Result<std::vector<Revision>>(found.errors());
        entries.push_back(found.value());
        at = found->parent;
    }
    return entries;
}

QString CanvasStore::resolvedPath(const QString &canvasId, const QString &revisionId) const {
    return canvasDir(canvasId) + QStringLiteral("/resolved/") + hexOf(revisionId);
}

QString CanvasStore::resolution(const QString &canvasId, const QString &revisionId) const {
    QByteArray bytes;
    if (!readFile(resolvedPath(canvasId, revisionId), &bytes))
        return {};
    return QString::fromLatin1(bytes).split(QLatin1Char(' ')).value(0).trimmed();
}

// Every revision hash in the head's history (the head itself too), and the head.
Result<QStringList> CanvasStore::historyOfHead(const QString &canvasId, QString *head) const {
    const Result<CanvasInfo> canvas = info(canvasId);
    if (!canvas)
        return Result<QStringList>(canvas.errors());
    *head = canvas->head;
    QStringList seen;
    QString at = canvas->head;
    while (!at.isEmpty()) {
        const Result<Revision> found = revision(canvasId, at);
        if (!found)
            return Result<QStringList>(found.errors());
        seen << at;
        at = found->parent;
    }
    return seen;
}

Result<std::vector<Candidate>> CanvasStore::candidates(const QString &canvasId, bool withDropped) const {
    QString head;
    const Result<QStringList> history = historyOfHead(canvasId, &head);
    if (!history)
        return Result<std::vector<Candidate>>(history.errors());
    std::vector<Candidate> found;
    QDirIterator it(canvasDir(canvasId) + QStringLiteral("/commits"), {QStringLiteral("*.json")}, QDir::Files);
    while (it.hasNext()) {
        const QString id = QStringLiteral("sha256:") + QFileInfo(it.next()).completeBaseName();
        if (history->contains(id))
            continue;
        const QString state = resolution(canvasId, id);
        if (state == QLatin1String("accepted") || state == QLatin1String("undone") || state == QLatin1String("lost") || (state == QLatin1String("dropped") && !withDropped))
            continue;
        const Result<Revision> record = revision(canvasId, id);
        if (!record)
            return Result<std::vector<Candidate>>(record.errors());
        found.push_back({record.value(), record->parent == head, state == QLatin1String("dropped")});
    }
    std::sort(found.begin(), found.end(), [](const Candidate &a, const Candidate &b) {
        return a.revision.time != b.revision.time ? a.revision.time > b.revision.time : a.revision.id < b.revision.id;
    });
    return found;
}

namespace {

Error notCandidate(const QString &revisionId, const QString &why) {
    return makeError(QStringLiteral("canvas_not_candidate"), QStringLiteral("Revision %1 is %2, so it is not a candidate.").arg(revisionId.left(19), why),
                     QStringLiteral("`fugue canvas candidates <canvas>` lists the revisions that can be accepted or dropped."));
}

bool sameLayer(const LayerRecord &a, const LayerRecord &b) { return a == b; }

} // namespace

Result<Accepted> CanvasStore::accept(const QString &canvasId, const QString &revisionId) {
    const Result<Revision> candidate = revision(canvasId, revisionId);
    if (!candidate)
        return Result<Accepted>(candidate.errors());
    QString head;
    const Result<QStringList> history = historyOfHead(canvasId, &head);
    if (!history)
        return Result<Accepted>(history.errors());
    if (history->contains(revisionId))
        return Result<Accepted>(notCandidate(revisionId, QStringLiteral("already in the canvas's history")));
    if (resolution(canvasId, revisionId) == QLatin1String("accepted"))
        return Result<Accepted>(notCandidate(revisionId, QStringLiteral("already accepted")));

    Accepted done;
    if (candidate->parent == head) {
        const Result<HeadMove> moved = moveHead(canvasId, head, revisionId);
        if (!moved)
            return Result<Accepted>(moved.errors());
        done.moved = moved->moved;
        done.current = moved->head;
        done.head = candidate.value();
    } else {
        // Made from an older revision: place the layers it added on the head, when that is all it did.
        const Result<Revision> parent = candidate->parent.isEmpty() ? Result<Revision>(notFound(QStringLiteral("parent of revision %1").arg(revisionId.left(19))))
                                                                    : revision(canvasId, candidate->parent);
        const Result<Revision> current = head.isEmpty() ? Result<Revision>(notFound(QStringLiteral("head of canvas %1").arg(canvasId))) : revision(canvasId, head);
        if (!parent || !current)
            return Result<Accepted>(!parent ? parent.errors() : current.errors());
        const Result<Tree> before = tree(parent->tree), after = tree(candidate->tree), now = tree(current->tree);
        for (const Errors &errors : {before.errors(), after.errors(), now.errors()})
            if (hasErrors(errors))
                return Result<Accepted>(errors);
        const auto conflict = [&](const QString &why) {
            return Result<Accepted>(makeError(QStringLiteral("canvas_conflict"),
                                              QStringLiteral("Revision %1 was made from an older revision than the head and %2, so it cannot be placed on the head.").arg(revisionId.left(19), why),
                                              QStringLiteral("Drop it and run the fill again from the canvas as it is now.")));
        };
        if (before->width != now->width || before->height != now->height || after->width != now->width || after->height != now->height)
            return conflict(QStringLiteral("the canvas has another size now"));
        if (after->layers.size() <= before->layers.size())
            return conflict(QStringLiteral("it added no layer"));
        for (size_t i = 0; i < before->layers.size(); ++i)
            if (!sameLayer(before->layers[i], after->layers[i]))
                return conflict(QStringLiteral("it changed the layer %1").arg(before->layers[i].name));
        // At the tree level (groups kept, nothing re-encoded): the layers it added go on top of the head's, tiles and all.
        const std::vector<LayerRecord> added(after->layers.begin() + before->layers.size(), after->layers.end());
        const Result<Commit> made = commitTree(canvasId, head, [&](const Tree &headTree) {
            Tree placed = headTree;
            placed.layers.insert(placed.layers.end(), added.begin(), added.end());
            return Result<Tree>(placed);
        }, QStringLiteral("accept:") + revisionId.left(19), true);
        if (!made)
            return Result<Accepted>(made.errors());
        done.rebased = true;
        done.moved = made->move.moved;
        done.current = made->move.head;
        done.head = made->revision;
    }
    if (done.moved) {
        const Errors marked = replaceFile(resolvedPath(canvasId, revisionId), QStringLiteral("accepted %1\n").arg(done.head.id).toLatin1(), QStringLiteral("a canvas resolution"));
        // The head has moved: the layer landed, and the revision is in the head's history, which hides it from the candidates anyway.
        // Failing here would make a caller run again and duplicate the layer, so the failure is only noted.
        if (hasErrors(marked))
            done.note = QStringLiteral("The layer was placed, but its acceptance could not be recorded: %1").arg(marked.first().message);
    }
    return done;
}

Result<Revision> CanvasStore::drop(const QString &canvasId, const QString &revisionId) {
    const Result<Revision> candidate = revision(canvasId, revisionId);
    if (!candidate)
        return Result<Revision>(candidate.errors());
    QString head;
    const Result<QStringList> history = historyOfHead(canvasId, &head);
    if (!history)
        return Result<Revision>(history.errors());
    if (history->contains(revisionId))
        return Result<Revision>(notCandidate(revisionId, QStringLiteral("in the canvas's history")));
    const QString state = resolution(canvasId, revisionId);
    if (state == QLatin1String("accepted"))
        return Result<Revision>(notCandidate(revisionId, QStringLiteral("already accepted")));
    if (state != QLatin1String("dropped")) {
        const Errors marked = replaceFile(resolvedPath(canvasId, revisionId), QByteArrayLiteral("dropped\n"), QStringLiteral("a canvas resolution"));
        if (hasErrors(marked))
            return Result<Revision>(marked);
    }
    return candidate.value();
}

namespace {

Error noStep(const QString &what) {
    return makeError(QStringLiteral("canvas_no_step"), what,
                     QStringLiteral("`fugue canvas log <canvas>` shows the revisions; `fugue canvas accept` or a revision hash names another."));
}

void collectTiles(const LayerRecord &layer, std::set<QString> *all) {
    for (const auto &entry : layer.tiles)
        all->insert(entry.second);
    for (const auto &entry : layer.maskTiles)
        all->insert(entry.second);
    if (layer.source) {
        for (const auto &entry : layer.source->tiles)
            all->insert(entry.second);
        for (const auto &entry : layer.source->maskTiles)
            all->insert(entry.second);
    }
    for (const LayerRecord &child : layer.children)
        collectTiles(child, all);
}

} // namespace

// Every tile a tree refers to, layer and mask, for checking that an edit added none and for a sweep to keep.
std::set<QString> tileHashesOf(const Tree &tree) {
    std::set<QString> all;
    for (const LayerRecord &layer : tree.layers)
        collectTiles(layer, &all);
    return all;
}

Result<Commit> CanvasStore::editLayers(const QString &canvasId, const QString &base, const LayerEdit &edit, const QString &producer) {
    if (layerOpNeedsPixels(edit.op)) {
        // Merge down and Flatten composite pixels: they read the tiles of the layers and store the one they make.
        const TileReader read = [this](const QString &hash, int width, int height, int channels) { return readBlob(hash, width, height, channels); };
        const TileSink sink = [this](const TileKey &, const QString &hash, const MaskPaint &tile) { return storeBlob(hash, tile); };
        return commitTree(canvasId, base, [&](const Tree &tree) { return applyPixelEdit(tree, edit, read, sink); }, producer, true);
    }
    return commitEdit(canvasId, base, edit, producer, false);
}

Result<Commit> CanvasStore::commitEdit(const QString &canvasId, const QString &base, const LayerEdit &edit, const QString &producer, bool newTiles) {
    return commitTree(canvasId, base, [&edit](const Tree &tree) { return applyLayerEdit(tree, edit); }, producer, newTiles);
}

Result<Commit> CanvasStore::commitTree(const QString &canvasId, const QString &base, const std::function<Result<Tree>(const Tree &)> &change, const QString &producer, bool newTiles, bool keepSame) {
    const Result<CanvasInfo> canvas = info(canvasId);
    if (!canvas)
        return Result<Commit>(canvas.errors());
    const Result<Revision> from = revision(canvasId, base);
    if (!from)
        return Result<Commit>(from.errors());
    if (canvas->head != base)
        return Commit{from.value(), HeadMove{false, canvas->head}};
    const Result<Tree> before = tree(from->tree);
    if (!before)
        return Result<Commit>(before.errors());
    const Result<Tree> after = change(before.value());
    if (!after)
        return Result<Commit>(after.errors());
    if (!keepSame && treeToJson(after.value()) == treeToJson(before.value()))
        return Commit{from.value(), HeadMove{false, base}};
    const std::set<QString> had = tileHashesOf(before.value()), has = tileHashesOf(after.value());
    if (!newTiles && !std::includes(had.begin(), had.end(), has.begin(), has.end()))
        return corrupt(QStringLiteral("a layer edit made tiles of its own")); // cannot be: an edit moves records, never pixels
    const Result<QString> treeHash = storeTreeRecord(after.value());
    if (!treeHash)
        return Result<Commit>(treeHash.errors());
    const Result<Revision> added = addCommit(canvasId, treeHash.value(), base, producer);
    if (!added)
        return Result<Commit>(added.errors());
    const Result<HeadMove> moved = moveHead(canvasId, base, added->id);
    if (!moved)
        return Result<Commit>(moved.errors());
    if (!moved->moved) // lost a race with a run: not a candidate to review and not a redo target, an edit that did not happen
        (void)replaceFile(resolvedPath(canvasId, added->id), QByteArrayLiteral("lost\n"), QStringLiteral("a canvas resolution"));
    return Commit{added.value(), moved.value()};
}

Result<Commit> CanvasStore::transformLayer(const QString &canvasId, const QString &base, int position, const LayerTransform &transform, const QString &producer,
                                           const SeenPlacement *seen) {
    const TileReader read = [this](const QString &hash, int width, int height, int channels) { return readBlob(hash, width, height, channels); };
    const TileSink sink = [this](const TileKey &, const QString &hash, const MaskPaint &tile) { return storeBlob(hash, tile); };
    return commitTree(canvasId, base, [&](const Tree &tree) { return transformedTree(tree, position, transform, read, sink, seen); }, producer, true);
}

Result<Commit> CanvasStore::pasteLayer(const QString &canvasId, const QString &base, const MaskPaint &picture, double cx, double cy, int above, const QString &name,
                                       const QString &producer) {
    if (picture.channels() != 4)
        return Result<Commit>(makeError(QStringLiteral("input_invalid"), QStringLiteral("Only a color picture is pasted as a layer.")));
    if (const QString why = placeableProblem(picture.width(), picture.height()); !why.isEmpty())
        return Result<Commit>(makeError(QStringLiteral("input_invalid"), why));
    const TileSink sink = [this](const TileKey &, const QString &hash, const MaskPaint &tile) { return storeBlob(hash, tile); };
    Result<TileMap> original = cutLayer(picture, sink);
    if (!original)
        return Result<Commit>(original.errors());
    return commitTree(canvasId, base, [&](const Tree &tree) -> Result<Tree> {
        if (above < -1 || above >= int(tree.layers.size()))
            return makeError(QStringLiteral("input_invalid"), QStringLiteral("There is no layer %1: the revision has %2.").arg(above).arg(tree.layers.size()));
        LayerSource source;
        source.width = picture.width();
        source.height = picture.height();
        source.tiles = original.value();
        source.transform = centeredPlacement(picture.width(), picture.height(), cx, cy);
        Result<MaskPaint> shown = renderPlaced(picture, source.transform, tree.width, tree.height);
        if (!shown)
            return Result<Tree>(shown.errors());
        Result<TileMap> tiles = cutLayer(shown.value(), sink);
        if (!tiles)
            return Result<Tree>(tiles.errors());
        source.rendered = renderedKey(tiles.value(), false, {});
        LayerRecord layer;
        layer.tiles = std::move(tiles.value());
        layer.source = std::move(source);
        layer.producer = producer;
        layer.created = isoTime(utcNow(m_clock));
        if (name.trimmed().isEmpty()) {
            std::set<QString> taken;
            for (const LayerRecord &other : tree.layers)
                taken.insert(other.name);
            int n = 1;
            while (taken.count(QStringLiteral("Pasted %1").arg(n)))
                ++n;
            layer.name = QStringLiteral("Pasted %1").arg(n);
        } else {
            layer.name = name.trimmed().left(120);
        }
        Tree out = tree;
        out.layers.insert(out.layers.begin() + (above < 0 ? int(out.layers.size()) : above + 1), std::move(layer));
        return out;
    }, producer, true);
}

Result<TileMap> CanvasStore::storeLayerTiles(const MaskPaint &layer) {
    return cutLayer(layer, [this](const TileKey &, const QString &hash, const MaskPaint &tile) { return storeBlob(hash, tile); });
}

Result<Revision> CanvasStore::addLayerRevision(const QString &canvasId, const QString &parent, const LayerRecord &layer, const QString &producer) {
    const Result<Revision> from = revision(canvasId, parent);
    if (!from)
        return Result<Revision>(from.errors());
    Result<Tree> stored = tree(from->tree);
    if (!stored)
        return Result<Revision>(stored.errors());
    Tree grown = std::move(stored.value());
    grown.layers.push_back(layer);
    const Result<QString> treeHash = storeTreeRecord(grown);
    if (!treeHash)
        return Result<Revision>(treeHash.errors());
    return addCommit(canvasId, treeHash.value(), parent, producer);
}

Result<Commit> CanvasStore::setLayerMask(const QString &canvasId, const QString &base, int position, const MaskPaint &mask, const QString &producer) {
    const Result<Revision> from = revision(canvasId, base);
    if (!from)
        return Result<Commit>(from.errors());
    const Result<Tree> before = tree(from->tree);
    if (!before)
        return Result<Commit>(before.errors());
    if (mask.channels() != 1 || mask.width() != before->width || mask.height() != before->height)
        return Result<Commit>(makeError(QStringLiteral("input_invalid"),
                                        QStringLiteral("The mask is %1 x %2 and the canvas %3 x %4.").arg(mask.width()).arg(mask.height()).arg(before->width).arg(before->height)));
    Result<TileMap> tiles = cutLayer(mask, [this](const TileKey &, const QString &hash, const MaskPaint &tile) { return storeBlob(hash, tile); });
    if (!tiles)
        return Result<Commit>(tiles.errors());
    LayerEdit edit;
    edit.op = LayerOp::SetMask;
    edit.layers = {position};
    edit.maskTiles = std::move(tiles.value());
    return commitEdit(canvasId, base, edit, producer, true);
}

Result<Commit> CanvasStore::setLayerPixels(const QString &canvasId, const QString &base, int position, const MaskPaint &picture, const QString &producer) {
    if (picture.channels() != 4)
        return Result<Commit>(makeError(QStringLiteral("input_invalid"), QStringLiteral("A layer's pixels are four channels.")));
    const TileSink sink = [this](const TileKey &, const QString &hash, const MaskPaint &tile) { return storeBlob(hash, tile); };
    Result<TileMap> tiles = cutLayer(picture, sink);
    if (!tiles)
        return Result<Commit>(tiles.errors());
    return commitTree(canvasId, base, [&](const Tree &tree) -> Result<Tree> {
        if (picture.width() != tree.width || picture.height() != tree.height)
            return makeError(QStringLiteral("input_invalid"), QStringLiteral("The picture is %1 x %2 and the canvas %3 x %4.").arg(picture.width()).arg(picture.height()).arg(tree.width).arg(tree.height));
        if (position < 0 || position >= int(tree.layers.size()))
            return makeError(QStringLiteral("input_invalid"), QStringLiteral("There is no layer %1: the revision has %2.").arg(position).arg(tree.layers.size()));
        Tree out = tree;
        LayerRecord &layer = out.layers[size_t(position)];
        if (layer.locked)
            return lockedError(layer, QStringLiteral("its pixels cannot be painted or replaced"));
        if (layer.group || layer.kind != mask::LayerKind::Paint)
            return makeError(QStringLiteral("input_invalid"), QStringLiteral("%1 is not a paint layer: it has no pixels to write.").arg(layer.name));
        if (layer.tiles == tiles.value())
            return tree; // the same pixels: nothing changes, the source stays
        layer.tiles = tiles.value();
        layer.source.reset();
        return out;
    }, producer, true);
}

QString CanvasStore::selectionPath(const QString &hash) const { return m_root + QStringLiteral("/selections/") + hexOf(hash) + QStringLiteral(".json"); }

Result<QString> CanvasStore::storeSelection(const MaskPaint &selection) {
    if (selection.channels() != 1)
        return Result<QString>(makeError(QStringLiteral("input_invalid"), QStringLiteral("A selection is one channel.")));
    // A file that is there is read, and written again when it is not the content it is named for (cut short, damaged): what is stored
    // again is whole again. Selections are small (one channel, empty tiles left out), so this costs little.
    const Result<TileMap> tiles = cutLayer(selection, [this](const TileKey &, const QString &hash, const MaskPaint &tile) -> Errors {
        if (readBlob(hash, tile.width(), tile.height(), tile.channels()) && touchObject(blobPath(hash)))
            return {};
        const Result<QByteArray> png = tileToPng(tile);
        return png ? replaceFile(blobPath(hash), png.value(), QStringLiteral("a canvas tile")) : png.errors();
    });
    if (!tiles)
        return Result<QString>(tiles.errors());
    QJsonObject map;
    for (const auto &[key, hash] : tiles.value())
        map.insert(key.text(), hash);
    const QJsonObject json{{"format", storeFormat}, {"width", selection.width()}, {"height", selection.height()}, {"tiles", map}};
    const QString hash = canonicalHash(json);
    if (hash.isEmpty())
        return corrupt(QStringLiteral("a selection has no canonical form"));
    QByteArray held;
    if (readFile(selectionPath(hash), &held) && held == jsonBytes(json))
        return hash;
    const Errors written = replaceFile(selectionPath(hash), jsonBytes(json), QStringLiteral("a canvas selection"));
    if (hasErrors(written))
        return Result<QString>(written);
    return hash;
}

Result<CanvasStore::SelectionRecord> CanvasStore::selectionRecord(const QString &hash) const {
    QByteArray bytes;
    if (!isSha256(hash) || !readFile(selectionPath(hash), &bytes))
        return makeError(QStringLiteral("canvas_not_found"), QStringLiteral("There is no stored selection %1.").arg(hash.left(19)),
                         QStringLiteral("A selection belongs to the project (or the Default) it was made in: paint it again with Quick Mask in the Canvas view and press Use selection, or leave Selection empty."));
    const QJsonObject json = QJsonDocument::fromJson(bytes).object();
    if (canonicalHash(json) != hash || json.value("format").toInt() != storeFormat)
        return corrupt(QStringLiteral("the selection %1 is not the content it is named for").arg(hash));
    SelectionRecord record;
    record.width = json.value("width").toInt();
    record.height = json.value("height").toInt();
    if (record.width < 1 || record.height < 1 || qint64(record.width) * record.height > mask::paintFileMaxPixels)
        return corrupt(QStringLiteral("the selection %1 has a size that cannot be").arg(hash));
    const QJsonObject map = json.value("tiles").toObject();
    for (auto it = map.begin(); it != map.end(); ++it) {
        TileKey key;
        if (!TileKey::parse(it.key(), &key) || key.x >= tilesAcross(record.width) || key.y >= tilesDown(record.height) || !isSha256(it.value().toString()))
            return corrupt(QStringLiteral("a tile of the selection %1 is not well formed").arg(hash));
        record.tiles.emplace(key, it.value().toString());
    }
    return record;
}

Result<MaskPaint> CanvasStore::selection(const QString &hash) const {
    const Result<SelectionRecord> record = selectionRecord(hash);
    if (!record)
        return Result<MaskPaint>(record.errors());
    const int width = record->width, height = record->height;
    return assembleLayer(width, height, 1, record->tiles, [&](const TileKey &key, const QString &tileHash) {
        const mask::IRect rect = tileRect(key, width, height);
        return readBlob(tileHash, rect.width, rect.height, 1);
    });
}

Result<HeadMove> CanvasStore::undo(const QString &canvasId, const QString &expected) {
    const Result<CanvasInfo> canvas = info(canvasId);
    if (!canvas)
        return Result<HeadMove>(canvas.errors());
    if (canvas->head != expected)
        return HeadMove{false, canvas->head};
    const Result<Revision> at = revision(canvasId, expected);
    if (!at)
        return Result<HeadMove>(at.errors());
    if (at->parent.isEmpty())
        return Result<HeadMove>(noStep(QStringLiteral("Revision %1 is the canvas's first: there is nothing to undo.").arg(expected.left(19))));
    const Result<HeadMove> moved = moveHead(canvasId, expected, at->parent);
    if (!moved || !moved->moved)
        return moved;
    const Errors marked = replaceFile(resolvedPath(canvasId, expected), QByteArrayLiteral("undone\n"), QStringLiteral("a canvas resolution"));
    if (hasErrors(marked))
        return Result<HeadMove>(marked);
    return moved;
}

Result<QString> CanvasStore::redoTarget(const QString &canvasId) const {
    const Result<CanvasInfo> canvas = info(canvasId);
    if (!canvas)
        return Result<QString>(canvas.errors());
    Revision best;
    QDirIterator it(canvasDir(canvasId) + QStringLiteral("/resolved"), QDir::Files);
    while (it.hasNext()) {
        const QString id = QStringLiteral("sha256:") + QFileInfo(it.next()).fileName();
        if (resolution(canvasId, id) != QLatin1String("undone"))
            continue;
        const Result<Revision> found = revision(canvasId, id);
        if (!found || found->parent != canvas->head || found->parent.isEmpty())
            continue;
        if (best.id.isEmpty() || found->time > best.time || (found->time == best.time && found->id > best.id))
            best = found.value();
    }
    return best.id;
}

Result<HeadMove> CanvasStore::redo(const QString &canvasId, const QString &expected) {
    const Result<QString> target = redoTarget(canvasId);
    if (!target)
        return Result<HeadMove>(target.errors());
    const Result<CanvasInfo> canvas = info(canvasId);
    if (!canvas)
        return Result<HeadMove>(canvas.errors());
    if (canvas->head != expected)
        return HeadMove{false, canvas->head};
    if (target->isEmpty())
        return Result<HeadMove>(noStep(QStringLiteral("Nothing was undone from revision %1: there is nothing to redo.").arg(expected.left(19))));
    return moveHead(canvasId, expected, target.value());
}

Result<PaintDocument> CanvasStore::load(const QString &canvasId, const QString &revisionId) const {
    const Result<Revision> found = revision(canvasId, revisionId);
    if (!found)
        return Result<PaintDocument>(found.errors());
    const Result<Tree> stored = tree(found->tree);
    if (!stored)
        return Result<PaintDocument>(stored.errors());
    return documentOf(stored.value(), [this](const QString &hash, int width, int height, int channels) { return readBlob(hash, width, height, channels); });
}

Result<PaintDocument> documentOf(const Tree &stored, const std::function<Result<MaskPaint>(const QString &, int, int, int)> &read) {
    PaintDocument document(stored.width, stored.height);
    const int width = stored.width, height = stored.height;
    const auto assemble = [&](int channels, const TileMap &tiles) {
        return assembleLayer(width, height, channels, tiles, [&](const TileKey &key, const QString &hash) {
            const mask::IRect rect = tileRect(key, width, height);
            return read(hash, rect.width, rect.height, channels);
        });
    };
    for (const LayerRecord &layer : stored.layers) {
        mask::LayerInfo info;
        info.name = layer.name;
        info.kind = layer.kind;
        info.visible = layer.visible;
        info.opacity = layer.opacity;
        info.compositeOp = layer.compositeOp;
        info.maskEnabled = layer.maskEnabled;
        info.locked = layer.locked;
        info.producer = layer.producer;
        info.created = layer.created;
        std::optional<MaskPaint> mask;
        if (layer.hasMask) {
            Result<MaskPaint> read = assemble(1, layer.maskTiles);
            if (!read)
                return Result<PaintDocument>(read.errors());
            mask = std::move(read.value());
        }
        if (layer.kind == LayerKind::Picture) {
            document.loadLayer(info, MaskPaint(1, 1, 4), mask ? &*mask : nullptr);
            continue;
        }
        if (layer.group) {
            // A document has no groups: a group is the one paint layer its children composite to (a consumer of the
            // revision, a node or an export, sees the group as drawn); the group's own opacity, blend and mask apply as to any layer.
            Tree inner;
            inner.width = width;
            inner.height = height;
            inner.layers = layer.children;
            const Result<PaintDocument> children = documentOf(inner, read);
            if (!children)
                return Result<PaintDocument>(children.errors());
            document.loadLayer(info, children->flatten(), mask ? &*mask : nullptr);
            continue;
        }
        const Result<MaskPaint> pixels = assemble(layer.channels(), layer.tiles);
        if (!pixels)
            return Result<PaintDocument>(pixels.errors());
        document.loadLayer(info, pixels.value(), mask ? &*mask : nullptr);
    }
    document.forgetHistory();
    return document;
}

} // namespace fugue::canvas
