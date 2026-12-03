#pragma once

// The model library panel's model (#444, spec 12.14): the model files Fugue finds, grouped by family and searched, the Recommended
// mark, the templates that use each file and its size, and what a person does with one: a loader node already set to it, or a
// fitting node's model row set. src/panels/ModelLibraryPanel.qml only shows the rows.
//
// The list is the pickers' own (listDiskModels, modelRow, markModels, workflow/model_picker.h): one scan of the model folders, their
// remembered hashes and header caches, so nothing is hashed or read twice. All of it runs on a worker thread (scanModels and markFiles
// below are plain functions of their input): the files come first, then the marks and the stand-ins, each when it is known. The panel
// asks for it as it opens and while it is open; what was found last shows meanwhile.
//
// Which templates use a file is ModelLibrary::resolve's answer, as a template's readiness asks it: the file with the hash the template
// names, else the one of its name whose hash is not known yet; a file of the same weights that stands in for a missing one
// (findOnDisk) is told apart.
//
// It reads model files and never writes, moves or deletes one. A file's name is untrusted text: every text here has its control and
// direction characters taken out (sandbox::printable), and the panel draws it as plain text.
//
// Where a model is (#848, workflow/model_whereabouts.h): the files of this computer come first, and a model that only a host's kept list has
// is a row too, with no folder on this disk, so no loader can take it (a loader's file must be here, and choosing a host's file
// pins the provider nodes that take it, which a new loader has none of yet: the row's picker lists those, #735). Chips filter the rows
// by place. The providers' list is read as the panel opens and on Refresh. The hosts' lists are the ones HostModelCache keeps: reading them
// asks no host, and a host is asked again only when its list is older than the cache's rule (a few minutes), in the background, with a
// failed host keeping its last list (dimmed and dated). Nothing is hashed or walked for the places.

#include <QAbstractListModel>
#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <QVariantList>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "engine/model_library.h"
#include "engine/model_offers.h"
#include "engine/model_recommend.h"
#include "engine/host_models.h"
#include "engine/providers.h"
#include "engine/port_type.h"
#include "engine/registry.h"
#include "workflow/model_picker.h"
#include "workflow/model_whereabouts.h"

class CanvasModel;

