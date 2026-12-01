#include "workflow/model_whereabouts.h"

#include <QCoreApplication>
#include <QLocale>

#include <optional>

#include "engine/providers.h"

namespace fugue {

namespace {

// "type\nname" of the file name alone: the helper finds a file by its name in any folder, and so does this.
QString bucketOf(const PlaceFile &file) { return file.type + QLatin1Char('\n') + file.name.section(QLatin1Char('/'), -1); }

QString bare(const QString &hash) { return hash.startsWith(QLatin1String("sha256:")) ? hash.mid(7).toLower() : hash.toLower(); }

int rank(ModelAt::State state) {
    switch (state) {
    case ModelAt::Hash:
        return 3;
    case ModelAt::Unverified:
        return 2;
    case ModelAt::Name:
        return 1;
    case ModelAt::Here:
        break;
    }
    return 4;
}

// Whether `other` is `file` (both of one name and type), and how it was told. Sizes known on both sides must agree; hashes known on both
// must agree. Nothing here reads a file.
std::optional<ModelAt::State> sameFile(const PlaceFile &file, const PlaceFile &other) {
    if (file.size > 0 && other.size > 0 && file.size != other.size)
        return std::nullopt;
    const bool a = !file.hash.isEmpty(), b = !other.hash.isEmpty();
    if (a && b)
        return bare(file.hash) == bare(other.hash) ? std::optional(ModelAt::Hash) : std::nullopt;
    return a || b ? ModelAt::Unverified : ModelAt::Name;
}

// The place's mark on a row: one for each host, the best way it matched.
void keep(QList<ModelAt> &at, const ModelAt &now) {
    for (ModelAt &each : at)
        if (each.host == now.host) {
            if (rank(now.state) > rank(each.state))
                each = now;
            return;
        }
    at.append(now);
}

ModelAt atOf(const HostPlace &host, const PlaceFile &file, ModelAt::State state) {
    return ModelAt{host.name, state, file.size, host.off, host.fetchedAt};
}

} // namespace

PlacedModels placeModels(const QList<PlaceFile> &local, const QList<HostPlace> &hosts) {
    PlacedModels out;
    out.local.resize(local.size());
    QHash<QString, QList<int>> byName; // the local files, by type and file name
    for (qsizetype i = 0; i < local.size(); ++i) {
        out.local[i].append(ModelAt{QString(), ModelAt::Here, local.at(i).size, false, {}});
        byName[bucketOf(local.at(i))].append(int(i));
    }
    QHash<QString, QList<int>> hostOnlyByName; // the rows only the hosts have
    for (const HostPlace &host : hosts) {
        for (const PlaceFile &file : host.files) {
            const QString bucket = bucketOf(file);
            // The local files this one is. A hash that agrees is the answer and leaves the others out; else every file of the name that it
            // can be (a size known on both sides that differs, or a hash that differs, says it is not).
            QList<std::pair<int, ModelAt::State>> found;
            bool byHash = false;
            for (const int index : byName.value(bucket)) {
                ++out.compared;
                const std::optional<ModelAt::State> state = sameFile(local.at(index), file);
                if (!state)
                    continue;
                if (*state == ModelAt::Hash && !byHash) {
                    byHash = true;
                    found.clear();
                }
                if (*state == ModelAt::Hash || !byHash)
                    found.append({index, *state});
            }
            if (!found.isEmpty()) {
                for (const auto &[index, state] : std::as_const(found))
                    keep(out.local[index], atOf(host, file, state));
                continue;
            }
            // Not on this computer: a row of the hosts', which another host's file of the same name joins.
            int row = -1;
            ModelAt::State state = ModelAt::Name;
            for (const int index : hostOnlyByName.value(bucket)) {
                ++out.compared;
                const std::optional<ModelAt::State> same = sameFile(out.hostOnly.at(index).file, file);
                if (same && (row < 0 || rank(*same) > rank(state))) {
                    row = index;
                    state = *same;
                }
            }
            if (row < 0) {
                row = int(out.hostOnly.size());
                hostOnlyByName[bucket].append(row);
                out.hostOnly.append({file, {}});
                state = ModelAt::Here;
            }
            keep(out.hostOnly[row].at, atOf(host, file, state));
        }
    }
    return out;
}

HostPlace hostPlaceOf(const ProviderInstance &instance, const HostModelList &list, const QHash<QString, QStringList> &typesOfFolder, bool notUp) {
    HostPlace place;
    place.name = instance.name;
    place.kind = instance.type == QLatin1String("ssh") ? PlaceKind::Ssh : instance.type == QLatin1String("runpod") ? PlaceKind::RunPod : PlaceKind::Helper;
    place.listed = list.known();
    place.supported = list.supported;
    place.fetchedAt = list.fetchedAt;
    place.error = list.error;
    place.off = notUp || !list.error.isEmpty();
    if (!list.supported)
        return place;
    place.files.reserve(list.models.size());
    for (const HostModel &model : list.models)
        for (const QString &type : typesOfFolder.value(model.folder))
            place.files.append({type, model.handleName(), model.size, model.handleHash(), model.family});
    return place;
}

QString placeStateText(const ModelAt &at) {
    switch (at.state) {
    case ModelAt::Hash:
        return QCoreApplication::translate("fugue::ModelWhereabouts", "same hash");
    case ModelAt::Name:
        return QCoreApplication::translate("fugue::ModelWhereabouts", "by name");
    case ModelAt::Unverified:
        return QCoreApplication::translate("fugue::ModelWhereabouts", "by name, not verified");
    case ModelAt::Here:
        break;
    }
    return {};
}

QString placeText(const ModelAt &at) {
    QStringList notes;
    if (const QString state = placeStateText(at); !state.isEmpty())
        notes << state;
    if (at.off)
        notes << (at.fetchedAt.isValid() ? QCoreApplication::translate("fugue::ModelWhereabouts", "offline, its list of %1")
                                               .arg(QLocale().toString(at.fetchedAt.toLocalTime(), QLocale::ShortFormat))
                                         : QCoreApplication::translate("fugue::ModelWhereabouts", "offline"));
    const QString name = at.host.isEmpty() ? QCoreApplication::translate("fugue::ModelWhereabouts", "this computer") : at.host;
    return notes.isEmpty() ? name : name + QStringLiteral(" (") + notes.join(QStringLiteral(", ")) + QLatin1Char(')');
}

} // namespace fugue
