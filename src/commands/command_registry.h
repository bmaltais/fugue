#pragma once

// The command registry and the keymap (spec 12.4, 12.5). Every action of the window is a
// command with a string id (`file.save`). The menus, the `?` overlay and the settings panel
// read this one registry, and later tickets only register their commands and set their
// handlers. A command with no handler yet is listed but marked not available, and its keys
// are not taken from anything else.
//
// The user's keymap is a diff against the defaults, read from keybindings.json: "add" binds
// a key to a command and "unset" removes a default key. A file that cannot be used never
// stops the app: the defaults stay and the reason is listed in problems(), which the window
// shows.

#include <QHash>
#include <QObject>
#include <QStringList>
#include <QVariantList>
#include <QtQmlIntegration/qqmlintegration.h>
#include <functional>

namespace fugue {

struct CommandSpec {
    QString id;          // `group.name`, lowercase letters, digits and `-`
    QString description; // English; translated when listed
    QString label;       // the menu's shorter name ("Quit"); empty: the description
    QStringList keys;    // default key bindings, as QKeySequence portable text ("Ctrl+S")
    QStringList gestures; // bindings that are not keys, shown but not rebindable ("Alt+drag")
    // Where the keys apply: app (everywhere), canvas, node-selected (one node is selected), note (a note is selected), note-links (a note with a link is selected), group-selected, compare, group (inside one),
    // run (a run is in progress), cover (No app yet is the body), canvas-view (over a Canvas view or while it has the focus: its tools, #230) or
    // canvas-layers (over a Canvas view's layers panel, #226). The
    // more specific context owns a key (12.4).
    QString context = QStringLiteral("app");
    // How it compares to ComfyUI (12.4): "same", or what differs ("added", "Omarchy").
    QString versus = QStringLiteral("same");

    bool deviates() const { return versus != QStringLiteral("same"); }
};

class CommandRegistry : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("made in C++, read through App")
    // The keys that have an owner right now. The window binds one shortcut to each.
    Q_PROPERTY(QStringList activeKeys READ activeKeys NOTIFY changed)
    // True while a text field has focus: it owns bare-letter and Shift-only keys (12.4).
    Q_PROPERTY(bool textFieldFocus READ textFieldFocus WRITE setTextFieldFocus NOTIFY changed)
    Q_PROPERTY(bool unsavedWork READ unsavedWork WRITE setUnsavedWork NOTIFY changed)
    Q_PROPERTY(bool workflowOpen READ workflowOpen WRITE setWorkflowOpen NOTIFY changed)
    // What was wrong with the keymap file and the keymap it holds, one line each.
    Q_PROPERTY(QStringList problems READ problems NOTIFY changed)
    // Where the keymap file is (the last one loaded, else the default), with the home folder
    // as ~, for the `?` overlay's footer.
    Q_PROPERTY(QString keymapFile READ keymapFile NOTIFY changed)
    // True while a menu is open: its rows and mnemonics own the keys, so the window's
    // shortcuts (bare letters such as Q) sleep.
    Q_PROPERTY(bool menuOpen READ menuOpen NOTIFY menuOpenChanged)

public:
    using Handler = std::function<void()>;
    using Check = std::function<bool()>;

    explicit CommandRegistry(QObject *parent = nullptr);

    // Registers a command, with its handler when it has one. Returns what is wrong with the
    // spec (a bad or repeated id, an unknown context, a key that is not one chord), empty
    // when it was registered; a spec with a problem is not registered.
    [[nodiscard]] QString add(const CommandSpec &spec, Handler handler = {});
    // Sets or (with an empty handler) removes the handler of a registered command. False
    // when the id is not registered.
    bool setHandler(const QString &id, Handler handler);
    // Sets the menu's name of a registered command (English, translated when listed).
    bool setLabel(const QString &id, const QString &label);
    // The ticket that owns a command says when it can run (something is selected, there is
    // something to undo) and, for a toggle, whether it is on. Asked each time a menu opens.
    // False when the id is not registered.
    bool setEnabledWhen(const QString &id, Check check);
    bool setCheckedWhen(const QString &id, Check check);
    // Adds a condition to a registered command that has a handler: off while `check` says no, by menu, key and trigger alike (a key
    // runs the handler without asking setEnabledWhen's check). Call after the command's own handler and check are set.
    void gate(const QString &id, Check check);
    // The command also runs (and its keys are live) while its context is off, when `check` holds: Ctrl+V goes to the App view in an
    // area while the Graph, and with it the `canvas` context, is hidden.
    bool setAlsoWhen(const QString &id, Check check);
    // What choosing the command from a menu (trigger, triggerOn) does while `applies` holds: `instead` runs in place of the
    // handler, and the row is on when `enabled` says so, whatever the owner's check says (the route's own command may be off while
    // the owner's is on, or the reverse). A key still runs the handler under the owner's check. For the window's Edit rows, which act
    // on the active area (a key acts on the view under the pointer, the `canvas-view` context's). False when the id is not registered.
    bool setMenuRoute(const QString &id, Check applies, Handler instead, Check enabled);
    // A toggle's menu name follows the state of its target ("Bypass", then "Remove bypass"):
    // the check returns the English text of the name, or empty for the command's own label.
    // Translated in the "Command" context; the description (the `?` overlay) stays neutral.
    bool setLabelWhen(const QString &id, std::function<QString()> label);

