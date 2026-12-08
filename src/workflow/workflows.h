#pragma once

// The open workflows of the window (spec 11, 12.10): tabs, open, save, import, recovery and
// the trust question. The canvas shows one workflow at a time; this holds the others as
// documents and swaps them in and out of the CanvasModel when the tab changes.
//
// Everything with a rule lives here, in C++; the QML (src/workflow/*.qml) only shows the tabs,
// the dialogs and the banner, and calls these methods.
//
// Seams for the neighbours:
// - #17 undo: each tab keeps its own undo stack (12.10). The canvas holds the shown tab's;
//   the others wait in their Tab, swapped with CanvasModel::takeUndoStack()/setUndoStack().
//   `contentHash()` (content_hash.h) is the one definition of "unsaved", which the canvas
//   also uses to tell whether an edit changed anything.
// - #19 run: `isTrusted()` and `trust()` answer for a pack before a node of it runs.
// - Dialogs: `openDialogRequested`, `saveAsRequested`, `closeConfirmationRequested` ask the
//   window to show the file picker (the desktop portal) or the save/discard/cancel question.

#include "canvas/canvas_model.h"
#include "canvas/link_jump.h"
#include "commands/command_registry.h"
#include "engine/document.h"
#include "engine/result_cache.h"
#include "engine/model_offers.h"
#include "engine/model_use.h"
#include "engine/paths.h"
#include "engine/registry.h"
#include "engine/templates.h"
#include "workflow/image_inputs.h"
#include "workflow/model_choice.h"
#include "workflow/model_downloads.h"
#include "workflow/model_picker.h"
#include "workflow/readiness_sheet.h"
#include "workflow/recovery_store.h"
#include "engine/trust_store.h"

#include <QObject>
#include <QSet>
#include <QTemporaryDir>
#include <QUndoStack>
#include <QUrl>
#include <QElapsedTimer>
#include <QTimer>
#include <QHash>
#include <QVariantList>
#include <QtQmlIntegration/qqmlintegration.h>

#include <functional>
#include <memory>

namespace fugue {

// Where Workflows keeps its files; tests point them into a temporary folder.
struct WorkflowLocations {
    QString recoveryDir = RecoveryStore::defaultDir();
    QString trustPath = TrustStore::defaultPath();
    int recoveryIntervalMs = 30000;
    // The colors of the tabs of saved workflows, by file path (a view preference, not document content).
    QString tabColorsPath = TrustStore::defaultPath().section('/', 0, -2) + "/tab-colors.json";
    // Where the templates are (11.10): the person's own folder, then the bundled one.
    QList<TemplateRoot> templateRoots = TemplateLibrary::standardRoots();
    // Where the open tabs are kept for the next start (workflow/tab_session.h): the root's own state folder.
    QString sessionPath = stateDir() + QStringLiteral("/tabs.json");
    // How long a change of tabs waits before it is written, so a burst of them is one write.
    int sessionDelayMs = 400;
    // How File > Export compiled puts the provider instances into the registry it compiles with,
    // as a run does (RunSetup::registerProviders). Default: cli::registerProviders (providers.json).
    std::function<Errors(Registry &)> registerProviders = nullptr;
};

// What a run's models come to on this machine: those missing, the files that stand in for others (applied with withUses), and the files to read
// before that is known.
struct RunModels {
    QList<MissingModel> missing;
    Uses uses;
    QList<OnDiskUse> unread;
};

class Workflows : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through App")
    // One map per tab: id, title, path, unsaved, current, color (an index into the look's tabColors).
    Q_PROPERTY(QVariantList tabs READ tabs NOTIFY tabsChanged)
    Q_PROPERTY(bool templatesKnown READ templatesKnown NOTIFY templateCardsChanged) // cachedTemplates() has been read once
    Q_PROPERTY(int current READ current WRITE setCurrent NOTIFY currentChanged)
    Q_PROPERTY(bool unsaved READ unsaved NOTIFY tabsChanged) // any tab
    Q_PROPERTY(QString windowTitle READ windowTitle NOTIFY tabsChanged)
    // Recovery copies from an earlier session, offered at start: id, title, path, modified.
    Q_PROPERTY(QVariantList recoverable READ recoverable NOTIFY recoverableChanged)
    // Packs of the workflow just opened that the user has not allowed: id, version, source, types.
    Q_PROPERTY(QVariantList pendingTrust READ pendingTrust NOTIFY pendingTrustChanged)
    // A line for the banner: what failed to open, or what the workflow lacks. Empty for none.
    Q_PROPERTY(QString notice READ notice NOTIFY noticeChanged)
    // A swap of "Use my file" in lines (SwapNotice, model_choice.h): the banner's title and one {mine, theirs, minePath, tier} per file;
    // empty for any other line, which `notice` alone says.
    Q_PROPERTY(QString noticeTitle READ noticeTitle NOTIFY noticeChanged)
    Q_PROPERTY(QVariantList noticeLines READ noticeLines NOTIFY noticeChanged)
    // A file chosen in place of a missing model is being read (#605): its button waits, and a second click does nothing.
    Q_PROPERTY(bool hashingUses READ hashingUses NOTIFY hashingUsesChanged)
    // The banner's line is "Reading your file… 42%" (not a read that only Get ready asked for, which has no line): the banner says it once.
    Q_PROPERTY(bool readingNotice READ readingNotice NOTIFY noticeChanged)
    // The files being read, per row (UI design 2026-11-26): the wanted model's hash -> percent read (-1 while not known). A row shows its
    // own busy state from it; the others stay pressable.
    Q_PROPERTY(QVariantMap reading READ reading NOTIFY readingChanged)
    // The banner's line says a template opened with the person's files and Undo puts the template's own models back.
    Q_PROPERTY(bool noticeUndoable READ noticeUndoable NOTIFY noticeChanged)
    // Where the file picker starts: ~/Documents/Fugue as a file URL.
    Q_PROPERTY(QUrl suggestedFolder READ suggestedFolder CONSTANT)
    // The models being downloaded (#89).
    Q_PROPERTY(fugue::ModelDownloads *downloads READ downloads CONSTANT)
    // The "Get ready" sheet (#379): one list and one yes for the packs, their trust and environments and the models the
    // shown workflow needs. The banner has one button, "Get ready…", for it while getReadyOffer.
    Q_PROPERTY(fugue::ReadinessSheet *readiness READ readiness CONSTANT)
    Q_PROPERTY(bool getReadyOffer READ getReadyOffer NOTIFY noticeChanged)
    // While the banner names missing models of the shown workflow that have a source: the
    // button's text, "Download 3 models, 19.4 GB" (the size when every one records it). Else empty.
    Q_PROPERTY(QString downloadOffer READ downloadOffer NOTIFY noticeChanged)
    // The model folders those may go in (ModelLibrary::downloadRoots), each {path, title}, and
    // the one they go in now (the settings' download_folder, else Fugue's own).
    Q_PROPERTY(QVariantList downloadRoots READ downloadRoots NOTIFY noticeChanged)
    Q_PROPERTY(QString downloadRoot READ downloadRoot NOTIFY noticeChanged)
    // While the banner names nodes of the shown workflow that are not installed, and its
    // `requires.packs` says where the first such pack can be had (#91): {id, source, ref, text}.
    // installPack() asks the window to install it (Settings > Packs, which asks the person).
    Q_PROPERTY(QVariantMap packOffer READ packOffer NOTIFY noticeChanged)
    // Every such pack (#266), one entry each; the banner has a button per entry (installPackById(id)).
    Q_PROPERTY(QVariantList packOffers READ packOffers NOTIFY noticeChanged)

public:
    Workflows(CanvasModel *canvas, const Registry *registry, CommandRegistry *commands,
              WorkflowLocations locations = {}, QObject *parent = nullptr);
    ~Workflows() override;