namespace fugue {

class FileHashes;
class Workflows;

// One model file of the library.
struct BrowserFile {
    ListedModel model;
    QString type;     // the resource type's id
    QString kind;     // the type's name ("Diffusion model")
    QString title;    // the file's name without its format extension (#840), as the pickers show it
    QString fullName;
    QString format;   // "GGUF", "safetensors", or empty
    QString family;   // empty: none known, and it is filed under its kind
    bool recommended = false;
    QString why;      // why it is Recommended
    QString note;     // the engine does not recognise it, or cannot load it: a warning, the file can be put anywhere its kind goes
    QStringList templates; // titles of the templates that name it
    QStringList standsIn;  // titles of those that would run with it in place of a missing file
    bool local = true;     // false: only a host's list has it (#848): model.path is empty, and model.remote is set
    QList<ModelAt> at;     // where it is, this computer first; empty while no host has files
    bool maybeHere = false; // not local, and a file here has its name and could be it (HostOnlyFile)
    QString remoteId;      // not local: tells apart the host rows of one name and size. Not a hash, which a host gives later: the row stays
                           // the current one
    QString key() const {
        return local ? type + QLatin1Char('\n') + model.path
                     : type + QStringLiteral("\nremote:") + model.name + QLatin1Char('\n') + QString::number(model.size) + QLatin1Char('\n') + remoteId;
    }
};

// One line of the panel: a group's heading, or a file under it.
struct BrowserRow {
    bool group = false;
    QString key;    // a group's: "family:<name>" or "kind:<type>"; a file's: BrowserFile::key()
    QString label;  // a group's name, a file's title
    QString detail; // a group's count and size, a file's kind, templates and format
    QString size;   // a file's
    bool open = false; // a group: its files follow
    int file = -1;  // index in the files
    bool local = true;  // a file here, or a group
    bool dim = false;   // a file only on hosts that are off
};

// What a template asks for: its title and Document::models() form handles.
struct TemplateModels {
    QString title;
    QList<QJsonObject> handles;
};

// What a scan reads, all by value, so it runs on any thread.
struct BrowserScan {
    ModelLibrary library{{}, nullptr};
    std::shared_ptr<const Registry> types; // the port types `library` reads
    QString hashStore;                     // FileHashes' file
    QList<TemplateModels> templates;
    // Filled by scanModels: the remembered hashes it read, and the models the templates name that are not here, with their titles.
    std::shared_ptr<FileHashes> hashes;
    QList<std::pair<QJsonObject, QStringList>> absent;
    QHash<QString, QStringList> typesOfFolder; // Filled by scanModels: a host's folder name -> the types its files are of (hostFolderNames)
};

// The files of every resource type, with the templates that name each, in the panel's order: by kind (what a person starts from
// first), then by name. `marks` are those known from before, by path. Reads folders and remembered hashes, no model file.
QList<BrowserFile> scanModels(BrowserScan &scan, const QHash<QString, ModelMark> &marks, const std::function<bool()> &stop = {});
// What `marks` says of `files`, all of one resource type: the family, the Recommended mark, the engine's note.
void markFiles(QList<BrowserFile> &files, const QHash<QString, ModelMark> &marks);
// The files that stand in for a model a template names that is not here (findOnDisk), by key, with the templates' titles. Reads headers.
QHash<QString, QStringList> standIns(const BrowserScan &scan, const RecommendContext &context, ModelShapes &shapes,
                                     const std::function<bool()> &stop = {});

// The chip ids of the places (ModelBrowser::place): "" is every file, "computer" the files here, "host:<name>" those a host has.
QString computerPlace();
QString hostPlace(const QString &host);
// Whether a file is at the place.
bool atPlace(const BrowserFile &file, const QString &place);

// The panel's rows: the families by name, then the files of no family by kind. `closed` are the keys of the closed groups; with a
// query (every word somewhere in the name, family, kind, format or a template's title) the groups with a match are open. `place` keeps the
// files at that place (atPlace).
std::vector<BrowserRow> browserRows(const QList<BrowserFile> &files, const QString &query, const QSet<QString> &closed, const QString &place = {});

// The node type that loads a file of `type`, and its input for a file of this name; nothing when no installed node takes one. The type
// that needs the fewest other inputs, a loader (whose inputs are all models) before any other.
struct FileLoader {
    QString nodeType, name, input;
};
std::optional<FileLoader> loaderFor(const Registry &registry, const PortType &type, const QString &fileName);
// Which of a node's inputs of one resource type a file is for, by the words of its name (clip_l.safetensors is CLIP-L's); the first
// when none says.
QString inputForFile(const QStringList &inputs, const PortType &type, const QString &fileName);

// The rows as QML reads them. A change that keeps the rows around it (a group opened, a search narrowed) is an insert and a remove, so
// the list keeps its place.
class BrowserRows : public QAbstractListModel {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through App")
public:
    enum Role { Group = Qt::UserRole + 1, Key, Label, Detail, Size, Open, Recommended, FullName, Local, Dim, Where };
    explicit BrowserRows(QObject *parent = nullptr) : QAbstractListModel(parent) {}
    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;
    void set(std::vector<BrowserRow> rows, const QList<BrowserFile> &files);
    const std::vector<BrowserRow> &rows() const { return m_rows; }

private:
    std::vector<BrowserRow> m_rows;
    QList<BrowserFile> m_files;
};

// The chips (#848): All, This computer and each host that has files; none (no chips row) while no host has any. A host's answer changes
// the chips in place, so the one that has the focus keeps it.
struct PlaceChip {
    QString id;    // ModelBrowser::place
    QString label;
    int count = 0; // the place's model files, as the summary counts them
    bool off = false;
    QString why;   // the tooltip
    bool operator==(const PlaceChip &other) const {
        return id == other.id && label == other.label && count == other.count && off == other.off && why == other.why;
    }
};
class PlaceChips : public QAbstractListModel {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through App")
public:
    enum Role { PlaceId = Qt::UserRole + 1, Label, Count, Off, Why };
    explicit PlaceChips(QObject *parent = nullptr) : QAbstractListModel(parent) {}
    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;
    void set(const QList<PlaceChip> &chips);
    const QList<PlaceChip> &chips() const { return m_chips; }

private:
    QList<PlaceChip> m_chips;
};

// Opens `folder` (an sftp:// address) in the file manager through gio: `gio mount` of its host, then `gio open`, each stopped after
// `limitMs`. `failed` is told in words what went wrong (ModelBrowser::openHostFolder's notice); a folder that opened says nothing.
// Public for the tests, which put a stand-in `gio` on the PATH.
void openFolderOverSftp(const QUrl &folder, int limitMs, std::function<void(const QString &failed)> failed);

class ModelBrowser : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through App")
    Q_PROPERTY(QString query READ query WRITE setQuery NOTIFY queryChanged)
    Q_PROPERTY(fugue::BrowserRows *rows READ rows CONSTANT)
    Q_PROPERTY(bool scanning READ scanning NOTIFY scanningChanged) // the folders are being read
    Q_PROPERTY(bool known READ known NOTIFY scanningChanged)       // they have been, once
    Q_PROPERTY(QString summary READ summary NOTIFY filesChanged)   // "42 files · 310.4 GB"
    Q_PROPERTY(QString emptyText READ emptyText NOTIFY filesChanged)
    Q_PROPERTY(int revision READ revision NOTIFY filesChanged)     // bumped when details() may answer otherwise
    Q_PROPERTY(fugue::PlaceChips *places READ places CONSTANT)
    // The chip chosen, kept for the session while there is such a chip: a host that goes, the last one too, takes the choice with it.
    Q_PROPERTY(QString place READ place WRITE setPlace NOTIFY placeChanged)

public:
    ModelBrowser(const Registry *registry, CanvasModel *canvas, QObject *parent = nullptr);
    ~ModelBrowser() override; // stops the work and waits for it

