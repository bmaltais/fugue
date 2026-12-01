#include "workflow/model_browser.h"

#include <QCollator>
#include <QFileInfo>
#include <QLocale>
#include <QMap>
#include <QPointer>

#include <algorithm>
#include <tuple>
#include <utility>

#include "canvas/canvas_model.h"
#include "engine/file_hashes.h"
#include "engine/model_family.h"
#include "engine/host_models.h"
#include "engine/model_inspect.h"
#include "engine/model_name.h"
#include "engine/model_shape.h"
#include "engine/model_speed.h"
#include "engine/model_use.h"
#include "engine/model_weights.h"
#include "engine/node_type.h"
#include "engine/sandbox.h"
#include "engine/templates.h"
#include "workflow/model_downloads.h"
#include "workflow/workflows.h"

namespace fugue {

namespace {

QCollator nameOrder() {
    QCollator collator;
    collator.setCaseSensitivity(Qt::CaseInsensitive);
    collator.setNumericMode(true);
    return collator;
}

// What a person starts from comes first; the types not named here follow, by name.
int typeRank(const QString &type) {
    static const QStringList order{QStringLiteral("fugue/diffusion-model"), QStringLiteral("fugue/model"), QStringLiteral("fugue/text-encoder"),
                                   QStringLiteral("fugue/clip-vision"),     QStringLiteral("fugue/vae"),   QStringLiteral("fugue/lora")};
    const qsizetype at = order.indexOf(type);
    return at < 0 ? int(order.size()) : int(at);
}

// A model's identity among the templates' handles.
QString handleKey(const QJsonObject &handle) {
    return handle.value(QStringLiteral("resource")).toString() + QLatin1Char('\n') + handle.value(QStringLiteral("hash")).toString() +
           QLatin1Char('\n') + handle.value(QStringLiteral("name")).toString();
}

void addTitle(QStringList &titles, const QString &title) {
    if (!titles.contains(title))
        titles << title;
}

// The file's part of a picker row (modelRow): its label, family and marks.
void takeRow(BrowserFile &file, const QVariantMap &row) {
    file.title = sandbox::printable(row.value("title").toString());
    file.fullName = sandbox::printable(file.model.name);
    file.format = row.value("format").toString();
    file.family = sandbox::printable(row.value("family").toString());
    file.recommended = row.value("recommended").toBool();
    file.why = row.value("recommendedWhy").toString();
    file.note = row.value("engineNote").toString();
}

// What is said when a file that does not run is put somewhere: it is taken, as in the picker.
QString warningOf(const BrowserFile &file) {
    return file.note.isEmpty() ? QString() : QStringLiteral("%1: %2").arg(file.title, file.note);
}

} // namespace

void markFiles(QList<BrowserFile> &files, const QHash<QString, ModelMark> &marks) {
    QVariantList rows;
    rows.reserve(files.size());
    for (const BrowserFile &file : std::as_const(files))
        rows.append(modelRow(file.model, file.type, marks));
    keepCollidingExtensions(rows);
    for (qsizetype i = 0; i < files.size(); ++i)
        takeRow(files[i], rows.at(i).toMap());
}

QList<BrowserFile> scanModels(BrowserScan &scan, const QHash<QString, ModelMark> &marks, const std::function<bool()> &stop) {
    scan.library = scan.library.withRegistry(scan.types.get());
    scan.library.setStop(stop);
    scan.hashes = scan.hashStore.isEmpty() ? std::make_shared<FileHashes>(FileHashes::defaultPath()) : std::make_shared<FileHashes>(scan.hashStore);
    scan.hashes->setOnePass(true); // a folder's files are asked about for every model of every template
    scan.absent.clear();

    QList<const DeclaredPortType *> types;
    for (const DeclaredPortType *type : scan.types->portTypes())
        if (type->kind == PortKind::Resource)
            types << type;
    const QCollator order = nameOrder();
    std::stable_sort(types.begin(), types.end(), [&](const DeclaredPortType *a, const DeclaredPortType *b) {
        const int ra = typeRank(a->type.toString()), rb = typeRank(b->type.toString());
        return ra != rb ? ra < rb : order.compare(a->name, b->name) < 0;
    });

    // A host names a file's folder as ComfyUI's layout does, or as one of this library's roots does: both say its type. No folder is read.
    scan.typesOfFolder.clear();
    for (const DeclaredPortType *type : std::as_const(types)) {
        QStringList names{scan.library.layoutFolderName(type->type)};
        for (const QString &folder : scan.library.folders(type->type))
            names << QFileInfo(folder).fileName();
        for (const QString &name : std::as_const(names))
            if (!name.isEmpty() && !scan.typesOfFolder[name].contains(type->type.toString()))
                scan.typesOfFolder[name] << type->type.toString();
    }

    QList<BrowserFile> files;
    for (const DeclaredPortType *type : std::as_const(types)) {
        if (stop && stop())
            return {};
        QList<BrowserFile> ofType;
        for (const ListedModel &model : listDiskModels(scan.library, type->type, *scan.hashes)) {
            BrowserFile file;
            file.model = model;
            file.type = type->type.toString();
            file.kind = sandbox::printable(resourceKindLabel(*scan.types, file.type));
            ofType.append(file);
        }
        markFiles(ofType, marks);
        std::stable_sort(ofType.begin(), ofType.end(), [&](const BrowserFile &a, const BrowserFile &b) { return order.compare(a.title, b.title) < 0; });
        files += ofType;
    }

    QHash<QString, qsizetype> byKey;
    for (qsizetype i = 0; i < files.size(); ++i)
        byKey.insert(files.at(i).key(), i);
    // Each model is asked for once, however many templates name it.
    QList<std::pair<QJsonObject, QStringList>> named;
    QHash<QString, qsizetype> seen;
    for (const TemplateModels &each : std::as_const(scan.templates))
        for (const QJsonObject &handle : each.handles) {
            const QString key = handleKey(handle);
            if (!seen.contains(key)) {
                seen.insert(key, named.size());
                named.append({handle, {}});
            }
            addTitle(named[seen.value(key)].second, sandbox::printable(each.title));
        }
    for (const auto &[handle, titles] : std::as_const(named)) {
        if (stop && stop())
            return {};
        const Result<QString> found = scan.library.resolve(handle, *scan.hashes, ModelLibrary::Hashing::RememberedOnly);
        if (!found) {
            scan.absent.append({handle, titles});
            continue;
        }
        const qsizetype at = byKey.value(handle.value(QStringLiteral("resource")).toString() + QLatin1Char('\n') + found.value(), -1);
        if (at >= 0)
            for (const QString &title : titles)
                addTitle(files[at].templates, title);
    }
    for (BrowserFile &file : files)
        std::sort(file.templates.begin(), file.templates.end(), order);
    return files;
}

QHash<QString, QStringList> standIns(const BrowserScan &scan, const RecommendContext &context, ModelShapes &shapes,
                                     const std::function<bool()> &stop) {
    QHash<QString, QStringList> found;
    for (const auto &[handle, titles] : scan.absent) {
        if (stop && stop())
            return {};
        if (const std::optional<OnDiskMatch> match = findOnDisk(handle, scan.library, context, shapes)) {
            QStringList &here = found[match->resource + QLatin1Char('\n') + match->path];
            for (const QString &title : titles)
                addTitle(here, title);
        }
    }
    for (QStringList &titles : found)
        std::sort(titles.begin(), titles.end(), nameOrder());
    return found;
}

QString computerPlace() { return QStringLiteral("computer"); }
QString hostPlace(const QString &host) { return QStringLiteral("host:") + host; }

bool atPlace(const BrowserFile &file, const QString &place) {
    if (place.isEmpty())
        return true;
    if (place == computerPlace())
        return file.local;
    return std::any_of(file.at.begin(), file.at.end(), [&](const ModelAt &at) { return !at.host.isEmpty() && hostPlace(at.host) == place; });
}

namespace {
// "this computer, gx10 (same hash), RunPod (by name, offline, its list of 1 Dec)".
QString placesLine(const QList<ModelAt> &at) {
    QStringList parts;
    for (const ModelAt &each : at)
        parts << sandbox::printable(placeText(each));
    return parts.join(QStringLiteral(", "));
}
} // namespace

std::vector<BrowserRow> browserRows(const QList<BrowserFile> &files, const QString &query, const QSet<QString> &closed, const QString &place) {
    const QStringList words = query.split(QChar::Space, Qt::SkipEmptyParts);
    const auto matches = [&words](const BrowserFile &file) {
        return std::all_of(words.begin(), words.end(), [&](const QString &word) {
            const auto has = [&word](const QString &text) { return text.contains(word, Qt::CaseInsensitive); };
            return has(file.fullName) || has(file.family) || has(file.kind) || has(file.format) ||
                   std::any_of(file.templates.begin(), file.templates.end(), has) || std::any_of(file.standsIn.begin(), file.standsIn.end(), has);
        });
    };
    struct Group {
        QString key, label;
        bool family = false;
        qint64 bytes = 0;
        std::vector<int> files;
    };
    std::vector<Group> groups;
    QHash<QString, size_t> at;
    for (qsizetype i = 0; i < files.size(); ++i) {
        const BrowserFile &file = files.at(i);
        if (!atPlace(file, place) || (!words.isEmpty() && !matches(file)))
            continue;
        const bool family = !file.family.isEmpty();
        const QString key = family ? QStringLiteral("family:") + file.family : QStringLiteral("kind:") + file.type;
        if (!at.contains(key)) {
            at.insert(key, groups.size());
            groups.push_back({key, family ? file.family : file.kind, family, 0, {}});
        }
        Group &group = groups[at.value(key)];
        group.bytes += file.model.size;
        group.files.push_back(int(i));
    }
    // The families by name; the files of none stay in the files' order, by kind.
    const QCollator order = nameOrder();
    std::stable_sort(groups.begin(), groups.end(), [&](const Group &a, const Group &b) {
        if (a.family != b.family)
            return a.family;
        return a.family && order.compare(a.label, b.label) < 0;
    });
    std::vector<BrowserRow> rows;
    for (const Group &group : groups) {
        BrowserRow heading;
        heading.group = true;
        heading.key = group.key;
        heading.label = group.label;
        heading.detail = QStringLiteral("%1 · %2").arg(QString::number(group.files.size()), ModelDownloads::sizeText(group.bytes));
        heading.open = !words.isEmpty() || !closed.contains(group.key);
        rows.push_back(heading);
        if (!heading.open)
            continue;
        for (const int index : group.files) {
            const BrowserFile &file = files.at(index);
            BrowserRow row;
            row.key = file.key();
            row.label = file.title;
            QStringList parts;
            if (group.family) // a kind's own group says it once
                parts << file.kind;
            if (const qsizetype used = file.templates.size() + file.standsIn.size(); used > 0)
                parts << ModelBrowser::tr("%n templates", nullptr, int(used));
            if (!file.format.isEmpty()) // last: a narrow panel cuts it first
                parts << file.format;
            row.size = ModelDownloads::sizeText(file.model.size);
            row.detail = parts.join(QStringLiteral(" · "));
            row.file = index;
            if (!file.local) {
                row.local = false;
                row.dim = std::all_of(file.at.begin(), file.at.end(), [](const ModelAt &at) { return at.off; });
                row.where = ModelBrowser::tr("Not on this computer, so it can't be dragged into a loader. On: %1").arg(placesLine(file.at));
            }
            rows.push_back(row);
        }
    }
    return rows;
}

// --- the loader -------------------------------------------------------------------

QString inputForFile(const QStringList &inputs, const PortType &type, const QString &fileName) {
    const QStringList words = modelNameWords(fileName);
    const QStringList own = type.id.section(QLatin1Char('/'), -1).split(QLatin1Char('-'));
    QString best = inputs.value(0);
    qsizetype most = 0;
    for (const QString &input : inputs) {
        QStringList says = input.split(QLatin1Char('_'), Qt::SkipEmptyParts);
        for (const QString &word : own)
            says.removeAll(word);
        if (says.size() > most && std::all_of(says.begin(), says.end(), [&](const QString &word) { return words.contains(word); })) {
            best = input;
            most = says.size();
        }
    }
    return best;
}

std::optional<FileLoader> loaderFor(const Registry &registry, const PortType &type, const QString &fileName) {
    const NodeType *best = nullptr;
    QStringList bestInputs;
    std::tuple<qsizetype, bool, bool, qsizetype, QString> bestRank;
    for (const NodeType *node : registry.nodeTypes()) {
        if (node->runtime.value(QLatin1String("kind")).toString() == QLatin1String("group"))
            continue;
        QStringList inputs; // of this type
        qsizetype required = 0, requiredHere = 0;
        bool loader = true;
        for (const InputSpec &input : node->inputs) {
            const bool here = input.type.type.toString() == type.toString() && !input.type.list && !input.internal;
            if (here)
                inputs << input.name;
            if (input.required())
                ++(here ? requiredHere : required);
            loader = loader && registry.portKind(input.type.type) == PortKind::Resource && !input.type.list;
        }
        if (inputs.isEmpty())
            continue;
        // Of the inputs of this type one is set; the others that must be are left.
        const qsizetype left = required + std::max<qsizetype>(0, requiredHere - 1);
        const std::tuple rank{left, !loader, !node->id.startsWith(QLatin1String("fugue/")), node->inputs.size(), node->id};
        if (!best || rank < bestRank) {
            best = node;
            bestInputs = inputs;
            bestRank = rank;
        }
    }
    if (!best)
        return std::nullopt;
    return FileLoader{best->id, sandbox::printable(best->name), inputForFile(bestInputs, type, fileName)};
}

// --- the rows ---------------------------------------------------------------------

int BrowserRows::rowCount(const QModelIndex &parent) const { return parent.isValid() ? 0 : int(m_rows.size()); }

QVariant BrowserRows::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= int(m_rows.size()))
        return {};
    const BrowserRow &row = m_rows[size_t(index.row())];
    switch (role) {
    case Group:
        return row.group;
    case Key:
        return row.key;
    case Label:
        return row.label;
    case Detail:
        return row.detail;
    case Size:
        return row.size;
    case Open:
        return row.open;
    case Recommended:
        return row.file >= 0 && m_files.at(row.file).recommended;
    case FullName:
        return row.file >= 0 ? m_files.at(row.file).fullName : row.label;
    case Local:
        return row.local;
    case Dim:
        return row.dim;
    case Where:
        return row.where;
    }
    return {};
}

