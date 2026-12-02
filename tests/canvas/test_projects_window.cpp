// Projects in the real window (spec 1.4.2, epic #204 step 2 slice 6), offscreen: the title and the project
// chip, the Projects dialog (list, New, Project settings, Remove from list, the unsaved-work question), and
// the 'Inherited from Default' tags of the settings panel, the model and pack folders and the Packs page.
// Switching goes through a fake launcher that records what it would start: no window is ever launched, and
// no real pointer is moved. The folders (the Default's, the projects', the settings) are temporary; with
// FUGUE_SHOT_DIR set the last test saves the window as pictures.

#include <QDir>
#include <QFile>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>
#include <QTemporaryDir>
#include <QQuickStyle>
#include <QtTest>

#include "../disk_pack.h"
#include "canvas_app.h"
#include "engine/fugue_home.h"
#include "engine/json.h"
#include "engine/settings.h"
#include "engine/project.h"
#include "settings/project_model.h"
#include "../test_shard.h"

using namespace canvas_test;
using namespace fugue;

namespace {

const QByteArray emptyDoc = R"({"fugue": 1, "graph": {"nodes": {}}})";

const char *const kVariables[] = {"FUGUE_HOME", "FUGUE_PROJECT", "FUGUE_BASE_XDG_CONFIG_HOME", "FUGUE_BASE_XDG_DATA_HOME",
                                  "FUGUE_BASE_XDG_STATE_HOME", "FUGUE_BASE_XDG_CACHE_HOME", "FUGUE_BASE_XDG_RUNTIME_DIR",
                                  "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME", "XDG_RUNTIME_DIR",
                                  "TMPDIR", "CUDA_CACHE_PATH", "__GL_SHADER_DISK_CACHE_PATH"};

QQuickItem *visibleItem(QQuickItem *from, const QString &name) {
    for (QQuickItem *child : from->childItems()) {
        if (!child->isVisible())
            continue;
        if (child->objectName() == name)
            return child;
        if (QQuickItem *found = visibleItem(child, name))
            return found;
    }
    return nullptr;
}

QQuickItem *find(QQuickWindow *window, const QString &name) {
    QQuickItem *root = window->contentItem();
    while (root->parentItem())
        root = root->parentItem();
    return visibleItem(root, name);
}

QPoint centerOf(QQuickItem *item) { return item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint(); }

bool open(QQuickWindow *window, const QString &name) {
    QObject *popup = window->findChild<QObject *>(name);
    return popup && popup->property("opened").toBool();
}

// Settings is a window of its own (#748): an item may be in it or in the main window.
bool settingsOpen(App &app) {
    QQuickWindow *window = app.settingsWindow();
    return window && window->isVisible() && window->isExposed();
}
QQuickItem *findAny(App &app, const QString &name) {
    for (QQuickWindow *window : {app.window, app.settingsWindow()})
        if (window)
            if (QQuickItem *found = find(window, name))
                return found;
    return nullptr;
}

#define NEED(name)                                                                                                     \
    [&] {                                                                                                              \
        QQuickItem *found = nullptr;                                                                                   \
        [&] { QTRY_VERIFY2((found = findAny(app, name)), qPrintable(QStringLiteral("no %1").arg(name))); }();      \
        return found;                                                                                                  \
    }()

// Scrolls the flickable that holds `item` until all of it shows.
bool scrollIntoView(QQuickItem *item) {
    QQuickItem *view = item->parentItem();
    while (view && !view->inherits("QQuickFlickable"))
        view = view->parentItem();
    if (!view)
        return false;
    const QRectF in = item->mapRectToItem(view, QRectF(0, 0, item->width(), item->height()));
    qreal y = view->property("contentY").toReal();
    if (in.bottom() > view->height())
        y += in.bottom() - view->height();
    else if (in.top() < 0)
        y += in.top();
    else
        return false;
    view->setProperty("contentY", qBound(0.0, y, qMax(0.0, view->property("contentHeight").toReal() - view->height())));
    return true;
}

// Clicks an item once the layouts have placed it (looked up again by name after every wait: a list that
// changes rebuilds its rows).
void click(App &app, QQuickItem *item) {
    const QString name = item->objectName();
    QPoint at = centerOf(item);
    int still = 0;
    for (int i = 0; still < 5 && i < 500; ++i) {
        QTest::qWait(10);
        QQuickItem *now = findAny(app, name);
        if (!now) {
            still = 0;
            continue;
        }
        if (scrollIntoView(now))
            still = 0;
        const QPoint here = centerOf(now);
        still = here == at ? still + 1 : 0;
        at = here;
    }
    QVERIFY2(still >= 3, qPrintable(QStringLiteral("%1 never settled").arg(name)));
    QTest::mouseClick(item->window(), Qt::LeftButton, {}, at);
}

void type(App &app, QQuickItem *field, const QString &text) {
    click(app, field);
    QWindow *window = field->window();
    QTest::keySequence(window, QKeySequence::SelectAll);
    QTest::keyClick(window, Qt::Key_Backspace);
    for (const QChar c : text)
        QTest::keyClick(window, c.toLatin1());
}

QString textOf(QQuickItem *item) { return item->property("text").toString(); }

// Clicks the header of the disclosure row `row` once it has stayed put for a few frames; looked up again by name each frame (the
// header has no name of its own, and a change of the list makes the rows again).
void clickHeader(App &app, const QString &row) {
    QPoint at;
    int still = 0;
    for (int i = 0; still < 5 && i < 500; ++i) {
        QTest::qWait(10);
        QQuickItem *item = findAny(app, row);
        if (!item) {
            still = 0;
            continue;
        }
        const QPoint here = centerOf(item->property("header").value<QQuickItem *>());
        still = here == at ? still + 1 : 0;
        at = here;
    }
    QVERIFY2(still >= 3, qPrintable(QStringLiteral("%1 never settled").arg(row)));
    QTest::mouseClick(findAny(app, row)->window(), Qt::LeftButton, {}, at);
}

// True once the disclosure row `name` is open and its body has finished growing (a click on its controls before that lands on the clip).
bool openAndGrown(QQuickWindow *window, const QString &name) {
    QQuickItem *row = find(window, name);
    return row && row->property("expanded").toBool() && !row->property("animating").toBool()
           && qAbs(row->property("shown").toReal() - row->property("bodyHeight").toReal()) < 0.5;
}

// Opens a row of the Folders page (a KitDisclosureRow) by a click on its header; one open at a time, so the one before shuts.
void openFolderRow(App &app, const QString &key) {
    clickHeader(app, QStringLiteral("folderRow-") + key);
    QTRY_VERIFY(openAndGrown(app.settingsWindow(), QStringLiteral("folderRow-") + key));
}

} // namespace

