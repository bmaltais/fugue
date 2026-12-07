#pragma once

// Download on run (spec 8.3, "Download on run"): a run placed on a host (Run on, #405) whose models the host lacks does not stop at the
// refusal; it lists what is missing, asks once, and has the host fetch each file itself (engine/host_fetch.h, the protocol of Get ready's
// "Get it on <host>"). This file is the part with no window and no process: where a source is found, the plan the question shows, and the
// downloads one after the other.
//
// A model's source, in this order (`findModelSource`):
//   1. the handle's own `source` (with its `hash`), or the `source` the workflow's `requires` records for its hash;
//   2. a known source with the handle's sha256, else with its name and size: Fugue's own catalog, the catalogs of packs and of the person
//      (engine/model_catalog.h), then the models the templates record (engine/templates.h). A file picked here and never hashed has only
//      a name and a size, and size is taken from the file itself when the handle has none;
//   3. a file the person swapped in (model_use.h, "Opened with your file") has none of these, but the workflow's own file it stands in for does:
//      the host gets that one (`originalOf`), from the workflow's source and with its hash, and the run it starts reads it there;
//   4. none: the model is listed as one Fugue does not know where to download, and the run stays refused, unless the file is on this computer
//      and the host takes a model Fugue sends (helper `upload_model`): the row is then "Upload from this computer" (#756, `uploadable`), which the
//      person's yes in the question, or `--upload-missing` of the CLI, carries out after the downloads, with the same progress and stop.
// A known source with no sha256 gets the hash of the local file (engine/file_hashes.h, remembered), so the host checks the download against it.

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QUrl>

#include <functional>
#include <optional>

#include "engine/error.h"
#include "engine/file_hashes.h"
#include "engine/host_availability.h"
#include "engine/host_fetch.h"
#include "engine/model_use.h"
#include "engine/run_targets.h"

