// The settings panel's model (#51): every change is checked in C++, written at once, read
// back by a new model, and applied live. Nothing here touches the owner's real config: the
// files are in a temporary XDG_CONFIG_HOME.

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include <tuple>

#include "../engine/fake_http.h"
#include "canvas/canvas_model.h"
#include "engine/fugue_home.h"
#include "engine/json.h"
#include "engine/paths.h"
#include "engine/project.h"
#include "engine/providers.h"
#include "engine/providers_file.h"
#include "engine/registry.h"
#include "engine/runpod.h"
#include "engine/spend_ledger.h"
#include "engine/ssh_session.h"
#include "fugue_version.h"
#include "nodes/builtin.h"
#include "settings/provider_lifecycle.h"
#include "settings/provider_presets.h"
#include "settings/settings_model.h"
#include "theme.h"
#include "translator.h"

using namespace fugue;

class TestSettingsModel : public QObject {
    Q_OBJECT

    QTemporaryDir m_home;

    QString settingsFile() const { return configDir() + "/settings.json"; }
    QString providersFile() const { return configDir() + "/providers.json"; }

    void writeFile(const QString &path, const QByteArray &bytes) {
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(bytes);
    }

private slots:
    void init() {
        // A fresh config folder per test; the model's default paths are under it.
        QDir(m_home.filePath("config")).removeRecursively();
        qputenv("XDG_CONFIG_HOME", m_home.filePath("config").toUtf8());
        QVERIFY(configDir().startsWith(m_home.path()));
        // And a state folder: the month's spend ledger (#403 part 4) is kept there, and ctest's home would keep it for the next run.
        QDir(m_home.filePath("state")).removeRecursively();
        qputenv("XDG_STATE_HOME", m_home.filePath("state").toUtf8());
        QVERIFY(stateDir().startsWith(m_home.path()));
    }

    // #379: Settings > Folders' "Download models into" is the banner's old choice with the same key.
    void downloadModelsIntoOneOfTheModelFolders() {
        QTemporaryDir comfy;
        SettingsModel model;
        QCOMPARE(model.downloadFolder(), dataDir() + "/models");
        QCOMPARE(model.downloadFolders().size(), 1);
        QCOMPARE(model.downloadFolders().at(0).toMap().value("title").toString(), QStringLiteral("Fugue's models folder"));
        QCOMPARE(model.addPath("model_paths", comfy.path()), QString());
        QCOMPARE(model.downloadFolders().size(), 2);
        QCOMPARE(model.set("download_folder", comfy.path()), QString());
        QCOMPARE(model.downloadFolder(), comfy.path());
        QCOMPARE(SettingsModel().downloadFolder(), comfy.path());
        // Fugue's own folder is the default: the key leaves the file.
        QCOMPARE(model.set("download_folder", dataDir() + "/models"), QString());
        QCOMPARE(model.downloadFolder(), dataDir() + "/models");
        QFile file(settingsFile());
        QVERIFY(file.open(QIODevice::ReadOnly));
        QVERIFY(!QJsonDocument::fromJson(file.readAll()).object().contains("download_folder"));
    }

    void aChangeIsWrittenAndANewModelReadsItBack() {
        {
            SettingsModel model;
            QCOMPARE(model.path(), settingsFile());
            QCOMPARE(model.navigation(), QStringLiteral("legacy"));
            QSignalSpy changed(&model, &SettingsModel::changed);
            QCOMPARE(model.set("navigation", "standard"), QString());
            QCOMPARE(model.navigation(), QStringLiteral("standard"));
            QCOMPARE(changed.count(), 1);
        }
        SettingsModel again;
        QCOMPARE(again.navigation(), QStringLiteral("standard"));
    }

    void aBadValueIsRefusedAndNothingIsWritten() {
        SettingsModel model;
        QVERIFY(!model.set("navigation", "sideways").isEmpty());
        QVERIFY(!model.set("language", "xx").isEmpty()); // a code with no catalog
        QVERIFY(!model.set("output_folder", "relative").isEmpty());
        QVERIFY(!model.set("no_such_key", 1).isEmpty());
        QVERIFY(!QFile::exists(settingsFile()));
    }

    void unknownKeysInTheFileStay() {
        writeFile(settingsFile(), R"({"future_setting": [1, 2], "navigation": "standard"})");
        SettingsModel model;
        QCOMPARE(model.set("embed_workflow", "none"), QString());
        const auto document = readJsonObject(settingsFile());
        QCOMPARE(document.value().value("future_setting").toArray().size(), 2);
        QCOMPARE(document.value().value("embed_workflow").toString(), QStringLiteral("none"));
    }