QHash<int, QByteArray> BrowserRows::roleNames() const {
    return {{Group, "group"}, {Key, "key"}, {Label, "label"}, {Detail, "detail"}, {Size, "size"}, {Open, "open"}, {Recommended, "recommended"}, {FullName, "fullName"},
            {Local, "local"}, {Dim, "dim"}, {Where, "where"}};
}

void BrowserRows::set(std::vector<BrowserRow> rows, const QList<BrowserFile> &files) {
    // What is the same at both ends stays; what is between goes, and the new comes.
    size_t head = 0;
    while (head < m_rows.size() && head < rows.size() && m_rows[head].key == rows[head].key)
        ++head;
    size_t tail = 0;
    while (tail < m_rows.size() - head && tail < rows.size() - head && m_rows[m_rows.size() - 1 - tail].key == rows[rows.size() - 1 - tail].key)
        ++tail;
    const size_t oldMiddle = m_rows.size() - head - tail, newMiddle = rows.size() - head - tail;
    if (oldMiddle > 0) {
        beginRemoveRows({}, int(head), int(head + oldMiddle - 1));
        m_rows.erase(m_rows.begin() + qsizetype(head), m_rows.begin() + qsizetype(head + oldMiddle));
        // The indexes the rows hold are of the files until now: both are replaced together below.
        endRemoveRows();
    }
    if (newMiddle > 0) {
        beginInsertRows({}, int(head), int(head + newMiddle - 1));
        m_files = files;
        m_rows = std::move(rows);
        endInsertRows();
    } else {
        m_files = files;
        m_rows = std::move(rows);
    }
    if (!m_rows.empty())
        emit dataChanged(index(0), index(int(m_rows.size()) - 1));
}

