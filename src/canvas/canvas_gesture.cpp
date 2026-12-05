#include "canvas/canvas_gesture.h"

#include "canvas/canvas_model.h"

#include <QGuiApplication>
#include <QKeyEvent>
#include <QStyleHints>
#include <QtMath>

namespace {

bool has(int flags, Qt::KeyboardModifier modifier) { return (flags & modifier) != 0; }

qreal dragDistance() {
    return QGuiApplication::styleHints() ? QGuiApplication::styleHints()->startDragDistance() : 10;
}

qreal distance(const QPointF &a, const QPointF &b) { return qHypot(a.x() - b.x(), a.y() - b.y()); }

} // namespace

CanvasGesture::CanvasGesture(CanvasModel *canvas, QObject *parent) : QObject(parent), m_canvas(canvas) {
    if (QCoreApplication::instance())
        QCoreApplication::instance()->installEventFilter(this);
    // What can change the wire a held node would go into with the pointer still.
    const auto again = [this] { updateSplice(altDown()); };
    connect(canvas, &CanvasModel::moveEnded, this, again);
    connect(canvas, &CanvasModel::linksHiddenChanged, this, again);
    connect(canvas, &CanvasModel::showTaggedChanged, this, again);
}

bool CanvasGesture::altDown() const { return (QGuiApplication::keyboardModifiers() & Qt::AltModifier) != 0; }

bool CanvasGesture::eventFilter(QObject *watched, QEvent *event) {
    // A release made in another window never arrives: the next Alt event here is reported whatever it says.
    if (event->type() == QEvent::WindowDeactivate)
        m_altSeen.reset();
    if (event->type() == QEvent::KeyPress || event->type() == QEvent::KeyRelease) {
        const auto *key = static_cast<QKeyEvent *>(event);
        if (key->key() == Qt::Key_Alt && !key->isAutoRepeat()) {
            const bool held = event->type() == QEvent::KeyPress;
            // The filter sees one key event again at each level of the focus chain it goes up.
            if (m_altSeen != held) {
                m_altSeen = held;
                altChanged(held);
                emit altKeyChanged(held);
            }
        }
    }
    return QObject::eventFilter(watched, event);
}

#define FUGUE_VIEW_SETTER(Name, member, Type)                                                                          \
    void CanvasGesture::set##Name(Type value) {                                                                        \
        if (member == value)                                                                                           \
            return;                                                                                                    \
        member = value;                                                                                                \
        emit viewChanged();                                                                                            \
    }
FUGUE_VIEW_SETTER(Navigation, m_navigation, const QString &)
FUGUE_VIEW_SETTER(SpaceHeld, m_spaceHeld, bool)
FUGUE_VIEW_SETTER(Tier, m_tier, int)
FUGUE_VIEW_SETTER(Zoom, m_zoom, qreal)
FUGUE_VIEW_SETTER(PanX, m_panX, qreal)
FUGUE_VIEW_SETTER(PanY, m_panY, qreal)
FUGUE_VIEW_SETTER(FrameBand, m_frameBand, qreal)
#undef FUGUE_VIEW_SETTER

void CanvasGesture::setCurrent(const QString &current) {
    if (m_current == current)
        return;
    m_current = current;
    emit currentChanged();
}

void CanvasGesture::setTravelled(bool travelled) {
    if (m_travelled == travelled)
        return;
    m_travelled = travelled;
    emit travelledChanged();
}

void CanvasGesture::setPointer(const QPointF &pointer) {
    if (m_pointer == pointer)
        return;
    m_pointer = pointer;
    emit pointerChanged();
}

void CanvasGesture::setInsertAt(const QVariantMap &at) {
    if (m_insertAt == at)
        return;
    m_insertAt = at;
    emit insertAtChanged();
}