class TestProjectsWindow : public QObject {
    Q_OBJECT

    QHash<QByteArray, QByteArray> m_saved;
    QSet<QByteArray> m_unset;
    QTemporaryDir m_dir;
    QList<LaunchSpec> m_launched;
    int m_closed = 0;

    QString path(const QString &name) const { return m_dir.filePath(name); }
    QString baseConfig() const { return path("base/config/fugue"); }
    QString baseData() const { return path("base/data/fugue"); }

    // The model with a fake launcher and window hooks: nothing is started or closed.
    std::unique_ptr<ProjectModel> makeModel(App &app) {
        auto model = std::make_unique<ProjectModel>([this](const LaunchSpec &spec) {
            m_launched << spec;
            return true;
        });
        model->setWindow([&app] { return app.workflows.unsaved(); }, [this] { ++m_closed; });
        model->registerCommands(app.commands);
        model->bindTitle(app.workflows);
        app.projects = model.get();
        return model;
    }

    void enterProject(const QString &name, const QStringList &inherits) {
        const Result<ProjectEntry> made = createProject(name, path("p/" + name.toLower()), inherits);
        QVERIFY2(made.ok(), "project not made");
        QVERIFY(setFugueHome(made->root, nullptr));
    }

    void writeDefaultSettings() {
        QDir().mkpath(baseConfig());
        QFile file(baseConfig() + "/settings.json");
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(writeJson(QJsonObject{{"navigation", "standard"},
                                         {"look_corners", 0.8},
                                         {"model_paths", QJsonArray{path("shared-models")}}}));
    }

