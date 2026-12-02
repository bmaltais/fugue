#pragma once

// A press on a popup acts in that popup and never reaches what lies behind it (docs/ui-ergonomics.md, 2026-12-01). Qt's own
// block for a modal popup is a mouse filter it asks only while no one has accepted the press; a pointer handler accepts the
// press it wants, also with a passive grab (QQuickSinglePointHandler::wantsPointerEvent, Qt 6.12), and from there on
// Qt still offers it to every handler under the pointer, popup or not, without asking the filter: a click on a
// layer's row in the Canvas view opened the app on the shelf behind it.
// The guard stands before the delivery: while a mouse or touch event of such a press (or the context menu event of a right
// click) is delivered, the items behind the popup that have handlers or a ContextMenu under the pointer have a containment mask
// that holds no point, so they do not want it. A handler with a `margin` over 0 does not ask its item's mask, so it would still
// see the press: src has none, and a new one needs its own answer here. Wheel and drag-and-drop are Qt's own (its block of them works).
// Nothing else of them changes (focus, enabled, look), and a gesture that began before the popup opened ends as ever.
// Also (#748): a window with the property `ownKeys` set keeps its keys. Qt fires the shortcuts of a window while a window it is the transient
// parent of has the keyboard (Settings is one, beside the main window), so Tab there would open the node search behind it, and a key both
// windows bind is ambiguous and fires neither. While such a window has the keyboard no key is a shortcut of any window: the guard accepts
// the ShortcutOverride, and the window's own items take the keys as key presses (SettingsWindow.qml).
// One per application; exposeToQml() installs it.

#include <QEvent>
#include <QObject>
#include <QPointF>
#include <QPointer>
#include <QQuickItem>

class QQuickWindow;

namespace fugue {

class ModalGuard : public QObject {
    Q_OBJECT

public:
    static void install();

    // Whether a modal popup is open in the window (its overlay holds a visible one that is modal). Main.qml asks it when the overlay's
    // children change: a modal popup of the main window opening while Settings is shown closes Settings first (#748).
    static bool modalPopupOpen(const QQuickWindow *window);

    // The containment mask's one method: nothing is in it.
    Q_INVOKABLE bool contains(const QPointF &) const { return false; }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    struct Masked {
        QPointer<QQuickItem> item;
        QPointer<QObject> before;
    };
    using QObject::QObject;
    bool guards(const QQuickWindow *window, QEvent *event);
    void mask(const QList<Masked> &items);
    void unmask(const QList<Masked> &items);

    bool m_guarding = false;    // the press under way was made on a popup
    QEvent *m_sent = nullptr;   // the event this guard sends on, masks on
    QList<Masked> m_masked;     // its masks
};

} // namespace fugue