    bool contains(const QString &id) const { return m_index.contains(id); }
    QStringList ids() const;
    const CommandSpec *spec(const QString &id) const;
    bool hasHandler(const QString &id) const;
    // The command's handler (empty when none): a window that takes a key over in one view runs this one in the others.
    Handler handlerOf(const QString &id) const;
    // The keys now bound to the command: its defaults, less the user's unsets, plus the
    // user's adds. Portable text, as QKeySequence prints it.
    QStringList keys(const QString &id) const;

    // Runs the handler of the command, whatever its context. False when there is none.
    bool run(const QString &id);
    // True when it has a handler, its context is active and its owner's check allows it.
    bool isEnabled(const QString &id) const;
    // The same, with the check seeing this target (see triggerOn).
    bool isEnabled(const QString &id, const QVariantMap &target) const;
    // What a menu does: runs the command only when it is enabled. False when it did not run.
    Q_INVOKABLE bool trigger(const QString &id);
    // The command's own handler when it is enabled by its own check, never the menu route (setMenuRoute): what a key does. For a view
    // that hands a key it does not use to the Graph's command, which a routed menu row would send back to the view.
    Q_INVOKABLE bool triggerOwn(const QString &id);
    // The same, for a context menu: while the command checks and runs, target() is what the
    // menu was opened on ({frame: id} on a Frame, {x, y} in world coordinates on the canvas).
    Q_INVOKABLE bool triggerOn(const QString &id, const QVariantMap &target);
    // What the running command was triggered on; empty from a key or the menu bar.
    Q_INVOKABLE QVariantMap target() const { return m_target; }
    // The command that owns the key in the active contexts, when it has a handler; empty
    // when none does. Among commands bound to one key, the most specific context wins, and
    // the user's own binding wins over a default in the same context.
    Q_INVOKABLE QString ownerOf(const QString &key) const;
    // Runs the owner of the key. False when nothing owns it.
    Q_INVOKABLE bool triggerKey(const QString &key);
    // The owner of a key press, from a key event's key and modifiers (Shift tried away too, as a shortcut matches "+"
    // typed as Shift+=): what a view that has the focus asks before the window's shortcuts take the key (#228).
    Q_INVOKABLE QString ownerOfPress(int key, int modifiers) const;
    // The command among `ids` (a surface's own, whatever contexts are on) that the key is bound to: the user's own binding over
    // a default, then registration order, ownerOf's rule. Empty when none is. For a modal window that carries some commands'
    // keys itself (the mask window, #511), one shortcut per key.
    Q_INVOKABLE QString commandOf(const QString &key, const QStringList &ids) const;
    // True for a command that acts on the Graph (its document, selection or view): the commands of the `canvas`, group
    // and compare contexts but the window's panels and bars, which share `canvas` (panel.*, the view.* bars and focus
    // mode). Never one of `app` (quit, save, the document's undo, which is the region's too), `run`, `cover`, `canvas-view` or `canvas-layers`.
    // A Canvas view with the focus keeps these keys from the Graph behind it (Blender's rule: the keys are the focused
    // editor's).
    Q_INVOKABLE bool actsOnGraph(const QString &id) const;
    // A press a docked panel with the focus keeps from the window (SidePanel.qml): Escape, which closes it, Delete and Backspace, and
    // the keys that edit the Graph's selection or the Canvas view's behind it. The document's undo, Run, the panels' own keys and the view's stay the window's.
    Q_INVOKABLE bool panelKeeps(int key, int modifiers) const;

    // `app` is always active. A ticket that owns a context turns it on and off (QML too: the Canvas view's layers
    // panel turns `canvas-layers` on while the pointer is over it, #226).
    Q_INVOKABLE void setContextActive(const QString &context, bool active);
    // A context is on when it was turned on; the node-selected, group-selected, group and compare contexts are the Graph's selection, so they
    // are off while `canvas` is (no area shows the Graph).
    bool contextActive(const QString &context) const;
    static QStringList contexts();

    // While a text field has focus, bare-letter and Shift-only keys and Ctrl+A, C, V, X, Z, Y
    // belong to the field, and so does Backspace, Delete, Tab and Enter. F-keys, Escape and
    // other Ctrl or Alt chords stay with the commands (12.4).
    Q_INVOKABLE static bool belongsToTextField(const QString &key);
    // Of those, the keys that stay the window's on the App page and No app yet: undo's, redo's and paste's.
    Q_INVOKABLE bool keptOnPage(const QString &key) const;
    // True when the object is a text input (a TextField, a TextArea or an editable control).
    Q_INVOKABLE static bool isTextInput(QObject *object);