    // The Settings window when it is open (the picture is of the window being looked at), else the main window.
    void shot(App &app, const QString &name) {
        const QByteArray dir = qgetenv("FUGUE_SHOT_DIR");
        if (!dir.isEmpty()) {
            QTest::qWait(300);
            test_support::grab(settingsOpen(app) ? app.settingsWindow() : app.window).save(QString::fromUtf8(dir) + "/" + name + ".png");
        }
    }

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    void init() {
        m_launched.clear();
        m_closed = 0;
        for (const char *variable : kVariables) {
            if (qEnvironmentVariableIsSet(variable))
                m_saved.insert(variable, qgetenv(variable));
            else
                m_unset.insert(variable);
            qunsetenv(variable);
        }
        qputenv("XDG_CONFIG_HOME", path("base/config").toLocal8Bit());
        qputenv("XDG_DATA_HOME", path("base/data").toLocal8Bit());
        qputenv("XDG_STATE_HOME", path("base/state").toLocal8Bit());
        qputenv("XDG_CACHE_HOME", path("base/cache").toLocal8Bit());
        qputenv("XDG_RUNTIME_DIR", path("base/run").toLocal8Bit());
        QDir().mkpath(path("base/run"));
    }
    void cleanup() {
        for (auto it = m_saved.begin(); it != m_saved.end(); ++it)
            qputenv(it.key().constData(), it.value());
        for (const QByteArray &variable : std::as_const(m_unset))
            qunsetenv(variable.constData());
        m_saved.clear();
        m_unset.clear();
        QDir(path("base")).removeRecursively();
        QDir(path("p")).removeRecursively();
        QDir(path("shared-models")).removeRecursively();
    }

    // The title and the chip

