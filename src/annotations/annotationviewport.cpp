/*
 *  SPDX-FileCopyrightText: 2022 Marco Martin <mart@kde.org>
 *  SPDX-License-Identifier: LGPL-2.0-or-later
 */

#include "annotationviewport.h"
#include "wetinknode.h"
#include "annotationdocument_p.h"
#include "utils.h"

#include <QCursor>
#include <QLineF>
#include <QMutex>
#include <QTimer>
#include <QPainter>
#include <QQuickWindow>
#include <QSGGeometry>
#include <QSGGeometryNode>
#include <QSGTextureMaterial>
#include <QSGMaterialShader>
#include <QSGImageNode>
#include <QSGTexture>
#include <QScreen>

using namespace Qt::StringLiterals;

static QList<AnnotationViewport *> s_viewportInstances{};
static bool s_synchronizingAnyPressed = false;
static bool s_isAnyPressed = false;

using QMatrix4x4Data = float[4][4];

struct DataInfo {
    size_t offet;
    size_t size;
};

struct UniformData {
    using Ptr = std::shared_ptr<UniformData>;
    enum class DirtyFlag {
        None = 0,
        ColorMatrix = 1,
        Gamma = 1 << 1,
        Tone = 1 << 2,
        ImageRect = 1 << 3,
    };
    Q_DECLARE_FLAGS(DirtyFlags, DirtyFlag)
    static constexpr DataInfo qt_Matrix_info{0uz, sizeof(QMatrix4x4Data)};
    static constexpr DataInfo colorMatrix_info{qt_Matrix_info.offet + qt_Matrix_info.size, sizeof(QMatrix4x4Data)};
    static constexpr DataInfo tone_info{colorMatrix_info.offet + colorMatrix_info.size, sizeof(QVector4D)};
    static constexpr DataInfo imageRect_info{tone_info.offet + tone_info.size, sizeof(QVector4D)};
    static constexpr DataInfo gamma_info{imageRect_info.offet + imageRect_info.size, sizeof(float)};
    static constexpr DataInfo qt_Opacity_info{gamma_info.offet + gamma_info.size, sizeof(float)};

    QMatrix4x4 colorMatrix;
    // Shadows, highlights and vignette.
    QVector4D tone;
    // The part of the canvas in the texture, in fractions of the canvas size: x, y, width, height.
    QVector4D imageRect{0, 0, 1, 1};
    float gamma = 1.0f;
    // For keeping track of which data changed
    DirtyFlags dirtyFlags = DirtyFlag::None;
};

Q_DECLARE_OPERATORS_FOR_FLAGS(UniformData::DirtyFlags)

class BaseImageMaterialShader : public QSGMaterialShader
{
public:
    BaseImageMaterialShader()
    {
        setShaderFileName(VertexStage, ":/qt/qml/org/kde/kquickimageeditor/private/coloradjustment.vert.qsb"_L1);
        setShaderFileName(FragmentStage, ":/qt/qml/org/kde/kquickimageeditor/private/coloradjustment.frag.qsb"_L1);
    }
    bool updateUniformData(RenderState &state, QSGMaterial *newMaterial, QSGMaterial *oldMaterial) override;
    void updateSampledImage(RenderState &state, int binding, QSGTexture **sampledTexture, QSGMaterial *newMaterial, QSGMaterial *oldMaterial) override;
};

class BaseImageMaterial : public QSGTextureMaterial
{
public:
    UniformData::Ptr uniformData;

    BaseImageMaterial(const UniformData::Ptr &uniformData)
        : uniformData(uniformData)
    {
    }
    ~BaseImageMaterial() override
    {
        delete texture();
    }
    QSGMaterialType *type() const override
    {
        static QSGMaterialType type;
        return &type;
    }
    QSGMaterialShader *createShader(QSGRendererInterface::RenderMode renderMode [[maybe_unused]]) const override
    {
        return new BaseImageMaterialShader;
    }
    int compare(const QSGMaterial *o) const override
    {
        if (auto cmp = QSGTextureMaterial::compare(o); cmp != 0) {
            return cmp;
        }
        auto other = static_cast<const BaseImageMaterial *>(o);
        if (auto diff = uniformData->gamma - other->uniformData->gamma; diff != 0) {
            return diff < 0 ? -1 : 1;
        }
        for (int i = 0; i < 4; ++i) {
            if (auto diff = uniformData->tone[i] - other->uniformData->tone[i]; diff != 0) {
                return diff < 0 ? -1 : 1;
            }
            if (auto diff = uniformData->imageRect[i] - other->uniformData->imageRect[i]; diff != 0) {
                return diff < 0 ? -1 : 1;
            }
        }
        auto diffMatrix = uniformData->colorMatrix - other->uniformData->colorMatrix;
        auto matrixData = diffMatrix.constData();
        for (int i = 0; i < 16; ++i) {
            if (auto diff = matrixData[i]; diff != 0) {
                return diff < 0 ? -1 : 1;
            }
        }
        return 0;
    }
};

