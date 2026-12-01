#include "panels/side_panels.h"

#include <QCoreApplication>
#include <QJsonObject>
#include <algorithm>

#include "commands/command_registry.h"
#include "engine/json.h"
#include "panels/chrome_visibility.h"

namespace fugue {

namespace {

// The rows of the left bar, in the bar's order, from the top. A `panel` row is a docked panel: add it here, give its command a handler
// (registerCommands does it for every panel row), and the bar shows it. An `action` row (#192) launches a command someone else owns
// (the Templates dialog, Settings, Results): no panel, no registry id, no handler and no checked state here. A `view` row is one of
// the window's three views (Apps, This app, This graph): exactly one is lit (apps/window_view.h), its command does the switching
// (apps/app_window.cpp). Rows of one `group` sit together and a divider is drawn where the group changes; Settings is the foot, alone
// at the bottom. `where` says whether a row shows while the App page is the window's body: the tools are Nodes, Models and Workflows
// in a body that is not the page, and Results on the page. The table is the one place that says what the bar holds and where.
enum class Kind { Panel, Action, View };
enum class Group { Start, This, Tools, Foot };
enum class Where { Always, Body, Page };
struct Panel {
    Kind kind;
    Group group;
    Where where;
    const char *tab;
    const char *chromeId;
    const char *command;
    const char *keyCommand; // whose key the tip shows, when it is not `command` (This app and This graph show the switch's, Ctrl+Alt+A)
    const char *glyph;      // Lucide name (share/fonts/lucide-fugue.txt)
    const char *name;       // the tooltip's head
    const char *word;       // under the icon, and the accessible name
    View view;              // a `view` row's
    const char *dimName = nullptr; // the tooltip's head while the row is dimmed (it says why)
};
constexpr Panel panelTable[] = {
    {Kind::View, Group::Start, Where::Always, "apps", "", "app.show-all", nullptr, "layout-grid",
     QT_TRANSLATE_NOOP("Panel", "Apps: the library, to open or start one"), QT_TRANSLATE_NOOP("Panel", "Apps"), View::Library},
    {Kind::Action, Group::Start, Where::Always, "templates", "", "file.templates", nullptr, "layout-template",
     QT_TRANSLATE_NOOP("Panel", "Templates: start from one"), QT_TRANSLATE_NOOP("Panel", "Templates"), View::None},
    {Kind::View, Group::This, Where::Always, "app", "", "view.show-app", "view.toggle-app", "app-window",
     QT_TRANSLATE_NOOP("Panel", "This app: this workflow as a form"), QT_TRANSLATE_NOOP("Panel", "This app"), View::App,
     QT_TRANSLATE_NOOP("Panel", "This app: none yet. Press to make one")},
    {Kind::View, Group::This, Where::Always, "graph", "", "view.show-graph", "view.toggle-app", "waypoints",
     QT_TRANSLATE_NOOP("Panel", "This graph: this workflow's nodes"), QT_TRANSLATE_NOOP("Panel", "This graph"), View::Graph},
    {Kind::Panel, Group::Tools, Where::Body, "nodes", "node-library", "panel.nodes", nullptr, "boxes",
     QT_TRANSLATE_NOOP("Panel", "Node library"), QT_TRANSLATE_NOOP("Panel", "Nodes"), View::None},
    {Kind::Panel, Group::Tools, Where::Body, "models", "model-library", "panel.models", nullptr, "hard-drive",
     QT_TRANSLATE_NOOP("Panel", "Model library"), QT_TRANSLATE_NOOP("Panel", "Models"), View::None},
    {Kind::Panel, Group::Tools, Where::Body, "workflows", "workflows-panel", "panel.workflows", nullptr, "workflow",
     QT_TRANSLATE_NOOP("Panel", "Workflows"), QT_TRANSLATE_NOOP("Panel", "Workflows"), View::None},
    {Kind::Action, Group::Tools, Where::Page, "results", "", "app.results", nullptr, "history",
     QT_TRANSLATE_NOOP("Panel", "Results and pictures"), QT_TRANSLATE_NOOP("Panel", "Results"), View::None, QT_TRANSLATE_NOOP("Panel", "Results: no app yet")},
    {Kind::Action, Group::Foot, Where::Always, "settings", "", "app.settings", nullptr, "settings",
     QT_TRANSLATE_NOOP("Panel", "Settings"), QT_TRANSLATE_NOOP("Panel", "Settings"), View::None},
};

// The panel row for `tab`; an action row is not one.
const Panel *panelFor(const QString &tab) {
    for (const Panel &panel : panelTable)
        if (panel.kind == Kind::Panel && tab == QLatin1String(panel.tab))
            return &panel;
    return nullptr;
}

QString knownTab(const QString &tab) { return panelFor(tab) ? tab : QString(); }

const QString stripId = QStringLiteral("side-tabs");

} // namespace

SidePanels::SidePanels(QString path, ChromeVisibility *chrome)
    : m_path(std::move(path)), m_chrome(chrome ? chrome : new ChromeVisibility({}, this)) {
    QStringList ids;
    for (const Panel &panel : panelTable) {
        if (panel.kind != Kind::Panel)
            continue;
        m_chrome->add(QString::fromLatin1(panel.chromeId), false);
        ids << QString::fromLatin1(panel.chromeId);
    }
    m_chrome->setExclusive(ids);
    m_chrome->add(stripId, true);
    if (const Result<QJsonObject> read = readJsonObject(m_path)) {
        if (const QString old = knownTab(read->value("tab").toString()); !old.isEmpty()) {
            m_chrome->seed(QString::fromLatin1(panelFor(old)->chromeId), true);
            m_chrome->setExclusive(ids);
        }
        m_dock = read->value("dock").toString() == QLatin1String("right") ? QStringLiteral("right") : QStringLiteral("left");
        m_width = std::clamp(read->value("width").toInt(kDefaultWidth), kMinWidth, kMaxWidth);
        m_appWidth = std::clamp(read->value("appWidth").toInt(0), 0, kMaxAppWidth);
    }
    m_shownTab = this->tab();
    connect(m_chrome, &ChromeVisibility::changed, this, [this] {
        const QString now = this->tab();
        if (now == m_shownTab)
            return;
        m_shownTab = now;
        emit tabChanged();
        emit rowsChanged();
    });
}

QString SidePanels::tab() const {
    for (const Panel &panel : panelTable)
        if (panel.kind == Kind::Panel && m_chrome->isVisible(QString::fromLatin1(panel.chromeId)))
            return QString::fromLatin1(panel.tab);
    return {};
}

QVariantList SidePanels::panels() const {
    QVariantList list;
    const QString open = tab();
    const View lit = litView(m_facts);
    const bool page = pageShown(m_facts);
    for (const Panel &panel : panelTable) {
        if ((panel.where == Where::Body && page) || (panel.where == Where::Page && !page))
            continue;
        const QString command = QString::fromLatin1(panel.command);
        const QString keyCommand = panel.keyCommand ? QString::fromLatin1(panel.keyCommand) : command;
        bool enabled = true;
        bool dim = false;
        if (panel.kind == Kind::View && panel.view == View::App) {
            enabled = !m_facts.landing; // an empty tab has no app, and no graph to make one of
            dim = !m_facts.isApp;       // a plain graph: dimmed, and it still works (No app yet)
        } else if (panel.where == Where::Page) {
            enabled = m_facts.appShown; // Results are the app's: none on "No app yet"
            dim = !enabled;
        }
        const bool isOpen = panel.kind == Kind::Panel ? open == QLatin1String(panel.tab) : panel.kind == Kind::View && lit == panel.view;
        list << QVariantMap{
            {"tab", QString::fromLatin1(panel.tab)},
            {"kind", QString::fromLatin1(panel.kind == Kind::Action ? "action" : panel.kind == Kind::View ? "view" : "panel")},
            {"group", int(panel.group)},
            {"edge", QString::fromLatin1(panel.group == Group::Foot ? "bottom" : "top")},
            {"name", QCoreApplication::translate("Panel", panel.name)},
            {"tip", QCoreApplication::translate("Panel", (dim && panel.dimName) ? panel.dimName : panel.name)},
            {"word", QCoreApplication::translate("Panel", panel.word)},
            {"glyph", QString::fromLatin1(panel.glyph)},
            {"command", command},
            {"keys", m_commands ? m_commands->entry(keyCommand).value("keys") : QVariant(QStringList())},
            {"open", isOpen},
            {"enabled", enabled},
            {"dim", dim},
            {"corner", panel.kind == Kind::View && panel.view == View::App},
        };
    }
    return list;
}

QVariantList SidePanels::corner() const {
    return m_commands ? m_commands->menu(m_facts.isApp ? QStringLiteral("app-corner-edit") : QStringLiteral("app-corner")) : QVariantList();
}

void SidePanels::setFacts(ViewFacts facts) {
    facts.graphHidden = m_facts.graphHidden;
    const ViewFacts &old = m_facts;
    if (old.library == facts.library && old.appShown == facts.appShown && old.noApp == facts.noApp && old.isApp == facts.isApp
        && old.split == facts.split && old.landing == facts.landing)
        return;
    m_facts = facts;
    emit rowsChanged();
}

void SidePanels::setGraphHidden(bool hidden) {
    if (m_facts.graphHidden == hidden)
        return;
    m_facts.graphHidden = hidden;
    emit rowsChanged();
}

void SidePanels::setTab(const QString &tab) {
    if (const Panel *wanted = panelFor(tab)) {
        m_chrome->setVisible(QString::fromLatin1(wanted->chromeId), true); // the group hides the others, in one change
        return;
    }
    for (const Panel &panel : panelTable)
        if (panel.kind == Kind::Panel)
            m_chrome->setVisible(QString::fromLatin1(panel.chromeId), false);
}

void SidePanels::setDock(const QString &dock) {
    const QString wanted = dock == QLatin1String("right") ? QStringLiteral("right") : QStringLiteral("left");
    if (wanted == m_dock)
        return;
    m_dock = wanted;
    save();
    emit dockChanged();
}

void SidePanels::setWidth(int width) {
    const int wanted = std::clamp(width, kMinWidth, kMaxWidth);
    if (wanted == m_width)
        return;
    m_width = wanted;
    save();
    emit widthChanged();
}

void SidePanels::setAppWidth(int width) {
    const int wanted = std::clamp(width, 0, kMaxAppWidth);
    if (wanted == m_appWidth)
        return;
    m_appWidth = wanted;
    save();
    emit appWidthChanged();
}

void SidePanels::toggle(const QString &tab) {
    setTab(this->tab() == tab ? QString() : tab);
    if (!this->tab().isEmpty())
        emit focusRequested();
}

void SidePanels::save() const {
    if (m_path.isEmpty())
        return;
    writeJsonFile(m_path, QJsonObject{{"dock", m_dock}, {"width", m_width}, {"appWidth", m_appWidth}});
}

void SidePanels::registerCommands(CommandRegistry &commands) {
    m_commands = &commands;
    for (const Panel &panel : panelTable) {
        if (panel.kind != Kind::Panel)
            continue;
        const QString tab = QString::fromLatin1(panel.tab);
        const QString command = QString::fromLatin1(panel.command);
        commands.setHandler(command, [this, tab] { toggle(tab); });
        commands.setCheckedWhen(command, [this, tab] { return this->tab() == tab; });
    }
}

} // namespace fugue
