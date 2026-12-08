#pragma once

// The settings panel's model (spec 1.4, #51): settings.json and providers.json as the panel
// shows them, and every change it makes.
//
// QML only asks: each change goes through set(), the list and provider calls, which check the
// value here (never trusting the panel) and write the file at once; a refused change returns
// why and writes nothing. What applies live is pushed out from here: the language to the
// Translator, what new nodes start with to the CanvasModel, the corner radius to the Theme;
// the canvas binds `navigation`.
//
// Provider keys and other secret fields never reach QML: an instance shows only whether
// one is set. The panel sends a new one once, to setProviderField(), and it goes only to
// providers.json.

#include <QObject>
#include <QStringList>
#include <QUrl>
#include <QVariantList>
#include <QtQmlIntegration/qqmlintegration.h>
#include <functional>

#include "engine/place_policy.h"
#include "engine/providers.h"
#include "engine/tailnet.h"
#include "settings/cache_model.h"
#include "settings/host_updates.h"
#include "settings/model_setup.h"
#include "settings/packs_model.h"
#include "settings/provider_checker.h"
#include "settings/runpod_model.h"
#include "engine/settings.h"

class CanvasModel;
class Theme;
class Translator;

namespace fugue {

class CommandRegistry;
class Registry;
struct ProviderPreset;

class SettingsModel : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through App")
    Q_PROPERTY(QString path READ path CONSTANT)
    Q_PROPERTY(QString navigation READ navigation NOTIFY changed)
    Q_PROPERTY(QString language READ language NOTIFY changed) // empty: follow Omarchy
    // {code, name} for each shipped catalog, the name in its own language.
    Q_PROPERTY(QVariantList languages READ languages CONSTANT)
    // The folders in effect, with ~ for the home folder, and whether each is the default.
    Q_PROPERTY(QString outputFolder READ outputFolder NOTIFY changed)
    Q_PROPERTY(bool outputFolderIsDefault READ outputFolderIsDefault NOTIFY changed)
    Q_PROPERTY(QString inputsFolder READ inputsFolder NOTIFY changed)
    Q_PROPERTY(QString wildcardsFolder READ wildcardsFolder NOTIFY changed)
    Q_PROPERTY(bool inputsFolderIsDefault READ inputsFolderIsDefault NOTIFY changed)
    Q_PROPERTY(QStringList modelPaths READ modelPaths NOTIFY changed)
    Q_PROPERTY(QStringList packPaths READ packPaths NOTIFY changed)
    // model_folder_kinds: what each extra model folder is set to hold, by its path (#86).
    Q_PROPERTY(QVariantMap modelFolderKindsSet READ modelFolderKindsSet NOTIFY changed)
    Q_PROPERTY(QString newSeed READ newSeed NOTIFY changed)
    Q_PROPERTY(QString embedWorkflow READ embedWorkflow NOTIFY changed)
    Q_PROPERTY(QString pictureMode READ pictureMode NOTIFY changed)
    Q_PROPERTY(QString stepPreview READ stepPreview NOTIFY changed)
    Q_PROPERTY(QString useOnDisk READ useOnDisk NOTIFY changed)
    // The Corners slider takes Omarchy's window rounding as its base (look_corners_omarchy, #467; it replaced corner_radius).
    Q_PROPERTY(bool lookCornersOmarchy READ lookCornersOmarchy NOTIFY changed)
    // How frosted the kit's controls over a picture are, 0 (off) to 1 (docs/canvas-look.md "Drift kit"); the theme's look follows it live.
    Q_PROPERTY(double frost READ frost NOTIFY changed)
    // The kit's three look factors, 0 to 1 (docs/canvas-look.md 20.13); the theme's look follows them live.
    Q_PROPERTY(double lookColour READ lookColour NOTIFY changed)
    Q_PROPERTY(double lookGlow READ lookGlow NOTIFY changed)
    Q_PROPERTY(double lookDepth READ lookDepth NOTIFY changed)
    Q_PROPERTY(double lookCorners READ lookCorners NOTIFY changed)
    // The look preset the six sliders (these five and Frost) stand for: "calm" (the defaults), "flat" or "custom". Derived, not stored.
    Q_PROPERTY(QString lookPreset READ lookPreset NOTIFY changed)
    Q_PROPERTY(QVariantList lookPresets READ lookPresets CONSTANT) // [{value, text}] of the shipped presets
    Q_PROPERTY(double lookSpacing READ lookSpacing NOTIFY changed)
    Q_PROPERTY(QString nodeStyle READ nodeStyle NOTIFY changed) // "compact" or "flat": the node card's face (#466)
    // The hover magnifier (#74, #123): off unless turned on; the canvas binds it.
    Q_PROPERTY(bool hoverMagnifier READ hoverMagnifier NOTIFY changed)
    // Reopen the last session's saved tabs at start (#212): on unless turned off; the window follows it live.
    Q_PROPERTY(QString startWith READ startWith NOTIFY changed)
    Q_PROPERTY(bool restoreTabs READ restoreTabs NOTIFY changed)
    // Fetch new templates from fugue-workflows on its own (#699): on unless turned off. templatesStatus is the
    // "Last checked" line, or the last error.
    Q_PROPERTY(bool fetchTemplates READ fetchTemplates NOTIFY changed)
    Q_PROPERTY(QString templatesStatus READ templatesStatus NOTIFY changed)
    // The cache limits (#141): GB of results and of previews (0: no limit), runs kept past a week.
    Q_PROPERTY(double cacheResultsGb READ cacheResultsGb NOTIFY changed)
    Q_PROPERTY(double cacheThumbnailsGb READ cacheThumbnailsGb NOTIFY changed)
    Q_PROPERTY(int runsKept READ runsKept NOTIFY changed)
    // Where each setting's value comes from (spec 1.4.2), by key: "inherited" (the Default project's, shown
    // with the tag "Inherited from Default"), "override" (this project's own value over one the Default has:
    // useDefault() takes it back), "own" or "built-in". Only a project that inherits the key's class has
    // "inherited" or "override".
    Q_PROPERTY(QVariantMap origins READ origins NOTIFY changed)
    // The folders of the Default project this project reads and never writes: its models folder and
    // model_paths (when `models` is inherited), its packs folder and pack_paths (when `packs` is); ~ for home.
    Q_PROPERTY(QStringList inheritedModelPaths READ inheritedModelPaths NOTIFY changed)
    // Where downloaded models go (`download_folder`, spec 8.9, #379): the folder in effect (Fugue's own when unset) and the
    // folders that can be chosen, each {path, title}: Fugue's own and the model folders it may write in.
    Q_PROPERTY(QString downloadFolder READ downloadFolder NOTIFY changed)
    Q_PROPERTY(QVariantList downloadFolders READ downloadFolders NOTIFY changed)
    Q_PROPERTY(QStringList inheritedPackPaths READ inheritedPackPaths NOTIFY changed)
    // What is wrong with settings.json, one line each, and whether the panel may write it.
    Q_PROPERTY(QStringList problems READ problems NOTIFY changed)
    Q_PROPERTY(bool writable READ writable NOTIFY changed)

