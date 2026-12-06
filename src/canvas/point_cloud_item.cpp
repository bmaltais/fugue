#include "canvas/point_cloud_item.h"

#include "canvas/splat_pass.h"
#include "canvas/view_orbit.h"
#include "engine/points_file.h"

#include <QCoreApplication>
#include <QFile>
#include <QMatrix4x4>
#include <QPointer>
#include <QPromise>
#include <QQuickWindow>
#include <QThreadPool>
#include <rhi/qrhi.h>

#include <cmath>
#include <cstring>
#include <new>

using namespace fugue;

namespace {

// The depth range of the view is the render's (view3d::kNear, kFar).
using view3d::kFar;
using view3d::kNear;
constexpr float kMaxPointSize = 64;
// The old viewer's damping: 0.15 of the way a 60 Hz frame.
constexpr double kDamping = 0.15;

QShader shader(const QString &name) {
    QFile file(QStringLiteral(":/canvas/shaders/points/") + name);
    return file.open(QIODevice::ReadOnly) ? QShader::fromSerialized(file.readAll()) : QShader();
}

// Runs `work` on a thread of the pool and hands its result to `done` on `owner`'s thread, unless the watcher it
// returns was disconnected or destroyed first.
template <typename Result, typename Work, typename Done>
QFutureWatcher<Result> *inBackground(QObject *owner, Work work, Done done) {
    auto promise = std::make_shared<QPromise<Result>>();
    auto *watcher = new QFutureWatcher<Result>(owner);
    QObject::connect(watcher, &QFutureWatcherBase::finished, owner, [watcher, done] {
        const Result result = watcher->future().resultCount() > 0 ? watcher->future().result() : Result{};
        watcher->deleteLater();
        done(watcher, result);
    });
    watcher->setFuture(promise->future());
    QThreadPool::globalInstance()->start([promise, work] {
        promise->start();
        promise->addResult(work());
        promise->finish();
    });
    return watcher;
}

} // namespace