// --- the browser ------------------------------------------------------------------

ModelBrowser::ModelBrowser(const Registry *registry, CanvasModel *canvas, QObject *parent)
    : QObject(parent), m_registry(registry), m_canvas(canvas) {
    m_soon.setSingleShot(true);
    m_soon.setInterval(300); // a burst of changes is one read
    connect(&m_soon, &QTimer::timeout, this, &ModelBrowser::startScan);
}

ModelBrowser::~ModelBrowser() {
    if (m_cancel)
        m_cancel->store(true);
}

void ModelBrowser::follow(Workflows *workflows) {
    m_workflows = workflows;
    m_templates = [workflows] {
        QList<TemplateModels> out;
        for (const Template &each : workflows->cachedTemplateList()) {
            TemplateModels models{each.app ? each.app->title : each.title, {}};
            for (const QJsonValue value : each.models)
                models.handles.append(value.toObject());
            out.append(models);
        }
        return out;
    };
    connect(workflows, &Workflows::templatesChanged, this, &ModelBrowser::changed); // the model folders too
    connect(workflows, &Workflows::templateCardsChanged, this, &ModelBrowser::changed);
    connect(workflows->downloads(), &ModelDownloads::finished, this, &ModelBrowser::changed);
}

void ModelBrowser::setQuery(const QString &query) {
    if (query == m_query)
        return;
    m_query = query;
    emit queryChanged();
    rebuild();
}

