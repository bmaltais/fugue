#pragma once

// The model catalog (spec 8.9, #134): models a person can download, curated and shipped with
// Fugue, for any resource type. A catalog file lists, for each model, what is needed to fetch it
// with the download machinery (engine/model_download.h) and to decide whether to: the file's name,
// an https URL (http only to this machine, as downloads take it), its size and sha256 (a file is kept only when both match, so a wrong source can
// do no harm), and what a person should read first: the license, whether it allows commercial use,
// who made it, where it is hosted.
//
// Catalog files are JSON, {"catalog": 1, "models": [{...}]}; see src/catalog/upscale-models.json.
// Fugue's own are compiled in (`:/fugue/catalog/*.json`); the person's, in dataDir()/catalog/*.json,
// are read after them (and after those of installed packs: <pack folder>/catalog/*.json under the
// pack search paths, engine/pack_loader.h), and an entry there with the id of an earlier one replaces it (a pack's never one of Fugue's own, nor another pack's unless the model is of a
// resource type of its own and not of the other's), so a catalog
// is updated by dropping a newer file in (no code or release needed). An entry that is not valid
// (no https URL, a sha256 that is not 64 hex digits, a name that is not a relative file name, no
// size, a repeated id) is left out and said in problems(): a model whose hash was not checked has
// no place in a catalog.
//
// The curated catalog (fugue-workflows #65, spec 8.9) is a layer of its own, read last and below the others: `models/<family-id>.json`
// of the template feed's current folder, else of the bundled templates (TemplateLibrary::modelsFolder()). One file is one model family
// with its tested versions, {"family": "FLUX.2 Klein 4B", "resource": "fugue/diffusion-model", "versions": [{"label", "name", "url",
// "sha256", "size", "memory_mb"?, "companion"?, "tested": {"date", "nodes"}}]}, and each version becomes an entry with the id `feed:<family-id>:<label>`.
// It is parsed at the boundary (parseFeed) and a version is left out, with a sentence in problems(), when it is malformed, when its
// URL is not a Hugging Face commit URL, when it has no test, or when its file name is not of the family; a file whose family is not the
// one its own name says is left out whole. It never replaces an entry of another layer, nor repeats a file (sha256) one of them has.
// The same reading is the one CI makes of a pull request's models/ (`fugue model check-catalog`, so there is one judge): a file over
// kFeedFileLimit bytes or with more than kFeedVersionLimit versions is refused whole, every number is a whole number in range, and
// every word the feed gives goes through cleanText before a person reads it.
//
// Nothing here fetches anything. Fetching is a person's decision (spec 6.7: nothing silent), made
// where the model is picked, with the license shown (canvas/widget_edit.h).

#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

namespace fugue {

class FileHashes;
class ModelLibrary;
struct PortType;

// What a curated file may be: its size and its number of versions (a feed that sends more is refused whole, never read in part).
constexpr qint64 kFeedFileLimit = 256 * 1024;
constexpr int kFeedVersionLimit = 64;

struct CatalogModel {
    QString id;           // stable, lower case: replaced by a later file's entry of the same id
    QString resource;     // the resource type it is a file of ("fugue/upscale-model")
    QString title;        // "Real-ESRGAN x4plus"
    QString description;  // one short line: what it is good for
    QString file;         // the name it is saved under (a relative path under the type's folder)
    QString url;          // https
    qint64 size = 0;      // in bytes
    QString sha256;       // bare lower-case hex
    int scale = 0;        // for an upscaler: 2, 4, ...; 0 when it has none
    QString architecture; // "ESRGAN (RRDBNet)"
    QString license;      // an SPDX id when there is one
    QString licenseUrl;
    bool commercial = true;   // false when the license forbids commercial use
    bool attribution = false; // true when the license asks for credit
    QString author;
    QString source;       // the page it is hosted on, for a person to read
    QStringList tags;
    // The ids of other entries whose files this one needs and a person never picks (companions, such as the weights an
    // ONNX graph names, or the other graphs of a model in several): Get ready lists them with this model and the picker
    // fetches them with this one, each into its own type's folder. `companion` in the file, one id or a list. Empty for most.
    QStringList companions;
    // Of the curated catalog: the family (model_family.h) and the label ("bf16", "Q8_0") of a tested version, and the memory it needs, in MiB, when the file
    // says (0: not said); `fitsMemory` counts a file's bytes and a fifth more, this replaces that for the version.
    QString family;
    QString label;
    qint64 memoryMb = 0;

    // The handle that names it once it is on disk (2.5): {resource, hash: "sha256:…", name}.
    QJsonObject handle() const;
    // "4x · ESRGAN (RRDBNet) · BSD-3-Clause · 64 MB": what a row shows and a filter matches.
    QString summary() const;
    // Every word a filter matches: the title, the architecture, the license, the author, the tags.
    QString keywords() const;
};

class ModelCatalog {
public:
    // Fugue's own catalogs, then the files of `userFolder` (default dataDir()/catalog); both are
    // read each time, so a file dropped in shows at once.
    // With no `userFolder` the packs of packSearchPaths() are read; with one (tests), the folders of
    // `packPaths`, none by default.
    // The curated catalog's folder is `TemplateLibrary::modelsFolder()`; with a `userFolder` (tests) it is `modelsFolder`, none by default.
    static ModelCatalog load(const QString &userFolder = {}, const QStringList &packPaths = {}, const QString &modelsFolder = {});
    // One catalog's text, as a file holds it (tests, and load()); what it says wrong goes to problems().
    static ModelCatalog parse(const QByteArray &json, const QString &what);
    // One curated file (above), named `<familyId>.json`; `what` is the file in the sentences.
    static ModelCatalog parseFeed(const QByteArray &json, const QString &familyId, const QString &what);
    // Every curated file of a `models/` folder (publishers.json is no model), one file left out never hurting the others, and a version
    // another file of the folder already lists (its id or its sha256) left out with a sentence. No other layer is read: this is what
    // `fugue model check-catalog` judges, and what load() adds as its last layer.
    static ModelCatalog readFeedFolder(const QString &folder);

    // The entries, in the order the files list them, for one resource type.
    QList<CatalogModel> forType(const QString &resource) const;
    // A pointer into this catalog: not on a temporary one (`ModelCatalog::load().find(id)` left a dangling pointer
    // that a later read freed twice, a test then stuck in Qt's crash handler, 2026-11-27).
    const CatalogModel *find(const QString &id) const &;
    const CatalogModel *find(const QString &id) const && = delete;
    const QList<CatalogModel> &all() const { return m_models; }
    // What was left out, one sentence each, naming the file and the model.
    const QStringList &problems() const { return m_problems; }

    // Adds `other`'s entries: one with the id of an entry here replaces it, in its place.
    void merge(const ModelCatalog &other);

    // The entries of `resource` not on disk yet: no file in the type's folders is named as the
    // entry is or has its sha256 remembered (engine/file_hashes). Reads no model file.
    QList<CatalogModel> missing(const QString &resource, const ModelLibrary &library, const PortType &type,
                                FileHashes &hashes) const;

private:
    QList<CatalogModel> m_models;
    QStringList m_problems;
};

// The license line a confirmation shows: "BSD-3-Clause", "CC-BY-4.0, credit the author", or
// "CC-BY-NC-SA-4.0, not for commercial use". Not translated: it is the license's own wording.
QString licenseLine(const CatalogModel &model);

} // namespace fugue