// Only a drag of a node itself (not of a Frame, which holds no pressed node), past the drag distance.
void CanvasGesture::updateSplice(bool alt) {
    const QVariantMap at = !alt && m_travelled && !m_pressedNode.isEmpty() && m_current == QLatin1String("move")
                               ? m_canvas->spliceForMove()
                               : QVariantMap();
    if (m_spliceAt == at)
        return;
    m_spliceAt = at;
    emit spliceAtChanged();
}

void CanvasGesture::altChanged(bool held) { updateSplice(held); }

QVariantMap CanvasGesture::insertionAt(const QPointF &world) const {
    if (m_current == QLatin1String("link")) {
        // Another port's socket under the pointer wins (the "+" row is drawn over the row below the list).
        const QVariantMap at = m_canvas->listDropAt(world.x(), world.y());
        const QVariantMap port = portAt(world, m_tolerance);
        if (!at.isEmpty() && port.contains(QStringLiteral("node"))
            && (port.value(QStringLiteral("node")) != at.value(QStringLiteral("node"))
                || port.value(QStringLiteral("port")) != at.value(QStringLiteral("port"))))
            return {};
        return at;
    }
    if (m_current == QLatin1String("reorder") && m_travelled)
        return m_canvas->listMoveAt(m_reorder.value(QStringLiteral("node")).toString(), m_reorder.value(QStringLiteral("port")).toString(),
                                    m_reorder.value(QStringLiteral("item")).toInt(), world.x(), world.y());
    return {};
}

// The plain map of the view, for the marquee: it never starts in the magnifier (a press there closes it).
QPointF CanvasGesture::toWorld(const QPointF &screen) const {
    return {(screen.x() - m_panX) / m_zoom, (screen.y() - m_panY) / m_zoom};
}

QVariantMap CanvasGesture::portAt(const QPointF &world, qreal tolerance) const {
    return tolerance > 0 ? m_canvas->portAt(world.x(), world.y(), tolerance) : QVariantMap();
}

// A node's corner, unless the view is too far out for corners or a port is there too (a port wins).
QVariantMap CanvasGesture::cornerAt(const QPointF &world) const {
    if (m_tier != 0 || m_canvas->portAt(world.x(), world.y(), qMax(8.0, 10 / m_zoom)).contains(QStringLiteral("node")))
        return {};
    return m_canvas->resizeCornerAt(world.x(), world.y(), qMax(4 * m_canvas->unit(), 12 / m_zoom));
}

// A Frame's edge or corner (5.1), at any zoom (a Frame is moved at any): the hit band is 8 screen px wide, and at least 2u.
QVariantMap CanvasGesture::frameEdgeAt(const QPointF &world) const {
    if (m_zoom <= 0)
        return {};
    return m_canvas->frameEdgeAt(world.x(), world.y(), qMax(2 * m_canvas->unit(), 8 / m_zoom));
}

void CanvasGesture::startPan() {
    setCurrent(QStringLiteral("pan"));
    emit panStarted();
}

bool CanvasGesture::admit(int button, int buttons) {
    // A second button while one holds a gesture is left out of it: the gesture goes on, and that
    // button's release does nothing (no context menu mid-drag).
    if (!m_current.isEmpty()) {
        if (buttons & m_button) {
            m_ignored |= button;
            return false;
        }
        finish(m_pointer, m_pointerWorld, 0, m_tolerance); // its release never came
    }
    return true;
}

