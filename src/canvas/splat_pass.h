#pragma once

// The GPU's half of the splat viewport (spec 14.7), inside PointCloudView's renderer: the Gaussians in a float texture,
// their order as instance data, one instanced draw of quads blended back to front (canvas/shaders/splats/).

#include "canvas/splat_data.h"

#include <QSize>

#include <memory>

class QRhi;
class QRhiBuffer;
class QRhiCommandBuffer;
class QRhiGraphicsPipeline;
class QRhiRenderPassDescriptor;
class QRhiRenderTarget;
class QRhiResourceUpdateBatch;
class QRhiSampler;
class QRhiShaderResourceBindings;
class QRhiTexture;

namespace fugue {

class SplatPass {
public:
    SplatPass();
    ~SplatPass();
    // Drops everything made for the GPU (another QRhi, another kind of target).
    void reset();
    // What to draw next frame. The order must be of this data.
    void set(std::shared_ptr<const SplatData> data, std::shared_ptr<const SplatOrder> order, const view3d::Camera &camera,
             const view3d::Source &source);
    // Uploads what changed, before the render pass; false when this GPU cannot draw it.
    bool prepare(QRhi *rhi, QRhiRenderTarget *target, QRhiResourceUpdateBatch *updates);
    // Inside the pass.
    void draw(QRhiCommandBuffer *cb, const QSize &pixels);

private:
    std::unique_ptr<QRhiTexture> m_texture;
    std::unique_ptr<QRhiSampler> m_sampler;
    std::unique_ptr<QRhiBuffer> m_uniforms;
    std::unique_ptr<QRhiShaderResourceBindings> m_bindings;
    std::unique_ptr<QRhiGraphicsPipeline> m_pipeline;
    std::unique_ptr<QRhiBuffer> m_indices;
    QRhiRenderPassDescriptor *m_pass = nullptr; // the pipeline's
    std::shared_ptr<const SplatData> m_data, m_uploadedData;
    std::shared_ptr<const SplatOrder> m_order, m_uploadedOrder;
    view3d::Camera m_camera;
    view3d::Source m_source;
};

} // namespace fugue