    // Applies a keymap diff (the content of keybindings.json); `source` names it in
    // messages. Whatever cannot be used is skipped and listed in problems().
    void applyKeymap(const QByteArray &json, const QString &source = QStringLiteral("keybindings.json"));
    // Reads the file (missing is fine: the defaults stay). A file that is too big, cannot be
    // read or is not valid JSON is a problem, never a crash.
    void loadKeymap(const QString &path);
    // ~/.config/fugue/keybindings.json
    static QString keymapPath();
    QString keymapFile() const;

    // Every command, in the order registered (the keymap table's, spec 12.5), as maps for QML: id, description (translated), keys,
    // gestures, context, versus, deviates, available.
    Q_INVOKABLE QVariantList list() const;
    // One command as a menu shows it, its state worked out now (for that target): command,
    // label and description (translated), keys, available (has a handler), enabled,
    // checkable, checked. Empty for an unknown id. A menu asks again each time it opens.
    Q_INVOKABLE QVariantMap entry(const QString &id, const QVariantMap &target = {}) const;
    // A menu tree of menus.h (bar, canvas, node, frame, colors), each command item merged with its
    // entry() and titles translated; commands not registered are left out. A context menu (any
    // but the bar) also leaves out commands not built and `hideWhenOff` ones that are off (#72),
    // and never starts, ends or doubles a separator.
    Q_INVOKABLE QVariantList menu(const QString &name, const QVariantMap &target = {}) const;

    QStringList activeKeys() const;
    bool textFieldFocus() const { return m_textFieldFocus; }
    void setTextFieldFocus(bool focus);
    bool unsavedWork() const { return m_unsavedWork; }
    void setUnsavedWork(bool unsaved);
    bool workflowOpen() const { return m_workflowOpen; }
    void setWorkflowOpen(bool open);
    QStringList problems() const;
    bool menuOpen() const { return m_openMenus > 0; }
    // A menu says it opened (true) or closed (false); submenus count too.
    Q_INVOKABLE void menuShown(bool shown);

    // The app-level commands. Quit asks first when there is unsaved work; close closes the
    // open workflow, or quits the same way when none is open.
    Q_INVOKABLE void quitNow();
    void requestQuit();
    // The window is being closed (the window manager's close, Super+W): true when it may close. With unsaved work and no
    // quit said yet it asks the quit question instead (quitConfirmationRequested) and keeps the window.
    Q_INVOKABLE bool mayCloseWindow();
    void requestClose();
    // Something besides unsaved work that makes quitting worth a question (a rented RunPod pod that is still billing): asked each time quit or
    // a window close is said.
    void setQuitBlocker(std::function<bool()> blocker) { m_quitBlocker = std::move(blocker); }

signals:
    void changed();
    // The `?` command: show the overlay, or hide it when it is shown.
    void shortcutsToggleRequested();
    // Quit was asked while there is unsaved work: the window asks first, then calls quitNow().
    void quitConfirmationRequested();
    // The program is ending (quitNow): a window that keeps something it was told a moment ago saves it now (Settings' size, #748).
    void quitting();
    // Close was asked with a workflow open: the window (or the workflows panel) closes it.
    void closeWorkflowRequested();
    // A command whose work is the window's (open the menu bar, a context menu, About): the
    // QML that owns it listens for its id.
    void windowRequested(const QString &id);
    void menuOpenChanged();

private:
    struct Entry {
        CommandSpec spec;
        Handler handler;
        Check enabledWhen, checkedWhen, alsoWhen;
        std::function<QString()> labelWhen;
        QStringList keys; // effective, canonical
        QStringList userKeys; // the subset the user added
        Check menuApplies, menuEnabled; // setMenuRoute
        Handler menuInstead;
    };
    struct Edit {
        QString command, key;
    };

    bool entryOn(const Entry &entry) const;
    bool menuRouted(const Entry &entry) const;
    static QString canonicalKey(const QString &key, QString *problem = nullptr);
    void rebuild();
    QVariantList resolve(const QVariantList &items, const QVariantMap &target, bool context = false) const;

    QList<Entry> m_entries;
    QHash<QString, int> m_index;
    QSet<QString> m_activeContexts;
    QList<Edit> m_adds, m_unsets;
    QStringList m_fileProblems, m_keymapProblems;
    QString m_keymapFile;
    mutable QVariantMap m_target; // set while a context menu's command checks or runs
    int m_openMenus = 0;
    bool m_textFieldFocus = false;
    bool m_unsavedWork = false;
    std::function<bool()> m_quitBlocker;
    bool m_quitting = false; // quitNow() ran: Qt closes the windows next, and none asks again
    bool m_workflowOpen = false;
};

// Registers every command of the default keymap (12.4) with its id, keys and context, and
// the handlers of the app-level ones: app.quit, file.close and app.shortcuts. The rest
// have no handler until the ticket that builds them sets one.
void registerDefaultCommands(CommandRegistry &registry);

} // namespace fugue