namespace fugue {

class PointCloudRenderer : public QQuickRhiItemRenderer {
public:
    void initialize(QRhiCommandBuffer *) override {
        if (m_rhi != rhi()) {
            m_pipeline.reset();
            m_bindings.reset();
            m_uniforms.reset();
            m_vertices.reset();
            m_uploaded.reset();
            m_splats.reset();
            m_reported.reset();
            m_rhi = rhi();
        }
        // A splat is blended in half floats, a point cloud drawn in bytes: a pipeline is of one of them.
        if (colorTexture() && colorTexture()->format() != m_format) {
            m_format = colorTexture()->format();
            m_pipeline.reset();
            m_splats.reset();
        }
        if (m_pipeline && m_pipeline->renderPassDescriptor() == renderTarget()->renderPassDescriptor()
            && m_pipeline->sampleCount() == renderTarget()->sampleCount())
            return;
        m_pipeline.reset();
        if (!m_uniforms) {
            m_uniforms.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, 80));
            m_uniforms->create();
            m_bindings.reset(m_rhi->newShaderResourceBindings());
            m_bindings->setBindings({QRhiShaderResourceBinding::uniformBuffer(0, QRhiShaderResourceBinding::VertexStage, m_uniforms.get())});
            m_bindings->create();
        }
        m_pipeline.reset(m_rhi->newGraphicsPipeline());
        m_pipeline->setTopology(QRhiGraphicsPipeline::Points);
        m_pipeline->setDepthTest(true);
        m_pipeline->setDepthWrite(true);
        m_pipeline->setSampleCount(renderTarget()->sampleCount());
        m_pipeline->setShaderStages({{QRhiShaderStage::Vertex, shader(QStringLiteral("points.vert.qsb"))},
                                     {QRhiShaderStage::Fragment, shader(QStringLiteral("points.frag.qsb"))}});
        QRhiVertexInputLayout layout;
        layout.setBindings({QRhiVertexInputBinding(quint32(4 * sizeof(float)))});
        layout.setAttributes({{0, 0, QRhiVertexInputAttribute::Float3, 0},
                              {0, 1, QRhiVertexInputAttribute::UNormByte4, quint32(3 * sizeof(float))}});
        m_pipeline->setVertexInputLayout(layout);
        m_pipeline->setShaderResourceBindings(m_bindings.get());
        m_pipeline->setRenderPassDescriptor(renderTarget()->renderPassDescriptor());
        if (!m_pipeline->create())
            m_pipeline.reset();
    }

    void synchronize(QQuickRhiItem *item) override {
        auto *view = static_cast<PointCloudView *>(item);
        m_camera = view->shownCamera();
        m_scale = view->pointScale();
        m_points = view->points();
        m_source = view->shownSource();
        m_view = view;
        // A splat that is read but not sorted yet leaves the last one on screen.
        if (!view->splatData() || view->splatOrder()) {
            m_given = view->splatData();
            m_splats.set(m_given, view->splatOrder(), m_camera, m_source);
        }
        m_splatted = view->splatData() != nullptr;
    }

    void render(QRhiCommandBuffer *cb) override {
        QRhiResourceUpdateBatch *updates = m_rhi->nextResourceUpdateBatch();
        if (m_points != m_uploaded) {
            m_vertices.reset();
            m_uploaded = m_points;
            if (m_points && m_points->count > 0) {
                const quint32 size = quint32(m_points->data.size() * sizeof(float));
                m_vertices.reset(m_rhi->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::VertexBuffer, size));
                if (m_vertices->create())
                    updates->uploadStaticBuffer(m_vertices.get(), m_points->data.data());
                else
                    m_vertices.reset();
            }
        }
        const QSize pixels = renderTarget()->pixelSize();
        const bool drawing = m_pipeline && m_vertices && m_uploaded && m_source.valid() && pixels.width() > 0;
        if (drawing) {
            const view3d::Source &source = m_source;
            const auto m = view3d::clipMatrix(m_camera, source, kNear * source.pivot, kFar * source.pivot);
            float values[16];
            for (int i = 0; i < 16; ++i)
                values[i] = float(m[size_t(i)]);
            const QMatrix4x4 mvp = m_rhi->clipSpaceCorrMatrix() * QMatrix4x4(values); // row-major in
            const float size[2] = {float(m_camera.lens * source.spacing * pixels.width() / source.width * m_scale), kMaxPointSize};
            updates->updateDynamicBuffer(m_uniforms.get(), 0, 64, mvp.constData());
            updates->updateDynamicBuffer(m_uniforms.get(), 64, 8, size);
        }
        if (m_splatted && pixels.width() > 0 && !m_splats.prepare(m_rhi, renderTarget(), updates) && m_reported != m_given) {
            m_reported = m_given;
            // This is the render thread: the item may be going away on its own, so it is only looked at over there.
            QMetaObject::invokeMethod(
                QCoreApplication::instance(), [view = m_view, data = m_given] { if (view) view->drawFailed(data.get()); },
                Qt::QueuedConnection);
        }
        // Black is what the render leaves where the cloud has nothing.
        cb->beginPass(renderTarget(), Qt::black, {1.0f, 0}, updates);
        if (drawing) {
            cb->setGraphicsPipeline(m_pipeline.get());
            cb->setViewport({0, 0, float(pixels.width()), float(pixels.height())});
            cb->setShaderResources();
            const QRhiCommandBuffer::VertexInput input(m_vertices.get(), 0);
            cb->setVertexInput(0, 1, &input);
            cb->draw(quint32(m_uploaded->count));
        }
        if (m_splatted)
            m_splats.draw(cb, pixels);
        cb->endPass();
    }

private:
    QRhi *m_rhi = nullptr;
    std::unique_ptr<QRhiGraphicsPipeline> m_pipeline;
    std::unique_ptr<QRhiShaderResourceBindings> m_bindings;
    std::unique_ptr<QRhiBuffer> m_uniforms;
    std::unique_ptr<QRhiBuffer> m_vertices;
    std::shared_ptr<const PointVertices> m_points, m_uploaded;
    view3d::Camera m_camera;
    view3d::Source m_source; // the frame's
    qreal m_scale = 1;
    SplatPass m_splats;
    bool m_splatted = false;
    QPointer<PointCloudView> m_view; // written in synchronize(), only copied on the render thread
    std::shared_ptr<const SplatData> m_given, m_reported; // what m_splats has, and what could not be drawn
    QRhiTexture::Format m_format = QRhiTexture::UnknownFormat;
};

} // namespace fugue

PointCloudView::PointCloudView(QQuickItem *parent) : QQuickRhiItem(parent) {
    m_easing.setInterval(16);
    connect(&m_easing, &QTimer::timeout, this, &PointCloudView::ease);
}

PointCloudView::~PointCloudView() = default;

QQuickRhiItemRenderer *PointCloudView::createRenderer() { return new PointCloudRenderer; }

