#pragma once

// Use what you have (#605, spec 2.5, 8.9, 11.10): when a workflow names a model that is not on disk but the same weights are, in
// another file (another quantization, or the same quantization from another publisher), every place that offers a download offers
// that file too. This is the one piece they all call, so they never disagree:
//
//   findOnDisk()   decides: for one missing handle, the file of the same weights (one family, one stem, a file stable-diffusion.cpp
//                  can load), the Recommended one (engine/model_recommend.h) when there are several. Never a file of another
//                  family, never one the engine cannot load, never a file with no readable header.
//   onDiskUses()   decides for every missing model of a workflow's list (the Get ready plan's models, a template's).
//   withUses()     applies: a copy of a document with the handle of each missing model replaced by the file's. A surface that edits
//                  a document live (the node, with undo) sets the one input itself with useHandle(); nothing is ever swapped by
//                  itself and a workflow file is rewritten only when the person saves it.
//
// A file of the same name and quantization as the one wanted that is not the same bytes (the same Qwen3 Q8_0 from another
// publisher) is offered too, marked `otherSource`, with a note that it is not verified to be identical: the weights are the same
// model and the same quantization, which is what the template needs.
// When several files qualify and one has the quantization the workflow names (the same Q8_0), that one stands in before a better-ranked
// other quantization (#624); among the rest, the Recommended one.

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QString>

#include <functional>
#include <optional>

#include "engine/model_library.h"
#include "engine/model_recommend.h"

namespace fugue {

class Document;
class FileHashes;

struct OnDiskMatch {
    QString name;        // the handle's name: the file under its type folder
    QString path;        // absolute
    QString resource;    // the handle's resource type
    QString tier;        // what people read: "bf16", "Q8_0", "INT8"
    qint64 size = 0;
    bool recommended = false; // chosen among several files of the model
    bool otherSource = false; // the same name and quantization as the wanted file, from another source
};

// A missing model and the file of the same weights that is here.
struct OnDiskUse {
    QJsonObject wanted; // the handle a workflow names (resource, hash, name)
    OnDiskMatch match;
    qint64 wantedSize = -1; // the size of the model that is missing, when its record says (what Undo would bring back to download)

    // "same model, bf16"; "same model, Q8_0, from another source".
    QString sameModelText() const;
    // "the same model is on disk as <path>; set <input> to it, or pass --use-on-disk" (an input may be empty).
    QString cliHint(const QString &input) const;
};

// The quantization of a file as people read it: "bf16", "Q8_0", "INT8", "fp8"; "full-precision" for a safetensors file that says none.
QString quantLabel(const QString &fileName);

// For a model a workflow names that is not on disk: the file of the same weights that is. None when there is none.
std::optional<OnDiskMatch> findOnDisk(const QJsonObject &handle, const ModelLibrary &library, const RecommendContext &context, ModelShapes &shapes);

// findOnDisk() for each of `missing` (ModelLibrary::missing), in order, those with a match.
QList<OnDiskUse> onDiskUses(const QList<MissingModel> &missing, const ModelLibrary &library, const RecommendContext &context, ModelShapes &shapes);

// What a list of missing models comes to once the files on disk stand in: those no file stands in for (what a download fetches), and the uses.
struct StandIns {
    QList<MissingModel> missing;
    QList<OnDiskUse> uses;
};
StandIns standIns(const QList<MissingModel> &absent, const ModelLibrary &library, const RecommendContext &context, ModelShapes &shapes);

// The handle a use stores: the file's name and `hash` (FileHashes::hash of its path).
QJsonObject useHandle(const OnDiskUse &use, const QString &hash);

// The workflow's own file that `handle` stands in for: after a swap (withUses, "Opened with your file") the node holds the person's file, and
// `recorded` (the workflow's `requires.models`: hash, name, source, size) still lists the file it named. That entry is the one with a
// source whose type and stem (modelStem) are the handle's, under another hash; none when the handle is the workflow's own, or nothing there
// stands behind it. A host that lacks the person's file may fetch this one, from its source, for a run placed on it.
std::optional<QJsonObject> originalOf(const QJsonObject &handle, const QJsonArray &recorded);

// What replaces each missing model, by the wanted handle's hash.
using Uses = QMap<QString, QJsonObject>;

// The uses with their hashes read (a file's hash is remembered, so only a file never hashed is read: call it off the window's
// thread). A file that cannot be read has no entry. `progress` is told as a file is read, with the file's path first (a command
// line says that it is reading); false stops the reading, and that file has no entry.
using UseProgress = std::function<bool(const QString &path, qint64 done, qint64 total)>;
Uses resolveUses(const QList<OnDiskUse> &uses, FileHashes &hashes, const UseProgress &progress = {});

// The same without reading any file: the uses whose file's hash is remembered, and in `unread` the others.
Uses knownUses(const QList<OnDiskUse> &uses, FileHashes &hashes, QList<OnDiskUse> *unread);

// The models that count as here by a file's name alone (a file never hashed), when that file could stand in for the model: read before a run,
// it is the model or it is another source of it. Else the run finds out by itself, and fails.
QList<OnDiskUse> unreadByName(const QJsonArray &models, const ModelLibrary &library, FileHashes &hashes, ModelShapes &shapes);

// `value` with every handle whose hash is a key of `uses` replaced, wherever it is nested (a derived model's parts).
QJsonValue withUses(const QJsonValue &value, const Uses &uses);
// A copy of `document` with its nodes' and groups' resource handles replaced. `requires` is left as the workflow wrote it.
Document withUses(const Document &document, const Uses &uses);

} // namespace fugue