    QVariantList tabs() const;
    int current() const { return m_current; }
    void setCurrent(int index);
    int count() const { return int(m_tabs.size()); }
    bool unsaved() const;
    bool unsaved(int index) const;
    // The shown tab has changes its file does not (a template's tab, which no file has yet: changes since it was opened).
    bool changedSinceOpened() const;
    // `<workflow> — <project> — Fugue`; the project part is left out for the Default project (spec 1.4.2).
    QString windowTitle() const;
    // The name of the project the window runs in, empty for the Default project; the title follows.
    void setProjectName(const QString &name);
    QVariantList recoverable() const { return m_recoverable; }
    QVariantList pendingTrust() const { return m_pendingTrust; }
    QString notice() const { return m_notice; }
    QString noticeTitle() const { return m_noticeTitle; }
    QVariantList noticeLines() const { return m_noticeLines; }
    QUrl suggestedFolder() const;
    ModelDownloads *downloads() const { return m_downloads; }
    ReadinessSheet *readiness() const { return m_readiness; }
    // Nothing is open: the one tab is empty, untitled and unsaved. What a window shows apps for (#388, AppShelf).
    bool nothingOpen() const { return count() == 1 && isPristine(0); }
    // The shown tab is empty, untitled and unsaved: a new tab with nothing in it, among others or alone (the shelf shows there too).
    bool currentIsPristine() const { return m_current >= 0 && m_current < count() && isPristine(m_current); }
    // The banner names a pack to install or models to download for the shown workflow: Get ready… is offered.
    bool getReadyOffer() const { return !packOffers().isEmpty() || !downloadOffer().isEmpty(); }
    QString downloadOffer() const;
    QVariantList downloadRoots() const { return downloadOffer().isEmpty() ? QVariantList() : m_offer.roots; }
    QString downloadRoot() const { return m_offer.root; }
    QVariantMap packOffer() const;
    QVariantList packOffers() const;
    QString pathOf(int index) const;
    // Pasting and dropping images into the canvas (workflow/image_inputs.h).
    ImageInputs *images() const { return m_images; }

    // --- opening ---