void CanvasGesture::press(const QPointF &screen, const QPointF &world, int button, int modifiers, qreal portTolerance,
                          bool onCutHandle) {
    if (button == Qt::RightButton) {
        m_rightPressAt = screen; // a click opens the menu on release
        return;
    }
    m_button = button;
    m_pressAt = screen;
    emit pressAtChanged();
    setPointer(screen);
    m_pressWorld = world;
    m_pointerWorld = world;
    m_tolerance = portTolerance;
    setTravelled(false);
    m_pressModifiers = modifiers;

    if (button == Qt::MiddleButton || m_spaceHeld) {
        startPan();
        return;
    }
    if (onCutHandle) {
        emit cutHandlePressed();
        return;
    }
    // A node's corner resizes it.
    const QVariantMap corner = button == Qt::LeftButton ? cornerAt(world) : QVariantMap();
    emit pressStarted();
    if (corner.contains(QStringLiteral("node"))) {
        const QString node = corner.value(QStringLiteral("node")).toString();
        setCurrent(QStringLiteral("resize"));
        m_pressedNode = node;
        emit pressedNodeChanged();
        m_resizeCorner = corner.value(QStringLiteral("corner")).toString();
        emit resizeCornerChanged();
        m_canvas->beginResize(node, m_resizeCorner);
        return;
    }
    // A list item's row (12.6): a press on its grip drags the item to another place; anywhere else on it, the keys act on it.
    const QVariantMap item = button == Qt::LeftButton && m_tier == 0 ? m_canvas->listItemAt(world.x(), world.y()) : QVariantMap();
    const bool onItem = item.value(QStringLiteral("item")).toInt() >= 0
                        && item.value(QStringLiteral("item")).toInt() < item.value(QStringLiteral("count")).toInt();
    if (onItem)
        m_canvas->setItemFocus(item.value(QStringLiteral("node")).toString(), item.value(QStringLiteral("port")).toString(),
                               item.value(QStringLiteral("item")).toInt());
    else
        m_canvas->clearItemFocus();
    if (onItem && item.value(QStringLiteral("grip")).toBool()) {
        const QString node = item.value(QStringLiteral("node")).toString();
        m_pressedNode = node;
        emit pressedNodeChanged();
        if (!m_canvas->selectedIds().contains(node))
            m_canvas->select({node}, QStringLiteral("replace"));
        m_reorder = item;
        setCurrent(QStringLiteral("reorder"));
        return;
    }
    const QVariantMap port = portAt(world, portTolerance);
    if (port.contains(QStringLiteral("node"))) {
        const QString node = port.value(QStringLiteral("node")).toString();
        const QString name = port.value(QStringLiteral("port")).toString();
        const bool output = port.value(QStringLiteral("output")).toBool();
        if (has(modifiers, Qt::ControlModifier) && has(modifiers, Qt::AltModifier)) {
            // On a list item's socket, that item only.
            if (port.contains(QStringLiteral("item")))
                m_canvas->disconnectInput(node, name, port.value(QStringLiteral("item")).toInt());
            else
                m_canvas->disconnectPort(node, name, output);
            return;
        }
        setCurrent(QStringLiteral("link"));
        if (output && has(modifiers, Qt::ShiftModifier))
            m_canvas->beginLinksMove(node, name);
        else
            m_canvas->beginLinkDrag(node, name, output, port.value(QStringLiteral("item"), -1).toInt());
        return;
    }
    // The Advanced section's header opens and folds it (5.4, 6.1).
    if (button == Qt::LeftButton && m_tier == 0) {
        const QString folded = m_canvas->advancedHeaderAt(world.x(), world.y());
        if (!folded.isEmpty()) {
            m_canvas->toggleAdvanced(folded);
            return;
        }
    }
    const QString hit = m_canvas->nodeAt(world.x(), world.y());
    if (!hit.isEmpty()) {
        m_pressedNode = hit;
        emit pressedNodeChanged();
        m_pressedWasSelected = m_canvas->selectedIds().contains(hit);
        if (has(modifiers, Qt::AltModifier) && !has(modifiers, Qt::ControlModifier)) {
            setCurrent(QStringLiteral("alt")); // a clone once it travels
            return;
        }
        if (has(modifiers, Qt::ShiftModifier) || has(modifiers, Qt::ControlModifier))
            m_canvas->select({hit}, QStringLiteral("add"));
        else if (!m_pressedWasSelected)
            m_canvas->select({hit}, QStringLiteral("replace"));
        setCurrent(QStringLiteral("move"));
        m_canvas->beginMove(hit);
        return;
    }
    // A Frame's edge or corner resizes it (5.1); a node or a port over it won above, and so does a wire that crosses the edge.
    const bool onWire = button == Qt::LeftButton && m_tier == 0 && m_zoom > 0
        && !m_canvas->linkAt(world.x(), world.y(), 6 / m_zoom).value(QStringLiteral("rows")).toList().isEmpty();
    const QVariantMap edge = button == Qt::LeftButton && !onWire ? frameEdgeAt(world) : QVariantMap();
    if (edge.contains(QStringLiteral("frame"))) {
        m_pressedNode.clear();
        emit pressedNodeChanged();
        setCurrent(QStringLiteral("resize"));
        m_resizeCorner = edge.value(QStringLiteral("edge")).toString();
        emit resizeCornerChanged();
        m_canvas->beginFrameResize(edge.value(QStringLiteral("frame")).toString(), m_resizeCorner);
        return;
    }
    // A Frame's title band moves it with what it holds (5.1).
    const QString frame = button == Qt::LeftButton ? m_canvas->frameAt(world.x(), world.y(), m_frameBand) : QString();
    if (!frame.isEmpty()) {
        m_pressedNode.clear();
        emit pressedNodeChanged();
        setCurrent(QStringLiteral("move"));
        m_canvas->beginFrameMove(frame);
        return;
    }
    // A wire or a tag under the press (8.2, 8.4): a click, not a drag, selects it.
    m_pressedLink.clear();
    if (button == Qt::LeftButton && m_tier == 0 && m_zoom > 0) {
        const QVariantMap link = m_canvas->linkAt(world.x(), world.y(), 6 / m_zoom);
        for (const QVariant &row : link.value(QStringLiteral("rows")).toList())
            m_pressedLink << row.toInt();
    }
    if (m_navigation == QLatin1String("standard") || has(modifiers, Qt::ControlModifier))
        setCurrent(QStringLiteral("marquee"));
    else
        startPan();
}

