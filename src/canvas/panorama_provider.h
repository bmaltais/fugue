#pragma once

// 360 View's picture for the face's GPU texture (canvas/PanoramaView.qml): "image://panorama/<widest>/<path without its first slash>",
// the file read once and cut down to `widest` pixels across (a bigger one never reaches the GPU). The last picture read is kept, so a
// face that is rebuilt (the node zoomed out and back, scrolled away and back) and a second 360 View on the same panorama read nothing:
// they are given the one decoded picture (QImage shares its pixels). Keyed by path, size and the file's time, so a file written again is
// read again. One picture is kept, at most 4096 x 2048 x 4 bytes (32 MB): the cost of not decoding a 16k panorama each time.

#include <QImage>
#include <QMutex>
#include <QQuickImageProvider>

namespace fugue {

class PanoramaImageProvider : public QQuickImageProvider {
public:
    static constexpr const char *name = "panorama";

    PanoramaImageProvider();
    QImage requestImage(const QString &id, QSize *size, const QSize &requestedSize) override;

private:
    QMutex m_lock;
    QString m_key;  // path, widest and the file's time: what m_image is
    QImage m_image;
};

} // namespace fugue
