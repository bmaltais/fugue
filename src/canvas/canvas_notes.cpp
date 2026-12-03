// Notes: the comments of `layout.comments` as Markdown (note_markdown.h), their selection, editing and links. The model side of
// docs/canvas-look.md 10's note; the drawing is FugueCanvas.qml's.

#include "canvas/canvas_model.h"
#include "canvas/input_links.h"
#include "canvas/note_markdown.h"

#include <QDesktopServices>
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>

#include <algorithm>
#include <cmath>

using namespace fugue;

namespace {

qsizetype indexOfNote(const QJsonArray &comments, const QString &id) {
    for (qsizetype i = 0; i < comments.size(); ++i)
        if (comments.at(i).toObject().value("id").toString() == id)
            return i;
    return -1;
}

QVariantMap linkMap(const NoteLink &link) {
    static const QStringList kinds{QStringLiteral("web"), QStringLiteral("node"), QStringLiteral("frame")};
    return {{"href", link.href}, {"text", link.text}, {"kind", kinds.at(int(link.kind))}, {"target", link.target}};
}

} // namespace

QVariantMap CanvasModel::renderNote(const QString &text, const QVariantMap &style) const {
    NoteStyle look;
    look.textPx = std::max(1, style.value("textPx", 12).toInt());
    if (const QString mono = style.value("mono").toString(); !mono.isEmpty())
        look.monoFamily = mono;
    look.strong = QColor(style.value("strong").toString());
    look.link = QColor(style.value("link").toString());
    // The folder pictures come from: the open workflow's, or the one the caller names (a template's detail shows its own how-to-use).
    look.baseDir = style.contains("folder") ? style.value("folder").toString() : m_noteFolder ? m_noteFolder() : QString();
    look.maxImageWidth = std::max(1, style.value("imageWidth", 232).toInt());
    look.focusedLink = style.value("focusedLink", -1).toInt();
    look.focusBackground = QColor(style.value("focus").toString());
    const RenderedNote note = fugue::renderNote(text, look);
    QVariantList links;
    for (const NoteLink &link : note.links)
        links.append(linkMap(link));
    return {{"html", note.html}, {"links", links}};
}

QString CanvasModel::noteText(const QString &id) const {
    const QJsonArray comments = m_document.layout.value("comments").toArray();
    const qsizetype at = indexOfNote(comments, id);
    return at < 0 ? QString() : comments.at(at).toObject().value("text").toString();
}

bool CanvasModel::hasNote(const QString &id) const {
    return !id.isEmpty() && indexOfNote(m_document.layout.value("comments").toArray(), id) >= 0;
}

QStringList CanvasModel::noteIds() const {
    QStringList ids;
    for (const QJsonValue &comment : m_document.layout.value("comments").toArray())
        ids << comment.toObject().value("id").toString();
    return ids;
}

void CanvasModel::setSelectedNote(const QString &id) {
    if (m_selectedNote == id && m_noteLink == -1)
        return;
    m_selectedNote = id;
    m_noteLink = -1;
    emit noteSelectionChanged();
}

void CanvasModel::checkNoteSelection() {
    if (!m_selectedNote.isEmpty() && !hasNote(m_selectedNote))
        setSelectedNote({});
}

QString CanvasModel::addNote(qreal x, qreal y) {
    Document document = scopeDocument();
    QJsonArray comments = document.layout.value("comments").toArray();
    QSet<QString> taken;
    for (const QJsonValue &comment : comments)
        taken.insert(comment.toObject().value("id").toString());
    QString id;
    for (int n = 1; id.isEmpty() || taken.contains(id); ++n)
        id = QStringLiteral("c%1").arg(n);
    comments.append(QJsonObject{{"id", id},
                                {"text", QString()},
                                {"pos", QJsonArray{qRound64(x), qRound64(y)}},
                                {"size", QJsonArray{qRound64(58 * unit()), 0}}});
    document.layout.insert("comments", comments);
    document.present.layout = true;
    commit(document, tr("Add note"));
    selectNote(id);
    return id;
}

void CanvasModel::selectNote(const QString &id) {
    if (!hasNote(id))
        return;
    m_keepNote = true;
    select({}, QStringLiteral("replace"));
    m_keepNote = false;
    setSelectedNote(id);
}

void CanvasModel::stepNote(int by) {
    const QJsonArray comments = m_document.layout.value("comments").toArray();
    if (comments.isEmpty() || by == 0)
        return;
    const qsizetype now = indexOfNote(comments, m_selectedNote);
    const qsizetype count = comments.size();
    const qsizetype to = now < 0 ? (by > 0 ? 0 : count - 1) : (now + (by > 0 ? 1 : -1) + count) % count;
    const QJsonObject note = comments.at(to).toObject();
    selectNote(note.value("id").toString());
    if (const auto pos = canvas_detail::point(note.value("pos"))) {
        const qreal width = note.value("size").toArray().at(0).toDouble();
        moveView(pos->x() + (width > 0 ? width : 58 * unit()) / 2, pos->y() + 6 * unit(), view().value("zoom", 1).toReal());
    }
}

