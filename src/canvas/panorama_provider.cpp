#include "canvas/panorama_provider.h"

#include <QFileInfo>
#include <QImageReader>
#include <QMutexLocker>
#include <QUrl>

namespace fugue {

PanoramaImageProvider::PanoramaImageProvider() : QQuickImageProvider(QQuickImageProvider::Image, QQmlImageProviderBase::ForceAsynchronousImageLoading) {}

QImage PanoramaImageProvider::requestImage(const QString &id, QSize *size, const QSize &) {
    const qsizetype slash = id.indexOf(QLatin1Char('/'));
    const int widest = slash > 0 ? qBound(64, id.left(slash).toInt(), 16384) : 4096;
    const QString path = QLatin1Char('/') + QUrl::fromPercentEncoding(id.mid(slash + 1).toUtf8());
    const QFileInfo info(path);
    const QString key = QStringLiteral("%1|%2|%3|%4").arg(path).arg(widest).arg(info.size()).arg(info.lastModified().toMSecsSinceEpoch());
    {
        QMutexLocker locker(&m_lock);
        if (key == m_key && !m_image.isNull()) {
            if (size)
                *size = m_image.size();
            return m_image;
        }
    }
    QImageReader reader(path);
    const QSize whole = reader.size();
    if (whole.width() > widest)
        reader.setScaledSize(QSize(widest, qMax(1, int(qint64(whole.height()) * widest / whole.width()))));
    const QImage image = reader.read();
    if (size)
        *size = image.size();
    if (!image.isNull()) {
        QMutexLocker locker(&m_lock);
        m_key = key;
        m_image = image;
    }
    return image;
}

} // namespace fugue
