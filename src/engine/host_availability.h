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
enum class HostHas { Has, Lacks, Unknown, NotAHost };
using HostHasFn = std::function<HostHas(const QString &host, const QJsonObject &handle)>;

// The folder a resource type's files live in on a host (ModelLibrary::layoutFolderName), by the handle's `resource`; empty when not known.
using HostFolderOf = std::function<QString(const QString &resource)>;

// Whether a handle names a model FILE a host must have: one with a hash, or one with no hash whose name is a model file (it ends in a
// model extension: a file picked here and not hashed yet, which the host's helper finds by name, with the size when the handle has one).
// A handle a provider serves by name ("fal-ai/flux/schnell") is no file, and no host is asked for it. One definition for Get ready and
// the pre-run check.
bool isHostFile(const QJsonObject &handle);

} // namespace fugue