    Q_INVOKABLE void newWorkflow();
    // Opens a workflow from a file path or file URL: a .fugue, or an image with a workflow
    // in it, by content. Switches to the tab when it is already open. False (with a notice)
    // when it cannot be read.
    Q_INVOKABLE bool openPath(const QString &pathOrUrl);
    // An image file into a Load Image node of the current workflow (ImageInputs::sendFile).
    Q_INVOKABLE bool sendImage(const QString &path) { return m_images->sendFile(path); }
    // Drag and drop: file URLs (or paths), each opened; others are skipped with a notice.
    Q_INVOKABLE void openUrls(const QVariantList &urls);
    // Files dropped on the window at a point of the canvas (world coordinates): images go into
    // Load Image nodes (into the one at the point, when there is one), and a .fugue or an
    // output with its workflow embedded opens as a workflow, as openUrls does. Dropped on a
    // Load Image, an image always replaces its image, even one that has a workflow in it. Not `aimed` (the Graph was not under the
    // pointer): no node is at the point, which is only the place of what is added.
    Q_INVOKABLE void dropUrls(const QVariantList &urls, qreal x, qreal y, bool aimed = true);
    // Some of the files become nodes (pictures with no workflow in them), so a window that does not show the Graph shows it first.
    Q_INVOKABLE bool dropNeedsGraph(const QVariantList &urls) const;
    // A template (engine/templates.h) as a new tab with no file, named after it. The sample
    // images it names are taken into the inputs folder as a pasted image is (image_inputs.h),
    // so it runs as it opens and a save copies them beside the file. False (with a notice) when
    // it cannot be read.
    // `fromPackage`: its folder goes away once it is open (openPackage), so an input still
    // naming a file in it (a file the sender lacked, or one not an image) keeps only the bare name.
    bool openTemplate(const Template &chosen, bool fromPackage = false);
    // openTemplate, but a template that is ready only through the person's files opens with them (what a card click does); the launcher's --app too.
    // `opened(ok)` runs when the tab exists: at once, or after the person's files were read (the caller then chooses the view it shows).
    bool openTemplateWithFiles(const Template &chosen, std::function<void(bool)> opened = {});
    // The template's own models, a tab at once (the canvas actions' workflows, which act on the tab): no files swapped in.
    bool openTemplateAsIs(const QString &id);
    std::optional<Template> findTemplate(const QString &id) const; // from the cache when it is current, else the folders
    bool openTemplateByIdThen(const QString &id, std::function<void(bool)> opened);
    // The suffix File > Export for sharing gives the shown workflow: `fugueapp` when it has an `app` block (an app bundle,
    // #394), else `fuguepack`.
    Q_INVOKABLE QString shareSuffix() const;
    // The templates for the Templates dialog, in TemplateLibrary::list()'s order, each a map:
    // id, title, description, category, categoryTitle, tags, preview (a file URL or empty),
    // own, missingModels (name, source, folder each), neededPacks (not installed, or at another version), and status, one line: what
    // it lacks on this machine, or empty when it is ready; download, the button's text for its
    // missing models that have a source (as downloadOffer), else empty. A check: no model file is read.
    // Each also says where its models are (#164, engine/model_places.h): `ready` (every model
    // is on this machine or answering from a paired host; true with no models), `local`, `hosts`
    // `offlineHosts` (host names) and `clouds` (names of the off-machine provider instances that offer a model, never a guess). A host's models are those the last loadHostModels() found.
    // Read now, on the spot: a slow read for a click (the Templates dialog and the apps shelf take cachedTemplates()).
    Q_INVOKABLE QVariantList templates() const;
    // templates() as last read, at once: what a click shows. Empty until the first read is done (templatesKnown). The cache is
    // read again in the background, a template per slice of the event loop, when refreshTemplates() asks and whenever what
    // templates() says may have changed (templatesChanged: the paired hosts' models, the fetched templates, a copy or a rename,
    // the model folders; a download that ended); templateCardsChanged follows only when the cards differ. main.cpp warms it once
    // the window is up.
    Q_INVOKABLE QVariantList cachedTemplates() const { return m_templateCards; }
    bool templatesKnown() const { return m_templatesKnown; }
    // A read of the cache is under way or due.
    bool templatesReading() const { return m_templateRead || m_templateReadWanted || m_templateReadAgain || m_templateRestart.isActive(); }
    // Reads the cache again in the background: templates and model folders change outside Fugue. Asked during a read, the read
    // ends and another starts, so nothing changed meanwhile is lost.
    Q_INVOKABLE void refreshTemplates();
    // Whether a template of templates() satisfies what was typed in the Templates window's search
    // (word starts over title, description, category, tags, id, source, families; `tag:`, `source:`, `family:`).
    Q_INVOKABLE bool templateMatches(const QString &query, const QVariantMap &templ) const;
    // Where models come from, for the paired hosts' side of templates(): the providers
    // (listOfferedModels) unless a test sets another.
    using ModelSource = std::function<void(const QString &resourceType, const QStringList &capabilities,
                                           std::function<void(QList<ListedModel>)> done)>;
    void setModelSource(ModelSource source) { m_source = std::move(source); }
    // Asks the providers for their models, then templatesChanged() so the dialog reads again.
    Q_INVOKABLE void loadHostModels();
    // Every template this Fugue can open (TemplateLibrary::list()), for what lists them in its own way (the Canvas task
    // bar's actions, #231), and the roots they come from (a test, or a project switch, may change them).
    QList<Template> templateList() const;
    // The templates cachedTemplates() was last read from, at once and with no disk read; empty until templatesKnown().
    const QList<Template> &cachedTemplateList() const { return m_templateList; }
    QList<TemplateRoot> templateRoots() const { return m_templateRoots; }
    void setTemplateRoots(const QList<TemplateRoot> &roots) {
        m_templateRoots = roots;
        restartTemplateRead();
    }
    // The standard roots again, after the templates the feed fetched or the switch for them changed (#699); the lists follow.
    void refreshTemplateRoots();
    // A workflow file as a new tab with no file, named `title` (an action's, #231 Edit workflow): saving asks where, so the
    // file it came from (a bundled template, or compiled into Fugue) is never written. False (with a notice) when it
    // cannot be read.
    bool openCopyOf(const QString &file, const QString &title);
    // Opens the template with this id (openTemplate); false when there is none.
    Q_INVOKABLE bool openTemplateById(const QString &id);
    // The apps shelf's Duplicate and Rename (#470): a copy of the template as the person's own, titled `title`, and its new id
    // (empty, with a notice, when it could not be made); and the new title of one of the person's own. templatesChanged follows.
    QString duplicateTemplate(const QString &id, const QString &title);
    bool renameTemplate(const QString &id, const QString &title);
    // The person's own templates folder, as the dialog names it.
    Q_INVOKABLE QString ownTemplatesFolder() const { return TemplateLibrary::ownFolder(); }
    // A package another Fugue exported (engine/share_package.h, #91), unpacked and opened as
    // its template is (openTemplate). openPath() takes one by its contents.
    bool openPackage(const QString &path);
    // A package that carries a canvas (engine/canvas_package.h, #249): imported into the project's canvases as a new
    // canvas (a new id when its own is taken), and the banner says so. openPath() takes one by its contents.
    bool openCanvasPackage(const QString &path);
    // Writes the shown workflow as a package at a path or file URL (".fuguepack" added when the
    // name does not end so), never over a file; `preview` is a picture it made, or empty. The banner says
    // where it went, and what it left out. False when nothing was written.
    Q_INVOKABLE bool exportShare(const QString &pathOrUrl, const QString &preview);
    // Writes the shown workflow's compiled graph (4.8), as `fugue compile` prints it, at a path
    // or file URL (".json" added when the name has none), never over a file. A workflow that
    // does not compile says why in the banner. False when nothing was written.
    Q_INVOKABLE bool exportCompiled(const QString &pathOrUrl);
    // JSON text, as pasted: a workflow document, opened as a new tab with no file.
    Q_INVOKABLE bool openText(const QString &text);
    Q_INVOKABLE bool openClipboard();
    // What the command line gave.
    void openStartup(const QStringList &paths);

