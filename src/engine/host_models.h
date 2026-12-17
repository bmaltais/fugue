#pragma once

// The models of a paired helper (spec 8.7, #735): what `POST /fugue/v1/models` on `fugue-helper --serve-http` lists under the
// host's --models roots, kept per host in <stateDir>/host_models/ so the model picker and Get ready can say "on gx10" without
// waiting for the network. The list is a cache: it is refreshed when it is older than a few minutes or on demand, never
// by anything that waits (a failure keeps the last list and says when it was fetched), and a host whose helper is too old to
// have the operation is `supported == false`, its models unknown (not "none").

#include <QDateTime>
#include <QJsonObject>
#include <QHash>
#include <QList>
#include <QMutex>
#include <QSet>
#include <QString>
#include <QStringList>

#include <functional>
#include <memory>
#include <optional>

#include "engine/host_availability.h"
#include "engine/providers.h"

namespace fugue {

// The type folder a host's file counts under, and its name as a handle has it there (HostModel::placing).
struct HostPlacing {
    QString folder;
    QString name;
};

struct HostModel {
    QString name;   // relative to the host's model root, "diffusion_models/z-image.gguf"
    qint64 size = 0;
    QString sha256; // lower-case hex; empty until the host has hashed the file
    QString folder; // the first part of `name` ("" for a file straight in a root)
    QString family; // the engine's name for it when the host could tell
    QString root;   // the host's model folder that holds it, an absolute path there; "" when the helper did not say (one built before it)
    bool rootRefused = false; // the helper said a root that is no absolute path, or steps out of itself: root is "" and this tells it from "not said"

    // "sha256:<hex>" as a model handle's `hash` has it; empty while the host has not hashed the file.
    QString handleHash() const { return sha256.isEmpty() ? QString() : QStringLiteral("sha256:") + sha256; }
    // Where the file counts among the type folders (`typeFolders`: ModelLibrary::allHostFolderNames()). The first part of `name` when it is
    // one, the name then relative to it. Else the root's own folder name when that is one (#940: a root that is a type folder,
    // "/models/lora" holding "flux.1/x.safetensors"), the name kept whole so the host finds it. Else the first part, which no type has.
    HostPlacing placing(const QSet<QString> &typeFolders) const;
    QJsonObject toJson() const;
    static HostModel fromJson(const QJsonObject &object);
};

// How a host's list has the file a hashed handle names (#814): by its hash, else by its name, as the helper's look() finds a name (the
// relative name, a path that ends in "/<name>", or the same file name in any folder).
struct HostFileMatch {
    enum Kind {
        None,        // no file of that name
        Hash,        // the file of that content
        NameAndSize, // a file of that name and the exact size the workflow records, not hashed yet: used at once, verified in the background
        OtherSize,   // a file of that name with another size, or with no size known to compare: the run asks before it uses it
        Differs,     // a file of that name and size whose hash is another: not the file (offered as a download, as None is)
    };
    Kind kind = None;
    HostModel file; // the host's file (every kind but None)
};

struct HostModelList {
    QString host;               // the instance's name
    bool supported = true;      // false: the helper has no `models` operation (an old one): its models are unknown
    QList<HostModel> models;
    QDateTime attemptedAt;      // the last refresh, failed or not: a list is stale from here, so a host that is down is not asked in a loop
    QDateTime fetchedAt;        // when `models` was read from the host; invalid when it never was
    QString error;              // why the last refresh failed ("" if it did not): `models` is then the last good list
    bool truncated = false;     // the host listed only its first entries, or this side cut the list
    bool busy = false;          // the last request to hash found the host's queue full: nothing was queued
    int hashStarted = 0;        // files that request got queued
    int unhashed = 0;           // models the host has not hashed yet
    int hashing = 0;            // files the host is hashing now
    // The host's cache for models it fetches by source (`--cache`, helper/README.md "Fetching models"), as its last list said.
    bool fetchEnabled = false;
    qint64 fetchFreeBytes = -1;   // room left in it (its quota, or the disk); -1 unknown
    qint64 fetchQuotaBytes = -1;  // -1: no quota
    QStringList fetchHosts;       // the source hosts it takes (huggingface.co, and the --fetch-hosts)
    bool uploadModels = false;    // the cache also takes a model Fugue sends (`upload_*` with "kind": "model", #756)