std::shared_ptr<PointVertices> PointCloudView::load(const QString &path) {
    auto out = std::make_shared<PointVertices>();
    std::string error;
    const points::Cloud cloud = points::read(path.toStdString(), &error);
    if (!error.empty()) {
        out->error = QString::fromStdString(error);
        return out;
    }
    out->source = cloud.source;
    out->data.resize(cloud.count() * 4);
    std::size_t kept = 0;
    for (std::size_t i = 0; i < cloud.count(); ++i) {
        if (!cloud.confidence.empty() && !(cloud.confidence[i] > 0))
            continue; // a point its maker could not place (the render leaves it out too)
        const std::size_t at = kept++;
        std::memcpy(&out->data[at * 4], &cloud.xyz[i * 3], 3 * sizeof(float));
        const quint32 rgba = quint32(cloud.rgb[i * 3]) | quint32(cloud.rgb[i * 3 + 1]) << 8 | quint32(cloud.rgb[i * 3 + 2]) << 16 | 0xffu << 24;
        unsigned char bytes[4];
        for (int b = 0; b < 4; ++b) // in memory r, g, b, a whatever the host's byte order
            bytes[b] = static_cast<unsigned char>(rgba >> (8 * b));
        std::memcpy(&out->data[at * 4 + 3], bytes, 4);
    }
    out->count = kept;
    out->data.resize(kept * 4);
    return out;
}

void PointCloudView::cancelRead() {
    if (!m_loading)
        return;
    m_loading->disconnect(this);
    m_loading->deleteLater(); // its read finishes on its own; the result goes nowhere
    m_loading = nullptr;
}

void PointCloudView::takeSplat(std::shared_ptr<const SplatData> data) {
    const bool was = partial();
    m_data = std::move(data);
    m_order.reset();
    m_sorted = {};
    m_cannotDraw = false;
    if (was)
        emit partialChanged();
}

void PointCloudView::setSource(const QString &path) {
    if (path == m_source)
        return;
    m_source = path;
    if (!path.isEmpty())
        m_splat.clear();
    emit sourceChanged();
    if (!m_splat.isEmpty())
        return; // the splat is what shows
    cancelRead();
    takeSplat({});
    setColorBufferFormat(TextureFormat::RGBA8);
    if (path.isEmpty()) {
        m_points.reset();
        setStatus(QStringLiteral("none"));
        update();
        return;
    }
    // The cloud shown stays until the new one is read.
    setStatus(QStringLiteral("loading"));
    using Result = std::shared_ptr<PointVertices>;
    m_loading = inBackground<Result>(this, [path] { return load(path); }, [this](QObject *watcher, const Result &result) {
        if (watcher != m_loading)
            return;
        m_loading = nullptr;
        if (!result || !result->error.isEmpty()) {
            m_points.reset();
            setStatus(QStringLiteral("error"), result ? result->error : tr("The point cloud could not be read."));
        } else {
            m_points = result;
            setStatus(QStringLiteral("ready"));
        }
        update();
    });
}

void PointCloudView::setSplat(const QVariantMap &splat) {
    if (splat == m_splat)
        return;
    m_splat = splat;
    const SplatSpec spec = splatSpec(splat);
    if (!splat.isEmpty())
        m_source.clear();
    emit sourceChanged();
    if (splat.isEmpty() && !m_source.isEmpty())
        return; // a point cloud shows
    cancelRead();
    m_points.reset();
    setColorBufferFormat(splat.isEmpty() ? TextureFormat::RGBA8 : TextureFormat::RGBA16F);
    if (splat.isEmpty()) {
        takeSplat({});
        setStatus(QStringLiteral("none"));
        update();
        return;
    }
    // The splat shown stays until the new one is read and sorted.
    setStatus(QStringLiteral("loading"));
    using Result = std::shared_ptr<SplatData>;
    m_loading = inBackground<Result>(this, [spec] { return loadSplat(spec); }, [this](QObject *watcher, const Result &result) {
        if (watcher != m_loading)
            return;
        m_loading = nullptr;
        if (!result || !result->error.isEmpty()) {
            takeSplat({});
            setStatus(QStringLiteral("error"), result ? result->error : tr("The splat could not be read."));
        } else {
            takeSplat(result);
            m_shown = m_camera;
            emit statusChanged(); // sourceCamera: the frame is known, and with it the item's size
            redraw();             // "ready" once its first order is made
        }
        update();
    });
}

void PointCloudView::redraw() {
    sortSplat();
    update();
}

