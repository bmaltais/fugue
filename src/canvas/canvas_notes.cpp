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
    return {{"href", link.href}, {"text", link.text}, {"kind", kinds.at(int(link.kind))}, {"target", link.target}, {"address", link.address}};
}

QString colorKey(const QColor &color) { return color.isValid() ? color.name(QColor::HexArgb) : QString(); }

// What a drawing depends on, as one key: the look, the folder the pictures come from, and the text as far as it is drawn (a note is cut at
// noteTextLimit, so the text past a few characters more does not change it).
QString renderKey(const QString &text, const NoteStyle &look) {
    return QStringList{QString::number(look.textPx), look.monoFamily, colorKey(look.strong), colorKey(look.link), look.baseDir,
                       QString::number(look.maxImageWidth), QString::number(look.focusedLink), colorKey(look.focusBackground),
                       look.graphLinks ? QStringLiteral("g") : QStringLiteral("-"), QString::number(look.pixelBudget), text.left(noteTextLimit + 64)}
        .join(QChar(0x1f));
}

} // namespace

void CanvasModel::ensureNoteIds(fugue::Document &document) {
    QJsonArray comments = document.layout.value("comments").toArray();
    if (comments.isEmpty())
        return;
    QSet<QString> taken;
    QList<qsizetype> unnamed; // a comment with no id, or an id an earlier one has: it gets its own
    for (qsizetype i = 0; i < comments.size(); ++i) {
        const QString id = comments.at(i).toObject().value("id").toString();
        if (id.isEmpty() || taken.contains(id))
            unnamed << i;
        else
            taken.insert(id);
    }
    if (unnamed.isEmpty())
        return;
    int n = 0;
    for (const qsizetype i : unnamed) {
        QString id;
        do
            id = QStringLiteral("c%1").arg(++n);
        while (taken.contains(id));
        taken.insert(id);
        QJsonObject comment = comments.at(i).toObject();
        comment.insert("id", id);
        comments.replace(i, comment);
    }
    document.layout.insert("comments", comments);
}

qint64 CanvasModel::noteImagePixels() const {
    qint64 total = 0;
    for (auto it = m_notePixels.cbegin(); it != m_notePixels.cend(); ++it)
        total += it.value();
    return total;
}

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
    look.graphLinks = style.value("graphLinks", true).toBool();
    // The pixels this note's pictures may hold: its own share, less what the other notes of the workflow hold already (a note that is gone holds
    // none: its entry is dropped here, whichever way it went, a delete, an undo, a level loaded). And the decoder's pixels of the workflow.
    const QString noteId = style.value("noteId").toString();
    bool inWorkflow = false;
    if (!noteId.isEmpty()) {
        look.sourcePixelsLeft = &m_notePictureSource;
        const QStringList ids = noteIds();
        const QSet<QString> present(ids.cbegin(), ids.cend());
        inWorkflow = present.contains(noteId);
        qint64 others = 0;
        for (auto it = m_notePixels.begin(); it != m_notePixels.end();) {
            if (!present.contains(it.key()))
                it = m_notePixels.erase(it);
            else {
                if (it.key() != noteId)
                    others += it.value();
                ++it;
            }
        }
        look.pixelBudget = std::clamp<qint64>(noteImagePixelsPerDocument - others, 0, noteImagePixelsPerNote);
    }
    // The drawing is asked for again on every selection, focus change and key, and reads the picture files: asked twice, it is made once, as
    // long as the files it looked at (a picture it showed, or a name that had none) are as they were.
    const QString key = renderKey(text, look);
    if (const NoteRender *known = m_noteRenders.object(key); known && pictureStatesCurrent(known->pictures)) {
        if (inWorkflow)
            m_notePixels.insert(noteId, known->pixels);
        return known->drawn;
    }
    const RenderedNote note = fugue::renderNote(text, look);
    QVariantList links;
    for (const NoteLink &link : note.links)
        links.append(linkMap(link));
    const QVariantMap drawn{{"html", note.html}, {"links", links}, {"truncated", note.truncated}};
    m_noteRenders.insert(key, new NoteRender{drawn, note.pictures, note.imagePixels}, 1 + int(note.html.size() / 65536));
    if (inWorkflow)
        m_notePixels.insert(noteId, note.imagePixels);
    return drawn;
}

// The links of a note's text, for the keys: they do not depend on the look or the pictures, so a note's are made once.
QVariantList CanvasModel::noteLinks(const QString &text) const {
    const QString key = text.left(noteTextLimit + 64);
    if (const QVariantList *known = m_noteLinkLists.object(key))
        return *known;
    QVariantList links;
    for (const NoteLink &link : fugue::renderNote(text, NoteStyle{}).links)
        links.append(linkMap(link));
    m_noteLinkLists.insert(key, new QVariantList(links));
    return links;
}

bool CanvasModel::noteHasLinks() const {
    return !m_selectedNote.isEmpty() && !noteLinks(noteText(m_selectedNote)).isEmpty();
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

void CanvasModel::setNoteHeight(const QString &id, qreal height) {
    if (height > 0)
        m_noteHeights.insert(id, height);
}

QRectF CanvasModel::noteRect(const QString &id) const {
    const QJsonArray comments = m_document.layout.value("comments").toArray();
    const qsizetype at = indexOfNote(comments, id);
    if (at < 0)
        return {};
    const QJsonObject note = comments.at(at).toObject();
    const auto pos = canvas_detail::point(note.value("pos"));
    if (!pos)
        return {};
    const qreal width = note.value("size").toArray().at(0).toDouble();
    return QRectF(*pos, QSizeF(std::max(20 * unit(), width > 0 ? width : 58 * unit()), m_noteHeights.value(id, 6 * unit())));
}

QStringList CanvasModel::notesIn(const QRectF &area) const {
    QStringList ids;
    for (const QString &id : noteIds())
        if (const QRectF rect = noteRect(id); rect.isValid() && area.contains(rect.center()))
            ids << id;
    return ids;
}

void CanvasModel::deleteNote(const QString &id) {
    Document document = scopeDocument();
    QJsonArray comments = document.layout.value("comments").toArray();
    const qsizetype at = indexOfNote(comments, id);
    if (at < 0)
        return;
    endNoteEdit();
    m_notePixels.remove(id);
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
    switch (link.kind) {
    case NoteLink::Kind::Web:
        info.insert("exists", true);
        info.insert("tip", tr("Open %1 in the browser").arg(link.address));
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

bool CanvasModel::followNoteLink(const QString &href, bool graphLinks) {
    NoteLink link;
    if (!classifyNoteLink(href, link) || (!graphLinks && link.kind != NoteLink::Kind::Web))
        return false;
    switch (link.kind) {
    case NoteLink::Kind::Web: {
        // The address the person was shown, not the text the note wrote.
        const QUrl url = QUrl::fromEncoded(link.address.toLatin1(), QUrl::StrictMode);
        if (m_openUrl)
            m_openUrl(url);
        else
            QDesktopServices::openUrl(url);
        return true;
    }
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
    const QVariantList links = noteLinks(noteText(m_selectedNote));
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
    const QVariantList links = noteLinks(noteText(m_selectedNote));
    if (m_noteLink >= 0 && m_noteLink < links.size())
        followNoteLink(links.at(m_noteLink).toMap().value("href").toString());
    else
        emit noteEditRequested(m_selectedNote);
}