namespace fugue {

class Registry;

// A model Fugue knows a source for, whatever it learned that from.
struct KnownSource {
    QString name;     // the file's name as the catalog or template records it
    QString resource; // "fugue/diffusion-model"; may be empty
    qint64 size = -1;
    QUrl url;
    QString sha256;   // "sha256:<hex>", or empty
    QString from;     // "catalog", "template Krea 2", ...: shown nowhere, kept for the decision's trace
    QString label;    // the curated catalog's name for the version ("bf16", "Q8_0"); empty: read from the file's name
    qint64 memoryMb = 0; // the curated catalog's memory need in MiB, which replaces the fifth added to the size; 0: not said
    QString license;     // the catalog's licenseLine() of the model, as a person reads it before the download; empty: the entry says none
    QString licenseUrl;
};

// Every source Fugue already knows: the model catalogs (built in, the person's, the packs'), then the templates' model lists. Reads files;
// call it on a thread that may.
QList<KnownSource> knownModelSources(const Registry *registry);

// A file of this machine a handle names (its type folder's file with that name), so its size, and its hash when remembered, are known.
struct LocalModel {
    QString path;
    qint64 size = -1;
};

// Whether, and how well, a host takes a model sent from this computer (#756).
struct UploadOffer {
    bool ok = false;       // its helper takes uploads of models, with room for the file
    double speed = -1;     // bytes a second of the last upload to it; -1 none measured
    int persists = -1;     // 1: the file stays for later runs; 0: it does not (a RunPod pod with no network volume); -1: not known
};
using UploadOfferFn = std::function<UploadOffer(const QString &host, qint64 size)>;

struct SourceLookup {
    // The known sources: set, or read by `loadKnown` the first time a handle has no source of its own (a hundred templates are not read
    // for a run whose models name theirs).
    mutable std::optional<QList<KnownSource>> known;
    std::function<QList<KnownSource>()> loadKnown;
    const QList<KnownSource> &knownSources() const;
    // The file here that `handle` names; null: none is looked for.
    std::function<std::optional<LocalModel>(const QJsonObject &handle)> local;
    // Document::recordedModels() of the workflow: `source` and `size` by hash, with the workflow's own files that a swapped-in file stands in for.
    QJsonArray documentModels;
    // The hosts the readers of a model hash are on ("" this computer), run_targets.h modelReaders. A file can stand in for the handle on one host
    // only when every reader of it is there; a hash with no entry is not limited (tests).
    QMap<QString, QStringList> readers;
    // The hash ("sha256:...") of the file at a path, remembered when it was read before; null: no file is hashed, and a source known by name and
    // size alone is not taken for a file here (it cannot be confirmed).
    std::function<QString(const QString &path)> localHash;
    // What a host has (HostModelCache::hasFunction): a workflow's own file a host has already needs no download. Null: not asked.
    HostHasFn hostHas;
    // The memory (MB) a host has for a model, when it says (the last describe of a paired helper, or a pod's GPU); null: not known.
    std::function<std::optional<qint64>(const QString &host)> hostMemoryMb;
    // The host's folder for a resource type ("diffusion_models"); empty for a type a host has no folder for.
    std::function<QString(const QString &resource)> hostFolder;
    // The paired hosts that can fetch a source (hostFetchFunction); null: every host is taken to, and the host says no itself.
    HostFetchFn offers;
    // Whether a host takes a file of this computer that has no source (#756); null: none does.
    UploadOfferFn uploadOffer;
    // `--upload-missing`: a file of this computer that is the model itself (its size, and its hash when one is known) is sent to the host even
    // when a source is known, so the host does not download again what this computer has. False (the window, a run with no flag): a known source
    // is fetched.
    bool preferUpload = false;
    // How a host has a file by its name (HostModelCache::fileFunction, #814): one of the name and size that it has not hashed is used at once
    // (no download), one of the name and another size is asked about. Null: not asked (every lacking file is a download).
    HostFileFn hostFile;
};

struct FoundSource {
    QUrl url;
    QString sha256; // "sha256:<hex>"; empty when only the local file can give it
    qint64 size = -1;
    QString via;    // "workflow", "catalog", "template <title>", "original"
    // The workflow's own file the handle stands in for (hash, name, source, size): the host gets that file, not the handle's.
    std::optional<QJsonObject> original;
};

// The source of `handle`, in the order above; nullopt when none is known. `local` is looked up at most once.
std::optional<FoundSource> findModelSource(const QJsonObject &handle, const SourceLookup &lookup);

// Another file of the same model that Fugue knows a source and a hash for (one family and one stem, as the "same model" swap of model_use.h
// names them; from the catalogs and the templates, never a live listing of a repository), which the question offers as the version to get.
struct DownloadVariant {
    QString label;   // "bf16", "Q8_0", "full-precision"; the source's owner too when two files share one
    QString name;    // the file's name
    qint64 size = -1;
    QUrl source;
    QString sha256;  // "sha256:<hex>"
    QString from;    // "workflow", "catalog", "template <title>"
    qint64 memoryMb = 0;     // what the curated catalog says it needs (MiB), instead of the size and a fifth; 0: not said
    QString license;         // licenseLine() of the catalog entry; empty when the source says none
    QString licenseUrl;
    bool fits = true;        // in the host's memory, when that is known
    bool recommended = false; // the largest that fits, when the memory is known
};

// One model a host lacks, as the question lists it.
struct HostDownload {
    QString host;      // the instance that gets it
    QString model;     // the handle's name
    QString resource;
    QString nodes;     // the nodes that read it there, comma separated, for the list
    QJsonObject handle;
    QString hostName;  // "<folder>/<file>" on the host
    qint64 size = -1;
    QUrl source;
    QString sha256;    // "sha256:<hex>"; empty: the local file is hashed before the fetch
    QString localPath; // the file here, for that hash
    QString via;
    QString why;       // when it cannot be fetched: the plain reason, shown instead of the source
    bool unknownSource = false; // no source is known for it (`why` says so)
    // No source is known, but the file is on this computer (`localPath`) and the host takes it by upload (#756): the question offers "Upload from
    // this computer", and the run's yes (or `--upload-missing`) sends it. `why` still says there is no source. `uploadSpeed` is the last
    // upload's bytes a second (-1: none measured), `uploadPersists` whether the file stays on the host (1, 0, or -1 unknown).
    bool uploadable = false;
    double uploadSpeed = -1;
    int uploadPersists = -1;
    // The model is the workflow's own file that the person's file stands in for: `model` and `hostName` are the original's, `substitute` is the
    // person's file's name, `replaces` its hash and `replacement` the handle the run reads on the host (resource, hash, name).
    QString substitute;
    QString replaces;
    QJsonObject replacement;
    bool replaceRefused = false; // the file that would replace the person's is also read on this computer or another host: no replacement
    bool present = false; // the host has the original already: nothing to download, the run only reads it
    // The host has a file of this name that it has not verified (#814): `hostFile` and `hostSize` are its own. `byName`: the exact size
    // the workflow records, not hashed yet: present, nothing is asked, the run reads it by name and size and the host hashes it in the
    // background. `sameName`: another size (or none recorded): the question asks "Use it?" in place of a download, and a yes reads it.
    // `replacement` is then the handle the run reads there (hostFileHandle), unless a reader of the file is elsewhere (the run then sends
    // the hash and the host checks the file before it loads it; for `sameName` the run stays refused, `why` says so).
    bool byName = false;
    bool sameName = false;
    QString hostFile;
    qint64 hostSize = -1;
    QString hostHash; // the host's hash of its file, when it has one (a sameName file hashed to another content)
    // The person said to always use this host's file (#997, RemoteConsent::hostFileAllowed): the question does not list it and the run reads it,
    // saying so as it does after a yes.
    bool trusted = false;
    // The versions to choose among (the file the workflow names first); fewer than two: no choice. `variant` is the one chosen: the fields
    // above (model, hostName, size, source, sha256, replacement) are its.
    QList<DownloadVariant> variants;
    int variant = 0;
    QString baseHash;        // the hash of the handle the nodes hold, which a chosen version replaces for the run ("" when it has none)
    qint64 memoryMb = -1;    // what the host has free for the model, when it says