void ModelBrowser::setActive(bool active) {
    m_active = active;
    if (!active) {
        m_soon.stop();
        return;
    }
    if (m_workflows && !m_workflows->templatesKnown())
        m_workflows->refreshTemplates(); // its cards come with templateCardsChanged
    startScan();
    askHosts();
}

void ModelBrowser::refresh() {
    if (m_workflows)
        m_workflows->refreshTemplates();
    startScan();
    askHosts(); // the hosts' own rule: one whose list is older than a few minutes
}

// The hosts: the instances now, their kept lists read (asking nobody), and those whose list is stale asked in the background. The answer
// of a host is one more merge of lists already in memory: no folder is read again and nothing is hashed.
void ModelBrowser::readHosts() {
    QList<ProviderInstance> all;
    if (m_hosts) {
        all = m_hosts();
    } else if (const Result<QList<ProviderInstance>> loaded = loadProviderInstances(providersPath()); loaded.ok()) {
        all = loaded.value();
    }
    m_instances.clear();
    for (const ProviderInstance &instance : std::as_const(all)) {
        // A RunPod instance with no pod up is no host, and its last report is still the list of its place.
        if (instance.enabled && (isPairedHelper(instance) || instance.type == QLatin1String("runpod")))
            m_instances.append(instance);
    }
}

void ModelBrowser::askHosts() {
    if (!m_active)
        return;
    readHosts();
    HostModelCache &cache = m_cache ? *m_cache : HostModelCache::shared();
    QPointer<ModelBrowser> self(this);
    cache.refreshStale(m_instances, HostModelCache::kTtlSeconds,
                       [self](const HostModelList &) {
                           if (!self || !self->m_active)
                               return;
                           self->applyPlaces();
                           self->rebuild();
                       },
                       m_make);
}

void ModelBrowser::changed() {
    if (m_active && !m_soon.isActive())
        m_soon.start();
}

void ModelBrowser::startScan() {
    if (m_scanning) {
        m_again = true; // the scan may have passed what changed: it ends, then another
        return;
    }
    m_scanning = true;
    emit scanningChanged();
    if (m_cancel)
        m_cancel->store(true); // the marks of the scan before
    m_cancel = std::make_shared<std::atomic_bool>(false);

    BrowserScan scan;
    scan.library = m_library ? *m_library : ModelLibrary::current(m_registry);
    // A worker reads its own copy of the port types: the registry is filled again when packs change.
    const auto types = std::make_shared<Registry>();
    for (const DeclaredPortType *type : m_registry->portTypes())
        types->add(*type);
    scan.types = types;
    scan.hashStore = m_hashStore;
    if (m_templates)
        scan.templates = m_templates();
    const int generation = ++m_scan;
    const std::shared_ptr<std::atomic_bool> stopped = m_work.stopFlag(), cancel = m_cancel;
    m_work.read(this, [this, scan, generation, stopped, cancel, marks = m_marks]() mutable -> std::function<void()> {
        QList<BrowserFile> files = scanModels(scan, marks, [stopped, cancel] { return stopped->load() || cancel->load(); });
        return [this, scan, files, generation] { scanned(scan, files, generation); };
    });
}

