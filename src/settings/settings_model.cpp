#include "settings/settings_model.h"

#include "engine/cost_estimate.h"
#include "engine/remote_consent.h"
#include "settings/provider_lifecycle.h"
#include "engine/spend_ledger.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QLocale>
#include <QDate>
#include <QDateTime>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>

#include "canvas/canvas_model.h"
#include "commands/command_registry.h"
#include "engine/atomic_file.h"
#include "engine/helper_provider.h"
#include "engine/host_folders.h"
#include "engine/host_models.h"
#include "engine/node_picture.h"
#include "engine/omarchy_provider.h"
#include "engine/json.h"
#include "engine/model_library.h"
#include "engine/pack_loader.h"
#include "engine/paths.h"
#include "engine/project.h"
#include "engine/provider_check.h"
#include "engine/provider_machine.h"
#include "engine/provider_todo.h"
#include "engine/providers_file.h"
#include <QPointer>
#include "engine/run_targets.h"
#include "engine/runpod.h"
#include "engine/ssh_check.h"
#include "engine/ssh_session.h"
#include "engine/template_feed.h"
#include "engine/template_search.h"
#include "settings/provider_presets.h"
#include "look_params.h"
#include "theme.h"
#include "translator.h"
#include "workflow/readiness_sheet.h"