    Q_PROPERTY(QString providersPath READ providersPath CONSTANT)
    // One map per instance, in preference order: name, type, address, enabled, keySet,
    // saved (false for a default not yet in providers.json), fields (the module's own
    // settings: name, secret, value (empty for a secret), set).
    Q_PROPERTY(QVariantList providers READ providers NOTIFY providersChanged)
    // The Test of each ssh host, by instance name: {state: "running" | "ok" | "error", text, hint, command (a shell command that fixes it, "" when none)} (testProvider).
    Q_PROPERTY(QVariantMap providerTests READ providerTests NOTIFY providerTestsChanged)
    // Why providers.json cannot be read; the providers page is read-only while it is set.
    Q_PROPERTY(QString providersProblem READ providersProblem NOTIFY providersChanged)
    // The Packs page: install, trust and remove (#25).
    Q_PROPERTY(fugue::PacksModel *packs READ packs CONSTANT)
    // The Cache page: sizes, Clear and the automatic cleaning (#141).
    Q_PROPERTY(fugue::RunPodModel *runpod READ runpod CONSTANT)
    Q_PROPERTY(fugue::CacheModel *cache READ cache CONSTANT)
    // "Update <host>" of the hosts `fugue pair` set up (spec 8.7): an offer, its progress and how it ended, by instance name.
    Q_PROPERTY(fugue::HostUpdates *hostUpdates READ hostUpdates CONSTANT)
    // settings.json's update_hosts: such a host is updated on its own when its helper is another engine build.
    Q_PROPERTY(bool updateHosts READ updateHosts NOTIFY changed)
    // settings.json's run_on, "Run AI nodes on" (#941): the value, the places it can be set to ([{value, text}]: the run bar's Default for
    // AI nodes' targets) and the name it holds that is not set up any more (Automatic is used).
    Q_PROPERTY(QString runOn READ runOn NOTIFY changed)
    Q_PROPERTY(QVariantList runOnPlaces READ runOnPlaces NOTIFY placesChanged)
    Q_PROPERTY(QString runOnMissing READ runOnMissing NOTIFY placesChanged)
    // The first-run model folder setup, and Settings > Folders > Find model folders… (spec 8.9, #619).
    Q_PROPERTY(fugue::ModelSetup *modelSetup READ modelSetup CONSTANT)
    // Whether the computer field of "Run AI models on another computer" lists the Tailscale network (readTailnet): only when tailscale
    // is there; without it the field is a plain text box.
    Q_PROPERTY(bool tailnetOffered READ tailnetOffered NOTIFY tailnetChanged)

public:
    // `settingsFile` and `providersFile` are settings.json and providers.json (the standard
    // paths when empty).
    explicit SettingsModel(const QString &settingsFile = {}, const QString &providersFile = {},
                           QObject *parent = nullptr);

