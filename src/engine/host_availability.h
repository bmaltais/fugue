#pragma once

// Whether the models a document is missing here are available on a paired host (#735).

#include <QJsonObject>
#include <QList>
#include <QString>

#include <functional>

namespace fugue {

struct HostAvailability {
    QString host; // a paired host whose fresh, error-free list has every one of the models: they are available there
    QString why;  // else, when a host has some of them: why that does not count ("gx10 has it, but ..."); empty when none does
};
// Asked with the handles that are not in this machine's folders, all of them at once.
// `local` are the document's other hashed models, which are on this machine: the host must have them too, since the nodes that go there read them there.
using HostAvailabilityFn = std::function<HostAvailability(const QList<QJsonObject> &missing, const QList<QJsonObject> &local)>;

// Whether one named paired host has one model file, by its kept list (#405, "Run on" a host: that host's list counts, not this
// machine's files). Unknown: no fresh, error-free list, the host is not a paired helper, or the handle has no hash.
// NotAHost: the name is no paired helper or RunPod instance (this machine's helper, a model server, a service): its nodes read this machine's files.
// ByName (#814): the handle has a hash and a size, and the host lists a file of its name and that exact size that it has not hashed yet:
// it is there (no download), and not verified. A run reads it by name and size and the host is asked to hash it (host_downloads.h).
enum class HostHas { Has, Lacks, Unknown, NotAHost, ByName };
using HostHasFn = std::function<HostHas(const QString &host, const QJsonObject &handle)>;

// Whether a node placed on `target` (an instance's name) finds `handle` there with nothing to get: `target` is a host whose list has the file,
// by hash or by name and size (#814). False for an empty target (this computer: its model folders decide) and for a name that is no host.
// The one rule of Get ready's planner and of the check's missing-model warnings (#848).
inline bool onRunTarget(const HostHasFn &hostHas, const QString &target, const QJsonObject &handle) {
    if (target.isEmpty() || !hostHas)
        return false;
    const HostHas has = hostHas(target, handle);
    return has == HostHas::Has || has == HostHas::ByName;
}

// `handle` with the size the workflow records for it (when `size` > 0): what a host's file it has not hashed yet is matched by (#814).
inline QJsonObject withRecordedSize(QJsonObject handle, qint64 size) {
    if (size > 0)
        handle.insert(QStringLiteral("size"), double(size));
    return handle;
}

// Whether a handle names a model FILE a host must have: one with a hash, or one with no hash whose name is a model file (it ends in a
// model extension: a file picked here and not hashed yet, which the host's helper finds by name, with the size when the handle has one).
// A handle a provider serves by name ("fal-ai/flux/schnell") is no file, and no host is asked for it. One definition for Get ready and
// the pre-run check.
bool isHostFile(const QJsonObject &handle);

} // namespace fugue
