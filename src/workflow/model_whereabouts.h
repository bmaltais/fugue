#pragma once

// Where a model is (#848, spec 12.14): the model library panel lists the files of this computer and of every host whose kept list has
// files (paired helpers, SSH hosts, RunPod), one row for each model, with the places it is at and how each was matched.
//
// The rule of sameness (owner, 2026-12-01): the same file name of the same resource type is enough. Where both sizes are known they must
// agree, else it is another file of that name. Where both sides already have a hash, equal hashes say so (Hash) and different hashes are
// two files. No hash is computed for this, ever: a side with no hash is matched by name and size (Name when neither has one, Unverified
// when one has it and the other has not yet).
//
// placeModels is pure: it reads no file, asks no host and hashes nothing, so it is cheap (a hash map of the local files by name, and each
// host file looked up once) and runs again whenever a host's list changes. Its input is what the scan and the kept lists already hold.

#include <QDateTime>
#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>

#include "engine/host_models.h"

namespace fugue {

struct ProviderInstance;

enum class PlaceKind { Helper, Ssh, RunPod };

// A file as a place lists it.
struct PlaceFile {
    QString type;    // the resource type's id
    QString name;    // relative to the type's folder, as a handle names it
    qint64 size = 0; // 0: not known
    QString hash;    // "sha256:<hex>"; empty: not known
    QString family;  // what the host says it is (a host's file only)
};

// One host's kept list as the merge takes it.
struct HostPlace {
    QString name;
    PlaceKind kind = PlaceKind::Helper;
    bool listed = false;      // a list has been fetched once
    bool supported = true;    // its helper can list models at all
    bool off = false;         // the last refresh failed, or the host is not up: the list is the last one, shown dimmed and dated
    QDateTime fetchedAt;      // when the list was read from the host
    QString error;
    QList<PlaceFile> files;
};

// Where one model is.
struct ModelAt {
    // Here: the place has this very file (this computer for a local row, the host the row began with for a host-only one).
    // Hash: both sides have a hash and they agree. Name: the same name (and size), neither side has a hash.
    // Unverified: the same name and size, and one side has a hash while the other has not hashed it yet.
    enum State { Here, Hash, Name, Unverified };
    QString host;    // empty: this computer
    State state = Here;
    qint64 size = 0; // that place's file
    bool off = false;
    QDateTime fetchedAt;
};

struct HostOnlyFile {
    PlaceFile file; // the first host's file the row began with
    QList<ModelAt> at;
};

struct PlacedModels {
    QList<QList<ModelAt>> local; // for each local file, in the order given: this computer first, then the hosts in their order
    QList<HostOnlyFile> hostOnly; // files no local file is, merged across hosts by the same rule
    qsizetype compared = 0;      // file-to-file comparisons made (a count of the work, for tests)
};

// `local` are the files on this computer, `hosts` the hosts in the user's order.
PlacedModels placeModels(const QList<PlaceFile> &local, const QList<HostPlace> &hosts);

// A host's kept list for the merge: a file under a folder that is one of a resource type's (`typesOfFolder`, the folder's name in
// ComfyUI's layout or in a root) becomes a file of each such type. `notUp`: the instance has no address (a RunPod pod that is not up).
HostPlace hostPlaceOf(const ProviderInstance &instance, const HostModelList &list, const QHash<QString, QStringList> &typesOfFolder, bool notUp = false);

// "Same hash", "by name", ... as the details say it, and the places as a line: "this computer, gx10 (same hash), RunPod (by name)".
QString placeStateText(const ModelAt &at);
QString placeText(const ModelAt &at);

} // namespace fugue