void ModelBrowser::scanned(const BrowserScan &scan, QList<BrowserFile> files, int generation) {
    if (generation != m_scan)
        return;
    m_typesOfFolder = scan.typesOfFolder;
    QHash<QString, QString> notes;
    for (const BrowserFile &file : std::as_const(m_files))
        notes.insert(file.key(), file.note);
    m_files = std::move(files);
    for (BrowserFile &file : m_files) { // as known before, until the read below says
        file.standsIn = m_standsIn.value(file.key());
        if (file.note.isEmpty())
            file.note = notes.value(file.key());
    }
    m_scanning = false;
    m_known = true;
    applyPlaces();
    rebuild();
    emit scanningChanged();
    if (std::exchange(m_again, false)) {
        startScan();
        return;
    }
    mark(scan, generation);
}

void ModelBrowser::mark(const BrowserScan &scan, int generation) {
    const std::shared_ptr<std::atomic_bool> stopped = m_work.stopFlag(), cancel = m_cancel;
    const auto stop = [stopped, cancel] { return stopped->load() || cancel->load(); };
    QMap<QString, QList<BrowserFile>> byType;
    for (const BrowserFile &file : std::as_const(m_files))
        byType[file.type].append(file);
    for (auto it = byType.cbegin(); it != byType.cend(); ++it) {
        m_work.read(this, [this, type = it.key(), files = it.value(), stop, generation]() mutable -> std::function<void()> {
            QList<MarkedFile> asked;
            for (const BrowserFile &file : std::as_const(files))
                asked.append({file.model.path, file.model.size});
            const ModelSpeeds speeds;
            const QHash<QString, ModelMark> marks = markModels(type, asked, RecommendContext{localComputeDevice(), 0, &speeds},
                                                               ModelShapes::shared(), &ModelInspector::shared(), stop);
            if (stop())
                return {};
            markFiles(files, marks);
            for (BrowserFile &file : files) {
                // What the engine cannot load, for the headers read above or by a picker; none is read for this.
                std::optional<ModelShape> shape;
                if (ModelShapes::shared().known(file.model.path, &shape) && shape && !shape->unloadable.isEmpty())
                    file.note = tr("Can't load: %1").arg(shape->unloadable);
            }
            return [this, files, marks, generation] {
                if (generation != m_scan)
                    return;
                QHash<QString, const BrowserFile *> marked;
                for (const BrowserFile &file : files) {
                    marked.insert(file.key(), &file);
                    m_marks.remove(file.model.path);
                }
                m_marks.insert(marks);
                for (BrowserFile &file : m_files)
                    if (const BrowserFile *now = marked.value(file.key())) {
                        file.family = now->family;
                        file.recommended = now->recommended;
                        file.why = now->why;
                        file.note = now->note;
                    }
                rebuild();
            };
        });
    }
    if (scan.absent.isEmpty() && m_standsIn.isEmpty())
        return;
    m_work.read(this, [this, scan, stop, generation]() -> std::function<void()> {
        const ModelSpeeds speeds;
        const QHash<QString, QStringList> found = standIns(scan, RecommendContext{localComputeDevice(), 0, &speeds}, ModelShapes::shared(), stop);
        if (stop())
            return {};
        return [this, found, generation] {
            if (generation != m_scan)
                return;
            m_standsIn = found;
            for (BrowserFile &file : m_files)
                file.standsIn = found.value(file.key());
            rebuild();
        };
    });
}

QList<BrowserFile> ModelBrowser::everything() const { return m_hostOnly.isEmpty() ? m_files : m_files + m_hostOnly; }

QString ModelBrowser::effectivePlace() const {
    // The choice is kept; it counts while the chips are there to show it.
    return m_chips.isEmpty() ? QString() : m_place;
}

void ModelBrowser::rebuild() {
    const QList<BrowserFile> all = everything();
    m_rows.set(browserRows(all, m_query, m_closed, effectivePlace()), all);
    ++m_revision;
    emit filesChanged();
}

void ModelBrowser::setPlace(const QString &place) {
    if (place == m_place)
        return;
    m_place = place;
    emit placeChanged();
    rebuild();
}

