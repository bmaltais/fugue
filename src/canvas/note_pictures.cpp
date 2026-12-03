#include "canvas/note_pictures.h"

#include <QBuffer>
#include <QCache>
#include <QDateTime>
#include <QFile>
#include <QImage>
#include <QImageReader>
#include <QMutex>
#include <QMutexLocker>

#include <algorithm>
#include <atomic>
#include <cmath>

namespace fugue {
namespace {

constexpr qint64 entryOverhead = 256; // what an entry costs beside its bytes, so a refused file is not free either

struct Cache {
    QMutex mutex;
    QCache<QString, NotePicture> entries{int(notePictureCacheBytes)};
    std::atomic<int> decodes{0};
};

Cache &cache() {
    static Cache instance;
    return instance;
}

// The size a picture is held at: twice the size it is drawn at (a sharper screen has pixels to use), never more than the file has, and no
// more than a picture may cost.
QSize heldSizeOf(const QSize &source, const QSizeF &drawn) {
    QSizeF held = drawn * 2;
    if (held.width() > source.width())
        held = QSizeF(source);
    if (held.width() * held.height() > noteImagePixelsPerPicture)
        held *= std::sqrt(qreal(noteImagePixelsPerPicture) / (held.width() * held.height()));
    return QSize(std::max(1, qRound(held.width())), std::max(1, qRound(held.height())));
}

} // namespace

QSizeF noteDrawnSize(const QSize &source, int drawWidth) {
    if (source.isEmpty() || drawWidth < 1)
        return QSizeF(source);
    const qreal maxHeight = std::min<qreal>(2.0 * drawWidth, noteImageMaxHeight);
    const qreal scale = std::min({1.0, qreal(drawWidth) / source.width(), maxHeight / source.height()});
    return QSizeF(source) * scale;
}

NotePicture notePicture(const QString &path, int drawWidth, qint64 &sourcePixelsLeft, qint64 heldPixelsLeft) {
    // The file is opened once: its size and time, the key, come from that handle, and the bytes of a miss are read from it, so the entry is
    // for the file that was read whatever happens to the path afterwards.
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() > noteImageBytes)
        return {};
    const QString key = QStringList{path, QString::number(file.size()), QString::number(file.fileTime(QFileDevice::FileModificationTime).toMSecsSinceEpoch()),
                                    QString::number(drawWidth)}.join(QChar(0x1f));
    Cache &c = cache();
    {
        const QMutexLocker lock(&c.mutex);
        if (const NotePicture *known = c.entries.object(key))
            return *known;
    }

    const auto remember = [&](const NotePicture &picture) {
        const QMutexLocker lock(&c.mutex);
        c.entries.insert(key, new NotePicture(picture), int(std::min<qint64>(picture.png.size() + 2 * key.size() + entryOverhead, notePictureCacheBytes)));
        return picture;
    };

    QByteArray bytes = file.read(noteImageBytes + 1); // a file that grows is cut
    if (bytes.size() > noteImageBytes)
        return {};
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer);
    static const QList<QByteArray> formats{"png", "jpeg", "webp", "gif", "bmp"};
    if (!formats.contains(reader.format().toLower())) // what the bytes are, not what the name says
        return remember({});
    const QSize size = reader.size();
    if (!size.isValid() || size.isEmpty() || size.width() > noteImageSide || size.height() > noteImageSide)
        return remember({});
    const qint64 sourcePixels = qint64(size.width()) * size.height();
    if (sourcePixels > noteImageSourcePixels)
        return remember({});
    NotePicture picture;
    picture.drawn = noteDrawnSize(size, drawWidth);
    picture.held = heldSizeOf(size, picture.drawn);
    // Not remembered, whatever the answer: the budgets are the workflow's and the note's, not facts about the file.
    if (sourcePixels > sourcePixelsLeft || qint64(picture.held.width()) * picture.held.height() > heldPixelsLeft)
        return {};
    sourcePixelsLeft -= sourcePixels; // the decoder runs: that is the cost, whatever comes of it
    c.decodes.fetch_add(1);

    reader.setScaledSize(picture.held);
    reader.setAutoTransform(false);
    QImage image = reader.read();
    if (image.isNull())
        return remember({});
    if (image.size() != picture.held) // a format whose decoder cannot scale as it reads
        image = image.scaled(picture.held, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    QBuffer out(&picture.png);
    out.open(QIODevice::WriteOnly);
    if (!image.save(&out, "PNG"))
        return remember({});
    return remember(picture);
}

int notePictureDecodes() { return cache().decodes.load(); }

qint64 notePictureCacheCost() {
    const QMutexLocker lock(&cache().mutex);
    return cache().entries.totalCost();
}

void clearNotePictureCache() {
    const QMutexLocker lock(&cache().mutex);
    cache().entries.clear();
}

void setNotePictureCacheLimit(qint64 bytes) {
    const QMutexLocker lock(&cache().mutex);
    cache().entries.setMaxCost(int(std::min<qint64>(bytes, notePictureCacheBytes)));
}

} // namespace fugue
