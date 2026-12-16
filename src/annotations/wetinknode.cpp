/*
 * SPDX-License-Identifier: LGPL-2.0-or-later
 */

#include "wetinknode.h"
#include "traits.h"

#include <QFile>
#include <QQuickWindow>
#include <rhi/qrhi.h>

#include <bit>

using namespace Qt::StringLiterals;

// Larger deviations from a curve are visible as corners.
static constexpr qreal CurveTolerancePixels = 0.25;
// Limits subdivision of degenerate curves.
static constexpr int MaxCurveSubdivisionDepth = 10;
static constexpr quint32 CoverageUniformsSize = 2 * 64 + 16;
static constexpr quint32 CompositeUniformsSize = 64 + 4 * 16;

static QShader loadShader(const QString &name)
{
    QFile file(u":/qt/qml/org/kde/kquickimageeditor/private/"_s + name + u".qsb"_s);
    return file.open(QIODevice::ReadOnly) ? QShader::fromSerialized(file.readAll()) : QShader();
}

static std::array<float, 4> premultiplied(const QColor &color)
{
    float r, g, b, a;
    color.getRgbF(&r, &g, &b, &a);
    return {r * a, g * a, b * a, a};
}

WetInkNode::WetInkNode(QQuickWindow *window)
    : m_window(window)
{
}

WetInkNode::~WetInkNode()
{
    releaseResources();
}

void WetInkNode::setView(const QRectF &itemRect, const QSize &pixelSize, const QTransform &documentToPixel)
{
    const QMatrix4x4 matrix(documentToPixel);
    if (itemRect == m_itemRect && pixelSize == m_pixelSize && matrix == m_documentToPixel) {
        return;
    }
    m_itemRect = itemRect;
    m_pixelSize = pixelSize;
    m_documentToPixel = matrix;
    m_pixelsPerUnit = std::sqrt(std::abs(documentToPixel.determinant()));
    m_viewChanged = true;
    markDirty(DirtyMaterial);
}

void WetInkNode::setItem(const HistoryItem::const_shared_ptr &item, FillShape fillShape)
{
    const auto &traits = item->traits();
    const auto &geometry = std::get<Traits::Geometry::Opt>(traits);
    const auto &stroke = std::get<Traits::Stroke::Opt>(traits);
    const auto &fill = std::get<Traits::Fill::Opt>(traits);
    const auto &shadow = std::get<Traits::Shadow::Opt>(traits);
    const auto *brush = fill ? std::get_if<Traits::Fill::Brush>(&fill.value()) : nullptr;
    const bool hasFill = brush && brush->style() != Qt::NoBrush;
    const bool hasArrow = std::get<Traits::Arrow::Opt>(traits).has_value();
    const qreal halfWidth = stroke ? stroke->pen.widthF() / 2 : 0;
    const bool flatCaps = stroke && stroke->pen.capStyle() == Qt::FlatCap;
    m_strokeColor = stroke ? stroke->pen.color() : QColor(Qt::transparent);
    m_fillColor = hasFill ? brush->color() : QColor(Qt::transparent);
    m_shadow = shadow && shadow->enabled;
    m_highlight = std::get<Traits::Highlight::Opt>(traits).has_value();

    const auto path = Traits::minPath(geometry->path);
    const int count = path.elementCount();
    // Freehand strokes only grow. Other shapes are small, so they are recreated.
    const bool canAppend = item.get() == m_item && !flatCaps && !hasArrow && !hasFill && halfWidth == m_halfWidth //
        && m_elementCount > 0 && count >= m_elementCount && QPointF(path.elementAt(m_elementCount - 1)) == m_lastElement;
    if (!canAppend) {
        restart();
        m_item = item.get();
        m_halfWidth = halfWidth;
    }

    if (stroke) {
        const auto firstInstance = m_instances.size();
        appendPath(path, m_elementCount);
        if (flatCaps && m_instances.size() > firstInstance) {
            m_instances[firstInstance].shapeB[1] += float(FlatStart);
            m_instances.back().shapeB[1] += float(FlatEnd);
        }
        if (hasArrow && count >= 2) {
            const QLineF lastLine{path.elementAt(count - 2), path.elementAt(count - 1)};
            appendPath(Traits::arrowHead(lastLine, stroke->pen.widthF()), 0);
        }
    }
    if (hasFill) {
        const auto rect = geometry->path.boundingRect();
        const float kind = fillShape == FillShape::Ellipse ? EllipseFill : RectangleFill;
        m_instances.push_back({{float(rect.center().x()), float(rect.center().y()), float(rect.width() / 2), float(rect.height() / 2)}, //
                               {1, 0, 0, kind}});
    }
    m_elementCount = count;
    m_lastElement = path.elementAt(count - 1);
    markDirty(DirtyMaterial);
}

