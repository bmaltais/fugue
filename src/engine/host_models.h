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

#include "engine/host_availability.h"
#include "engine/providers.h"

namespace fugue {

struct HostModel {
    QString name;   // relative to the host's model root, "diffusion_models/z-image.gguf"
    qint64 size = 0;
    QString sha256; // lower-case hex; empty until the host has hashed the file
    QString folder; // the first part of `name` ("" for a file straight in a root)
    QString family; // the engine's name for it when the host could tell

    // "sha256:<hex>" as a model handle's `hash` has it; empty while the host has not hashed the file.
    QString handleHash() const { return sha256.isEmpty() ? QString() : QStringLiteral("sha256:") + sha256; }
    // The name as a handle has it: relative to the type's folder, which is the first part.
    QString handleName() const { return folder.isEmpty() ? name : name.mid(folder.size() + 1); }
    QJsonObject toJson() const;
    static HostModel fromJson(const QJsonObject &object);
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

    bool known() const { return fetchedAt.isValid(); }
    // The file of this content ("sha256:<hex>" as a handle has it, or bare hex), or null.
    const HostModel *byHash(const QString &hash) const;
    QJsonObject toJson() const;
    static HostModelList fromJson(const QJsonObject &object);
};

// A paired helper's list from the host's reply (what a test's fake host sends too).
HostModelList parseHostModels(const QString &host, const QJsonObject &reply, const QDateTime &now);

class HostModelCache {
public:
    // The folder the lists are kept in (default <stateDir>/host_models).
    explicit HostModelCache(QString folder = {});
    static HostModelCache &shared();

    using Done = std::function<void(const HostModelList &list)>;
    using Make = std::function<Result<std::shared_ptr<Provider>>(const ProviderInstance &)>;

    // The list kept for the instance (its name and address), empty and unknown when none. Reads one small file.
    HostModelList cached(const ProviderInstance &instance) const;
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
    // `folderOf` makes a handle without a hash match only a file in its type's folder (a lora of the same name is not the checkpoint).
    HostHasFn hasFunction(const HostFolderOf &folderOf = {}) const;
    // The same over `instances` given (a test's; the no-argument form reads providers.json).
    HostHasFn hasFunction(const QList<ProviderInstance> &instances, const HostFolderOf &folderOf = {}) const;

    static constexpr int kTtlSeconds = 300;
    static constexpr int kUsableSeconds = 600; // a list older than this does not make a model available

private:
    QString pathOf(const ProviderInstance &instance) const;
    void keep(const ProviderInstance &instance, const HostModelList &list) const;

    QString m_folder;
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
