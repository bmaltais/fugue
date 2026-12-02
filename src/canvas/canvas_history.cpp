#include "canvas/canvas_history.h"

#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QImageReader>
#include <QRegularExpression>
#include <QUrl>
#include <QVariantMap>

#include <algorithm>

#include "canvas/canvas_choices.h"
#include "engine/atomic_file.h"
#include "engine/canvas_diff.h"
#include "engine/canvas_package.h"
#include "engine/canvas_psd.h"
#include "engine/paint_file.h"
#include "engine/psd_file.h"

namespace fugue {

using canvas::CanvasStore;

namespace {

QString shortOf(const QString &revision) { return revision.mid(QStringLiteral("sha256:").size(), 8); }

// The one place a revision is named for a person (#228, the cohesion audit's C2): the strip's chips, the picture's label,
// History's rows and the menus all read `name` and `tag` from here. Head is capitalized as a name (D3).
QVariantMap revisionRow(const QString &id, const QString &time, const QString &producer, const QString &kind, bool onHead) {
    const QString hash = shortOf(id);
    const QString name = kind == QLatin1String("head") ? QObject::tr("Head")
                       : kind == QLatin1String("candidate") ? QObject::tr("Candidate %1").arg(hash)
                       : kind == QLatin1String("dropped") ? QObject::tr("Dropped %1").arg(hash) : hash;
    const QString tag = kind == QLatin1String("head") ? QObject::tr("Head")
                      : kind == QLatin1String("candidate") ? QObject::tr("Candidate")
                      : kind == QLatin1String("dropped") ? QObject::tr("Dropped") : QString();
    return QVariantMap{{"id", id}, {"short", hash}, {"time", time}, {"producer", producer}, {"kind", kind}, {"onHead", onHead},
                       {"name", name}, {"tag", tag}};
}

QString rectText(const mask::IRect &rect) { return QStringLiteral("%1, %2 · %3 × %4").arg(rect.x).arg(rect.y).arg(rect.width).arg(rect.height); }

QString describe(const canvas::LayerDiff &layer) {
    QString line;
    switch (layer.change) {
    case canvas::LayerChange::Added: line = QObject::tr("Layer %1 added").arg(layer.name); break;
    case canvas::LayerChange::Removed: line = QObject::tr("Layer %1 removed").arg(layer.name); break;
    case canvas::LayerChange::Changed: line = QObject::tr("Layer %1 changed").arg(layer.name); break;
    }
    if (layer.tilesChanged > 0)
        line += QStringLiteral(": ") + QObject::tr("%n tiles in %1", nullptr, layer.tilesChanged).arg(rectText(layer.bounds));
    if (!layer.properties.isEmpty())
        line += QStringLiteral(" (%1)").arg(layer.properties.join(QStringLiteral(", ")));
    return line;
}

} // namespace

CanvasStore CanvasHistory::store() const { return m_root.isEmpty() ? CanvasStore::forSession() : CanvasStore(m_root); }

void CanvasHistory::setStoreRoot(const QString &root) {
    if (root == m_root)
        return;
    m_root = root;
    emit storeChanged();
    reload();
}

void CanvasHistory::setCanvasId(const QString &id) {
    if (id == m_canvas)
        return;
    m_canvas = id;
    emit canvasChanged();
    reload();
}

QVariantList CanvasHistory::canvases() const { return canvasRows(store()); }

QString CanvasHistory::kindB() const {
    for (const QVariant &row : m_revisions)
        if (row.toMap().value("id").toString() == m_b)
            return row.toMap().value("kind").toString();
    return {};
}

QString CanvasHistory::exportName() const {
    if (m_b.isEmpty())
        return {};
    const Result<canvas::CanvasInfo> info = store().info(m_canvas);
    const QString name = info ? info->name.trimmed() : QString();
    QString safe = name;
    safe.replace(QRegularExpression(QStringLiteral("[/\\\\:*?\"<>|]")), QStringLiteral("_"));
    return (safe.isEmpty() ? m_canvas : safe) + QLatin1Char('-') + shortOf(m_b) + QStringLiteral(".png");
}

bool CanvasHistory::exportPicture(const QString &target) {
    if (m_b.isEmpty())
        return false;
    QString path = target.startsWith(QStringLiteral("file:")) ? QUrl(target).toLocalFile() : target;
    if (path.isEmpty())
        return false;
    // By the extension, as `fugue canvas export` does; anything else is a PNG.
    QString suffix = QFileInfo(path).suffix().toLower();
    if (suffix == QLatin1String("jpeg"))
        suffix = QStringLiteral("jpg");
    if (suffix != QLatin1String("ora") && suffix != QLatin1String("psd") && suffix != QLatin1String("jpg") && suffix != QLatin1String("webp") && suffix != QLatin1String("png")) {
        path += QStringLiteral(".png");
        suffix = QStringLiteral("png");
    }
    if (!m_error.isEmpty()) {
        m_error.clear();
        emit errorChanged();
    }
    const Result<mask::PaintDocument> document = store().load(m_canvas, m_b);
    if (!document) {
        fail(document.errors());
        return false;
    }
    // The same flatten the viewer's picture is made with.
    Result<QByteArray> psdBytes = QByteArray();
    QStringList left; // what a Photoshop file could not keep: said in the notice, never silent
    if (suffix == QLatin1String("psd")) {
        canvas::PictureExport asPsd;
        asPsd.format = QStringLiteral("psd");
        const Result<canvas::ExportedPicture> psd = canvas::exportRevisionAsPsd(store(), m_canvas, m_b, asPsd); // groups stay groups
        psdBytes = psd ? Result<QByteArray>(psd->bytes) : Result<QByteArray>(psd.errors());
        if (psd)
            left = psd->notes;
    }
    const Result<QByteArray> bytes = suffix == QLatin1String("psd") ? psdBytes
                                   : suffix == QLatin1String("ora") ? mask::paintToOra(document.value())
                                   : suffix == QLatin1String("png") ? document->flattenToPng() : document->flattenToPicture(suffix);
    if (!bytes) {
        fail(bytes.errors());
        return false;
    }
    const Errors written = createFile(path, bytes.value(), tr("the picture of revision %1").arg(shortOf(m_b)));
    if (hasErrors(written)) {
        fail(written);
        return false;
    }
    m_notice = tr("Saved %1").arg(QFileInfo(path).fileName());
    if (!left.isEmpty())
        m_notice += QLatin1Char(' ') + left.join(QLatin1Char(' '));
    emit noticeChanged();
    return true;
}

void CanvasHistory::showNotice(const QString &text) {
    m_notice = text;
    emit noticeChanged();
}

void CanvasHistory::showError(const QString &text) {
    m_error = text;
    emit errorChanged();
}

bool CanvasHistory::renameCanvas(const QString &name) {
    const Result<canvas::CanvasInfo> done = store().rename(m_canvas, name);
    if (!done) {
        fail(done.errors());
        return false;
    }
    emit storeChanged();
    emit compareChanged(); // the export name follows the canvas's
    return true;
}

bool CanvasHistory::duplicateCanvas(const QString &name) {
    const Result<canvas::CanvasInfo> done = store().duplicate(m_canvas, name);
    if (!done) {
        fail(done.errors());
        return false;
    }
    useCanvas(done->id);
    return true;
}

bool CanvasHistory::deleteCanvas() {
    const QString gone = m_canvas;
    const Result<QString> done = store().remove(gone);
    if (!done) {
        fail(done.errors());
        return false;
    }
    QString next;
    for (const QVariant &row : canvasRows(store()))
        if (row.toMap().value("id").toString() != gone) {
            next = row.toMap().value("id").toString();
            break;
        }
    useCanvas(next);
    return true;
}

void CanvasHistory::fail(const Errors &errors) {
    QString text;
    for (const Error &error : errors)
        if (error.severity == Error::Severity::Error) {
            text = error.hint.isEmpty() ? error.message : error.message + QLatin1Char(' ') + error.hint;
            break;
        }
    m_error = text;
    emit errorChanged();
}

void CanvasHistory::clearCompare() {
    m_a.clear();
    m_b.clear();
    m_sourceA = m_sourceB = m_difference = QUrl();
    m_sizeA = m_sizeB = QSize();
    m_summary.clear();
    emit compareChanged();
    emit differenceChanged();
}

void CanvasHistory::reload() {
    if (!m_error.isEmpty()) {
        m_error.clear();
        emit errorChanged();
    }
    m_revisions.clear();
    m_head.clear();
    if (m_canvas.isEmpty()) {
        emit revisionsChanged();
        clearCompare();
        return;
    }
    const CanvasStore s = store();
    const Result<canvas::CanvasInfo> info = s.info(m_canvas);
    if (!info) {
        fail(info.errors());
        emit revisionsChanged();
        clearCompare();
        return;
    }
    m_head = info->head;
    const Result<std::vector<canvas::Candidate>> candidates = s.candidates(m_canvas, true);
    if (!candidates) {
        fail(candidates.errors());
    } else {
        for (const canvas::Candidate &candidate : candidates.value()) {
            const QString kind = candidate.dropped ? QStringLiteral("dropped") : QStringLiteral("candidate");
            m_revisions.append(revisionRow(candidate.revision.id, candidate.revision.time, candidate.revision.producer, kind, candidate.onHead));
        }
    }
    const Result<std::vector<canvas::Revision>> history = info->head.isEmpty() ? Result<std::vector<canvas::Revision>>(std::vector<canvas::Revision>{})
                                                                              : s.log(m_canvas, QStringLiteral("head"), 500);
    if (!history) {
        fail(history.errors());
    } else {
        for (const canvas::Revision &revision : history.value())
            m_revisions.append(revisionRow(revision.id, revision.time, revision.producer,
                                           revision.id == m_head ? QStringLiteral("head") : QStringLiteral("history"), false));
    }
    emit revisionsChanged();
    // Keep the comparison when both of its revisions are still there, else start from the head.
    const auto known = [this](const QString &id) {
        return std::any_of(m_revisions.begin(), m_revisions.end(), [&id](const QVariant &row) { return row.toMap().value("id").toString() == id; });
    };
    if (!m_a.isEmpty() && !m_b.isEmpty() && known(m_a) && known(m_b))
        compare(m_a, m_b);
    else if (!m_head.isEmpty())
        select(m_head);
    else
        clearCompare();
}

Result<mask::MaskPaint> CanvasHistory::tilePixels(const CanvasStore &s, const QString &hash, int width, int height, int channels) {
    if (const mask::MaskPaint *known = m_tiles.object(hash))
        return *known;
    Result<mask::MaskPaint> tile = s.tilePixels(hash, width, height, channels);
    if (tile)
        m_tiles.insert(hash, new mask::MaskPaint(tile.value()), std::max<qsizetype>(1, qsizetype(width) * height * channels / 1024));
    return tile;
}

Result<mask::PaintDocument> CanvasHistory::loadDocument(const QString &revision) {
    const CanvasStore s = store();
    const Result<canvas::Revision> found = s.revision(m_canvas, revision);
    if (!found)
        return Result<mask::PaintDocument>(found.errors());
    const Result<canvas::Tree> tree = s.tree(found->tree);
    if (!tree)
        return Result<mask::PaintDocument>(tree.errors());
    return canvas::documentOf(tree.value(), [&](const QString &hash, int width, int height, int channels) { return tilePixels(s, hash, width, height, channels); });
}

QString CanvasHistory::picturePath(const QString &revision) const {
    return m_folder.filePath(revision.mid(QStringLiteral("sha256:").size()) + QStringLiteral(".png"));
}

bool CanvasHistory::picture(const QString &revision, QUrl *url, QSize *size) {
    const QString path = picturePath(revision);
    *url = QUrl::fromLocalFile(path);
    m_pictures.removeOne(revision);
    m_pictures.append(revision);
    // Made before: its size is in the file's header, and the revision is not decoded again.
    if (const QSize made = QImageReader(path).size(); made.isValid()) {
        *size = made;
        return true;
    }
    const Result<mask::PaintDocument> document = loadDocument(revision);
    if (!document) {
        fail(document.errors());
        return false;
    }
    *size = QSize(document->width(), document->height());
    // A picture for this view alone, in its own folder, so not compressed: level 6 took 0.17 s on 1080 × 993, level 1 0.07 s.
    const Result<QByteArray> png = document->flatten().toPng(0);
    if (!png) {
        fail(png.errors());
        return false;
    }
    QFile file(path);
    if (!m_folder.isValid() || !file.open(QIODevice::WriteOnly) || file.write(png.value()) != png->size()) {
        file.remove(); // a cut-short file has a whole header, so the next call would take it for made
        fail({makeError(QStringLiteral("io_error"), tr("The picture of revision %1 could not be written.").arg(shortOf(revision)))});
        return false;
    }
    // At 4 MB a picture, the folder (in /tmp, memory on most systems) keeps the latest few and what is shown; one dropped is
    // made again from the decoded tiles in about 0.06 s.
    constexpr qsizetype kept = 8;
    for (qsizetype i = 0; m_pictures.size() > kept && i < m_pictures.size();) {
        const QString &old = m_pictures.at(i);
        if (old == revision || old == m_a || old == m_b || old == m_head) {
            ++i;
            continue;
        }
        QFile::remove(picturePath(old));
        m_pictures.removeAt(i);
    }
    return true;
}

void CanvasHistory::select(const QString &revision) {
    const Result<canvas::Revision> found = store().revision(m_canvas, revision);
    if (!found) {
        fail(found.errors());
        return;
    }
    // A candidate (or a dropped one) is compared with the head it would change, as the Canvas view does; any other
    // revision with its parent. One meaning of Compare in every window (the cohesion audit's D1).
    for (const QVariant &row : m_revisions) {
        const QVariantMap map = row.toMap();
        const QString kind = map.value(QStringLiteral("kind")).toString();
        if (map.value(QStringLiteral("id")).toString() == revision && !m_head.isEmpty() && revision != m_head
            && (kind == QLatin1String("candidate") || kind == QLatin1String("dropped"))) {
            compare(m_head, revision);
            return;
        }
    }
    compare(found->parent.isEmpty() ? revision : found->parent, revision);
}

void CanvasHistory::setA(const QString &revision) { compare(revision, m_b.isEmpty() ? m_head : m_b); }

void CanvasHistory::compare(const QString &a, const QString &b) {
    const CanvasStore s = store();
    const Result<canvas::Revision> ra = s.revision(m_canvas, a), rb = s.revision(m_canvas, b);
    if (!ra || !rb) {
        fail(!ra ? ra.errors() : rb.errors());
        return;
    }
    const Result<canvas::Tree> ta = s.tree(ra->tree), tb = s.tree(rb->tree);
    if (!ta || !tb) {
        fail(!ta ? ta.errors() : tb.errors());
        return;
    }
    QUrl urlA, urlB;
    QSize sizeA, sizeB;
    if (!picture(a, &urlA, &sizeA) || !picture(b, &urlB, &sizeB))
        return;
    m_a = a;
    m_b = b;
    m_sourceA = urlA;
    m_sourceB = urlB;
    m_sizeA = sizeA;
    m_sizeB = sizeB;
    if (!m_notice.isEmpty()) {
        m_notice.clear();
        emit noticeChanged();
    }
    const bool differenceMoved = updateDifference();
    canvas::TreeDiff diff = canvas::diffTrees(ta.value(), tb.value());
    canvas::tightenBounds(&diff, ta.value(), tb.value(), [&](const QString &h, int w, int ht, int c) { return s.tilePixels(h, w, ht, c); });
    m_summary.clear();
    for (const canvas::LayerDiff &layer : diff.layers)
        m_summary << describe(layer);
    if (diff.sizeChanged)
        m_summary << tr("Size %1 × %2 to %3 × %4").arg(diff.widthA).arg(diff.heightA).arg(diff.widthB).arg(diff.heightB);
    if (diff.identical())
        m_summary << tr("No difference");
    emit compareChanged();
    if (differenceMoved)
        emit differenceChanged();
}

void CanvasHistory::setDifferenceWanted(bool wanted) {
    if (wanted == m_differenceWanted)
        return;
    m_differenceWanted = wanted;
    updateDifference();
    emit differenceChanged();
}

bool CanvasHistory::updateDifference() {
    const QUrl before = m_difference;
    m_difference = QUrl();
    // |A - B| as a picture of its own, when they are the same size (CompareView's difference mode); each pair once.
    if (m_differenceWanted && !m_a.isEmpty() && m_a != m_b && m_sizeA == m_sizeB) {
        const QString path = m_folder.filePath(QStringLiteral("diff-") + shortOf(m_a) + QLatin1Char('-') + shortOf(m_b) + QStringLiteral(".png"));
        if (QFile::exists(path)) {
            m_difference = QUrl::fromLocalFile(path);
        } else {
            QImage first(m_sourceA.toLocalFile()), second(m_sourceB.toLocalFile());
            if (!first.isNull() && first.size() == second.size()) {
                first = first.convertToFormat(QImage::Format_ARGB32);
                second = second.convertToFormat(QImage::Format_ARGB32);
                QImage out(first.size(), QImage::Format_ARGB32);
                for (int y = 0; y < out.height(); ++y) {
                    const QRgb *p = reinterpret_cast<const QRgb *>(first.constScanLine(y));
                    const QRgb *q = reinterpret_cast<const QRgb *>(second.constScanLine(y));
                    QRgb *o = reinterpret_cast<QRgb *>(out.scanLine(y));
                    for (int x = 0; x < out.width(); ++x)
                        o[x] = qRgba(qAbs(qRed(p[x]) - qRed(q[x])), qAbs(qGreen(p[x]) - qGreen(q[x])), qAbs(qBlue(p[x]) - qBlue(q[x])), 255);
                }
                if (out.save(path, "PNG"))
                    m_difference = QUrl::fromLocalFile(path);
            }
        }
    }
    return m_difference != before;
}

void CanvasHistory::useCanvas(const QString &id) {
    emit storeChanged();
    setCanvasId(id);
}

bool CanvasHistory::sharePackage(const QString &target, bool withHistory) {
    QString path = target.startsWith(QStringLiteral("file:")) ? QUrl(target).toLocalFile() : target;
    if (m_canvas.isEmpty() || path.isEmpty())
        return false;
    if (QFileInfo(path).suffix().compare(QLatin1String("fuguepack"), Qt::CaseInsensitive) != 0)
        path += QStringLiteral(".fuguepack");
    const Errors written = canvas::writeCanvasPackage(store(), m_canvas, withHistory ? canvas::SharedPart::History : canvas::SharedPart::Head, path);
    if (hasErrors(written)) {
        fail(written);
        return false;
    }
    m_notice = withHistory ? tr("Saved %1: the canvas with its history").arg(QFileInfo(path).fileName()) : tr("Saved %1: the canvas as it is now").arg(QFileInfo(path).fileName());
    emit noticeChanged();
    return true;
}

QString CanvasHistory::importPicture(const QString &path, const QString &name) {
    const QString file = path.startsWith(QStringLiteral("file:")) ? QUrl(path).toLocalFile() : path;
    if (canvas::isCanvasPackage(file)) {
        // A shared canvas (#249): a new canvas, whatever is here; its id is new when the package's is taken.
        canvas::CanvasStore into = store();
        const Result<canvas::CanvasImported> got = canvas::importCanvasPackage(file, into, name);
        if (!got) {
            QString text;
            for (const Error &error : got.errors())
                if (error.severity == Error::Severity::Error)
                    text += (text.isEmpty() ? QString() : QStringLiteral(" ")) + error.message;
            return text;
        }
        emit storeChanged();
        setCanvasId(got->info.id);
        QString line = got->part == canvas::SharedPart::History ? tr("Opened %1 with its history (%2 revisions)").arg(got->info.name).arg(got->revisions)
                                                                : tr("Opened %1").arg(got->info.name);
        if (got->renamedId)
            line += tr(". It came with an id you already have, so it is a new canvas and yours is untouched");
        m_notice = line;
        emit noticeChanged();
        return {};
    }
    CanvasChoices choices;
    choices.setStoreRoot(m_root);
    QString id;
    QStringList dropped;
    if (const QString why = choices.makeFromFile(path, name, &id, &dropped); !why.isEmpty())
        return why;
    emit storeChanged();
    setCanvasId(id);
    if (!dropped.isEmpty()) // a Photoshop file's layers Fugue could not keep: never silent
        showNotice(tr("Imported, with changes: %1").arg(dropped.join(QLatin1Char(' '))));
    return {};
}


} // namespace fugue