void WetInkNode::clear()
{
    restart();
    m_item = nullptr;
}

void WetInkNode::restart()
{
    m_instances.clear();
    m_elementCount = 0;
    ++m_generation;
}

void WetInkNode::appendSegment(const QPointF &start, const QPointF &end, int caps)
{
    m_instances.push_back({{float(start.x()), float(start.y()), float(end.x()), float(end.y())}, //
                           {float(m_halfWidth), float(caps), 0, Segment}});
}

void WetInkNode::appendCubic(const QPointF &start, const QPointF &c1, const QPointF &c2, const QPointF &end, int depth)
{
    const QPointF chord = end - start;
    const qreal chordLength = std::hypot(chord.x(), chord.y());
    auto distance = [&](const QPointF &p) {
        const QPointF d = p - start;
        return chordLength > 0 ? std::abs(chord.x() * d.y() - chord.y() * d.x()) / chordLength : std::hypot(d.x(), d.y());
    };
    if (depth >= MaxCurveSubdivisionDepth || std::max(distance(c1), distance(c2)) * m_pixelsPerUnit <= CurveTolerancePixels) {
        appendSegment(start, end);
        return;
    }
    const QPointF a = (start + c1) / 2;
    const QPointF b = (c1 + c2) / 2;
    const QPointF c = (c2 + end) / 2;
    const QPointF ab = (a + b) / 2;
    const QPointF bc = (b + c) / 2;
    const QPointF middle = (ab + bc) / 2;
    appendCubic(start, a, ab, middle, depth + 1);
    appendCubic(middle, bc, c, end, depth + 1);
}

void WetInkNode::appendPath(const QPainterPath &path, int firstElement)
{
    const int count = path.elementCount();
    QPointF current = firstElement > 0 ? QPointF(path.elementAt(firstElement - 1)) : QPointF();
    for (int i = firstElement; i < count; ++i) {
        const auto &element = path.elementAt(i);
        switch (element.type) {
        case QPainterPath::MoveToElement:
            current = element;
            break;
        case QPainterPath::LineToElement:
            appendSegment(current, element);
            current = element;
            break;
        case QPainterPath::CurveToElement:
            if (i + 2 < count) {
                const QPointF end = path.elementAt(i + 2);
                appendCubic(current, element, path.elementAt(i + 1), end);
                current = end;
                i += 2;
            }
            break;
        case QPainterPath::CurveToDataElement:
            break;
        }
    }
}