    // Where the settings that apply live go. Any may be null. Each gets the current values
    // at once.
    void attach(Translator *translator, CanvasModel *canvas, const Registry *registry = nullptr,
                Theme *theme = nullptr);
    // app.settings opens the panel; cache.clear-previews opens it on the Cache page with the
    // question for the previews; the keymap page opens files with `openUrl`.
    void registerCommands(CommandRegistry &registry, std::function<void(const QUrl &)> openUrl);

    QString path() const { return m_path; }
    // The settings that can be inherited read as the session sees them (the project's, else the Default's).
    QString navigation() const { return m_effective.settings.navigation; }
    QString language() const { return m_effective.settings.language; }
    QVariantList languages() const;
    QString outputFolder() const;
    bool outputFolderIsDefault() const { return m_file.settings.outputFolder.isEmpty(); }
    QString inputsFolder() const;
    // Where Dynamic Prompt reads __wildcard__ files (spec 14.1): the data folder's wildcards/, ~ for home.
    QString wildcardsFolder() const;
    bool inputsFolderIsDefault() const { return m_file.settings.inputsFolder.isEmpty(); }
    QStringList modelPaths() const { return m_file.settings.modelPaths; }
    QStringList packPaths() const { return m_file.settings.packPaths; }
    QString newSeed() const { return m_effective.settings.newSeed; }
    QString embedWorkflow() const { return m_effective.settings.embedWorkflow; }
    QString pictureMode() const { return m_effective.settings.pictureMode; } // smart, sinks or all (#263)
    QString stepPreview() const { return m_effective.settings.stepPreview; } // off, fast, tae or vae (#297)
    QString useOnDisk() const { return m_effective.settings.useOnDisk; } // use or ask (#618)
    bool lookCornersOmarchy() const { return m_effective.settings.lookCornersOmarchy; }
    double frost() const { return m_effective.settings.frost; }
    double lookColour() const { return m_effective.settings.lookColour; }
    double lookGlow() const { return m_effective.settings.lookGlow; }
    double lookDepth() const { return m_effective.settings.lookDepth; }
    QString lookPreset() const;
    QVariantList lookPresets() const;
    // Sets the six sliders to a preset ("calm" or "flat"); "" on success.
    Q_INVOKABLE QString applyLookPreset(const QString &preset);
    // Makes look.json in the config folder with every parameter at its default when it is absent; its path.
    Q_INVOKABLE QString createLookFile() const;
    // Opens look.json (made first when absent) in the desktop's editor.
    Q_INVOKABLE void openLookFile();
    double lookCorners() const { return m_effective.settings.lookCorners; }
    double lookSpacing() const { return m_effective.settings.lookSpacing; }
    QString nodeStyle() const { return m_effective.settings.nodeStyle; }
    bool hoverMagnifier() const { return m_effective.settings.hoverMagnifier; }
    QString startWith() const { return m_effective.settings.startWith; } // graph, apps or templates
    bool restoreTabs() const { return m_effective.settings.restoreTabs; }
    bool fetchTemplates() const { return m_effective.settings.fetchTemplates; }
    QString templatesStatus() const;
    // The feed finished a try (or was never run): the status line reads again.
    void templatesChecked() { emit changed(); }
    QVariantMap origins() const;
    QStringList inheritedModelPaths() const;
    QString downloadFolder() const;
    QVariantList downloadFolders() const;
    QStringList inheritedPackPaths() const;
    double cacheResultsGb() const { return m_file.settings.cacheResultsGb; }
    double cacheThumbnailsGb() const { return m_file.settings.cacheThumbnailsGb; }
    int runsKept() const { return m_file.settings.runsKept; }
    QStringList problems() const { return m_effective.problems; }
    bool writable() const { return m_file.writable; }

