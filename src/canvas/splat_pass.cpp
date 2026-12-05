#include "canvas/splat_pass.h"

#include <QByteArray>
#include <QFile>
#include <QMatrix4x4>
#include <rhi/qrhi.h>

#include <algorithm>
#include <cstring>

namespace fugue {

namespace {

constexpr int kUniformBytes = 2 * 64 + 4 * 16;

QShader shader(const QString &name) {
    QFile file(QStringLiteral(":/canvas/shaders/splats/") + name);
    return file.open(QIODevice::ReadOnly) ? QShader::fromSerialized(file.readAll()) : QShader();
}

} // namespace

SplatPass::SplatPass() = default;
SplatPass::~SplatPass() = default;

void SplatPass::reset() {
    m_pipeline.reset();
    m_bindings.reset();
    m_uniforms.reset();
    m_sampler.reset();
    m_texture.reset();
    m_indices.reset();
    m_uploadedData.reset();
    m_uploadedOrder.reset();
}

void SplatPass::set(std::shared_ptr<const SplatData> data, std::shared_ptr<const SplatOrder> order, const view3d::Camera &camera,
                    const view3d::Source &source) {
    if (!data)
        reset(); // no splat: nothing of the last one is kept
    m_data = std::move(data);
    m_order = std::move(order);
    m_camera = camera;
    m_source = source;
}

bool SplatPass::prepare(QRhi *rhi, QRhiRenderTarget *target, QRhiResourceUpdateBatch *updates) {
    if (!m_data || !m_order || !m_source.valid() || m_data->count() == 0)
        return true; // nothing yet
    if (!rhi->isFeatureSupported(QRhi::Instancing) || !rhi->isTextureFormatSupported(QRhiTexture::RGBA32F))
        return false;
    const std::size_t count = m_data->count();
    if (m_data != m_uploadedData) {
        m_pipeline.reset();
        m_bindings.reset();
        m_texture.reset();
        m_indices.reset();
        m_uploadedOrder.reset();
        m_uploadedData = m_data;
        constexpr int kWidth = kSplatRow * kSplatTexels;
        const int rows = int((count + kSplatRow - 1) / kSplatRow), most = rhi->resourceLimit(QRhi::TextureSizeMax);
        if (kWidth > most || rows > most)
            return false;
        m_texture.reset(rhi->newTexture(QRhiTexture::RGBA32F, QSize(kWidth, rows)));
        m_indices.reset(rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::VertexBuffer, quint32(count * sizeof(float))));
        if (!m_texture->create() || !m_indices->create()) {
            m_texture.reset();
            m_indices.reset();
            return false;
        }
        // Whole rows already (SplatData): not copied here. m_uploadedData holds them while the batch reads them.
        const QByteArray bytes = QByteArray::fromRawData(reinterpret_cast<const char *>(m_data->texels.data()),
                                                         qsizetype(m_data->texels.size() * sizeof(float)));
        updates->uploadTexture(m_texture.get(), QRhiTextureUploadDescription({0, 0, QRhiTextureSubresourceUploadDescription(bytes)}));
    }
    if (!m_texture || !m_indices)
        return false;
    if (!m_uniforms) {
        m_uniforms.reset(rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, kUniformBytes));
        m_uniforms->create();
    }
    if (!m_sampler) {
        m_sampler.reset(rhi->newSampler(QRhiSampler::Nearest, QRhiSampler::Nearest, QRhiSampler::None, QRhiSampler::ClampToEdge,
                                        QRhiSampler::ClampToEdge));
        m_sampler->create();
    }
    if (!m_bindings) {
        m_bindings.reset(rhi->newShaderResourceBindings());
        const auto both = QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage;
        m_bindings->setBindings({QRhiShaderResourceBinding::uniformBuffer(0, both, m_uniforms.get()),
                                 QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::VertexStage, m_texture.get(),
                                                                           m_sampler.get())});
        m_bindings->create();
    }
    if (m_pipeline && (m_pass != target->renderPassDescriptor() || m_pipeline->sampleCount() != target->sampleCount()))
        m_pipeline.reset();
    if (!m_pipeline) {
        m_pipeline.reset(rhi->newGraphicsPipeline());
        m_pipeline->setTopology(QRhiGraphicsPipeline::TriangleStrip);
        QRhiGraphicsPipeline::TargetBlend over; // premultiplied source over, back to front
        over.enable = true;
        over.srcColor = over.srcAlpha = QRhiGraphicsPipeline::One;
        over.dstColor = over.dstAlpha = QRhiGraphicsPipeline::OneMinusSrcAlpha;
        m_pipeline->setTargetBlends({over});
        m_pipeline->setSampleCount(target->sampleCount());
        m_pipeline->setShaderStages({{QRhiShaderStage::Vertex, shader(QStringLiteral("splats.vert.qsb"))},
                                     {QRhiShaderStage::Fragment, shader(QStringLiteral("splats.frag.qsb"))}});
        QRhiVertexInputLayout layout;
        layout.setBindings({QRhiVertexInputBinding(quint32(sizeof(float)), QRhiVertexInputBinding::PerInstance)});
        layout.setAttributes({{0, 0, QRhiVertexInputAttribute::Float, 0}});
        m_pipeline->setVertexInputLayout(layout);
        m_pipeline->setShaderResourceBindings(m_bindings.get());
        m_pass = target->renderPassDescriptor();
        m_pipeline->setRenderPassDescriptor(m_pass);
        if (!m_pipeline->create()) {
            m_pipeline.reset();
            return false;
        }
    }
    if (m_order != m_uploadedOrder) {
        m_uploadedOrder = m_order;
        const std::size_t drawn = std::min(m_order->indices.size(), count);
        if (drawn > 0)
            updates->uploadStaticBuffer(m_indices.get(), 0, quint32(drawn * sizeof(float)), m_order->indices.data());
    }

    const QSize pixels = target->pixelSize();
    const view3d::Pose pose = view3d::pose(m_camera, m_source);
    const view3d::Intrinsics view = splats::frameIntrinsics(m_camera, m_source, pixels.width(), pixels.height());
    float values[kUniformBytes / 4] = {};
    const QMatrix4x4 clip = rhi->clipSpaceCorrMatrix();
    std::memcpy(values, clip.constData(), 64);
    float *world = values + 16; // column-major
    for (int column = 0; column < 3; ++column)
        for (int row = 0; row < 3; ++row)
            world[column * 4 + row] = float(pose.rotation[std::size_t(row)][std::size_t(column)]);
    for (int row = 0; row < 3; ++row)
        world[12 + row] = float(pose.centre[std::size_t(row)]);
    world[15] = 1;
    const double halfX = std::max(view.cx + 0.5, view.width - view.cx - 0.5) / view.fx;
    const double halfY = std::max(view.cy + 0.5, view.height - view.cy - 0.5) / view.fy;
    const float rest[16] = {float(view.fx), float(view.fy), float(view.cx), float(view.cy),
                            float(view.width), float(view.height), float(view3d::kNear * m_source.pivot), float(view3d::kFar * m_source.pivot),
                            float(splats::kJacobianLimit * halfX), float(splats::kJacobianLimit * halfY), 0, 0,
                            float(splats::kFilterVariance), float(splats::kMinAlpha), float(splats::kMaxAlpha), 0};
    std::memcpy(values + 32, rest, sizeof rest);
    updates->updateDynamicBuffer(m_uniforms.get(), 0, kUniformBytes, values);
    return true;
}

void SplatPass::draw(QRhiCommandBuffer *cb, const QSize &pixels) {
    if (!m_pipeline || !m_data || m_data != m_uploadedData || !m_uploadedOrder || m_uploadedOrder->indices.empty())
        return;
    cb->setGraphicsPipeline(m_pipeline.get());
    cb->setViewport({0, 0, float(pixels.width()), float(pixels.height())});
    cb->setShaderResources();
    const QRhiCommandBuffer::VertexInput input(m_indices.get(), 0);
    cb->setVertexInput(0, 1, &input);
    cb->draw(4, quint32(std::min(m_uploadedOrder->indices.size(), m_data->count())));
}

} // namespace fugue