// Merges the files of this computer with the hosts' kept lists (placeModels): no file is read and no host asked. Cheap enough to run for
// each answer of a host (about a millisecond for a thousand local files and a thousand more on hosts).
void ModelBrowser::applyPlaces() {
    HostModelCache &cache = m_cache ? *m_cache : HostModelCache::shared();
    QList<HostPlace> hosts;
    for (const ProviderInstance &instance : std::as_const(m_instances))
        hosts.append(hostPlaceOf(instance, cache.lastKept(instance), m_typesOfFolder, !isPairedHelper(instance)));
    QList<PlaceFile> local;
    local.reserve(m_files.size());
    for (const BrowserFile &file : std::as_const(m_files))
        local.append({file.type, file.model.name, file.model.size, file.model.handle.value(QStringLiteral("hash")).toString(), {}});
    const bool any = std::any_of(hosts.begin(), hosts.end(), [](const HostPlace &host) { return !host.files.isEmpty(); });
    const PlacedModels placed = any ? placeModels(local, hosts) : PlacedModels{};
    for (qsizetype i = 0; i < m_files.size(); ++i)
        m_files[i].at = any ? placed.local.at(i) : QList<ModelAt>{};

    m_hostOnly.clear();
    for (const HostOnlyFile &only : placed.hostOnly) {
        BrowserFile file;
        file.local = false;
        file.type = only.file.type;
        file.kind = sandbox::printable(resourceKindLabel(*m_registry, file.type));
        file.at = only.at;
        ListedModel &model = file.model;
        model.name = only.file.name;
        model.size = only.file.size;
        model.handle = diskHandle(file.type, only.file.name, only.file.hash);
        model.status = QStringLiteral("ready");
        model.remote = true;
        model.host = model.provider = only.at.value(0).host;
        // The family as the pickers name a host's file: the table's, else what the host says.
        model.family = modelFamily(familyKindOf(file.type), QFileInfo(model.name).fileName());
        if (model.family.isEmpty() && !only.file.family.isEmpty())
            model.family = engineFamilyName(only.file.family);
        m_hostOnly.append(file);
    }
    if (!m_hostOnly.isEmpty()) {
        markFiles(m_hostOnly, {});
        const QCollator order = nameOrder();
        std::stable_sort(m_hostOnly.begin(), m_hostOnly.end(), [&](const BrowserFile &a, const BrowserFile &b) {
            const int ra = typeRank(a.type), rb = typeRank(b.type);
            return ra != rb ? ra < rb : order.compare(a.title, b.title) < 0;
        });
    }

    // The chips: every host with a file, in the user's order; none while no host has one (the panel is as it was).
    QVariantList chips;
    if (any) {
        qsizetype here = 0;
        QHash<QString, int> counts;
        const auto count = [&](const QList<BrowserFile> &files) {
            for (const BrowserFile &file : files) {
                here += file.local ? 1 : 0;
                for (const ModelAt &at : file.at)
                    if (!at.host.isEmpty())
                        ++counts[at.host];
            }
        };
        count(m_files);
        count(m_hostOnly);
        chips.append(QVariantMap{{"id", QString()}, {"label", tr("All")}, {"count", int(m_files.size() + m_hostOnly.size())}, {"off", false},
                                 {"tip", tr("Every model: here and on the hosts")}});
        chips.append(QVariantMap{{"id", computerPlace()}, {"label", tr("This computer")}, {"count", int(here)}, {"off", false},
                                 {"tip", tr("The model files in this computer's folders")}});
        for (const HostPlace &host : std::as_const(hosts)) {
            if (counts.value(host.name) <= 0)
                continue;
            const QString name = sandbox::printable(host.name);
            const QString kind = host.kind == PlaceKind::Ssh ? tr("SSH host") : host.kind == PlaceKind::RunPod ? tr("RunPod") : tr("paired helper");
            const QString date = host.fetchedAt.isValid() ? QLocale().toString(host.fetchedAt.toLocalTime(), QLocale::ShortFormat) : QString();
            const QString tip = host.off ? tr("%1 (%2) is offline. Its list of %3 is shown.").arg(name, kind, date)
                                         : tr("The model files on %1 (%2), as its list of %3 says").arg(name, kind, date);
            chips.append(QVariantMap{{"id", hostPlace(host.name)}, {"label", name}, {"count", counts.value(host.name)}, {"off", host.off}, {"tip", tip}});
        }
    }
    const bool changed = chips != m_chips;
    m_chips = chips;
    if (!m_place.isEmpty() && !chips.isEmpty()) {
        const bool known = std::any_of(chips.begin(), chips.end(), [&](const QVariant &chip) { return chip.toMap().value("id").toString() == m_place; });
        if (!known) { // a host gone from the providers: the choice goes with it
            m_place.clear();
            emit placeChanged();
        }
    }
    if (changed)
        emit placesChanged();
}

QString ModelBrowser::summary() const {
    const QString place = effectivePlace();
    qint64 bytes = 0;
    QSet<QString> paths; // a file of two types is on the disk once
    if (place.isEmpty() || place == computerPlace())
        for (const BrowserFile &file : m_files)
            if (!paths.contains(file.model.path)) {
                paths.insert(file.model.path);
                bytes += file.model.size;
            }
    int count = int(paths.size());
    // A host's chip counts that host's files, each with its size there.
    if (!place.isEmpty() && place != computerPlace()) {
        const QString host = place.mid(5);
        for (const QList<BrowserFile> *files : {&m_files, &m_hostOnly})
            for (const BrowserFile &file : *files)
                for (const ModelAt &at : file.at)
                    if (at.host == host) {
                        ++count;
                        bytes += at.size;
                    }
        return count == 0 ? QString() : tr("%n files", nullptr, count) + QStringLiteral(" · ") + ModelDownloads::sizeText(bytes);
    }
    QString text = count == 0 ? QString() : tr("%n files", nullptr, count) + QStringLiteral(" · ") + ModelDownloads::sizeText(bytes);
    if (place.isEmpty() && !m_hostOnly.isEmpty())
        text += (text.isEmpty() ? QString() : QStringLiteral(" · ")) + tr("%n only on hosts", nullptr, int(m_hostOnly.size()));
    return text;
}