    // --- the last session's tabs (#212, workflow/tab_session.h) ---

    // Whether the tabs are kept and reopened: settings.json's restore_tabs. Off removes the kept file,
    // so turning it on again later never brings back an old session. Nothing is kept until
    // restoreSession() has run (on, it also keeps the tabs of a session that started with it off).
    void setSessionEnabled(bool enabled);
    // Names the canvas last used in a Canvas view, for File > Export compiled (a Canvas Region with no canvas chosen
    // reads it, #246). None: the newest canvas of the root.
    void setActiveCanvas(std::function<QString()> shown) { m_activeCanvas = std::move(shown); }
    // What the App view's form decides about the shown workflow's nodes (its switches, its empty optional pictures: bindModes) is applied to the document the
    // plan, the banner and the Needs panel judge, so a stage that is off needs none of its models. `view` gets the document and the tab's id and gives it back
    // as the run will have it; unset, or for a tab that is not an app, the document is the file's own.
    using RunView = std::function<Document(const Document &document, const QString &tab)>;
    void setRunView(RunView view) { m_runView = std::move(view); }
    // At start, when no file was named: opens the saved workflows the last session had open, in
    // order, and shows the one that was shown. A file that is gone is skipped, and one banner line
    // says how many. From here on the open tabs are kept, after each change and at quit. A start with
    // a file named never calls it, so it neither reads nor replaces the kept session.
    void restoreSession();
    // Writes the kept session now (at quit).
    void flushSession();

    // --- saving and closing ---