bool BaseImageMaterialShader::updateUniformData(RenderState &state, QSGMaterial *newMaterial, QSGMaterial *oldMaterial)
{
    bool changed = false;
    auto uniformBuffer = state.uniformData();
    const auto uniformData = uniformBuffer->data();

    if (state.isMatrixDirty()) {
        const QMatrix4x4 qt_Matrix = state.combinedMatrix();
        memcpy(uniformData + UniformData::qt_Matrix_info.offet, //
               qt_Matrix.constData(),
               UniformData::qt_Matrix_info.size);
        changed = true;
    }

    auto baseImageMaterial = static_cast<BaseImageMaterial *>(newMaterial);
    bool materialChanged = oldMaterial != newMaterial;
    auto &dirty = baseImageMaterial->uniformData->dirtyFlags;
    if (materialChanged || dirty != UniformData::DirtyFlag::None) {
        if (materialChanged || dirty.testFlag(UniformData::DirtyFlag::ColorMatrix)) {
            memcpy(uniformData + UniformData::colorMatrix_info.offet, //
                   baseImageMaterial->uniformData->colorMatrix.constData(),
                   UniformData::colorMatrix_info.size);
            dirty.setFlag(UniformData::DirtyFlag::ColorMatrix, false);
        }
        if (materialChanged || dirty.testFlag(UniformData::DirtyFlag::Gamma)) {
            memcpy(uniformData + UniformData::gamma_info.offet, //
                   &baseImageMaterial->uniformData->gamma,
                   UniformData::gamma_info.size);
            dirty.setFlag(UniformData::DirtyFlag::Gamma, false);
        }
        if (materialChanged || dirty.testFlag(UniformData::DirtyFlag::Tone)) {
            memcpy(uniformData + UniformData::tone_info.offet, &baseImageMaterial->uniformData->tone, UniformData::tone_info.size);
            dirty.setFlag(UniformData::DirtyFlag::Tone, false);
        }
        if (materialChanged || dirty.testFlag(UniformData::DirtyFlag::ImageRect)) {
            memcpy(uniformData + UniformData::imageRect_info.offet, &baseImageMaterial->uniformData->imageRect, UniformData::imageRect_info.size);
            dirty.setFlag(UniformData::DirtyFlag::ImageRect, false);
        }
        changed = true;
    }

    if (state.isOpacityDirty()) {
        const float qt_Opacity = state.opacity();
        memcpy(uniformData + UniformData::qt_Opacity_info.offet, //
               &qt_Opacity,
               UniformData::qt_Opacity_info.size);
        changed = true;
    }
    return changed;
}

void BaseImageMaterialShader::updateSampledImage(RenderState &renderState [[maybe_unused]], int binding, QSGTexture **sampledTexture, QSGMaterial *newMaterial, QSGMaterial *oldMaterial [[maybe_unused]])
{
    if (binding == 1) {
        auto *material = static_cast<BaseImageMaterial *>(newMaterial);
        auto *materialTexture = material->texture();
        materialTexture->setFiltering(material->filtering());
        materialTexture->setMipmapFiltering(material->mipmapFiltering());
        materialTexture->setHorizontalWrapMode(material->horizontalWrapMode());
        materialTexture->setVerticalWrapMode(material->verticalWrapMode());
        materialTexture->commitTextureOperations(renderState.rhi(), renderState.resourceUpdateBatch());
        *sampledTexture = materialTexture;
    }
}

class BaseImageNode : public QSGGeometryNode
{
    QRectF m_rect;
    static constexpr QRectF m_normalizedSourceRect{0.0, 0.0, 1.0, 1.0};

public:

    BaseImageNode(const UniformData::Ptr &uniformData)
    {
        setMaterial(new BaseImageMaterial(uniformData));
        setFlag(OwnsMaterial, true);

        QSGGeometry *g = new QSGGeometry(QSGGeometry::defaultAttributes_TexturedPoint2D(), 4);
        QSGGeometry::updateTexturedRectGeometry(g, QRect(), QRect());
        setGeometry(g);
        setFlag(OwnsGeometry, true);
    }

    void setRect(const QRectF &rect)
    {
        if (rect == m_rect) {
            return;
        }
        m_rect = rect;
        QSGGeometry::updateTexturedRectGeometry(geometry(), rect, m_normalizedSourceRect);
        markDirty(DirtyGeometry);
    }

    const UniformData::Ptr &uniformData() const
    {
        return static_cast<BaseImageMaterial *>(material())->uniformData;
    }

    QSGTexture *texture() const
    {
        return static_cast<BaseImageMaterial *>(material())->texture();
    }

    void setTexture(QSGTexture *texture)
    {
        auto *m = static_cast<BaseImageMaterial *>(material());
        delete m->texture();
        m->setTexture(texture);
        markDirty(DirtyMaterial);
    }
};