    bool known() const { return fetchedAt.isValid(); }
    // Whether its helper's last list says it takes a model sent from this computer (#756), with room for `size` bytes when it says how much.
    bool takesUpload(qint64 size) const { return supported && known() && uploadModels && (fetchFreeBytes < 0 || fetchFreeBytes >= size); }
    // The file of this content ("sha256:<hex>" as a handle has it, or bare hex), or null.
    const HostModel *byHash(const QString &hash) const;
    // How the list has the file `handle` names (#814). `size` is the size the workflow records for it (-1: not known); a handle with no hash
    // is None (a file picked here and never hashed is found by name in hasFunction, as before).
    HostFileMatch match(const QJsonObject &handle, qint64 size) const;
    QJsonObject toJson() const;
    static HostModelList fromJson(const QJsonObject &object);
};

// A paired helper's list from the host's reply (what a test's fake host sends too).
HostModelList parseHostModels(const QString &host, const QJsonObject &reply, const QDateTime &now);

// The handle a run on `host` reads in place of the workflow's for a file the host has by name and has not verified (#814; NameAndSize, or
// OtherSize after the person's yes): {resource, name (the host's, relative to its root), size, on_host, expects (the hash the workflow names)}.
// It has no `hash`, so its identity (2.5) and every cache key made with it differ from those of the workflow's handle: a result made with the
// host's file never passes for one made with the pinned model. The helper finds the file by name and size and hashes nothing.
QJsonObject hostFileHandle(const QString &resource, const QString &host, const HostModel &file, const QString &expects);
// "<host>\n<name>\n<size>" of such a handle: the mark a result made with it carries (ResultCache::store), "" for any other handle.
QString hostFileMark(const QJsonObject &handle);
// The marks of every such handle in `value`, nested ones too (a derived model's parts), without repeats.
QStringList hostFileMarks(const QJsonValue &value);

// The match on one named paired host's kept list (HostFileMatch), with `size` the size the workflow records; nullopt when the host is no
// paired helper or its list is not known, failed or is older than 10 minutes.
using HostFileFn = std::function<std::optional<HostFileMatch>(const QString &host, const QJsonObject &handle, qint64 size)>;

// A file a run read on a host by its name and size before the host had hashed it (#814): kept per host until a list has its hash.
struct UnverifiedUse {
    QString name;       // the host's name for the file
    qint64 size = 0;
    QString expects;    // "sha256:<hex>": the file the workflow names
    QString model;      // the workflow's name for it, for the messages
    QStringList nodes;  // the nodes that read it there (the latest run's)
    QDateTime since;
    QString mark(const QString &host) const { return host + QLatin1Char('\n') + name + QLatin1Char('\n') + QString::number(size); }
    QJsonObject toJson() const;
    static UnverifiedUse fromJson(const QJsonObject &object);
};
// A use a list settled: the host hashed the file.
struct SettledUse {
    QString host;
    UnverifiedUse use;
    QString hash;        // "sha256:<hex>", what the host found
    bool matches = false;
    int dropped = 0;     // the results made with it that were removed (when it does not match)
    int frozenKept = 0;  // the frozen ones made with it, which are kept (a freeze is the person's: Fugue never removes one, 10.4)
};

class HostModelCache {
public:
    // The folder the lists are kept in (default <stateDir>/host_models).
    explicit HostModelCache(QString folder = {});
    static HostModelCache &shared();

    using Done = std::function<void(const HostModelList &list)>;
    using Make = std::function<Result<std::shared_ptr<Provider>>(const ProviderInstance &)>;

    // The list kept for the instance (its name and address), empty and unknown when none. Reads one small file.
    HostModelList cached(const ProviderInstance &instance) const;
    // The same, and for a RunPod instance with no pod up (no address, so no file of its own) the newest list kept under any address for
    // its name: what its last pod reported (#848). Reads the folder's lists, newest first, until one is that instance's.
    HostModelList lastKept(const ProviderInstance &instance) const;
    // Whether the list should be fetched again: never fetched, or older than `ttl`.
    static bool stale(const HostModelList &list, int ttlSeconds, const QDateTime &now = QDateTime::currentDateTimeUtc());
    // Threads: refresh() and refreshStale() belong to the thread that owns the cache (the window's); its shared state is not locked.
    // Another thread (the run thread's pre-run check) asks a host itself and hands the reply to record() (askHostsOnce, run_targets.h).
    // Asks the host (never blocks; `done` is called from the event loop with the list now kept, the old one when the host did
    // not answer, `error` saying why). `hash` and `names` ask it to hash those files in the background. One refresh per host runs at
    // a time: a second call joins it. Only for a paired helper.
    void refresh(const ProviderInstance &instance, bool hash, const QStringList &names, Done done, const Make &make = {});
    // Keeps a `models` reply the caller got itself (the fetch's end: the host now has the file), for any thread.
    void record(const ProviderInstance &instance, const QJsonObject &reply) const;
    // The host said a file is not there (a job's model_missing): the kept list is wrong, so it is dropped and the next look asks the host.
    // Any thread.
    void forget(const ProviderInstance &instance) const;
    // The refresh of every paired helper whose list is stale (a few minutes); `changed` is called for each list that was fetched.
    void refreshStale(const QList<ProviderInstance> &instances, int ttlSeconds, const Done &changed, const Make &make = {});