    // Saves the current tab: asks for a place first (saveAsRequested) when it has none.
    Q_INVOKABLE bool save();
    // Saves the tab under a path or file URL; ".fugue" is added when the name has no extension,
    // and that name never replaces a file already there (the dialog asked about the name as
    // typed): a notice says so instead.
    Q_INVOKABLE bool saveAs(const QString &pathOrUrl);
    // Closes a tab, asking first (closeConfirmationRequested) when it has unsaved content.
    Q_INVOKABLE void closeTab(int index);
    // A tab's color: an index 0 .. kTabColors - 1 into the look's tabColors. A saved workflow's is
    // remembered by its path (not in the file: a color is not content, so it is no edit and no unsaved mark).
    Q_INVOKABLE void setTabColor(int index, int color);
    static constexpr int kTabColors = 6;
    Q_INVOKABLE void closeCurrent() { closeTab(m_current); }
    // The tab menu's commands (#59). Rename: a saved workflow's file is renamed in its folder
    // (".fugue" is added when the name has none, and a name already taken is refused with a
    // notice); an unsaved one just takes the name. Duplicate: an unsaved copy of the tab's
    // content in a new tab. Close others: closes the other tabs that have no unsaved content and
    // says how many it kept.
    Q_INVOKABLE bool renameTab(int index, const QString &name);
    Q_INVOKABLE void duplicateTab(int index);
    Q_INVOKABLE void closeOtherTabs(int index);
    // Close all tabs: asks once (closeAllConfirmationRequested, with how many have unsaved content) when any has;
    // discardAndCloseAll is the answer "close anyway". The window is left as after the last tab's close: one new workflow.
    Q_INVOKABLE void closeAllTabs();
    Q_INVOKABLE void discardAndCloseAll();
    Q_INVOKABLE void discardAndClose(int index);
    Q_INVOKABLE void saveAndClose(int index);
    // The file picker or the question was cancelled.
    Q_INVOKABLE void cancelPendingClose() { m_closeAfterSave.clear(); }

    // --- recovery ---

    // Opens every recovery copy of an earlier session as an unsaved tab, or deletes them.
    Q_INVOKABLE void recover();
    Q_INVOKABLE void discardRecovery();
    // The person quit (spec 11.3): the unsaved work was asked about, so this window's copies go and the next start offers
    // nothing. A crash never gets here, so its copies stay. Copies of an earlier session not yet answered stay too.
    void dropRecoveryCopies();
    // Writes a copy of each tab with unsaved content, removes the copy of a tab that has
    // none. Runs every 30 seconds.
    void writeRecoveryCopies();

    // --- trust ---

    Q_INVOKABLE void allowPendingTrust();
    Q_INVOKABLE void dismissPendingTrust();
    bool isTrusted(const QString &packId, const QString &version) const;

    // The registry was filled again, or trust given (#70): the banner's missing nodes are
    // counted again for the shown workflow, and pendingTrust asks about its packs as they are
    // installed and trusted now.
    void refreshNodeTypes();

    // --- model downloads (#89) ---

