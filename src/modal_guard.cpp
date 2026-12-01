#include "modal_guard.h"

#include <QCoreApplication>
#include <QPointerEvent>
#include <QQuickWindow>

#include <algorithm>

namespace fugue {
namespace {

// Its handlers: a TapHandler, a DragHandler and the rest are QObject children of the item they stand on.
bool hasPointerHandler(const QQuickItem *item) {
    return std::any_of(item->children().cbegin(), item->children().cend(),
                       [](const QObject *child) { return child->inherits("QQuickPointerHandler"); });
}

// `item` and the items in it that have a handler under the point.
void collect(QQuickItem *item, const QPointF &scene, QList<QQuickItem *> &found) {
    if (!item->isVisible() || !item->isEnabled())
        return;
    const bool under = item->contains(item->mapFromScene(scene));
    if (item->clip() && !under)
        return;
    if (under && hasPointerHandler(item) && !found.contains(item))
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

void ModalGuard::install() {
    static QPointer<ModalGuard> guard;
    if (guard || !QCoreApplication::instance())
        return;
    guard = new ModalGuard(QCoreApplication::instance());
    QCoreApplication::instance()->installEventFilter(guard);
}

QList<ModalGuard::Masked> ModalGuard::maskBehind(const QQuickWindow *window, const QPointerEvent &event) {
    QList<QQuickItem *> items;
    for (const QEventPoint &point : event.points())
        for (QQuickItem *root : rootsBehind(window, point.scenePosition()))
            collect(root, point.scenePosition(), items);
    QList<Masked> masked;
    for (QQuickItem *item : std::as_const(items)) {
        masked.append({item, item->containmentMask()});
        item->setContainmentMask(this);
    }
    return masked;
}

bool ModalGuard::eventFilter(QObject *watched, QEvent *event) {
    if (m_delivering)
        return false;
    const QEvent::Type type = event->type();
    const bool press = type == QEvent::MouseButtonPress || type == QEvent::TouchBegin;
    const bool later = type == QEvent::MouseMove || type == QEvent::MouseButtonRelease || type == QEvent::TouchUpdate || type == QEvent::TouchEnd;
    if (!press && !(later && m_guarding))
        return false;
    auto *window = qobject_cast<QQuickWindow *>(watched);
    if (!window)
        return false;
    const auto *pointer = static_cast<QPointerEvent *>(event);
    if (press)
        m_guarding = std::any_of(pointer->points().cbegin(), pointer->points().cend(),
                                 [window](const QEventPoint &point) { return !rootsBehind(window, point.scenePosition()).isEmpty(); });
    if (!m_guarding)
        return false;
    const QList<Masked> masked = maskBehind(window, *pointer);
    m_delivering = true;
    QCoreApplication::sendEvent(window, event);
    m_delivering = false;
    for (const Masked &one : masked)
        if (one.item)
            one.item->setContainmentMask(one.before);
    if (type == QEvent::TouchEnd || (type == QEvent::MouseButtonRelease && static_cast<QMouseEvent *>(event)->buttons() == Qt::NoButton))
        m_guarding = false;
    return true;
}

} // namespace fugue