    QString providersPath() const { return m_providersPath; }
    QVariantList providers() const;
    QString providersProblem() const { return m_providersProblem; }
    PacksModel *packs() { return &m_packs; }
    RunPodModel *runpod() { return &m_runpod; }
    CacheModel *cache() { return &m_cache; }
    ModelSetup *modelSetup() { return &m_modelSetup; }
    const Registry *types() const { return m_types; }
    // "done" or "skipped" once the first-run offer was answered; empty before (this session's own file only).
    QString modelsSetup() const { return m_file.settings.modelsSetup; }
    // The first-run setup's one yes (#619): `folders` are {path, kind ("layout" or a type id), on}; each on one not yet a root is added
    // (pinned to its kind), each off one that is an own root is removed; `download` is where new downloads go ("" or Fugue's own: the
    // default). `markDone` also writes models_setup "done". One read and one atomic write of this session's own settings.json (a
    // project's own file in a project). Returns {error, added, removed, vanished}: a folder that is gone or already a root is not added.
    // `policy`: a root it may not touch (a place left off, a network) is taken as it is, with no stat.
    QVariantMap applyModelSetup(const QVariantList &folders, const QString &download, bool markDone, const PlacePolicy &policy = PlacePolicy());
    // Writes only models_setup ("done" or "skipped"). "" or why not.
    Q_INVOKABLE QString markModelSetup(const QString &state);