class AnnotationViewportPrivate
{
public:
    AnnotationViewport *const q = nullptr;
    QPointer<AnnotationDocument> document;
    QRectF viewportRect;
    QPointF localHoverPosition;
    QPointF localPressPosition;
    QPointF lastDocumentPressPos;
    bool isHovered = false;
    bool isPressed = false;
    bool allowDraggingSelection = false;
    bool acceptKeyReleaseEvents = false;
    QPainterPath hoveredMousePath;
    bool updateBaseImageTexture = true;
    // Device pixels per canvas logical unit that the base image texture was made for.
    qreal baseImageTextureScale = 0;
    // The base image texture's contents, with a device pixel ratio of baseImageTextureScale.
    // Highlighters are painted over it, so they match the base image node around them.
    QImage baseImageView;
    // In canvas logical coordinates.
    QPointF baseImageViewOrigin;
    // The canvas base image that the base image texture was made from.
    qint64 baseImageTextureCacheKey = 0;
    // Waits for zooming to settle before remaking the base image texture at the new scale.
    QTimer *const baseImageRescaleTimer;
    UniformData::Ptr uniformData = std::make_shared<UniformData>();

    // Annotations rendered at screen resolution for the visible part of the canvas.
    QImage annotationsView;
    // In device pixels: canvas logical coordinates multiplied by annotationsViewScale.
    QRect annotationsViewRect;
    qreal annotationsViewScale = 0;
    QMatrix4x4 annotationsViewRenderTransform;
    // Untransformed document coordinates.
    QRegion annotationsDirtyRegion;

    qreal lastSceneScale = 0;
    QRectF lastClipRect;
    QMetaObject::Connection afterAnimatingConnection;

    AnnotationViewportPrivate(AnnotationViewport *q)
        : q(q)
        , baseImageRescaleTimer(new QTimer(q))
    {
        baseImageRescaleTimer->setSingleShot(true);
        baseImageRescaleTimer->setInterval(BaseImageRescaleDelay);
        QObject::connect(baseImageRescaleTimer, &QTimer::timeout, q, [this] {
            // The first texture is made at the right scale without waiting.
            if (qFuzzyCompare(wantedBaseImageTextureScale(), baseImageTextureScale)) {
                return;
            }
            updateBaseImageTexture = true;
            this->q->update();
        });
    }

    static constexpr std::chrono::milliseconds BaseImageRescaleDelay{200};

    qreal sceneScale() const
    {
        return QLineF(q->mapToScene({0, 0}), q->mapToScene({1, 0})).length();
    }
    qreal wantedBaseImageTextureScale() const
    {
        if (!document || !q->window()) {
            return 0;
        }
        return std::min(sceneScale() * q->window()->effectiveDevicePixelRatio(), document->imageDpr());
    }
    void checkViewChanged();
    // Remake the base image texture if the canvas base image changed.
    void checkBaseImageChanged();

    QPointF inputOffset() const;
    bool shouldIgnoreInput() const;
    void setHoverPosition(const QPointF &point);
    void setHovered(bool hovered);
    void setPressPosition(const QPointF &point);
    void setPressed(bool pressed);
    void setAnyPressed();
    void setHoveredMousePath(const QPainterPath &path);
    void setCursorForToolType();
    // Sets shadows, highlights or vignette, by their index in UniformData::tone.
    void setTone(int index, qreal value);
};

QPointF AnnotationViewportPrivate::inputOffset() const
{
    return viewportRect.topLeft();
}

class AnnotationViewportNode : public QSGNode
{
    BaseImageNode *m_baseImageNode;
    QSGImageNode *m_annotationsNode;
    // Only in the tree while an item is drawn by it.
    std::unique_ptr<WetInkNode> m_wetInkNode;

public:
    AnnotationViewportNode(BaseImageNode *baseImageNode, QSGImageNode *annotationsNode)
        : QSGNode()
        , m_baseImageNode(baseImageNode)
        , m_annotationsNode(annotationsNode)
    {
        appendChildNode(baseImageNode);
        annotationsNode->setOwnsTexture(true);
    }
    BaseImageNode *baseImageNode() const
    {
        return m_baseImageNode;
    }
    QSGImageNode *annotationsNode() const
    {
        return m_annotationsNode;
    }
    ~AnnotationViewportNode() override
    {
        hideWetInk();
    }
    void showAnnotations()
    {
        if (m_annotationsNode->parent() == this) {
            return;
        }
        if (m_wetInkNode && m_wetInkNode->parent() == this) {
            insertChildNodeBefore(m_annotationsNode, m_wetInkNode.get());
        } else {
            appendChildNode(m_annotationsNode);
        }
    }
    WetInkNode *showWetInk(QQuickWindow *window)
    {
        if (!m_wetInkNode) {
            m_wetInkNode = std::make_unique<WetInkNode>(window);
            m_wetInkNode->setFlag(OwnedByParent, false);
        }
        if (m_wetInkNode->parent() != this) {
            appendChildNode(m_wetInkNode.get());
        }
        return m_wetInkNode.get();
    }
    bool isWetInkShown() const
    {
        return m_wetInkNode && m_wetInkNode->parent() == this;
    }
    void hideWetInk()
    {
        if (isWetInkShown()) {
            removeChildNode(m_wetInkNode.get());
            m_wetInkNode->clear();
        }
    }
};