void WetInkNode::prepare()
{
    m_canRender = false;
    QRhi *rhi = m_window->rhi();
    QRhiCommandBuffer *cb = commandBuffer();
    QRhiRenderTarget *rt = renderTarget();
    if (!rhi || !cb || !rt || m_instances.empty() || m_pixelSize.isEmpty()) {
        return;
    }

    auto *updates = rhi->nextResourceUpdateBatch();
    if (!m_cornerBuffer) {
        static constexpr float corners[] = {-1, -1, -1, 1, 1, -1, 1, 1};
        m_cornerBuffer.reset(rhi->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::VertexBuffer, sizeof(corners)));
        m_cornerBuffer->create();
        updates->uploadStaticBuffer(m_cornerBuffer.get(), corners);
        m_quadBuffer.reset(rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::VertexBuffer, 16 * sizeof(float)));
        m_quadBuffer->create();
        m_coverageUniforms.reset(rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, CoverageUniformsSize));
        m_coverageUniforms->create();
        m_compositeUniforms.reset(rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, CompositeUniformsSize));
        m_compositeUniforms->create();
        m_sampler.reset(rhi->newSampler(QRhiSampler::Linear,
                                        QRhiSampler::Linear,
                                        QRhiSampler::None,
                                        QRhiSampler::ClampToEdge,
                                        QRhiSampler::ClampToEdge));
        m_sampler->create();
        m_coverageBindings.reset(rhi->newShaderResourceBindings());
        m_coverageBindings->setBindings({QRhiShaderResourceBinding::uniformBuffer(0,
                                                                                  QRhiShaderResourceBinding::VertexStage
                                                                                      | QRhiShaderResourceBinding::FragmentStage,
                                                                                  m_coverageUniforms.get())});
        m_coverageBindings->create();
    }

    if (!m_coverage || m_coverage->pixelSize() != m_pixelSize) {
        m_compositePipelines[0].reset();
        m_compositePipelines[1].reset();
        m_compositeBindings.reset();
        m_coveragePipeline.reset();
        m_clearTarget.reset();
        m_clearPass.reset();
        m_preserveTarget.reset();
        m_preservePass.reset();
        m_coverage.reset(rhi->newTexture(QRhiTexture::RGBA8, m_pixelSize, 1, QRhiTexture::RenderTarget));
        if (!m_coverage->create()) {
            m_coverage.reset();
            updates->release();
            return;
        }
        const QRhiTextureRenderTargetDescription description{QRhiColorAttachment(m_coverage.get())};
        m_clearTarget.reset(rhi->newTextureRenderTarget(description));
        m_clearPass.reset(m_clearTarget->newCompatibleRenderPassDescriptor());
        m_clearTarget->setRenderPassDescriptor(m_clearPass.get());
        m_clearTarget->create();
        m_preserveTarget.reset(rhi->newTextureRenderTarget(description, QRhiTextureRenderTarget::PreserveColorContents));
        m_preservePass.reset(m_preserveTarget->newCompatibleRenderPassDescriptor());
        m_preserveTarget->setRenderPassDescriptor(m_preservePass.get());
        m_preserveTarget->create();
        m_compositeBindings.reset(rhi->newShaderResourceBindings());
        m_compositeBindings->setBindings(
            {QRhiShaderResourceBinding::uniformBuffer(0,
                                                      QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage,
                                                      m_compositeUniforms.get()),
             QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage, m_coverage.get(), m_sampler.get())});
        m_compositeBindings->create();
        m_drawnCount = 0;
    }

    if (!m_coveragePipeline) {
        m_coveragePipeline.reset(rhi->newGraphicsPipeline());
        QRhiGraphicsPipeline::TargetBlend blend;
        blend.enable = true;
        blend.opColor = QRhiGraphicsPipeline::Max;
        blend.opAlpha = QRhiGraphicsPipeline::Max;
        m_coveragePipeline->setTargetBlends({blend});
        m_coveragePipeline->setTopology(QRhiGraphicsPipeline::TriangleStrip);
        m_coveragePipeline->setShaderStages({{QRhiShaderStage::Vertex, loadShader(u"wetinkcoverage.vert"_s)},
                                             {QRhiShaderStage::Fragment, loadShader(u"wetinkcoverage.frag"_s)}});
        QRhiVertexInputLayout layout;
        layout.setBindings({{2 * sizeof(float)}, {sizeof(Instance), QRhiVertexInputBinding::PerInstance}});
        layout.setAttributes({{0, 0, QRhiVertexInputAttribute::Float2, 0},
                              {1, 1, QRhiVertexInputAttribute::Float4, 0},
                              {1, 2, QRhiVertexInputAttribute::Float4, 4 * sizeof(float)}});
        m_coveragePipeline->setVertexInputLayout(layout);
        m_coveragePipeline->setShaderResourceBindings(m_coverageBindings.get());
        m_coveragePipeline->setRenderPassDescriptor(m_preservePass.get());
        if (!m_coveragePipeline->create()) {
            m_coveragePipeline.reset();
            updates->release();
            return;
        }
    }

    auto *renderPass = rt->renderPassDescriptor();
    if (!m_compositePass || !m_compositePass->isCompatible(renderPass) || m_compositeSampleCount != rt->sampleCount()) {
        m_compositePipelines[0].reset();
        m_compositePipelines[1].reset();
        m_compositePass.reset(renderPass->newCompatibleRenderPassDescriptor());
        m_compositeSampleCount = rt->sampleCount();
    }
    auto &compositePipeline = m_compositePipelines[m_highlight];
    if (!compositePipeline) {
        compositePipeline.reset(rhi->newGraphicsPipeline());
        QRhiGraphicsPipeline::TargetBlend blend;
        blend.enable = true;
        if (m_highlight) {
            blend.opColor = QRhiGraphicsPipeline::Min;
            blend.opAlpha = QRhiGraphicsPipeline::Min;
        } else {
            blend.srcColor = QRhiGraphicsPipeline::One;
            blend.dstColor = QRhiGraphicsPipeline::OneMinusSrcAlpha;
            blend.srcAlpha = QRhiGraphicsPipeline::One;
            blend.dstAlpha = QRhiGraphicsPipeline::OneMinusSrcAlpha;
        }
        compositePipeline->setTargetBlends({blend});
        compositePipeline->setFlags(QRhiGraphicsPipeline::UsesScissor);
        compositePipeline->setSampleCount(m_compositeSampleCount);
        compositePipeline->setTopology(QRhiGraphicsPipeline::TriangleStrip);
        compositePipeline->setShaderStages({{QRhiShaderStage::Vertex, loadShader(u"wetinkcomposite.vert"_s)},
                                            {QRhiShaderStage::Fragment, loadShader(u"wetinkcomposite.frag"_s)}});
        QRhiVertexInputLayout layout;
        layout.setBindings({{4 * sizeof(float)}});
        layout.setAttributes({{0, 0, QRhiVertexInputAttribute::Float2, 0}, {0, 1, QRhiVertexInputAttribute::Float2, 2 * sizeof(float)}});
        compositePipeline->setVertexInputLayout(layout);
        compositePipeline->setShaderResourceBindings(m_compositeBindings.get());
        compositePipeline->setRenderPassDescriptor(m_compositePass.get());
        if (!compositePipeline->create()) {
            compositePipeline.reset();
            updates->release();
            return;
        }
    }

    if (m_generation != m_uploadedGeneration) {
        m_uploadedGeneration = m_generation;
        m_uploadedCount = 0;
        m_drawnCount = 0;
    }
    if (m_viewChanged) {
        m_viewChanged = false;
        m_drawnCount = 0;
    }
    const auto count = m_instances.size();
    if (!m_instanceBuffer || m_instanceBuffer->size() < count * sizeof(Instance)) {
        const auto capacity = std::bit_ceil(std::max<size_t>(count, 256)) * sizeof(Instance);
        m_instanceBuffer.reset(rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::VertexBuffer, quint32(capacity)));
        m_instanceBuffer->create();
        m_uploadedCount = 0;
    }
    if (m_uploadedCount < count) {
        updates->uploadStaticBuffer(m_instanceBuffer.get(),
                                    quint32(m_uploadedCount * sizeof(Instance)),
                                    quint32((count - m_uploadedCount) * sizeof(Instance)),
                                    m_instances.data() + m_uploadedCount);
        m_uploadedCount = count;
    }

    const float width = m_pixelSize.width();
    const float height = m_pixelSize.height();
    const float shadowAlpha = 0.5;
    {
        QMatrix4x4 pixelToClip = rhi->clipSpaceCorrMatrix();
        pixelToClip.ortho(0, width, height, 0, -1, 1);
        const float blur = m_shadow ? std::round(Traits::Shadow::radius * m_pixelsPerUnit) + 1 : 0;
        const float params[] = {blur,
                                m_shadow ? shadowAlpha * float(m_strokeColor.alphaF()) : 0,
                                m_shadow ? shadowAlpha * float(m_fillColor.alphaF()) : 0,
                                float(m_pixelsPerUnit)};
        updates->updateDynamicBuffer(m_coverageUniforms.get(), 0, 64, m_documentToPixel.constData());
        updates->updateDynamicBuffer(m_coverageUniforms.get(), 64, 64, pixelToClip.constData());
        updates->updateDynamicBuffer(m_coverageUniforms.get(), 128, 16, params);
    }
    {
        const QMatrix4x4 matrix = *projectionMatrix() * *this->matrix();
        const auto stroke = premultiplied(m_strokeColor);
        const auto fill = premultiplied(m_fillColor);
        const QTransform documentToPixel = m_documentToPixel.toTransform();
        const QPointF shadowOffset = documentToPixel.map(QPointF(Traits::Shadow::xOffset, Traits::Shadow::yOffset)) - documentToPixel.map(QPointF());
        const float offset[] = {float(shadowOffset.x()) / width, float(shadowOffset.y()) / height, 0, 0};
        const float options[] = {rhi->isYUpInFramebuffer() ? 1.0f : 0.0f, float(inheritedOpacity()), m_highlight ? 1.0f : 0.0f, 0};
        updates->updateDynamicBuffer(m_compositeUniforms.get(), 0, 64, matrix.constData());
        updates->updateDynamicBuffer(m_compositeUniforms.get(), 64, 16, stroke.data());
        updates->updateDynamicBuffer(m_compositeUniforms.get(), 80, 16, fill.data());
        updates->updateDynamicBuffer(m_compositeUniforms.get(), 96, 16, offset);
        updates->updateDynamicBuffer(m_compositeUniforms.get(), 112, 16, options);

        const float l = m_itemRect.left();
        const float t = m_itemRect.top();
        const float r = m_itemRect.right();
        const float b = m_itemRect.bottom();
        const float quad[] = {l, t, 0, 0, l, b, 0, 1, r, t, 1, 0, r, b, 1, 1};
        updates->updateDynamicBuffer(m_quadBuffer.get(), 0, sizeof(quad), quad);
    }

    if (m_drawnCount < count) {
        auto *target = m_drawnCount == 0 ? m_clearTarget.get() : m_preserveTarget.get();
        cb->beginPass(target, Qt::transparent, {1.0f, 0}, updates);
        updates = nullptr;
        cb->setGraphicsPipeline(m_coveragePipeline.get());
        cb->setViewport({0, 0, width, height});
        cb->setShaderResources(m_coverageBindings.get());
        const QRhiCommandBuffer::VertexInput inputs[] = {{m_cornerBuffer.get(), 0},
                                                         {m_instanceBuffer.get(), quint32(m_drawnCount * sizeof(Instance))}};
        cb->setVertexInput(0, 2, inputs);
        cb->draw(4, quint32(count - m_drawnCount));
        cb->endPass();
        m_drawnCount = count;
    }
    if (updates) {
        cb->resourceUpdate(updates);
    }
    m_canRender = true;
}