    // The instances (in the user's order) whose kept list has a file for each of `hashes` ("sha256:<hex>"); none for no hash.
    QStringList hostsHavingAll(const QList<ProviderInstance> &instances, const QStringList &hashes) const;

    // Whether the models are available on a paired host (spec 8.7): the first of `instances` whose list is fresh (under 10 minutes), has no
    // error and has every one of them. Else `why` says what stops the nearest host from counting. Handles with no hash count for nothing.
    HostAvailability availability(const QList<ProviderInstance> &instances, const QList<QJsonObject> &missing, const QList<QJsonObject> &local = {},
                                  const QDateTime &now = QDateTime::currentDateTimeUtc()) const;
    // The same over the providers.json of now, for ModelLibrary::setHostHaving and ReadinessEnv; empty (asks nothing) when no paired helper
    // is configured.
    HostAvailabilityFn availabilityFunction() const;
    // Whether one named host (paired helper or running pod) has a file, over the providers.json of now; empty when none is configured.
    HostHasFn hasFunction() const;
    // The same over `instances` given (a test's; the no-argument form reads providers.json).
    HostHasFn hasFunction(const QList<ProviderInstance> &instances) const;
    // How one named paired host has a file (HostFileFn), over the providers.json of now, or over `instances`.
    HostFileFn fileFunction() const;
    HostFileFn fileFunction(const QList<ProviderInstance> &instances) const;

    // The files runs read on the host by name and size and that wait for its hash (#814), kept in <folder>/<id>.unverified.json. A use of
    // the same file for the same hash replaces the one kept (its nodes are the latest run's). Any thread.
    void addUnverified(const ProviderInstance &instance, const UnverifiedUse &use) const;
    QList<UnverifiedUse> unverified(const ProviderInstance &instance) const;
    // Every list kept (a refresh, record()) settles the uses whose file it lists hashed: one that matches is an ordinary file from then on;
    // one that does not has the results made with it removed from the result cache (their mark, ResultCache::dropMadeWith). What was
    // settled since the last call, for the warnings; any thread.
    QList<SettledUse> takeSettled() const;
    // The result cache those results are removed from (default ResultCache::defaultRoot(); a test's own).
    void setResultsRoot(const QString &root) { m_resultsRoot = root; }

    static constexpr int kTtlSeconds = 300;
    static constexpr int kUsableSeconds = 600; // a list older than this does not make a model available

private:
    QString pathOf(const ProviderInstance &instance) const;
    QString unverifiedPathOf(const ProviderInstance &instance) const;
    HostModelList readKept(const QString &path, const QString &host) const;
    void keep(const ProviderInstance &instance, const HostModelList &list) const;
    void settle(const ProviderInstance &instance, const HostModelList &list) const;
    // The results made with uses that can no longer be settled (evicted, or kept too long with no hash): dropped, as unverified for good.
    void dropForgotten(const QStringList &marks) const;

    QString m_folder;
    QString m_resultsRoot;
    mutable QMutex m_settledMutex;
    mutable QList<SettledUse> m_settled;
    struct Parsed {
        QDateTime mtime;
        qint64 size = 0;
        HostModelList list;
    };
    mutable QMutex m_parsedMutex;
    mutable QHash<QString, Parsed> m_parsed; // by file: the last parse, valid while the file's time and size are the same
    QSet<QString> m_busy; // instances (by file) being asked
    QHash<QString, QList<Done>> m_waiting;
    // A request to hash that came while a refresh was out: sent when it ends, never dropped.
    struct Later {
        QStringList names;
        QList<Done> dones;
    };
    QHash<QString, Later> m_later;
};

} // namespace fugue