AnnotationViewport::AnnotationViewport(QQuickItem *parent)
    : QQuickItem(parent)
    , d(std::make_unique<AnnotationViewportPrivate>(this))
{
    s_viewportInstances.append(this);
    setFlags({ItemIsFocusScope, ItemHasContents, ItemIsViewport, ItemObservesViewport});
    setAcceptHoverEvents(true);
    setAcceptedMouseButtons(Qt::LeftButton);
}

AnnotationViewport::~AnnotationViewport() noexcept
{
    d->setPressed(false);
    s_viewportInstances.removeOne(this);
}

QRectF AnnotationViewport::viewportRect() const
{
    return d->viewportRect;
}

void AnnotationViewport::setViewportRect(const QRectF &rect)
{
    if (rect == d->viewportRect) {
        return;
    }
    d->viewportRect = rect;
    Q_EMIT viewportRectChanged();
    d->updateBaseImageTexture = true;
    d->annotationsView = {};
    update();
}

AnnotationDocument *AnnotationViewport::document() const
{
    return d->document;
}

void AnnotationViewport::setDocument(AnnotationDocument *doc)
{
    if (d->document == doc) {
        return;
    }

    if (d->document) {
        disconnect(d->document, nullptr, this, nullptr);
    }

    d->document = doc;
    d->annotationsView = {};
    if (!doc) {
        Q_EMIT documentChanged();
        update();
        return;
    }
    connect(doc, &AnnotationDocument::repaintNeeded, this, [this](AnnotationDocument::RepaintTypes types) {
        if (types.testFlag(AnnotationDocument::RepaintType::BaseImage)) {
            // The canvas may have changed already, so the next frame needs the new base image.
            polish();
        }
    });
    connect(doc, &AnnotationDocument::repainted, this, [this](AnnotationDocument::RepaintTypes types) {
        if (types.testFlag(AnnotationDocument::RepaintType::BaseImage)) {
            d->checkBaseImageChanged();
        }
    });
    connect(doc, &AnnotationDocument::annotationsRegionChanged, this, [this](const QRegion &documentRegion) {
        d->annotationsDirtyRegion += documentRegion;
        update();
    });
    connect(doc, &AnnotationDocument::liveItemChanged, this, qOverload<>(&QQuickItem::update));
    connect(doc->tool(), &AnnotationTool::typeChanged, this, [this] {
        d->setCursorForToolType();
    });
    Q_EMIT documentChanged();
    update();
}

QPointF AnnotationViewport::hoverPosition() const
{
    return d->localHoverPosition;
}

void AnnotationViewportPrivate::setHoverPosition(const QPointF &point)
{
    if (localHoverPosition == point) {
        return;
    }
    localHoverPosition = point;
    Q_EMIT q->hoverPositionChanged();
}

bool AnnotationViewport::isHovered() const
{
    return d->isHovered;
}

void AnnotationViewportPrivate::setHovered(bool hovered)
{
    if (isHovered == hovered) {
        return;
    }

    isHovered = hovered;
    Q_EMIT q->hoveredChanged();
}

void setHovered(bool hovered);

QPointF AnnotationViewport::pressPosition() const
{
    return d->localPressPosition;
}

void AnnotationViewportPrivate::setPressPosition(const QPointF &point)
{
    if (localPressPosition == point) {
        return;
    }
    localPressPosition = point;
    Q_EMIT q->pressPositionChanged();
}

bool AnnotationViewport::isPressed() const
{
    return d->isPressed;
}

void AnnotationViewportPrivate::setPressed(bool pressed)
{
    if (isPressed == pressed) {
        return;
    }

    isPressed = pressed;
    Q_EMIT q->pressedChanged();
    setAnyPressed();
}

bool AnnotationViewport::isAnyPressed() const
{
    return s_isAnyPressed;
}

void AnnotationViewportPrivate::setAnyPressed()
{
    if (s_synchronizingAnyPressed || s_isAnyPressed == isPressed) {
        return;
    }
    s_synchronizingAnyPressed = true;
    // If pressed is true, anyPressed is guaranteed to be true.
    // If pressed is false, anyPressed may still be true if another viewport is pressed.
    const bool oldAnyPressed = s_isAnyPressed;
    if (isPressed) {
        s_isAnyPressed = isPressed;
    } else {
        for (const auto viewport : std::as_const(s_viewportInstances)) {
            s_isAnyPressed = viewport->isPressed();
            if (s_isAnyPressed) {
                break;
            }
        }
    }
    // Don't emit if s_isAnyPressed still hasn't changed
    if (oldAnyPressed != s_isAnyPressed) {
        for (const auto viewport : std::as_const(s_viewportInstances)) {
            Q_EMIT viewport->anyPressedChanged();
        }
    }
    s_synchronizingAnyPressed = false;
}

QPainterPath AnnotationViewport::hoveredMousePath() const
{
    return d->hoveredMousePath;
}

void AnnotationViewportPrivate::setHoveredMousePath(const QPainterPath &path)
{
    if (path == hoveredMousePath) {
        return;
    }
    hoveredMousePath = path;
    Q_EMIT q->hoveredMousePathChanged();
}