void WetInkNode::render(const RenderState *state)
{
    if (!m_canRender) {
        return;
    }
    QRhiCommandBuffer *cb = commandBuffer();
    const QSize outputSize = renderTarget()->pixelSize();
    cb->setGraphicsPipeline(m_compositePipelines[m_highlight].get());
    cb->setViewport({0, 0, float(outputSize.width()), float(outputSize.height())});
    const QRect scissor = state->scissorEnabled() ? state->scissorRect() : QRect(QPoint(), outputSize);
    cb->setScissor({scissor.x(), scissor.y(), scissor.width(), scissor.height()});
    cb->setShaderResources(m_compositeBindings.get());
    const QRhiCommandBuffer::VertexInput input{m_quadBuffer.get(), 0};
    cb->setVertexInput(0, 1, &input);
    cb->draw(4);
}

void WetInkNode::releaseResources()
{
    m_compositePipelines[0].reset();
    m_compositePipelines[1].reset();
    m_compositePass.reset();
    m_compositeBindings.reset();
    m_coveragePipeline.reset();
    m_coverageBindings.reset();
    m_clearTarget.reset();
    m_clearPass.reset();
    m_preserveTarget.reset();
    m_preservePass.reset();
    m_coverage.reset();
    m_sampler.reset();
    m_instanceBuffer.reset();
    m_cornerBuffer.reset();
    m_quadBuffer.reset();
    m_coverageUniforms.reset();
    m_compositeUniforms.reset();
    m_uploadedCount = 0;
    m_drawnCount = 0;
}

QSGRenderNode::StateFlags WetInkNode::changedStates() const
{
    return ViewportState | ScissorState | BlendState;
}

QSGRenderNode::RenderingFlags WetInkNode::flags() const
{
    return BoundedRectRendering | NoExternalRendering;
}

QRectF WetInkNode::rect() const
{
    return m_itemRect;
}