    // Sets one setting (a settings.json key) and writes the file. For a folder, empty text
    // goes back to the default; a folder may be text or the folder picker's URL. Empty when done,
    // else why not (nothing is written).
    Q_INVOKABLE QString set(const QString &key, const QVariant &value);
    // Adds a folder to, or removes one from, model_paths or pack_paths.
    Q_INVOKABLE QString addPath(const QString &key, const QVariant &path);
    Q_INVOKABLE QString removePath(const QString &key, int index);
    // What the panel says when asked to remove a folder this project inherits from the Default: the refusal,
    // naming the Default as the place to change it. Nothing is written.
    Q_INVOKABLE QString removeInheritedPath(const QString &key, const QString &path);
    // Takes this project's own value of a setting away, so the Default's shows through again.
    Q_INVOKABLE QString useDefault(const QString &key);
    // What an extra model folder holds (#86): "" (found by its files), "layout" or a model type
    // id, as model_folder_kinds says; setting "" takes the folder's entry out.
    Q_INVOKABLE QString modelFolderKind(const QString &path) const;
    QVariantMap modelFolderKindsSet() const;
    Q_INVOKABLE QString setModelFolderKind(const QString &path, const QString &kind);
    // What a folder's files say it holds, as a person reads it ("LoRAs").
    Q_INVOKABLE QString modelFolderFound(const QString &path) const;
    // The kinds a folder can be set to hold: {value, text}, "" first.
    Q_INVOKABLE QVariantList modelFolderKinds() const;
    // Reads both files again.
    Q_INVOKABLE void reload();

    // Provider instances: each change writes every effective instance to providers.json
    // (mode 0600), defaults included. `field` is name, address, enabled, key or one of the
    // module's settings; an empty key or secret clears it.
    Q_INVOKABLE QString setProviderField(int row, const QString &field, const QVariant &value);
    // The well-known services of "Add a computer or service" (provider_presets.h), translated now. addPreset() adds an instance from
    // one: its name (a second one is "fal.ai 2"; a RunPod entry is named by its GPU and region, "RunPod 3090"), type, address and
    // settings; the key is the person's to type. `address` is the preset's own when it has `addressFirst` (a helper by address: an empty
    // one is refused), else unused. Returns "" or why not.
    Q_INVOKABLE QVariantList providerPresets() const;
    // `address` is what was typed on the preset's row: a helper's address, or an ssh host's destination (as the Destination field takes it).
    Q_INVOKABLE QString addPreset(const QString &id, const QString &address = QString());
    // The name addPreset(id, address) gives the entry it adds now: an ssh host is named by the machine of its destination.
    Q_INVOKABLE QString presetName(const QString &id, const QString &address = QString()) const;
    // Where the focus goes in the row Add just made: "providerAddress-#" (the address is missing), "providerKey-#" (the key is; RunPod's
    // only while no RunPod key is saved, since one serves every entry) or "header".
    Q_INVOKABLE QString presetFocus(const QString &id) const;
    // The model folders of an ssh host's row (the host's own, as its last list shows them, when the row has none set): add one by its
    // path on the host, or remove the one at `index` of the row's `hostFolders`. Both write the row's `models` field. "" or why not.
    Q_INVOKABLE QString addHostFolder(int row, const QString &path);
    Q_INVOKABLE QString removeHostFolder(int row, int index);
    // Whether a provider (an entry of `providers` or `providerPresets()`) answers the search box: every word starts a word of its name,
    // description, privacy line, where it runs, group title, "Free tier" or model families. An empty query matches all.
    Q_INVOKABLE bool providerMatches(const QString &query, const QVariantMap &item) const;
    // Connects to an ssh host, runs describe and keeps one line in `providerTests`: the GPU, the helper and engine build and whether it
    // matches this Fugue, or why not (engine/ssh_check.h). Nothing else changes.
    // For a service on this computer or the person's network (an omarchy or Fugue helper address, a model server) it asks the service
    // again now (the same describe the page makes when it opens) and its line says what came.
    Q_INVOKABLE void testProvider(const QString &name);
    // The page opens: asks each service on this computer or the person's network that has no fresh answer (provider_checker.h). Quiet,
    // bounded, and never waited for: the lines say "Checking…" and change when the answers come.
    Q_INVOKABLE void checkProviders();
    // The computers of the Tailscale network for the computer field (engine/tailnet.h), read now, once, when the field opens: {state:
    // "running" | "loggedOut" | "failed" | "notInstalled", detail (the raw error), devices (phones and tablets, not listed), rows: [{name,
    // line, online, choosable, added (the entry already on it)}]}. Nothing is kept.
    Q_INVOKABLE QVariantMap readTailnet() const;
    bool tailnetOffered() const { return m_tailnetOffered; }
    void setTailnetRunner(TailnetRunner runner, bool offered = true); // a test gives a fake tailscale
    ProviderChecker *providerChecker() { return &m_checker; } // a test gives it a fake service
    QVariantMap providerTests() const { return m_tests; }
    HostUpdates *hostUpdates() { return &m_hostUpdates; }
    bool updateHosts() const { return m_effective.settings.updateHosts; }
    QString runOn() const { return m_effective.settings.runOn; }
    QVariantList runOnPlaces() const;
    QString runOnMissing() const;
    Q_INVOKABLE QString removeProvider(int row);
    // The trash's "Uninstall": the entry stops being used for AI nodes (no run opens a session to it meanwhile), then HostUpdates takes the
    // helper off its host; a failure puts `enabled` back as it was. The page removes the entry once it went well (HostUpdates::uninstalled).
    Q_INVOKABLE QString uninstallHelper(int row);
    Q_INVOKABLE QString moveProvider(int row, int to);
    // The machine of the entry at `row`, as a block, one machine up (-1) or down (1).
    Q_INVOKABLE QString moveMachine(int row, int delta);