    // Downloads the missing models the banner offers (downloadOffer), into downloadRoot().
    Q_INVOKABLE void downloadMissing();
    // The shown workflow lacks something (the banner has a line about it): models, packs or nodes (the Needs panel looks only then).
    bool missingSomething() const { return !m_missingNotice.isEmpty(); }
    // Downloads these models (Document::models()'s form) on the one download line, into the download folder.
    void downloadModels(const QJsonArray &models) { startDownloads(models, QStringLiteral("workflow")); }
    // Downloads the missing models of the template with this id; one that needs packs is opened instead, and the
    // Get ready sheet plans the packs and the models (true: opened, the dialog should close).
    Q_INVOKABLE bool downloadTemplate(const QString &id);
    // What `models` (a canvas action's, #231) lack here: those to get, and the files of the same weights that stand in for the others, which a
    // run uses in place of them ("Use my file", spec 2.5). With "Ask me" nothing stands in; `offered` gets the files there are either way. A
    // file that could not be read (readModel) stands in for nothing more.
    StandIns lacking(const QJsonArray &models, QList<OnDiskUse> *offered = nullptr) const;
    // The same for a run about to start: what it uses, once. Nothing is read here: `unread` has to be read first (readModel), and this asked again.
    RunModels modelsForRun(const QJsonArray &models);
    // Reads a file's hash off the window's thread and remembers it: progress(percent), then done(hash), "" when it cannot be read.
    void readModel(QObject *owner, const QString &path, std::function<void(int)> progress, std::function<void(const QString &)> done);
    // The same as a template card counts it: {count (missing), total, download (the button's text, empty when none has a source), size,
    // onDisk (the files used, or with "Ask me" the files there are, in words; "" for none)}.
    QVariantMap missingModels(const QJsonArray &models) const;
    // The licences of those that are missing, as the catalogs state them by the model's hash, each once ("Apache-2.0, credit the author;
    // license not stated": the second is a model no catalog lists), at most four; reads the catalogs, so it is asked when the offer shows,
    // not for every row.
    QString licensesToDownload(const QJsonArray &models) const;
    // Downloads those that have a source and no file standing in for them, as a template's Download does; `what` names who asked
    // ("action:<id>").
    void downloadModels(const QJsonArray &models, const QString &what);
    // --- use what you have (#605, spec 2.5, 8.9) ---
    // When the shown workflow names a model that is not on disk but the same weights are, in another file, every place that offers a
    // download offers that file too. engine/model_use.h decides (findOnDisk); this applies it, so they never disagree.
    //
    // The file chosen is applied where the shown workflow is edited: in the graph, to the document as one undo step (the file is
    // saved only when the person saves); in the App view, to the app's own state (its ChoiceDestination, `setAppDestination`: AppView
    // keeps it with the form's values and the app's workflow is never written). It also gives back what the App view keeps, so the Get
    // ready plan, the banner and the Needs panel leave those models out. The rules are in ModelChoice (model_choice.h).
    void setAppDestination(ChoiceDestination *app);
    // For a missing model of the shown workflow (by its hash): {same, file, path, tier, size, otherSource,
    // recommended}; empty when no file of the same weights is here.
    Q_INVOKABLE QVariantMap onDiskOffer(const QString &hash) const;
    // Uses the files on disk for the missing models with these hashes (all of the shown workflow's that have one when empty): the
    // files' hashes are read first (a worker thread, once), then the choice is applied. `usesApplied` follows.
    // `usesFinished` follows when the reads end (also when nothing could be used).
    // `token` is a sheet's own request id: `usesFinished` echoes it, so a sheet takes only the answer to what it asked (0: not a sheet's).
    Q_INVOKABLE void useOnDisk(const QStringList &hashes, int token = 0);
    // The person left the Get ready sheet while its files were read: that request's result is not applied.
    void cancelUses(int token);
    QVariantMap reading() const { return m_choice->reading(); }
    bool noticeUndoable() const;
    // Undo of the banner: the template's own models back in the tab that was opened with the person's files.
    Q_INVOKABLE void undoNotice();
    // Opens the template as it is and the Get ready sheet with every model set to Download (the details' "Download <size>…").
    Q_INVOKABLE bool openTemplateForDownload(const QString &id);
    bool hashingUses() const { return m_choice->hashing(); }
    bool readingNotice() const { return m_choice->readingLine(); }
    // What the App view keeps changed: the banner, the Get ready list and the Needs panel look again.
    void usesChanged();
    // Where nodes run changed (Run on, a pin, a host's list): the banner looks again, naming only what is missing where it is read (#848).
    void runTargetsChanged();
    // Makes `root` (one of downloadRoots) where downloads go from now on: the settings'
    // download_folder.
    Q_INVOKABLE void setDownloadRoot(const QString &root);
    // Asks for the offered pack to be installed (packInstallRequested).
    Q_INVOKABLE void installPack();
    // How the shown workflow's nodes of `pack` (a pack id) are told on a card (#264): {id, name (display
    // name), text ("Needs the Remove Background pack"), installable (it says where to get the pack,
    // and it is not installed here), source, ref}. Not tied to the banner: the card keeps its
    // button after the banner is dismissed.
    Q_INVOKABLE QVariantMap packNeed(const QString &pack) const;
    // Asks for that pack to be installed as the banner's button does (packInstallRequested);
    // false when nothing says where to get it.
    Q_INVOKABLE bool installPackById(const QString &pack);
    // Asks for the pack at `source` (a folder or a git address, with `ref`) to be installed (packInstallRequested), as the banner's button
    // does, for a caller that knows where it is (a canvas action's template, #231): the window asks the person before anything installs.
    void requestPackInstall(const QString &source, const QString &ref) { emit packInstallRequested(source, ref); }

    Q_INVOKABLE void dismissNotice();
    // A line for the banner from outside (the image actions, #57).
    Q_INVOKABLE void notify(const QString &text) { setNotice(text); }
    // The keys the nodes of an open workflow are frozen to (10.4, engine/freeze.h), and of all of them.
    QSet<QString> frozenKeysOf(int index) const;
    QSet<QString> openFrozenKeys() const;
    Holder holderOf(int index) const { return index >= 0 && index < count() ? m_tabs[size_t(index)].holder : Holder(); }
    // A swap's banner, in lines (what ModelChoice says; a test's picture).
    void notifySwaps(const SwapNotice &swaps) {
        setNotice(swaps.text, swaps.title, swaps.lines);
        m_noticeTab = choiceFacts().shownTab;
    }
    // The model folders changed (the first-run setup, #619): the templates' and the banner's missing models are read again, and `notice` is said when not empty.
    void modelFoldersChanged(const QString &notice);
    // The settings changed (SettingsModel::changed, main.cpp): when the model folders did (the Settings Folders page, the model
    // folder kinds, the download folder), as modelFoldersChanged; when only "Use my file" did, the cards are read again.
    void settingsChanged();

signals:
    // What templates() says changed: the paired hosts' models arrived.
    void templatesChanged();
    // cachedTemplates() has new cards.
    void templateCardsChanged();
    void tabsChanged();
    void currentChanged(int from, int to);
    void tabClosed(const QString &id);
    void tabSaved(int index); // its document is its file's now
    void holderRenamed(const fugue::Holder &was, const fugue::Holder &now); // Fugue renamed the tab's file (renameTab)
    void recoverableChanged();
    void pendingTrustChanged();
    void noticeChanged();
    // A file on disk was chosen in place of a missing model and applied (#605).
    void usesApplied();
    void hashingUsesChanged();
    void readingChanged();
    // The files asked for with useOnDisk were read: the hashes of the models now using their file, and of those whose file could not be read.
    void usesFinished(const QStringList &applied, const QStringList &failed, int token);
    void openDialogRequested();
    void saveAsRequested();
    void exportShareRequested();
    void exportCompiledRequested();
    void packInstallRequested(const QString &source, const QString &ref);
    void closeConfirmationRequested(int index, const QString &title);
    void closeAllConfirmationRequested(int unsavedTabs);
    // The tab menu's Rename and Tab color (the tab shows its own field and swatches).
    void tabRenameRequested(int index);
    void tabColorRequested(int index);

private:
    struct Dropped {
        QStringList images, workflows;
        QString problem; // the last one that is no file to open
    };
    Dropped sortDropped(const QVariantList &urls, bool onLoadImage) const;
    // What openPackage hands openTemplate for the tab it makes (#394).
    struct PendingPackage {
        QString path;
        std::shared_ptr<QTemporaryDir> unpacked;
    };
    PendingPackage m_pendingPackage;
    QString m_nextTemplateFolder; // the template folder the next addTab's tab came from, set before its first tabsChanged (the App view decides its view on it)

