#pragma once

// What the side panels (#56, ComfyUI's sidebar tabs) remember and answer to: which one is open
// (none, the node library, the workflows panel or the model library), on which side of the canvas it docks, and how
// wide it is. One panel is open at a time, as ComfyUI's sidebar shows one tab at a time; opening
// the other replaces it. The dock container (src/panels/SidePanel.qml) and the panels'
// contents (NodeLibraryPanel.qml, WorkflowsPanel.qml, ModelLibraryPanel.qml) are QML that know nothing of this;
// Main.qml binds them to App.sidePanels.
//
// Which panel is open is the visibility registry's (ids "node-library", "workflows-panel" and "model-library", one of
// them at a time; panels/chrome_visibility.h), so focus mode hides the panel and brings it back and
// the registry's file remembers it: a window starts with the panel it closed with. A "tab" in this
// file from before is read once, when the registry has nothing for the panels.
//
// Kept in a small file of the state folder: {"dock": "left"|"right", "width", "appWidth"}. `appWidth` is the App view's inputs
// panel (src/apps/AppPage.qml): its width once a person dragged its border, 0 for the automatic quarter of the window. Whether that
// panel is shown is the visibility registry's, id "app-inputs" (panels/chrome_commands.cpp).
//
// The left bar (docs/ui-ergonomics.md, 2026-12-01) is one table in side_panels.cpp (kind, group, where, tab id, registry id, command,
// glyph, name, word): a new panel is one row there, and so is an action (#192: a tab that runs a command, such as Templates or
// Settings; it is never open and `toggle` and `setTab` ignore it) and a view (Apps, This app, This graph: exactly one is lit, from
// apps/window_view.h's facts). Rows come in groups (Apps and Templates, This app and This graph, the tools, then Settings at the foot);
// the strip (src/panels/SideTabStrip.qml, #159) draws a divider where the group changes. A row says whether it shows while the App
// page is the window's body (`where`: the tools are Nodes, Models and Workflows, and Results there), so the strip, the keys and the
// View menu all read the same list and no QML decides which rows exist.
//
// Commands: panel.nodes (N), panel.workflows (W) and panel.models (M), each toggling its panel and checked in the
// View menu while it is the open one.

#include <QObject>
#include <QString>
#include <QVariantList>
#include <QtQmlIntegration/qqmlintegration.h>

#include "apps/window_view.h"

namespace fugue {

class ChromeVisibility;
class CommandRegistry;

class SidePanels : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through App")
    // "", "nodes", "workflows" or "models".
    Q_PROPERTY(QString tab READ tab WRITE setTab NOTIFY tabChanged)
    // "left" or "right": the side of the window it sits on (the canvas never mirrors, so neither does this).
    Q_PROPERTY(QString dock READ dock WRITE setDock NOTIFY dockChanged)
    // One map per row of the bar that shows now, in table order: tab, kind ("panel", "action" #192 or "view"), group (0 to 3), edge
    // ("top" or "bottom": Settings alone is at the foot), name (the tooltip's head, translated), word (the short label under the icon,
    // also its accessible name), glyph, command, keys (the command's, as bound now), open (the open panel, or the lit view; false for an
    // action), enabled, dim (shown faded: This app on a plain graph still works) and corner (This app: it has the corner list).
    Q_PROPERTY(QVariantList panels READ panels NOTIFY rowsChanged)
    // The lit view: "library", "app", "graph", or "" (no area shows the Graph). `page`: the App page is the body, so the tools are Results.
    Q_PROPERTY(QString view READ view NOTIFY rowsChanged)
    Q_PROPERTY(bool page READ page NOTIFY rowsChanged)
    // The corner list of This app (a CommandMenu's rows): Make an app… or Edit app…, Export for sharing…, Open in its own window.
    Q_PROPERTY(QVariantList corner READ corner NOTIFY rowsChanged)
    // No area shows the Graph (Main.qml tells: the areas are the window's): neither This graph nor This app is lit then.
    Q_PROPERTY(bool graphHidden READ graphHidden WRITE setGraphHidden NOTIFY rowsChanged)
    // The strip's own place in the registry (id "side-tabs"): shown, but focus mode hides it.
    Q_PROPERTY(int width READ width WRITE setWidth NOTIFY widthChanged)
    Q_PROPERTY(int minWidth READ minWidth CONSTANT)
    Q_PROPERTY(int maxWidth READ maxWidth CONSTANT)
    // The App view's inputs panel, px; 0 is automatic. The page keeps it inside the window; this only keeps it sane.
    Q_PROPERTY(int appWidth READ appWidth WRITE setAppWidth NOTIFY appWidthChanged)

public:
    static constexpr int kMinWidth = 200;
    static constexpr int kMaxWidth = 640;
    static constexpr int kDefaultWidth = 288;
    static constexpr int kMaxAppWidth = 4000;

    // `path` is the file it is kept in (empty: not kept). `chrome` is the registry the panels
    // register with; none: a registry of its own, which keeps nothing.
    explicit SidePanels(QString path, ChromeVisibility *chrome = nullptr);

    QString tab() const; // "" while none is shown (focus mode included)
    QString dock() const { return m_dock; }
    int width() const { return m_width; }
    int minWidth() const { return kMinWidth; }
    int maxWidth() const { return kMaxWidth; }
    int appWidth() const { return m_appWidth; }
    QVariantList panels() const;
    QString view() const { return viewName(litView(m_facts)); }
    bool page() const { return pageShown(m_facts); }
    QVariantList corner() const;
    bool graphHidden() const { return m_facts.graphHidden; }
    void setGraphHidden(bool hidden);
    // What the window shows now (bindLeftBar keeps it); the rows follow.
    void setFacts(ViewFacts facts);
    const ViewFacts &facts() const { return m_facts; }
    void setTab(const QString &tab); // anything but a panel's tab is none
    void setDock(const QString &dock); // anything but "right" is "left"
    void setWidth(int width);          // kept between kMinWidth and kMaxWidth
    void setAppWidth(int width);       // under 0 is 0 (automatic), at most kMaxAppWidth

    // Opens `tab`, or closes it when it is the open one. Opening asks for the focus.
    Q_INVOKABLE void toggle(const QString &tab);

    void registerCommands(CommandRegistry &commands);

signals:
    // The panel was opened by its command (keys): it takes the focus, so the keys reach it.
    void focusRequested();
    void tabChanged();
    // The rows, the lit view or the corner list changed (a panel opening is one too).
    void rowsChanged();
    void dockChanged();
    void widthChanged();
    void appWidthChanged();

private:
    void save() const;

    QString m_path;
    CommandRegistry *m_commands = nullptr;
    ChromeVisibility *m_chrome;
    QString m_shownTab;
    QString m_dock = QStringLiteral("left");
    int m_width = kDefaultWidth;
    int m_appWidth = 0;
    ViewFacts m_facts;
};

} // namespace fugue
