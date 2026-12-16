/*
 * SPDX-License-Identifier: LGPL-2.0-or-later
 */

#pragma once

#include "history.h"

#include <QColor>
#include <QMatrix4x4>
#include <QSGRenderNode>

#include <memory>
#include <vector>

class QQuickWindow;
class QRhiBuffer;
class QRhiGraphicsPipeline;
class QRhiRenderPassDescriptor;
class QRhiSampler;
class QRhiShaderResourceBindings;
class QRhiTexture;
class QRhiTextureRenderTarget;

/*
 * Draws the item that is being drawn with the GPU, so input events don't need to repaint
 * and upload annotation images. Supports items for which AnnotationDocumentPrivate::canBeLive() is true.
 *
 * Stroke segments and fills are drawn as signed distance fields into a coverage texture
 * with max blending, so overlapping parts of a stroke aren't blended twice.
 * Only new segments are drawn into it while the stroke grows.
 * The coverage is then colored and drawn over the annotations.
 */
class WetInkNode : public QSGRenderNode
{
public:
    enum class FillShape {
        Rectangle,
        Ellipse,
    };

    explicit WetInkNode(QQuickWindow *window);
    ~WetInkNode() override;

    // pixelSize is the size of the coverage texture, which is stretched over itemRect.
    void setView(const QRectF &itemRect, const QSize &pixelSize, const QTransform &documentToPixel);
    void setItem(const HistoryItem::const_shared_ptr &item, FillShape fillShape);
    void clear();

    void prepare() override;
    void render(const RenderState *state) override;
    void releaseResources() override;
    StateFlags changedStates() const override;
    RenderingFlags flags() const override;
    QRectF rect() const override;

private:
    struct Instance {
        float shapeA[4];
        float shapeB[4];
    };
    enum Kind {
        Segment = 0,
        RectangleFill = 1,
        EllipseFill = 2,
    };
    enum CapFlag {
        FlatStart = 1,
        FlatEnd = 2,
    };

    void appendSegment(const QPointF &start, const QPointF &end, int caps = 0);
    void appendCubic(const QPointF &start, const QPointF &c1, const QPointF &c2, const QPointF &end, int depth = 0);
    void appendPath(const QPainterPath &path, int firstElement);
    void restart();

    QQuickWindow *const m_window;

    // Set while synchronizing with the item.
    QRectF m_itemRect;
    QSize m_pixelSize;
    QMatrix4x4 m_documentToPixel;
    qreal m_pixelsPerUnit = 1;
    const HistoryItem *m_item = nullptr;
    int m_elementCount = 0;
    QPointF m_lastElement;
    qreal m_halfWidth = 0;
    std::vector<Instance> m_instances;
    // Incremented when instances were replaced instead of appended.
    quint64 m_generation = 0;
    bool m_viewChanged = true;
    QColor m_strokeColor;
    QColor m_fillColor;
    bool m_shadow = false;
    bool m_highlight = false;

    // Render thread state.
    std::unique_ptr<QRhiBuffer> m_cornerBuffer;
    std::unique_ptr<QRhiBuffer> m_instanceBuffer;
    std::unique_ptr<QRhiBuffer> m_coverageUniforms;
    std::unique_ptr<QRhiBuffer> m_quadBuffer;
    std::unique_ptr<QRhiBuffer> m_compositeUniforms;
    std::unique_ptr<QRhiSampler> m_sampler;
    std::unique_ptr<QRhiTexture> m_coverage;
    std::unique_ptr<QRhiRenderPassDescriptor> m_clearPass;
    std::unique_ptr<QRhiTextureRenderTarget> m_clearTarget;
    std::unique_ptr<QRhiRenderPassDescriptor> m_preservePass;
    std::unique_ptr<QRhiTextureRenderTarget> m_preserveTarget;
    std::unique_ptr<QRhiShaderResourceBindings> m_coverageBindings;
    std::unique_ptr<QRhiGraphicsPipeline> m_coveragePipeline;
    std::unique_ptr<QRhiShaderResourceBindings> m_compositeBindings;
    std::unique_ptr<QRhiRenderPassDescriptor> m_compositePass;
    int m_compositeSampleCount = 0;
    std::unique_ptr<QRhiGraphicsPipeline> m_compositePipelines[2];
    quint64 m_uploadedGeneration = 0;
    size_t m_uploadedCount = 0;
    size_t m_drawnCount = 0;
    bool m_canRender = false;
};