QString ModelBrowser::emptyText() const {
    if (!m_rows.rows().empty())
        return {};
    if (!m_known)
        return tr("Reading the model folders…");
    if (m_files.isEmpty() && m_hostOnly.isEmpty())
        return tr("No model files found in the model folders.");
    if (m_query.trimmed().isEmpty()) {
        const QString place = effectivePlace();
        if (place == computerPlace())
            return tr("No model files found in the model folders.");
        return tr("Nothing listed at this place.");
    }
    return tr("No model matches “%1”.").arg(m_query);
}

void ModelBrowser::toggle(const QString &group) {
    if (!m_query.trimmed().isEmpty())
        return;
    if (!m_closed.remove(group))
        m_closed.insert(group);
    rebuild();
}

int ModelBrowser::indexOf(const QString &key) const {
    const std::vector<BrowserRow> &rows = m_rows.rows();
    const auto found = std::find_if(rows.begin(), rows.end(), [&key](const BrowserRow &row) { return row.key == key; });
    return found == rows.end() ? -1 : int(found - rows.begin());
}

QVariantMap ModelBrowser::rowAt(int index) const {
    if (index < 0 || index >= int(m_rows.rows().size()))
        return {};
    const BrowserRow &row = m_rows.rows()[size_t(index)];
    return {{"group", row.group}, {"key", row.key}, {"open", row.open}, {"local", row.local}};
}

int ModelBrowser::firstFile() const {
    const std::vector<BrowserRow> &rows = m_rows.rows();
    const auto found = std::find_if(rows.begin(), rows.end(), [](const BrowserRow &row) { return !row.group; });
    return found == rows.end() ? -1 : int(found - rows.begin());
}

const BrowserFile *ModelBrowser::find(const QString &key) const {
    for (const QList<BrowserFile> *files : {&m_files, &m_hostOnly}) {
        const auto found = std::find_if(files->begin(), files->end(), [&key](const BrowserFile &file) { return file.key() == key; });
        if (found != files->end())
            return &*found;
    }
    return nullptr;
}

// Why a file that only hosts have takes no loader, with where it is.
QString ModelBrowser::notHereText(const BrowserFile &file) const {
    return tr("%1 is not on this computer, so no loader can take it. On: %2").arg(file.title, placesLine(file.at));
}

QVariantMap ModelBrowser::details(const QString &key) const {
    const BrowserFile *file = find(key);
    if (!file)
        return {};
    const std::optional<PortType> type = PortType::parse(file->type);
    const std::optional<FileLoader> loader = type && file->local ? loaderFor(*m_registry, *type, file->model.name) : std::nullopt;
    // Where it is and how it was told (#848): only once a host has files, else the panel says what it said before.
    QString on, matched;
    if (!file->at.isEmpty()) {
        on = tr("On: %1").arg(placesLine(file->at));
        const auto has = [&](ModelAt::State state) {
            return std::any_of(file->at.begin(), file->at.end(), [state](const ModelAt &at) { return at.state == state; });
        };
        if (has(ModelAt::Name) || has(ModelAt::Unverified))
            matched = tr("Matched by name, and by size where both are known. Nothing was hashed for this.");
        else if (has(ModelAt::Hash))
            matched = tr("Matched by hash: the same file.");
    }
    return {{"title", file->title},
            {"fullName", file->fullName},
            {"path", file->model.path},
            {"folder", file->local ? sandbox::printable(QFileInfo(file->model.path).absolutePath()) : QString()},
            {"local", file->local},
            {"on", on},
            {"matched", matched},
            {"notHere", file->local ? QString() : tr("Not on this computer, so no loader can take it.")},
            {"size", ModelDownloads::sizeText(file->model.size)},
            {"kind", file->kind},
            {"family", file->family},
            {"recommended", file->recommended},
            {"why", file->why},
            {"note", file->note},
            {"loader", loader ? loader->name : QString()},
            {"templates", file->templates},
            {"standsIn", file->standsIn}};
}

QString ModelBrowser::add(const QString &key, qreal x, qreal y) {
    bool done = false;
    return add(key, x, y, &done);
}

