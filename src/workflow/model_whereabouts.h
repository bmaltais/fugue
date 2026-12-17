#pragma once

// Where a model is (#848, spec 12.14): the model library panel lists the files of this computer and of every host whose kept list has
// files (paired helpers, SSH hosts, RunPod), one row for each model, with the places it is at and how each was matched. Not
// engine/model_places.h, which says whether a workflow's models are ready here or reported by a provider: it reads handles, not file lists.
//
// The rule of sameness (owner, 2026-12-01: "same file is fine by name. If hash exist and match then the better"), for files of one
// resource type. No hash is computed for it, ever:
//
//   1  equal hashes, whatever the names and sizes say          one model                 (Hash)
//   2  different hashes                                        never one model
//   3  one relative path and one size, a hash on one side      one model                 (Name, or Unverified when one side has a hash)
//      or none
//   4  as 3 by the file name alone (other folders)             as 3
//   5  as 3, then 4, where a size is not known on a side       as 3, unless the sizes known for that name are several
//
//   A name tells only where it is unique. In 3 to 5 a place that has two different files of the name (and size) takes no part for that
//   name, as the guard of #814 (HostModelList::match); where the hashes known for a name are several, the files without one join none of
//   those; and a join that would fold two files of one host that no equal hash makes one (or files of two hashes) is not made at all.
//   What is not joined is a row of its own: no file of a host is ever in no row.
//
// Every step looks at all places together and each is a set's property, so the rows do not depend on the order of the hosts (their order
// is only that of the places on a row). The model pickers (listHostModels, engine/model_offers.h) leave out what rule 1 finds here.
//
// placeModels is pure: it reads no file, asks no host and hashes nothing. Its work grows with the number of files, not its square: each
// step is one hash map of the files by the name it looks at.

#include <QDateTime>
#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>

#include "engine/host_models.h"
#include "engine/model_offers.h"

namespace fugue {

class HostModelCache;
class Registry;
struct ProviderInstance;

enum class PlaceKind { Helper, Ssh, RunPod };

// The folder that holds a host's file there, as its helper said: an absolute path; none when not said (a helper built before it) and
// `refused` when what it said is no absolute path or steps out of itself.
struct FolderSaid {
    QString path;
    bool refused = false;
};

// A file as a place lists it.
struct PlaceFile {
    QString type;    // the resource type's id
    QString name;    // relative to the type's folder, as a handle names it
    qint64 size = 0; // 0: not known
    QString hash;    // "sha256:<hex>"; empty: not known
    QString family;  // what the host says it is (a host's file only)
    int entry = 0;   // its place in the host's list: a file of two types is two PlaceFiles of one entry
    FolderSaid folder; // a host's file: the folder that holds it there
};

// One host's kept list as the merge takes it: no files while it is not known.
struct HostPlace {
    QString name;
    PlaceKind kind = PlaceKind::Helper;
    bool off = false;         // the last refresh failed, or the host is not up: the list is the last one, shown dimmed and dated
    QDateTime fetchedAt;      // when the list was read from the host
    bool uploads = false;     // its list says its cache takes a model sent from this computer (#756, #1148), and it is up
    qint64 freeBytes = -1;    // the room it says is left for one; -1 unknown
    QList<PlaceFile> files;
    bool takesUpload(qint64 size) const { return uploads && (freeBytes < 0 || freeBytes >= size); }
};

// Where one model is.
struct ModelAt {
    // Here: the place has this very file (this computer for a local row, the host of HostOnlyFile::file for a host-only one).
    // Hash: both sides have a hash and they agree. Name: the same name (and size), neither side has a hash.
    // Unverified: the same name and size, and one side has a hash while the other has not hashed it yet.
    enum State { Here, Hash, Name, Unverified };
    QString host;    // empty: this computer
    State state = Here;
    qint64 size = 0; // that place's file
    int entry = 0;   // and its place in the host's list
    bool off = false;
    QDateTime fetchedAt;
    FolderSaid folder; // a host's: the folder of its file (Open folder), by sftp
};

struct HostOnlyFile {
    PlaceFile file; // the one that names the row: the first by name, then by host (never by hash, which a host gives later)
    QList<ModelAt> at;
    bool maybeHere = false; // a file here has its name and could be it, but the name does not tell which
    QString hash;           // `file`'s hash, else that of the first copy of the same known size that has one (in `file`'s order)
};

struct PlacedModels {
    QList<QList<ModelAt>> local; // for each local file, in the order given: this computer first, then the hosts in their order
    QList<HostOnlyFile> hostOnly; // models no file here is, merged across hosts by the same rule
    qsizetype compared = 0;       // files looked at, over all steps (a count of the work, for tests)
};

// `local` are the files on this computer, `hosts` the hosts in the user's order.
PlacedModels placeModels(const QList<PlaceFile> &local, const QList<HostPlace> &hosts);

// A host's kept list for the merge: a file under a folder that is one of a resource type's (`typesOfFolder`, the folder's name in
// ComfyUI's layout or in a root) becomes a file of each such type. `notUp`: the instance has no address (a RunPod pod that is not up).
HostPlace hostPlaceOf(const ProviderInstance &instance, const HostModelList &list, const QHash<QString, QStringList> &typesOfFolder, bool notUp = false);

// A model only hosts have, as a list of models has it (`remote`, named by the first host that has that very file); its family is the
// caller's to say. Its handle has the hash when it has one and the size when known: a host's file of that name and size is it (#848).
ListedModel hostOnlyModel(const HostOnlyFile &only);

// A place as the details say it: "this computer", "gx10 (same hash)", "pod (by name, offline, its list of 1 Dec)".
QString placeText(const ModelAt &at);

// The hosts whose kept lists are places: the enabled paired helpers (SSH hosts too) and RunPod instances, whose last report is still the
// list of their place when no pod is up. The model library and a node's model picker read the same ones.
QList<ProviderInstance> modelHosts(const QList<ProviderInstance> &all);
// Their kept lists for the merge (hostPlaceOf, asking no host), each file one of a type takes (a type takes the files of its extensions).
QList<HostPlace> keptHostPlaces(const QList<ProviderInstance> &hosts, const HostModelCache &cache, const QHash<QString, QStringList> &typesOfFolder,
                                const Registry *registry);

// The ids of the places, as a chip names one: "" is every model, "computer" the files here, "host:<name>" those a host has.
QString computerPlace();
QString hostPlace(const QString &host);
// Whether a model is at the place: `local`, it is a file here; `at`, the places placeModels found it at.
bool atPlace(bool local, const QList<ModelAt> &at, const QString &place);

// A chip of the places (#848): the model library's and a node's model picker's.
struct PlaceChip {
    QString id;    // the place
    QString label;
    int count = 0; // the place's model files
    bool off = false;
    QString why;   // the tooltip
    bool operator==(const PlaceChip &other) const {
        return id == other.id && label == other.label && count == other.count && off == other.off && why == other.why;
    }
};
// All, This computer, then each host with a file (`counts`, by place id), in the hosts' order; none while no host has one.
QList<PlaceChip> placeChips(const QList<HostPlace> &hosts, const QHash<QString, int> &counts);

} // namespace fugue
