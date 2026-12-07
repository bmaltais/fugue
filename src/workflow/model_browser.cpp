#include "workflow/model_browser.h"

#include <QCollator>
#include <QCoreApplication>
#include <QFileInfo>
#include <QLocale>
#include <QMap>
#include <QPointer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QStandardPaths>
#include <QTimer>

#include <algorithm>
#include <limits>
#include <memory>
#include <tuple>
#include <utility>

#include "canvas/canvas_model.h"
#include "engine/file_hashes.h"
#include "engine/helper_update.h"
#include "engine/model_family.h"
#include "engine/host_models.h"
#include "engine/model_inspect.h"
#include "engine/model_name.h"
#include "engine/model_shape.h"
#include "engine/model_speed.h"
#include "engine/model_use.h"
#include "engine/model_weights.h"
#include "engine/node_type.h"
#include "engine/project.h"
#include "engine/sandbox.h"
#include "engine/ssh_session.h"
#include "engine/templates.h"
#include "workflow/model_downloads.h"
#include "workflow/workflows.h"

namespace fugue {

namespace {

constexpr int kMountLimitMs = 20000; // gio mount that has not answered by then (a host that is down, ssh waiting on a question) is stopped

// The ssh destination the file manager reaches a host at (sftp://): an SSH host's own, the host `fugue pair` set the helper up on, or a
// hand-made helper entry's "ssh". Empty when none is known, or it is no destination ssh takes (it could be read as an option).
QString sshReachOf(const ProviderInstance &instance) {
    QString destination;
    if (instance.type == QLatin1String("ssh"))
        destination = sshDestinationOf(instance.address);
    else if (const std::optional<ManagedHost> managed = managedHost(instance))
        destination = managed->host;
    else if (instance.type == QLatin1String("fugue-helper"))
        destination = instance.settings.value(QStringLiteral("ssh")).toString().trimmed();
    return validSshDestination(destination) ? destination : QString();
}

// What one run of gio came to: it ended well, it ended badly, or it did not end in time. `said` is what it wrote to stderr, last line first.
struct GioResult {
    bool ok = false;
    bool timedOut = false;
    QString said;
};

void runGio(const QString &gio, const QStringList &arguments, int limitMs, std::function<void(const GioResult &)> done) {
    auto *process = new QProcess;
    process->setProgram(gio);
    process->setArguments(arguments);
    process->setStandardInputFile(QProcess::nullDevice()); // a password asked for fails, never waits
    // No terminal to ask on either: a Fugue started from one would have gio and ssh ask there.
    process->setUnixProcessParameters(QProcess::UnixProcessFlag::CreateNewSession);
    // gio's own words come in English, so the login failures below are told by them whatever the desktop's language (what gvfs's
    // daemon says in its own is shown as it is).
    // gio and the file manager it opens are the person's: the ordinary session's environment (userEnvironment()), never a project's.
    QProcessEnvironment environment = userEnvironment();
    environment.insert(QStringLiteral("LC_ALL"), QStringLiteral("C"));
    environment.remove(QStringLiteral("LANGUAGE"));
    process->setProcessEnvironment(environment);
    auto ended = std::make_shared<bool>(false);
    const auto end = [process, ended, done](bool ok, bool timedOut) {
        if (*ended)
            return;
        *ended = true;
        QStringList lines = QString::fromUtf8(process->readAllStandardError()).trimmed().split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        const QString said = lines.isEmpty() ? process->errorString() : lines.join(QLatin1Char(' '));
        process->deleteLater();
        done({ok, timedOut, sandbox::printable(said)});
    };
    QObject::connect(process, &QProcess::finished, process,
                     [end](int code, QProcess::ExitStatus status) { end(status == QProcess::NormalExit && code == 0, false); });
    QObject::connect(process, &QProcess::errorOccurred, process, [end](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            end(false, false);
    });
    QTimer::singleShot(limitMs, process, [process, end] {
        process->kill();
        end(false, true);
    });
    process->start();
}

// gio's say when ssh could not log in unasked: the host's key is not known or was refused, or it wants a password or a passphrase.
bool sshNeedsAnAnswer(const QString &said) {
    for (const char *word : {"host key", "permission denied", "password", "passphrase", "authentication", "publickey"})
        if (said.contains(QLatin1String(word), Qt::CaseInsensitive))
            return true;
    return false;
}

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

// A size as shown: nothing for one that is not known (a host's, or a file that says none).
QString sizeShown(qint64 bytes) { return bytes > 0 ? ModelDownloads::sizeText(bytes) : QString(); }
// A sum of sizes other machines say: it stays at the largest rather than overflow.
qint64 sumOf(qint64 a, qint64 b) { return a > std::numeric_limits<qint64>::max() - b ? std::numeric_limits<qint64>::max() : a + b; }

// What is said when a file that does not run is put somewhere: it is taken, as in the picker.
QString warningOf(const BrowserFile &file) {
    return file.note.isEmpty() ? QString() : QStringLiteral("%1: %2").arg(file.title, file.note);
}

} // namespace

// `gio mount` makes the host's sftp:// a place of the desktop (gvfs, with the person's ssh keys and config), then `gio open` gives the
// folder to the default file manager. The open runs whatever the mount said: a host that is mounted already fails the mount, in the
// words of the desktop's language, and the open is what decides. xdg-open would give an sftp:// address it has no handler for to the web
// browser, which is why there is no fallback to it (hostFolderOf says gio is missing).
void openFolderOverSftp(const QUrl &folder, int limitMs, std::function<void(const QString &)> failed) {
    const QString gio = QStandardPaths::findExecutable(QStringLiteral("gio"));
    const QString shown = folder.toDisplayString();
    if (gio.isEmpty()) {
        failed(QCoreApplication::translate("fugue::ModelBrowser", "Opening a folder on %1 needs gio (the glib2 package), which this computer does not have.").arg(shown));
        return;
    }
    QUrl server = folder;
    server.setPath(QStringLiteral("/"));
    runGio(gio, {QStringLiteral("mount"), server.toString(QUrl::FullyEncoded)}, limitMs, [=](const GioResult &mounted) {
        if (mounted.timedOut) {
            failed(QCoreApplication::translate("fugue::ModelBrowser", "%1 did not answer in time, so its folder was not opened.").arg(shown));
            return;
        }
        runGio(gio, {QStringLiteral("open"), folder.toString(QUrl::FullyEncoded)}, limitMs, [=](const GioResult &opened) {
            if (opened.ok)
                return;
            if (!mounted.ok && sshNeedsAnAnswer(mounted.said))
                failed(QCoreApplication::translate("fugue::ModelBrowser",
                                                   "ssh needs an answer that Fugue cannot give (a host key to accept, or a password). Run ssh %1 once in a terminal, then open the folder again.")
                           .arg(sandbox::printable(folder.authority())));
            else {
                const QString why = opened.timedOut ? QCoreApplication::translate("fugue::ModelBrowser", "no answer in time") : opened.said;
                failed(mounted.ok ? QCoreApplication::translate("fugue::ModelBrowser", "%1 could not be opened: %2").arg(shown, why)
                                  : QCoreApplication::translate("fugue::ModelBrowser", "%1 could not be opened: %2 (mounting it said: %3)").arg(shown, why, mounted.said));
            }
        });
    });
}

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