void CanvasModel::moveNote(const QString &id, qreal x, qreal y) {
    Document document = scopeDocument();
    QJsonArray comments = document.layout.value("comments").toArray();
    const qsizetype at = indexOfNote(comments, id);
    if (at < 0)
        return;
    QJsonObject note = comments.at(at).toObject();
    note.insert("pos", QJsonArray{qRound64(x), qRound64(y)});
    comments.replace(at, note);
    document.layout.insert("comments", comments);
    commit(document, tr("Move note"));
}

void CanvasModel::deleteNote(const QString &id) {
    Document document = scopeDocument();
    QJsonArray comments = document.layout.value("comments").toArray();
    const qsizetype at = indexOfNote(comments, id);
    if (at < 0)
        return;
    endNoteEdit();
    comments.removeAt(at);
    if (comments.isEmpty())
        document.layout.remove("comments");
    else
        document.layout.insert("comments", comments);
    commit(document, tr("Delete note"));
    checkNoteSelection();
}

void CanvasModel::typeNote(const QString &id, const QString &text) {
    if (!hasNote(id))
        return;
    if (m_noteSession != id) {
        endNoteEdit();
        beginEdit();
        m_noteSession = id;
    }
    Document document = scopeDocument();
    QJsonArray comments = document.layout.value("comments").toArray();
    const qsizetype at = indexOfNote(comments, id);
    QJsonObject note = comments.at(at).toObject();
    if (note.value("text").toString() == text)
        return;
    note.insert("text", text);
    comments.replace(at, note);
    document.layout.insert("comments", comments);
    m_noteWriting = true;
    commit(document, tr("Edit note"));
    m_noteWriting = false;
}

void CanvasModel::endNoteEdit() {
    if (m_noteSession.isEmpty())
        return;
    m_noteSession.clear();
    endEdit(tr("Edit note"));
}

QVariantMap CanvasModel::noteLinkInfo(const QString &href) const {
    NoteLink link;
    if (!classifyNoteLink(href, link))
        return {};
    QVariantMap info = linkMap(link);
    info.insert("address", link.href);
    switch (link.kind) {
    case NoteLink::Kind::Web:
        info.insert("exists", true);
        info.insert("tip", tr("Open %1 in the browser").arg(link.href));
        break;
    case NoteLink::Kind::Node: {
        const bool exists = rowOf(link.target) >= 0;
        info.insert("exists", exists);
        info.insert("tip", exists ? tr("Go to %1").arg(nodeTitle(link.target)) : tr("No node %1 here").arg(link.target));
        break;
    }
    case NoteLink::Kind::Frame: {
        QString title;
        bool exists = false;
        for (const QJsonValue &frame : m_document.layout.value("frames").toArray())
            if (frame.toObject().value("id").toString() == link.target) {
                exists = true;
                title = frame.toObject().value("title").toString();
            }
        info.insert("exists", exists);
        info.insert("tip", exists ? tr("Go to %1").arg(title.isEmpty() ? link.target : title) : tr("No Frame %1 here").arg(link.target));
        break;
    }
    }
    return info;
}

bool CanvasModel::followNoteLink(const QString &href) {
    NoteLink link;
    if (!classifyNoteLink(href, link))
        return false;
    switch (link.kind) {
    case NoteLink::Kind::Web:
        if (m_openUrl)
            m_openUrl(QUrl(link.href));
        else
            QDesktopServices::openUrl(QUrl(link.href));
        return true;
    case NoteLink::Kind::Node:
        if (rowOf(link.target) < 0)
            return false;
        reveal(link.target);
        return true;
    case NoteLink::Kind::Frame:
        for (const QJsonValue &value : m_document.layout.value("frames").toArray()) {
            const QJsonObject frame = value.toObject();
            if (frame.value("id").toString() != link.target)
                continue;
            QStringList members;
            for (const QJsonValue &node : frame.value("nodes").toArray())
                if (rowOf(node.toString()) >= 0)
                    members << node.toString();
            select(members, QStringLiteral("replace"));
            const QJsonArray rect = frame.value("rect").toArray();
            if (rect.size() == 4)
                moveView(rect[0].toDouble() + rect[2].toDouble() / 2, rect[1].toDouble() + rect[3].toDouble() / 2,
                         view().value("zoom", 1).toReal());
            return true;
        }
        return false;
    }
    return false;
}

bool CanvasModel::stepNoteLink(int by) {
    if (m_selectedNote.isEmpty())
        return false;
    const QVariantList links = renderNote(noteText(m_selectedNote), {}).value("links").toList();
    if (links.isEmpty())
        return false;
    const int count = int(links.size());
    m_noteLink = m_noteLink < 0 ? (by > 0 ? 0 : count - 1) : (m_noteLink + (by > 0 ? 1 : -1) + count) % count;
    emit noteSelectionChanged();
    return true;
}

void CanvasModel::activateNote() {
    if (m_selectedNote.isEmpty())
        return;
    const QVariantList links = renderNote(noteText(m_selectedNote), {}).value("links").toList();
    if (m_noteLink >= 0 && m_noteLink < links.size())
        followNoteLink(links.at(m_noteLink).toMap().value("href").toString());
    else
        emit noteEditRequested(m_selectedNote);
}