QString ModelBrowser::add(const QString &key, qreal x, qreal y, bool *done) {
    const BrowserFile *found = find(key);
    if (!found)
        return tr("This file is not in the model library any more.");
    const BrowserFile file = *found; // a copy: the add makes nodes, and what follows an edit may read the library again
    if (!file.local)
        return notHereText(file);
    const std::optional<PortType> type = PortType::parse(file.type);
    const std::optional<FileLoader> loader = type ? loaderFor(*m_registry, *type, file.model.name) : std::nullopt;
    if (!loader)
        return tr("No installed node takes %1 files.").arg(file.kind);
    if (!QFileInfo(file.model.path).isFile())
        return tr("%1 is not there any more.").arg(file.title);
    if (m_canvas->widgets()->addFileNode(loader->nodeType, loader->input, file.model, x, y).isEmpty())
        return tr("%1 could not be added here.").arg(loader->name);
    *done = true;
    return warningOf(file);
}

ModelBrowser::Drop ModelBrowser::dropFor(const BrowserFile &file, qreal x, qreal y) const {
    if (!file.local)
        return {Drop::Refuse, {}, {}, notHereText(file)};
    const QString node = m_canvas->nodeAt(x, y);
    const auto withNote = [&file](const QString &text) { return file.note.isEmpty() ? text : text + QStringLiteral(" · ") + file.note; };
    const std::optional<PortType> type = PortType::parse(file.type);
    if (node.isEmpty()) {
        const std::optional<FileLoader> loader = type ? loaderFor(*m_registry, *type, file.model.name) : std::nullopt;
        if (!loader)
            return {Drop::Refuse, {}, {}, tr("No installed node takes %1 files.").arg(file.kind)};
        return {Drop::Add, {}, {}, withNote(tr("Add %1").arg(loader->name))};
    }
    const QString name = m_canvas->nodeName(node);
    const QList<WidgetEdit::ModelInput> inputs = m_canvas->widgets()->modelInputs(node);
    const auto setOn = [&](const WidgetEdit::ModelInput &input) {
        const QString why = m_canvas->widgets()->fileRefusal(node, input.name, file.type, file.model);
        return why.isEmpty() ? Drop{Drop::Set, node, input.name, withNote(tr("Set %1 on %2").arg(input.label, name))} : Drop{Drop::Refuse, node, input.name, why};
    };
    // The row under the pointer when it is a model's; else the node's row that the file is for.
    const QString row = m_canvas->inputRowAt(x, y).value("input").toString();
    QStringList fitting;
    for (const WidgetEdit::ModelInput &input : inputs) {
        if (input.name == row)
            return setOn(input);
        if (input.type == file.type)
            fitting << input.name;
    }
    const QString best = type ? inputForFile(fitting, *type, file.model.name) : QString();
    for (const WidgetEdit::ModelInput &input : inputs)
        if (input.name == best)
            return setOn(input);
    return {Drop::Refuse, node, {}, tr("%1 has no row for %2 files.").arg(name, file.kind)};
}

QVariantMap ModelBrowser::dropAt(const QString &key, qreal x, qreal y) const {
    const BrowserFile *file = find(key);
    if (!file)
        return {};
    const Drop drop = dropFor(*file, x, y);
    return {{"does", drop.does == Drop::Add   ? QStringLiteral("add")
                     : drop.does == Drop::Set ? QStringLiteral("set")
                                              : QStringLiteral("refuse")},
            {"text", sandbox::printable(drop.text)}};
}

QString ModelBrowser::drop(const QString &key, qreal x, qreal y) {
    const BrowserFile *file = find(key);
    if (!file)
        return tr("This file is not in the model library any more.");
    const Drop drop = dropFor(*file, x, y);
    if (drop.does == Drop::Refuse)
        return sandbox::printable(drop.text);
    bool done = false;
    const QString say = drop.does == Drop::Add ? add(key, x, y, &done) : set(key, drop.node, drop.input, &done);
    if (done) {
        if (drop.does == Drop::Set)
            m_canvas->select({drop.node}); // an add selects its own
        emit placed();
    }
    return say;
}

QVariantList ModelBrowser::targets(const QString &key) const {
    const BrowserFile *file = find(key);
    const QStringList selected = m_canvas->selectedIds();
    QVariantList out;
    if (!file || !file->local || selected.size() != 1)
        return out;
    for (const WidgetEdit::ModelInput &input : m_canvas->widgets()->modelInputs(selected.first()))
        if (m_canvas->widgets()->fileRefusal(selected.first(), input.name, file->type, file->model).isEmpty())
            out.append(QVariantMap{{"node", selected.first()},
                                   {"input", input.name},
                                   {"text", tr("Set %1 on %2").arg(input.label, m_canvas->nodeName(selected.first()))}});
    return out;
}

QString ModelBrowser::set(const QString &key, const QString &node, const QString &input) {
    bool done = false;
    return set(key, node, input, &done);
}

QString ModelBrowser::set(const QString &key, const QString &node, const QString &input, bool *done) {
    const BrowserFile *file = find(key);
    if (!file)
        return tr("This file is not in the model library any more.");
    const BrowserFile chosen = *file; // a copy: what follows an edit may read the library again
    if (!chosen.local)
        return notHereText(chosen);
    const QString problem = m_canvas->widgets()->setListedFile(node, input, chosen.model);
    *done = problem.isEmpty();
    return *done ? warningOf(chosen) : sandbox::printable(problem);
}

} // namespace fugue
