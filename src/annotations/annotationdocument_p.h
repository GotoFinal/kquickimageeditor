/* SPDX-FileCopyrightText: 2025 Noah Davis <noahadvs@gmail.com>
 * SPDX-License-Identifier: LGPL-2.0-or-later
 */

#pragma once

#include "annotationdocument.h"
#include "autoenhance.h"
#include "history.h"
#include <QTimer>

class SelectedItemWrapperPrivate
{
    friend class SelectedItemWrapper;
    friend class AnnotationDocument;
    friend class AnnotationDocumentPrivate;
    friend class AnnotationViewport;
public:
    SelectedItemWrapper *const q;
    AnnotationDocument *const document;
    AnnotationTool::Options options;
    HistoryItem::const_weak_ptr selectedItem;
    QMatrix4x4 transform;

    SelectedItemWrapperPrivate(SelectedItemWrapper *q, AnnotationDocument *document)
        : q(q)
        , document(document)
    {}

    void setSelectedItem(const HistoryItem::const_shared_ptr &item);
    // Resets the selected item, temp item and options.
    bool reset();
};

class AnnotationDocumentPrivate
{
    friend class AnnotationDocument;
    friend class SelectedItemWrapper;
    friend class SelectedItemWrapperPrivate;
    friend class AnnotationViewport;
public:
    using RepaintType = AnnotationDocument::RepaintType;
    using RepaintTypes = AnnotationDocument::RepaintTypes;
    AnnotationDocument *const q = nullptr;
    AnnotationTool *const tool = nullptr;
    SelectedItemWrapper *const selectedItemWrapper = nullptr;

    // Used to debounce/compress multiple repaints into one.
    QTimer *const repaintDebouncer = nullptr;
    // The types of things to repaint.
    std::atomic<RepaintTypes> repaintTypes{RepaintType::NoTypes};
    // Where a repaint is needed. Set using untransformed document coordinates.
    QRegion repaintRegion;

    // The rectangle that contains the document area.
    QRectF canvasRect;
    // The device pixel ratio for the document's coordinate system.
    qreal imageDpr = 1;
    // An image size based on the canvas size and device pixel ratio.
    QSize imageSize{0, 0};
    // base image transform
    QMatrix4x4 transform;
    QMatrix4x4 invertedTransform;
    // transform for rendering annotations
    QMatrix4x4 renderTransform;
    // transform for processing annotation input
    QMatrix4x4 inputTransform;

    // The current colorspace.
    QColorSpace colorSpace = QColorSpace::SRgb;
    // transform for the image's color channels.
    // The row order is red, green, blue, perspective/attenuation.
    QMatrix4x4 colorMatrix;
    float gammaAdjustment = 1.0f;
    ColorAdjustment::Tone tone;
    // The full auto enhance adjustment for the canvas base image with this cache key.
    qint64 autoEnhanceCacheKey = 0;
    AutoEnhance::Adjustment autoEnhance;

    // stores separately so we can compare the original base image to new base images
    qint64 originalCacheKey = 0;
    // The base screenshot image
    QImage baseImage;
    // A cache for a cropped or transformed version of the base image.
    QImage baseImageCache;
    // An image containing just the annotations.
    // It is separate so that we don't need to keep repainting the image underneath.
    // Viewports render annotations at screen resolution themselves, so this full resolution
    // image is only brought up to date when it is requested.
    QImage annotationsImage;
    bool annotationsImageStale = false;
    static constexpr int MaxRepaintRegionRects = 64;

    // A temporary version of the item we want to edit so we can modify at will. This will be used
    // instead of the original item when rendering, but the original item will remain in history
    // until the changes are committed.
    HistoryItem::shared_ptr tempItem;
    History history;

    // The item being drawn while viewports render it themselves (wet ink).
    // Until finishItem(), only its geometry is kept up to date and it isn't painted into images.
    HistoryItem::shared_ptr liveItem;
    // Set by viewports that can render live items.
    bool liveItemsSupported = false;
    HistoryItem::const_shared_ptr currentLiveItem() const
    {
        return liveItem && history.currentItem() == liveItem ? liveItem : nullptr;
    }
    bool canBeLive(const Traits::OptTuple &traits) const;

    // Creates the interactive path on a worker thread. It can be slow for long freehand strokes.
    void createInteractivePathLater(const HistoryItem::shared_ptr &item);

    AnnotationDocumentPrivate(AnnotationDocument *q)
        : q(q)
        , tool(new AnnotationTool(q))
        , selectedItemWrapper(new SelectedItemWrapper(q))
        , repaintDebouncer(new QTimer(q))
    {
        repaintDebouncer->setSingleShot(true);
        repaintDebouncer->setInterval(0);
    }

    // Set the canvas rect, device pixel ratio and image size, then reset the images.
    void setCanvas(const QRectF &rect, qreal dpr, const std::optional<QMatrix4x4> &newTransform = std::nullopt);

    // Set the transform that should apply to the base and annotation images.
    // The canvasRect's position should not be included in the transform as a translation even
    // though it will often be applied to this transform as a translation when processing input
    // and rendering. The reason why is that crops are a separate kind of operation. We may also
    // want to support expanding the canvas to be larger than the base image in the future. This
    // would require using the a translation to move the base image around in the canvas area.
    void setTransform(const QMatrix4x4 &newTransform);
    // Whether the transform only turns by quarter turns, flips and scales.
    bool isTransformAxisAligned() const;
    // Make item the child of the last item with a transform.
    void relateToLastTransform(const HistoryItem::shared_ptr &item) const;

    void setColorAdjustment(const QMatrix4x4 &matrix, float gamma, const ColorAdjustment::Tone &tone);

    HistoryItem::shared_ptr popCurrentItem();

    // The first item with a mouse path intersecting the specified rectangle.
    // The rectangle is meant to be used as a way to make selecting an item more forgiving
    // by adding margins around the center of where the actual target point is.
    HistoryItem::const_shared_ptr itemAt(const QRectF &rect) const;

    // Paint the section of the image intersecting the viewport.
    void paintImageView(QPainter *painter, const QImage &image, const QRectF &viewport = {}) const;

    // Paint the annotations intersecting the region.
    // The region is expected to be in image coordinates.
    // If the span is not set, all annotations intersecting the region will be painted.
    // canvasTransform maps canvas logical coordinates to the painter's device.
    // Highlighters are painted over backdrop, or over the canvas base image if it is null.
    // backdrop is in canvas logical coordinates, starting at backdropOrigin.
    void paintAnnotations(QPainter *painter,
                          const QRegion &imageRegion,
                          std::optional<History::SubRange> range = std::nullopt,
                          const QTransform &canvasTransform = {},
                          const QImage &backdrop = {},
                          const QPointF &backdropOrigin = {}) const;

    // Paint the pending repaint region into annotationsImage.
    void syncAnnotationsImage();

    // Do pending repaints now instead of when the event loop gets to them.
    void syncImages();

    // Get an image that only uses a part of the history.
    QImage rangeImage(History::SubRange range) const;

    void addItem(const HistoryItem::shared_ptr &item);

    // Repaint if rect size is more than 0x0 and intersects with the canvas.
    // Takes a rectangle with document coordinates.
    // Defaults to Annotations because those are the most common.
    void setRepaintRegion(const QRectF &rect, AnnotationDocument::RepaintTypes types = AnnotationDocument::RepaintType::Annotations);
    // Unconditionally repaint. Defaults to All because that is most common for this function.
    void setRepaintRegion(AnnotationDocument::RepaintTypes types = AnnotationDocument::RepaintType::All);
};
