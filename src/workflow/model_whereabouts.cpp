#include "workflow/model_whereabouts.h"

#include <QCoreApplication>
#include <QDir>
#include <QLocale>
#include <QSet>

#include <algorithm>
#include <numeric>
#include <tuple>
#include <vector>

#include "engine/host_models.h"
#include "engine/model_library.h"
#include "engine/port_type.h"
#include "engine/providers.h"
#include "engine/sandbox.h"

namespace fugue {

namespace {

constexpr int kHere = -1; // the place of a file on this computer

// One file of one place, and the unit it is in: the files that are one model.
struct Item {
    const PlaceFile *file = nullptr;
    int place = kHere; // the host's index
    int unit = 0;
};

// What is known of a unit: its hash (an id; -1 none) and size (0 not known; the largest, should files of one hash say several).
struct Unit {
    int hash = -1;
    qint64 size = 0;
    QSet<int> hosts; // the hosts it has a file of
};

QString bare(const QString &hash) { return hash.startsWith(QLatin1String("sha256:")) ? hash.mid(7).toLower() : hash.toLower(); }
QString baseName(const QString &name) { return name.section(QLatin1Char('/'), -1); }
qint64 knownSize(const PlaceFile &file) { return std::max<qint64>(0, file.size); }

// The merge under way. Each step looks at the units the step before left and at all places at once, so nothing depends on their order.
class Merge {
public:
    Merge(const QList<PlaceFile> &local, const QList<HostPlace> &hosts) {
        for (const PlaceFile &file : local)
            m_items.push_back({&file, kHere, 0});
        for (qsizetype h = 0; h < hosts.size(); ++h)
            for (const PlaceFile &file : hosts.at(h).files)
                m_items.push_back({&file, int(h), 0});
        // Rule 1: the files of one hash are one unit; every other file begins as its own.
        QHash<QString, int> unitOfHash;
        for (Item &item : m_items) {
            ++work;
            const PlaceFile &file = *item.file;
            int hash = -1;
            item.unit = int(m_units.size());
            if (!file.hash.isEmpty()) {
                const QString key = file.type + QLatin1Char('\n') + bare(file.hash);
                const auto found = unitOfHash.constFind(key);
                if (found != unitOfHash.cend())
                    item.unit = *found;
                else
                    unitOfHash.insert(key, item.unit);
                hash = item.unit;
            }
            if (item.unit == int(m_units.size()))
                m_units.push_back({hash, 0, {}});
            Unit &unit = m_units[size_t(item.unit)];
            unit.size = std::max(unit.size, knownSize(file));
            if (item.place != kHere)
                unit.hosts.insert(item.place);
        }
        // Rules 3 and 4, then 5: the files of one size, then those of any.
        for (const bool sized : {true, false}) {
            if (!sized && std::none_of(m_items.begin(), m_items.end(), [](const Item &item) { return knownSize(*item.file) == 0; }))
                break;
            for (const bool path : {true, false})
                joinByName(path, sized);
        }
    }

    const std::vector<Item> &items() const { return m_items; }
    qsizetype work = 0;

private:
    void joinByName(bool path, bool sized) {
        QHash<QString, QList<int>> named; // the files by what this step looks at
        for (size_t i = 0; i < m_items.size(); ++i) {
            ++work;
            const PlaceFile &file = *m_items[i].file;
            if (sized && knownSize(file) == 0)
                continue;
            QString key = file.type + QLatin1Char('\n') + (path ? file.name : baseName(file.name));
            if (sized)
                key += QLatin1Char('\n') + QString::number(file.size);
            named[key].append(int(i));
        }
        std::vector<int> root(m_units.size()); // the joins of this step
        std::iota(root.begin(), root.end(), 0);
        const auto rootOf = [&root](int unit) {
            while (root[size_t(unit)] != unit)
                unit = root[size_t(unit)] = root[size_t(root[size_t(unit)])];
            return unit;
        };
        for (const QList<int> &files : std::as_const(named))
            if (files.size() > 1) {
                const QList<int> one = onesByName(files);
                for (const int unit : one)
                    root[size_t(rootOf(unit))] = rootOf(one.first());
            }
        // Units joined through several names could fold what must not be: then none of those joins is made.
        QHash<int, QList<int>> joined;
        for (int unit = 0; unit < int(m_units.size()); ++unit)
            if (const int at = rootOf(unit); at != unit)
                joined[at].append(unit);
        QHash<int, int> into; // unit -> the unit it is now
        for (auto it = joined.cbegin(); it != joined.cend(); ++it) {
            QList<int> all = it.value() + QList<int>{it.key()};
            std::sort(all.begin(), all.end());
            if (!canBeOne(all))
                continue;
            Unit &first = m_units[size_t(all.first())];
            for (const int unit : all) {
                into.insert(unit, all.first());
                first.hash = std::max(first.hash, m_units[size_t(unit)].hash); // one of them at most has one
                first.size = std::max(first.size, m_units[size_t(unit)].size);
                first.hosts.unite(m_units[size_t(unit)].hosts);
            }
        }
        for (Item &item : m_items)
            item.unit = into.value(item.unit, item.unit);
    }

