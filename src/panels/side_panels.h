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
// The panels are a table in side_panels.cpp (kind, tab id, registry id, command, glyph, name): a new
// panel is one row there, and so is an action (#192: a tab that runs a command, such as Templates or Settings;
// it is never open and `toggle` and `setTab` ignore it). A row also says which end of the strip it
// sits at (`Edge::Top` or `Edge::Bottom`, in table order within the end), and the tab strip (src/panels/SideTabStrip.qml, #159) shows `panels` as one
// icon each, so the strip, the keys and the View menu all read the same list.
//
// Commands: panel.nodes (N), panel.workflows (W) and panel.models (M), each toggling its panel and checked in the
// View menu while it is the open one.

#include <QObject>
#include <QString>
#include <QVariantList>
#include <QtQmlIntegration/qqmlintegration.h>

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
    // One map per registered tab, in table order: tab, kind ("panel" or "action", #192), edge ("top" or
    // "bottom": the end of the strip it sits at), name
    // (translated), glyph, command, keys (the command's, as bound now), open (always false for an action).
    Q_PROPERTY(QVariantList panels READ panels NOTIFY tabChanged)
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
};

} // namespace fugue