    struct Tab {
        QString id;
        QString path;
        Holder holder; // who it holds frozen results as (10.4): made at open, save and rename, so no edit reads its drive
        QString title;
        Document document; // current while the tab is not shown; the canvas holds the live one
        QString savedHash; // empty: never matches, so the tab is unsaved
        QString recoveryHash;
        bool unsaved = false;
        int color = 0; // index into the look's tabColors
        std::unique_ptr<QUndoStack> undo; // while the tab is not shown
        LinkJump::Memory jumps;           // where its jumps along links came from (#838), while the tab is not shown
        QList<CarriedPack> carried; // the packs the template it was opened from carries (#118), else none
        QString noteFolder;         // where its notes' pictures come from while it has no file: its template's own folder (Template::noteFolder)
        QString templateFolder;     // the folder of the template it was opened from (not a package's, which is gone), else empty (#398)
        // The package it was opened from (#394): its file, and while the tab lives the folder it was unpacked in when it carries
        // packs, which the Get ready sheet reads them from (a package that carries none is unpacked only while it opens).
        QString packagePath;
        std::shared_ptr<QTemporaryDir> unpacked;
    };

    // Adds a tab and shows it. A current tab that is still an empty "Untitled" is replaced
    // when `replacePristine`, so opening a file from a fresh window does not leave a blank tab.
    int addTab(const Document &document, const QString &path, const QString &title, bool forceUnsaved,
               bool replacePristine, const QString &id = {});
    void removeTab(int index);
    Document documentOf(int index) const;
    // The shown tab's document with the App view's chosen files in place of its missing models: what the banner, the plan and the
    // Needs panel judge.
    Document shownDocument() const;
    // The missing models of the shown workflow that have a file of the same weights on disk, kept for a moment (the Needs panel and
    // the Get ready sheet ask for each row).
    const QList<OnDiskUse> &onDiskNow() const;
    // The uses that make `chosen` ready and nothing else is missing (no pack to get): what a card click opens with. Empty otherwise.
    // The files a template opens with: with "Ask me" only when they cover every missing model, else (partial) whatever is covered (#618).
    QList<OnDiskUse> coveringUses(const Template &chosen, bool partial = false) const;
    // The setting use_on_disk is "use" (the default): the file is used by itself and said, instead of asked about.
    bool autoUseOn() const;
    // The one place an open is asked for (a file, a template, a template with the person's files): the open asked for last wins.
    void beginOpen(const QString &key);
    bool openWithUses(const Template &chosen, const QList<OnDiskUse> &uses, std::function<void(bool)> opened);
    ChoiceFacts choiceFacts() const;
    // Runs `what` now, or when the Get ready sheet has closed.
    void after(std::function<void()> what);
    // `replace`: a file at `path` may be replaced (the dialog asked, or it is the tab's own).
    bool saveTab(int index, const QString &path, bool replace = true);
    void snapshotCurrent();
    void refreshUnsaved();
    void refreshRegistry();
    bool isPristine(int index) const;
    QString untitledName() const;
    void setNotice(const QString &text, const QString &title = {}, const QVariantList &lines = {});
    void showMissing(); // the shown tab's own line: what it lacks, or nothing
    void analyze(const Document &document, const QString &title);
    // Opens the Get ready sheet when the shown workflow lacks packs or models it can get (#379).
    void offerReadiness();
    // What the banner offers to download: its button's text, the models, and where they may go.
    struct DownloadOffer {
        QString text;
        QJsonArray models; // the workflow's, as Document::models() gives them
        QVariantList roots;
        QString root; // where they go (ModelLibrary::fitDownloadRoot)
        QVariantList packs; // each missing pack it says where to get: {id, source, ref, text}
    };
    // The banner's line on the nodes and models of `document` that are not here, empty for none;
    // with what it may offer to download.
    // The first pack the shown tab's template carries that `document` still needs, as the banner
    // offers it: id, source (the folder in the template), ref (empty), text. Empty for none.
    QVariantMap carriedPackOffer(const Document &document) const;
    // The same for `pack`, and the recorded source of a pack that is not installed at all (4.3).
    QVariantMap packNeedOf(const Document &document, const QString &pack) const;
    QString missingNotice(const Document &document, const QString &title, DownloadOffer *offer = nullptr) const;
    // The shown workflow's missing line and offer again, after its models may have changed.
    // The banner shows it when it showed the last one, or `force`.
    void refreshMissing(bool force);
    // The library with its download root fitted to `models`' missing ones that have a source,
    // and those.
    QList<MissingModel> downloadable(const QJsonArray &models, ModelLibrary &library) const;
    // Plans the downloads of `models`' missing ones that have a source and queues them.
    void startDownloads(const QJsonArray &models, const QString &what);
    void startDownloads(QList<MissingModel> missing, const QString &what);
    // lacking() and modelsForRun(): `exact` waits for this machine's device when it was never found; `byName` gets unreadByName's.
    StandIns lookFor(const QJsonArray &models, FileHashes &hashes, bool exact, QList<OnDiskUse> *offered, QList<OnDiskUse> *byName) const;
    void askForDevice() const; // off the window's thread; templatesChanged() when it is found
    // Adds the packs not asked about yet to pendingTrust; true when one was added.
    bool addPendingTrust(const QList<PackUse> &uses);
    static QString toPath(const QString &pathOrUrl);