    // Where the templates come from, and whose changes (a download, the folders, a template) read the library again.
    void follow(Workflows *workflows);
    // The model folders (tests); by default the settings' at each scan.
    void setLibrary(const ModelLibrary &library) { m_library = library; }
    void setHashStore(const QString &path) { m_hashStore = path; }
    void setTemplates(std::function<QList<TemplateModels>()> templates) { m_templates = std::move(templates); }
    // The hosts (tests): the provider instances, by default providers.json's at each opening; the cache their lists are kept in (default
    // HostModelCache::shared()) and how a host is asked (default: the real provider).
    void setHosts(std::function<QList<ProviderInstance>()> hosts) { m_hosts = std::move(hosts); }
    void setHostCache(HostModelCache *cache) { m_cache = cache; }
    void setHostMake(HostModelCache::Make make) { m_make = std::move(make); }
    // How a host's folder is opened (tests), in place of gio (openFolderOverSftp).
    void setOpenHostFolder(std::function<void(const QUrl &)> open) { m_openHostFolder = std::move(open); }

    QString query() const { return m_query; }
    void setQuery(const QString &query);
    BrowserRows *rows() { return &m_rows; }
    bool scanning() const { return m_scanning; }
    bool known() const { return m_known; }
    QString summary() const;
    QString emptyText() const;
    int revision() const { return m_revision; }
    // The files of this computer; `hostOnly()` are the models only hosts have.
    const QList<BrowserFile> &files() const { return m_files; }
    const QList<BrowserFile> &hostOnly() const { return m_hostOnly; }
    PlaceChips *places() { return &m_chips; }
    QString place() const { return m_place; }
    void setPlace(const QString &place);

    // A panel is open (`by`, the panel: the full window's and the PhotoCraft panel's Model library window show this one browser, #847): the
    // library is read now, and again when it may have changed, while any panel is open. A panel closing leaves the browser open for the others.
    Q_INVOKABLE void setActive(bool active, QObject *by = nullptr);
    Q_INVOKABLE void refresh();
    // The folders, the templates or the node types may have changed: read again soon when open, else as it opens.
    void changed();
    Q_INVOKABLE void toggle(const QString &group); // opens or closes a group; a search has them all open
    Q_INVOKABLE int indexOf(const QString &key) const; // a row's, -1 when it is not shown
    // The row as a map {group, key, open}, empty past the ends.
    Q_INVOKABLE QVariantMap rowAt(int index) const;
    Q_INVOKABLE int firstFile() const; // the first row that is a file here, else the first that is a file; -1 for none
    // What the panel's details show of a file: {title, fullName, path, folder, size, kind, family, why, note, loader (the node a drag
    // makes, or empty), templates, standsIn, and for a host's file hostFolder (the sftp:// address of its folder, or empty) and
    // noFolder (why it has none)}. Empty for a group or an unknown key.
    Q_INVOKABLE QVariantMap details(const QString &key) const;