    scan.typesOfFolder.clear();
    for (const DeclaredPortType *type : std::as_const(types))
        for (const QString &name : scan.library.hostFolderNames(type->type))
            scan.typesOfFolder[name] << type->type.toString();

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
// Why no loader can take a file only hosts have.
QString absentLine(const BrowserFile &file) {
    return file.maybeHere ? ModelBrowser::tr("Not known to be on this computer (a file here has its name), so no loader can take it.")
                          : ModelBrowser::tr("Not on this computer, so no loader can take it.");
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
        group.bytes = sumOf(group.bytes, file.model.size);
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
        heading.detail = QString::number(group.files.size());
        if (group.bytes > 0)
            heading.detail += QStringLiteral(" · ") + sizeShown(group.bytes);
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
            row.size = sizeShown(file.model.size);
            row.detail = parts.join(QStringLiteral(" · "));
            row.file = index;
            if (!file.local) {
                row.local = false;
                row.dim = std::all_of(file.at.begin(), file.at.end(), [](const ModelAt &at) { return at.off; });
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
    case Where: // made only for the rows shown
        return row.local ? QString() : absentLine(m_files.at(row.file)) + QLatin1Char('\n') + ModelBrowser::tr("On: %1").arg(placesLine(m_files.at(row.file).at));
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

int PlaceChips::rowCount(const QModelIndex &parent) const { return parent.isValid() ? 0 : int(m_chips.size()); }

QVariant PlaceChips::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_chips.size())
        return {};
    const PlaceChip &chip = m_chips.at(index.row());
    switch (role) {
    case PlaceId:
        return chip.id;
    case Label:
        return chip.label;
    case Count:
        return chip.count;
    case Off:
        return chip.off;
    case Why:
        return chip.why;
    }
    return {};
}

QHash<int, QByteArray> PlaceChips::roleNames() const { return {{PlaceId, "placeId"}, {Label, "label"}, {Count, "count"}, {Off, "off"}, {Why, "why"}}; }

void PlaceChips::set(const QList<PlaceChip> &chips) {
    const auto at = [](const QList<PlaceChip> &list, const QString &id) {
        return std::find_if(list.begin(), list.end(), [&id](const PlaceChip &chip) { return chip.id == id; }) - list.begin();
    };
    for (qsizetype i = m_chips.size(); i-- > 0;)
        if (at(chips, m_chips.at(i).id) == chips.size()) {
            beginRemoveRows({}, int(i), int(i));
            m_chips.removeAt(i);
            endRemoveRows();
        }
    for (qsizetype i = 0; i < chips.size(); ++i) {
        const qsizetype from = at(m_chips, chips.at(i).id);
        if (from == m_chips.size()) {
            beginInsertRows({}, int(i), int(i));
            m_chips.insert(i, chips.at(i));
            endInsertRows();
        } else if (from != i) {
            beginMoveRows({}, int(from), int(from), {}, int(i)); // always from further on
            m_chips.move(from, i);
            endMoveRows();
        }
        if (!(m_chips.at(i) == chips.at(i))) {
            m_chips[i] = chips.at(i);
            emit dataChanged(index(int(i)), index(int(i)));
        }
    }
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

void ModelBrowser::setActive(bool active, QObject *by) {
    if (active)
        m_holders.insert(by);
    else
        m_holders.remove(by);
    m_active = !m_holders.isEmpty();
    if (!active) {
        if (!m_active)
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

void ModelBrowser::rebuild() {
    const QList<BrowserFile> all = everything();
    m_rows.set(browserRows(all, m_query, m_closed, m_place), all);
    ++m_revision;
    emit filesChanged();
}

void ModelBrowser::setPlace(const QString &place) {
    const auto &chips = m_chips.chips();
    if (place == m_place || (!place.isEmpty() && std::none_of(chips.begin(), chips.end(), [&place](const PlaceChip &chip) { return chip.id == place; })))
        return;
    m_place = place;
    emit placeChanged();
    rebuild();
}

// Merges the files of this computer with the hosts' kept lists (placeModels): no file is read and no host asked. Cheap enough to run for
// each answer of a host (docs/ui-ergonomics.md has the measures).
void ModelBrowser::applyPlaces() {
    HostModelCache &cache = m_cache ? *m_cache : HostModelCache::shared();
    QList<HostPlace> hosts;
    for (const ProviderInstance &instance : std::as_const(m_instances))
        hosts.append(hostPlaceOf(instance, cache.lastKept(instance), m_typesOfFolder, !isPairedHelper(instance)));
    // A type takes the files of its extensions, as it does here (vggt holds files of two types).
    const ModelLibrary types({}, m_registry);
    QHash<QString, std::optional<PortType>> parsed;
    for (HostPlace &host : hosts)
        host.files.removeIf([&](const PlaceFile &file) {
            auto type = parsed.constFind(file.type);
            if (type == parsed.cend())
                type = parsed.insert(file.type, PortType::parse(file.type));
            return !*type || !types.takesFile(**type, file.name);
        });
    const bool any = std::any_of(hosts.begin(), hosts.end(), [](const HostPlace &host) { return !host.files.isEmpty(); });
    PlacedModels placed;
    if (any) {
        QList<PlaceFile> local;
        local.reserve(m_files.size());
        for (const BrowserFile &file : std::as_const(m_files))
            local.append({file.type, file.model.name, file.model.size, file.model.handle.value(QStringLiteral("hash")).toString(), {}, 0, {}});
        placed = placeModels(local, hosts);
    }
    for (qsizetype i = 0; i < m_files.size(); ++i)
        m_files[i].at = any ? placed.local.at(i) : QList<ModelAt>{};

    m_hostOnly.clear();
    m_hostOnly.reserve(placed.hostOnly.size());
    QHash<QString, QString> kinds, families;
    QHash<QString, int> alike; // the rows of one name, size and host so far: two roots' files
    for (const HostOnlyFile &only : std::as_const(placed.hostOnly)) {
        BrowserFile file;
        file.local = false;
        file.type = only.file.type;
        if (!kinds.contains(file.type))
            kinds.insert(file.type, sandbox::printable(resourceKindLabel(*m_registry, file.type)));
        file.kind = kinds.value(file.type);
        file.at = only.at;
        file.maybeHere = only.maybeHere;
        ListedModel &model = file.model;
        model.name = only.file.name;
        model.size = std::max<qint64>(0, only.file.size);
        model.handle = diskHandle(file.type, only.file.name, only.file.hash);
        model.status = QStringLiteral("ready");
        model.remote = true;
        for (const ModelAt &at : only.at)
            if (at.state == ModelAt::Here)
                model.host = model.provider = at.host;
        file.remoteId = model.host;
        const int same = alike[file.key()]++;
        file.remoteId += QLatin1Char('\n') + QString::number(same);
        // The family as the pickers name a host's file: the table's, else what the host says. The table is a list of patterns, so it is
        // asked once for a name.
        const QString asked = file.type + QLatin1Char('\n') + model.name + QLatin1Char('\n') + only.file.family;
        const auto known = m_hostFamilies.constFind(asked);
        model.family = known != m_hostFamilies.cend() ? *known : modelFamily(familyKindOf(file.type), QFileInfo(model.name).fileName());
        if (known == m_hostFamilies.cend() && model.family.isEmpty() && !only.file.family.isEmpty())
            model.family = engineFamilyName(only.file.family);
        families.insert(asked, model.family);
        file.family = sandbox::printable(model.family);
        file.fullName = sandbox::printable(model.name);
        file.format = modelFormatTag(model.name);
        m_hostOnly.append(file);
    }
    m_hostFamilies = families;
    nameAlike();
    if (!m_hostOnly.isEmpty()) { // by kind, then by name: each name's sort key is made once
        const QCollator order = nameOrder();
        std::vector<std::tuple<int, QCollatorSortKey, qsizetype>> keys;
        keys.reserve(size_t(m_hostOnly.size()));
        for (qsizetype i = 0; i < m_hostOnly.size(); ++i)
            keys.emplace_back(typeRank(m_hostOnly.at(i).type), order.sortKey(m_hostOnly.at(i).title), i);
        std::sort(keys.begin(), keys.end(), [](const auto &a, const auto &b) {
            if (std::get<0>(a) != std::get<0>(b))
                return std::get<0>(a) < std::get<0>(b);
            const int names = std::get<1>(a).compare(std::get<1>(b));
            return names != 0 ? names < 0 : std::get<2>(a) < std::get<2>(b);
        });
        QList<BrowserFile> sorted;
        sorted.reserve(m_hostOnly.size());
        for (const auto &key : keys)
            sorted.append(m_hostOnly.at(std::get<2>(key)));
        m_hostOnly = sorted;
    }
    fillChips(hosts);
}

// The titles of every file, here and on the hosts: two of one kind that differ only by their extension show it (as keepCollidingExtensions).
void ModelBrowser::nameAlike() {
    QHash<QString, QStringList> names; // by type
    for (const QList<BrowserFile> *files : {&m_files, &m_hostOnly})
        for (const BrowserFile &file : *files)
            names[file.type] << file.model.name;
    QHash<QString, QSet<QString>> keep;
    for (auto it = names.cbegin(); it != names.cend(); ++it)
        keep.insert(it.key(), modelNamesKeepingExtension(it.value()));
    for (QList<BrowserFile> *files : {&m_files, &m_hostOnly})
        for (BrowserFile &file : *files)
            file.title = sandbox::printable(modelShownName(file.model.name, *keep.constFind(file.type)));
}

// What each place has, and its chip: every host with a file, in the user's order; none while no host has one (the panel is as it was).
void ModelBrowser::fillChips(const QList<HostPlace> &hosts) {
    m_tally.clear();
    const auto add = [this](const QString &place, qint64 bytes) {
        Tally &tally = m_tally[place];
        ++tally.count;
        tally.bytes = sumOf(tally.bytes, bytes);
    };
    QSet<QString> seen; // a file of two types is on a disk once
    const auto once = [&seen](const QString &file) {
        const qsizetype before = seen.size();
        seen.insert(file);
        return seen.size() > before;
    };
    for (const QList<BrowserFile> *files : {&m_files, &m_hostOnly})
        for (const BrowserFile &file : *files) {
            if (file.local && once(file.model.path)) {
                add(computerPlace(), file.model.size);
                add(QString(), file.model.size);
            }
            for (const ModelAt &at : file.at) {
                if (at.host.isEmpty())
                    continue;
                const bool fresh = once(at.host + QLatin1Char('\n') + QString::number(at.entry));
                if (fresh)
                    add(hostPlace(at.host), at.size);
                if (fresh && !file.local && at.state == ModelAt::Here) {
                    add(QStringLiteral("only"), at.size);
                    add(QString(), at.size);
                }
            }
        }
    QList<PlaceChip> chips;
    for (const HostPlace &host : hosts) {
        const int count = m_tally.value(hostPlace(host.name)).count;
        if (count == 0)
            continue;
        if (chips.isEmpty()) {
            chips.append({QString(), tr("All"), m_tally.value(QString()).count, false, tr("Every model: here and on the hosts")});
            chips.append({computerPlace(), tr("This computer"), m_tally.value(computerPlace()).count, false, tr("The model files in this computer's folders")});
        }
        const QString name = sandbox::printable(host.name);
        const QString kind = host.kind == PlaceKind::Ssh ? tr("SSH host") : host.kind == PlaceKind::RunPod ? tr("RunPod") : tr("paired helper");
        const QString date = host.fetchedAt.isValid() ? QLocale().toString(host.fetchedAt.toLocalTime(), QLocale::ShortFormat) : QString();
        chips.append({hostPlace(host.name), name, count, host.off,
                      host.off ? tr("%1 (%2) is offline. Its list of %3 is shown.").arg(name, kind, date)
                               : tr("The model files on %1 (%2), as its list of %3 says").arg(name, kind, date)});
    }
    m_chips.set(chips);
    if (!m_place.isEmpty() && std::none_of(chips.begin(), chips.end(), [this](const PlaceChip &chip) { return chip.id == m_place; })) {
        m_place.clear();
        emit placeChanged();
    }
}

QString ModelBrowser::summary() const {
    // All says what is on this computer's disk, and how many more only hosts have.
    const Tally tally = m_tally.value(m_place.isEmpty() ? computerPlace() : m_place);
    QStringList parts;
    if (tally.count > 0)
        parts << tr("%n files", nullptr, tally.count);
    if (tally.bytes > 0)
        parts << sizeShown(tally.bytes);
    if (const int only = m_tally.value(QStringLiteral("only")).count; m_place.isEmpty() && only > 0)
        parts << tr("%n only on hosts", nullptr, only);
    const auto &chips = m_chips.chips();
    const auto chosen = std::find_if(chips.begin(), chips.end(), [this](const PlaceChip &chip) { return chip.id == m_place; });
    if (chosen != chips.end() && chosen->off)
        parts << tr("offline");
    return parts.join(QStringLiteral(" · "));
}

QString ModelBrowser::emptyText() const {
    if (!m_rows.rows().empty())
        return {};
    if (!m_known)
        return tr("Reading the model folders…");
    if (m_files.isEmpty() && m_hostOnly.isEmpty())
        return tr("No model files found in the model folders.");
    if (m_query.trimmed().isEmpty())
        return m_place == computerPlace() ? tr("No model files found in the model folders.") : tr("Nothing listed at this place.");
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
    auto found = std::find_if(rows.begin(), rows.end(), [](const BrowserRow &row) { return !row.group && row.local; });
    if (found == rows.end())
        found = std::find_if(rows.begin(), rows.end(), [](const BrowserRow &row) { return !row.group; });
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
QString ModelBrowser::notHereText(const BrowserFile &file) const { return absentLine(file) + QLatin1Char(' ') + tr("On: %1").arg(placesLine(file.at)); }

// Where a host's file's folder opens: the first host that holds the file and can open it (the row is named by one copy, and another
// host may be the one with an ssh address or a folder to give); else why the first of them cannot.
ModelBrowser::HostFolder ModelBrowser::hostFolderOf(const BrowserFile &file) const {
    if (file.local)
        return {};
    HostFolder first;
    for (const ModelAt &at : file.at) {
        if (at.host.isEmpty())
            continue;
        const auto instance = std::find_if(m_instances.cbegin(), m_instances.cend(), [&at](const ProviderInstance &each) { return each.name == at.host; });
        if (instance == m_instances.cend())
            continue;
        const HostFolder folder = hostFolderAt(*instance, at.folder);
        if (folder.url.isValid())
            return folder;
        if (first.why.isEmpty())
            first = folder;
    }
    return first;
}

ModelBrowser::HostFolder ModelBrowser::hostFolderAt(const ProviderInstance &instance, const FolderSaid &said) const {
    const QString host = sandbox::printable(instance.name);
    if (instance.type == QLatin1String("runpod"))
        return {{}, tr("%1 is a RunPod pod: its folders cannot be opened from here.").arg(host)};
    if (instance.type == QLatin1String("ssh") && !instance.settings.value(QStringLiteral("jump")).toString().trimmed().isEmpty())
        return {{}, tr("Fugue reaches %1 through a jump host, which the file manager cannot use.").arg(host)};
    QUrl url;
    url.setScheme(QStringLiteral("sftp"));
    url.setAuthority(sshReachOf(instance));
    if (!url.isValid() || url.host().isEmpty())
        return {{}, tr("Fugue does not know how to reach %1 by ssh: add an \"ssh\" field, the host as ssh names it, to its entry in providers.json.").arg(host)};
    if (said.refused)
        return {{}, tr("The helper on %1 gave a folder that Fugue refused (not an absolute path, or one that steps out of itself).").arg(host)};
    if (said.path.isEmpty())
        return {{}, tr("The helper on %1 does not say which of its folders holds this file: update it.").arg(host)};
    // The file manager is opened through gio, which also mounts the host; xdg-open would take an sftp:// address to the web browser.
    if (!m_openHostFolder && QStandardPaths::findExecutable(QStringLiteral("gio")).isEmpty())
        return {{}, tr("Opening a folder on %1 needs gio (the glib2 package), which this computer does not have.").arg(host)};
    url.setPath(said.path);
    return {url, {}};
}

void ModelBrowser::openHostFolder(const QString &key) {
    const BrowserFile *file = find(key);
    if (!file || file->local)
        return;
    const HostFolder folder = hostFolderOf(*file);
    if (!folder.url.isValid()) {
        if (m_workflows && !folder.why.isEmpty())
            m_workflows->notify(folder.why);
    } else if (m_openHostFolder) {
        m_openHostFolder(folder.url);
    } else {
        openFolderOverSftp(folder.url, kMountLimitMs, [self = QPointer<ModelBrowser>(this)](const QString &failed) {
            if (self && self->m_workflows)
                self->m_workflows->notify(failed);
        });
    }
}

QVariantMap ModelBrowser::details(const QString &key) const {
    const BrowserFile *file = find(key);
    if (!file)
        return {};
    const HostFolder hostFolder = hostFolderOf(*file);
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
            {"folder", file->local ? sandbox::printable(QFileInfo(file->model.path).absolutePath())
                                   : hostFolder.url.isValid() ? sandbox::printable(hostFolder.url.toDisplayString()) : hostFolder.why},
            {"local", file->local},
            {"on", on},
            {"matched", matched},
            {"maybeHere", file->maybeHere},
            {"notHere", file->local ? QString() : absentLine(*file)},
            {"hostFolder", hostFolder.url.toString()},
            {"noFolder", hostFolder.why},
            {"size", sizeShown(file->model.size)},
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