QMatrix4x4 AnnotationViewport::colorMatrix() const
{
    return d->uniformData->colorMatrix;
}

void AnnotationViewport::setColorMatrix(const QMatrix4x4 &matrix)
{
    if (qFuzzyCompare(d->uniformData->colorMatrix, matrix)) {
        return;
    }
    d->uniformData->colorMatrix = matrix;
    d->uniformData->dirtyFlags.setFlag(UniformData::DirtyFlag::ColorMatrix, true);
    update();
    Q_EMIT colorMatrixChanged();
}

qreal AnnotationViewport::gammaAdjustment() const
{
    // we invert because gamma stored as an inverted power
    return 1.0 / d->uniformData->gamma;
}

void AnnotationViewport::setGammaAdjustment(qreal gammaAdjustment)
{
    // we invert because gamma is applied inversely in linear colorspaces
    const auto inv = 1.0 / gammaAdjustment;
    if (!std::isfinite(inv) || Utils::fuzzyCompareF32(d->uniformData->gamma, inv)) {
        return;
    }
    d->uniformData->gamma = inv;
    d->uniformData->dirtyFlags.setFlag(UniformData::DirtyFlag::Gamma, true);
    update();
    Q_EMIT gammaAdjustmentChanged();
}

qreal AnnotationViewport::shadowsAdjustment() const
{
    return d->uniformData->tone.x();
}

void AnnotationViewport::setShadowsAdjustment(qreal shadows)
{
    d->setTone(0, shadows);
}

qreal AnnotationViewport::highlightsAdjustment() const
{
    return d->uniformData->tone.y();
}

void AnnotationViewport::setHighlightsAdjustment(qreal highlights)
{
    d->setTone(1, highlights);
}

qreal AnnotationViewport::vignetteAdjustment() const
{
    return d->uniformData->tone.z();
}

void AnnotationViewport::setVignetteAdjustment(qreal vignette)
{
    d->setTone(2, vignette);
}

void AnnotationViewportPrivate::setTone(int index, qreal value)
{
    if (!std::isfinite(value) || Utils::fuzzyCompareF32(uniformData->tone[index], value)) {
        return;
    }
    uniformData->tone[index] = value;
    uniformData->dirtyFlags.setFlag(UniformData::DirtyFlag::Tone, true);
    q->update();
    Q_EMIT q->toneAdjustmentChanged();
}

void AnnotationViewport::hoverEnterEvent(QHoverEvent *event)
{
    if (d->shouldIgnoreInput()) {
        QQuickItem::hoverEnterEvent(event);
        return;
    }
    auto position = Utils::dprRound(event->position(), window()->devicePixelRatio());
    d->setHoverPosition(position);
    d->setHovered(true);
}

void AnnotationViewport::hoverMoveEvent(QHoverEvent *event)
{
    if (d->shouldIgnoreInput()) {
        QQuickItem::hoverMoveEvent(event);
        return;
    }
    auto position = Utils::dprRound(event->position(), window()->devicePixelRatio());
    d->setHoverPosition(position);

    if (d->document->tool()->type() == AnnotationTool::SelectTool) {
        auto margin = 4;
        QRectF forgivingRect{position, QSizeF{0, 0}};
        forgivingRect.adjust(-margin, -margin, margin, margin);
        auto transform = d->document->d->inputTransform;
        auto [dx, dy] = d->inputOffset();
        transform.translate(dx, dy);
        if (auto item = d->document->d->itemAt(transform.mapRect(forgivingRect))) {
            auto &interactive = std::get<Traits::Interactive::Opt>(item->traits());
            d->setHoveredMousePath(interactive->path);
        } else {
            d->setHoveredMousePath({});
        }
    } else {
        d->setHoveredMousePath({});
    }
}

void AnnotationViewport::hoverLeaveEvent(QHoverEvent *event)
{
    if (d->shouldIgnoreInput()) {
        QQuickItem::hoverLeaveEvent(event);
        return;
    }
    d->setHovered(false);
}

void AnnotationViewport::mousePressEvent(QMouseEvent *event)
{
    if (d->shouldIgnoreInput() || event->buttons() & ~acceptedMouseButtons() || event->buttons() == Qt::NoButton) {
        QQuickItem::mousePressEvent(event);
        return;
    }

    auto toolType = d->document->tool()->type();
    auto wrapper = d->document->selectedItemWrapper();
    auto pressPos = Utils::dprRound(event->position(), window()->devicePixelRatio());
    auto transform = d->document->d->inputTransform;
    auto [dx, dy] = d->inputOffset();
    transform.translate(dx, dy);
    d->lastDocumentPressPos = transform.map(pressPos);

    if (toolType == AnnotationTool::SelectTool) {
        auto margin = 4;
        QRectF forgivingRect{pressPos, QSizeF{0, 0}};
        forgivingRect.adjust(-margin, -margin, margin, margin);
        d->document->selectItem(transform.mapRect(forgivingRect));
    } else {
        wrapper->commitChanges();
        d->document->beginItem(d->lastDocumentPressPos);
    }

    d->allowDraggingSelection = toolType == AnnotationTool::SelectTool && wrapper->hasSelection();

    d->setHoveredMousePath({});
    d->setPressPosition(pressPos);
    d->setPressed(true);
    event->accept();
}