    // add, drop and set return what to say: why nothing was done, a warning about what was (a file the engine cannot load), or empty.
    // A loader set to the file at the world point, one undo step.
    Q_INVOKABLE QString add(const QString &key, qreal x, qreal y);
    // What letting go at the world point would do: {does: "add", "set" or "refuse", text}.
    Q_INVOKABLE QVariantMap dropAt(const QString &key, qreal x, qreal y) const;
    // Selects the node made or set, and says placed().
    Q_INVOKABLE QString drop(const QString &key, qreal x, qreal y);
    // The model rows of the selected node that take the file, {node, input, text} ("Set Diffusion model on Load Models"): the keys'
    // way to drop on a row.
    Q_INVOKABLE QVariantList targets(const QString &key) const;
    Q_INVOKABLE QString set(const QString &key, const QString &node, const QString &input);
    // Opens the folder of a host's file in the file manager, over sftp (details' hostFolder), else says why not (the notice).
    Q_INVOKABLE void openHostFolder(const QString &key);

signals:
    void queryChanged();
    void placeChanged();
    void scanningChanged();
    void filesChanged();
    // A drop made a node or set a row: the keys go to the Graph (Main.qml).
    void placed();

private:
    struct Drop {
        enum Does { Add, Set, Refuse } does = Refuse;
        QString node, input, text;
    };
    const BrowserFile *find(const QString &key) const;
    // `done` says whether it was: the text may be a warning about what was done.
    QString add(const QString &key, qreal x, qreal y, bool *done);
    QString set(const QString &key, const QString &node, const QString &input, bool *done);
    Drop dropFor(const BrowserFile &file, qreal x, qreal y) const;
    void startScan();
    void readHosts();
    void askHosts();
    void applyPlaces();
    QList<BrowserFile> everything() const;
    void nameAlike();
    void fillChips(const QList<HostPlace> &hosts);
    QString notHereText(const BrowserFile &file) const;
    // A host's file's folder as an sftp:// address, or why there is none.
    struct HostFolder {
        QUrl url;
        QString why;
    };
    HostFolder hostFolderOf(const BrowserFile &file) const;
    HostFolder hostFolderAt(const ProviderInstance &instance, const FolderSaid &said) const;
    void scanned(const BrowserScan &scan, QList<BrowserFile> files, int generation);
    void mark(const BrowserScan &scan, int generation);
    void rebuild();

    const Registry *m_registry;
    CanvasModel *m_canvas;
    Workflows *m_workflows = nullptr;
    std::optional<ModelLibrary> m_library;
    QString m_hashStore;
    std::function<QList<TemplateModels>()> m_templates;
    QList<BrowserFile> m_files;
    QList<BrowserFile> m_hostOnly;
    std::function<QList<ProviderInstance>()> m_hosts;
    HostModelCache *m_cache = nullptr;
    HostModelCache::Make m_make;
    std::function<void(const QUrl &)> m_openHostFolder;
    QList<ProviderInstance> m_instances;       // the hosts (paired helpers, SSH hosts, RunPod), in the user's order
    QHash<QString, QStringList> m_typesOfFolder;
    QHash<QString, QString> m_hostFamilies;    // of the hosts' files, as applyPlaces found them last
    PlaceChips m_chips{this};
    struct Tally {
        int count = 0;
        qint64 bytes = 0;
    };
    QHash<QString, Tally> m_tally; // of each place, by chip id; "only": the files only hosts have
    QString m_place;
    QHash<QString, ModelMark> m_marks; // by path
    QHash<QString, QStringList> m_standsIn; // by key
    BrowserRows m_rows{this};
    QString m_query;
    QSet<QString> m_closed;
    bool m_active = false; // a panel holds it: m_holders is not empty
    QSet<const QObject *> m_holders;
    bool m_known = false;
    bool m_scanning = false;
    bool m_again = false; // changed during the scan under way
    int m_scan = 0; // the scan the files come from
    std::shared_ptr<std::atomic_bool> m_cancel; // ends the marks of an earlier scan
    int m_revision = 0;
    QTimer m_soon;
    ModelWorkers m_work; // last: gone (and waited for) before what its answers touch
};

} // namespace fugue