    bool downloadable() const { return why.isEmpty(); }
    // A fetch or an upload can get it there.
    bool gettable() const { return downloadable() || uploadable; }
    // The sentence that says how long sending it takes: "about 20 minutes at the speed of the last upload", or that it is measured once it starts.
    QString uploadTimeText() const;
    // One model on one host: what makes two questions' lists the same.
    // (the replaced hash and the file that replaces it are part of it: two runs with different swapped-in files are not one question)
    QString key() const;
    // What "always use the host's copy" is kept for: this host's file of this name and size, for the workflow's file of that name and size.
    QString trustKey() const;
    // A host's own file of another size that the person can say yes to (so also to always).
    bool trustable() const { return sameName && downloadable(); }
    QString sourceHost() const { return source.host(); }
    QJsonObject toJson() const;
};

struct HostDownloadPlan {
    QList<HostDownload> items;

    bool isEmpty() const { return items.isEmpty(); }
    // Every model has a source and a host that can fetch it, or a file here to upload: the run may be offered "Download and run".
    bool allDownloadable() const;
    // Some model has to be fetched, or a host's file of the same name and another size confirmed (not every one is there already): the run asks.
    bool needsDownload() const;
    // Marks the files `trusted` says the person always uses; the question then leaves them out.
    void markTrusted(const std::function<bool(const HostDownload &)> &trusted);
    // The models to fetch (not a `sameName` one: nothing is fetched for it, and not an upload).
    QList<HostDownload> toFetch() const;
    // The files of this computer to send (#756), after the fetches.
    QList<HostDownload> toUpload() const;
    // What the question lists: the models to fetch and the host files to confirm.
    QList<HostDownload> toAsk() const;
    // The files that are on their hosts by name and size and not verified (`byName`), which the hosts are asked to hash.
    QList<HostDownload> unverified() const;
    // What the run reads in place of the person's files: their hashes to the workflow's own handles.
    Uses uses() const;
    qint64 totalBytes() const;
    // The bytes to send from this computer.
    qint64 uploadBytes() const;
    // Chooses version `variant` of item `item` of the rows the question lists (toAsk(), so not a present or trusted one): the file, its source and its hash are the version's, and the run reads that file on the
    // host (uses()). False for an index that is out of range.
    bool choose(int item, int variant);
    // Re-checks a source's host against these offers (set by planHostDownloads), when a version is chosen.
    HostFetchFn offers;
    // The hosts, in order of first use.
    QStringList hosts() const;
    // What a question's text and its batch's identity are made of: the same lacking models give the same key.
    QString key() const;
    QJsonObject toJson() const;
    // The refusal for the models no source is known for (`model_missing`, one error naming each), or none.
    Errors refusal() const;
    // The list a terminal shows, a line a model, and the hint on the last: "gx10 gets ... from huggingface.co" or "not on gx10, and Fugue
    // does not know where to download it".
    QStringList lines() const;
};

// The plan for the models the hosts lack (run_targets.h hostModelRefusals' needs), one item for each host and file. Reads `lookup`; nothing
// here talks to a host or hashes a file.
HostDownloadPlan planHostDownloads(const QList<HostModelNeed> &lacking, const SourceLookup &lookup);

// What a download has reached, for the window's bar and the CLI's line.
struct DownloadProgress {
    int index = 0;      // the item, from 0
    int count = 0;
    QString model;
    QString host;
    QString stage;      // "hashing" (the local file, for the check), "fetching" or "uploading"
    qint64 received = 0;
    qint64 total = 0;
};
using FetchHostFn = std::function<Errors(const ProviderInstance &, const HostFetchJob &, const std::function<void(qint64, qint64)> &,
                                         const std::function<bool()> &)>;
using UploadHostFn = std::function<Errors(const ProviderInstance &, const HostUploadJob &, const std::function<void(qint64, qint64)> &,
                                          const std::function<bool()> &)>;

// The one line a run says of a replacement: "gx10 runs x.safetensors in place of your y.safetensors".
QString replacementNote(const HostDownload &item);
// What a run says on each node that reads a host's file it has not verified (#814): matched by name and size, or the person's yes to another size.
QString unverifiedNote(const HostDownload &item);
// The warning of a file that a host hashed and that is not the workflow's (#814): its results were dropped.
QString differsNote(const SettledUse &settled);

// Has each host fetch its files one after the other, then takes the files this computer sends (#756, `toUpload`), blocking (the calling thread's own event loops). A file with no sha256 is hashed here
// first (remembered in `hashes`); the first failure or a stop ends it, errors and all. `cancelled` is polled. `fetch` defaults to
// fetchOnHost on the instance, `upload` to uploadOnHost (which also remembers the speed of the upload, upload_speed.h); a test gives a fake
// host. Errors: `cancelled`, or what the host said (`download_failed`, `upload_failed`).
Errors runHostDownloads(const HostDownloadPlan &plan, const QList<ProviderInstance> &instances, FileHashes &hashes,
                        const std::function<void(const DownloadProgress &)> &progress, const std::function<bool()> &cancelled,
                        const FetchHostFn &fetch = {}, const UploadHostFn &upload = {});

// Makes the `lookup` a window or a CLI run uses: Fugue's known sources (read lazily, only when a handle has none of its own), the model
// folders in effect, the hosts that can fetch. `registry` gives the type folders.
// `hashes` remembers the hash of a local file (null: its own store, hashes.json of now). `hashing`: told how far a file not hashed before is read
// (the plan hashes a big local file before anything is asked; the CLI says so on stderr).
SourceLookup defaultSourceLookup(const Registry *registry, const QJsonArray &documentModels, FileHashes *hashes = nullptr,
                                 const std::function<void(const QString &path, int percent)> &hashing = nullptr);

} // namespace fugue