void AnnotationViewport::mouseMoveEvent(QMouseEvent *event)
{
    if (d->shouldIgnoreInput() || event->buttons() & ~acceptedMouseButtons() || event->buttons() == Qt::NoButton) {
        QQuickItem::mouseMoveEvent(event);
        return;
    }

    auto tool = d->document->tool();
    auto mousePos = Utils::dprRound(event->position(), window()->devicePixelRatio());
    auto transform = d->document->d->inputTransform;
    auto [dx, dy] = d->inputOffset();
    transform.translate(dx, dy);
    auto wrapper = d->document->selectedItemWrapper();
    if (tool->type() == AnnotationTool::SelectTool && wrapper->hasSelection() && d->allowDraggingSelection) {
        auto documentMousePos = transform.map(mousePos);
        auto delta = wrapper->d->transform.inverted().map(documentMousePos - d->lastDocumentPressPos);
        QMatrix4x4 matrix;
        matrix.translate(delta.x(), delta.y());
        wrapper->applyTransform(matrix);
    } else if (tool->isCreationTool()) {
        using ContinueOptions = AnnotationDocument::ContinueOptions;
        using ContinueOption = AnnotationDocument::ContinueOption;
        ContinueOptions options;
        if (event->modifiers() & Qt::ShiftModifier) {
            options |= ContinueOption::Snap;
        }
        if (event->modifiers() & Qt::ControlModifier) {
            options |= ContinueOption::CenterResize;
        }
        d->document->continueItem(transform.map(mousePos), options);
    }

    d->setHoveredMousePath({});
    event->accept();
}

void AnnotationViewport::mouseReleaseEvent(QMouseEvent *event)
{
    if (d->shouldIgnoreInput() || event->button() & ~acceptedMouseButtons()) {
        QQuickItem::mouseReleaseEvent(event);
        return;
    }

    d->document->finishItem();

    auto toolType = d->document->tool()->type();
    auto wrapper = d->document->selectedItemWrapper();
    auto selectedOptions = wrapper->options();
    if (!selectedOptions.testFlag(AnnotationTool::TextOption) //
        && !d->document->isCurrentItemValid()) {
        d->document->d->popCurrentItem();
    } else if (toolType == AnnotationTool::SelectTool && wrapper->hasSelection()) {
        wrapper->commitChanges();
    } else if (!selectedOptions.testFlag(AnnotationTool::TextOption)) {
        d->document->deselectItem();
    }

    d->setPressed(false);
    event->accept();
}

void AnnotationViewport::keyPressEvent(QKeyEvent *event)
{
    // For some reason, events are already accepted when they arrive.
    QQuickItem::keyPressEvent(event);
    if (d->shouldIgnoreInput()) {
        d->acceptKeyReleaseEvents = false;
        return;
    }

    const auto wrapper = d->document->selectedItemWrapper();
    const auto selectedOptions = wrapper->options();
    const auto toolType = d->document->tool()->type();
    if (wrapper->hasSelection()) {
        if (event->matches(QKeySequence::Cancel)) {
            d->document->deselectItem();
            if (!d->document->isCurrentItemValid()) {
                d->document->d->popCurrentItem();
            }
            event->accept();
        } else if (event->matches(QKeySequence::Delete) //
                   && toolType == AnnotationTool::SelectTool //
                   && (!selectedOptions.testFlag(AnnotationTool::TextOption) || wrapper->text().isEmpty())) {
            // Only use delete shortcut when not using the text tool.
            // We don't want users trying to delete text to accidentally delete the item.
            d->document->deleteSelectedItem();
            event->accept();
        }
    }
    d->acceptKeyReleaseEvents = event->isAccepted();
}

void AnnotationViewport::keyReleaseEvent(QKeyEvent *event)
{
    // For some reason, events are already accepted when they arrive.
    if (d->shouldIgnoreInput()) {
        QQuickItem::keyReleaseEvent(event);
    } else {
        event->setAccepted(d->acceptKeyReleaseEvents);
    }
    d->acceptKeyReleaseEvents = false;
}