    CanvasModel *m_canvas;
    ImageInputs *m_images;
    const Registry *m_registry;
    CommandRegistry *m_commands;
    QList<TemplateRoot> m_templateRoots;
    RecoveryStore m_recovery;
    TrustStore m_trust;
    std::function<Errors(Registry &)> m_registerProviders;
    RunView m_runView;
    std::function<QString()> m_activeCanvas;
    QTimer m_timer;
    std::vector<Tab> m_tabs;
    QString m_tabColorsPath;
    QHash<QString, int> m_tabColors; // by file path
    int freeTabColor() const;
    void rememberTabColor(const Tab &tab);
    int m_current = -1;
    QString m_closeAfterSave; // the id of the tab to close once its save-as succeeds
    QVariantList m_recoverable;
    QVariantList m_pendingTrust;
    QString m_notice;
    QString m_noticeTitle;     // a swap's banner (SwapNotice): its title and lines, with `m_notice` its whole text
    QVariantList m_noticeLines;
    QString m_noticeTab;                   // the tab a swap's banner is about
    QHash<QString, SwapNotice> m_tabSwaps; // a swap's banner of a tab not shown, shown again with its tab
    QString m_projectName;
    QString m_sessionPath;
    bool m_sessionEnabled = false;
    bool m_sessionLive = false; // restoreSession() has run
    QTimer m_sessionTimer;
    bool m_sessionWarned = false;
    void scheduleSession();
    // The last missing-nodes line, to tell it from the banner's other lines on a reload.
    QString m_missingNotice;
    bool m_refreshingHostLists = false;
    DownloadOffer m_offer; // what goes with m_missingNotice
    Errors m_refused;      // models of the downloads under way that could not be planned
    ModelDownloads *m_downloads;
    mutable ModelWorkers m_work; // reads the hash of a file chosen in place of a missing model (#605)
    std::unique_ptr<GraphDestination> m_graphDestination;
    std::unique_ptr<ModelChoice> m_choice; // after m_work: it is gone before the worker stops
    mutable QList<OnDiskUse> m_onDisk; // onDiskNow()'s answer
    mutable QByteArray m_onDiskKey;
    mutable QElapsedTimer m_onDiskAge;
    Uses m_openUses; // the files a template opens with (openWithUses)
    mutable bool m_deviceAsked = false;
    QSet<QString> m_unreadable; // files readModel could not read: they stand in for nothing
    QList<std::function<void()>> m_afterSheet;
    ReadinessSheet *m_readiness;
    QString m_readyTabId; // the tab the Get ready sheet was opened for
    ModelSource m_source; // empty: listOfferedModels
    QList<ListedModel> m_served; // what the providers offered at the last loadHostModels()
    // The cache of cachedTemplates() and its read in slices (TemplateRead, workflows.cpp).
    struct TemplateRead;
    std::unique_ptr<TemplateRead> m_templateRead;
    bool m_templateReadWanted = false; // a read is to start at the next slice
    bool m_templateReadAgain = false;  // asked for, or changed, during the read under way: another read follows it
    QTimer m_templateSlice;
    QTimer m_templateRestart; // the changes of 100 ms are one read again (templatesChanged may come in bursts)
    QByteArray m_folderSettings, m_useSetting; // what settingsChanged() saw last
    QVariantList m_templateCards;
    QList<Template> m_templateList; // what m_templateCards were read from
    bool m_templatesKnown = false;
    void restartTemplateRead(); // what the cards say may have changed: read again, within 100 ms
    void requestTemplateRead(); // a read now, or after the one under way
    void readTemplateSlice();
    // "<pack id> <version>" the person answered "not now" for: a reload does not ask again.
    QSet<QString> m_trustDismissed;
};

// Wires the file commands of the keymap (file.new, file.open, file.save, file.save-as,
// file.close) to the workflows, and adds `file.open-clipboard`.
void registerFileCommands(CommandRegistry &registry, Workflows &workflows);

} // namespace fugue