void CanvasGesture::move(const QPointF &screen, const QPointF &world, qreal portTolerance, int modifiers) {
    setPointer(screen);
    m_pointerWorld = world;
    m_tolerance = portTolerance;
    if (!m_travelled && distance(screen, m_pressAt) >= dragDistance())
        setTravelled(true);
    if (m_current == QLatin1String("alt") && m_travelled) {
        m_canvas->beginCloneMove(m_pressedNode);
        setCurrent(QStringLiteral("move"));
    }
    if (m_current == QLatin1String("move")) {
        m_canvas->moveBy(world.x() - m_pressWorld.x(), world.y() - m_pressWorld.y());
        updateSplice(has(modifiers, Qt::AltModifier));
    } else if (m_current == QLatin1String("resize"))
        m_canvas->resizeBy(world.x() - m_pressWorld.x(), world.y() - m_pressWorld.y());
    else if (m_current == QLatin1String("link") || m_current == QLatin1String("reorder"))
        setInsertAt(insertionAt(world));
}

void CanvasGesture::release(const QPointF &screen, const QPointF &world, int button, int modifiers,
                            qreal portTolerance) {
    if (m_ignored & button) {
        m_ignored &= ~button;
        return;
    }
    // A right-click opens the context menu; a right-drag does nothing (12.3).
    if (button == Qt::RightButton) {
        if (m_current.isEmpty() && distance(screen, m_rightPressAt) < dragDistance())
            emit contextMenuRequested(screen);
        return;
    }
    finish(screen, world, modifiers, portTolerance, true);
}

void CanvasGesture::cancel() {
    m_ignored = 0;
    finish(m_pointer, m_pointerWorld, 0, m_tolerance);
}