    void aCorruptFileIsShownAndNotWritten() {
        writeFile(settingsFile(), "{oops");
        SettingsModel model;
        QVERIFY(!model.writable());
        QCOMPARE(model.problems().size(), 1);
        QVERIFY(!model.set("navigation", "standard").isEmpty());
        QFile file(settingsFile());
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), QByteArray("{oops"));
    }

    void foldersShowTheHomeFolderAsATildeAndResetWithEmptyText() {
        SettingsModel model;
        QVERIFY(model.outputFolderIsDefault());
        QCOMPARE(model.set("output_folder", QDir::homePath() + "/Art"), QString());
        QCOMPARE(model.outputFolder(), QStringLiteral("~/Art"));
        QCOMPARE(model.inputsFolder(), QStringLiteral("~/Art/inputs"));
        QVERIFY(!model.outputFolderIsDefault());
        QCOMPARE(outputDir(), QDir::homePath() + "/Art"); // the engine sees it too
        QCOMPARE(model.set("output_folder", "  "), QString());
        QVERIFY(model.outputFolderIsDefault());
        QVERIFY(!readJsonObject(settingsFile()).value().contains("output_folder"));
    }

    void searchPathsAreAddedAndRemoved() {
        SettingsModel model;
        QCOMPARE(model.addPath("model_paths", "~/ComfyUI/models"), QString());
        QCOMPARE(model.addPath("model_paths", "/srv/models"), QString());
        QVERIFY(!model.addPath("model_paths", "~/ComfyUI/models").isEmpty()); // twice
        QVERIFY(!model.addPath("model_paths", "models").isEmpty());
        QCOMPARE(model.modelPaths(), (QStringList{"~/ComfyUI/models", "/srv/models"}));
        QCOMPARE(model.removePath("model_paths", 0), QString());
        QCOMPARE(model.addPath("pack_paths", "/opt/packs"), QString());
        SettingsModel again;
        QCOMPARE(again.modelPaths(), QStringList{"/srv/models"});
        QCOMPARE(again.packPaths(), QStringList{"/opt/packs"});
    }

    void theLanguageAppliesLive() {
        QTemporaryDir omarchy;
        Translator translator(omarchy.filePath("language")); // Omarchy says nothing: English
        SettingsModel model;
        model.attach(&translator, nullptr);
        QCOMPARE(translator.language(), QStringLiteral("en"));
        QCOMPARE(model.set("language", "da"), QString());
        QCOMPARE(translator.language(), QStringLiteral("da"));
        QCOMPARE(model.set("language", ""), QString()); // follow Omarchy again
        QCOMPARE(translator.language(), QStringLiteral("en"));
        QVERIFY(model.languages().size() >= 2);
    }

    void followOmarchyInAProjectShadowsTheDefaultsLanguage() {
        writeFile(baseConfigDir() + "/settings.json", R"({"language": "da"})");
        ProjectManifest manifest;
        manifest.name = "Acme";
        manifest.inherits = {"preferences"};
        const QString root = m_home.filePath("acme");
        QVERIFY(QDir().mkpath(root));
        QVERIFY(writeProject(root, manifest).isEmpty());
        // Entering a project redirects the process's XDG variables: put the whole environment back after.
        QHash<QByteArray, QByteArray> saved;
        for (const char *variable : {"FUGUE_HOME", "FUGUE_BASE_XDG_CONFIG_HOME", "FUGUE_BASE_XDG_DATA_HOME", "FUGUE_BASE_XDG_STATE_HOME",
                                     "FUGUE_BASE_XDG_CACHE_HOME", "FUGUE_BASE_XDG_RUNTIME_DIR", "XDG_CONFIG_HOME", "XDG_DATA_HOME",
                                     "XDG_STATE_HOME", "XDG_CACHE_HOME", "XDG_RUNTIME_DIR", "TMPDIR", "CUDA_CACHE_PATH",
                                     "__GL_SHADER_DISK_CACHE_PATH", "PIPEWIRE_RUNTIME_DIR", "PULSE_RUNTIME_PATH"})
            saved.insert(variable, qEnvironmentVariableIsSet(variable) ? qgetenv(variable) : QByteArray("\0unset", 6));
        const auto leave = qScopeGuard([&saved] {
            for (auto it = saved.begin(); it != saved.end(); ++it)
                if (it.value() == QByteArray("\0unset", 6))
                    qunsetenv(it.key().constData());
                else
                    qputenv(it.key().constData(), it.value());
        });
        QVERIFY(setFugueHome(root, nullptr));
        QTemporaryDir omarchy;
        Translator translator(omarchy.filePath("language"));
        SettingsModel model;
        model.attach(&translator, nullptr);
        QCOMPARE(model.language(), QStringLiteral("da")); // the Default's
        QCOMPARE(model.set("language", ""), QString()); // follow Omarchy, in this project
        QCOMPARE(model.language(), QString());
        QCOMPARE(translator.language(), QStringLiteral("en"));
        QCOMPARE(model.origins().value("language").toString(), QStringLiteral("override")); // can be given up
        SettingsModel again; // a window opened on the project later
        QCOMPARE(again.language(), QString());
        QCOMPARE(model.useDefault("language"), QString()); // giving it up shows the Default's again
        QCOMPARE(model.language(), QStringLiteral("da"));
    }

    void newNodesStartAsTheRunSettingsSay() {
        Registry registry;
        nodes::addBuiltinNodeTypes(registry);
        CanvasModel canvas(&registry);
        SettingsModel model;
        model.attach(nullptr, &canvas);
        // Defaults: a randomized seed, the manifest's embed.
        QString id = canvas.addNode("fugue/generate-image", 0, 0);
        QCOMPARE(canvas.document().graph.nodes.value(id).inputs.value("seed").kind(), InputValue::Kind::Auto);
        id = canvas.addNode("fugue/save-image", 0, 0);
        QVERIFY(!canvas.document().graph.nodes.value(id).inputs.contains("embed"));

        QCOMPARE(model.set("new_seed", "fixed"), QString());
        QCOMPARE(model.set("embed_workflow", "no-prompts"), QString());
        id = canvas.addNode("fugue/generate-image", 0, 0);
        QCOMPARE(canvas.document().graph.nodes.value(id).inputs.value("seed").kind(), InputValue::Kind::Literal);
        id = canvas.addNode("fugue/save-image", 0, 0);
        QCOMPARE(canvas.document().graph.nodes.value(id).inputs.value("embed").literal(), QJsonValue("no-prompts"));
    }

    // #239: the retired canvas_show_new_results key in an old file is read without a problem and left in the file.
    void aRetiredCanvasShowNewResultsKeyIsIgnoredWithoutAProblem() {
        writeFile(settingsFile(), "{\"canvas_show_new_results\": false, \"restore_tabs\": false}");
        SettingsModel model(settingsFile());
        QVERIFY2(model.problems().isEmpty(), qPrintable(model.problems().join('\n')));
        QVERIFY(!model.restoreTabs());
        QVERIFY(!model.set("canvas_show_new_results", true).isEmpty()); // no longer a setting
    }

    // #618: a missing model's file on disk is used by itself unless the person asks to be asked; the default leaves the file.
    void useOnDiskIsUseByDefaultAndAskPersists() {
        SettingsModel model(settingsFile());
        QCOMPARE(model.useOnDisk(), QString("use"));
        QCOMPARE(model.set("use_on_disk", "ask"), QString());
        QCOMPARE(SettingsModel(settingsFile()).useOnDisk(), QString("ask"));
        QVERIFY(!model.set("use_on_disk", "always").isEmpty());
        QCOMPARE(model.set("use_on_disk", "use"), QString());
        QVERIFY(!readJsonObject(settingsFile()).value().contains("use_on_disk"));
    }

    // The Sampler's step picture (#297): fast by default, a preference; the default leaves the file.
    void theStepPreviewIsFastAndPersists() {
        SettingsModel model(settingsFile());
        QCOMPARE(model.stepPreview(), QString("fast"));
        QCOMPARE(model.set("step_preview", "vae"), QString());
        QCOMPARE(SettingsModel(settingsFile()).stepPreview(), QString("vae"));
        QVERIFY(!model.set("step_preview", "sharp").isEmpty());
        QCOMPARE(model.set("step_preview", "fast"), QString());
        QVERIFY(!readJsonObject(settingsFile()).value().contains("step_preview"));
    }

    // Node pictures (#263): smart by default, a preference; the default leaves the file.
    void thePictureModeIsSmartAndPersists() {
        SettingsModel model(settingsFile());
        QCOMPARE(model.pictureMode(), QString("smart"));
        QCOMPARE(model.set("picture_mode", "all"), QString());
        QCOMPARE(model.pictureMode(), QString("all"));
        QCOMPARE(SettingsModel(settingsFile()).pictureMode(), QString("all"));
        QVERIFY(!model.set("picture_mode", "some").isEmpty());
        QCOMPARE(model.set("picture_mode", "smart"), QString());
        QVERIFY(!readJsonObject(settingsFile()).value().contains("picture_mode"));
    }

    // Get new templates (#699): on by default, like Reopen tabs; off is written, on again takes the key out.
    void fetchTemplatesIsOnByDefaultAndPersists() {
        SettingsModel model(settingsFile());
        QVERIFY(model.fetchTemplates());
        QCOMPARE(model.set("fetch_templates", false), QString());
        QVERIFY(!SettingsModel(settingsFile()).fetchTemplates());
        QVERIFY(!model.set("fetch_templates", "no").isEmpty());
        QCOMPARE(model.set("fetch_templates", true), QString());
        QVERIFY(!readJsonObject(settingsFile()).value().contains("fetch_templates"));
        QVERIFY(!model.templatesStatus().isEmpty());
    }

    // Reopen tabs at start (#212): on by default; off is written (the default is on), on again takes the key out.
    void restoreTabsIsOnByDefaultAndPersists() {
        SettingsModel model;
        QVERIFY(model.restoreTabs());
        QCOMPARE(model.set("restore_tabs", false), QString());
        QVERIFY(!model.restoreTabs());
        QVERIFY(!SettingsModel().restoreTabs());
        QVERIFY(!model.set("restore_tabs", "no").isEmpty());
        QCOMPARE(model.set("restore_tabs", true), QString());
        QVERIFY(!readJsonObject(settingsFile()).value().contains("restore_tabs"));
    }

    // The Corners slider and "follow Omarchy" (#467, #63) reach the Theme at once: 8 px by default, the slider's factor, or
    // Omarchy's rounding as the base; Reset leaves the option.
    void theCornersApplyLive() {
        QTemporaryDir omarchy;
        Theme theme(omarchy.path());
        SettingsModel model;
        model.attach(nullptr, nullptr, nullptr, &theme);
        QVERIFY(!model.lookCornersOmarchy());
        QCOMPARE(theme.look()->property("corner").toInt(), 8);
        QCOMPARE(model.set("look_corners", 0.75), QString());
        QCOMPARE(theme.look()->property("corner").toInt(), 12); // 8 x 2 x 0.75 = 12
        QCOMPARE(model.set("look_corners_omarchy", true), QString());
        QVERIFY(model.lookCornersOmarchy());
        QCOMPARE(theme.look()->property("corner").toInt(), 0); // no Hyprland here: square
        QCOMPARE(model.lookPreset(), QString("custom"));
        QCOMPARE(model.applyLookPreset("calm"), QString());
        QVERIFY(!model.lookCornersOmarchy());
        QCOMPARE(theme.look()->property("corner").toInt(), 8);
        QVERIFY(!readSettings(settingsFile()).document.contains("look_corners_omarchy")); // the default leaves the file
        QVERIFY(!model.set("look_corners_omarchy", "yes").isEmpty());
        QCOMPARE(model.set("hover_magnifier", true), QString());
        QVERIFY(!model.set("hover_magnifier", "yes").isEmpty());
        QCOMPARE(model.set("hover_magnifier", false), QString());
        QVERIFY(!readSettings(settingsFile()).document.contains("hover_magnifier"));
    }

    // The six sliders reach the Theme's look live; the presets set all six, a slider move after one reads Custom, and the defaults are Calm.
    void theLookSlidersApplyLiveAndPresetsAreDerived() {
        QTemporaryDir omarchy;
        Theme theme(omarchy.path());
        SettingsModel model;
        model.attach(nullptr, nullptr, nullptr, &theme);
        CanvasLook *look = theme.look();
        QCOMPARE(model.lookPreset(), QString("calm"));
        QCOMPARE(look->params().value("haloOpacity").toDouble(), 0.18);
        QCOMPARE(look->params().value("titleFont").toString(), QString("serif"));
        QCOMPARE(model.lookPresets().size(), 2);
        QCOMPARE(model.applyLookPreset("flat"), QString());
        QCOMPARE(look->params().value("titleFont").toString(), QString("ui")); // a preset is parameter values, enumerated ones too
        QCOMPARE(look->params().value("areaLayout").toString(), QString("panes"));
        QCOMPARE(model.lookPreset(), QString("flat"));
        QCOMPARE(model.lookColour(), 0.0);
        QCOMPARE(model.lookGlow(), 0.0);
        QCOMPARE(model.frost(), 0.0);
        QCOMPARE(model.lookDepth(), 0.0);
        QCOMPARE(model.lookCorners(), 0.1);
        QCOMPARE(model.lookSpacing(), 0.5);
        QCOMPARE(look->params().value("haloOpacity").toDouble(), 0.0);
        QCOMPARE(look->params().value("panelTint").toDouble(), 0.0);
        QCOMPARE(look->property("frost").toDouble(), 0.0);
        QCOMPARE(model.set("look_glow", 0.3), QString());
        QCOMPARE(model.lookPreset(), QString("custom"));
        QVERIFY(!model.set("look_spacing", 2).isEmpty());
        QCOMPARE(model.applyLookPreset("calm"), QString());
        QCOMPARE(model.lookPreset(), QString("calm"));
        QVERIFY(!readSettings(settingsFile()).document.contains("look_glow")); // Calm is the defaults: nothing stays in the file
        QCOMPARE(look->params().value("titleFont").toString(), QString("serif"));
        QVERIFY(!model.applyLookPreset("loud").isEmpty());
    }

    // Frost: the glass of the kit's controls over a picture. 0.6 by default; the Theme's look follows it live; 0 is off (the look
    // reads 0, which the kit takes as plain chips); a value outside 0 to 1 is refused; the default leaves the file.
    void theFrostAppliesLiveAndZeroIsOff() {
        QTemporaryDir omarchy;
        Theme theme(omarchy.path());
        SettingsModel model;
        model.attach(nullptr, nullptr, nullptr, &theme);
        QCOMPARE(model.frost(), 0.6);
        QCOMPARE(theme.look()->property("frost").toDouble(), 0.6);
        QCOMPARE(model.set("frost", 0.3), QString());
        QCOMPARE(theme.look()->property("frost").toDouble(), 0.3);
        QCOMPARE(SettingsModel().frost(), 0.3);
        QVERIFY(!model.set("frost", 1.5).isEmpty());
        QVERIFY(!model.set("frost", "strong").isEmpty());
        QCOMPARE(theme.look()->property("frost").toDouble(), 0.3);
        QCOMPARE(model.set("frost", 0), QString());
        QCOMPARE(theme.look()->property("frost").toDouble(), 0.0);
        QCOMPARE(model.set("frost", 0.6), QString());
        QVERIFY(!readSettings(settingsFile()).document.contains("frost"));
    }

    // --- providers ---

    void withoutAProvidersFileTheDefaultsShowAsNotSaved() {
        SettingsModel model;
        const QVariantList providers = model.providers();
        QCOMPARE(providers.size(), defaultProviderInstances().size());
        const QVariantMap first = providers.first().toMap();
        QCOMPARE(first.value("name").toString(), QStringLiteral("This machine"));
        QCOMPARE(first.value("saved").toBool(), false);
        QCOMPARE(model.providersProblem(), QString());
        QVERIFY(!QFile::exists(providersFile())); // only a change writes it
    }

    // #403 part 4: the line under a paid service's budget says the month's figures as a run's own check does ($0.0263, never nine decimals), and what it
    // counts truthfully: a job of unknown cost is counted at its estimate where it had one (a job sent with no price held none).
    void theSpendLineIsRoundedAndSaysWhatUnknownJobsAreCountedAt() {
        SettingsModel model;
        QCOMPARE(model.addPreset("fal"), QString());
        const int fal = model.providers().size() - 1;
        SpendLedger ledger;
        const QString token = ledger.reserve("fal.ai", 26214400, std::nullopt, false)->token; // $0.0262144
        ledger.settle(token, 26214400, 2);
        QString line = model.providers().at(fal).toMap().value("spendLine").toString();
        QVERIFY2(line.startsWith("$0.0263 spent in ") && !line.contains("0.0262144"), qPrintable(line));
        QVERIFY2(line.contains("2 jobs of unknown cost, counted at their estimate where there was one"), qPrintable(line));
        QCOMPARE(model.setProviderField(fal, "monthly_budget_usd", "5"), QString());
        line = model.providers().at(fal).toMap().value("spendLine").toString();
        QVERIFY2(line.startsWith("$0.0263 of $5.00 spent in "), qPrintable(line));
        // A budget the file holds that cannot be one is said, not shown as none.
        QCOMPARE(loadProviderInstances(providersFile()).value().last().settings.value("monthly_budget_usd").toDouble(), 5.0);
        QByteArray file = [&] { QFile f(providersFile()); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); }();
        file.replace("\"monthly_budget_usd\": 5", "\"monthly_budget_usd\": \"five\"");
        writeFile(providersFile(), file);
        SettingsModel again;
        const QString problem = again.providers().at(fal).toMap().value("spendProblem").toString();
        QVERIFY2(problem.contains("monthly_budget_usd") && problem.contains("five"), qPrintable(problem));
    }

    void anHttpProviderCanBeAddedWithItsSettings() {
        SettingsModel model;
        QCOMPARE(model.addPreset("local-openai"), QString());
        const int added = model.providers().size() - 1;
        QStringList names;
        for (const QVariant &field : model.providers().at(added).toMap().value("fields").toList())
            names << field.toMap().value("name").toString();
        QCOMPARE(names, (QStringList{"api", "image_models", "text_models", "timeout_s"}));
        QCOMPARE(model.setProviderField(added, "image_models", "gpt-image-1, dall-e-3"), QString());
        const ProviderInstance saved = loadProviderInstances(providersFile()).value().last();
        QCOMPARE(saved.type, QStringLiteral("http"));
        QCOMPARE(saved.settings.value("image_models").toString(), QStringLiteral("gpt-image-1, dall-e-3"));
    }

    // An install replaces the Test's stale line at once (status "Installing..."), takes the replacement away if it fails, and after a success runs
    // the Test once more for the folders and the cache.
    void anInstallReplacesTheStaleTestAndEndsWithOneCheck() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ProviderInstance row;
        row.name = QStringLiteral("spark");
        row.type = QStringLiteral("ssh");
        row.address = QStringLiteral("ssh://spark");
        const QString providers = dir.filePath("providers.json");
        QVERIFY(saveProviderInstances(providers, {row}).isEmpty());
        SettingsModel model(dir.filePath("settings.json"), providers);
        const auto status = [&] {
            for (const QVariant &each : model.providers())
                if (each.toMap().value("name").toString() == QLatin1String("spark"))
                    return each.toMap().value("status").toString();
            return QString();
        };
        emit model.hostUpdates()->started(QStringLiteral("spark"), true);
        QCOMPARE(model.providerTests().value("spark").toMap().value("state").toString(), QStringLiteral("installing"));
        QVERIFY(model.providerTests().value("spark").toMap().value("text").toString().isEmpty());
        QCOMPARE(status(), QStringLiteral("installing"));
        emit model.hostUpdates()->finished(QStringLiteral("spark"), false, true); // failed: no Test line before it, so none now
        QVERIFY(!model.providerTests().contains("spark"));
        emit model.hostUpdates()->started(QStringLiteral("spark"), true);
        emit model.hostUpdates()->finished(QStringLiteral("spark"), true, true); // done: one Test follows, for the folders and the cache
        QCOMPARE(model.providerTests().value("spark").toMap().value("state").toString(), QStringLiteral("running"));
        QVERIFY(model.providerTests().value("spark").toMap().value("text").toString().contains(QStringLiteral("Connecting")));
        // An update (not an install) leaves the Test line alone.
        emit model.hostUpdates()->started(QStringLiteral("spark"), false);
        QCOMPARE(model.providerTests().value("spark").toMap().value("state").toString(), QStringLiteral("running"));
    }

    // The `managed` mark of a host Fugue set up is an object, not a text field: it must not show as an empty field in the row.
    void theManagedMarkIsNotAField() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ProviderInstance row;
        row.name = QStringLiteral("spark");
        row.type = QStringLiteral("ssh");
        row.address = QStringLiteral("ssh://spark");
        row.settings = QJsonObject{{"helper", QStringLiteral("~/.local/lib/fugue/fugue-helper-cuda")}, {"managed", QJsonObject{{"by", "fugue pair"}, {"host", "spark"}}}};
        const QString providers = dir.filePath("providers.json");
        QVERIFY(saveProviderInstances(providers, {row}).isEmpty());
        SettingsModel model(dir.filePath("settings.json"), providers);
        QStringList names;
        for (const QVariant &each : model.providers())
            if (each.toMap().value("name").toString() == QLatin1String("spark"))
                for (const QVariant &field : each.toMap().value("fields").toList())
                    names << field.toMap().value("name").toString();
        QVERIFY(names.contains(QStringLiteral("helper")));
        QVERIFY2(!names.contains(QStringLiteral("managed")), qPrintable(names.join(',')));
    }

    // An ssh host (spec 8.7): several can be added, each with its own name; the address is typed as a destination and stored as ssh://<destination>; there is
    // no key; Test connects (a fake ssh that links the tunnel to a local server, no real ssh) and says what answered, or why not.
    void sshHostsAreAddedByDestinationAndTested() {
        QTemporaryDir host;
        QVERIFY(host.isValid());
        QDir().mkpath(host.filePath("run"));
        QFile::setPermissions(host.filePath("run"), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        QDir().mkpath(host.filePath("models"));
        const auto write = [&](const QString &name, const QByteArray &bytes) {
            QDir().mkpath(QFileInfo(host.filePath(name)).absolutePath());
            QFile file(host.filePath(name));
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write(bytes);
        };
        fugue::test::FakeHttpServer server;
        QVERIFY(server.listenLocal(host.filePath("srv.sock")));
        write("spark/target", host.filePath("srv.sock").toUtf8());
        server.on("POST", "/fugue/v1/describe", [](const fugue::test::HttpRequest &) {
            const QJsonObject body{{"protocol", 1}, {"engine", "sdcpp"}, {"shares_filesystem", false}, {"gpu", "NVIDIA GB10"},
                                   {"capabilities", QJsonArray{"latent.sample"}}, {"host", "spark"},
                                   {"build", QJsonObject{{"helper", "0.1.0"}, {"fork", QStringLiteral(FUGUE_ENGINE_FORK)}, {"ggml", QStringLiteral(FUGUE_ENGINE_GGML)},
                                                         {"cutlass", QJsonValue::Null}, {"backend", "cuda"}}},
                                   {"operations", QJsonArray{"job_refs"}}};
            return fugue::test::HttpResponse{200, QJsonDocument(body).toJson(QJsonDocument::Compact)};
        });
        // The host's model list: two files in one of its two model folders, and a fetch cache with room.
        const QString modelsRoot = host.filePath("models");
        server.on("POST", "/fugue/v1/models", [modelsRoot](const fugue::test::HttpRequest &) {
            const auto file = [&](const QString &name) { return QJsonObject{{"name", name}, {"size", 1000}, {"root", modelsRoot}}; };
            const QJsonObject body{{"models", QJsonArray{file("checkpoints/a.safetensors"), file("loras/b.safetensors"), QJsonObject{{"name", "c.gguf"}, {"size", 1}, {"root", QFileInfo(modelsRoot).absolutePath() + "/fugue-cache"}}}},
                                   {"fetch", QJsonObject{{"enabled", true}, {"free_bytes", 310e9}, {"quota_bytes", 200e9}, {"hosts", QJsonArray{"huggingface.co"}}}}};
            return fugue::test::HttpResponse{200, QJsonDocument(body).toJson(QJsonDocument::Compact)};
        });
        qputenv("FUGUE_SSH", QFINDTESTDATA("../engine/fake_ssh.sh").toUtf8());
        qputenv("FAKE_SSH_DIR", host.path().toUtf8());
        qputenv("XDG_RUNTIME_DIR", host.filePath("run").toUtf8());
        const auto cleanUp = qScopeGuard([] {
            SshSession::stopAll();
            qunsetenv("FUGUE_SSH");
            qunsetenv("FAKE_SSH_DIR");
            qunsetenv("XDG_RUNTIME_DIR");
        });

        SettingsModel model;
        QVERIFY(providerPresetById("ssh-host").needsAddress);
        QCOMPARE(model.addPreset("ssh-host"), QString());
        QCOMPARE(model.addPreset("ssh-host"), QString()); // any number of them, each with its own name
        const int first = model.providers().size() - 2;
        QCOMPARE(model.providers().at(first).toMap().value("name").toString(), QStringLiteral("SSH host"));
        QCOMPARE(model.providers().at(first + 1).toMap().value("name").toString(), QStringLiteral("SSH host 2"));
        // One with a destination (typed, or chosen from the Tailscale list) is named by its machine; a taken name gets " 2".
        const struct {
            const char *destination, *name;
        } named[] = {{"me@omarchy-grokbot:2222", "omarchy-grokbot"}, {"omarchy-grokbot", "omarchy-grokbot 2"}, {"local", "SSH host 3"}};
        for (const auto &[destination, name] : named) {
            QCOMPARE(model.presetName("ssh-host", destination), QString::fromLatin1(name));
            QCOMPARE(model.addPreset("ssh-host", destination), QString());
            QCOMPARE(model.providers().constLast().toMap().value("name").toString(), QString::fromLatin1(name));
        }
        QVariantMap row = model.providers().at(first).toMap();
        QVERIFY(row.value("ssh").toBool());
        QVERIFY(!row.value("keyRequired").toBool());
        QCOMPARE(row.value("status").toString(), QStringLiteral("needsHost"));
        QStringList names;
        for (const QVariant &field : row.value("fields").toList())
            names << field.toMap().value("name").toString();
        QCOMPARE(names, (QStringList{"jump", "models", "helper", "cache", "cache_max_gb", "idle_timeout_s"}));
        // A host added here has a fetch cache, so models can be downloaded onto it as onto this computer; its own value is kept.
        QCOMPARE(loadProviderInstances(providersFile()).value().at(first).settings.value("cache").toString(), QStringLiteral("~/fugue-cache"));

        // The address is the destination as typed; the file has ssh://. Nothing that ssh could read as an option is taken.
        QVERIFY(!model.setProviderField(first, "address", "-oProxyCommand=x").isEmpty());
        QVERIFY(!model.setProviderField(first, "address", "a b").isEmpty());
        QCOMPARE(model.setProviderField(first, "address", "spark"), QString());
        QCOMPARE(model.providers().at(first).toMap().value("address").toString(), QStringLiteral("spark"));
        // A destination alone does not make it Ready: nothing says the helper is there until a Test (or a describe) has answered.
        QCOMPARE(model.providers().at(first).toMap().value("status").toString(), QStringLiteral("notTested"));
        QCOMPARE(model.providers().at(first).toMap().value("statusText").toString(), QStringLiteral("Used for AI nodes")); // a routing line: its health is on the dim line
        QVERIFY(model.providers().at(first).toMap().value("serviceLine").toString().contains(QStringLiteral("Not checked")));
        QVERIFY(!model.providers().at(first).toMap().value("statusStrong").toBool());
        QCOMPARE(loadProviderInstances(providersFile()).value().at(first).address, QStringLiteral("ssh://spark"));
        QVERIFY(!model.setProviderField(first, "jump", "-J x").isEmpty());
        QCOMPARE(model.setProviderField(first, "jump", "me@bastion"), QString());
        QCOMPARE(model.setProviderField(first, "helper", QFINDTESTDATA("../engine/fake_ssh_helper.sh")), QString());
        QCOMPARE(model.setProviderField(first, "models", host.filePath("models")), QString());
        QVERIFY(!model.setProviderField(first, "cache_max_gb", "lots").isEmpty());
        QVERIFY(loadProviderInstances(providersFile()).value().at(first).key.isEmpty()); // there is no key to write

        QSignalSpy tests(&model, &SettingsModel::providerTestsChanged);
        model.testProvider("SSH host");
        QCOMPARE(model.providerTests().value("SSH host").toMap().value("state").toString(), QStringLiteral("running"));
        QTRY_COMPARE_WITH_TIMEOUT(model.providerTests().value("SSH host").toMap().value("state").toString(), QStringLiteral("ok"), 5000);
        // The line the describe gave, then the model folders found (one of the one named), then the fetch cache's room.
        QCOMPARE(model.providerTests().value("SSH host").toMap().value("text").toString(),
                 QStringLiteral("Connected: NVIDIA GB10, helper 0.1.0, engine %1 (matches this Fugue)\nModel folders found: 1 of 1\nFetch cache: 310 GB free, limit 200 GB")
                     .arg(QStringLiteral(FUGUE_ENGINE_FORK).left(7)));
        QCOMPARE(model.providers().at(first).toMap().value("status").toString(), QStringLiteral("ready")); // a Test that answered
        const QVariantMap tested = model.providers().at(first).toMap();
        QCOMPARE(tested.value("hostFolders").toList().size(), 1);
        QCOMPARE(tested.value("hostFolders").toList().at(0).toMap().value("files").toInt(), 2);
        QCOMPARE(tested.value("hostCacheText").toString(), QStringLiteral("Fetch cache: 310 GB free, limit 200 GB"));
        // Folders are added by typing their path on the host and removed from the list: both write the `models` field.
        QVERIFY(!model.addHostFolder(first, "relative").isEmpty());
        QCOMPARE(model.addHostFolder(first, "/data/more"), QString());
        QCOMPARE(loadProviderInstances(providersFile()).value().at(first).settings.value("models").toString(), modelsRoot + QStringLiteral(":/data/more"));
        QCOMPARE(model.providers().at(first).toMap().value("hostFolders").toList().size(), 2);
        QCOMPARE(model.providers().at(first).toMap().value("hostFoldersText").toString(),
                 QStringLiteral("Model folders found: 1 of 2. No models in /data/more"));
        QCOMPARE(model.removeHostFolder(first, 1), QString());
        QCOMPARE(loadProviderInstances(providersFile()).value().at(first).settings.value("models").toString(), modelsRoot);
        QVERIFY(!model.removeHostFolder(first, 5).isEmpty());
        // With no folder set the list is the host's own roots, and its fetch cache (a root of its list too) is no model folder: never written
        // back to `models`, which the helper would refuse. A host never read has no list to build on, so the first add is refused.
        QCOMPARE(model.setProviderField(first, "models", ""), QString());
        QCOMPARE(model.providers().at(first).toMap().value("hostFolders").toList().size(), 1);
        QCOMPARE(model.addHostFolder(first, "/data/more"), QString());
        QCOMPARE(loadProviderInstances(providersFile()).value().at(first).settings.value("models").toString(), modelsRoot + QStringLiteral(":/data/more"));
        QVERIFY(!model.addHostFolder(first + 1, "/data/more").isEmpty()); // "SSH host 2" was never read
        QVERIFY(loadProviderInstances(providersFile()).value().at(first + 1).settings.value("models").toString().isEmpty());
        // But a host whose Test said it has none of the usual folders (or whose helper cannot list) has nothing to keep: the add is the way in.
        QVERIFY(model.providerTests().value("SSH host 2").toMap().value("noModelFolders").toBool() == false);
        QFile::remove(host.filePath("down/fail"));
        QCOMPARE(model.setProviderField(first + 1, "address", "spark"), QString());
        QCOMPARE(model.setProviderField(first + 1, "helper", QFINDTESTDATA("../engine/fake_ssh_helper.sh")), QString());
        QCOMPARE(model.setProviderField(first + 1, "models", ""), QString());
        QCOMPARE(model.setProviderField(first + 1, "cache", ""), QString()); // with a cache a fresh host starts on an empty models folder (no error)
        model.testProvider("SSH host 2");
        QTRY_COMPARE_WITH_TIMEOUT(model.providerTests().value("SSH host 2").toMap().value("state").toString(), QStringLiteral("error"), 5000);
        QVERIFY2(model.providerTests().value("SSH host 2").toMap().value("noModelFolders").toBool(), qPrintable(model.providerTests().value("SSH host 2").toMap().value("text").toString()));
        QCOMPARE(model.addHostFolder(first + 1, "/data/first"), QString());
        QCOMPARE(loadProviderInstances(providersFile()).value().at(first + 1).settings.value("models").toString(), QStringLiteral("/data/first"));

        // A host that ssh cannot reach says what ssh said and what to do.
        write("down/fail", "ssh: Could not resolve hostname down: Name or service not known\n");
        QCOMPARE(model.setProviderField(first + 1, "address", "down"), QString());
        model.testProvider("SSH host 2");
        QTRY_COMPARE_WITH_TIMEOUT(model.providerTests().value("SSH host 2").toMap().value("state").toString(), QStringLiteral("error"), 5000);
        const QVariantMap failed = model.providerTests().value("SSH host 2").toMap();
        QVERIFY2(failed.value("text").toString().contains("ssh said: ssh: Could not resolve hostname"), qPrintable(failed.value("text").toString()));
        QVERIFY(failed.value("hint").toString().contains("ssh down"));
        // A row that is not an ssh host has no Test.
        const int before = tests.size();
        model.testProvider("This machine");
        QCOMPARE(tests.size(), before);
    }

    // While a pod is recorded, a new RunPod key is tried against that pod first (Fugue ends the pod with it): saved only on a 200; a 401, 403
    // or 404 keeps the old key and says why; clearing stays refused. A fake RunPod on loopback, a scratch home: no real key or call.
    void aNewKeyIsCheckedAgainstTheRecordedPod() {
        fugue::test::FakeHttpServer runpod;
        QVERIFY(runpod.listen());
        runpod.on("GET", "/v2/pods/pod123", [](const fugue::test::HttpRequest &request) {
            const QByteArray key = request.headers.value("authorization");
            if (key == "Bearer rpa_SAME_ACCOUNT")
                return fugue::test::HttpResponse{200, R"({"id":"pod123"})"};
            if (key == "Bearer rpa_OTHER_ACCOUNT")
                return fugue::test::HttpResponse{404, R"({"detail":"pod not found"})", "application/problem+json"};
            if (key == "Bearer rpa_NO_SCOPE")
                return fugue::test::HttpResponse{403, R"({"detail":"forbidden"})", "application/problem+json"};
            return fugue::test::HttpResponse{401, R"({"detail":"bad key"})", "application/problem+json"};
        });
        qputenv("FUGUE_RUNPOD_API", runpod.origin() + "/v2");
        const auto cleanUp = qScopeGuard([] {
            qunsetenv("FUGUE_RUNPOD_API");
            QFile::remove(runPodStatePath());
            RunPodSecrets().setApiKey({});
        });
        SettingsModel model;
        QCOMPARE(model.addPreset("runpod"), QString());
        const int row = model.providers().size() - 1;
        const QString name = model.providers().at(row).toMap().value("name").toString();
        QCOMPARE(model.setProviderField(row, "key", "rpa_OLD"), QString());
        RunPodState up;
        up.state = "ready";
        up.podId = "pod123";
        QDir().mkpath(QFileInfo(runPodStatePath()).path());
        QVERIFY(writeJsonFile(runPodStatePath(), QJsonObject{{name, up.toJson()}}).isEmpty());
        QVERIFY(model.providers().at(row).toMap().value("podHeld").toBool());
        QSignalSpy replaced(model.runpod(), &RunPodModel::keyReplaced);
        const auto tryKey = [&](const QString &key) {
            replaced.clear();
            model.runpod()->replaceKey(key);
            const bool checking = model.runpod()->keyChecking(); // the check shows while it runs
            replaced.wait(5000);
            return std::tuple(checking, replaced.size(), replaced.value(0).value(0).toString());
        };
        const auto asked = [&](const QString &key) {
            const auto [checking, answers, problem] = tryKey(key);
            [&] { QVERIFY(checking); QCOMPARE(answers, 1); QVERIFY(!model.runpod()->keyChecking()); }();
            return problem;
        };
        for (const QString &key : {QStringLiteral("rpa_OTHER_ACCOUNT"), QStringLiteral("rpa_NO_SCOPE")}) {
            const QString problem = asked(key);
            QVERIFY2(problem.contains("can't see the running pod " + name) && problem.contains("Stop the pod first"), qPrintable(problem));
            QCOMPARE(RunPodSecrets().apiKey(), QString("rpa_OLD"));
        }
        QVERIFY(asked("rpa_BAD").contains("RunPod refused this key"));
        QCOMPARE(RunPodSecrets().apiKey(), QString("rpa_OLD"));
        QCOMPARE(asked("rpa_SAME_ACCOUNT"), QString());
        QCOMPARE(RunPodSecrets().apiKey(), QString("rpa_SAME_ACCOUNT"));
        QCOMPARE(runpod.requestsTo("GET", "/v2/pods/pod123").last().headers.value("authorization"), QByteArray("Bearer rpa_SAME_ACCOUNT"));
        // Clearing, and any other way in, stays blocked while the pod is recorded.
        QVERIFY(!model.setProviderField(row, "key", "").isEmpty());
        QVERIFY(!model.setProviderField(row, "key", "rpa_x").isEmpty());
        QCOMPARE(RunPodSecrets().apiKey(), QString("rpa_SAME_ACCOUNT"));
    }

    // RunPod is one account with any number of entries (each its own pod); two entries never share a network volume.
    void runpodEntriesAreSeveralAndDoNotShareAVolume() {
        SettingsModel model;
        QCOMPARE(model.addPreset("runpod"), QString());
        QCOMPARE(model.addPreset("runpod"), QString());
        const int second = model.providers().size() - 1;
        QCOMPARE(model.providers().at(second - 1).toMap().value("name").toString(), QStringLiteral("RunPod"));
        QCOMPARE(model.providers().at(second).toMap().value("name").toString(), QStringLiteral("RunPod 2"));
        QCOMPARE(model.setProviderField(second - 1, "volume_id", "vol123"), QString());
        const QString refused = model.setProviderField(second, "volume_id", "vol123");
        QVERIFY(refused.contains("RunPod") && refused.contains("vol123"));
        QCOMPARE(model.setProviderField(second, "volume_id", "vol456"), QString());
        QCOMPARE(model.setProviderField(second - 1, "volume_id", "vol123"), QString()); // its own volume again is no conflict
    }

    // A RunPod setting with a default shows it as its value (spec 8.12): typing the default stores nothing, so it follows the build (the
    // image); "$5" is 5, 0 is kept (no budget), and a word is refused.
    void runpodDefaultsAreValuesAndAreNotStored() {
        SettingsModel model;
        QCOMPARE(model.addPreset("runpod"), QString());
        const int added = model.providers().size() - 1;
        const auto field = [&](const QString &name) {
            for (const QVariant &f : model.providers().at(added).toMap().value("fields").toList())
                if (f.toMap().value("name").toString() == name)
                    return f.toMap();
            return QVariantMap();
        };
        QCOMPARE(field("budget_usd").value("defaultValue").toString(), QString("2"));
        QCOMPARE(field("idle_minutes").value("defaultValue").toString(), QString("10"));
        QCOMPARE(field("image").value("defaultValue").toString(), RunPodSettings::defaultImage());
        QCOMPARE(model.setProviderField(added, "image", field("image").value("defaultValue")), QString());
        QCOMPARE(model.setProviderField(added, "budget_usd", "2.00"), QString());
        QCOMPARE(model.setProviderField(added, "idle_minutes", "15"), QString());
        ProviderInstance saved = loadProviderInstances(providersFile()).value().last();
        QVERIFY(!saved.settings.contains("image"));
        QVERIFY(!saved.settings.contains("budget_usd"));
        QCOMPARE(saved.settings.value("idle_minutes").toString(), QString("15"));
        QCOMPARE(model.setProviderField(added, "budget_usd", "$5"), QString());
        QCOMPARE(loadProviderInstances(providersFile()).value().last().settings.value("budget_usd").toString(), QString("5"));
        QCOMPARE(model.setProviderField(added, "budget_usd", "0"), QString());
        QCOMPARE(loadProviderInstances(providersFile()).value().last().settings.value("budget_usd").toString(), QString("0"));
        QVERIFY(!model.setProviderField(added, "budget_usd", "lots").isEmpty());
        QCOMPARE(model.setProviderField(added, "cloud", "community"), QString());
        QCOMPARE(loadProviderInstances(providersFile()).value().last().settings.value("cloud").toString(), QString("COMMUNITY"));
    }

    void aHelperProviderCanBeAddedWithItsIdleTimeout() {
        SettingsModel model;
        QCOMPARE(model.addPreset("fugue-helper-host", "https://studio.example.ts.net"), QString());
        const int added = model.providers().size() - 1;
        QCOMPARE(model.setProviderField(added, "address", ""), QString()); // this computer's helper: the tests have none, so it is the only one
        QCOMPARE(model.setProviderField(added, "name", "Second helper"), QString()); // "Fugue helper" is the found one: no settings
        const QVariantList fields = model.providers().at(added).toMap().value("fields").toList();
        QCOMPARE(fields.size(), 1);
        QCOMPARE(fields.first().toMap().value("name").toString(), QStringLiteral("idle_timeout_s"));
        QCOMPARE(fields.first().toMap().value("set").toBool(), false);
        QCOMPARE(model.setProviderField(added, "idle_timeout_s", "120"), QString());
        const ProviderInstance saved = loadProviderInstances(providersFile()).value().last();
        QCOMPARE(saved.type, QStringLiteral("fugue-helper"));
        QCOMPARE(saved.settings.value("idle_timeout_s").toString(), QStringLiteral("120"));
    }

    void aProviderChangeWritesEveryInstanceOwnerOnly() {
        SettingsModel model;
        QCOMPARE(model.addPreset("omarchy-host"), QString());
        const int added = model.providers().size() - 1;
        QCOMPARE(model.setProviderField(added, "name", "Studio box"), QString());
        QCOMPARE(model.setProviderField(added, "address", "https://studio.example.ts.net"), QString());
        QCOMPARE(model.setProviderField(added, "enabled", false), QString());
        QCOMPARE(QFile::permissions(providersFile()) & (QFile::ReadGroup | QFile::ReadOther | QFile::WriteGroup | QFile::WriteOther),
                 QFile::Permissions());
        const auto loaded = loadProviderInstances(providersFile());
        QVERIFY(loaded.ok());
        QCOMPARE(loaded.value().size(), defaultProviderInstances().size() + 1);
        QCOMPARE(loaded.value().first().name, QStringLiteral("This machine"));
        QCOMPARE(loaded.value().last().name, QStringLiteral("Studio box"));
        QCOMPARE(loaded.value().last().enabled, false);
        QCOMPARE(model.providers().first().toMap().value("saved").toBool(), true);
    }

    void aKeyIsWrittenButNeverShown() {
        SettingsModel model;
        QCOMPARE(model.setProviderField(0, "key", "sk-very-secret"), QString());
        const QVariantMap first = model.providers().first().toMap();
        QCOMPARE(first.value("keySet").toBool(), true);
        QVERIFY(!QString::fromUtf8(QJsonDocument::fromVariant(model.providers()).toJson()).contains("sk-very-secret"));
        QCOMPARE(loadProviderInstances(providersFile()).value().first().key, QStringLiteral("sk-very-secret"));
        QCOMPARE(model.setProviderField(0, "key", ""), QString()); // cleared
        QCOMPARE(loadProviderInstances(providersFile()).value().first().key, QString());
    }

    void secretModuleSettingsAreMaskedToo() {
        ProviderInstance instance; // one the person added: a found service shows no settings at all
        instance.name = "Own server";
        instance.type = "http";
        instance.address = "http://127.0.0.1:1234";
        instance.settings.insert("api_token", "tok-123");
        instance.settings.insert("steps_limit", "40");
        QVERIFY(saveProviderInstances(providersFile(), {instance}).isEmpty());
        SettingsModel model;
        const QVariantList fields = model.providers().first().toMap().value("fields").toList();
        QCOMPARE(fields.size(), 4 + 2); // the http server's four, then the two the file holds
        for (const QVariant &field : fields) {
            const QVariantMap f = field.toMap();
            if (f.value("name") != "api_token" && f.value("name") != "steps_limit")
                continue;
            if (f.value("name") == "api_token") {
                QCOMPARE(f.value("secret").toBool(), true);
                QCOMPARE(f.value("value").toString(), QString());
                QCOMPARE(f.value("set").toBool(), true);
            } else {
                QCOMPARE(f.value("value").toString(), QStringLiteral("40"));
            }
        }
        QCOMPARE(model.setProviderField(0, "steps_limit", "50"), QString());
        QCOMPARE(loadProviderInstances(providersFile()).value().first().settings.value("steps_limit").toString(),
                 QStringLiteral("50"));
        QCOMPARE(loadProviderInstances(providersFile()).value().first().settings.value("api_token").toString(),
                 QStringLiteral("tok-123"));
    }

    void badProviderChangesAreRefused() {
        SettingsModel model;
        QCOMPARE(model.addPreset("omarchy-host"), QString());
        const int added = model.providers().size() - 1;
        QVERIFY(!model.setProviderField(added, "name", "This machine").isEmpty()); // taken
        QVERIFY(!model.setProviderField(added, "name", " ").isEmpty());
        QVERIFY(!model.setProviderField(added, "address", "not a url").isEmpty());
        QVERIFY(!model.setProviderField(added, "address", "ftp://host").isEmpty());
        QVERIFY(!model.setProviderField(99, "name", "X").isEmpty());
    }

    void providersAreReorderedAndRemoved() {
        SettingsModel model;
        QCOMPARE(model.addPreset("omarchy-host"), QString());
        const int added = model.providers().size() - 1;
        const QString name = model.providers().at(added).toMap().value("name").toString();
        // It moves to the first place of its own machine's card, wherever the defaults put that card.
        int first = added;
        const QString machine = model.providers().at(added).toMap().value("machineId").toString();
        for (int at = added; at >= 0 && model.providers().at(at).toMap().value("machineId").toString() == machine; --at)
            first = at;
        QCOMPARE(model.moveProvider(added, first), QString());
        QCOMPARE(model.providers().at(first).toMap().value("name").toString(), name);
        QCOMPARE(model.moveProvider(first, 0), QString()); // never out of its card, so the order of the cards stays
        QCOMPARE(model.providers().at(first).toMap().value("name").toString(), name);
        QCOMPARE(model.removeProvider(first), QString());
        const auto after = loadProviderInstances(providersFile()); // kept: a range-for over the temporary's value() would dangle
        QVERIFY(after);
        for (const ProviderInstance &left : after.value())
            QVERIFY(left.name != name);
    }

    // The page's lines: each entry says which machine's card it is in, what it offers and who made it (the engine keeps a machine together).
    void providersSayWhichMachineTheyAreOnAndWhatTheyOffer() {
        writeFile(providersFile(),
                  QByteArray("{\"providers\": [{\"name\": \"This machine\", \"type\": \"omarchy\"},"
                             "{\"name\": \"gx10-f5f4\", \"type\": \"omarchy\", \"address\": \"https:" "//gx10-f5f4.taild10b64.ts.net\"},"
                             "{\"name\": \"Fugue helper\", \"type\": \"fugue-helper\"},"
                             "{\"name\": \"RunPod\", \"type\": \"runpod\"},"
                             "{\"name\": \"gx10-helper\", \"type\": \"fugue-helper\", \"address\": \"http:" "//100.84.169.13:8787\","
                             "\"managed\": {\"by\": \"fugue pair\", \"host\": \"gx10-f5f4\"}}]}"));
        SettingsModel model;
        const QVariantList list = model.providers();
        QStringList names, titles;
        for (const QVariant &entry : list) {
            names << entry.toMap().value("name").toString();
            if (entry.toMap().value("machineFirst").toBool())
                titles << entry.toMap().value("machineTitle").toString();
        }
        QCOMPARE(names, (QStringList{"This machine", "Fugue helper", "gx10-f5f4", "gx10-helper", "RunPod"}));
        QCOMPARE(titles, (QStringList{"This computer", "gx10-f5f4", "RunPod"}));
        QCOMPARE(list[1].toMap().value("offerTitle").toString(), QStringLiteral("Images and model tools"));
        QVERIFY(list[2].toMap().value("serviceLine").toString().contains("found by omarchy-local-ai"));
        QVERIFY(list[3].toMap().value("serviceLine").toString().contains("fugue pair"));
        QVERIFY(list[3].toMap().value("machineLast").toBool() && !list[3].toMap().value("machineFirst").toBool());
        QCOMPARE(model.moveProvider(2, 3), QString()); // inside its machine
        QCOMPARE(model.providers().at(3).toMap().value("name").toString(), QStringLiteral("gx10-f5f4"));
        QCOMPARE(model.moveMachine(2, -1), QString()); // the gx10's card goes above This computer, whole
        QCOMPARE(model.providers().at(0).toMap().value("name").toString(), QStringLiteral("gx10-helper"));
        QCOMPARE(model.providers().at(2).toMap().value("name").toString(), QStringLiteral("This machine"));
        QCOMPARE(model.moveMachine(0, -1), QString()); // already first: nothing moves
        QCOMPARE(model.moveProvider(2, 4), QString()); // held to This computer's card: This machine goes last in it, not past RunPod
        QCOMPARE(model.providers().at(3).toMap().value("name").toString(), QStringLiteral("This machine"));
        QCOMPARE(model.providers().at(4).toMap().value("name").toString(), QStringLiteral("RunPod"));
    }

    // The detail page shows only what applies: a found service has no fields, a helper on another machine has no idle setting (it ends itself
    // there), an http server's settings have plain words. Found means Fugue itself detects it, and it is on: an entry that is off, or whose
    // service is gone, or that the person added (even under a host's name) keeps its fields, its switch and its Remove.
    void aDetailPageShowsOnlyTheSettingsThatApply() {
        const QByteArray home = qgetenv("HOME");
        const auto restore = qScopeGuard([home] { qputenv("HOME", home); });
        qputenv("HOME", m_home.filePath("home").toUtf8());
        writeFile(m_home.filePath("home/.local/state/omarchy/agent-local/network.json"),
                  QJsonDocument(QJsonObject{{"hosts", QJsonObject{{"gx10-f5f4", QJsonObject{{"dns", "gx10-f5f4.taild10b64.ts.net"}, {"paired", true}}}}}}).toJson());
        writeFile(providersFile(),
                  QByteArray("{\"providers\": [{\"name\": \"This machine\", \"type\": \"omarchy\", \"api\": \"x\"},"
                             "{\"name\": \"gx10-f5f4\", \"type\": \"omarchy\", \"address\": \"https:" "//gx10-f5f4.taild10b64.ts.net\"},"
                             "{\"name\": \"gx10-helper\", \"type\": \"fugue-helper\", \"address\": \"http:" "//100.84.169.13:8787\", \"idle_timeout_s\": 600,"
                             "\"managed\": {\"by\": \"fugue pair\", \"host\": \"gx10-f5f4\"}},"
                             "{\"name\": \"old-host\", \"type\": \"omarchy\", \"address\": \"https:" "//old-host.example.ts.net\"},"
                             "{\"name\": \"studio\", \"type\": \"omarchy\", \"address\": \"https:" "//studio.example.ts.net\"},"
                             "{\"name\": \"Local server\", \"type\": \"http\", \"address\": \"http:" "//127.0.0.1:1234\"}]}"));
        SettingsModel model;
        const auto byName = [&] {
            QMap<QString, QVariantMap> map;
            for (const QVariant &entry : model.providers())
                map.insert(entry.toMap().value("name").toString(), entry.toMap());
            return map;
        };
        QMap<QString, QVariantMap> list = byName();
        for (const char *name : {"This machine", "gx10-f5f4"}) {
            QVERIFY2(list.value(name).value("found").toBool(), name);
            QVERIFY2(list.value(name).value("fields").toList().isEmpty(), name); // no raw api, no idle_timeout_s
        }
        QVERIFY(!list.value("gx10-helper").value("found").toBool());
        QVERIFY(list.value("gx10-helper").value("fields").toList().isEmpty()); // idle_timeout_s is dead for it: not shown
        QVERIFY2(!list.value("old-host").value("found").toBool(), "(b) its host is no longer paired: it can be removed");
        QVERIFY2(!list.value("studio").value("found").toBool(), "(c) added by hand under its host's name: it keeps its address, name and key");
        for (const QVariant &field : list.value("Local server").value("fields").toList()) {
            const QVariantMap f = field.toMap();
            QVERIFY2(f.value("label").toString() != f.value("name").toString(), qPrintable(f.value("name").toString())); // plain words, not the file's names
            QVERIFY2(!f.value("hint").toString().isEmpty(), qPrintable(f.value("name").toString()));
        }
        // (a) off: the switch is back, with the fields, so it can be turned on again.
        int machine = -1, local = -1;
        for (int at = 0; at < model.providers().size(); ++at) {
            const QString name = model.providers().at(at).toMap().value("name").toString();
            machine = name == "This machine" ? at : machine;
            local = name == "Local server" ? at : local;
        }
        QCOMPARE(model.setProviderField(machine, "enabled", false), QString());
        list = byName();
        QVERIFY2(!list.value("This machine").value("found").toBool(), "(a) an entry that is off shows its switch");
        QCOMPARE(model.setProviderField(machine, "enabled", true), QString());
        QVERIFY(byName().value("This machine").value("found").toBool());
        // The idle setting of a helper on another machine stays in the file through a save.
        QCOMPARE(model.setProviderField(local, "timeout_s", "5"), QString());
        const auto savedList = loadProviderInstances(providersFile()); // kept: a range-for over a temporary's value() reads freed memory
        QVERIFY(savedList.ok());
        for (const ProviderInstance &saved : savedList.value())
            if (saved.name == "gx10-helper")
                QCOMPARE(saved.settings.value("idle_timeout_s").toInt(), 600);
    }

    void anUnreadableProvidersFileIsReadOnly() {
        writeFile(providersFile(), "{broken");
        SettingsModel model;
        QVERIFY(!model.providersProblem().isEmpty());
        QVERIFY(!model.setProviderField(0, "name", "X").isEmpty());
        QVERIFY(!model.addPreset("omarchy-host").isEmpty());
        QFile file(providersFile());
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), QByteArray("{broken"));
    }

    // providers.json edited by hand (or by another window) after the panel read it: a change
    // in the panel is refused rather than written over it, and the panel shows the file as it
    // is now.
    void aProvidersFileChangedOutsideThePanelIsNotOverwritten() {
        const auto list = [](const QStringList &names) {
            QJsonArray providers;
            for (const QString &name : names)
                providers.append(QJsonObject{{"name", name}, {"type", "omarchy"}});
            return QJsonDocument(QJsonObject{{"providers", providers}}).toJson();
        };
        writeFile(providersFile(), list({"This machine", "A"}));
        SettingsModel model;
        QCOMPARE(model.providers().size(), 2);
        writeFile(providersFile(), list({"This machine", "A", "B"}));
        QSignalSpy changed(&model, &SettingsModel::providersChanged);
        QVERIFY(!model.setProviderField(0, "enabled", false).isEmpty());
        const auto loaded = loadProviderInstances(providersFile());
        QVERIFY(loaded.ok());
        QCOMPARE(loaded.value().size(), 3);
        QVERIFY(loaded.value().first().enabled);
        QCOMPARE(model.providers().size(), 3);
        QVERIFY(changed.count() >= 1);
        // Now that the panel shows it, the change goes through.
        QCOMPARE(model.setProviderField(0, "enabled", false), QString());
        QCOMPARE(loadProviderInstances(providersFile()).value().size(), 3);
    }

    // Without providers.json the panel shows the defaults, paired hosts included. While
    // Omarchy's network.json does not read (omarchy-agent-local rewriting it), the hosts are
    // unknown, so a change is refused rather than written without them for good.
    void theDefaultsAreNotSavedWithoutThePairedHosts() {
        const QByteArray home = qgetenv("HOME");
        const auto restore = qScopeGuard([home] { qputenv("HOME", home); });
        qputenv("HOME", m_home.filePath("home").toUtf8());
        const QString network = m_home.filePath("home/.local/state/omarchy/agent-local/network.json");
        writeFile(network, "{\"hosts\": {\"studio\": ");
        SettingsModel model;
        const QString refused = model.setProviderField(0, "enabled", false);
        QVERIFY(!refused.isEmpty());
        QVERIFY2(refused.contains("network.json"), qPrintable(refused));
        QVERIFY(!QFile::exists(providersFile()));
        // Once it reads again, the hosts are in what is written.
        writeFile(network, QJsonDocument(QJsonObject{{"hosts", QJsonObject{{"studio", QJsonObject{
                               {"dns", "studio.tail1234.ts.net"}, {"paired", true}}}}}}).toJson());
        model.reload();
        QCOMPARE(model.setProviderField(0, "enabled", false), QString());
        const auto loaded = loadProviderInstances(providersFile());
        QVERIFY(loaded.ok());
        QCOMPARE(loaded.value().size(), 2);
        QCOMPARE(loaded.value().last().name, QStringLiteral("studio"));
    }

    // "Add a computer or service" (spec 8.2): the table is one place, its rows are well formed, and a cloud row can only be https.
    void providerPresetsAreWellFormed() {
        QSet<QString> ids;
        for (const ProviderPreset &p : knownProviderPresets()) {
            QVERIFY2(!ids.contains(p.id), qPrintable(p.id));
            ids.insert(p.id);
            QVERIFY(!p.name.isEmpty() && !p.description.isEmpty());
            QVERIFY(QStringList({"omarchy", "http", "fugue-helper", "ssh", "fal", "gemini", "replicate", "cloudflare", "runpod"}).contains(p.type));
            QVERIFY(QStringList({"computer", "gpu", "cloud", "more"}).contains(p.group));
            if (p.group == QLatin1String("cloud") || p.group == QLatin1String("gpu")) {
                QVERIFY2(p.address.isEmpty() || p.address.startsWith("https://"), qPrintable(p.id));
                QVERIFY(p.needsKey && p.keyUrl.startsWith("https://") && !p.privacy.isEmpty());
            } else {
                QVERIFY(p.privacy.isEmpty() && p.keyUrl.isEmpty());
            }
            QVERIFY(p.needsAddress == p.address.isEmpty() || p.type == "fal" || p.type == "gemini" || p.type == "replicate" || p.type == "cloudflare" || p.type == "runpod");
        }
        QVERIFY(providerPresetById("nope").id.isEmpty());
    }

    // "Add a computer or service" goes by goal: another computer, a rented GPU, a cloud service, then more ways to connect, each group's
    // rows together; found services (omarchy-local-ai's own, this computer's helper) are never offered.
    void presetsAreGroupedByGoal() {
        QStringList groups;
        QMap<QString, QStringList> ids;
        for (const ProviderPreset &p : knownProviderPresets()) {
            if (groups.isEmpty() || groups.last() != p.group) {
                QVERIFY2(!groups.contains(p.group), qPrintable(p.group + " is split"));
                groups << p.group;
            }
            ids[p.group] << p.id;
            QVERIFY(!p.address.isEmpty() || p.needsAddress || p.keyUrl.startsWith("https://")); // nothing that is this computer's own
        }
        QCOMPARE(groups, (QStringList{"computer", "gpu", "cloud", "more"}));
        QCOMPARE(ids.value("computer"), QStringList{"ssh-host"});
        QCOMPARE(ids.value("gpu"), QStringList{"runpod"});
        QCOMPARE(ids.value("cloud"), (QStringList{"fal", "gemini", "replicate", "cloudflare", "openai", "together", "openrouter"}));
        QCOMPARE(ids.value("more"), (QStringList{"fugue-helper-host", "omarchy-host", "local-openai"}));
        QVERIFY(providerPresetById("ssh-host").description.contains("0.6 GB") && providerPresetById("ssh-host").description.contains("1.1 GB"));
        QCOMPARE(providerGroupTitle("gpu"), QStringLiteral("Rent a GPU"));
    }

    // Rent a GPU: each Add is one more RunPod entry, named by its default GPU and region; the key (one for every entry) is asked only while
    // none is saved. A fake RunPod catalog on loopback, a scratch home.
    void eachRentAGpuAddIsOneMoreNamedEntry() {
        QCOMPARE(runPodEntryName({}), QStringLiteral("RunPod"));
        QCOMPARE(runPodEntryName(QJsonObject{{"gpus", QJsonArray{"NVIDIA A40"}}, {"datacenter", "EU-RO-1"}}), QStringLiteral("RunPod A40 EU"));
        QCOMPARE(runPodEntryName(QJsonObject{{"gpus", "NVIDIA H100 80GB HBM3,NVIDIA A40"}}), QStringLiteral("RunPod H100"));
        fugue::test::FakeHttpServer runpod;
        QVERIFY(runpod.listen());
        runpod.on("GET", "/v2/catalog/gpus?include=AVAILABILITY&product=POD&cloud=SECURE", [](const fugue::test::HttpRequest &) {
            const auto gpu = [](const char *id, int gb, double price, const char *stock) {
                return QJsonObject{{"id", id}, {"name", id}, {"memory", gb}, {"secure", true}, {"price", QJsonObject{{"secure", price}}}, {"availability", stock}};
            };
            const QJsonArray gpus{gpu("NVIDIA GeForce RTX 3070", 8, 0.13, "HIGH"), gpu("NVIDIA GeForce RTX 3090", 24, 0.22, "HIGH"), gpu("NVIDIA A40", 48, 0.40, "HIGH")};
            return fugue::test::HttpResponse{200, QJsonDocument(QJsonObject{{"gpus", gpus}}).toJson(QJsonDocument::Compact)};
        });
        qputenv("FUGUE_RUNPOD_API", runpod.origin() + "/v2");
        const auto cleanUp = qScopeGuard([] {
            qunsetenv("FUGUE_RUNPOD_API");
            RunPodSecrets().setApiKey({});
        });
        SettingsModel model;
        QCOMPARE(model.presetFocus("runpod"), QStringLiteral("runpodAccountKey")); // the one key is the RunPod heading's
        QCOMPARE(model.presetName("runpod"), QStringLiteral("RunPod")); // no key, no catalog: the GPU is chosen once the key is there
        QCOMPARE(model.addPreset("runpod"), QString());
        QCOMPARE(model.setProviderField(model.providers().size() - 1, "key", "rpa_KEY"), QString());
        QCOMPARE(model.presetFocus("runpod"), QStringLiteral("header")); // saved: the next entry opens without asking for it again
        QSignalSpy loaded(model.runpod(), &RunPodModel::gpusChanged);
        model.runpod()->ensureGpus("RunPod");
        QTRY_COMPARE(loadProviderInstances(providersFile()).value().last().settings.value("gpus").toString(), QStringLiteral("NVIDIA GeForce RTX 3090")); // the first one's default
        QCOMPARE(loadProviderInstances(providersFile()).value().last().name, QStringLiteral("RunPod")); // never renamed: workflows pin it
        QCOMPARE(model.addPreset("runpod"), QString());
        QCOMPARE(model.addPreset("runpod"), QString());
        const QList<ProviderInstance> saved = loadProviderInstances(providersFile()).value();
        QCOMPARE(saved.at(saved.size() - 2).name, QStringLiteral("RunPod 3090"));
        QCOMPARE(saved.last().name, QStringLiteral("RunPod 3090 2"));
        QCOMPARE(saved.last().settings.value("gpus").toString(), QStringLiteral("NVIDIA GeForce RTX 3090"));
        QCOMPARE(model.presetFocus("ssh-host"), QStringLiteral("providerAddress-#"));
        QCOMPARE(model.presetFocus("fal"), QStringLiteral("providerKey-#"));
    }

    // A helper by address needs its address: a helper with none is this computer's own, and there is one of those at most (Q2).
    void aHelperByAddressNeedsItsAddress() {
        SettingsModel model;
        const int before = model.providers().size();
        QVERIFY(model.addPreset("fugue-helper-host").contains("address"));
        QVERIFY(!model.addPreset("fugue-helper-host", "  ").isEmpty());
        QCOMPARE(model.providers().size(), before);
        QCOMPARE(model.addPreset("fugue-helper-host", " https://studio.example.ts.net "), QString());
        QCOMPARE(model.addPreset("fugue-helper-host", "https://rig.example.ts.net"), QString());
        QCOMPARE(loadProviderInstances(providersFile()).value().last().address, QStringLiteral("https://rig.example.ts.net"));
        const auto rowOf = [&](const QString &name) {
            for (int at = 0; at < model.providers().size(); ++at)
                if (model.providers().at(at).toMap().value("name").toString() == name)
                    return at;
            return -1;
        };
        QCOMPARE(model.setProviderField(rowOf("Fugue helper"), "address", ""), QString()); // the tests have no helper of their own: this is the one
        QVERIFY(model.setProviderField(rowOf("Fugue helper 2"), "address", "").contains("Fugue helper"));
    }

    // The Cloudflare card asks for the account id beside the token; the rare settings are advanced.
    void theCloudflareCardAsksForTheAccountIdBesideTheToken() {
        SettingsModel model;
        QCOMPARE(model.addPreset("cloudflare"), QString());
        const QVariantMap card = model.providers().last().toMap();
        QCOMPARE(card.value("name").toString(), QStringLiteral("Cloudflare Workers AI"));
        QVERIFY(card.value("keyUrl").toString().startsWith("https://dash.cloudflare.com/"));
        QVariantMap seen;
        for (const QVariant &f : card.value("fields").toList())
            seen.insert(f.toMap().value("name").toString(), f);
        QVERIFY(seen.contains("account_id") && !seen.value("account_id").toMap().value("advanced").toBool());
        QVERIFY(seen.value("image_models").toMap().value("advanced").toBool() && seen.value("timeout_s").toMap().value("advanced").toBool());
        QCOMPARE(model.setProviderField(model.providers().size() - 1, "account_id", "abc123"), QString());
        QCOMPARE(loadProviderInstances(providersFile()).value().last().settings.value("account_id"), QJsonValue("abc123"));
    }

    void addingAPresetWritesTheInstanceAndNamesAreUnique() {
        SettingsModel model;
        QCOMPARE(model.addPreset("openai"), QString());
        QCOMPARE(model.addPreset("openai"), QString());
        QCOMPARE(model.addPreset("fal"), QString());
        QVERIFY(!model.addPreset("nope").isEmpty());
        const auto loaded = loadProviderInstances(providersFile());
        QVERIFY(loaded.ok());
        const QList<ProviderInstance> list = loaded.value();
        QVERIFY(providersFile().startsWith(m_home.path()));
        QCOMPARE(list.at(list.size() - 3).name, QStringLiteral("OpenAI"));
        QCOMPARE(list.at(list.size() - 3).type, QStringLiteral("http"));
        QCOMPARE(list.at(list.size() - 3).address, QStringLiteral("https://api.openai.com/v1"));
        QCOMPARE(list.at(list.size() - 3).key, QString());
        QCOMPARE(list.at(list.size() - 2).name, QStringLiteral("OpenAI 2"));
        QCOMPARE(list.last().name, QStringLiteral("fal.ai"));
        QCOMPARE(list.last().type, QStringLiteral("fal"));
        QCOMPARE(list.last().address, QString());
        const QVariantMap card = model.providers().last().toMap();
        // fal's own settings: labelled, the rare ones advanced, store_io a switch stored as a real true.
        QVariantMap seen;
        for (const QVariant &f : card.value("fields").toList())
            seen.insert(f.toMap().value("name").toString(), f);
        QVERIFY(seen.contains("store_io") && seen.value("store_io").toMap().value("isBool").toBool());
        QVERIFY(seen.value("image_models").toMap().value("advanced").toBool());
        QVERIFY(seen.value("poll_ms").toMap().value("advanced").toBool() && seen.value("rest_address").toMap().value("advanced").toBool());
        QVERIFY(card.value("cloud").toBool());
        const int fal = model.providers().size() - 1;
        QCOMPARE(model.setProviderField(fal, "store_io", true), QString());
        QCOMPARE(loadProviderInstances(providersFile()).value().last().settings.value("store_io"), QJsonValue(true));
        QCOMPARE(model.setProviderField(fal, "store_io", false), QString());
        QVERIFY(!loadProviderInstances(providersFile()).value().last().settings.contains("store_io"));
        // The page learns where to get the key and what is sent, without the key.
        QVERIFY(card.value("keyUrl").toString().startsWith("https://fal.ai/"));
        QVERIFY(!card.value("privacy").toString().isEmpty());
    }

    // The Providers page's list line and search: where it runs, what it says, and what a query finds.
    void aProviderSaysWhereItRunsAndWhetherItIsReady() {
        SettingsModel model;
        const QVariantMap first = model.providers().first().toMap(); // the built-in "This machine"
        QCOMPARE(first.value("placement").toString(), QStringLiteral("machine"));
        QCOMPARE(first.value("placementText").toString(), QStringLiteral("This computer")); // the window's word, not the stored name (#1003)
        // A RunPod pod is a rented GPU, not a cloud service (#1003); fal.ai is the cloud.
        for (const QVariant &preset : model.providerPresets()) {
            const QVariantMap row = preset.toMap();
            if (row.value("id") == QLatin1String("runpod")) {
                QCOMPARE(row.value("placementText").toString(), QStringLiteral("Rented GPU"));
                QVERIFY(!row.value("privacy").toString().contains("cloud"));
            } else if (row.value("id") == QLatin1String("fal")) {
                QCOMPARE(row.value("placementText").toString(), QStringLiteral("Cloud"));
            }
        }
        QCOMPARE(first.value("status").toString(), QStringLiteral("notChecked")); // nothing has asked omarchy-local-ai yet: no "Ready"
        QVERIFY(!first.value("statusStrong").toBool());
        QCOMPARE(model.addPreset("fal"), QString());
        QCOMPARE(model.addPreset("cloudflare"), QString());
        QCOMPARE(model.addPreset("fugue-helper-host", "https://studio.example.ts.net"), QString());
        QCOMPARE(model.setProviderField(model.providers().size() - 1, "address", ""), QString());
        const auto instance = [&](const QString &name) {
            for (const QVariant &p : model.providers())
                if (p.toMap().value("name").toString() == name)
                    return p.toMap();
            return QVariantMap();
        };
        // A cloud service without its key needs one, and says so strongly; the key makes it ready; off beats it all.
        QCOMPARE(instance("fal.ai").value("placement").toString(), QStringLiteral("cloud"));
        QCOMPARE(instance("fal.ai").value("status").toString(), QStringLiteral("needsKey"));
        QVERIFY(instance("fal.ai").value("statusStrong").toBool());
        // The list is in machine order, so a row moves when its machine changes: find each by name, every time.
        const auto rowOf = [&](const QString &name) {
            for (int at = 0; at < model.providers().size(); ++at)
                if (model.providers().at(at).toMap().value("name").toString() == name)
                    return at;
            return -1;
        };
        const int fal = rowOf("fal.ai");
        QCOMPARE(model.setProviderField(fal, "key", "k"), QString());
        QCOMPARE(instance("fal.ai").value("status").toString(), QStringLiteral("notChecked")); // a cloud service is not asked: its key is all that is known
        QCOMPARE(model.setProviderField(fal, "enabled", false), QString());
        QCOMPARE(instance("fal.ai").value("status").toString(), QStringLiteral("off"));
        // Cloudflare needs its account id besides the token.
        QCOMPARE(model.setProviderField(rowOf("Cloudflare Workers AI"), "key", "k"), QString());
        QCOMPARE(instance("Cloudflare Workers AI").value("status").toString(), QStringLiteral("needsAccount"));
        QCOMPARE(model.setProviderField(rowOf("Cloudflare Workers AI"), "account_id", "abc"), QString());
        QCOMPARE(instance("Cloudflare Workers AI").value("status").toString(), QStringLiteral("notChecked"));
        // A helper with no address is the built-in one: idle when this computer has one to start, not found when it has none. With an address it needs a key; the address makes it a network service,
        // localhost a local one.
        QCOMPARE(instance("Fugue helper").value("status").toString(), QStringLiteral("notFound")); // the tests have no helper installed (FUGUE_HELPER is empty)
        QCOMPARE(model.setProviderField(rowOf("Fugue helper"), "address", "https://studio.example.ts.net"), QString());
        QCOMPARE(instance("Fugue helper").value("status").toString(), QStringLiteral("needsKey"));
        QCOMPARE(instance("Fugue helper").value("placement").toString(), QStringLiteral("network"));
        QCOMPARE(model.setProviderField(rowOf("Fugue helper"), "address", "http://localhost:9000"), QString());
        QCOMPARE(instance("Fugue helper").value("placement").toString(), QStringLiteral("machine"));
    }

    // The one control of a line (provider_lifecycle.h): each kind of entry has its labels, its state word, what locks it, and a trash question
    // that names what is lost. A switch is nowhere; Stop of a routing-only entry says it deletes nothing by what it asks of the trash only.
    void lifecycleOfEachKind() {
        const auto facts = [](const QString &name, const QString &type, bool enabled = true) {
            LifecycleFacts f;
            f.instance.name = name;
            f.instance.type = type;
            f.instance.enabled = enabled;
            return f;
        };
        // Found by the system: no control at all.
        LifecycleFacts found = facts("This machine", "omarchy");
        found.found = true;
        QCOMPARE(lifecycleOf(found).value("kind").toString(), QStringLiteral("none"));
        QVERIFY(lifecycleOf(found).value("trashChoices").toList().isEmpty());
        // omarchy-local-ai on a paired host (network.json): no control while it is found; once it is no longer found (the host unpaired) it is
        // a routing line again, with Stop and the trash, or nothing could remove it.
        LifecycleFacts pairedHost = facts("gx10-f5f4", "omarchy");
        pairedHost.instance.address = QStringLiteral("https://gx10-f5f4.taild10b64.ts.net");
        pairedHost.origin = Origin::Found;
        pairedHost.found = true;
        QCOMPARE(lifecycleOf(pairedHost).value("kind").toString(), QStringLiteral("none"));
        pairedHost.found = false;
        QCOMPARE(lifecycleOf(pairedHost).value("kind").toString(), QStringLiteral("routing"));
        QVERIFY(!lifecycleOf(pairedHost).value("trashLabel").toString().isEmpty());
        // A helper `fugue pair` made and an ssh host: routing lines like the others (Stop uninstalls nothing). Where Fugue reaches the host, the
        // trash offers Uninstall as a second choice and the question says the helper stays otherwise; it waits while the helper's install runs.
        LifecycleFacts paired = facts("gx10-helper", "fugue-helper");
        paired.origin = Origin::Paired;
        paired.helperHost = QStringLiteral("gx10");
        paired.uninstallable = true;
        const QVariantMap pairedLife = lifecycleOf(paired);
        QCOMPARE(pairedLife.value("kind").toString(), QStringLiteral("routing"));
        QCOMPARE(pairedLife.value("stopLabel").toString(), QStringLiteral("Stop using gx10-helper for AI nodes"));
        QCOMPARE(pairedLife.value("stateWord").toString(), QStringLiteral("Used for AI nodes"));
        const QVariantList pairedChoices = pairedLife.value("trashChoices").toList();
        QCOMPARE(pairedChoices.size(), 2);
        QCOMPARE(pairedChoices.at(1).toMap().value("id").toString(), QStringLiteral("uninstall"));
        QCOMPARE(pairedChoices.at(1).toMap().value("label").toString(), QStringLiteral("Uninstall from gx10 too"));
        QVERIFY(pairedLife.value("question").toString().contains("stays installed on gx10"));
        QVERIFY(pairedLife.value("trashLocked").toString().isEmpty());
        paired.hostBusy = true;
        QVERIFY(!lifecycleOf(paired).value("trashLocked").toString().isEmpty());
        // An ssh host added by hand: Fugue never touches its host, so no Uninstall; the question still says the helper stays there.
        LifecycleFacts sshHost = facts("testhost", "ssh", false);
        sshHost.helperHost = QStringLiteral("testhost");
        QCOMPARE(lifecycleOf(sshHost).value("kind").toString(), QStringLiteral("routing"));
        QCOMPARE(lifecycleOf(sshHost).value("stateWord").toString(), QStringLiteral("Not used for AI nodes"));
        QCOMPARE(lifecycleOf(sshHost).value("trashChoices").toList().size(), 1);
        QVERIFY(lifecycleOf(sshHost).value("question").toString().endsWith("Fugue's helper stays installed on testhost."));
        sshHost.uninstallable = true; // Fugue installed it (a managed mark)
        QCOMPARE(lifecycleOf(sshHost).value("trashChoices").toList().size(), 2);
        // Routing only: a cloud service. Stop = stop using it; the words say so; the trash names key, settings, consent and workflows.
        LifecycleFacts fal = facts("fal.ai", "fal");
        fal.keySet = true;
        fal.offMachine = true;
        QVariantMap used = lifecycleOf(fal);
        QCOMPARE(used.value("kind").toString(), QStringLiteral("routing"));
        QCOMPARE(used.value("state").toString(), QStringLiteral("running"));
        QCOMPARE(used.value("stateWord").toString(), QStringLiteral("Used for AI nodes"));
        QCOMPARE(used.value("startLabel").toString(), QStringLiteral("Start using fal.ai for AI nodes"));
        QCOMPARE(used.value("stopLabel").toString(), QStringLiteral("Stop using fal.ai for AI nodes"));
        QCOMPARE(used.value("trashLabel").toString(), QStringLiteral("Remove fal.ai from the list"));
        QVERIFY(used.value("trashLocked").toString().isEmpty());
        const QString question = used.value("question").toString();
        for (const char *named : {"fal.ai", "saved key", "settings", "allowed sending pictures and prompts", "Workflows set to fal.ai"})
            QVERIFY2(question.contains(named), named);
        QCOMPARE(used.value("trashChoices").toList().size(), 1);
        LifecycleFacts stopped = fal;
        stopped.instance.enabled = false;
        QCOMPARE(lifecycleOf(stopped).value("state").toString(), QStringLiteral("stopped"));
        QCOMPARE(lifecycleOf(stopped).value("stateWord").toString(), QStringLiteral("Not used for AI nodes"));
        QVERIFY(lifecycleOf(stopped).value("startLocked").toString().isEmpty());
        stopped.keyMissing = true; // a key is needed and there is none: Start waits for it, and says so
        QVERIFY(lifecycleOf(stopped).value("startLocked").toString().contains("key"));
        // A server on this computer sends nothing out: no consent in the question; no key stored, no key named.
        LifecycleFacts local = facts("Local server", "http");
        const QString localQuestion = lifecycleOf(local).value("question").toString();
        QVERIFY(!localQuestion.contains("pictures"));
        QVERIFY(!localQuestion.contains("key"));
        // RunPod: a pod, not routing. Start waits for a key and a GPU; the trash waits while a pod is held; the RunPod key is never lost.
        LifecycleFacts pod = facts("RunPod A40 EU", "runpod");
        pod.offMachine = true;
        QCOMPARE(lifecycleOf(pod).value("kind").toString(), QStringLiteral("pod"));
        QCOMPARE(lifecycleOf(pod).value("startLabel").toString(), QStringLiteral("Start RunPod A40 EU"));
        QCOMPARE(lifecycleOf(pod).value("stopLabel").toString(), QStringLiteral("Stop RunPod A40 EU"));
        QCOMPARE(lifecycleOf(pod).value("startLocked").toString(), QStringLiteral("Paste your RunPod key first"));
        pod.keySet = true;
        QVERIFY(lifecycleOf(pod).value("startLocked").toString().contains("GPU"));
        pod.gpusChosen = true;
        QVERIFY(lifecycleOf(pod).value("startLocked").toString().isEmpty());
        QCOMPARE(lifecycleOf(pod).value("state").toString(), QStringLiteral("stopped"));
        QVERIFY(lifecycleOf(pod).value("question").toString().contains("Your RunPod key stays"));
        QVERIFY(!lifecycleOf(pod).value("question").toString().contains("volume"));
        pod.instance.settings.insert("volume_id", "vol1");
        QVERIFY(lifecycleOf(pod).value("question").toString().contains("network volume"));
        pod.podRecorded = true;
        pod.podUp = true;
        QCOMPARE(lifecycleOf(pod).value("state").toString(), QStringLiteral("running"));
        QCOMPARE(lifecycleOf(pod).value("trashLocked").toString(), QStringLiteral("Stop the pod first"));
    }

    // Several RunPod entries are one account (spec 8.12, #1005): the heading sums the pods that run, lists the volumes the entries name and says a
    // pod holds the key; each line's dim line tells its pod apart (stopped: GPU, data center, cloud, price, volume, budget; running: GPU, data
    // center, price, uptime, budget left, idle stop); Start of one while another runs says both bill and which one Automatic tries first; the
    // trash of one says the key stays for the other.
    void severalRunPodEntriesReadAsOneAccount() {
        fugue::test::FakeHttpServer runpod;
        QVERIFY(runpod.listen());
        runpod.on("GET", "/v2/catalog/gpus?include=AVAILABILITY&product=POD&cloud=SECURE", [](const fugue::test::HttpRequest &) {
            const auto gpu = [](const char *id, const char *name, int gb, double price) {
                return QJsonObject{{"id", id}, {"name", name}, {"memory", gb}, {"secure", true}, {"price", QJsonObject{{"secure", price}}}, {"availability", "HIGH"}};
            };
            const QJsonArray gpus{gpu("NVIDIA GeForce RTX 3090", "RTX 3090", 24, 0.22), gpu("NVIDIA A40", "A40", 48, 0.40), gpu("NVIDIA L4", "L4", 0, 0.30)};
            return fugue::test::HttpResponse{200, QJsonDocument(QJsonObject{{"gpus", gpus}}).toJson(QJsonDocument::Compact)};
        });
        qputenv("FUGUE_RUNPOD_API", runpod.origin() + "/v2");
        const auto cleanUp = qScopeGuard([] {
            qunsetenv("FUGUE_RUNPOD_API");
            QFile::remove(runPodStatePath());
            RunPodSecrets().setApiKey({});
        });
        QJsonArray providers;
        providers.append(QJsonObject{{"name", "RunPod A40 EU"}, {"type", "runpod"}, {"gpus", "NVIDIA A40"}, {"datacenter", "EU-RO-1"}, {"volume_id", "vol1"}, {"idle_minutes", 30}});
        providers.append(QJsonObject{{"name", "RunPod 3090"}, {"type", "runpod"}, {"gpus", "NVIDIA GeForce RTX 3090"}});
        writeFile(providersFile(), QJsonDocument(QJsonObject{{"providers", providers}}).toJson());
        QVERIFY(RunPodSecrets().setApiKey("rpa_KEY").isEmpty());
        const QDateTime now = QDateTime::currentDateTimeUtc();
        const auto pod = [&](const QString &id, const QString &gpuId, const QString &gpu, double price) {
            RunPodState up;
            up.state = "ready";
            up.podId = id;
            up.gpuId = gpuId;
            up.gpuName = gpu;
            up.pricePerHour = price;
            up.startedAt = now.addSecs(-63 * 60);
            up.lastActivity = now.addSecs(-4 * 60);
            up.budgetUsd = 2;
            up.idleMinutes = 30;
            return up.toJson();
        };
        QDir().mkpath(QFileInfo(runPodStatePath()).path());
        QVERIFY(writeJsonFile(runPodStatePath(), QJsonObject{{"RunPod A40 EU", pod("poda40", "NVIDIA A40", "A40", 0.40)}}).isEmpty());
        SettingsModel model;
        RunPodModel *runpods = model.runpod();
        runpods->setTickMs(20);
        const auto nextTick = [&] { // runpod.json is read once a tick: what the test writes shows at the next
            const int was = runpods->tick();
            QTRY_VERIFY(runpods->tick() > was);
        };
        runpods->ensureGpus("RunPod 3090");
        QTRY_VERIFY(runpods->gpusState().isEmpty() && !runpods->gpus().isEmpty());

        QVariantMap group = runpods->group();
        QCOMPARE(group.value("running").toInt(), 1);
        QCOMPARE(group.value("badge").toString(), QStringLiteral("1 pod running · $0.42 so far"));
        QVERIFY(group.value("held").toBool());
        const QVariantList volumes = runpods->volumes();
        QCOMPARE(volumes.size(), 1);
        QCOMPARE(volumes.first().toMap().value("id").toString(), QStringLiteral("vol1"));
        QCOMPARE(volumes.first().toMap().value("dataCenter").toString(), QStringLiteral("EU-RO-1"));
        QCOMPARE(volumes.first().toMap().value("usedBy").toStringList(), QStringList{"RunPod A40 EU"});

        const QString running = runpods->podLine("RunPod A40 EU");
        QVERIFY2(running.startsWith("A40 48 GB · EU-RO-1 · $0.40/h · up 1 h 03 min · $1.58 of $2.00 left (about 3 h 5"), qPrintable(running));
        QVERIFY2(running.contains(" · idle stop in 2"), qPrintable(running));
        QCOMPARE(runpods->status("RunPod A40 EU").value("statusText").toString(), QStringLiteral("Running · $0.42"));
        QCOMPARE(runpods->podLine("RunPod 3090"), QStringLiteral("RTX 3090 24 GB · any data center · Secure · about $0.22/h · no volume · $2.00 a session at most"));
        ProviderInstance noMemory; // a GPU the catalog gives no memory figure: its name alone, no "0 GB"
        noMemory.name = "RunPod L4";
        noMemory.type = "runpod";
        noMemory.settings = QJsonObject{{"gpus", "NVIDIA L4"}};
        QVERIFY2(runpods->podLine(noMemory).startsWith("L4 · any data center · "), qPrintable(runpods->podLine(noMemory)));

        // Start of the other one: the question says the first runs too, that both bill, and that Automatic tries the higher one first.
        runpods->prepareStart("RunPod 3090");
        QTRY_COMPARE(runpods->startState(), QStringLiteral("ready"));
        QVERIFY2(runpods->startQuestion().endsWith("RunPod A40 EU is running too ($0.40/h): both bill. Automatic sends image work to RunPod A40 EU first (it is higher "
                                                   "in the list); this pod gets the workflows set to RunPod 3090."), qPrintable(runpods->startQuestion()));
        runpods->cancelStart();
        // The trash of one: the key stays for the other.
        const auto question = [&](const QString &name) {
            for (const QVariant &p : model.providers())
                if (p.toMap().value("name").toString() == name)
                    return p.toMap().value("lifecycle").toMap().value("question").toString();
            return QString();
        };
        QVERIFY2(question("RunPod 3090").contains("The RunPod key stays: RunPod A40 EU uses it."), qPrintable(question("RunPod 3090")));

        // Both run: the heading sums the rate too.
        QVERIFY(writeJsonFile(runPodStatePath(), QJsonObject{{"RunPod A40 EU", pod("poda40", "NVIDIA A40", "A40", 0.40)},
                                                             {"RunPod 3090", pod("pod3090", "NVIDIA GeForce RTX 3090", "RTX 3090", 0.22)}}).isEmpty());
        nextTick();
        group = runpods->group();
        QCOMPARE(group.value("running").toInt(), 2);
        QVERIFY2(group.value("badge").toString().startsWith("2 pods running · $0.62/h · $0.6"), qPrintable(group.value("badge").toString()));
        // A ready pod with no activity recorded has no idle countdown; one still starting that knows no GPU or price yet says neither.
        QJsonObject quiet = pod("pod3090", "NVIDIA GeForce RTX 3090", "RTX 3090", 0.22);
        quiet.remove("last_activity");
        QJsonObject booting = pod("poda40", "", "", 0);
        booting["state"] = "starting";
        QVERIFY(writeJsonFile(runPodStatePath(), QJsonObject{{"RunPod A40 EU", booting}, {"RunPod 3090", quiet}}).isEmpty());
        nextTick();
        QVERIFY2(!runpods->podLine("RunPod 3090").contains("idle stop"), qPrintable(runpods->podLine("RunPod 3090")));
        const QString starting = runpods->podLine("RunPod A40 EU");
        QVERIFY2(starting.startsWith("EU-RO-1 · up ") && !starting.contains("/h"), qPrintable(starting));
        // None runs: nothing to say.
        QFile::remove(runPodStatePath());
        nextTick();
        QCOMPARE(runpods->group().value("badge").toString(), QString());
        QVERIFY(!runpods->group().value("held").toBool());
    }

    // The model hands each line its lifecycle, and a routing-only entry says Used / Not used for AI nodes, its health moving to the dim line.
    void aLineCarriesItsLifecycle() {
        QJsonArray providers;
        providers.append(QJsonObject{{"name", "fal.ai"}, {"type", "fal"}, {"address", "https://fal.run"}, {"key", "k"}});
        providers.append(QJsonObject{{"name", "studio"}, {"type", "omarchy"}, {"address", "https://studio.taild10b64.ts.net"}});
        providers.append(QJsonObject{{"name", "gx10-helper"}, {"type", "fugue-helper"}, {"address", "http://100.84.169.13:8787"}, {"key", "k"}, {"managed", QJsonObject{{"by", "fugue pair"}, {"host", "gx10-f5f4"}}}});
        providers.append(QJsonObject{{"name", "RunPod A40 EU"}, {"type", "runpod"}, {"gpus", "NVIDIA A40"}});
        writeFile(providersFile(), QJsonDocument(QJsonObject{{"providers", providers}}).toJson());
        SettingsModel model;
        const auto row = [&](const QString &name) {
            for (const QVariant &p : model.providers())
                if (p.toMap().value("name").toString() == name)
                    return p.toMap();
            return QVariantMap();
        };
        const auto lifecycle = [&](const QString &name) { return row(name).value("lifecycle").toMap(); };
        QCOMPARE(lifecycle("fal.ai").value("kind").toString(), QStringLiteral("routing"));
        QCOMPARE(row("fal.ai").value("statusText").toString(), QStringLiteral("Used for AI nodes"));
        QCOMPARE(lifecycle("studio").value("kind").toString(), QStringLiteral("routing"));
        QVERIFY(!lifecycle("studio").value("question").toString().contains("pictures")); // a host on your own network has no consent record to forget
        QCOMPARE(lifecycle("gx10-helper").value("kind").toString(), QStringLiteral("routing"));
        QCOMPARE(lifecycle("RunPod A40 EU").value("kind").toString(), QStringLiteral("pod"));
        QCOMPARE(row("fal.ai").value("lifecycle").toMap().value("question").toString().contains("fal.ai"), true);
        // Stop = `enabled: false`, and only that: the key and settings stay in the file, which keeps its shape for an older Fugue.
        QCOMPARE(model.setProviderField(0, "enabled", false), QString());
        QCOMPARE(row("fal.ai").value("statusText").toString(), QStringLiteral("Not used for AI nodes"));
        QCOMPARE(lifecycle("fal.ai").value("state").toString(), QStringLiteral("stopped"));
        const ProviderInstance saved = loadProviderInstances(providersFile()).value().at(0);
        QCOMPARE(saved.key, QStringLiteral("k"));
        QCOMPARE(saved.address, QStringLiteral("https://fal.run"));
        QVERIFY(!saved.enabled);
        // A managed helper says the same words (#1034).
        QCOMPARE(model.setProviderField(2, "enabled", false), QString());
        QCOMPARE(row("gx10-helper").value("statusText").toString(), QStringLiteral("Not used for AI nodes"));
        QCOMPARE(model.setProviderField(2, "enabled", true), QString());
        // Its Uninstall keeps runs off it while it goes (not used for AI nodes), and a failure (here: ssh fails at once) puts it back on.
        QVERIFY(!model.uninstallHelper(0).isEmpty()); // fal.ai: Fugue installed nothing there
        qputenv("FUGUE_SSH", "/bin/false");
        const auto restore = qScopeGuard([] { qunsetenv("FUGUE_SSH"); });
        QSignalSpy uninstalled(model.hostUpdates(), &HostUpdates::uninstalled);
        QCOMPARE(model.uninstallHelper(2), QString());
        QVERIFY(!loadProviderInstances(providersFile()).value().at(2).enabled);
        QVERIFY(uninstalled.wait(20000));
        QCOMPARE(uninstalled.last().value(1).toBool(), false);
        QVERIFY(loadProviderInstances(providersFile()).value().at(2).enabled);
    }

    // A line says what is known: nothing is "Ready" until the service answered; the page's check says Online, or why not.
    void aServiceSaysWhatAnsweredAndWhyNot() {
        QJsonArray providers;
        providers.append(QJsonObject{{"name", "This machine"}, {"type", "omarchy"}});
        providers.append(QJsonObject{{"name", "gx10-f5f4"}, {"type", "omarchy"}, {"address", "https://gx10-f5f4.taild10b64.ts.net"}});
        providers.append(QJsonObject{{"name", "gx10-helper"}, {"type", "fugue-helper"}, {"address", "http://100.84.169.13:8787"}, {"key", "k"}});
        providers.append(QJsonObject{{"name", "studio"}, {"type", "omarchy"}, {"address", "https://studio.taild10b64.ts.net"}});
        providers.append(QJsonObject{{"name", "OpenAI"}, {"type", "http"}, {"address", "https://api.openai.com/v1"}, {"key", "k"}});
        writeFile(providersFile(), QJsonDocument(QJsonObject{{"providers", providers}}).toJson());
        SettingsModel model;
        const auto row = [&](const QString &name) {
            for (const QVariant &p : model.providers())
                if (p.toMap().value("name").toString() == name)
                    return p.toMap();
            return QVariantMap();
        };
        QStringList asked;
        model.providerChecker()->setDescribe([&](const ProviderInstance &instance, Reply<Description> reply) {
            asked << instance.name;
            if (instance.name == "gx10-f5f4")
                return reply(Result<Description>(Description{}));
            if (instance.name == "gx10-helper")
                return reply(Result<Description>(makeError("provider_unreachable", "gx10-helper (http://100.84.169.13:8787): cannot reach it: Network unreachable.")));
            if (instance.name == "studio")
                return reply(Result<Description>(makeError("provider_unreachable", "studio refused the key (HTTP 401).")));
            reply(Result<Description>(makeError("provider_unreachable", "Omarchy's local models are not set up on this machine (no status.json).")));
        });
        for (const char *name : {"This machine", "gx10-f5f4", "gx10-helper", "studio", "OpenAI"})
            QCOMPARE(row(name).value("status").toString(), QStringLiteral("notChecked")); // before anything asked
        QVERIFY(row("gx10-helper").value("checkLine").toString().isEmpty()); // the Test row says what its button does until an answer
        model.checkProviders();
        QCOMPARE(asked.size(), 4); // the cloud service is not asked
        QVERIFY(!asked.contains("OpenAI"));
        QCOMPARE(row("gx10-f5f4").value("status").toString(), QStringLiteral("online"));
        QCOMPARE(row("gx10-f5f4").value("statusText").toString(), QStringLiteral("Used for AI nodes")); // by address: routing only, its health is in the dim line
        QVERIFY(row("gx10-f5f4").value("serviceLine").toString().contains("Online"));
        QVERIFY(!row("gx10-f5f4").value("statusStrong").toBool());
        QCOMPARE(row("gx10-helper").value("status").toString(), QStringLiteral("notAnswering"));
        QVERIFY(row("gx10-helper").value("statusStrong").toBool());
        QVERIFY(!row("gx10-helper").value("statusReason").toString().isEmpty());
        // The Test row: a pass says so with its time, a routing line's too; a failure gives its reason.
        QVERIFY(row("gx10-f5f4").value("checkLine").toString().startsWith("Online at "));
        QVERIFY(row("gx10-helper").value("checkLine").toString().startsWith("Not answering: "));
        QCOMPARE(row("studio").value("statusText").toString(), QStringLiteral("Key refused"));
        QCOMPARE(row("This machine").value("statusText").toString(), QStringLiteral("Not found"));
        QCOMPARE(row("OpenAI").value("status").toString(), QStringLiteral("notChecked"));
        QVERIFY(row("gx10-f5f4").value("checkable").toBool());
        QVERIFY(!row("OpenAI").value("checkable").toBool());

        // An answer is kept for a minute: opening the page again asks nothing; the Test button asks again.
        asked.clear();
        model.checkProviders();
        QVERIFY(asked.isEmpty());
        model.testProvider("gx10-f5f4");
        QCOMPARE(asked, QStringList{"gx10-f5f4"});
        // The list read again (the file edited outside) asks nothing more: what is fresh is kept.
        model.checkProviders();
        QVERIFY(asked.size() == 1);
        // A key changed is another service: it is asked again, and until then it is not claimed to answer.
        QCOMPARE(model.setProviderField(2, "key", "other"), QString());
        QCOMPARE(row("gx10-helper").value("status").toString(), QStringLiteral("notChecked"));
        // A host turned off is not asked and says Off.
        QCOMPARE(model.setProviderField(3, "enabled", false), QString());
        QCOMPARE(row("studio").value("status").toString(), QStringLiteral("off"));
    }

    // A paired host whose network.json is old must not turn red: the check reads the file as it is and never runs omarchy-local-ai's survey
    // (which can outlast the check's deadline, once per host at the same moment).
    void theCheckNeverRunsTheTailnetSurvey() {
        QTemporaryDir home, bin;
        const QByteArray oldHome = qgetenv("HOME"), oldPath = qgetenv("PATH");
        const auto restore = qScopeGuard([&] {
            qputenv("HOME", oldHome);
            qputenv("PATH", oldPath);
        });
        qputenv("HOME", home.path().toUtf8());
        const QString marker = bin.filePath("survey-ran");
        writeFile(bin.filePath("omarchy-local-ai"), "#!/bin/sh\ntouch '" + marker.toUtf8() + "'\nexit 0\n");
        QVERIFY(QFile::setPermissions(bin.filePath("omarchy-local-ai"), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("PATH", bin.path().toUtf8() + ":" + oldPath);
        writeFile(home.filePath(".local/state/omarchy/agent-local/network.json"),
                  R"({"schema": 1, "updated_ms": 0, "models": {}, "hosts": {"studio": {"paired": true, "state": "offline"}}})");
        QJsonArray providers;
        providers.append(QJsonObject{{"name", "studio"}, {"type", "omarchy"}, {"address", "https://studio.tail1234.ts.net"}});
        writeFile(providersFile(), QJsonDocument(QJsonObject{{"providers", providers}}).toJson());
        SettingsModel model;
        model.checkProviders(); // the real describe
        QTRY_COMPARE_WITH_TIMEOUT(model.providers().first().toMap().value("status").toString(), QStringLiteral("notAnswering"), 3000);
        QTest::qWait(300);
        QVERIFY2(!QFileInfo::exists(marker), "the page's check ran the survey");
    }

    // A service that says nothing does not hold the line: it says Checking, then Not answering at the deadline; a late answer is dropped.
    void aSilentServiceIsGivenUpOnAtTheDeadline() {
        QJsonArray providers;
        providers.append(QJsonObject{{"name", "gx10-f5f4"}, {"type", "omarchy"}, {"address", "https://gx10-f5f4.taild10b64.ts.net"}});
        writeFile(providersFile(), QJsonDocument(QJsonObject{{"providers", providers}}).toJson());
        SettingsModel model;
        Reply<Description> late;
        model.providerChecker()->setDeadline(150);
        model.providerChecker()->setDescribe([&](const ProviderInstance &, Reply<Description> reply) { late = reply; });
        model.checkProviders();
        QCOMPARE(model.providers().first().toMap().value("status").toString(), QStringLiteral("checking"));
        QTRY_COMPARE_WITH_TIMEOUT(model.providers().first().toMap().value("status").toString(), QStringLiteral("notAnswering"), 2000);
        QVERIFY(model.providers().first().toMap().value("statusReason").toString().contains("answer"));
        late(Result<Description>(Description{})); // too late: the line keeps what it said
        QCOMPARE(model.providers().first().toMap().value("status").toString(), QStringLiteral("notAnswering"));
    }

    // The engine's placement and key rule: a helper without an address is the built-in one (no key); a plain http endpoint off the
    // person's networks is a cloud service and needs a key.
    void placementAndKeyFollowTheEngine() {
        SettingsModel model;
        QCOMPARE(model.addPreset("fugue-helper-host", "https://studio.example.ts.net"), QString());
        QCOMPARE(model.addPreset("local-openai"), QString());
        // The list is in machine order, so a row moves when its address does: find each by name, every time.
        const auto rowOf = [&](const QString &name) {
            for (int at = 0; at < model.providers().size(); ++at)
                if (model.providers().at(at).toMap().value("name").toString() == name)
                    return at;
            return -1;
        };
        QCOMPARE(model.setProviderField(rowOf("Fugue helper"), "address", ""), QString());
        QVariantMap built = model.providers().at(rowOf("Fugue helper")).toMap();
        QCOMPARE(built.value("placement").toString(), QStringLiteral("machine"));
        QCOMPARE(built.value("status").toString(), QStringLiteral("notFound"));
        QVERIFY(!built.value("keyRequired").toBool());
        QCOMPARE(model.setProviderField(rowOf("Local server"), "address", "https://api.example.com"), QString());
        const QVariantMap http = model.providers().at(rowOf("Local server")).toMap();
        QCOMPARE(http.value("placement").toString(), QStringLiteral("cloud"));
        QCOMPARE(http.value("status").toString(), QStringLiteral("needsKey"));
        QCOMPARE(model.setProviderField(rowOf("Fugue helper"), "address", "https://studio.example.ts.net"), QString());
        const int helper = rowOf("Fugue helper");
        QVERIFY(model.providers().at(helper).toMap().value("keyRequired").toBool());
        QCOMPARE(model.providers().at(helper).toMap().value("placement").toString(), QStringLiteral("network"));
    }

    void theSearchFindsServicesByWordStart() {
        SettingsModel model;
        QCOMPARE(model.addPreset("fal"), QString());
        const auto preset = [&](const QString &id) {
            for (const QVariant &p : model.providerPresets())
                if (p.toMap().value("id").toString() == id)
                    return p.toMap();
            return QVariantMap();
        };
        const QVariantMap fal = model.providers().last().toMap();
        QVERIFY(model.providerMatches("", fal));
        QVERIFY(model.providerMatches("fal", fal));
        QVERIFY(model.providerMatches("flux", fal)); // a model family, not in its name
        QVERIFY(model.providerMatches("FLUX kontext", fal)); // every word, any case
        QVERIFY(!model.providerMatches("flux gemini", fal));
        QVERIFY(!model.providerMatches("xyz", fal));
        QVERIFY(!model.providerMatches("lux", fal)); // starts a word, never the middle
        QVERIFY(model.providerMatches("cloud", fal)); // where it runs
        QVERIFY(model.providerMatches("free", preset("cloudflare")));
        QVERIFY(!model.providerMatches("free", preset("openai")));
        QVERIFY(model.providerMatches("nano banana", preset("gemini")));
        QVERIFY(model.providerMatches("lm studio", preset("local-openai")));
        QVERIFY(model.providerMatches("local", preset("local-openai")));
        QVERIFY(model.providerMatches("vllm", preset("local-openai")));
        QVERIFY(model.providerMatches("gpt-image", preset("openai")));
        QVERIFY(!model.providerMatches("xyz", preset("openai")));
        QVERIFY(model.providerMatches("flux", model.providers().first().toMap()) == false);
    }
};

QTEST_MAIN(TestSettingsModel)
#include "test_settings_model.moc"
