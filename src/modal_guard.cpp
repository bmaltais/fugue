#include "modal_guard.h"

#include <QContextMenuEvent>
#include <QCoreApplication>
#include <QPointerEvent>
#include <QGuiApplication>
#include <QQuickWindow>

#include <algorithm>
#include <utility>

namespace fugue {
namespace {

// A TapHandler, a DragHandler, the rest and the ContextMenu are QObject children of the item they stand on.
bool takesPresses(const QQuickItem *item) {
    return std::any_of(item->children().cbegin(), item->children().cend(), [](const QObject *child) {
        return child->inherits("QQuickPointerHandler") || child->inherits("QQuickContextMenu");
    });
}

// `item` and the items in it that take presses, under the point.
void collect(QQuickItem *item, const QPointF &scene, QList<QQuickItem *> &found) {
    if (!item->isVisible() || !item->isEnabled())
        return;
    const bool under = item->contains(item->mapFromScene(scene));
    if (item->clip() && !under)
        return;
    if (under && takesPresses(item) && !found.contains(item))
        found.append(item);
    for (QQuickItem *child : item->childItems())
        collect(child, scene, found);
}

// What lies behind the front popup at the point: the window's content and the popups below it. The front one is the topmost that is
// modal (it holds every press) or has the point in it (a tooltip holds nothing). Empty without such a popup.
QList<QQuickItem *> rootsBehind(const QQuickWindow *window, const QPointF &scene) {
    QList<QQuickItem *> behind;
    QQuickItem *overlay = nullptr;
    for (QQuickItem *child : window->contentItem()->childItems()) {
        if (child->inherits("QQuickOverlay"))
            overlay = child;
        else
            behind.append(child);
    }
    if (!overlay || !overlay->isVisible())
        return {};
    QList<QQuickItem *> stack = overlay->childItems();
    std::stable_sort(stack.begin(), stack.end(), [](const QQuickItem *a, const QQuickItem *b) { return a->z() < b->z(); });
    for (qsizetype i = stack.size() - 1; i >= 0; --i) {
        const QObject *popup = stack.at(i)->parent(); // a popup's item is a QObject child of its popup
        if (!stack.at(i)->isVisible() || !popup || !popup->inherits("QQuickPopup") || popup->inherits("QQuickToolTip"))
            continue;
        if (popup->property("modal").toBool() || stack.at(i)->contains(stack.at(i)->mapFromScene(scene)))
            return behind + stack.first(i);
    }
    return {};
}

} // namespace

bool ModalGuard::modalPopupOpen(const QQuickWindow *window) {
    if (!window || !window->contentItem())
        return false;
    for (const QQuickItem *child : window->contentItem()->childItems()) {
        if (!child->inherits("QQuickOverlay") || !child->isVisible())
            continue;
        for (const QQuickItem *item : child->childItems()) {
            const QObject *popup = item->parent();
            if (item->isVisible() && popup && popup->inherits("QQuickPopup") && popup->property("modal").toBool() && popup->property("visible").toBool())
                return true;
        }
    }
    return false;
}

void ModalGuard::install() {
    static QPointer<ModalGuard> guard;
    if (guard || !QCoreApplication::instance())
        return;
    guard = new ModalGuard(QCoreApplication::instance());
    QCoreApplication::instance()->installEventFilter(guard);
}

void ModalGuard::mask(const QList<Masked> &items) {
    for (const Masked &one : items)
        if (one.item)
            one.item->setContainmentMask(this);
}

void ModalGuard::unmask(const QList<Masked> &items) {
    for (const Masked &one : items)
        if (one.item)
            one.item->setContainmentMask(one.before);
}

// Whether the event may reach what is behind a popup: a press on one, what follows it, and a context menu.
bool ModalGuard::guards(const QQuickWindow *window, QEvent *event) {
    switch (event->type()) {
    case QEvent::ContextMenu:
        return true;
    case QEvent::MouseButtonPress:
    case QEvent::TouchBegin: {
        const QList<QEventPoint> &points = static_cast<QPointerEvent *>(event)->points();
        m_guarding = std::any_of(points.cbegin(), points.cend(),
                                 [window](const QEventPoint &point) { return !rootsBehind(window, point.scenePosition()).isEmpty(); });
        return m_guarding;
    }
    case QEvent::MouseMove:
    case QEvent::TouchUpdate: {
        // An item that holds the point is all Qt offers a move to (a brush stroke: many moves, nothing to hide).
        const auto *pointer = static_cast<QPointerEvent *>(event);
        return m_guarding && !std::all_of(pointer->points().cbegin(), pointer->points().cend(), [pointer](const QEventPoint &point) {
            return qobject_cast<QQuickItem *>(pointer->exclusiveGrabber(point)) != nullptr;
        });
    }
    case QEvent::MouseButtonRelease:
        return std::exchange(m_guarding, m_guarding && static_cast<QMouseEvent *>(event)->buttons() != Qt::NoButton);
    case QEvent::TouchEnd:
        return std::exchange(m_guarding, false);
    default:
        return false;
    }
}

bool ModalGuard::eventFilter(QObject *watched, QEvent *event) {
    if (event == m_sent)
        return false;
    if (event->type() == QEvent::ShortcutOverride) {
        // A window that keeps its keys (`ownKeys`, Settings) has them as plain key presses: accepted here, no shortcut of any window takes them.
        const QWindow *focus = QGuiApplication::focusWindow();
        if (focus && focus->property("ownKeys").toBool()) {
            event->accept();
            return true;
        }
        return false;
    }
    switch (event->type()) {
    case QEvent::ContextMenu:
    case QEvent::MouseButtonPress:
    case QEvent::MouseMove:
    case QEvent::MouseButtonRelease:
    case QEvent::TouchBegin:
    case QEvent::TouchUpdate:
    case QEvent::TouchEnd:
        break;
    default:
        return false;
    }
    auto *window = qobject_cast<QQuickWindow *>(watched);
    if (!window)
        return false;

    // An event inside the delivery of another (a handler that runs an event loop) is looked at without that one's masks.
    const QList<Masked> outer = std::exchange(m_masked, {});
    QEvent *const outerSent = m_sent;
    unmask(outer);
    if (guards(window, event)) {
        QList<QPointF> points;
        if (event->type() == QEvent::ContextMenu) {
            const QPoint at = static_cast<QContextMenuEvent *>(event)->pos(); // none: the Menu key, at the item with the focus, as Qt does
            points.append(at.isNull() && window->activeFocusItem() ? window->activeFocusItem()->mapToScene({}) : QPointF(at));
        } else {
            for (const QEventPoint &point : static_cast<QPointerEvent *>(event)->points())
                points.append(point.scenePosition());
        }
        QList<QQuickItem *> items;
        for (const QPointF &point : std::as_const(points))
            for (QQuickItem *root : rootsBehind(window, point))
                collect(root, point, items);
        for (QQuickItem *item : std::as_const(items))
            m_masked.append({item, item->containmentMask()});
        mask(m_masked);
    }
    if (m_masked.isEmpty() && !outerSent)
        return false;
    m_sent = event;
    QCoreApplication::sendEvent(window, event);
    unmask(std::exchange(m_masked, outer));
    m_sent = outerSent;
    mask(outer);
    return true;
}

} // namespace fugue