void CanvasGesture::finish(const QPointF &screen, const QPointF &world, int modifiers, qreal portTolerance, bool released) {
    const QString kind = m_current;
    m_tolerance = portTolerance;
    const QVariantMap insert = insertionAt(world);
    setInsertAt({});
    setCurrent(QString());
    updateSplice(false); // no gesture is left: the light goes
    if (kind == QLatin1String("pan")) {
        // A left click on empty canvas, not a drag, clears the selection.
        if (!m_travelled && !m_spaceHeld && m_navigation == QLatin1String("legacy"))
            m_canvas->select({}, QStringLiteral("replace"));
        emit panFinished();
    } else if (kind == QLatin1String("resize")) {
        m_canvas->endResize();
        m_resizeCorner.clear();
        emit resizeCornerChanged();
    } else if (kind == QLatin1String("move")) {
        // The node as it was let go: the pointer's last move left it where it is.
        m_canvas->endMove(released && m_travelled && !m_pressedNode.isEmpty() && !has(modifiers, Qt::AltModifier));
        if (!m_travelled && !m_pressedNode.isEmpty()) {
            if (!has(m_pressModifiers, Qt::ShiftModifier) && !has(m_pressModifiers, Qt::ControlModifier))
                m_canvas->select({m_pressedNode}, QStringLiteral("replace"));
            else if (m_pressedWasSelected)
                m_canvas->select({m_pressedNode}, QStringLiteral("subtract"));
        }
    } else if (kind == QLatin1String("alt")) {
        // Alt+click, not a drag: the node leaves the selection.
        m_canvas->select({m_pressedNode}, QStringLiteral("subtract"));
    } else if (kind == QLatin1String("link")) {
        const QVariantMap drag = m_canvas->linkDrag();
        // The model ended the drag already (an undo, an edit from a key): nothing to let go.
        if (drag.contains(QStringLiteral("node"))) {
            QVariantMap from;
            for (const char *key : {"node", "port", "output"})
                from.insert(QLatin1String(key), drag.value(QLatin1String(key)));
            // Links being moved (Shift+drag) let go on nothing stay as they were: no search.
            const bool moving = drag.contains(QStringLiteral("targets"));
            const QVariantMap port = portAt(world, portTolerance);
            const QString onNode = m_canvas->nodeAt(world.x(), world.y());
            if (insert.contains(QStringLiteral("node"))) {
                // Over a list input's rows: the link goes in at the line (12.6).
                m_canvas->endLinkDrag(insert.value(QStringLiteral("node")).toString(), insert.value(QStringLiteral("port")).toString(),
                                      false, insert.value(QStringLiteral("item")).toInt());
            } else if (port.contains(QStringLiteral("node"))) {
                m_canvas->endLinkDrag(port.value(QStringLiteral("node")).toString(),
                                      port.value(QStringLiteral("port")).toString(),
                                      port.value(QStringLiteral("output")).toBool());
            } else if (!onNode.isEmpty() && m_travelled && !moving) {
                emit dropRequested(onNode, screen);
            } else {
                m_canvas->endLinkDrag();
                if (m_travelled && !moving && onNode.isEmpty())
                    emit linkReleased(from, world);
            }
        }
    } else if (kind == QLatin1String("reorder")) {
        if (insert.contains(QStringLiteral("node")))
            m_canvas->moveListItem(insert.value(QStringLiteral("node")).toString(), insert.value(QStringLiteral("port")).toString(),
                                   m_reorder.value(QStringLiteral("item")).toInt(), insert.value(QStringLiteral("item")).toInt());
        m_reorder.clear();
    } else if (kind == QLatin1String("marquee")) {
        const QPointF a = toWorld({qMin(m_pressAt.x(), screen.x()), qMin(m_pressAt.y(), screen.y())});
        const QPointF b = toWorld({qMax(m_pressAt.x(), screen.x()), qMax(m_pressAt.y(), screen.y())});
        const QString mode = has(modifiers, Qt::ShiftModifier)   ? QStringLiteral("add")
                           : has(modifiers, Qt::AltModifier)     ? QStringLiteral("subtract")
                                                                 : QStringLiteral("replace");
        m_canvas->select(m_travelled ? m_canvas->nodesIn(QRectF(a.x(), a.y(), b.x() - a.x(), b.y() - a.y()))
                                     : QStringList(),
                         mode);
    }
    // A click on empty canvas that was over a wire or a tag selects the link, with no key held (a key adds or subtracts nodes).
    if ((kind == QLatin1String("pan") || kind == QLatin1String("marquee")) && !m_travelled && !m_pressedLink.isEmpty()
        && !m_spaceHeld && !has(modifiers, Qt::ShiftModifier) && !has(modifiers, Qt::AltModifier) && !has(modifiers, Qt::ControlModifier))
        m_canvas->selectLinks(m_pressedLink);
    m_pressedLink.clear();
    emit finished(kind);
}