    // The units among `files`, all of one name, that the name tells are one.
    QList<int> onesByName(const QList<int> &files) {
        QHash<int, int> unitAt; // place -> its unit of this name
        QSet<int> several;      // places with more than one
        for (const int i : files) {
            ++work;
            const Item &item = m_items[size_t(i)];
            const auto found = unitAt.constFind(item.place);
            if (found == unitAt.cend())
                unitAt.insert(item.place, item.unit);
            else if (*found != item.unit)
                several.insert(item.place);
        }
        QSet<int> out;
        for (const int i : files)
            if (several.contains(m_items[size_t(i)].place))
                out.insert(m_items[size_t(i)].unit);
        QList<int> units;
        for (const int unit : std::as_const(unitAt))
            if (!out.contains(unit) && !units.contains(unit)) // a place has one at most here: as many as places
                units.append(unit);
        const auto dropIfSeveral = [&](const auto &valueOf, auto none) {
            QSet<decltype(valueOf(0))> values;
            for (const int unit : std::as_const(units))
                if (valueOf(unit) != none)
                    values.insert(valueOf(unit));
            if (values.size() > 1)
                units.removeIf([&](int unit) { return valueOf(unit) != none; });
        };
        dropIfSeveral([this](int unit) { return m_units[size_t(unit)].hash; }, -1);
        dropIfSeveral([this](int unit) { return m_units[size_t(unit)].size; }, qint64(0));
        std::sort(units.begin(), units.end());
        return units;
    }

    bool canBeOne(const QList<int> &units) const {
        QSet<int> hosts;
        QSet<int> hashes;
        QSet<qint64> sizes;
        for (const int each : units) {
            const Unit &unit = m_units[size_t(each)];
            if (unit.hosts.intersects(hosts))
                return false;
            hosts.unite(unit.hosts);
            if (unit.hash >= 0)
                hashes.insert(unit.hash);
            if (unit.size > 0)
                sizes.insert(unit.size);
        }
        return hashes.size() <= 1 && sizes.size() <= 1;
    }

