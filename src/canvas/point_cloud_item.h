#pragma once

// A point cloud drawn live on the GPU (spec 14.6): the picture of the 3D view node's viewport. It reads a
// `fugue/points` file (engine/points_file.h) off the window's thread and draws its points from a camera given as
// the node's numbers (engine/view_camera.h), filling its whole item with the view's frame: the caller sizes the
// item to the frame's aspect (ViewportView.qml letterboxes it). One draw call of up to 64 million points, each a
// square as big as the photo's pixel it came from, depth-tested, on a black background (what the render leaves
// blank). With `smooth`, a new camera is eased toward (the old viewer's damping, 0.15 a frame at 60 Hz).
//
// QQuickRhiItem and Qt's RHI (Qt::GuiPrivate's semi-public rhi headers): no new library. With the software scene
// graph (no GPU, the offscreen tests) it draws nothing; the file is still read and `status` says so.

#include "engine/view_camera.h"

#include <QElapsedTimer>
#include <QFutureWatcher>
#include <QTimer>
#include <QQuickRhiItem>
#include <QVariantMap>
#include <QtQmlIntegration/qqmlintegration.h>

#include <memory>
#include <vector>

namespace fugue {

// What the renderer uploads: one 16-byte vertex a point (x, y, z float, then r, g, b, a bytes).
struct PointVertices {
    view3d::Source source;
    std::vector<float> data; // 4 floats a point, the fourth the colour's bytes
    std::size_t count = 0;
    QString error; // why the file could not be read; empty when it was
};

class PointCloudView : public QQuickRhiItem {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QString source READ source WRITE setSource NOTIFY sourceChanged)
    Q_PROPERTY(QVariantMap camera READ camera WRITE setCamera NOTIFY cameraChanged)
    // The frame's shape (view3d::FrameShape): {aspect, width, height}; empty is the photo's.
    Q_PROPERTY(QVariantMap shape READ shape WRITE setShape NOTIFY statusChanged)
    Q_PROPERTY(bool smooth READ smooth WRITE setSmooth NOTIFY smoothChanged)
    // Points a little larger than their pixel close the cracks a moved view opens (1 = exactly the pixel).
    Q_PROPERTY(qreal pointScale READ pointScale WRITE setPointScale NOTIFY pointScaleChanged)
    // "none", "loading", "ready" or "error".
    Q_PROPERTY(QString status READ status NOTIFY statusChanged)
    Q_PROPERTY(QString errorString READ errorString NOTIFY statusChanged)
    // The camera of the frame, once the file is read: {width, height, fx, fy, cx, cy, pivot}, in the frame's pixels (the photo's own, for
    // its own shape), with photoWidth and photoHeight, the size the whole photo has in the middle of it; empty before.
    Q_PROPERTY(QVariantMap sourceCamera READ sourceCamera NOTIFY statusChanged)
    Q_PROPERTY(int pointCount READ pointCount NOTIFY statusChanged)

public:
    explicit PointCloudView(QQuickItem *parent = nullptr);
    ~PointCloudView() override;

    QString source() const { return m_source; }
    void setSource(const QString &path);
    QVariantMap camera() const;
    void setCamera(const QVariantMap &camera);
    QVariantMap shape() const { return m_shapeMap; }
    void setShape(const QVariantMap &shape);
    bool smooth() const { return m_smooth; }
    void setSmooth(bool smooth);
    qreal pointScale() const { return m_pointScale; }
    void setPointScale(qreal scale);
    QString status() const { return m_status; }
    QString errorString() const { return m_error; }
    QVariantMap sourceCamera() const;
    int pointCount() const { return m_points ? int(m_points->count) : 0; }

    // What is drawn now (the eased camera), for the renderer.
    view3d::Camera shownCamera() const { return m_shown; }
    view3d::Source shownSource() const { return m_points ? view3d::framed(m_points->source, m_shape) : view3d::Source{}; }
    std::shared_ptr<const PointVertices> points() const { return m_points; }

    // Reads a file into vertices (its `error` says why not). Public for tests.
    static std::shared_ptr<PointVertices> load(const QString &path);

signals:
    void sourceChanged();
    void cameraChanged();
    void smoothChanged();
    void pointScaleChanged();
    void statusChanged();

protected:
    QQuickRhiItemRenderer *createRenderer() override;

private:
    void ease();
    void setStatus(const QString &status, const QString &error = {});

    QString m_source;
    QString m_status = QStringLiteral("none");
    QString m_error;
    view3d::Camera m_camera; // the node's
    view3d::Camera m_shown;  // the one drawn: the node's, or on its way there
    view3d::FrameShape m_shape;
    QVariantMap m_shapeMap;
    bool m_smooth = true;
    qreal m_pointScale = view3d::kPointScale;
    QElapsedTimer m_clock;
    QTimer m_easing;
    std::shared_ptr<const PointVertices> m_points;
    QFutureWatcher<std::shared_ptr<PointVertices>> *m_loading = nullptr;

    friend class PointCloudRenderer;
};

} // namespace fugue