void CanvasGesture::doubleClick(const QPointF &screen, const QPointF &world, int button, qreal portTolerance) {
    Q_UNUSED(screen)
    if (button != Qt::LeftButton)
        return;
    // A double click on a corner returns the node to auto-size.
    const QVariantMap corner = cornerAt(world);
    if (corner.contains(QStringLiteral("node"))) {
        m_canvas->endResize();
        m_canvas->autoSize(corner.value(QStringLiteral("node")).toString());
        return;
    }
    // On a group's port (its card's, or an exposed mark inside): rename it on the face (#72).
    const QVariantMap port = portAt(world, portTolerance);
    const bool onPort = port.contains(QStringLiteral("node"));
    if (onPort) {
        const QString node = port.value(QStringLiteral("node")).toString();
        const QString name = port.value(QStringLiteral("port")).toString();
        const bool output = port.value(QStringLiteral("output")).toBool();
        if (m_canvas->groups()->portToRename(node, name, output).value(QStringLiteral("name")).isValid()) {
            m_canvas->endLinkDrag();
            emit m_canvas->portRenameRequested(node, name, output);
            return;
        }
    }
    const QString hit = m_canvas->nodeAt(world.x(), world.y());
    const bool belowTitle = !hit.isEmpty() && world.y() > m_canvas->position(hit).y() + m_canvas->headerHeight();
    // On a node's title: rename it (#55).
    if (!hit.isEmpty() && !onPort && !belowTitle) {
        m_canvas->endMove();
        emit m_canvas->nodeRenameRequested(hit);
        return;
    }
    // A double click on a group's body enters it (5.2); its title stays for renaming.
    if (!hit.isEmpty() && m_canvas->isGroup(hit) && !onPort && belowTitle) {
        m_canvas->endMove();
        m_canvas->groups()->enterGroup(hit);
        return;
    }
    // On a Frame's title: rename it.
    const QString frame = hit.isEmpty() ? m_canvas->frameAt(world.x(), world.y(), m_frameBand) : QString();
    if (!frame.isEmpty()) {
        m_canvas->endMove();
        emit m_canvas->frameRenameRequested(frame);
        return;
    }
    // A double click on a picture opens it large (#62, #73): a Compare Images node's own viewer, a
    // Crop's crop window, a mask node's editor, a Paint node's window, any other node's large view.
    if (!hit.isEmpty() && !onPort) {
        if (m_canvas->isCompare(hit) && m_canvas->compareResult(hit).value(QStringLiteral("a")).isValid()) {
            emit viewerRequested(QStringLiteral("compare"), hit);
            return;
        }
        if (m_canvas->pictureAt(hit, world.x(), world.y())) {
            emit viewerRequested(m_canvas->pictureViewer(hit), hit);
            return;
        }
        // On a text result's excerpt: the text window, read-only, on the whole result (#715).
        if (m_canvas->textResultAt(hit, world.x(), world.y())) {
            emit viewerRequested(QStringLiteral("text"), hit);
            return;
        }
    }
    if (hit.isEmpty() && !onPort)
        emit searchRequested(world);
}