    std::vector<Item> m_items;
    std::vector<Unit> m_units;
};

// How `other`, in one unit with `file`, was told to be it, and which of two ways is the better.
ModelAt::State stateOf(const PlaceFile &file, const PlaceFile &other) {
    const bool a = !file.hash.isEmpty(), b = !other.hash.isEmpty();
    return a && b ? ModelAt::Hash : a || b ? ModelAt::Unverified : ModelAt::Name;
}
int rank(ModelAt::State state) { return state == ModelAt::Here ? 3 : state == ModelAt::Hash ? 2 : state == ModelAt::Unverified ? 1 : 0; }

// The hosts' marks on the row of `file`: one for each host, its best file. `files` are in the hosts' order.
QList<ModelAt> marksOf(const PlaceFile &file, const QList<const Item *> &files, const QList<HostPlace> &hosts, qsizetype &work) {
    QList<ModelAt> at;
    int last = kHere;
    for (const Item *item : files) {
        ++work;
        const HostPlace &host = hosts.at(item->place);
        const ModelAt::State state = item->file == &file ? ModelAt::Here : stateOf(file, *item->file);
        const ModelAt now{host.name, state, knownSize(*item->file), item->file->entry, host.off, host.fetchedAt, item->file->folder};
        if (item->place != last)
            at.append(now);
        else if (rank(state) > rank(at.last().state))
            at.last() = now;
        last = item->place;
    }
    return at;
}

// The files here by name and size, to say that a host's file could be one of them.
class NamesHere {
public:
    explicit NamesHere(const QList<PlaceFile> &local) {
        for (const PlaceFile &file : local)
            for (const QString &key : keysOf(file)) {
                m_any.insert(key);
                if (file.hash.isEmpty())
                    m_unhashed.insert(key);
            }
    }
    bool couldBe(const PlaceFile &file) const { // files with two hashes are told already
        const QSet<QString> &names = file.hash.isEmpty() ? m_any : m_unhashed;
        const QString base = file.type + QLatin1Char('\n') + baseName(file.name);
        return file.size > 0 ? names.contains(base + QLatin1Char('\n') + QString::number(file.size)) || names.contains(base + QStringLiteral("\n?"))
                             : names.contains(base);
    }

private:
    static QStringList keysOf(const PlaceFile &file) {
        const QString base = file.type + QLatin1Char('\n') + baseName(file.name);
        return {base, base + QLatin1Char('\n') + (file.size > 0 ? QString::number(file.size) : QStringLiteral("?"))};
    }
    QSet<QString> m_any, m_unhashed;
};

} // namespace

PlacedModels placeModels(const QList<PlaceFile> &local, const QList<HostPlace> &hosts) {
    PlacedModels out;
    Merge merge(local, hosts);
    out.compared = merge.work;
    QHash<int, QList<const Item *>> atHosts; // the hosts' files of each unit, in the hosts' order
    QSet<int> here;                          // the units of the files here
    QList<int> order;                        // the units only hosts have, as they come
    for (const Item &item : merge.items()) {
        if (item.place == kHere) {
            here.insert(item.unit);
            continue;
        }
        QList<const Item *> &files = atHosts[item.unit];
        if (files.isEmpty() && !here.contains(item.unit)) // the files here come first
            order.append(item.unit);
        files.append(&item);
    }
    out.local.reserve(local.size());
    for (qsizetype i = 0; i < local.size(); ++i)
        out.local.append(QList<ModelAt>{ModelAt{QString(), ModelAt::Here, knownSize(local.at(i)), 0, false, {}, {}}}
                         + marksOf(local.at(i), atHosts.value(merge.items()[size_t(i)].unit), hosts, out.compared));
    const NamesHere names(local);
    out.hostOnly.reserve(order.size());
    for (const int unit : std::as_const(order)) {
        const QList<const Item *> files = atHosts.value(unit);
        const auto key = [&hosts](const Item *item) {
            return std::tuple(knownSize(*item->file) == 0, item->file->name, hosts.at(item->place).name, item->file->entry);
        };
        const auto before = [&key](const Item *a, const Item *b) { return key(a) < key(b); };
        const Item *first = *std::min_element(files.begin(), files.end(), before);
        // The picked copy's hash, else the first hashed copy of its very size (in the same order): a copy of another size, or a
        // copy beside an unsized pick, may be another file, and the pick's host would be sent looking for it by hash (#848).
        const qint64 size = knownSize(*first->file);
        const Item *hashed = nullptr;
        for (const Item *item : files)
            if (!item->file->hash.isEmpty() && size > 0 && knownSize(*item->file) == size && (!hashed || before(item, hashed)))
                hashed = item;
        const bool maybe = std::any_of(files.begin(), files.end(), [&names](const Item *item) { return names.couldBe(*item->file); });
        QList<ModelAt> at = marksOf(*first->file, files, hosts, out.compared);
        std::stable_partition(at.begin(), at.end(), [](const ModelAt &each) { return each.state == ModelAt::Here; }); // "On: gx10, pod (by name)"
        out.hostOnly.append({*first->file, at, maybe, first->file->hash.isEmpty() && hashed ? hashed->file->hash : first->file->hash});
    }
    return out;
}

HostPlace hostPlaceOf(const ProviderInstance &instance, const HostModelList &list, const QHash<QString, QStringList> &typesOfFolder, bool notUp) {
    HostPlace place;
    place.name = instance.name;
    place.kind = instance.type == QLatin1String("ssh") ? PlaceKind::Ssh : instance.type == QLatin1String("runpod") ? PlaceKind::RunPod : PlaceKind::Helper;
    place.fetchedAt = list.fetchedAt;
    place.off = notUp || !list.error.isEmpty();
    place.uploads = !place.off && list.takesUpload(0);
    place.freeBytes = list.fetchFreeBytes;
    if (!list.supported)
        return place;
    place.files.reserve(list.models.size());
    const QSet<QString> typeFolders(typesOfFolder.keyBegin(), typesOfFolder.keyEnd());
    for (int i = 0; i < int(list.models.size()); ++i) {
        const HostModel &model = list.models.at(i);
        const FolderSaid folder{model.root.isEmpty() ? QString() : QDir::cleanPath(model.root + QLatin1Char('/') + model.name + QStringLiteral("/..")),
                                model.rootRefused};
        const HostPlacing placed = model.placing(typeFolders);
        for (const QString &type : typesOfFolder.value(placed.folder))
            place.files.append({type, placed.name, model.size, model.handleHash(), model.family, i, folder});
    }
    return place;
}

QString placeText(const ModelAt &at) {
    QStringList notes;
    if (at.state == ModelAt::Hash)
        notes << QCoreApplication::translate("fugue::ModelWhereabouts", "same hash");
    else if (at.state == ModelAt::Name)
        notes << QCoreApplication::translate("fugue::ModelWhereabouts", "by name");
    else if (at.state == ModelAt::Unverified)
        notes << QCoreApplication::translate("fugue::ModelWhereabouts", "by name, not verified");
    if (at.off)
        notes << (at.fetchedAt.isValid() ? QCoreApplication::translate("fugue::ModelWhereabouts", "offline, its list of %1")
                                               .arg(QLocale().toString(at.fetchedAt.toLocalTime(), QLocale::ShortFormat))
                                         : QCoreApplication::translate("fugue::ModelWhereabouts", "offline"));
    const QString name = at.host.isEmpty() ? QCoreApplication::translate("fugue::ModelWhereabouts", "this computer") : at.host;
    return notes.isEmpty() ? name : name + QStringLiteral(" (") + notes.join(QStringLiteral(", ")) + QLatin1Char(')');
}

QList<ProviderInstance> modelHosts(const QList<ProviderInstance> &all) {
    QList<ProviderInstance> hosts;
    for (const ProviderInstance &instance : all)
        if (instance.enabled && (isPairedHelper(instance) || instance.type == QLatin1String("runpod")))
            hosts.append(instance);
    return hosts;
}

QList<HostPlace> keptHostPlaces(const QList<ProviderInstance> &hosts, const HostModelCache &cache, const QHash<QString, QStringList> &typesOfFolder,
                                const Registry *registry) {
    QList<HostPlace> places;
    for (const ProviderInstance &instance : hosts)
        places.append(hostPlaceOf(instance, cache.lastKept(instance), typesOfFolder, !isPairedHelper(instance)));
    // A type takes the files of its extensions, as it does here (vggt holds files of two types).
    const ModelLibrary types({}, registry);
    QHash<QString, std::optional<PortType>> parsed;
    for (HostPlace &host : places)
        host.files.removeIf([&](const PlaceFile &file) {
            auto type = parsed.constFind(file.type);
            if (type == parsed.cend())
                type = parsed.insert(file.type, PortType::parse(file.type));
            return !*type || !types.takesFile(**type, file.name);
        });
    return places;
}

ListedModel hostOnlyModel(const HostOnlyFile &only) {
    ListedModel model;
    model.name = only.file.name;
    model.size = std::max<qint64>(0, only.file.size);
    model.handle = diskHandle(only.file.type, only.file.name, only.hash);
    if (model.size > 0) // the picked copy's: with a hash its host has not computed, its file is still found there by name and size
        model.handle.insert(QStringLiteral("size"), double(model.size));
    model.status = QStringLiteral("ready");
    model.remote = true;
    for (const ModelAt &at : only.at)
        if (at.state == ModelAt::Here && model.host.isEmpty())
            model.host = model.provider = at.host;
    return model;
}

QString computerPlace() { return QStringLiteral("computer"); }
QString hostPlace(const QString &host) { return QStringLiteral("host:") + host; }

bool atPlace(bool local, const QList<ModelAt> &at, const QString &place) {
    if (place.isEmpty())
        return true;
    if (place == computerPlace())
        return local;
    return std::any_of(at.begin(), at.end(), [&](const ModelAt &each) { return !each.host.isEmpty() && hostPlace(each.host) == place; });
}

QList<PlaceChip> placeChips(const QList<HostPlace> &hosts, const QHash<QString, int> &counts) {
    // The model library's words, in its translation context.
    const auto tr = [](const char *text) { return QCoreApplication::translate("fugue::ModelBrowser", text); };
    QList<PlaceChip> chips;
    for (const HostPlace &host : hosts) {
        const int count = counts.value(hostPlace(host.name));
        if (count == 0)
            continue;
        if (chips.isEmpty()) {
            chips.append({QString(), tr("All"), counts.value(QString()), false, tr("Every model: here and on the hosts")});
            chips.append({computerPlace(), tr("This computer"), counts.value(computerPlace()), false, tr("The model files in this computer's folders")});
        }
        const QString name = sandbox::printable(host.name);
        const QString kind = host.kind == PlaceKind::Ssh ? tr("SSH host") : host.kind == PlaceKind::RunPod ? tr("RunPod") : tr("paired helper");
        const QString date = host.fetchedAt.isValid() ? QLocale().toString(host.fetchedAt.toLocalTime(), QLocale::ShortFormat) : QString();
        chips.append({hostPlace(host.name), name, count, host.off,
                      host.off ? tr("%1 (%2) is offline. Its list of %3 is shown.").arg(name, kind, date)
                               : tr("The model files on %1 (%2), as its list of %3 says").arg(name, kind, date)});
    }
    return chips;
}

} // namespace fugue