// One sort at a time; when it ends and what is seen has moved on, the next starts.
void PointCloudView::sortSplat() {
    if (!m_data || m_sorting)
        return;
    const qreal ratio = window() ? window()->effectiveDevicePixelRatio() : 1;
    Seen seen{m_shown, shownSource(), QSize(qRound(width() * ratio), qRound(height() * ratio))};
    if (seen.pixels.isEmpty())
        seen.pixels = QSize(seen.source.width, seen.source.height);
    if (m_order && seen == m_sorted)
        return;
    m_sorted = seen;
    m_sorting = true;
    using Result = std::pair<std::shared_ptr<SplatOrder>, double>;
    const std::shared_ptr<const SplatData> data = m_data;
    inBackground<Result>(
        this,
        [data, seen] {
            QElapsedTimer clock;
            clock.start();
            std::shared_ptr<SplatOrder> order; // none: not enough memory
            try {
                order = sortSplats(*data, seen.camera, seen.source, seen.pixels.width(), seen.pixels.height());
            } catch (const std::bad_alloc &) {
            }
            return Result{order, clock.nsecsElapsed() / 1e6};
        },
        [this, data](QObject *, const Result &result) {
            m_sorting = false;
            if (data == m_data && !result.first) {
                takeSplat({});
                setStatus(QStringLiteral("error"), tr("Not enough memory to show the splat."));
                update();
            } else if (data == m_data) {
                const bool was = partial();
                m_order = result.first;
                m_sortMs = result.second;
                if (was != partial())
                    emit partialChanged();
                if (!m_loading && !m_cannotDraw) // else another is being read, or this GPU has said no
                    setStatus(QStringLiteral("ready"));
                update();
            }
            sortSplat();
        });
}

void PointCloudView::drawFailed(const SplatData *data) {
    if (!data || data != m_data.get())
        return;
    m_cannotDraw = true; // a later order does not make it "ready" again
    if (!m_loading)
        setStatus(QStringLiteral("error"), tr("This GPU cannot draw the splat."));
}

void PointCloudView::geometryChange(const QRectF &now, const QRectF &before) {
    QQuickRhiItem::geometryChange(now, before);
    if (now.size() != before.size())
        redraw();
}

void PointCloudView::itemChange(ItemChange change, const ItemChangeData &data) {
    QQuickRhiItem::itemChange(change, data);
    if (change == ItemDevicePixelRatioHasChanged)
        redraw();
}

QVariantMap PointCloudView::camera() const { return cameraMap(m_camera); }

void PointCloudView::setCamera(const QVariantMap &camera) {
    const view3d::Camera value = cameraFrom(camera);
    if (value == m_camera)
        return;
    m_camera = value;
    emit cameraChanged();
    if (!m_smooth || !hasData()) { // the first camera of a cloud is shown at once
        m_easing.stop();
        m_shown = m_camera;
        redraw();
        return;
    }
    if (!m_easing.isActive()) {
        m_clock.start();
        m_easing.start();
    }
}

void PointCloudView::ease() {
    // Frame-rate independent: 0.15 of the way a 60th of a second.
    const double seconds = std::max<qint64>(m_clock.restart(), 1) / 1000.0;
    const double t = 1 - std::pow(1 - kDamping, seconds * 60);
    bool done = false;
    m_shown = view3d::smoothed(m_shown, m_camera, std::min(t, 1.0), &done);
    if (done)
        m_easing.stop();
    redraw();
}

void PointCloudView::setSmooth(bool smooth) {
    if (smooth == m_smooth)
        return;
    m_smooth = smooth;
    emit smoothChanged();
    if (!smooth && m_shown != m_camera) {
        m_easing.stop();
        m_shown = m_camera;
        redraw();
    }
}

void PointCloudView::setPointScale(qreal scale) {
    if (qFuzzyCompare(scale, m_pointScale))
        return;
    m_pointScale = scale;
    emit pointScaleChanged();
    update();
}

void PointCloudView::setShape(const QVariantMap &shape) {
    if (shape == m_shapeMap)
        return;
    m_shapeMap = shape;
    m_shape = {};
    if (const QString aspect = shape.value("aspect").toString(); !aspect.isEmpty())
        m_shape.aspect = aspect.toStdString();
    m_shape.width = shape.value("width").toInt();
    m_shape.height = shape.value("height").toInt();
    emit statusChanged();
    redraw();
}

QVariantMap PointCloudView::sourceCamera() const {
    if (!hasData())
        return {};
    const view3d::Source s = shownSource(), photo = photoSource();
    const double scale = s.fx / photo.fx;
    return {{"width", s.width}, {"height", s.height}, {"fx", s.fx}, {"fy", s.fy}, {"cx", s.cx}, {"cy", s.cy}, {"pivot", s.pivot},
            {"pitch", s.pitch}, {"photoWidth", photo.width * scale}, {"photoHeight", photo.height * scale}};
}

void PointCloudView::setStatus(const QString &status, const QString &error) {
    if (status == m_status && error == m_error)
        return;
    m_status = status;
    m_error = error;
    emit statusChanged();
}
