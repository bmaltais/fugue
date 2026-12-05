#pragma once

// A point cloud drawn live on the GPU (spec 14.6): the picture of the 3D view node's viewport. It reads a
// `fugue/points` file (engine/points_file.h) off the window's thread and draws its points from a camera given as
// the node's numbers (engine/view_camera.h), filling its whole item with the view's frame: the caller sizes the
// item to the frame's aspect (ViewportView.qml letterboxes it). One draw call of up to 64 million points, each a
// square as big as the photo's pixel it came from, depth-tested, on a black background (what the render leaves
// blank). With `smooth`, a new camera is eased toward (the old viewer's damping, 0.15 a frame at 60 Hz).
//
// It also draws a Gaussian splat (spec 14.7) when `splat` is given instead of `source`: the same camera, shape and
// easing, over black. The file is read and its Gaussians are sorted for each camera on worker threads
// (canvas/splat_data.h); a frame drawn while a sort runs keeps the last order. The GPU's side is canvas/splat_pass.h.
//
// QQuickRhiItem and Qt's RHI (Qt::GuiPrivate's semi-public rhi headers): no new library. With the software scene
// graph (no GPU, the offscreen tests) it draws nothing; the file is still read and `status` says so.

#include "canvas/splat_data.h"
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
    // A splat instead of a point cloud: SplatSpec's map ({file, yaw, distance, width, height, fx, fy, cx, cy}); empty: none.
    Q_PROPERTY(QVariantMap splat READ splat WRITE setSplat NOTIFY sourceChanged)
    // Too many large Gaussians cover the picture: the furthest are not drawn.
    Q_PROPERTY(bool partial READ partial NOTIFY partialChanged)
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
    QVariantMap splat() const { return m_splat; }
    void setSplat(const QVariantMap &splat);
    bool partial() const { return m_order && m_order->partial; }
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
    // Points, or Gaussians of a splat.
    int pointCount() const { return m_points ? int(m_points->count) : m_data ? int(m_data->count()) : 0; }

    // What is drawn now (the eased camera), for the renderer.
    view3d::Camera shownCamera() const { return m_shown; }
    view3d::Source shownSource() const { return hasData() ? view3d::framed(photoSource(), m_shape) : view3d::Source{}; }
    std::shared_ptr<const PointVertices> points() const { return m_points; }
    std::shared_ptr<const SplatData> splatData() const { return m_data; }
    // The latest finished sort of splatData(). Public for tests, as is the time it took.
    std::shared_ptr<const SplatOrder> splatOrder() const { return m_order; }
    double sortMilliseconds() const { return m_sortMs; }
    // The renderer's word that this GPU cannot draw `data` (queued to the item's thread).
    void drawFailed(const SplatData *data);

    // Reads a file into vertices (its `error` says why not). Public for tests.
    static std::shared_ptr<PointVertices> load(const QString &path);

signals:
    void sourceChanged();
    void cameraChanged();
    void smoothChanged();
    void pointScaleChanged();
    void statusChanged();
    void partialChanged();

protected:
    QQuickRhiItemRenderer *createRenderer() override;
    void geometryChange(const QRectF &now, const QRectF &before) override;
    void itemChange(ItemChange change, const ItemChangeData &data) override;

private:
    // What a sort is made for.
    struct Seen {
        view3d::Camera camera;
        view3d::Source source;
        QSize pixels;
        bool operator==(const Seen &o) const {
            return camera == o.camera && source.width == o.source.width && source.height == o.source.height && source.fx == o.source.fx
                   && source.fy == o.source.fy && source.cx == o.source.cx && source.cy == o.source.cy && pixels == o.pixels;
        }
    };
    bool hasData() const { return m_points || m_data; }
    view3d::Source photoSource() const { return m_points ? m_points->source : m_data ? m_data->source : view3d::Source{}; }
    void cancelRead();
    void takeSplat(std::shared_ptr<const SplatData> data); // the splat shown from now on (none: null), unsorted
    void redraw(); // a new frame, and for a splat a new order when what is seen changed
    void sortSplat();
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
    QObject *m_loading = nullptr; // the watcher of the file being read
    QVariantMap m_splat;
    std::shared_ptr<const SplatData> m_data;
    std::shared_ptr<const SplatOrder> m_order;
    Seen m_sorted;           // what m_order, or the sort that runs, is for
    bool m_sorting = false;
    bool m_cannotDraw = false;
    double m_sortMs = 0;

    friend class PointCloudRenderer;
};

} // namespace fugue