    // The keymap page: opens keybindings.json in the user's editor, first writing an empty
    // diff when there is none, and reads it again into the registry.
    Q_INVOKABLE void openKeymap();
    Q_INVOKABLE void reloadKeymap();

signals:
    void changed();
    void providersChanged();
    void placesChanged(); // the setting or the providers
    void providerTestsChanged();
    void tailnetChanged();

private:
    QJsonObject presetSettings(const ProviderPreset &preset) const; // what a new entry of `preset` starts with
    QString setSshDestination(ProviderInstance &instance, const QString &typed) const;
    QVariantMap m_tests;
    TailnetRunner m_tailnetRunner = tailscaleRunner();
    bool m_tailnetOffered = tailscaleInstalled();
    QSet<QString> m_enableAfterFailedUninstall; // entries the uninstall turned off: back on if it fails
    QHash<QString, qint64> m_installFailedAt; // when each host's last install failed, to tell it from a newer Test (engine/provider_todo.h)
    QVariantMap m_testBeforeInstall; // the Test line an install replaced, put back if the install fails
    void loadSettings();
    void loadProviders();
    void pushLive();
    QString saveProviders(const QList<ProviderInstance> &instances);
    QByteArray providersSnapshot() const;
    HostUpdates::Seams hostUpdateSeams();

    PacksModel m_packs;
    CacheModel m_cache;
    ModelSetup m_modelSetup{this};
    QString m_path;
    QString m_providersPath;
    SettingsFile m_file;
    SettingsFile m_base;            // the Default project's file, read only when the project inherits a class
    EffectiveSettings m_effective;  // m_file layered over m_base (spec 1.4.2)
    QList<ProviderInstance> m_instances;
    RunPodModel m_runpod{[this] { return m_instances; }, this}; // after m_instances: it reads them
    ProviderChecker m_checker{this};
    HostUpdates m_hostUpdates{hostUpdateSeams(), this};           // after m_instances and m_providersPath, which its seams read
    bool m_providersSaved = false;
    // What m_instances was read from (providersSnapshot()), to tell an edit made outside
    // the panel since.
    QByteArray m_providersSnapshot;
    QString m_providersProblem;
    Translator *m_translator = nullptr;
    CanvasModel *m_canvas = nullptr;
    Theme *m_theme = nullptr;
    CommandRegistry *m_registry = nullptr;
    const Registry *m_types = nullptr; // the node types and port types, for what a folder holds
    std::function<void(const QUrl &)> m_openUrl;
};

} // namespace fugue