// Small views of the same part of an image, like previews of different color
// adjustments, share the scaled image instead of each copying and scaling it.
static QImage scaledBaseImage(const QImage &source, const QRect &sourceRect, const QSize &size)
{
    static constexpr int MaxSharedPixels = 512 * 512;
    struct Scaled {
        qint64 sourceKey = 0;
        QRect sourceRect;
        QImage image;
    };
    static QMutex mutex;
    static Scaled shared;
    const bool share = qint64(size.width()) * size.height() <= MaxSharedPixels;
    if (share) {
        QMutexLocker locker(&mutex);
        if (shared.sourceKey == source.cacheKey() && shared.sourceRect == sourceRect && shared.image.size() == size) {
            return shared.image;
        }
    }
    auto image = sourceRect == source.rect() ? source : source.copy(sourceRect);
    if (image.isNull() || image.size() == size) {
        return image;
    }
    image = image.scaled(size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    if (share) {
        QMutexLocker locker(&mutex);
        shared = {source.cacheKey(), sourceRect, image};
    }
    return image;
}

QSGNode *AnnotationViewport::updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *)
{
    if (!d->document || width() <= 0 || height() <= 0) {
        delete oldNode;
        return nullptr;
    }

    const auto window = this->window();
    auto node = static_cast<AnnotationViewportNode *>(oldNode);
    if (!node) {
        node = new AnnotationViewportNode(new BaseImageNode(d->uniformData), //
                                          window->createImageNode());
        auto baseImageMaterial = static_cast<BaseImageMaterial *>(node->baseImageNode()->material());
        baseImageMaterial->setFiltering(QSGTexture::Linear);
        node->annotationsNode()->setFiltering(QSGTexture::Linear);
        // Setting the mipmap filter type also enables mipmaps.
        // Super useful for scaling down smoothly.
        baseImageMaterial->setMipmapFiltering(QSGTexture::Linear);
    }

    const auto imageDpr = d->document->imageDpr();
    const auto windowDpr = window->effectiveDevicePixelRatio();
    const auto canvasRect = d->document->canvasRect();
    const auto canvasView = canvasRect.intersected(d->viewportRect.translated(canvasRect.topLeft()));
    const auto logicalImageView = canvasView.translated(-canvasRect.topLeft());
    const QPointF viewOrigin(std::round((width() - logicalImageView.width()) / 2 * windowDpr) / windowDpr, //
                             std::round((height() - logicalImageView.height()) / 2 * windowDpr) / windowDpr);
    const QPointF canvasToItem = viewOrigin - logicalImageView.topLeft();
    // Device pixels per canvas logical unit, including any scaling applied to this item or its parents.
    const qreal screenScale = d->sceneScale() * windowDpr;

    auto baseImageNode = node->baseImageNode();
    if (d->uniformData->dirtyFlags != UniformData::DirtyFlag::None) {
        baseImageNode->markDirty(BaseImageNode::DirtyMaterial);
    }
    if (!baseImageNode->texture() || d->updateBaseImageTexture) {
        d->updateBaseImageTexture = false;
        const auto source = d->document->canvasBaseImage();
        d->baseImageTextureCacheKey = source.cacheKey();
        const auto sourceRect = Utils::rectScaled(logicalImageView, imageDpr).toAlignedRect().intersected(source.rect());
        const qreal textureScale = std::min(screenScale, imageDpr);
        const QSize textureSize = (logicalImageView.size() * textureScale).toSize().expandedTo({1, 1});
        auto image = scaledBaseImage(source, sourceRect, textureSize);
        if (image.isNull()) {
            image = QImage(1, 1, QImage::Format_ARGB32_Premultiplied);
            image.fill(Qt::transparent);
        }
        QQuickWindow::CreateTextureOptions createTextureOptions = QQuickWindow::TextureHasMipmaps;
        if (image.hasAlphaChannel()) {
            createTextureOptions |= QQuickWindow::TextureHasAlphaChannel;
        } else {
            createTextureOptions |= QQuickWindow::TextureIsOpaque;
        }
        baseImageNode->setTexture(window->createTextureFromImage(image, createTextureOptions));
        d->baseImageTextureScale = textureScale;
        image.setDevicePixelRatio(textureScale);
        d->baseImageView = image;
        d->baseImageViewOrigin = logicalImageView.topLeft();
        d->annotationsView = {};
    }
    baseImageNode->setRect(logicalImageView.translated(canvasToItem));
    const QVector4D imageRect(logicalImageView.x() / canvasRect.width(),
                              logicalImageView.y() / canvasRect.height(),
                              logicalImageView.width() / canvasRect.width(),
                              logicalImageView.height() / canvasRect.height());
    if (imageRect != d->uniformData->imageRect) {
        d->uniformData->imageRect = imageRect;
        d->uniformData->dirtyFlags.setFlag(UniformData::DirtyFlag::ImageRect, true);
        baseImageNode->markDirty(BaseImageNode::DirtyMaterial);
    }

    auto annotationsNode = node->annotationsNode();
    const auto visibleCanvasRect = clipRect().intersected(logicalImageView.translated(canvasToItem)).translated(-canvasToItem);
    const auto viewRect = QRectF(visibleCanvasRect.topLeft() * screenScale, visibleCanvasRect.size() * screenScale).toAlignedRect();
    const auto documentPrivate = d->document->d.get();
    documentPrivate->liveItemsSupported = QSGRendererInterface::isApiRhiBased(window->rendererInterface()->graphicsApi());
    if (documentPrivate->history.undoList().empty() || viewRect.isEmpty()) {
        d->annotationsView = {};
        d->annotationsDirtyRegion = {};
        annotationsNode->setRect({});
        node->hideWetInk();
        return node;
    }

    const auto renderTransform = d->document->renderTransform();
    const bool repaintAll = d->annotationsView.isNull() || viewRect != d->annotationsViewRect //
        || screenScale != d->annotationsViewScale || renderTransform != d->annotationsViewRenderTransform;
    const auto canvasToView = QTransform::fromScale(screenScale, screenScale) * QTransform::fromTranslate(-viewRect.x(), -viewRect.y());
    const auto documentToView = renderTransform.toTransform() * canvasToView;
    QRect dirtyViewRect;
    const bool annotationsChanged = repaintAll || !d->annotationsDirtyRegion.isEmpty();
    if (repaintAll) {
        d->annotationsView = QImage(viewRect.size(), QImage::Format_ARGB32_Premultiplied);
        d->annotationsView.fill(Qt::transparent);
        d->annotationsViewRect = viewRect;
        d->annotationsViewScale = screenScale;
        d->annotationsViewRenderTransform = renderTransform;
        dirtyViewRect = d->annotationsView.rect();
    } else if (!d->annotationsDirtyRegion.isEmpty()) {
        dirtyViewRect = documentToView.mapRect(QRectF(d->annotationsDirtyRegion.boundingRect()))
                            .toAlignedRect()
                            .adjusted(-1, -1, 1, 1)
                            .intersected(d->annotationsView.rect());
    }
    d->annotationsDirtyRegion = {};

    if (!dirtyViewRect.isEmpty()) {
        QPainter painter(&d->annotationsView);
        painter.setClipRect(dirtyViewRect);
        if (!repaintAll) {
            painter.setCompositionMode(QPainter::CompositionMode_Clear);
            painter.eraseRect(dirtyViewRect);
            painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
        }
        painter.setTransform(documentToView);
        const QRegion documentRegion = documentToView.inverted().mapRect(QRectF(dirtyViewRect)).toAlignedRect();
        documentPrivate->paintAnnotations(&painter, documentRegion, std::nullopt, canvasToView, d->baseImageView, d->baseImageViewOrigin);
        painter.end();
        annotationsNode->setTexture(window->createTextureFromImage(d->annotationsView, QQuickWindow::TextureHasAlphaChannel));
        node->showAnnotations();
    }
    const auto annotationsRect = QRectF(QPointF(viewRect.topLeft()) / screenScale, QSizeF(viewRect.size()) / screenScale).translated(canvasToItem);
    annotationsNode->setRect(annotationsRect);

    if (const auto liveItem = documentPrivate->currentLiveItem()) {
        auto wetInkNode = node->showWetInk(window);
        wetInkNode->setView(annotationsRect, viewRect.size(), documentToView);
        const auto fillShape = d->document->tool()->type() == AnnotationTool::EllipseTool ? WetInkNode::FillShape::Ellipse : WetInkNode::FillShape::Rectangle;
        wetInkNode->setItem(liveItem, fillShape);
    } else if (node->isWetInkShown() && (annotationsChanged || !documentPrivate->repaintDebouncer->isActive())) {
        // The finished item has been painted into the annotations, which replace it in the same frame.
        node->hideWetInk();
    }

    return node;
}