namespace fugue {

namespace {

// ~ for the home folder, as the panel shows a path.
QString tilde(const QString &path) {
    const QString home = QDir::homePath();
    if (path == home)
        return QStringLiteral("~");
    if (path.startsWith(home + QLatin1Char('/')))
        return QLatin1Char('~') + path.mid(home.size());
    return path;
}

// A path from the panel: typed text, or the folder picker's file:// URL.
QString pathText(const QVariant &value) {
    if (value.typeId() == QMetaType::QUrl)
        return value.toUrl().toLocalFile();
    const QString text = value.toString();
    return text.startsWith(QLatin1String("file:")) ? QUrl(text).toLocalFile() : text;
}

// The path to write: ~ kept as typed, else cleaned.
QString folderValue(const QString &typed) {
    const QString path = typed.trimmed();
    return tilde(QDir::cleanPath(expandHome(path)));
}

struct ModuleField {
    QString name;
    bool secret;
    QString label = {};   // shown instead of the name when set
    QString hint = {};    // one dim line under the label
    bool advanced = false; // folded under the card's Advanced disclosure
    bool isBool = false;   // a switch; on is stored as true, off removes the setting
    bool required = false; // the service cannot run without it (Cloudflare's account id): the status says "Needs the account id"
    QString defaultValue = {}; // what an empty setting means: the field shows it, and a typed value equal to it is not stored (it follows the build)
};

// The settings a provider module declares beyond name, type, address, key and enabled (8.8).
// omarchy declares none; fugue-helper declares idle_timeout_s (engine/helper_provider.h); http declares
// api, image_models, text_models and timeout_s (engine/http_provider.h). A
// field the file holds that no module declares is shown as it is, secret when its name says so.
QList<ModuleField> moduleFields(const ProviderInstance &instance, bool found) {
    static const QRegularExpression secretName(QStringLiteral("key|token|secret|password"),
                                               QRegularExpression::CaseInsensitiveOption);
    QList<ModuleField> fields;
    if (found)
        return fields; // the system provides it and Fugue only reads it: nothing here to set
    // A helper on another machine runs as its host's own service and ends itself: Fugue never stops it by a timer, so the idle setting would do nothing there.
    const bool helperHere = instance.type == QLatin1String("fugue-helper") && instance.address.isEmpty();
    if (helperHere)
        fields.append({QStringLiteral("idle_timeout_s"), false, QCoreApplication::translate("fugue::SettingsModel", "Stop when idle (seconds)"),
                       QCoreApplication::translate("fugue::SettingsModel", "No job for this long stops the helper; 0 is never"), false, false, false, QStringLiteral("600")});
    if (instance.type == QLatin1String("fal")) {
        // fal's settings (spec 8.7, The `fal` provider). The queue address is advanced too: leave it empty for fal's own.
        fields.append({QStringLiteral("image_models"), false, QCoreApplication::translate("fugue::SettingsModel", "More models"), QCoreApplication::translate("fugue::SettingsModel", "Extra endpoint ids, separated by commas"), true, false});
        fields.append({QStringLiteral("store_io"), false, QCoreApplication::translate("fugue::SettingsModel", "Let fal.ai keep my pictures"),
                       QCoreApplication::translate("fugue::SettingsModel", "When off, fal.ai is asked to delete them after the run"), false, true});
        fields.append({QStringLiteral("rest_address"), false, QCoreApplication::translate("fugue::SettingsModel", "Storage address"), QCoreApplication::translate("fugue::SettingsModel", "Empty is https://rest.fal.ai"), true, false});
        fields.append({QStringLiteral("timeout_s"), false, QCoreApplication::translate("fugue::SettingsModel", "Timeout (seconds)"), QCoreApplication::translate("fugue::SettingsModel", "Empty is 300"), true, false});
        fields.append({QStringLiteral("poll_ms"), false, QCoreApplication::translate("fugue::SettingsModel", "Poll interval (ms)"), QCoreApplication::translate("fugue::SettingsModel", "Empty is 500"), true, false});
    }
    if (instance.type == QLatin1String("gemini")) {
        // Gemini's settings (spec 8.7, The `gemini` provider). The address is advanced: leave it empty for Google's own.
        fields.append({QStringLiteral("image_models"), false, QCoreApplication::translate("fugue::SettingsModel", "More models"), QCoreApplication::translate("fugue::SettingsModel", "Extra model ids, separated by commas"), true, false});
        fields.append({QStringLiteral("timeout_s"), false, QCoreApplication::translate("fugue::SettingsModel", "Timeout (seconds)"), QCoreApplication::translate("fugue::SettingsModel", "Empty is 300"), true, false});
    }
    if (instance.type == QLatin1String("replicate")) {
        // Replicate's settings (spec 8.7, The `replicate` provider). The address is advanced too: leave it empty for Replicate's own.
        fields.append({QStringLiteral("image_models"), false, QCoreApplication::translate("fugue::SettingsModel", "More models"), QCoreApplication::translate("fugue::SettingsModel", "Extra official model ids (owner/name), separated by commas"), true, false});
        fields.append({QStringLiteral("timeout_s"), false, QCoreApplication::translate("fugue::SettingsModel", "Timeout (seconds)"), QCoreApplication::translate("fugue::SettingsModel", "Empty is 300"), true, false});
        fields.append({QStringLiteral("poll_ms"), false, QCoreApplication::translate("fugue::SettingsModel", "Poll interval (ms)"), QCoreApplication::translate("fugue::SettingsModel", "Empty is 500"), true, false});
    }
    if (instance.type == QLatin1String("cloudflare")) {
        // Cloudflare's settings (spec 8.7, The `cloudflare` provider): the account id sits beside the token, the rest is advanced.
        fields.append({QStringLiteral("account_id"), false, QCoreApplication::translate("fugue::SettingsModel", "Account id"), QCoreApplication::translate("fugue::SettingsModel", "On the dash.cloudflare.com overview page"), false, false, true});
        fields.append({QStringLiteral("image_models"), false, QCoreApplication::translate("fugue::SettingsModel", "More models"), QCoreApplication::translate("fugue::SettingsModel", "Extra @cf/ model ids, separated by commas"), true, false});
        fields.append({QStringLiteral("timeout_s"), false, QCoreApplication::translate("fugue::SettingsModel", "Timeout (seconds)"), QCoreApplication::translate("fugue::SettingsModel", "Empty is 120"), true, false});
    }
    if (instance.type == QLatin1String("runpod")) {
        // The RunPod provider's settings (spec 8.12), with their defaults shown as values (RunPodSettings is the one source). The window
        // (RunPodRows.qml) lays them out itself: the GPU list is its picker, the key is the row's Key.
        const RunPodSettings defaults;
        const auto tr = [](const char *text) { return QCoreApplication::translate("fugue::SettingsModel", text); };
        fields.append({QStringLiteral("volume_id"), false, tr("Network volume"), tr("Its id, from RunPod or Make a volume below; empty for none"), false, false});
        fields.append({QStringLiteral("datacenter"), false, tr("Data center"), tr("Where the pod starts, such as EU-RO-1; empty is any data center. A network volume fixes it."), false, false});
        fields.append({QStringLiteral("idle_minutes"), false, tr("Stop when idle (minutes)"), tr("No job for this long ends the pod; with Fugue closed, the pod ends itself that long after the last connection"), false, false, false,
                       QString::number(defaults.idleMinutes)});
        fields.append({QStringLiteral("budget_usd"), false, tr("Budget per session (USD)"), tr("The pod is ended when it has cost this; 0 is no limit"), false, false, false,
                       QString::number(defaults.budgetUsd)});
        fields.append({QStringLiteral("gpus"), false, tr("GPU types"), tr("Ids in order of preference, separated by commas"), true, false});
        fields.append({QStringLiteral("cloud"), false, tr("Cloud"), tr("Secure: RunPod's data centers; network volumes need it. Community: third-party hosts, cheaper, no uptime guarantee"),
                       true, false, false, defaults.cloud});
        fields.append({QStringLiteral("image"), false, tr("Image"), tr("The image the pod starts from (Fugue's small pod image by default); Fugue installs its helper on it over ssh. A @sha256 digest pins it"), true, false, false, RunPodSettings::defaultImage()});
        fields.append({QStringLiteral("container_disk_gb"), false, tr("Container disk (GB)"), tr("Lost when the pod ends; models on a volume are kept"), true, false, false,
                       QString::number(defaults.containerDiskGb)});
    }
    if (instance.type == QLatin1String("ssh")) {
        // An ssh host (spec 8.7): the destination is the address, no key. Fugue's own defaults stay empty: the helper and the model folders
        // are found on the host. Numbers have a default so a typed word is refused.
        const auto tr = [](const char *text) { return QCoreApplication::translate("fugue::SettingsModel", text); };
        fields.append({QStringLiteral("jump"), false, tr("Jump host"), tr("Optional: a host to go through, as ssh's -J takes it"), false, false});
        fields.append({QStringLiteral("models"), false, tr("Model folders"), tr("On the host, separated by colons; empty is the usual ones (ComfyUI/models, fugue-models)"), false, false});
        fields.append({QStringLiteral("helper"), false, tr("Helper path"), tr("On the host; empty is the first installed of fugue-helper-cuda, -vulkan and -cpu in ~/.local/lib/fugue"), true, false});
        fields.append({QStringLiteral("cache"), false, tr("Fetch cache"), tr("A folder on the host that model downloads go to; empty is none, and models must already be on the host"), true, false});
        fields.append({QStringLiteral("cache_max_gb"), false, tr("Cache limit (GB)"), tr("Oldest downloads go first; 0 is no limit"), true, false, false, QStringLiteral("0")});
        fields.append({QStringLiteral("idle_timeout_s"), false, tr("Stop when idle (seconds)"), tr("No job for this long ends the helper on the host; 0 is never"), true, false, false, QStringLiteral("600")});
    }
    if (instance.type == QLatin1String("http")) {
        const auto tr = [](const char *text) { return QCoreApplication::translate("fugue::SettingsModel", text); };
        fields.append({QStringLiteral("api"), false, tr("Kind of server"), tr("Empty finds out by itself; or openai, or sdcpp"), true, false});
        fields.append({QStringLiteral("image_models"), false, tr("Image models"), tr("Names it serves, separated by commas; empty asks the server"), true, false});
        fields.append({QStringLiteral("text_models"), false, tr("Text models"), tr("Names it serves, separated by commas; empty asks the server"), true, false});
        fields.append({QStringLiteral("timeout_s"), false, tr("Give up after (seconds)"), tr("How long a request may go silent before the job fails; empty is 300"), true, false});
    }
    for (auto it = instance.settings.begin(); it != instance.settings.end(); ++it)
        if (it.key() != QLatin1String("monthly_budget_usd") && // a paid service's budget has its own row, not a field of the module (#403 part 4)
            !(instance.type == QLatin1String("fugue-helper") && it.key() == QLatin1String("idle_timeout_s") && !helperHere) && // dead for a helper on another machine: kept in the file, not shown
            !it.value().isObject() && !it.value().isArray() && // not editable as text: the `managed` mark of a host Fugue set up
            !std::any_of(fields.begin(), fields.end(), [&](const ModuleField &f) { return f.name == it.key(); }))
            fields.append({it.key(), secretName.match(it.key()).hasMatch()});
    return fields;
}

QString checkAddress(const QString &address) {
    if (address.isEmpty())
        return {};
    const QUrl url(address, QUrl::StrictMode);
    if (!url.isValid() || url.host().isEmpty()
        || (url.scheme() != QLatin1String("http") && url.scheme() != QLatin1String("https")))
        return QObject::tr("An address is an http:// or https:// URL, such as https://studio.example.ts.net.");
    return {};
}

} // namespace

SettingsModel::SettingsModel(const QString &settingsFile, const QString &providersFile, QObject *parent)
    : QObject(parent), m_path(settingsFile.isEmpty() ? settingsPath() : settingsFile),
      m_providersPath(providersFile.isEmpty() ? fugue::providersPath() : providersFile) {
    // What the Packs page shows follows the files: the pack folders of the settings change it.
    connect(this, &SettingsModel::changed, this, &SettingsModel::placesChanged);
    connect(this, &SettingsModel::providersChanged, this, &SettingsModel::placesChanged);
    connect(this, &SettingsModel::changed, &m_packs, &PacksModel::refresh);
    loadSettings();
    loadProviders();
    // An update that ended may have changed the entry; what a host said (a Test, a run) or update_hosts may change the offers.
    // An install in progress: the failure the last Test showed ("no helper at ...") is stale from the moment it starts.
    connect(&m_hostUpdates, &HostUpdates::started, this, [this](const QString &name, bool install) {
        if (!install)
            return;
        if (m_tests.value(name).toMap().value("state").toString() != QLatin1String("installing"))
            m_testBeforeInstall.insert(name, m_tests.value(name));
        m_tests.insert(name, QVariantMap{{"state", "installing"}, {"text", QString()}, {"hint", QString()}, {"command", QString()}});
        emit providerTestsChanged();
    });
    connect(&m_hostUpdates, &HostUpdates::finished, this, [this](const QString &name, bool ok, bool install) {
        if (ok) {
            m_testBeforeInstall.remove(name); // its Test said there was no helper (or an older one): the new helper answered, so the row is Ready
            m_tests.insert(name, QVariantMap{{"state", "ok"}, {"text", tr("Installed: the helper answers.")}, {"hint", QString()}, {"command", QString()}});
            emit providerTestsChanged();
        } else if (install) {
            m_installFailedAt.insert(name, QDateTime::currentMSecsSinceEpoch());
        }
        if (!ok && install && m_tests.value(name).toMap().value("state").toString() == QLatin1String("installing")) {
            const QVariant before = m_testBeforeInstall.take(name); // the Helper row says why it failed; the Test's own line (and its retry chip) come back
            if (before.isValid())
                m_tests.insert(name, before);
            else
                m_tests.remove(name);
            emit providerTestsChanged();
        }
        loadProviders();
        emit providersChanged();
        if (ok && install) // once: the folders and the fetch cache the host holds, as a Test shows them (that Test's own install is not repeated)
            testProvider(name);
    });
    connect(&m_hostUpdates, &HostUpdates::uninstalled, this, [this](const QString &name, bool ok) {
        if (!m_enableAfterFailedUninstall.remove(name) || ok)
            return;
        for (int at = 0; at < m_instances.size(); ++at)
            if (m_instances.at(at).name == name)
                setProviderField(at, QStringLiteral("enabled"), true); // the helper is still there: used as before
    });
    connect(this, &SettingsModel::providersChanged, &m_hostUpdates, &HostUpdates::refresh);
    connect(&m_checker, &ProviderChecker::changed, this, &SettingsModel::providersChanged); // a service answered, or did not: its line changes
    connect(this, &SettingsModel::providerTestsChanged, this, &SettingsModel::providersChanged); // a Test says whether a row is Ready, and what the host holds
    connect(this, &SettingsModel::changed, &m_hostUpdates, &HostUpdates::refresh);
    connect(this, &SettingsModel::providerTestsChanged, &m_hostUpdates, &HostUpdates::refresh);
    m_hostUpdates.refresh(); // with update_hosts on, a managed host of another build is updated from here, at the start
    // A pod that comes up or goes changes its row's status; a new volume is written into the instance's settings.
    connect(sshResolvedNotifier(), SIGNAL(changed()), this, SIGNAL(providersChanged())); // an ssh host's place on the network came in
    connect(&m_runpod, &RunPodModel::upChanged, this, &SettingsModel::providersChanged);
    connect(&m_runpod, &RunPodModel::keyReplaced, this, [this](const QString &problem) {
        if (problem.isEmpty())
            emit providersChanged(); // the key is saved: the rows read it again
    });
    connect(&m_runpod, &RunPodModel::defaultGpuChosen, this, [this](const QString &name, const QString &gpuId) {
        for (int row = 0; row < m_instances.size(); ++row)
            if (m_instances.at(row).name == name) {
                setProviderField(row, QStringLiteral("gpus"), gpuId);
                break;
            }
    });
    connect(&m_runpod, &RunPodModel::volumeCreated, this, [this](const QString &name, const QString &id, const QString &dataCenter) {
        for (int row = 0; row < m_instances.size(); ++row)
            if (m_instances.at(row).name == name) {
                setProviderField(row, QStringLiteral("volume_id"), id);
                setProviderField(row, QStringLiteral("datacenter"), dataCenter);
                break;
            }
    });
}

void SettingsModel::attach(Translator *translator, CanvasModel *canvas, const Registry *registry, Theme *theme) {
    m_packs.setRegistry(registry);
    m_types = registry;
    m_translator = translator;
    m_canvas = canvas;
    m_theme = theme;
    pushLive();
}

void SettingsModel::registerCommands(CommandRegistry &registry, std::function<void(const QUrl &)> openUrl) {
    m_registry = &registry;
    registry.setQuitBlocker([self = QPointer<SettingsModel>(this)] { return self && self->m_runpod.podRunning(); }); // a pod that bills is worth a question before the window goes
    m_openUrl = std::move(openUrl);
    registry.setHandler(QStringLiteral("app.settings"),
                        [&registry] { emit registry.windowRequested(QStringLiteral("app.settings")); });
    // The picture mode (#263), a preference: the View menu writes the same key as the panel, as a choice with a check.
    for (const PictureMode mode : {PictureMode::Smart, PictureMode::Sinks, PictureMode::All}) {
        const QString name = pictureModeName(mode);
        const QString id = QStringLiteral("view.picture-") + name;
        registry.setHandler(id, [this, name] { set(QStringLiteral("picture_mode"), name); });
        registry.setCheckedWhen(id, [this, name] { return pictureMode() == name; });
    }
    registry.setHandler(QStringLiteral("cache.clear-previews"),
                        [&registry] { emit registry.windowRequested(QStringLiteral("cache.clear-previews")); });
}

void SettingsModel::loadSettings() {
    m_file = readSettings(m_path);
    const QStringList inherits = sessionInherits();
    const bool layered = inherits.contains(settingClassName(SettingClass::Models))
                         || inherits.contains(settingClassName(SettingClass::Preferences));
    m_base = layered ? readSettings(baseSettingsPath()) : SettingsFile();
    m_effective = layerSettings(m_file, m_base, inherits, baseDataDir() + QStringLiteral("/models"));
}

QVariantMap SettingsModel::origins() const {
    const QStringList inherits = sessionInherits();
    QVariantMap map;
    for (const QString &key : settingKeys()) {
        const SettingOrigin origin = m_effective.origins.value(key, SettingOrigin::BuiltIn);
        QString name = origin == SettingOrigin::Default ? QStringLiteral("inherited")
                       : origin == SettingOrigin::Own   ? QStringLiteral("own")
                                                        : QStringLiteral("built-in");
        // An own value of a key the Default also sets, in a class this project inherits: it can be given up.
        const QString kind = settingClassName(settingClass(key));
        if (origin == SettingOrigin::Own && !kind.isEmpty() && inherits.contains(kind) && m_base.document.contains(key)
            && checkSetting(key, m_base.document.value(key)).isEmpty() && key != QLatin1String("model_paths")
            && key != QLatin1String("model_folder_kinds"))
            name = QStringLiteral("override");
        map.insert(key, name);
    }
    return map;
}

QStringList SettingsModel::inheritedModelPaths() const {
    QStringList list;
    if (m_effective.settings.inheritsModels)
        list << tilde(baseDataDir() + QStringLiteral("/models"));
    for (const QString &path : m_effective.settings.inheritedModelPaths)
        list << path;
    return list;
}

QStringList SettingsModel::inheritedPackPaths() const {
    QStringList list;
    for (const QString &path : fugue::inheritedPackPaths())
        list << tilde(path);
    return list;
}

QString SettingsModel::removeInheritedPath(const QString &key, const QString &path) {
    if (key != QLatin1String("model_paths") && key != QLatin1String("pack_paths"))
        return tr("%1 is not a list of folders.").arg(key);
    return tr("%1 is a folder this project inherits from the Default project, and is read-only here. Change it in the Default project "
              "(start Fugue without a project), or turn off inheriting %2 in Project settings.")
        .arg(path, key == QLatin1String("model_paths") ? tr("models") : tr("packs"));
}

QString SettingsModel::useDefault(const QString &key) {
    if (origins().value(key).toString() != QLatin1String("override"))
        return tr("%1 has no value of its own to give up.").arg(key);
    return set(key, QJsonValue(QJsonValue::Undefined));
}

QVariantList SettingsModel::runOnPlaces() const {
    QList<Candidate> candidates;
    for (const ProviderInstance &instance : m_instances) {
        Candidate candidate;
        candidate.instance = instance;
        candidate.description = Result<Description>(makeError(QStringLiteral("provider_unreachable"), QStringLiteral("Not asked.")));
        candidates.append(candidate);
    }
    QVariantList places;
    QStringList values;
    for (const RunTarget &target : workflowTargets(candidates, localHelperInstalled())) {
        const QString value = target.kind == QLatin1String("auto") ? QStringLiteral("auto") : target.name;
        const QString text = value == QLatin1String("auto") ? tr("Automatic") : value == QLatin1String("local") ? tr("This computer") : value;
        places.append(QVariantMap{{"value", value}, {"text", text}});
        values << value;
    }
    // What the file says stays shown when it is no choice any more: a provider turned off (the run is refused, naming it) or gone.
    if (const QString now = runOn(); !values.contains(now))
        places.append(QVariantMap{{"value", now}, {"text", runOnMissing().isEmpty() ? tr("%1 (disabled)").arg(now) : tr("%1 (not set up)").arg(now)}});
    return places;
}

QString SettingsModel::runOnMissing() const {
    // `true` for the GPU: only the name is read here, so Automatic is not resolved and no probe runs.
    return m_providersProblem.isEmpty() ? computerRunOn(runOn(), m_instances, true).missing : QString();
}

// providers.json as it is now, or (without one) the defaults it stands for, which follow
// Omarchy's paired hosts.
QByteArray SettingsModel::providersSnapshot() const {
    QFile file(m_providersPath);
    if (file.open(QIODevice::ReadOnly))
        return QByteArrayLiteral("file:") + file.readAll();
    if (file.exists())
        return QByteArrayLiteral("unreadable");
    return QByteArrayLiteral("defaults:") + writeJson(QJsonObject{{"providers", providerInstancesJson(defaultProviderInstances())}});
}

void SettingsModel::loadProviders() {
    m_instances.clear();
    m_providersProblem.clear();
    m_providersSnapshot = providersSnapshot();
    m_providersSaved = QFileInfo::exists(m_providersPath);
    const Result<QList<ProviderInstance>> loaded = loadProviderInstances(m_providersPath);
    if (loaded) {
        m_instances = loaded.value();
        for (const ProviderInstance &instance : std::as_const(m_instances))
            if (instance.type == QLatin1String("ssh"))
                sshResolveCached(sshDestinationOf(instance.address)); // asked now (off this thread), so a run's consent question has its answer
        m_runpod.refresh();
        return;
    }
    QStringList lines;
    for (const Error &error : loaded.errors())
        lines << error.message;
    m_providersProblem = lines.join(QLatin1Char('\n'));
}

void SettingsModel::pushLive() {
    if (m_translator)
        m_translator->setLanguageOverride(m_effective.settings.language);
    if (m_canvas)
        m_canvas->setNewNodeOptions(m_effective.settings.newSeed, m_effective.settings.embedWorkflow);
    if (m_canvas)
        m_canvas->setPictureMode(pictureModeFromName(m_effective.settings.pictureMode));
    if (m_theme)
        m_theme->setCorners(m_effective.settings.lookCorners, m_effective.settings.lookCornersOmarchy);
    if (m_theme)
        m_theme->setFrost(m_effective.settings.frost);
    if (m_theme)
        m_theme->setLookSliders({m_effective.settings.lookColour, m_effective.settings.lookGlow, m_effective.settings.lookCorners,
                                 m_effective.settings.lookSpacing, m_effective.settings.lookDepth});
    if (m_theme)
        m_theme->setNodeStyle(m_effective.settings.nodeStyle);
    if (m_theme)
        m_theme->setLookPreset(look::loadPreset(m_effective.settings.lookPreset).params);
    if (m_theme)
        m_theme->setLookFile(configDir() + QStringLiteral("/look.json"));
}

void SettingsModel::reload() {
    loadSettings();
    loadProviders();
    pushLive();
    emit changed();
    emit providersChanged();
}

QVariantList SettingsModel::languages() const {
    QVariantList list;
    for (const QString &code : Translator::catalogs()) {
        // A bare code names the language, not a country's variant ("English", not "American
        // English").
        QString name = code == QLatin1String("en") ? QStringLiteral("English") : QLocale(code).nativeLanguageName();
        if (!name.isEmpty())
            name[0] = name[0].toUpper();
        list.append(QVariantMap{{"code", code}, {"name", name.isEmpty() ? code : name}});
    }
    return list;
}

// As paths.h's outputDir() and inputsDir() find them, from this model's file.
QString SettingsModel::outputFolder() const {
    const QString chosen = m_file.settings.outputFolder;
    return tilde(chosen.isEmpty() ? defaultOutputDir() : QDir::cleanPath(expandHome(chosen)));
}

QString SettingsModel::wildcardsFolder() const { return tilde(dataDir() + QStringLiteral("/wildcards")); }

QString SettingsModel::inputsFolder() const {
    const QString chosen = m_file.settings.inputsFolder;
    return chosen.isEmpty() ? outputFolder() + QStringLiteral("/inputs") : tilde(QDir::cleanPath(expandHome(chosen)));
}

namespace {
// The library of these settings, with the download folder they name.
ModelLibrary downloadLibrary(const Settings &settings, const Registry *types) {
    ModelLibrary library(ModelLibrary::roots(settings), types, ModelLibrary::rootKinds(settings));
    if (!settings.downloadFolder.isEmpty())
        library.setDownloadRoot(QDir::cleanPath(expandHome(settings.downloadFolder)));
    return library;
}
} // namespace

QString SettingsModel::downloadFolder() const { return downloadLibrary(m_effective.settings, m_types).downloadRoot(); }

QVariantList SettingsModel::downloadFolders() const {
    const ModelLibrary library = downloadLibrary(m_effective.settings, m_types);
    QStringList roots = m_types ? library.downloadRoots({}) : library.roots(); // those that take any model, as the sheet offers
    QVariantList list;
    for (const QString &root : roots)
        list.append(QVariantMap{{"path", root}, {"title", ReadinessSheet::rootTitle(root, library.roots().value(0))}});
    return list;
}

QString SettingsModel::set(const QString &key, const QVariant &value) {
    if (!m_file.writable)
        return tr("Fix %1 first: it is not a JSON object.").arg(tilde(m_path));
    QJsonValue json = QJsonValue::fromVariant(value);
    if (key == QLatin1String("output_folder") || key == QLatin1String("inputs_folder")) {
        const QString typed = pathText(value).trimmed();
        json = typed.isEmpty() ? settingDefault(key) : QJsonValue(folderValue(typed));
    } else if (key == QLatin1String("download_folder")) {
        // Fugue's own folder is the default: no key.
        const QString typed = QDir::cleanPath(expandHome(pathText(value).trimmed()));
        const QString own = ModelLibrary::roots(m_effective.settings).value(0);
        json = pathText(value).trimmed().isEmpty() || typed == own ? settingDefault(key) : QJsonValue(typed);
    } else if (key == QLatin1String("language") && !json.isUndefined()) { // undefined: give the key up
        const QString code = value.toString();
        if (code.isEmpty())
            json = settingUnsetValue(key); // follow Omarchy, written over a Default's language
        else if (!Translator::catalogs().contains(code))
            return tr("Fugue has no %1 translation.").arg(code);
    }
    // Undefined goes back to the default: the key leaves the file.
    if (const Errors errors = changeSetting(m_path, key, json); !errors.isEmpty())
        return errors.first().message;
    loadSettings();
    pushLive();
    emit changed();
    return {};
}

QString SettingsModel::addPath(const QString &key, const QVariant &value) {
    const QString path = pathText(value);
    if (key != QLatin1String("model_paths") && key != QLatin1String("pack_paths"))
        return tr("%1 is not a list of folders.").arg(key);
    QJsonArray list = QJsonArray::fromStringList(key == QLatin1String("model_paths") ? modelPaths() : packPaths());
    list.append(path.trimmed().isEmpty() ? QString() : folderValue(path));
    return set(key, list.toVariantList());
}

QString SettingsModel::removePath(const QString &key, int index) {
    if (key != QLatin1String("model_paths") && key != QLatin1String("pack_paths"))
        return tr("%1 is not a list of folders.").arg(key);
    QStringList list = key == QLatin1String("model_paths") ? modelPaths() : packPaths();
    if (index < 0 || index >= list.size())
        return tr("There is no folder %1 in the list.").arg(index + 1);
    const QString removed = list.takeAt(index);
    if (const QString problem = set(key, QJsonArray::fromStringList(list).toVariantList()); !problem.isEmpty())
        return problem;
    if (key == QLatin1String("model_paths") && !modelFolderKind(removed).isEmpty())
        return setModelFolderKind(removed, QString());
    return {};
}

namespace {
// The kinds of model a folder can be set to hold, and how they read.
QList<std::pair<QString, QString>> folderKinds() {
    return {{QString(), QCoreApplication::translate("fugue::SettingsModel", "Found by its files")},
            {ModelLibrary::kLayout, QCoreApplication::translate("fugue::SettingsModel", "Model folders (ComfyUI layout)")},
            {QStringLiteral("fugue/lora"), QCoreApplication::translate("fugue::SettingsModel", "LoRAs")},
            {QStringLiteral("fugue/vae"), QCoreApplication::translate("fugue::SettingsModel", "VAEs")},
            {QStringLiteral("fugue/diffusion-model"), QCoreApplication::translate("fugue::SettingsModel", "Diffusion models")},
            {QStringLiteral("fugue/text-encoder"), QCoreApplication::translate("fugue::SettingsModel", "Text encoders")},
            {QStringLiteral("fugue/model"), QCoreApplication::translate("fugue::SettingsModel", "Checkpoints")}};
}
} // namespace

QString SettingsModel::modelFolderKind(const QString &path) const { return m_effective.settings.modelFolderKinds.value(path); }

QVariantMap SettingsModel::modelFolderKindsSet() const {
    QVariantMap map;
    for (auto it = m_effective.settings.modelFolderKinds.begin(); it != m_effective.settings.modelFolderKinds.end(); ++it)
        map.insert(it.key(), it.value());
    return map;
}

QString SettingsModel::setModelFolderKind(const QString &path, const QString &kind) {
    QJsonObject kinds = m_file.document.value(QStringLiteral("model_folder_kinds")).toObject();
    if (kind.isEmpty())
        kinds.remove(path);
    else
        kinds.insert(path, kind);
    return set(QStringLiteral("model_folder_kinds"), kinds.toVariantMap());
}

QString SettingsModel::markModelSetup(const QString &state) {
    if (!m_file.writable)
        return tr("Fix %1 first: it is not a JSON object.").arg(tilde(m_path));
    if (const Errors errors = changeSettings(m_path, {{QStringLiteral("models_setup"), state}}); !errors.isEmpty())
        return errors.first().message;
    loadSettings();
    emit changed();
    return {};
}

QVariantMap SettingsModel::applyModelSetup(const QVariantList &folders, const QString &download, bool markDone, const PlacePolicy &policy) {
    auto failed = [](const QString &why) { return QVariantMap{{"error", why}, {"added", 0}, {"removed", 0}, {"vanished", 0}}; };
    loadSettings(); // what the file holds now: a change made since the sheet opened (the CLI's, an editor's) is kept
    if (!m_file.writable)
        return failed(tr("Fix %1 first: it is not a JSON object.").arg(tilde(m_path)));
    const QString own = ModelLibrary::roots(m_effective.settings).value(0);
    QSet<QString> roots; // canonical, every root in effect (the Default's too): a folder is added once
    QSet<QString> rootPaths; // as written: a folder that is one already needs no stat
    for (const QString &root : ModelLibrary::roots(m_effective.settings)) {
        rootPaths.insert(root);
        // By the link texts only, never a stat: a root in a place left off, on a network, or behind a link into one is kept as written.
        const QString real = policy.resolve(root);
        roots.insert(real.isEmpty() ? root : real);
    }
    QStringList list = m_file.settings.modelPaths;
    for (const QString &path : m_effective.settings.inheritedModelPaths)
        list.removeAll(path); // the project's own entries only
    QJsonObject kinds = m_file.document.value(QStringLiteral("model_folder_kinds")).toObject();
    int added = 0, removed = 0, vanished = 0;
    for (const QVariant &item : folders) {
        const QVariantMap folder = item.toMap();
        const QString path = QDir::cleanPath(expandHome(folder.value("path").toString()));
        const QString value = folderValue(path);
        if (!folder.value("on").toBool()) {
            for (int i = list.size() - 1; i >= 0; --i)
                if (QDir::cleanPath(expandHome(list.at(i))) == path) {
                    kinds.remove(list.at(i));
                    list.removeAt(i);
                    ++removed;
                }
            continue;
        }
        if (rootPaths.contains(path))
            continue; // already a model folder: the person's own entry stays as it is
        const QFileInfo info(path);
        if (!info.isDir()) {
            ++vanished;
            continue;
        }
        const QString canonical = info.canonicalFilePath();
        if (roots.contains(canonical))
            continue; // already a model folder: the person's own entry stays as it is
        roots.insert(canonical);
        list.append(value);
        const QString kind = folder.value("kind").toString();
        if (!kind.isEmpty())
            kinds.insert(value, kind);
        ++added;
    }
    QList<std::pair<QString, QJsonValue>> changes;
    changes.append({QStringLiteral("model_paths"), QJsonArray::fromStringList(list)});
    changes.append({QStringLiteral("model_folder_kinds"), kinds});
    // The download folder: Fugue's own is the default (no key); any other must be a root now.
    QString chosen = download.trimmed().isEmpty() ? QString() : QDir::cleanPath(expandHome(download.trimmed()));
    if (!chosen.isEmpty() && chosen != own) {
        QStringList now{own};
        for (const QString &path : std::as_const(list))
            now << QDir::cleanPath(expandHome(path));
        if (!now.contains(chosen))
            return failed(tr("%1 is not one of the model folders.").arg(download));
    }
    changes.append({QStringLiteral("download_folder"),
                    chosen.isEmpty() || chosen == own ? QJsonValue(QJsonValue::Undefined) : QJsonValue(folderValue(chosen))});
    if (markDone)
        changes.append({QStringLiteral("models_setup"), QStringLiteral("done")});
    if (const Errors errors = changeSettings(m_path, changes); !errors.isEmpty())
        return failed(errors.first().message);
    loadSettings();
    pushLive();
    emit changed();
    return QVariantMap{{"error", QString()}, {"added", added}, {"removed", removed}, {"vanished", vanished}};
}

QString SettingsModel::modelFolderFound(const QString &path) const {
    const ModelLibrary library(ModelLibrary::roots(m_effective.settings), m_types);
    const QString kind = library.kindOf(QDir::cleanPath(expandHome(path)));
    if (kind.isEmpty())
        return tr("Nothing Fugue can tell: set what it holds");
    for (const auto &[value, text] : folderKinds())
        if (value == kind)
            return kind == ModelLibrary::kLayout ? tr("Found: ComfyUI's model folders") : tr("Found: %1").arg(text);
    return tr("Found: %1").arg(kind);
}

QVariantList SettingsModel::modelFolderKinds() const {
    QVariantList list;
    for (const auto &[value, text] : folderKinds())
        list.append(QVariantMap{{"value", value}, {"text", text}});
    return list;
}

// --- providers -----------------------------------------------------------------------

namespace {

// A budget as a person reads and types it: "5", "5.50", "0.025" (whole dollars with no cents, else at least two decimals).
QString budgetText(NanoUsd nano) {
    const qint64 dollars = nano / kNanoPerUsd;
    QString cents = QStringLiteral("%1").arg(nano % kNanoPerUsd, 9, 10, QLatin1Char('0'));
    while (cents.size() > 2 && cents.endsWith(QLatin1Char('0')))
        cents.chop(1);
    return nano % kNanoPerUsd == 0 ? QString::number(dollars) : QStringLiteral("%1.%2").arg(dollars).arg(cents);
}

// What a paid service has cost this month, and what is held by runs going, as the row under the budget says it ("$1.20 of $5.00 spent in December"):
// the figures as the run's own check says them (roughAmount: up for what is spent, down for a budget), not to the ninth decimal.
QString spendLine(const Spend &spend, const std::optional<NanoUsd> &budget) {
    const QDate month = QDate::fromString(spend.month + QStringLiteral("-01"), Qt::ISODate);
    const QString name = month.isValid() ? QLocale().monthName(month.month(), QLocale::LongFormat) : spend.month;
    QString line = budget ? QCoreApplication::translate("fugue::SettingsModel", "%1 of %2 spent in %3").arg(roughAmount(spend.spent, true), roughAmount(*budget, false), name)
                          : QCoreApplication::translate("fugue::SettingsModel", "%1 spent in %2").arg(roughAmount(spend.spent, true), name);
    if (spend.reserved > 0)
        line += QStringLiteral(". ") + QCoreApplication::translate("fugue::SettingsModel", "%1 is held by runs going").arg(roughAmount(spend.reserved, true));
    if (spend.unknown > 0)
        line += QStringLiteral(". ") + QCoreApplication::translate("fugue::SettingsModel", "%n jobs of unknown cost, counted at their estimate where there was one", nullptr, spend.unknown);
    return line;
}

// What a line says of the service on it (the Providers page, S-A of the redesign): what it offers, its product, a plain subtitle and the
// kinds of work as chips. From the entry's type and settings only: what a service really answers is not asked here.
struct ServiceFacts {
    QString offer, product, line;
    QStringList chips;
};

ServiceFacts serviceFacts(const ProviderInstance &instance, Origin origin, const QString &presetDescription, const QString &presetId) {
    const auto tr = [](const char *text) { return QCoreApplication::translate("fugue::SettingsModel", text); };
    const QStringList helperChips{tr("Images"), tr("Masks"), tr("3D"), tr("Upscale")};
    ServiceFacts facts;
    QString base;
    if (instance.type == QLatin1String("omarchy")) {
        facts = {tr("Text models"), serviceProduct(instance), {}, {tr("Text")}};
        base = origin == Origin::None ? tr("The models omarchy-local-ai serves here") : tr("The models omarchy-local-ai serves there");
    } else if (instance.type == QLatin1String("fugue-helper")) {
        facts = {tr("Images and model tools"), serviceProduct(instance), {}, helperChips};
        base = instance.address.isEmpty() ? tr("Starts when a run needs it") : QString();
    } else if (instance.type == QLatin1String("ssh")) {
        facts = {tr("Images and model tools"), serviceProduct(instance), {}, helperChips};
    } else if (instance.type == QLatin1String("runpod")) {
        facts = {instance.name, serviceProduct(instance), {}, helperChips}; // its dim line is RunPodModel::podLine, which the page reads live
    } else {
        facts = {instance.name, {}, {}, {}};
        base = !presetDescription.isEmpty() ? presetDescription : instance.address;
        if (instance.type == QLatin1String("fal") || instance.type == QLatin1String("gemini") || instance.type == QLatin1String("replicate") || instance.type == QLatin1String("cloudflare"))
            facts.chips = {tr("Images")};
        else if (presetId == QLatin1String("openrouter"))
            facts.chips = {tr("Text")};
        else if (presetId == QLatin1String("openai") || presetId == QLatin1String("together"))
            facts.chips = {tr("Images"), tr("Text")};
    }
    const QString origins = origin == Origin::Found ? tr("found by omarchy-local-ai") : origin == Origin::Paired ? tr("you added it with fugue pair")
                            : origin == Origin::Added && instance.type != QLatin1String("runpod") && presetDescription.isEmpty() ? tr("you added it") : QString();
    QStringList line;
    if (!base.isEmpty())
        line << base;
    if (!origins.isEmpty())
        line << (base.isEmpty() ? origins.left(1).toUpper() + origins.mid(1) : origins);
    facts.line = line.join(QStringLiteral(" · "));
    return facts;
}

// The dim words after a machine's name on its heading.
QString machineMeta(MachineKind kind) {
    switch (kind) {
    case MachineKind::Network: return QCoreApplication::translate("fugue::SettingsModel", "Your network");
    case MachineKind::RunPod: return QCoreApplication::translate("fugue::SettingsModel", "Rented GPUs · one RunPod account · billed while a pod runs");
    case MachineKind::Cloud: return QCoreApplication::translate("fugue::SettingsModel", "Your prompts and pictures go to these companies");
    case MachineKind::ThisComputer: break;
    }
    return {};
}

QString machineKindName(MachineKind kind) {
    return kind == MachineKind::Network ? QStringLiteral("network") : kind == MachineKind::RunPod ? QStringLiteral("runpod")
           : kind == MachineKind::Cloud ? QStringLiteral("cloud") : QStringLiteral("machine");
}

} // namespace

QVariantList SettingsModel::providers() const {
    QVariantList list;
    const SpendLedger ledger;
    const QList<ProviderInstance> detected = defaultProviderInstances(); // what Fugue itself finds: those lines have nothing to edit while they are on
    for (qsizetype at = 0; at < m_instances.size(); ++at) {
        const ProviderInstance &instance = m_instances.at(at);
        const bool found = instance.enabled && isFound(instance, detected); // off, or no longer found: the switch and Remove are back
        QVariantList fields;
        QString missingRequired;
        for (const ModuleField &field : moduleFields(instance, found)) {
            const QJsonValue value = instance.settings.value(field.name);
            const QString text = value.isString() ? value.toString() : value.isDouble() ? QString::number(value.toDouble())
                                                  : value.isBool() ? (value.toBool() ? QStringLiteral("true") : QStringLiteral("false"))
                                                                   : QString();
            fields.append(QVariantMap{{"name", field.name},
                                      {"label", field.label.isEmpty() ? field.name : field.label},
                                      {"hint", field.hint},
                                      {"advanced", field.advanced},
                                      {"isBool", field.isBool},
                                      {"secret", field.secret},
                                      {"value", field.secret ? QString() : text},
                                      {"set", !text.isEmpty()},
                                      {"defaultValue", field.defaultValue},
                                      {"required", field.required}});
            if (field.required && text.isEmpty())
                missingRequired = field.label.isEmpty() ? field.name : field.label;
        }
        // A well-known service by its type and address (provider_presets.h): where to get its key and what it is sent.
        QString keyUrl, privacy, presetId, description, groupTitle;
        QStringList keywords;
        bool freeTier = false;
        for (const ProviderPreset &preset : knownProviderPresets())
            if (preset.type == instance.type && (preset.address == instance.address || instance.type == QLatin1String("runpod")) && (!preset.keyUrl.isEmpty() || !preset.privacy.isEmpty())) {
                keyUrl = preset.keyUrl;
                privacy = preset.privacy;
                presetId = preset.id;
                description = preset.description;
                keywords = preset.keywords;
                freeTier = preset.freeTier;
                groupTitle = providerGroupTitle(preset.group);
                break;
            }
        const bool cloud = !privacy.isEmpty();
        const Placement where = fugue::placementOf(instance); // the engine's rule, the one the privacy question uses
        const QString placement = where == Placement::ThisMachine ? QStringLiteral("machine")
                                  : where == Placement::OwnHost ? QStringLiteral("network") : QStringLiteral("cloud");
        // A key is needed by every off-machine service and by a Fugue helper on another machine (the built-in one has no address); else optional.
        const bool isRunPod = instance.type == QLatin1String("runpod");
        const bool keySet = isRunPod ? !runPodKeyFor(instance).isEmpty() : !instance.key.isEmpty(); // RunPod's key is in runpod-secrets.json
        const RunPodState record = isRunPod ? loadRunPodState(instance.name) : RunPodState(); // runpod.json, read once for this entry
        const bool podUp = record.active();
        const bool isSsh = instance.type == QLatin1String("ssh");
        const QString sshTest = m_tests.value(instance.name).toMap().value("state").toString();
        const bool keyRequired = !isSsh && (placement == QLatin1String("cloud") || (instance.type == QLatin1String("fugue-helper") && !instance.address.isEmpty()));
        // What the row says: Off beats everything; else what blocks it (it is "strong"); else what is known of the service: a word that
        // says it answered (Running, Online), that it was not asked ("Not checked"), or why it did not answer (provider_check.h).
        const ServiceKind kind = serviceKindOf(instance);
        const ProviderCheck check = m_checker.of(instance);
        QString status;
        QString statusReason;
        if (!instance.enabled)
            status = QStringLiteral("off");
        else if (isSsh && instance.address.isEmpty())
            status = QStringLiteral("needsHost");
        else if (isSsh && sshTest == QLatin1String("error"))
            status = QStringLiteral("testFailed");
        else if (isSsh && sshTest == QLatin1String("installing"))
            status = QStringLiteral("installing");
        else if (isSsh && sshTest == QLatin1String("ok"))
            status = QStringLiteral("ready"); // its Test reached the helper
        else if (isSsh)
            status = QStringLiteral("notTested"); // a destination alone does not say the helper is there; an answer remembered from a run does not say it is there now
        else if (keyRequired && !keySet)
            status = QStringLiteral("needsKey");
        else if (podUp)
            status = QStringLiteral("podUp");
        else if (!missingRequired.isEmpty())
            status = QStringLiteral("needsAccount");
        else {
            const Readiness known = readinessOf(kind, check, kind == ServiceKind::LocalHelper && !helperProgram(hasNvidiaGpu()).isEmpty());
            status = known.id;
            statusReason = known.reason;
        }
        const QHash<QString, QString> words{{"off", tr("Off")}, {"needsKey", tr("Needs a key")}, {"podUp", tr("Pod running")}, {"needsAccount", tr("Needs the account id")},
                                            {"needsHost", tr("Needs a destination")}, {"notTested", tr("Not checked")}, {"notChecked", tr("Not checked")},
                                            {"testFailed", tr("Test failed")}, {"installing", tr("Installing…")}, {"ready", tr("Ready")}, {"running", tr("Running")}, {"runningEmpty", tr("Running, no models loaded")},
                                            {"online", tr("Online")}, {"idle", tr("Idle")}, {"stopped", tr("Stopped")}, {"checking", tr("Checking…")},
                                            {"notAnswering", tr("Not answering")}, {"keyRefused", tr("Key refused")}, {"notFound", tr("Not found")}};
        QString statusText = words.value(status);
        // The Test row of a line that is asked (checkable): what the last check answered and when, so a Test that passes says so as an ssh host's
        // Test does; empty before any answer.
        QString checkLine;
        if (status == QLatin1String("checking"))
            checkLine = statusText;
        else if (!statusReason.isEmpty())
            checkLine = tr("%1: %2").arg(statusText, statusReason);
        else if (check.state == CheckState::Answered && QStringList{"running", "runningEmpty", "online"}.contains(status))
            checkLine = tr("%1 at %2").arg(statusText, QLocale().toString(QDateTime::fromMSecsSinceEpoch(check.at).time(), QStringLiteral("HH:mm:ss")));
        // Only what the person must act on, or what bills, stands out; a plain answer or "Not checked" does not.
        const bool statusStrong = QStringList{"needsKey", "podUp", "needsAccount", "needsHost", "testFailed", "installing", "notAnswering", "keyRefused", "notFound"}.contains(status);
        // The one control (provider_lifecycle.h). A routing-only entry says whether it is used for AI nodes beside its button; a plain health answer
        // (Online, Not checked) moves to its dim line, while a problem to act on keeps the status (Needs a key, Key refused, Not answering).
        LifecycleFacts lifeFacts;
        lifeFacts.instance = instance;
        lifeFacts.found = found;
        lifeFacts.origin = originOf(instance);
        lifeFacts.offMachine = placement == QLatin1String("cloud"); // only a service on the internet has a consent record
        lifeFacts.keySet = keySet;
        lifeFacts.keyMissing = keyRequired && !keySet;
        lifeFacts.gpusChosen = isRunPod && !RunPodSettings::fromInstance(instance).gpus.isEmpty();
        lifeFacts.podRecorded = record.recorded();
        lifeFacts.podUp = podUp;
        const std::optional<ManagedHost> managed = managedHost(instance);
        const std::optional<ManagedHost> reached = managed ? managed : installTarget(instance);
        lifeFacts.helperHost = reached ? reached->host : QString();
        lifeFacts.uninstallable = managed.has_value();
        lifeFacts.hostBusy = m_hostUpdates.hosts().value(instance.name).toMap().value("state").toString() == QLatin1String("running");
        if (isRunPod)
            for (const ProviderInstance &other : m_instances)
                if (other.type == QLatin1String("runpod") && other.name != instance.name)
                    lifeFacts.otherEntries << other.name;
        const QVariantMap lifecycle = lifecycleOf(lifeFacts);
        const bool routing = lifecycle.value("kind").toString() == QLatin1String("routing");
        QString healthLine;
        if (routing) {
            if (!instance.enabled) {
                statusText = lifecycle.value("stateWord").toString();
            } else if (!statusStrong) {
                healthLine = status == QLatin1String("notChecked") ? QString() : statusText;
                statusText = lifecycle.value("stateWord").toString();
            }
        }
        // What the host last said of its model folders and its fetch cache (engine/host_folders.h), kept: nothing is asked here.
        QVariantList hostFolderRows;
        QString hostFoldersLine, hostCacheLine;
        if (isSsh || isRunPod) {
            const HostModelList kept = HostModelCache::shared().lastKept(instance);
            const HostFolders folders = hostFolders(instance, kept);
            for (const HostFolder &folder : folders.folders)
                hostFolderRows.append(QVariantMap{{"path", folder.path}, {"files", folder.files}, {"known", folders.known}});
            hostFoldersLine = hostFoldersText(folders, kept);
            hostCacheLine = hostCacheText(instance, kept);
        }
        const Machine machine = machineOf(instance);
        const QVariantMap test = m_tests.value(instance.name).toMap();
        const QVariantMap update = m_hostUpdates.hosts().value(instance.name).toMap();
        const ToDo todo = whatToDo(test.value("state").toString(), test.value("hint").toString(), test.value("command").toString(), test.value("at").toLongLong(),
                                   update.value("state").toString(), update.value("hint").toString(), m_installFailedAt.value(instance.name));
        ServiceFacts facts = serviceFacts(instance, originOf(instance), description, presetId);
        if (!healthLine.isEmpty())
            facts.line = facts.line.isEmpty() ? healthLine : facts.line + QStringLiteral(" · ") + healthLine;
        const bool machineFirst = at == 0 || machineOf(m_instances.at(at - 1)) != machine;
        const bool machineLast = at + 1 == m_instances.size() || machineOf(m_instances.at(at + 1)) != machine;
        list.append(QVariantMap{{"name", instance.name},
                                {"row", int(at)}, // its place in this list, which the page's setters take
                                {"machineId", machine.id}, // entries of one machine are together (engine/provider_machine.h)
                                {"machineTitle", machine.title},
                                {"machineKind", machineKindName(machine.kind)},
                                {"machineMeta", machineMeta(machine.kind)},
                                {"machineFirst", machineFirst},
                                {"machineLast", machineLast},
                                {"offerTitle", facts.offer},
                                {"serviceTitle", facts.product},
                                {"serviceLine", facts.line},
                                {"found", found}, // the system provides it and it is on: its page has status and what it offers, no fields, switch or Remove
                                {"todoText", todo.text}, // after a failed ssh install, the one thing to do (engine/provider_todo.h)
                                {"todoCommand", todo.command},
                                {"chips", facts.chips},
                                {"type", instance.type},
                                {"keyUrl", keyUrl},
                                {"preset", presetId},
                                {"cloud", cloud}, // a service off this machine: its name and address are advanced, the key comes first
                                {"privacy", privacy},
                                {"description", description},
                                {"groupTitle", groupTitle},
                                {"keywords", keywords},
                                {"freeTier", freeTier},
                                {"placement", placement},
                                {"placementText", providerPlacementText(placement, instance.type)},
                                {"host", QUrl(instance.address).host()},
                                {"keyRequired", keyRequired},
                                {"status", status},
                                {"statusText", statusText},
                                {"statusStrong", statusStrong}, // a running pod bills, and a service that does not answer needs a look: they stand out
                                {"statusReason", statusReason}, // why it did not answer, in one plain sentence; empty when it did, or was not asked
                                {"checkLine", checkLine},
                                {"checkable", kind == ServiceKind::FoundLocal || kind == ServiceKind::Network}, // the Test button asks it again
                                {"address", isSsh ? sshDestinationOf(instance.address) : instance.address}, // an ssh host is typed without its scheme
                                {"ssh", isSsh},
                                {"hostFolders", hostFolderRows},
                                {"hostFoldersText", hostFoldersLine},
                                {"hostCacheText", hostCacheLine},
                                {"enabled", instance.enabled},
                                {"lifecycle", lifecycle}, // what the line's Start/Stop and trash say and do (provider_lifecycle.h)
                                {"keySet", keySet},
                                {"runpod", isRunPod},
                                {"podHeld", record.recorded()}, // the key, name and removal wait until it is stopped
                                {"saved", m_providersSaved},
                                {"paid", mayBillPerJob(instance)}, // bills per job: it can have a monthly budget (#403)
                                {"budget", monthlyBudget(instance) ? budgetText(*monthlyBudget(instance)) : QString()},
                                {"spendLine", mayBillPerJob(instance) ? spendLine(ledger.spend(instance.name), monthlyBudget(instance)) : QString()},
                                {"spendProblem", !mayBillPerJob(instance) ? QString() : !monthlyBudgetProblem(instance).isEmpty() ? monthlyBudgetProblem(instance) : ledger.problem()},
                                {"fields", fields}});
    }
    return list;
}

// The Test button of an ssh host: starts the session, describes, and keeps the one line it came to (checkSshHost) for the row to show.
HostUpdates::Seams SettingsModel::hostUpdateSeams() {
    HostUpdates::Seams seams;
    seams.instances = [this] { return m_instances; };
    seams.automatic = [this] { return m_effective.settings.updateHosts; };
    seams.providersPath = m_providersPath;
    return seams;
}

void SettingsModel::checkProviders() { m_checker.check(m_instances); }

void SettingsModel::testProvider(const QString &name) {
    const auto found = std::find_if(m_instances.cbegin(), m_instances.cend(), [&](const ProviderInstance &each) { return each.name == name; });
    if (found != m_instances.cend() && isCheckedOnOpen(*found))
        return m_checker.check({*found}, true);
    if (found == m_instances.cend() || found->type != QLatin1String("ssh") || m_tests.value(name).toMap().value("state").toString() == QLatin1String("running")
        || m_tests.value(name).toMap().value("state").toString() == QLatin1String("installing"))
        return;
    m_tests.insert(name, QVariantMap{{"state", "running"}, {"text", tr("Connecting to %1…").arg(sshDestinationOf(found->address))}, {"hint", QString()}});
    emit providerTestsChanged();
    const QString destination = sshDestinationOf(found->address);
    checkSshHost(*found, [self = QPointer<SettingsModel>(this), name, destination](const SshCheck &check) {
        if (!self)
            return;
        self->m_tests.insert(name, QVariantMap{{"state", check.ok ? "ok" : "error"}, {"text", check.warning.isEmpty() ? check.text : check.text + QLatin1Char('\n') + check.warning}, {"hint", check.hint},
                                                 {"noModelFolders", check.noModelFolders}, {"at", QDateTime::currentMSecsSinceEpoch()},
                                                 {"command", check.helperMissing ? QStringLiteral("fugue pair --ssh ") + destination : QString()}});
        emit self->providerTestsChanged();
        // A host with no helper: install it on its own, once per host in a process; the chip below is the retry (spec 8.7).
        if (check.helperMissing)
            self->m_hostUpdates.installAutomatically(name);
    }, true);
}

QString SettingsModel::saveProviders(const QList<ProviderInstance> &instances) {
    if (!m_providersProblem.isEmpty())
        return tr("Fix %1 first: %2").arg(tilde(m_providersPath), m_providersProblem);
    // The first save writes the defaults, which must hold the paired hosts: once the file is
    // there, nothing is added to it.
    if (!QFileInfo::exists(m_providersPath)) {
        if (const QString problem = pairedHostsProblem(); !problem.isEmpty())
            return tr("Nothing was saved: your paired hosts cannot be read now (%1). Try again in a moment.")
                .arg(problem);
    }
    // A change is made to the list the panel shows; one edited outside since is not written
    // over: the panel shows it instead, and the change can be made again.
    if (providersSnapshot() != m_providersSnapshot) {
        loadProviders();
        emit providersChanged();
        return tr("Nothing was saved: %1 changed outside the panel. It now shows the file as it is; make the change again.")
            .arg(tilde(m_providersPath));
    }
    const Errors errors = saveProviderInstances(m_providersPath, instances);
    if (!errors.isEmpty())
        return errors.first().message;
    RemoteConsent().prune(instances); // removing an instance, or changing its address, forgets what was allowed for it (8.2, #404)
    loadProviders();
    emit providersChanged();
    return {};
}

// A pod that is recorded must be stopped before its instance is renamed or removed, or its key changed: the pod would be left billing
// with nothing here that names it.
static QString podBlock(const ProviderInstance &instance) {
    if (instance.type == QLatin1String("runpod") && loadRunPodState(instance.name).recorded())
        return QCoreApplication::translate("fugue::SettingsModel", "A RunPod pod is running for %1. Stop it first.").arg(instance.name);
    return {};
}

QString SettingsModel::setProviderField(int row, const QString &field, const QVariant &value) {
    if (!m_providersProblem.isEmpty())
        return saveProviders({});
    if (row < 0 || row >= m_instances.size())
        return tr("There is no provider %1.").arg(row + 1);
    QList<ProviderInstance> instances = m_instances;
    ProviderInstance &instance = instances[row];
    if (field == QLatin1String("name")) {
        const QString name = value.toString().trimmed();
        if (name.isEmpty())
            return tr("A provider needs a name.");
        if (isReservedInstanceName(name))
            return tr("\"%1\" is a name Run on uses (This computer, Automatic): choose another name for the provider.").arg(name);
        for (int i = 0; i < instances.size(); ++i)
            if (i != row && instances[i].name == name)
                return tr("Another provider is named %1.").arg(name);
        if (name != instance.name)
            if (const QString blocked = podBlock(instance); !blocked.isEmpty())
                return blocked;
        instance.name = name;
    } else if (field == QLatin1String("address") && instance.type == QLatin1String("ssh")) {
        if (const QString reason = setSshDestination(instance, value.toString()); !reason.isEmpty())
            return reason;
    } else if (field == QLatin1String("address")) {
        const QString address = value.toString().trimmed();
        if (const QString reason = checkAddress(address); !reason.isEmpty())
            return reason;
        // A helper with no address is this computer's own: there is one of those at most (spec Q2).
        if (address.isEmpty() && instance.type == QLatin1String("fugue-helper"))
            for (int i = 0; i < instances.size(); ++i)
                if (i != row && instances[i].type == QLatin1String("fugue-helper") && instances[i].address.isEmpty())
                    return tr("%1 is this computer's helper already: a second helper needs the address of the computer that runs it.").arg(instances[i].name);
        instance.address = address;
    } else if (field == QLatin1String("enabled")) {
        if (value.typeId() != QMetaType::Bool)
            return tr("enabled is on or off.");
        instance.enabled = value.toBool();
    } else if (field == QLatin1String("key") && instance.type == QLatin1String("runpod")) {
        // RunPod's key is kept in runpod-secrets.json (0600), never in providers.json. A pod made with the old key could not be ended.
        for (const ProviderInstance &each : m_instances) // the key is one for every RunPod instance
            if (const QString blocked = podBlock(each); !blocked.isEmpty())
                return blocked;
        if (const Errors saved = RunPodSecrets().setApiKey(value.toString()); !saved.isEmpty())
            return saved.first().message;
        emit providersChanged();
        return {};
    } else if (field == QLatin1String("key")) {
        instance.key = value.toString().trimmed();
    } else if (field == QLatin1String("monthly_budget_usd")) {
        // A paid service's budget for the calendar month (#403 part 4, engine/spend_ledger.h): dollars, "$5" too; empty is none, 0 is no paid job at all.
        if (!mayBillPerJob(instance))
            return tr("%1 does not bill per job, so it has no monthly budget.").arg(instance.name);
        const QString text = value.toString().trimmed();
        const std::optional<NanoUsd> budget = budgetFromText(text);
        if (!text.isEmpty() && !budget)
            return tr("Type an amount in dollars, such as 5 or 5.50.");
        if (budget)
            instance.settings.insert(field, double(*budget) / double(kNanoPerUsd));
        else
            instance.settings.remove(field);
    } else if (field == QLatin1String("type")) {
        return tr("The type of a provider cannot change; add another.");
    } else {
        bool known = false, isBool = false;
        QString defaultValue;
        for (const ModuleField &declared : moduleFields(instance, instance.enabled && isFound(instance, defaultProviderInstances()))) {
            known = known || declared.name == field;
            if (declared.name == field) {
                isBool = declared.isBool;
                defaultValue = declared.defaultValue;
            }
        }
        if (!known)
            return tr("%1 has no setting %2.").arg(instance.type, field);
        QString text = value.toString().trimmed();
        bool numeric = false;
        defaultValue.toDouble(&numeric);
        if (numeric) { // a number with a default: "$5" is 5, and a word is refused rather than read as the default
            if (text.startsWith(QLatin1Char('$')))
                text = text.mid(1).trimmed();
            bool ok = text.isEmpty();
            const double number = text.isEmpty() ? 0 : text.toDouble(&ok);
            if (!ok || number < 0)
                return tr("Type a number, such as %1.").arg(defaultValue);
        }
        if (field == QLatin1String("cloud"))
            text = text.toUpper();
        if (instance.type == QLatin1String("runpod") && field == QLatin1String("volume_id") && !text.isEmpty()) {
            // Two pods writing one volume would append to the same download part; each entry needs its own volume.
            for (const ProviderInstance &other : instances)
                if (&other != &instance && other.type == QLatin1String("runpod") && other.settings.value(field).toString() == text)
                    return tr("The network volume %1 is used by %2. Two RunPod entries cannot share a volume: their pods could write the same files at once.").arg(text, other.name);
        }
        if (instance.type == QLatin1String("ssh") && field == QLatin1String("jump") && !text.isEmpty() && !validSshJump(text))
            return tr("A jump host is a host name or user@host, as ssh's -J takes it; several are separated by commas.");
        if (!defaultValue.isEmpty() && (text == defaultValue || (numeric && text.toDouble() == defaultValue.toDouble())))
            text.clear(); // the default is not stored: it is what an empty setting means, and it follows the build (the image)
        if (isBool) { // a switch: on is true, off is the module's default
            if (value.toBool() || text == QLatin1String("true"))
                instance.settings.insert(field, true);
            else
                instance.settings.remove(field);
        } else if (text.isEmpty())
            instance.settings.remove(field);
        else
            instance.settings.insert(field, text);
    }
    return saveProviders(instances);
}

QVariantList SettingsModel::providerPresets() const { return providerPresetsVariant(); }

// Whether `item` (an entry of providers() or of providerPresets()) answers the query: every word starts a word of its name, description,
// privacy line, where it runs, group title, "Free tier" or one of its model-family keywords (spec: the Providers page's search).
bool SettingsModel::providerMatches(const QString &query, const QVariantMap &item) const {
    QStringList fields;
    for (const char *key : {"name", "description", "privacy", "placementText", "groupTitle"})
        fields << item.value(QLatin1String(key)).toString();
    if (item.value(QStringLiteral("freeTier")).toBool())
        fields << tr("Free tier");
    fields << item.value(QStringLiteral("keywords")).toStringList();
    for (const QString &word : query.split(QLatin1Char(' '), Qt::SkipEmptyParts))
        if (!std::any_of(fields.begin(), fields.end(), [&](const QString &field) { return matchesWordStart(field, word); }))
            return false;
    return true;
}

// An ssh host's destination, typed as the person's ssh config names the host; written as ssh://<destination> (so the URL code reads its
// host). Empty, or why it is refused.
QString SettingsModel::setSshDestination(ProviderInstance &instance, const QString &typed) const {
    QString destination = typed.trimmed();
    if (destination.startsWith(QLatin1String("ssh://"), Qt::CaseInsensitive))
        destination = destination.mid(6);
    if (!destination.isEmpty() && !validSshDestination(destination))
        return tr("A destination is a host name or alias, or user@host, as your ssh config knows it.");
    instance.address = destination.isEmpty() ? QString() : QStringLiteral("ssh://") + destination;
    return {};
}

void SettingsModel::setTailnetRunner(TailnetRunner runner, bool offered) {
    m_tailnetRunner = std::move(runner);
    m_tailnetOffered = offered;
    emit tailnetChanged();
}

QVariantMap SettingsModel::readTailnet() const {
    static const char *const states[] = {"running", "notInstalled", "loggedOut", "failed"};
    const Tailnet tailnet = tailnetPeers(m_tailnetRunner);
    const TailnetChoices choices = tailnetChoices(tailnet.peers, m_instances, omarchyNetworkHosts(OmarchyPaths::standard()), QDateTime::currentDateTimeUtc());
    QVariantList rows;
    for (const TailnetChoice &choice : choices.rows)
        rows << QVariantMap{{"name", choice.peer.name}, {"line", choice.line}, {"online", choice.peer.online}, {"choosable", choice.choosable}, {"added", choice.added}};
    return {{"state", QString::fromLatin1(states[int(tailnet.state)])}, {"detail", tailnet.detail}, {"devices", choices.devices}, {"rows", rows}};
}

QString SettingsModel::addPreset(const QString &id, const QString &address) {
    if (!m_providersProblem.isEmpty())
        return saveProviders({});
    const ProviderPreset preset = providerPresetById(id);
    if (preset.id.isEmpty())
        return tr("Fugue has no service %1.").arg(id);
    ProviderInstance added;
    added.type = preset.type;
    added.address = preset.address;
    added.settings = presetSettings(preset);
    if (preset.addressFirst) { // a helper with no address would be a second one of this computer's (spec Q2)
        const QString typed = address.trimmed();
        if (typed.isEmpty())
            return tr("Type the address of the computer that runs it first: without one it would be this computer's own.");
        if (const QString reason = checkAddress(typed); !reason.isEmpty())
            return reason;
        added.address = typed;
    } else if (preset.type == QLatin1String("ssh")) { // the computer field: the destination as typed, or the Tailscale name chosen
        if (const QString reason = setSshDestination(added, address); !reason.isEmpty())
            return reason;
    }
    added.name = presetName(id, address);
    QList<ProviderInstance> instances = m_instances;
    instances.append(added);
    return saveProviders(instances);
}

// A new RunPod entry starts on the default GPU when the catalog is there to choose it (else RunPodModel chooses it once the key is), so
// its name can say which GPU it is.
QJsonObject SettingsModel::presetSettings(const ProviderPreset &preset) const {
    QJsonObject settings = preset.settings;
    if (preset.type == QLatin1String("runpod"))
        if (const QString gpu = m_runpod.defaultGpu(); !gpu.isEmpty())
            settings.insert(QStringLiteral("gpus"), gpu); // as the GPU row writes it
    return settings;
}

namespace {

// The machine an ssh destination names, as an ssh host's entry is called: "omarchy-grokbot" for "me@omarchy-grokbot:2222"; empty when
// it names none, or a name Run on reads as This computer or Automatic.
QString sshEntryName(const QString &destination) {
    QString host = destination.trimmed();
    if (host.startsWith(QLatin1String("ssh://"), Qt::CaseInsensitive))
        host = host.mid(6);
    host = host.section(QLatin1Char('@'), -1);
    if (host.count(QLatin1Char(':')) == 1) // host:port (an IPv6 address has more)
        host = host.section(QLatin1Char(':'), 0, 0);
    return isReservedInstanceName(host) ? QString() : host;
}

} // namespace

QString SettingsModel::presetName(const QString &id, const QString &address) const {
    const ProviderPreset preset = providerPresetById(id);
    QSet<QString> names;
    for (const ProviderInstance &instance : m_instances)
        names.insert(instance.name);
    // A RunPod entry is named by what tells it apart from the others: its GPU and region; an ssh host by its machine's name.
    QString base = preset.name;
    if (preset.type == QLatin1String("runpod"))
        base = runPodEntryName(presetSettings(preset));
    else if (const QString host = preset.type == QLatin1String("ssh") ? sshEntryName(address) : QString(); !host.isEmpty())
        base = host;
    QString name = base;
    for (int n = 2; names.contains(name); ++n)
        name = QStringLiteral("%1 %2").arg(base).arg(n);
    return name;
}

QString SettingsModel::presetFocus(const QString &id) const {
    const ProviderPreset preset = providerPresetById(id);
    if (preset.needsAddress && !preset.addressFirst)
        return QStringLiteral("providerAddress-#");
    if (preset.type == QLatin1String("runpod")) { // one key for every RunPod entry, in the RunPod heading's tray: asked only while none is saved
        ProviderInstance added;
        added.type = preset.type;
        added.settings = preset.settings;
        return runPodKeyFor(added).isEmpty() ? QStringLiteral("runpodAccountKey") : QStringLiteral("header");
    }
    return preset.needsKey ? QStringLiteral("providerKey-#") : QStringLiteral("providerAddress-#");
}

// The model folders of an ssh host's row: what the person sees (the setting, or the host's own ones) is what is written back.
QString SettingsModel::addHostFolder(int row, const QString &path) {
    const QString text = path.trimmed();
    if (row < 0 || row >= m_instances.size())
        return tr("There is no provider %1.").arg(row + 1);
    if (text.isEmpty() || text.contains(QLatin1Char(':')) || text.contains(QLatin1Char('\n')) || !(text.startsWith(QLatin1Char('/')) || text.startsWith(QLatin1String("~/"))))
        return tr("A folder on the host is an absolute path (or ~/...) with no colon in it.");
    const ProviderInstance &instance = m_instances.at(row);
    const HostFolders shown = hostFolders(instance, HostModelCache::shared().lastKept(instance));
    // Refused only while a list could exist but was not read; a host with none of the usual folders (its Test said so) or a helper too old
    // to list has no usual folders to replace, and the typed one is then all there is (the folder list is the only way to set it).
    const bool nothingToKeep = m_tests.value(instance.name).toMap().value("noModelFolders").toBool() || !HostModelCache::shared().lastKept(instance).supported;
    if (!shown.configured && !shown.known && !nothingToKeep)
        return tr("Test the host first: its usual model folders are not known yet, and adding one now would replace them.");
    QStringList folders;
    for (const HostFolder &each : shown.folders)
        folders << each.path;
    if (folders.contains(text))
        return {};
    folders << text;
    return setProviderField(row, QStringLiteral("models"), folders.join(QLatin1Char(':')));
}

QString SettingsModel::removeHostFolder(int row, int index) {
    if (row < 0 || row >= m_instances.size())
        return tr("There is no provider %1.").arg(row + 1);
    const ProviderInstance &instance = m_instances.at(row);
    QStringList folders;
    for (const HostFolder &each : hostFolders(instance, HostModelCache::shared().lastKept(instance)).folders)
        folders << each.path;
    if (index < 0 || index >= folders.size())
        return tr("There is no folder %1.").arg(index + 1);
    folders.removeAt(index);
    return setProviderField(row, QStringLiteral("models"), folders.join(QLatin1Char(':')));
}

QString SettingsModel::uninstallHelper(int row) {
    if (row < 0 || row >= m_instances.size())
        return tr("There is no provider %1.").arg(row + 1);
    const ProviderInstance instance = m_instances.at(row);
    if (!managedHost(instance))
        return tr("Fugue did not install the helper of %1, so it leaves it on its host.").arg(instance.name);
    if (instance.enabled) {
        if (const QString problem = setProviderField(row, QStringLiteral("enabled"), false); !problem.isEmpty())
            return problem;
        m_enableAfterFailedUninstall.insert(instance.name);
    }
    if (!m_hostUpdates.uninstall(instance.name) && m_enableAfterFailedUninstall.remove(instance.name))
        return setProviderField(row, QStringLiteral("enabled"), true); // busy: nothing ran
    return {};
}

QString SettingsModel::removeProvider(int row) {
    if (!m_providersProblem.isEmpty())
        return saveProviders({});
    if (row < 0 || row >= m_instances.size())
        return tr("There is no provider %1.").arg(row + 1);
    if (const QString blocked = podBlock(m_instances.at(row)); !blocked.isEmpty())
        return blocked;
    QList<ProviderInstance> instances = m_instances;
    instances.removeAt(row);
    return saveProviders(instances);
}

// A service moves inside its machine: `to` is held to the machine's first and last entry, so the order of the machines is never changed by it
// (moveMachine does that).
QString SettingsModel::moveProvider(int row, int to) {
    if (!m_providersProblem.isEmpty())
        return saveProviders({});
    if (row < 0 || row >= m_instances.size() || to < 0 || to >= m_instances.size())
        return tr("There is no provider %1.").arg((row < 0 || row >= m_instances.size() ? row : to) + 1);
    const Machine machine = machineOf(m_instances.at(row));
    int first = row, last = row;
    while (first > 0 && machineOf(m_instances.at(first - 1)) == machine)
        --first;
    while (last + 1 < m_instances.size() && machineOf(m_instances.at(last + 1)) == machine)
        ++last;
    to = std::clamp(to, first, last);
    if (row == to)
        return {};
    QList<ProviderInstance> instances = m_instances;
    instances.move(row, to);
    return saveProviders(instances);
}

// The machine of the entry at `row` moves as a block, one machine up (-1) or down (1) among the others.
QString SettingsModel::moveMachine(int row, int delta) {
    if (!m_providersProblem.isEmpty())
        return saveProviders({});
    if (row < 0 || row >= m_instances.size())
        return tr("There is no provider %1.").arg(row + 1);
    QList<QList<ProviderInstance>> groups; // the list is ordered by machine (loadProviders), so each machine is one run of entries
    int mine = 0;
    for (int at = 0; at < m_instances.size(); ++at) {
        if (groups.isEmpty() || machineOf(groups.last().first()) != machineOf(m_instances.at(at)))
            groups.append(QList<ProviderInstance>());
        groups.last().append(m_instances.at(at));
        if (at == row)
            mine = int(groups.size()) - 1;
    }
    const int to = std::clamp(mine + delta, 0, int(groups.size()) - 1);
    if (to == mine)
        return {};
    groups.move(mine, to);
    QList<ProviderInstance> instances;
    for (const QList<ProviderInstance> &group : std::as_const(groups))
        instances += group;
    return saveProviders(instances);
}

// --- keymap --------------------------------------------------------------------------

void SettingsModel::openKeymap() {
    const QString path = CommandRegistry::keymapPath();
    if (!QFileInfo::exists(path))
        replaceFile(path, QByteArrayLiteral("{\"add\": [], \"unset\": []}\n"), path);
    if (m_openUrl)
        m_openUrl(QUrl::fromLocalFile(path));
}

void SettingsModel::reloadKeymap() {
    if (m_registry)
        m_registry->loadKeymap(effectiveKeymapPath());
}

QString SettingsModel::lookPreset() const {
    const Settings &s = m_effective.settings;
    const look::Preset preset = look::loadPreset(s.lookPreset);
    const auto at = [&](const char *name, double fallback) { return preset.sliders.value(QLatin1String(name), fallback).toDouble(); };
    const bool same = !s.lookCornersOmarchy && qFuzzyCompare(1 + s.lookColour, 1 + at("colour", look::Sliders::defaultColour))
                      && qFuzzyCompare(1 + s.lookGlow, 1 + at("glow", look::Sliders::defaultGlow))
                      && qFuzzyCompare(1 + s.frost, 1 + at("frost", 0.6))
                      && qFuzzyCompare(1 + s.lookDepth, 1 + at("depth", look::Sliders::defaultDepth))
                      && qFuzzyCompare(1 + s.lookCorners, 1 + at("corners", look::Sliders::defaultCorners))
                      && qFuzzyCompare(1 + s.lookSpacing, 1 + at("spacing", look::Sliders::defaultSpacing));
    return same ? preset.id : QStringLiteral("custom");
}

QVariantList SettingsModel::lookPresets() const {
    QVariantList list;
    for (const QString &id : look::presetIds())
        list.append(QVariantMap{{"value", id}, {"text", look::loadPreset(id).title}});
    return list;
}

QString SettingsModel::applyLookPreset(const QString &id) {
    if (!look::presetIds().contains(id))
        return tr("No look preset %1.").arg(id);
    const look::Preset preset = look::loadPreset(id);
    const auto at = [&](const char *name, double fallback) { return preset.sliders.value(QLatin1String(name), fallback).toDouble(); };
    QString error = set(QStringLiteral("look_preset"), id);
    const auto put = [&](const char *key, double value) {
        if (error.isEmpty())
            error = set(QLatin1String(key), value);
    };
    put("look_colour", at("colour", look::Sliders::defaultColour));
    put("look_glow", at("glow", look::Sliders::defaultGlow));
    put("frost", at("frost", 0.6));
    put("look_depth", at("depth", look::Sliders::defaultDepth));
    put("look_corners", at("corners", look::Sliders::defaultCorners));
    put("look_spacing", at("spacing", look::Sliders::defaultSpacing));
    if (error.isEmpty())
        error = set(QStringLiteral("look_corners_omarchy"), false); // a preset's radius is its own, not Omarchy's
    // What the preset also sets (node_style): data in the preset file, never a branch on its name.
    for (auto it = preset.settings.cbegin(); it != preset.settings.cend() && error.isEmpty(); ++it)
        error = set(it.key(), it.value().toString());
    return error;
}

QString SettingsModel::createLookFile() const {
    const QString path = configDir() + QStringLiteral("/look.json");
    if (!QFileInfo::exists(path)) {
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile file(path);
        if (file.open(QIODevice::WriteOnly))
            file.write(look::defaultLookFile());
    }
    return path;
}

void SettingsModel::openLookFile() {
    const QString path = createLookFile();
    if (m_openUrl)
        m_openUrl(QUrl::fromLocalFile(path));
}

QString SettingsModel::templatesStatus() const {
    const fugue::FeedStatus status = fugue::TemplateFeed::status();
    if (!status.checked.isValid())
        return tr("Not checked yet.");
    if (!status.error.isEmpty())
        return tr("Last check %1 failed: %2").arg(QLocale().toString(status.checked.toLocalTime(), QLocale::ShortFormat), status.error);
    return tr("Last checked %1.").arg(QLocale().toString(status.checked.toLocalTime(), QLocale::ShortFormat));
}

} // namespace fugue