    void theDefaultHasAnUnnamedTitleAndNoChipEvenWithOtherProjects() {
        std::unique_ptr<ProjectModel> model; // made before the window, so it outlives its QML
        App app(load(emptyDoc));
        model = makeModel(app);
        QVERIFY(app.open());
        QCOMPARE(app.window->title(), QString("Untitled — Fugue"));
        QVERIFY(!findAny(app, "projectChip"));
        QVERIFY(model->create("Acme", QString(), {}).value("error").toString().isEmpty());
        QTest::qWait(50);
        QVERIFY(!findAny(app, "projectChip")); // no chip reads as the Default (owner, 2026-11-25)
        QCOMPARE(app.window->title(), QString("Untitled — Fugue"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void aProjectNamesTheTitleAndTheChipAndTheChipOpensTheDialog() {
        enterProject("Acme", {"models"});
        std::unique_ptr<ProjectModel> model; // made before the window, so it outlives its QML
        App app(load(emptyDoc));
        model = makeModel(app);
        QVERIFY(app.open());
        QCOMPARE(app.window->title(), QString("Untitled — Acme — Fugue"));
        QCOMPARE(textOf(NEED("projectChip")), QString("Acme"));
        click(app, NEED("projectChip"));
        QTRY_VERIFY(open(app.window, "projectsDialog"));
        QVERIFY(findAny(app, "projectCurrent-1")); // the Default is row 0, Acme row 1, marked current
        QVERIFY(!findAny(app, "projectCurrent-0"));
        QVERIFY(!findAny(app, "projectSwitch-1")); // no switch to where you are
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // By keys alone: opening puts the focus on New, Tab and Shift+Tab walk the buttons in reading order, Space presses, Escape closes.
    void theProjectsDialogIsKeyboardOnly() {
        enterProject("Acme", {"models"});
        std::unique_ptr<ProjectModel> model;
        App app(load(emptyDoc));
        model = makeModel(app);
        QVERIFY(app.open());
        click(app, NEED("projectChip"));
        QTRY_VERIFY(open(app.window, "projectsDialog"));
        QTRY_VERIFY(NEED("projectNew")->hasActiveFocus());
        app.key(Qt::Key_Tab);
        QTRY_VERIFY(NEED("projectOpenFolder")->hasActiveFocus());
        app.key(Qt::Key_Tab);
        QTRY_VERIFY(NEED("projectSettings")->hasActiveFocus());
        app.key(Qt::Key_Tab, Qt::ShiftModifier);
        QTRY_VERIFY(NEED("projectOpenFolder")->hasActiveFocus());
        app.key(Qt::Key_Backtab);
        QTRY_VERIFY(NEED("projectNew")->hasActiveFocus());
        app.key(Qt::Key_Space); // the form for a new project, its name field first
        QTRY_VERIFY(NEED("newProjectName")->property("input").value<QQuickItem *>()->hasActiveFocus());
        app.key(Qt::Key_Escape);
        QTRY_VERIFY(!open(app.window, "projectsDialog"));
    }

    void renamingTheProjectChangesTheTitle() {
        enterProject("Acme", {});
        std::unique_ptr<ProjectModel> model; // made before the window, so it outlives its QML
        App app(load(emptyDoc));
        model = makeModel(app);
        QVERIFY(app.open());
        QVERIFY(model->setCurrent("Acme Corp", {}).isEmpty());
        QCOMPARE(app.window->title(), QString("Untitled — Acme Corp — Fugue"));
        QTRY_COMPARE(textOf(NEED("projectChip")), QString("Acme Corp"));
    }

    // The dialog

    void newMakesAProjectListsItAndSwitchStartsANewProcessThenClosesTheWindow() {
        std::unique_ptr<ProjectModel> model; // made before the window, so it outlives its QML
        App app(load(emptyDoc));
        model = makeModel(app);
        QVERIFY(app.open());
        QVERIFY(app.commands.trigger("file.projects"));
        QTRY_VERIFY(open(app.window, "projectsDialog"));
        QVERIFY(findAny(app, "projectCurrent-0")); // the Default, current
        click(app, NEED("projectNew"));
        // The form's buttons: Back, Create, then the primary Create and open last at the right (the cohesion audit's D9).
        QVERIFY(NEED("newProjectBack")->mapToScene({0, 0}).x() < NEED("newProjectCreate")->mapToScene({0, 0}).x());
        QVERIFY(NEED("newProjectCreate")->mapToScene({0, 0}).x() < NEED("newProjectCreateOpen")->mapToScene({0, 0}).x());
        type(app, NEED("newProjectName"), "acme");
        click(app, NEED("newProjectCreate"));
        QTRY_VERIFY(findAny(app, "project-1"));
        QVERIFY(!findAny(app, "projectsError"));
        QVERIFY(QFileInfo::exists(baseData() + "/projects/acme/project.json"));
        click(app, NEED("projectSwitch-1"));
        QTRY_COMPARE(m_closed, 1);
        QCOMPARE(m_launched.size(), 1);
        QCOMPARE(m_launched.first().arguments, (QStringList{"--project", baseData() + "/projects/acme"}));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void aTypedNameAndAChosenFolderSurviveEachOtherAndTheProjectIsMadeInsideTheNewFolder() {
        std::unique_ptr<ProjectModel> model; // made before the window, so it outlives its QML
        App app(load(emptyDoc));
        model = makeModel(app);
        QVERIFY(app.open());
        app.commands.trigger("file.projects");
        QTRY_VERIFY(open(app.window, "projectsDialog"));
        click(app, NEED("projectNew"));
        QQuickItem *nameInput = NEED("newProjectName")->property("input").value<QQuickItem *>();
        QQuickItem *folderInput = NEED("newProjectFolder")->property("input").value<QQuickItem *>();
        type(app, NEED("newProjectName"), "acme");
        // Moving to the folder field takes the focus from the name (as the portal's picker does), which gave a field its stored
        // value back: the name was lost. Then the folder is chosen, as the picker's answer sets it.
        click(app, NEED("newProjectFolder"));
        folderInput->setProperty("text", path("clients/new-one"));
        QCOMPARE(textOf(nameInput), QString("acme"));
        QTRY_COMPARE(textOf(NEED("newProjectPath")), QString("The project will be made at %1").arg(path("clients/new-one/acme")));
        // The other way: a name typed after the folder leaves the folder alone.
        type(app, NEED("newProjectName"), "beta");
        folderInput->forceActiveFocus(); // the focus leaves the name again
        QCOMPARE(textOf(folderInput), path("clients/new-one"));
        QTRY_COMPARE(textOf(NEED("newProjectPath")), QString("The project will be made at %1").arg(path("clients/new-one/beta")));
        QCOMPARE(textOf(nameInput), QString("beta"));
        click(app, NEED("newProjectCreate"));
        QTRY_VERIFY(findAny(app, "project-1"));
        QVERIFY(QFileInfo::exists(path("clients/new-one/beta/project.json"))); // the folder was not there before
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void aRefusedNewShowsWhyAndMakesNothing() {
        std::unique_ptr<ProjectModel> model; // made before the window, so it outlives its QML
        App app(load(emptyDoc));
        model = makeModel(app);
        QVERIFY(app.open());
        app.commands.trigger("file.projects");
        QTRY_VERIFY(open(app.window, "projectsDialog"));
        click(app, NEED("projectNew"));
        type(app, NEED("newProjectName"), "a.b");
        click(app, NEED("newProjectCreate"));
        QVERIFY(textOf(NEED("projectsError")).contains("not a name"));
        QCOMPARE(model->projects().size(), 1);
    }

    void removeFromListAsksSaysTheFilesStayAndOnlyUnregisters() {
        std::unique_ptr<ProjectModel> model; // made before the window, so it outlives its QML
        App app(load(emptyDoc));
        model = makeModel(app);
        const QString root = model->create("Acme", QString(), {}).value("root").toString();
        QVERIFY(QFile(root + "/note.txt").open(QIODevice::WriteOnly));
        QVERIFY(app.open());
        app.commands.trigger("file.projects");
        QTRY_VERIFY(open(app.window, "projectsDialog"));
        QVERIFY(!findAny(app, "projectRemove-0")); // nothing to remove on the Default
        QVERIFY(NEED("projectRemove-1")->property("danger").toBool());
        click(app, NEED("projectRemove-1"));
        QVERIFY(textOf(NEED("projectRemoveQuestion-1")).contains("folder and files are kept"));
        // Keep, the safe answer, is the highlighted one; Remove from list is the danger tint, last (the cohesion audit's D8).
        QVERIFY(NEED("projectRemoveNo-1")->property("highlighted").toBool());
        QVERIFY(!NEED("projectRemoveYes-1")->property("highlighted").toBool());
        QVERIFY(NEED("projectRemoveYes-1")->property("danger").toBool());
        QTRY_VERIFY(NEED("projectRemoveNo-1")->mapToScene({0, 0}).x() < NEED("projectRemoveYes-1")->mapToScene({0, 0}).x());
        click(app, NEED("projectRemoveNo-1")); // Keep
        QCOMPARE(model->projects().size(), 2);
        click(app, NEED("projectRemove-1"));
        click(app, NEED("projectRemoveYes-1"));
        QTRY_COMPARE(model->projects().size(), 1);
        QVERIFY(QFileInfo::exists(root + "/project.json"));
        QVERIFY(QFileInfo::exists(root + "/note.txt"));
    }

    void projectSettingsOfTheDefaultOffersNothingToChange() {
        std::unique_ptr<ProjectModel> model; // made before the window, so it outlives its QML
        App app(load(emptyDoc));
        model = makeModel(app);
        QVERIFY(app.open());
        app.commands.trigger("file.projects");
        QTRY_VERIFY(open(app.window, "projectsDialog"));
        click(app, NEED("projectSettings"));
        QVERIFY(textOf(NEED("defaultProjectNote")).contains("Default project"));
        QVERIFY(!findAny(app, "projectName"));
        QVERIFY(!findAny(app, "projectSettingsSave"));
        QVERIFY(!findAny(app, "projectInherits-models"));
        click(app, NEED("projectSettingsBack"));
        QVERIFY(findAny(app, "projectNew"));
    }

    void projectSettingsRenameAndTickWhatIsInherited() {
        enterProject("Acme", {"models"});
        std::unique_ptr<ProjectModel> model; // made before the window, so it outlives its QML
        App app(load(emptyDoc));
        model = makeModel(app);
        QVERIFY(app.open());
        app.commands.trigger("file.projects");
        QTRY_VERIFY(open(app.window, "projectsDialog"));
        click(app, NEED("projectSettings"));
        type(app, NEED("projectName"), "client");
        click(app, NEED("projectInherits-packs"));
        click(app, NEED("projectInherits-models")); // off
        click(app, NEED("projectSettingsSave"));
        QTRY_COMPARE(model->currentName(), QString("client"));
        QCOMPARE(model->currentInherits(), (QStringList{"packs"}));
        QVERIFY(!findAny(app, "projectsError"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void unsavedWorkKeepsTheWindowAndOffersANewWindow() {
        std::unique_ptr<ProjectModel> model; // made before the window, so it outlives its QML
        App app(load(emptyDoc));
        model = makeModel(app);
        const QString root = model->create("Acme", QString(), {}).value("root").toString();
        QVERIFY(app.open());
        app.model.addNode("fugue/text", 100, 100);
        QVERIFY(app.workflows.unsaved());
        app.commands.trigger("file.projects");
        QTRY_VERIFY(open(app.window, "projectsDialog"));
        click(app, NEED("projectSwitch-1"));
        QVERIFY(textOf(NEED("projectBlockedText")).contains("unsaved"));
        QVERIFY(m_launched.isEmpty());
        QCOMPARE(m_closed, 0);
        click(app, NEED("projectBlockedNewWindow"));
        QTRY_COMPARE(m_launched.size(), 1);
        QCOMPARE(m_launched.first().arguments, (QStringList{"--project", root}));
        QCOMPARE(m_closed, 0); // this window is still open
        QVERIFY(open(app.window, "projectsDialog"));
    }

    // The tags

    void inheritedSettingsShowTheTagAndUseDefaultsValueGivesTheProjectsOwnUp() {
        writeDefaultSettings();
        enterProject("Acme", {"preferences", "models"});
        std::unique_ptr<ProjectModel> model; // made before the window, so it outlives its QML
        App app(load(emptyDoc));
        model = makeModel(app);
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(settingsOpen(app));
        QQuickItem *tag = NEED("origin-navigation");
        QCOMPARE(textOf(tag), QString("Inherited from Default"));
        QVERIFY(!findAny(app, "useDefault-navigation"));
        QCOMPARE(app.settings.navigation(), QString("standard"));
        // A choice makes it the project's own: the tag goes, the way back appears.
        click(app, NEED("navigation-legacy"));
        QTRY_VERIFY(findAny(app, "useDefault-navigation"));
        QVERIFY(!findAny(app, "origin-navigation"));
        QCOMPARE(app.settings.navigation(), QString("legacy"));
        QCOMPARE(readJsonObject(fugue::settingsPath()).value().value("navigation").toString(), QString("legacy"));
        click(app, NEED("useDefault-navigation"));
        QTRY_VERIFY(findAny(app, "origin-navigation"));
        QCOMPARE(app.settings.navigation(), QString("standard"));
        QFile base(baseConfig() + "/settings.json");
        QVERIFY(base.open(QIODevice::ReadOnly));
        QVERIFY(!base.readAll().contains("legacy")); // the Default is untouched
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void aSettingOfAProjectThatInheritsNothingHasNoTag() {
        writeDefaultSettings();
        enterProject("Closed", {});
        std::unique_ptr<ProjectModel> model; // made before the window, so it outlives its QML
        App app(load(emptyDoc));
        model = makeModel(app);
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(settingsOpen(app));
        QTRY_VERIFY(findAny(app, "navigation-legacy"));
        QVERIFY(!findAny(app, "origin-navigation"));
        QCOMPARE(app.settings.navigation(), QString("legacy"));
    }

    void inheritedModelFolderRowsAreReadOnlyAndRemoveGivesTheRefusal() {
        writeDefaultSettings();
        enterProject("Acme", {"models"});
        std::unique_ptr<ProjectModel> model; // made before the window, so it outlives its QML
        App app(load(emptyDoc));
        model = makeModel(app);
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(settingsOpen(app));
        click(app, NEED("settingsPage-folders"));
        openFolderRow(app, "model_paths");
        // The Default's own models folder first, then its model_paths.
        QVERIFY(NEED("model_paths-inherited-0"));
        QVERIFY(NEED("model_paths-inherited-1"));
        QCOMPARE(textOf(NEED("model_paths-inherited-tag-1")), QString("Inherited from Default"));
        click(app, NEED("model_paths-inherited-remove-1"));
        QVERIFY(textOf(NEED("settingsError")).contains("inherits from the Default"));
        QCOMPARE(app.settings.inheritedModelPaths().size(), 2); // still there
        QVERIFY(!findAny(app, "model_paths-remove-0"));       // no own folder to remove
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    void inheritedPacksShowTheTagAndTheWarningAndRemoveGivesTheRefusal() {
        QVERIFY(pack_fixture::writeSayPack(baseData() + "/packs", "default"));
        enterProject("Acme", {"packs"});
        std::unique_ptr<ProjectModel> model; // made before the window, so it outlives its QML
        App app(load(emptyDoc));
        model = makeModel(app);
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(settingsOpen(app));
        click(app, NEED("settingsPage-packs"));
        clickHeader(app, "pack-io.example.tools"); // the badge and the warning are in the open row
        QTRY_VERIFY(openAndGrown(app.settingsWindow(), "pack-io.example.tools"));
        QCOMPARE(textOf(NEED("packInherited-io.example.tools")), QString("Inherited from Default"));
        QVERIFY(textOf(NEED("packWarning-io.example.tools")).contains("Default"));
        click(app, NEED("packRemove-io.example.tools"));
        QTRY_VERIFY(findAny(app, "packsFailure"));
        QVERIFY(textOf(NEED("packsFailure")).contains("inherits from the Default"));
        QVERIFY(QFileInfo::exists(baseData() + "/packs/io.example.tools/pack.json")); // the Default's pack is untouched
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // #541: an inherited pack says so in its row status, and the question to trust it carries the inherited warning.
    void anInheritedPackSaysSoInItsStatusAndInTheTrustQuestion() {
        QVERIFY(pack_fixture::writeSayPack(baseData() + "/packs", "default"));
        enterProject("Acme", {"packs"});
        std::unique_ptr<ProjectModel> model;
        App app(load(emptyDoc));
        model = makeModel(app);
        QVERIFY(app.open());
        app.commands.trigger("app.settings");
        QTRY_VERIFY(settingsOpen(app));
        click(app, NEED("settingsPage-packs"));
        QTRY_VERIFY(findAny(app, "packState-io.example.tools"));
        QCOMPARE(textOf(NEED("packState-io.example.tools")), QString("inherited, not trusted"));
        // Trusting it here is refused before any question (the Default decides), so the page says why.
        click(app, NEED("packTrust-io.example.tools"));
        QTRY_VERIFY(findAny(app, "packsFailure"));
        QVERIFY(textOf(NEED("packsFailure")).contains("Default"));
        QVERIFY(!findAny(app, "packQuestion"));
        // Installing the same version asks, and that question carries the inherited warning (an own copy has none).
        QVERIFY(pack_fixture::writeSayPack(path("source"), "own"));
        clickHeader(app, "packAddRow");
        QTRY_VERIFY(findAny(app, "packLocation"));
        type(app, NEED("packLocation"), path("source/io.example.tools"));
        click(app, NEED("packAdd"));
        QTRY_VERIFY_WITH_TIMEOUT(findAny(app, "packQuestion"), 20000);
        QVERIFY(textOf(NEED("packQuestionDetail")).contains("Inherited from Default: this pack runs from the Default project's folder"));
        QTRY_VERIFY_WITH_TIMEOUT(NEED("packNo")->isEnabled(), 20000);
        click(app, NEED("packNo"));
        QTRY_VERIFY(!findAny(app, "packQuestion"));
        QVERIFY2(app.warnings.isEmpty(), qPrintable(app.warnings.join('\n')));
    }

    // Pictures: FUGUE_SHOT_DIR=<dir> test_projects_window savesThePicturesOfTheWindow

    void savesThePicturesOfTheWindow() {
        if (qgetenv("FUGUE_SHOT_DIR").isEmpty())
            QSKIP("set FUGUE_SHOT_DIR to save the projects pictures");
        writeDefaultSettings();
        QVERIFY(pack_fixture::writeSayPack(baseData() + "/packs", "default"));
        (void)createProject("Gone", QString(), {});
        (void)createProject("Beta", QString(), {"models"});
        QVERIFY(QFile::remove(baseData() + "/projects/gone/project.json"));
        enterProject("Acme", {"preferences", "models", "packs"});
        std::unique_ptr<ProjectModel> model; // made before the window, so it outlives its QML
        // FUGUE_SHOT_THEME=catppuccin-latte for the light pictures, FUGUE_SHOT_RTL=1 for right to left.
        App app(load(emptyDoc), {}, Look{qEnvironmentVariable("FUGUE_SHOT_THEME")});
        model = makeModel(app);
        QVERIFY(app.open());
        if (qEnvironmentVariable("FUGUE_SHOT_RTL") == "1") // after open(): the translator sets the language's direction
            QGuiApplication::setLayoutDirection(Qt::RightToLeft);
        app.window->resize(960, 708);
        app.commands.trigger("file.projects");
        QTRY_VERIFY(open(app.window, "projectsDialog"));
        shot(app, "projects-list");
        // A row's inline question: Keep (a highlighted SmallButton outside a dialog row) and Remove from list.
        click(app, NEED("projectRemove-1"));
        shot(app, "projects-list-remove");
        click(app, NEED("projectRemoveNo-1"));
        click(app, NEED("projectNew"));
        type(app, NEED("newProjectName"), "client");
        shot(app, "projects-new");
        {
            // The New view scrolled to its foot, where its row of actions is.
            const std::function<QObject *(QQuickItem *)> flick = [&](QQuickItem *from) -> QObject * {
                for (QQuickItem *child : from->childItems()) {
                    if (QString::fromLatin1(child->metaObject()->className()) == "QQuickFlickable")
                        return child;
                    if (QObject *found = flick(child))
                        return found;
                }
                return nullptr;
            };
            QObject *scroller = flick(qvariant_cast<QQuickItem *>(app.window->findChild<QObject *>("projectsDialog")->property("contentItem")));
            QVERIFY(scroller);
            scroller->setProperty("contentY", qMax(0.0, scroller->property("contentHeight").toReal() - scroller->property("height").toReal()));
            shot(app, "projects-new-foot");
            scroller->setProperty("contentY", 0);
        }
        click(app, NEED("newProjectBack"));
        click(app, NEED("projectSettings"));
        shot(app, "projects-settings");
        app.window->findChild<QObject *>("projectsDialog")->setProperty("blockedName", "Beta");
        app.window->findChild<QObject *>("projectsDialog")->setProperty("view", "blocked");
        shot(app, "projects-blocked");
        QMetaObject::invokeMethod(app.window->findChild<QObject *>("projectsDialog"), "close");
        QTRY_VERIFY(!open(app.window, "projectsDialog"));
        app.commands.trigger("app.settings");
        QTRY_VERIFY(settingsOpen(app));
        shot(app, "projects-settings-general");
        click(app, NEED("settingsPage-folders"));
        shot(app, "projects-settings-folders");
        click(app, NEED("settingsPage-packs"));
        shot(app, "projects-settings-packs");
    }
};

FUGUE_TEST_MAIN(TestProjectsWindow, QGuiApplication)
#include "test_projects_window.moc"