void AnnotationViewportPrivate::checkBaseImageChanged()
{
    if (document && document->canvasBaseImage().cacheKey() != baseImageTextureCacheKey) {
        updateBaseImageTexture = true;
        // Highlight, blur and pixelate annotations are painted from the base image.
        annotationsView = {};
        q->update();
    }
}

void AnnotationViewport::updatePolish()
{
    if (d->document) {
        d->document->d->syncImages();
        d->checkBaseImageChanged();
    }
}

void AnnotationViewportPrivate::checkViewChanged()
{
    const qreal scale = sceneScale();
    const QRectF clip = q->clipRect();
    if (scale == lastSceneScale && clip == lastClipRect) {
        return;
    }
    if (scale != lastSceneScale && document && q->window()) {
        if (!qFuzzyCompare(wantedBaseImageTextureScale(), baseImageTextureScale)) {
            baseImageRescaleTimer->start();
        }
    }
    lastSceneScale = scale;
    lastClipRect = clip;
    q->update();
}

void AnnotationViewport::itemChange(ItemChange change, const ItemChangeData &value)
{
    if (change == ItemDevicePixelRatioHasChanged) {
        d->updateBaseImageTexture = true;
        d->annotationsView = {};
        update();
    } else if (change == ItemSceneChange) {
        QObject::disconnect(d->afterAnimatingConnection);
        if (value.window) {
            d->afterAnimatingConnection = connect(value.window, &QQuickWindow::afterAnimating, this, [this] {
                d->checkViewChanged();
            });
        }
    }
    QQuickItem::itemChange(change, value);
}

bool AnnotationViewportPrivate::shouldIgnoreInput() const
{
    return !q->isEnabled() || !document || document->tool()->isNoTool();
}

void AnnotationViewportPrivate::setCursorForToolType()
{
    if (document && !shouldIgnoreInput()) {
        if (document->tool()->type() == AnnotationTool::SelectTool) {
            q->setCursor(Qt::ArrowCursor);
        } else {
            q->setCursor(Qt::CrossCursor);
        }
    } else {
        q->unsetCursor();
    }
}

#include <moc_annotationviewport.cpp>
