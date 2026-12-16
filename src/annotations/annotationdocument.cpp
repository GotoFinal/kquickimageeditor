/*
 *  SPDX-FileCopyrightText: 2022 Marco Martin <mart@kde.org>
 *
 *  SPDX-License-Identifier: LGPL-2.0-or-later
 */

#include "annotationdocument_p.h"
#include "coloradjustment.h"
#include "utils.h"

#include <QGuiApplication>
#include <QImageReader>
#include <QPainter>
#include <QPainterPath>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScreen>
#include <QThread>
#include <QTimer>
#include <QtConcurrentRun>
#include <QtMath>
#include <algorithm>
#include <cmath>
#include <memory>
#include <ranges>
#include <source_location>

using namespace Qt::StringLiterals;

// lambda-style struct
struct UpdateImages {
    using Type = AnnotationDocument::RepaintType;
    using Types = AnnotationDocument::RepaintTypes;
    AnnotationDocumentPrivate *d;
    Types types;
    inline void updateBaseImage() const
    {
        if (d->isTransformAxisAligned()) {
            const auto baseCanvasRect = UtilsNS::deviceIndependentRect(d->baseImage);
            const auto baseIntersection = d->invertedTransform.mapRect(d->canvasRect).intersected(baseCanvasRect);
            // check to avoid unnecessary deep copies
            if (baseIntersection != baseCanvasRect) {
                const auto cacheRect = Utils::rectScaled(baseIntersection, d->imageDpr).toRect();
                d->baseImageCache = d->baseImage.copy(cacheRect);
            } else {
                d->baseImageCache = d->baseImage;
            }
            if (!d->transform.isIdentity()) {
                d->baseImageCache = d->baseImageCache.transformed(d->transform.toTransform(), Qt::SmoothTransformation);
            }
        } else {
            // The canvas is only a part of the rotated image's bounding rectangle.
            d->baseImageCache = QImage(d->imageSize, d->baseImage.format());
            d->baseImageCache.setDevicePixelRatio(d->imageDpr);
            d->baseImageCache.fill(Qt::transparent);
            QPainter painter(&d->baseImageCache);
            painter.setRenderHint(QPainter::SmoothPixmapTransform);
            painter.setTransform(d->renderTransform.toTransform());
            painter.drawImage(QPointF{0, 0}, d->baseImage);
        }
        // No-op if same colorspace. Ensures the correct colorspace is always used.
        d->baseImageCache.setColorSpace(d->colorSpace.isValidTarget() ? d->colorSpace : UtilsNS::imageColorSpace(d->baseImage));
        ColorAdjustment::adjust(d->baseImageCache, d->colorMatrix, d->gammaAdjustment, d->tone);
        // Some types of annotations like Highlight, Blur and Pixelate will have
        // to be repainted when the base image cache changes.
        const bool updateAnnotations = std::ranges::any_of(d->history.undoList(), [](const HistoryItem::const_shared_ptr &item) {
            auto blurOrPixelate = [&] {
                const auto &fill = std::get<Traits::Fill::Opt>(item->traits());
                return fill && (fill->index() == Traits::Fill::Blur || fill->index() == Traits::Fill::Pixelate);
            };
            return item && (std::get<Traits::Highlight::Opt>(item->traits()) || blurOrPixelate());
        });
        if (updateAnnotations) {
            d->annotationsImage = {};
            d->repaintRegion = d->invertedTransform.mapRect(d->canvasRect).toAlignedRect();
            d->annotationsImageStale = true;
        }
    }
    inline Types operator()() const
    {
        if (types == Type::NoTypes) {
            return types;
        }
        if (types.testFlag(Type::BaseImage)) {
            updateBaseImage();
        }
        if (types.testFlag(Type::Annotations)) {
            d->annotationsImageStale = true;
        }
        d->repaintTypes = Type::NoTypes;
        d->repaintTypes.notify_all();
        // could be in a different thread
        QMetaObject::invokeMethod(d->q, [q = d->q, types = types] {
            Q_EMIT q->repainted(types);
        });
        return types;
    }
};

void AnnotationDocumentPrivate::syncAnnotationsImage()
{
    if (!annotationsImageStale) {
        return;
    }
    annotationsImageStale = false;
    if (history.undoList().empty() && history.redoList().empty()) {
        annotationsImage = {};
        return;
    } else if (annotationsImage.size() != imageSize || annotationsImage.devicePixelRatio() != imageDpr) {
        annotationsImage = UtilsNS::defaultImage(imageSize, imageDpr);
    }
    QPainter painter(&annotationsImage);
    painter.setTransform(renderTransform.toTransform());
    // Set clip region to prevent over-painting shadows or semi-transparent annotations near the region.
    painter.setClipRegion(repaintRegion);
    // Clear mode is needed to actually clear the region.
    painter.setCompositionMode(QPainter::CompositionMode_Clear);
    // The painter is clipped to the region, so we can just use eraseRect.
    painter.eraseRect(repaintRegion.boundingRect());
    // Restore default composition mode.
    painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
    paintAnnotations(&painter, repaintRegion);
    painter.end();
    repaintRegion = {};
}

inline void syncImages(AnnotationDocumentPrivate *d)
{
    using enum AnnotationDocument::RepaintType;
    const auto repaintPending = d->repaintDebouncer->isActive();
    const auto thread = d->repaintDebouncer->thread();
    const auto types = d->repaintTypes.load(std::memory_order_relaxed);
    if (!repaintPending || !thread || types == NoTypes) {
        return;
    }
    // may be in a different thread when called from updatePaintNode
    if (thread->isCurrentThread()) {
        d->repaintDebouncer->stop();
        UpdateImages{d, types}();
    } else {
        d->repaintTypes.wait(types);
    }
}

void AnnotationDocumentPrivate::syncImages()
{
    ::syncImages(this);
}

AnnotationDocument::AnnotationDocument(QObject *parent)
    : QObject(parent)
    , d(std::make_unique<AnnotationDocumentPrivate>(this))
{
    d->repaintDebouncer->callOnTimeout([this] {
        UpdateImages{d.get(), d->repaintTypes.load(std::memory_order_relaxed)}();
    });
    connect(this, &AnnotationDocument::repaintNeeded, d->repaintDebouncer, qOverload<>(&QTimer::start));
}

AnnotationDocument::~AnnotationDocument() = default;

AnnotationTool *AnnotationDocument::tool() const
{
    return d->tool;
}

SelectedItemWrapper *AnnotationDocument::selectedItemWrapper() const
{
    return d->selectedItemWrapper;
}

int AnnotationDocument::undoStackDepth() const
{
    return d->history.undoList().size();
}

int AnnotationDocument::redoStackDepth() const
{
    return d->history.redoList().size();
}

bool AnnotationDocument::isModified() const
{
    return d->history.isModified();
}

void AnnotationDocument::setModified(bool modified)
{
    if (modified == d->history.isModified()) {
        return;
    }
    const auto undoList = d->history.undoList();
    const auto &item = modified || undoList.empty() ? nullptr : undoList.back();
    if (d->history.setUnmodifiedId(item)) {
        Q_EMIT modifiedChanged();
    }
}

QRectF AnnotationDocument::canvasRect() const
{
    return d->canvasRect;
}

void AnnotationDocumentPrivate::setCanvas(const QRectF &rect, qreal dpr, const std::optional<QMatrix4x4> &newTransform)
{
    // Don't allow an invalid canvas rect or device pixel ratio.
    if (rect.isEmpty()) {
        qWarning() << '`' << std::source_location::current().function_name() << "`:\n\t`rect` is empty. This should not happen.";
        return;
    } else if (dpr <= 0) {
        qWarning() << '`' << std::source_location::current().function_name() << "`:\n\t`dpr` <= 0. This should not happen.";
        return;
    }
    const bool posChanged = canvasRect.topLeft() != rect.topLeft();
    const bool sizeChanged = canvasRect.size() != rect.size();
    const bool dprChanged = imageDpr != dpr;
    const bool transformChanged = newTransform && *newTransform != transform;
    if (posChanged || sizeChanged) {
        canvasRect = rect;
        Q_EMIT q->canvasRectChanged();
    }
    if (dprChanged) {
        imageDpr = dpr;
        Q_EMIT q->imageDprChanged();
    }
    if (sizeChanged || dprChanged) {
        imageSize = (rect.size() * dpr).toSize();
        Q_EMIT q->imageSizeChanged();
    }
    if (transformChanged) {
        transform = *newTransform;
        invertedTransform = transform.inverted();
    }
    if (transformChanged || posChanged) {
        auto [dx, dy] = -invertedTransform.map(canvasRect.topLeft());
        renderTransform = transform;
        renderTransform.translate(dx, dy);
        inputTransform = invertedTransform;
        inputTransform.translate(canvasRect.x(), canvasRect.y());
        Q_EMIT q->transformChanged();
    }
    // Unconditionally repaint the whole canvas area
    setRepaintRegion();
}

QSizeF AnnotationDocument::imageSize() const
{
    return d->imageSize;
}

qreal AnnotationDocument::imageDpr() const
{
    return d->imageDpr;
}

QImage AnnotationDocument::baseImage() const
{
    return d->baseImage;
}

QImage AnnotationDocument::canvasBaseImage() const
{
    return d->baseImageCache;
}

void AnnotationDocument::setBaseImage(const QImage &image)
{
    if (d->originalCacheKey == image.cacheKey()) {
        return;
    }
    d->originalCacheKey = image.cacheKey();
    auto baseCS = UtilsNS::imageColorSpace(image);
    const auto format = Utils::formatForQPainter(image.format());
    // QPainter only paints RGB, so gray and CMYK images are converted to sRGB.
    if (baseCS.colorModel() != QColorSpace::ColorModel::Rgb) {
        d->baseImage = image;
        d->baseImage.setColorSpace(baseCS);
        d->baseImage = d->baseImage.convertedToColorSpace(QColorSpace::SRgb, format);
        baseCS = QColorSpace::SRgb;
    } else {
        d->baseImage = image.convertedTo(format);
    }
    d->baseImage.setColorSpace(baseCS);
    d->colorMatrix = {};
    d->gammaAdjustment = 1.0f;
    d->tone = {};
    d->colorSpace = baseCS;
    d->setCanvas(UtilsNS::deviceIndependentRect(image), image.devicePixelRatio(), QTransform{});
}

void AnnotationDocument::setBaseImage(const QString &path)
{
    QImageReader reader(path);
    reader.setAutoTransform(true);
    setBaseImage(reader.read());
}

void AnnotationDocument::setBaseImage(const QUrl &localFile)
{
    setBaseImage(localFile.toLocalFile());
}

void AnnotationDocument::cropCanvas(const QRectF &cropRect)
{
    // Can't crop to nothing
    if (cropRect.isEmpty()) {
        return;
    }

    // In the UI, (0,0) for the crop rect will be the top left of the current canvas rect.
    // A crop can only make the canvas smaller.
    auto newCanvasRect = cropRect.translated(d->canvasRect.topLeft()).intersected(d->canvasRect);
    if (newCanvasRect == d->canvasRect) {
        return;
    }

    auto newItem = std::make_shared<HistoryItem>();
    QPainterPath path;
    path.addRect(newCanvasRect);
    std::get<Traits::Geometry::Opt>(newItem->traits()).emplace(path);
    std::get<Traits::Meta::Crop::Opt>(newItem->traits()).emplace(d->canvasRect);
    d->setCanvas(newCanvasRect, d->imageDpr);
    d->addItem(newItem);
}

QMatrix4x4 AnnotationDocument::transform() const
{
    return d->transform;
}

QMatrix4x4 AnnotationDocument::renderTransform() const
{
    return d->renderTransform;
}

QMatrix4x4 AnnotationDocument::inputTransform() const
{
    return d->inputTransform;
}

void AnnotationDocumentPrivate::setTransform(const QMatrix4x4 &newTransform)
{
    if (transform == newTransform) {
        return;
    }
    // Maps from the current canvas coordinates through image coordinates to the new canvas coordinates.
    auto diffTransform = newTransform * invertedTransform;
    const auto rect = diffTransform.mapRect(canvasRect);
    // The matrices are made of floats, which would move edges that were on device pixels slightly off them.
    const auto snap = [dpr = imageDpr](qreal value) {
        const qreal pixels = value * dpr;
        const qreal rounded = std::round(pixels);
        return (std::abs(pixels - rounded) < 0.01 ? rounded : pixels) / dpr;
    };
    setCanvas(QRectF(QPointF(snap(rect.left()), snap(rect.top())), QPointF(snap(rect.right()), snap(rect.bottom()))), imageDpr, newTransform);
}

void AnnotationDocument::applyTransform(const QMatrix4x4 &matrix)
{
    if (matrix.isIdentity()) {
        return;
    }
    auto newItem = std::make_shared<HistoryItem>();
    // NOTE: the order of arguments for operator* is important.
    // With a different order, the wrong scale/shear would be applied to translations.
    auto &transform = std::get<Traits::Meta::Transform::Opt>(newItem->traits()).emplace(d->transform * matrix);
    d->relateToLastTransform(newItem);
    d->addItem(newItem);
    d->setTransform(transform);
}

void AnnotationDocumentPrivate::relateToLastTransform(const HistoryItem::shared_ptr &item) const
{
    const auto undoList = history.undoList();
    const auto lastTransform = std::ranges::find_last_if(undoList, [](const HistoryItem::const_shared_ptr &undoItem) {
        return undoItem && std::get<Traits::Meta::Transform::Opt>(undoItem->traits()).has_value();
    });
    if (!lastTransform.empty()) {
        HistoryItem::setItemRelations(lastTransform.front(), item);
    }
}

bool AnnotationDocumentPrivate::isTransformAxisAligned() const
{
    const auto t = transform.toTransform();
    return (qFuzzyIsNull(t.m12()) && qFuzzyIsNull(t.m21())) || (qFuzzyIsNull(t.m11()) && qFuzzyIsNull(t.m22()));
}

namespace
{
bool isRectanglePath(const QPainterPath &path)
{
    const auto rect = path.boundingRect();
    return std::ranges::all_of(std::views::iota(0, path.elementCount()), [&](int i) {
        const auto element = path.elementAt(i);
        return (element.x == rect.left() || element.x == rect.right()) && (element.y == rect.top() || element.y == rect.bottom());
    });
}

bool isStraighten(const HistoryItem::const_shared_ptr &item)
{
    return item && std::get<Traits::Meta::Transform::Opt>(item->traits()) && std::get<Traits::Meta::Crop::Opt>(item->traits());
}
}

qreal AnnotationDocument::straightenAngle() const
{
    const auto t = d->transform.toTransform();
    const qreal degrees = qRadiansToDegrees(std::atan2(t.m12(), t.m11()));
    const qreal angle = degrees - 90 * std::round(degrees / 90);
    // The matrix is made of floats, so quarter turns leave rounding errors.
    return std::abs(angle) < 1e-4 ? 0 : angle;
}

void AnnotationDocument::straighten(qreal degrees)
{
    // ±45° are the same apart from a quarter turn, so straightenAngle couldn't tell them apart.
    degrees = std::clamp(degrees, -44.99, 44.99);
    if (d->liveItem) {
        finishItem();
    }
    if (std::abs(degrees - straightenAngle()) < 1e-4) {
        return;
    }
    if (isStraighten(d->history.currentItem())) {
        undo();
    }
    const qreal delta = degrees - straightenAngle();
    if (std::abs(delta) < 1e-4) {
        return;
    }

    QMatrix4x4 rotation;
    rotation.rotate(delta, 0, 0, 1);
    const auto newTransform = rotation * d->transform;

    // The largest rectangle with the canvas's aspect ratio inside the rotated canvas.
    const QRectF oldCanvasRect = d->canvasRect;
    const qreal radians = qDegreesToRadians(std::abs(delta));
    const qreal cos = std::cos(radians);
    const qreal sin = std::sin(radians);
    const qreal w = oldCanvasRect.width();
    const qreal h = oldCanvasRect.height();
    const qreal scale = std::min(w / (w * cos + h * sin), h / (w * sin + h * cos));
    QRectF newCanvasRect({}, oldCanvasRect.size() * scale);
    newCanvasRect.moveCenter(rotation.map(oldCanvasRect.center()));
    // Shrink to whole pixels with a pixel of margin, because pixels on the rotated image's edges are only partly covered.
    const qreal dpr = d->imageDpr;
    newCanvasRect = QRectF(QPointF(std::ceil(newCanvasRect.left() * dpr) + 1, std::ceil(newCanvasRect.top() * dpr) + 1) / dpr,
                           QPointF(std::floor(newCanvasRect.right() * dpr) - 1, std::floor(newCanvasRect.bottom() * dpr) - 1) / dpr);
    if (newCanvasRect.isEmpty()) {
        return;
    }

    auto newItem = std::make_shared<HistoryItem>();
    std::get<Traits::Meta::Transform::Opt>(newItem->traits()).emplace(newTransform);
    QPainterPath path;
    path.addRect(newCanvasRect);
    std::get<Traits::Geometry::Opt>(newItem->traits()).emplace(path);
    std::get<Traits::Meta::Crop::Opt>(newItem->traits()).emplace(oldCanvasRect);
    d->relateToLastTransform(newItem);
    d->addItem(newItem);
    d->setCanvas(newCanvasRect, dpr, newTransform);
}

void AnnotationDocumentPrivate::setColorAdjustment(const QMatrix4x4 &matrix, float gamma, const ColorAdjustment::Tone &toneChange)
{
    const bool changeColorMatrix = !matrix.isIdentity();
    const bool changeGamma = ColorAdjustment::isValidGammaAdjustment(gamma);
    if (!changeColorMatrix && !changeGamma && toneChange.isIdentity()) {
        return;
    }
    tone = tone + toneChange;
    if (changeColorMatrix) {
        // The new adjustment changes the colors that the earlier ones made.
        colorMatrix = matrix * colorMatrix;
    }
    if (changeGamma) {
        gammaAdjustment = gammaAdjustment * gamma;
    }
    // Unconditionally repaint the whole canvas area.
    // Annotations that rely on image contents like Highlight, Blur or Pixelate
    // Will need to be repainted.
    setRepaintRegion();
}

void AnnotationDocument::applyColorAdjustment(const QMatrix4x4 &matrixArg, qreal gamma, qreal shadows, qreal highlights, qreal vignette)
{
    // fix or optimize if necessary
    const QMatrix4x4 matrix = [&]() -> QMatrix4x4 {
        // prevent division by 0
        if (auto row = matrixArg.row(3); (row[0] + row[1] + row[2] + row[3]) == 0) {
            auto m = matrixArg;
            // one absolute 32-bit float value increment more than the fuzzy 32-bit float.
            auto minValue = [](float value) {
                return std::copysign(Utils::fuzzyEpsilonF32() + Utils::epsilonF32(), value);
            };
            for (int i = 0; i < 4; ++i) {
                if (auto value = row[i]; value != 0) {
                    row[i] = minValue(value);
                }
            }
            if ((row[0] + row[1] + row[2] + row[3]) == 0) {
                row[3] = minValue(row[3]);
            }
            m.setRow(3, row);
            qWarning() << "AnnotationDocument::applyColorAdjustment: 4th row sum is 0; clamped 4th row to" << row;
            return m;
        }
        if (matrixArg.flags().testFlag(QMatrix4x4::General) && matrixArg.isAffine()) {
            auto m = matrixArg;
            m.optimize();
            return m;
        }
        return matrixArg;
    }();
    const ColorAdjustment::Tone tone{float(shadows), float(highlights), float(vignette)};
    const bool changeColorMatrix = !matrix.isIdentity();
    const bool changeGamma = ColorAdjustment::isValidGammaAdjustment(gamma);
    if (!changeColorMatrix && !changeGamma && tone.isIdentity()) {
        return;
    }
    auto newItem = std::make_shared<HistoryItem>();
    auto &colorAdjustment = std::get<Traits::Meta::ColorAdjustment::Opt>(newItem->traits()).emplace(matrix, gamma, tone);
    const auto &undoList = d->history.undoList();
    for (const auto &item : undoList | std::views::reverse) {
        if (!item) {
            continue;
        }
        if (std::get<Traits::Meta::ColorAdjustment::Opt>(item->traits()).has_value()) {
            HistoryItem::setItemRelations(item, newItem);
            break;
        }
    }
    d->addItem(newItem);
    d->setColorAdjustment(colorAdjustment.matrix, colorAdjustment.gamma, colorAdjustment.tone);
}

QVariantMap AnnotationDocument::autoColorAdjustment(qreal strength) const
{
    d->syncImages();
    if (d->autoEnhanceCacheKey != d->baseImageCache.cacheKey()) {
        d->autoEnhanceCacheKey = d->baseImageCache.cacheKey();
        d->autoEnhance = AutoEnhance::analyze(d->baseImageCache);
    }
    const auto adjustment = AutoEnhance::withStrength(d->autoEnhance, std::clamp(strength, 0.0, 1.0));
    return {{u"matrix"_s, adjustment.matrix}, {u"gamma"_s, adjustment.gamma}};
}

void AnnotationDocument::clearAnnotations()
{
    if (d->liveItem) {
        finishItem();
    }
    auto wasModified = d->history.isModified();
    d->setTransform({});
    auto result = d->history.clearLists();
    d->tool->resetType();
    d->tool->resetNumber();
    deselectItem();
    if (result.undoListChanged) {
        Q_EMIT undoStackDepthChanged();
    }
    if (result.redoListChanged) {
        Q_EMIT redoStackDepthChanged();
    }
    if (wasModified != d->history.isModified()) {
        Q_EMIT modifiedChanged();
    }
    d->setRepaintRegion(RepaintType::Annotations);
}

void AnnotationDocument::clear()
{
    clearAnnotations();
    setBaseImage(QImage{});
}

void AnnotationDocumentPrivate::paintImageView(QPainter *painter, const QImage &image, const QRectF &viewport) const
{
    if (!painter || image.isNull()) {
        return;
    }
    // Enable smooth transform for fractional scales.
    painter->setRenderHint(QPainter::SmoothPixmapTransform, fmod(imageDpr, 1) != 0 || painter->transform().type() > QTransform::TxTranslate);
    if (viewport.isNull()) {
        painter->drawImage(QPointF{0, 0}, image);
    } else {
        painter->drawImage({0, 0}, image, Utils::rectScaled(viewport, imageDpr));
    }
}

void AnnotationDocumentPrivate::paintAnnotations(QPainter *painter,
                                                 const QRegion &region,
                                                 std::optional<History::SubRange> range,
                                                 const QTransform &canvasTransform,
                                                 const QImage &backdrop,
                                                 const QPointF &backdropOrigin) const
{
    if (!painter || region.isEmpty()) {
        return;
    }
    const auto &undoList = history.undoList();
    if (undoList.empty() || (range && range->empty())) {
        return;
    }
    if (!range) {
        range.emplace(undoList);
    }

    const auto begin = range->begin();
    const auto end = range->end();
    // Only highlighter needs the base image to be rendered underneath itself to function correctly.
    const bool hasHighlighter = std::any_of(begin, end, [this, &region](const HistoryItem::const_shared_ptr &item) {
        const auto &renderedItem = item == selectedItemWrapper->d->selectedItem ? tempItem : item;
        if (!renderedItem) {
            return false;
        }
        auto &visual = std::get<Traits::Visual::Opt>(renderedItem->traits());
        if (!visual) {
            return false;
        }
        return std::get<Traits::Highlight::Opt>(renderedItem->traits()).has_value() //
            && history.itemVisible(item) && region.intersects(visual->rect.toAlignedRect());
    });
    if (hasHighlighter) {
        bool hasDifferentClip = false;
        QRegion oldRegion;
        if (painter->hasClipping()) {
            oldRegion = painter->clipRegion();
            hasDifferentClip = oldRegion != region;
            if (hasDifferentClip) {
                painter->setClipRegion(region);
            }
        }
        auto transform = painter->transform();
        painter->setTransform(canvasTransform);
        if (backdrop.isNull()) {
            paintImageView(painter, q->canvasBaseImage());
        } else {
            painter->setRenderHint(QPainter::SmoothPixmapTransform);
            painter->drawImage(backdropOrigin, backdrop);
        }
        painter->setTransform(transform);
        if (hasDifferentClip) {
            painter->setClipRegion(oldRegion);
        }
    }
    const auto live = currentLiveItem();
    for (auto it = begin; it != end; ++it) {
        const auto item = *it;
        if (!history.itemVisible(item) || item == live) {
            continue;
        }
        // Render the temporary item instead if this item is selected.
        const auto isSelected = item == selectedItemWrapper->d->selectedItem;
        const auto &renderedItem = isSelected ? tempItem : item;
        if (!renderedItem) {
            continue;
        }
        auto &visual = std::get<Traits::Visual::Opt>(renderedItem->traits());
        if (!region.intersects(visual->rect.toAlignedRect())) {
            continue;
        }

        painter->setRenderHints({QPainter::Antialiasing, QPainter::TextAntialiasing});
        painter->setPen(Qt::NoPen);
        painter->setBrush(Qt::NoBrush);

        auto &highlight = std::get<Traits::Highlight::Opt>(renderedItem->traits());
        painter->setCompositionMode(highlight ? highlight->compositionMode : QPainter::CompositionMode_SourceOver);

        // Draw the shadow if existent
        auto &shadow = std::get<Traits::Shadow::Opt>(renderedItem->traits());
        if (shadow && shadow->enabled) {
            const qreal paintScale = std::sqrt(std::abs(painter->transform().determinant())) * painter->device()->devicePixelRatio();
            QImage image = Utils::shapeShadow(renderedItem->traits(), paintScale);
            painter->setRenderHint(QPainter::SmoothPixmapTransform, true);
            painter->drawImage({visual->rect.topLeft(), image.deviceIndependentSize()}, image);
        }

        auto &geometry = std::get<Traits::Geometry::Opt>(renderedItem->traits());
        if (auto &fillOpt = std::get<Traits::Fill::Opt>(renderedItem->traits())) {
            using namespace Traits;
            auto &fill = fillOpt.value();
            // Effects are made for the bounding rectangle, which is larger than the path if it was drawn on a straightened image.
            const bool clipEffect = fill.index() != Fill::Brush && !isRectanglePath(geometry->path);
            if (clipEffect) {
                painter->save();
                painter->setClipPath(geometry->path, Qt::IntersectClip);
            }
            switch (fill.index()) {
            case Fill::Brush:
                painter->setBrush(std::get<Fill::Brush>(fill));
                painter->drawPath(geometry->path);
                break;
            case Traits::Fill::Blur: {
                auto &blur = std::get<Fill::Blur>(fill);
                auto untilNow = History::SubRange{begin, it};
                auto getImage = [this, untilNow] {
                    return rangeImage(untilNow);
                };
                const auto &rect = geometry->path.boundingRect();
                const auto &image = blur.image(getImage, rect, imageDpr);
                painter->setRenderHint(QPainter::SmoothPixmapTransform, true);
                painter->drawImage(rect, image);
            } break;
            case Traits::Fill::Pixelate: {
                auto &pixelate = std::get<Fill::Pixelate>(fill);
                auto untilNow = History::SubRange{begin, it};
                auto getImage = [this, untilNow] {
                    return rangeImage(untilNow);
                };
                const auto &rect = geometry->path.boundingRect();
                const auto &image = pixelate.image(getImage, rect, imageDpr);
                painter->setRenderHint(QPainter::SmoothPixmapTransform, false);
                painter->drawImage(rect, image);
            } break;
            default:
                break;
            }
            if (clipEffect) {
                painter->restore();
            }
        }

        if (auto &stroke = std::get<Traits::Stroke::Opt>(renderedItem->traits())) {
            painter->setBrush(stroke->pen.brush());
            painter->drawPath(stroke->path);
        }

        if (auto &text = std::get<Traits::Text::Opt>(renderedItem->traits())) {
            painter->setBrush(Qt::NoBrush);
            painter->setPen(text->brush.color());
            painter->setFont(text->font);
            painter->drawText(geometry->path.boundingRect(), text->textFlags(), text->text());
        }
    }
}

QImage AnnotationDocument::annotationsImage() const
{
    syncImages(d.get());
    d->syncAnnotationsImage();
    return d->annotationsImage;
}

QImage AnnotationDocument::renderToImage() const
{
    const auto annotations = annotationsImage();
    if (annotations.isNull()) {
        return d->baseImageCache;
    }
    auto image = d->baseImageCache;
    QPainter painter(&image);
    d->paintImageView(&painter, annotations);
    painter.end();
    return image;
}

bool AnnotationDocument::saveImage(const QString &path) const
{
    return renderToImage().save(path);
}

QImage AnnotationDocumentPrivate::rangeImage(History::SubRange range) const
{
    auto image = baseImage;
    QPainter p(&image);
    paintAnnotations(&p, UtilsNS::deviceIndependentRect(image).toAlignedRect(), range);
    p.end();
    return image;
}

bool AnnotationDocument::isCurrentItemValid() const
{
    return d->history.currentItem() && d->history.currentItem()->isValid();
}

HistoryItem::shared_ptr AnnotationDocumentPrivate::popCurrentItem()
{
    auto wasModified = history.isModified();
    auto result = history.pop();
    if (result.item) {
        if (result.item == selectedItemWrapper->d->selectedItem.lock()) {
            q->deselectItem();
        }
        Q_EMIT q->undoStackDepthChanged();
        setRepaintRegion(result.item->renderRect());
    }
    if (result.redoListChanged) {
        Q_EMIT q->redoStackDepthChanged();
    }
    if (wasModified != history.isModified()) {
        Q_EMIT q->modifiedChanged();
    }
    return result.item;
}

HistoryItem::const_shared_ptr AnnotationDocumentPrivate::itemAt(const QRectF &rect) const
{
    const auto &undoList = history.undoList();
    // Precisely the first time so that users can get exactly what they click.
    for (auto it = std::ranges::crbegin(undoList); it != std::ranges::crend(undoList); ++it) {
        const auto item = *it;
        if (history.itemVisible(item)) {
            auto &interactive = std::get<Traits::Interactive::Opt>(item->traits());
            if (interactive->path.contains(rect.center())) {
                return item;
            }
        }
    }
    // If rect has no width or height
    if (rect.isNull()) {
        return nullptr;
    }
    // Forgiving if that failed so that you don't need to be perfect.
    for (auto it = std::ranges::crbegin(undoList); it != std::ranges::crend(undoList); ++it) {
        const auto item = *it;
        if (history.itemVisible(item)) {
            QPainterPath path(rect.topLeft());
            path.addEllipse(rect);
            auto &interactive = std::get<Traits::Interactive::Opt>(item->traits());
            if (interactive->path.intersects(path)) {
                return item;
            }
        }
    }
    return nullptr;
}

void AnnotationDocument::undo()
{
    if (d->liveItem) {
        finishItem();
    }
    const auto &undoList = d->history.undoList();
    const auto undoCount = undoList.size();
    if (!undoCount) {
        return;
    }

    auto wasModified = d->history.isModified();
    auto currentItem = d->history.currentItem();
    auto prevItem = undoCount > 1 ? undoList[undoCount - 2] : nullptr;
    d->setRepaintRegion(currentItem->renderRect());
    if (prevItem) {
        d->setRepaintRegion(prevItem->renderRect());
    }
    if (auto text = std::get<Traits::Text::Opt>(currentItem->traits())) {
        if (text->index() == Traits::Text::Number) {
            d->tool->setNumber(std::get<Traits::Text::Number>(text.value()));
        }
    }
    if (std::get<Traits::Meta::Transform::Opt>(currentItem->traits())) {
        auto parent = currentItem->parent().lock();
        if (parent) {
            d->setTransform(std::get<Traits::Meta::Transform::Opt>(parent->traits()).value_or(Traits::Meta::Transform{}));
        } else {
            d->setTransform({});
        }
    }
    if (const auto &crop = std::get<Traits::Meta::Crop::Opt>(currentItem->traits())) {
        d->setCanvas(crop->previousCanvasRect, d->imageDpr);
    }
    if (std::get<Traits::Meta::ColorAdjustment::Opt>(currentItem->traits())) {
        // Redone from the start because matrices like a full desaturation have no inverse.
        d->colorMatrix = {};
        d->gammaAdjustment = 1.0f;
        d->tone = {};
        for (const auto &item : undoList | std::views::take(undoCount - 1)) {
            if (!item) {
                continue;
            }
            if (const auto &colorAdjustment = std::get<Traits::Meta::ColorAdjustment::Opt>(item->traits())) {
                d->setColorAdjustment(colorAdjustment->matrix, colorAdjustment->gamma, colorAdjustment->tone);
            }
        }
        d->setRepaintRegion();
    }
    if (currentItem == d->selectedItemWrapper->d->selectedItem.lock()) {
        if (prevItem && currentItem->hasParent() && (prevItem == currentItem->parent())) {
            d->selectedItemWrapper->d->setSelectedItem(prevItem);
        } else {
            deselectItem();
        }
    }
    d->history.undo();

    Q_EMIT undoStackDepthChanged();
    Q_EMIT redoStackDepthChanged();
    if (wasModified != d->history.isModified()) {
        Q_EMIT modifiedChanged();
    }
}

void AnnotationDocument::redo()
{
    if (d->liveItem) {
        finishItem();
    }
    const auto &redoList = d->history.redoList();
    if (redoList.empty()) {
        return;
    }

    auto wasModified = d->history.isModified();
    auto currentItem = d->history.currentItem();
    auto nextItem = *std::ranges::crbegin(redoList);
    d->setRepaintRegion(nextItem->renderRect());
    if (currentItem) {
        d->setRepaintRegion(currentItem->renderRect());
    }
    if (auto text = std::get<Traits::Text::Opt>(nextItem->traits())) {
        if (text->index() == Traits::Text::Number) {
            d->tool->setNumber(std::get<Traits::Text::Number>(text.value()) + 1);
        }
    }
    if (auto &transform = std::get<Traits::Meta::Transform::Opt>(nextItem->traits())) {
        d->setTransform(std::get<Traits::Meta::Transform::Opt>(nextItem->traits()).value_or(Traits::Meta::Transform{}));
    }
    if (std::get<Traits::Meta::Crop::Opt>(nextItem->traits()).has_value()) {
        d->setCanvas(Traits::geometryPathBounds(nextItem->traits()), d->imageDpr);
    }
    if (auto &colorAdjustment = std::get<Traits::Meta::ColorAdjustment::Opt>(nextItem->traits())) {
        d->setColorAdjustment(colorAdjustment->matrix, colorAdjustment->gamma, colorAdjustment->tone);
    }
    if (currentItem && currentItem == d->selectedItemWrapper->d->selectedItem) {
        if (nextItem == currentItem->child()) {
            d->selectedItemWrapper->d->setSelectedItem(nextItem);
        } else {
            deselectItem();
        }
    }
    d->history.redo();

    Q_EMIT undoStackDepthChanged();
    Q_EMIT redoStackDepthChanged();
    if (wasModified != d->history.isModified()) {
        Q_EMIT modifiedChanged();
    }
}

bool isAnyOfToolType(AnnotationTool::Tool type, auto... args)
{
    return ((type == args) || ...);
}

void AnnotationDocument::beginItem(const QPointF &point)
{
    if (d->liveItem) {
        finishItem();
    }
    if (!d->tool->isCreationTool()) {
        return;
    }

    auto wasModified = d->history.isModified();
    // if the last item was not valid, discard it (for instance a rectangle with 0 size)
    if (!isCurrentItemValid()) {
        auto result = d->history.pop();
        if (result.item) {
            d->setRepaintRegion(result.item->renderRect());
        }
    }

    using enum AnnotationTool::Tool;
    using enum AnnotationTool::Option;
    HistoryItem temp;
    auto &geometry = std::get<Traits::Geometry::Opt>(temp.traits());
    geometry.emplace(QPainterPath{point});
    auto &interactive = std::get<Traits::Interactive::Opt>(temp.traits());
    interactive.emplace(QPainterPath{point});
    auto &visual = std::get<Traits::Visual::Opt>(temp.traits());
    visual.emplace(QRectF{point, point});

    auto toolType = d->tool->type();
    auto toolOptions = d->tool->options();
    if (toolType == BlurTool) {
        auto &fill = std::get<Traits::Fill::Opt>(temp.traits());
        fill.emplace(Traits::ImageEffects::Blur{d->tool->strength()});
    } else if (toolType == PixelateTool) {
        auto &fill = std::get<Traits::Fill::Opt>(temp.traits());
        fill.emplace(Traits::ImageEffects::Pixelate{d->tool->strength()});
    } else if (toolOptions.testFlag(FillOption)) {
        auto &fill = std::get<Traits::Fill::Opt>(temp.traits());
        fill.emplace(d->tool->fillColor());
    }

    if (toolOptions.testFlag(StrokeOption)) {
        auto &stroke = std::get<Traits::Stroke::Opt>(temp.traits());
        auto pen = Traits::Stroke::defaultPen();
        pen.setBrush(d->tool->strokeColor());
        pen.setWidthF(d->tool->strokeWidth());
        stroke.emplace(pen);
    }

    if (toolOptions.testFlag(ShadowOption)) {
        auto &shadow = std::get<Traits::Shadow::Opt>(temp.traits());
        shadow.emplace(d->tool->hasShadow());
    }

    if (isAnyOfToolType(toolType, FreehandTool, HighlighterTool)) {
        geometry->path = Traits::minPath(geometry->path);
    }
    if (toolType == HighlighterTool) {
        std::get<Traits::Highlight::Opt>(temp.traits()).emplace();
    } else if (toolType == ArrowTool) {
        std::get<Traits::Arrow::Opt>(temp.traits()).emplace();
    } else if (toolType == NumberTool) {
        std::get<Traits::Text::Opt>(temp.traits()).emplace(d->tool->number(), d->tool->fontColor(), d->tool->font());
        d->tool->setNumber(d->tool->number() + 1);
    } else if (toolType == TextTool) {
        std::get<Traits::Text::Opt>(temp.traits()).emplace(QString{}, d->tool->fontColor(), d->tool->font());
    }

    Traits::initOptTuple(temp.traits());

    auto newItem = std::make_shared<HistoryItem>(std::move(temp));
    if (d->liveItemsSupported && d->canBeLive(newItem->traits())) {
        d->liveItem = newItem;
        Q_EMIT liveItemChanged();
    } else {
        d->setRepaintRegion(newItem->renderRect());
    }
    d->addItem(newItem);
    d->selectedItemWrapper->d->setSelectedItem(newItem);
    if (!wasModified) {
        Q_EMIT modifiedChanged();
    }
}

void AnnotationDocument::continueItem(const QPointF &point, ContinueOptions options)
{
    const auto &currentItem = d->history.currentItem();
    const bool isLive = d->currentLiveItem() != nullptr;
    bool isSelected = !isLive && d->selectedItemWrapper->d->selectedItem == currentItem;
    const auto &item = isSelected ? d->tempItem : currentItem;
    if (!d->tool->isCreationTool() || !item || !Traits::canBeVisible(item->traits())) {
        return;
    }

    if (!isLive) {
        d->setRepaintRegion(item->renderRect());
    }
    auto &geometry = std::get<Traits::Geometry::Opt>(item->traits());
    auto &path = geometry->path;
    const auto toolType = d->tool->type();
    switch (toolType) {
    case AnnotationTool::FreehandTool:
    case AnnotationTool::HighlighterTool: {
        const auto lastIndex = path.elementCount() - 1;
        const auto lastElement = path.elementAt(lastIndex);
        if (options & ContinueOption::Snap) {
            if (!lastElement.isLineTo()) {
                // Make a line if we don't have one
                path.lineTo(point);
            }
            path.setElementPositionAt(lastIndex, point.x(), point.y());
        } else {
            // smooth path as we go.
            path.quadTo(lastElement, (lastElement + point) / 2);
        }
        if (auto &stroke = std::get<Traits::Stroke::Opt>(item->traits()); //
            stroke && toolType == AnnotationTool::HighlighterTool) {
            bool flatCap = options & ContinueOption::Snap && path.elementCount() == 2;
            stroke->pen.setCapStyle(flatCap ? Qt::FlatCap : Qt::RoundCap);
        }
    } break;
    case AnnotationTool::LineTool:
    case AnnotationTool::ArrowTool: {
        auto count = path.elementCount();
        auto lastElement = path.elementAt(count - 1);
        QPointF endPoint = point;
        if (options & ContinueOption::Snap) {
            const auto &prevElement = count > 1 ? path.elementAt(count - 2) : lastElement;
            QPointF posDiff = point - prevElement;
            if (qAbs(posDiff.x()) / 1.5 > qAbs(posDiff.y())) {
                // horizontal
                endPoint.setY(prevElement.y);
            } else if (qAbs(posDiff.x()) < qAbs(posDiff.y()) / 1.5) {
                // vertical
                endPoint.setX(prevElement.x);
            } else {
                // diagonal when 1/3 in between horizontal and vertical
                auto xSign = std::copysign(1.0, posDiff.x());
                auto ySign = std::copysign(1.0, posDiff.y());
                qreal max = qMax(qAbs(posDiff.x()), qAbs(posDiff.y()));
                endPoint = prevElement + QPointF(max * xSign, max * ySign);
            }
        }
        if (count > 1 && !lastElement.isMoveTo()) {
            path.setElementPositionAt(count - 1, endPoint.x(), endPoint.y());
        } else {
            path.lineTo(endPoint);
        }
    } break;
    case AnnotationTool::RectangleTool:
    case AnnotationTool::EllipseTool:
    case AnnotationTool::BlurTool:
    case AnnotationTool::PixelateTool: {
        const auto count = path.elementCount();
        // We always make the real start point the last point so we can easily keep it without
        // needing to keep a separate point or rectangle. Qt automatically moves the first MoveTo
        // element if one exists, so we can't just keep it at the start.
        // Rectangles are axis aligned on the canvas, which isn't the image's axes after straightening.
        const bool inCanvasSpace = !d->isTransformAxisAligned();
        const auto toCanvas = d->transform.toTransform();
        auto start = path.currentPosition();
        // Can have a negative size with bottom right being visually top left.
        QRectF rect = inCanvasSpace ? QRectF(toCanvas.map(start), toCanvas.map(point)) : QRectF(start, point);
        if (options & ContinueOption::Snap) {
            auto wSign = std::copysign(1.0, rect.width());
            auto hSign = std::copysign(1.0, rect.height());
            qreal max = qMax(qAbs(rect.width()), qAbs(rect.height()));
            rect.setSize({max * wSign, max * hSign});
        }

        if (options & ContinueOption::CenterResize) {
            if (count > 1) {
                auto oldBounds = path.boundingRect();
                rect.moveCenter(inCanvasSpace ? toCanvas.map(oldBounds.center()) : oldBounds.center());
            } else {
                rect.moveCenter(inCanvasSpace ? toCanvas.map(start) : start);
            }
        }
        path.clear();
        if (d->tool->type() == AnnotationTool::EllipseTool) {
            path.addEllipse(rect);
        } else {
            path.addRect(rect);
        }
        // the top left is now the real start point
        path.moveTo(rect.topLeft());
        if (inCanvasSpace) {
            path = toCanvas.inverted().map(path);
        }
    } break;
    case AnnotationTool::TextTool: {
        const auto count = path.elementCount();
        auto rect = path.boundingRect();
        if (count == 1) {
            // BUG: boundingRect won't have the correct position if the only element is a MoveTo.
            // Fixed in https://codereview.qt-project.org/c/qt/qtbase/+/534966.
            rect.moveTo(path.elementAt(0));
        }
        path.translate(point - QPointF{rect.x(), rect.center().y()});
    } break;
    case AnnotationTool::NumberTool: {
        const auto count = path.elementCount();
        auto rect = path.boundingRect();
        if (count == 1) {
            // BUG: boundingRect won't have the correct position if the only element is a MoveTo.
            // Fixed in https://codereview.qt-project.org/c/qt/qtbase/+/534966.
            rect.moveTo(path.elementAt(0));
        }
        path.translate(point - rect.center());
    } break;
    default:
        return;
    }

    if (isLive) {
        // The other traits are only needed once the item is finished.
        Q_EMIT liveItemChanged();
        return;
    }

    Traits::clearForInit(item->traits());
    Traits::fastInitOptTuple(item->traits());

    if (isSelected) {
        *currentItem = *item;
        d->selectedItemWrapper->d->reset();
        d->selectedItemWrapper->d->setSelectedItem(currentItem);
    }
    d->setRepaintRegion(item->renderRect());
}

void AnnotationDocument::finishItem()
{
    const auto currentItem = d->history.currentItem();
    bool isSelected = d->selectedItemWrapper->d->selectedItem == currentItem;
    if (const auto liveItem = std::exchange(d->liveItem, nullptr)) {
        Traits::clearForInit(liveItem->traits());
        Traits::fastInitOptTuple(liveItem->traits());
        d->createInteractivePathLater(liveItem);
        d->setRepaintRegion(liveItem->renderRect());
        Q_EMIT liveItemChanged();
        if (liveItem == currentItem && isSelected) {
            d->selectedItemWrapper->d->reset();
            d->selectedItemWrapper->d->setSelectedItem(currentItem);
            Q_EMIT selectedItemWrapperChanged();
        }
        return;
    }

    const auto &item = isSelected ? d->tempItem : currentItem;
    if (!d->tool->isCreationTool() || !item || !Traits::canBeVisible(item->traits())) {
        return;
    }

    Traits::fastInitOptTuple(item->traits());
    if (isSelected) {
        *currentItem = *item;
    }
    d->createInteractivePathLater(currentItem);
    if (isSelected) {
        d->selectedItemWrapper->d->reset();
        d->selectedItemWrapper->d->setSelectedItem(currentItem);
        Q_EMIT selectedItemWrapperChanged(); // re-evaluate qml bindings
    }
}

void AnnotationDocument::selectItem(const QRectF &rect)
{
    d->selectedItemWrapper->d->setSelectedItem(d->itemAt(rect));
}

void AnnotationDocument::deselectItem()
{
    d->selectedItemWrapper->d->setSelectedItem(nullptr);
}

void AnnotationDocument::deleteSelectedItem()
{
    auto selectedItem = d->selectedItemWrapper->d->selectedItem.lock();
    if (!selectedItem) {
        return;
    }

    auto newItem = std::make_shared<HistoryItem>();
    HistoryItem::setItemRelations(selectedItem, newItem);
    std::get<Traits::Meta::Delete::Opt>(newItem->traits()).emplace();
    d->addItem(newItem);
    deselectItem();
    d->setRepaintRegion(selectedItem->renderRect());
}

void AnnotationDocumentPrivate::addItem(const HistoryItem::shared_ptr &item)
{
    auto wasModified = history.isModified();
    auto result = history.push(item);
    if (result.undoListChanged) {
        Q_EMIT q->undoStackDepthChanged();
    }
    if (result.redoListChanged) {
        Q_EMIT q->redoStackDepthChanged();
    }
    if (wasModified != history.isModified()) {
        Q_EMIT q->modifiedChanged();
    }
}

bool AnnotationDocumentPrivate::canBeLive(const Traits::OptTuple &traits) const
{
    using enum AnnotationTool::Tool;
    if (!isAnyOfToolType(tool->type(), FreehandTool, HighlighterTool, LineTool, ArrowTool, RectangleTool, EllipseTool)) {
        return false;
    }
    const auto &fill = std::get<Traits::Fill::Opt>(traits);
    const auto &stroke = std::get<Traits::Stroke::Opt>(traits);
    if (!std::get<Traits::Geometry::Opt>(traits) || std::get<Traits::Text::Opt>(traits)) {
        return false;
    }
    // Viewports fill the bounding rectangle in image coordinates.
    if (isAnyOfToolType(tool->type(), RectangleTool, EllipseTool) && !isTransformAxisAligned()) {
        return false;
    }
    if (fill) {
        const auto *brush = std::get_if<Traits::Fill::Brush>(&fill.value());
        if (!brush || (brush->style() != Qt::NoBrush && brush->style() != Qt::SolidPattern)) {
            return false;
        }
    }
    if (stroke && stroke->pen.brush().style() != Qt::SolidPattern) {
        return false;
    }
    // Viewports draw highlights with min blending, which only equals darkening for opaque colors.
    return !std::get<Traits::Highlight::Opt>(traits) || (stroke && stroke->pen.color().alpha() == 255);
}

void AnnotationDocumentPrivate::createInteractivePathLater(const HistoryItem::shared_ptr &item)
{
    auto &interactive = std::get<Traits::Interactive::Opt>(item->traits());
    if (!interactive) {
        return;
    }
    // Items with an empty path are invalid, so use a similar one until the exact one is ready.
    const auto &stroke = std::get<Traits::Stroke::Opt>(item->traits());
    const auto &geometry = std::get<Traits::Geometry::Opt>(item->traits());
    interactive->path = stroke && stroke->isValid() ? stroke->path : Traits::minPath(geometry->path);
    QtConcurrent::run([traits = item->traits()] {
        return Traits::createInteractivePath(traits);
    }).then(q, [weakItem = HistoryItem::weak_ptr(item), placeholder = interactive->path](const QPainterPath &path) {
        const auto item = weakItem.lock();
        if (!item) {
            return;
        }
        auto &interactive = std::get<Traits::Interactive::Opt>(item->traits());
        if (interactive && interactive->path == placeholder) {
            interactive->path = path;
        }
    });
}

void AnnotationDocumentPrivate::setRepaintRegion(const QRectF &rect, AnnotationDocument::RepaintTypes types)
{
    // Live items are rendered by the viewports and painted into images once finished.
    if (types == AnnotationDocument::RepaintType::Annotations && currentLiveItem()) {
        return;
    }
    if (rect.isNull() || !canvasRect.intersects(transform.mapRect(rect))) {
        // No point in trying to transform or add to the region if not in the canvas rect.
        return;
    }
    // HACK: workaround not always repainting everywhere it should with fractional scaling.
    auto biggerRect = rect.normalized().adjusted(-1, -1, 0, 0).toAlignedRect();
    /* QRegion has a QRect overload for operator+=, but not for operator|=.
     *
     * `region += rect` is not the same as `region = region.united(rect)`. It will try to add the
     * rect directly instead of making a copy of itself with the rect added.
     *
     * QRegion only works with ints, so we need to convert the rect to image coordinates or ensure
     * The region contains a bit more than the rect with toAlignedRect.
     * We normalize the rect because operator+= will no-op if `rect.isEmpty()`.
     * `QRectF::isEmpty()` is true when the size is 0 or negative.
     */
    if (!canvasRect.intersects(transform.mapRect(biggerRect))) {
        // No point in trying to transform or add to the region if true.
        return;
    }
    const auto oldTypes = this->repaintTypes.load(std::memory_order_relaxed);
    const bool emitRepaintNeeded = repaintRegion.isEmpty() || !oldTypes.testFlags(types);
    repaintRegion += biggerRect;
    // The region keeps growing until the full resolution annotations image is next needed.
    if (repaintRegion.rectCount() > MaxRepaintRegionRects) {
        repaintRegion = repaintRegion.boundingRect();
    }
    const bool annotationsChanged = types.testFlag(AnnotationDocument::RepaintType::Annotations);
    types |= oldTypes;
    this->repaintTypes = types;
    this->repaintTypes.notify_all();
    if (emitRepaintNeeded) {
        Q_EMIT q->repaintNeeded(types);
    }
    if (annotationsChanged) {
        Q_EMIT q->annotationsRegionChanged(QRegion(biggerRect));
    }
}

void AnnotationDocumentPrivate::setRepaintRegion(AnnotationDocument::RepaintTypes types)
{
    const auto oldTypes = this->repaintTypes.load(std::memory_order_relaxed);
    const bool emitRepaintNeeded = repaintRegion.isEmpty() || !oldTypes.testFlags(types);
    repaintRegion = invertedTransform.mapRect(canvasRect).toAlignedRect();
    const bool annotationsChanged = types.testFlag(AnnotationDocument::RepaintType::Annotations);
    types |= oldTypes;
    this->repaintTypes = types;
    this->repaintTypes.notify_all();
    if (emitRepaintNeeded) {
        Q_EMIT q->repaintNeeded(types);
    }
    if (annotationsChanged) {
        Q_EMIT q->annotationsRegionChanged(repaintRegion);
    }
}

//////////////////////////

SelectedItemWrapper::SelectedItemWrapper(AnnotationDocument *document)
    : QObject(document)
    , d(std::make_unique<SelectedItemWrapperPrivate>(this, document))
{
}

SelectedItemWrapper::~SelectedItemWrapper() = default;

void SelectedItemWrapperPrivate::setSelectedItem(const HistoryItem::const_shared_ptr &historyItem)
{
    if (selectedItem == historyItem //
        || (historyItem && !Traits::canBeVisible(historyItem->traits()))) {
        return;
    }

    selectedItem = historyItem;
    if (historyItem) {
        auto &temp = document->d->tempItem;
        temp = std::make_shared<HistoryItem>(*historyItem);
        options.setFlag(AnnotationTool::StrokeOption, //
                        std::get<Traits::Stroke::Opt>(temp->traits()).has_value());

        auto &fill = std::get<Traits::Fill::Opt>(temp->traits());
        options.setFlag(AnnotationTool::FillOption, //
                        fill.has_value() && fill->index() == Traits::Fill::Brush);
        options.setFlag(AnnotationTool::StrengthOption, //
                        fill.has_value()
                            && (fill->index() == Traits::Fill::Blur //
                                || fill->index() == Traits::Fill::Pixelate));

        auto &text = std::get<Traits::Text::Opt>(temp->traits());
        options.setFlag(AnnotationTool::FontOption, text.has_value());
        options.setFlag(AnnotationTool::TextOption, //
                        text && text->index() == Traits::Text::String);
        options.setFlag(AnnotationTool::NumberOption, //
                        text && text->index() == Traits::Text::Number);

        options.setFlag(AnnotationTool::ShadowOption, //
                        std::get<Traits::Shadow::Opt>(temp->traits()).has_value());
        transform = {};
    } else {
        reset();
    }
    // all bindings using the selectedItem property should be re-evalulated when emitted
    Q_EMIT document->selectedItemWrapperChanged();
    Q_EMIT q->hasSelectionChanged();
    Q_EMIT q->optionsChanged();
}

void SelectedItemWrapper::applyTransform(const QMatrix4x4 &matrix)
{
    auto selectedItem = d->selectedItem.lock();
    auto &temp = d->document->d->tempItem;
    if (!selectedItem || !temp || matrix.isIdentity()) {
        return;
    }
    d->document->d->setRepaintRegion(temp->renderRect());
    auto appliedTransform = matrix.toTransform();
    if (appliedTransform.type() == QTransform::TxTranslate) {
        // This is less expensive since we don't regenerate stroke or mousePath when translating.
        Traits::transformTraits(appliedTransform, temp->traits());
    } else {
        auto &path = std::get<Traits::Geometry::Opt>(temp->traits())->path;
        // origin for transformation
        const auto [ox, oy] = path.boundingRect().center();
        // Eliminate unintentional translation.
        // It's unintuitive, but this applies the translation without scaling/shearing it.
        appliedTransform *= QTransform::fromTranslate(ox, oy);
        // This does a scaled/sheared translation.
        appliedTransform.translate(-ox, -oy);
        path = appliedTransform.map(path);
        Traits::reInitTraits(temp->traits());
    }
    // NOTE: the order of arguments for operator* is important.
    // With a different order, the wrong scale/shear would be applied to translations.
    d->transform = d->transform * matrix;
    d->transform.optimize();
    d->document->d->setRepaintRegion(temp->renderRect());
    Q_EMIT transformChanged();
    Q_EMIT geometryPathChanged();
    Q_EMIT mousePathChanged();
}

bool SelectedItemWrapper::commitChanges()
{
    auto selectedItem = d->selectedItem.lock();
    auto &temp = d->document->d->tempItem;
    if (!selectedItem || !temp || !temp->isValid() //
        || temp->traits() == selectedItem->traits()) {
        return false;
    }

    if (!selectedItem->isValid() && selectedItem == d->document->d->history.currentItem()) {
        auto wasModified = d->document->isModified();
        auto result = d->document->d->history.pop();
        if (result.redoListChanged) {
            Q_EMIT d->document->redoStackDepthChanged();
        }
        if (!wasModified) {
            Q_EMIT d->document->modifiedChanged();
        }
    } else {
        HistoryItem::setItemRelations(selectedItem, temp);
    }
    d->document->d->addItem(temp);
    d->setSelectedItem(temp);
    return true;
}

bool SelectedItemWrapperPrivate::reset()
{
    auto &temp = document->d->tempItem;
    if (!q->hasSelection() && options == AnnotationTool::NoOptions) {
        return {};
    }
    bool selectionChanged = false;
    auto selectedItem = this->selectedItem.lock();
    if (selectedItem) {
        selectionChanged = true;
        document->d->setRepaintRegion(selectedItem->renderRect());
    }
    if (temp) {
        document->d->setRepaintRegion(temp->renderRect());
    }
    temp.reset();
    this->selectedItem.reset();
    options = AnnotationTool::NoOptions;
    transform = {};
    // Not emitting selectedItemWrapperChanged.
    // Use the return value to determine if that should be done when necessary.
    return selectionChanged;
}

bool SelectedItemWrapper::hasSelection() const
{
    return !d->selectedItem.expired() && d->document->d->tempItem;
}

AnnotationTool::Options SelectedItemWrapper::options() const
{
    return d->options;
}

int SelectedItemWrapper::strokeWidth() const
{
    auto &temp = d->document->d->tempItem;
    if (!d->options.testFlag(AnnotationTool::StrokeOption) || !temp) {
        return 0;
    }
    auto &stroke = std::get<Traits::Stroke::Opt>(temp->traits());
    return stroke->pen.widthF();
}

void SelectedItemWrapper::setStrokeWidth(int width)
{
    auto &temp = d->document->d->tempItem;
    if (!d->options.testFlag(AnnotationTool::StrokeOption) || !temp) {
        return;
    }
    auto &stroke = std::get<Traits::Stroke::Opt>(temp->traits());
    if (stroke->pen.widthF() == width) {
        return;
    }
    d->document->d->setRepaintRegion(temp->renderRect());
    stroke->pen.setWidthF(width);
    Traits::reInitTraits(temp->traits());
    d->document->d->setRepaintRegion(temp->renderRect());
    Q_EMIT strokeWidthChanged();
    Q_EMIT geometryPathChanged();
    Q_EMIT mousePathChanged();
}

QColor SelectedItemWrapper::strokeColor() const
{
    auto &temp = d->document->d->tempItem;
    if (!d->options.testFlag(AnnotationTool::StrokeOption) || !temp) {
        return {};
    }
    auto &stroke = std::get<Traits::Stroke::Opt>(temp->traits());
    return stroke->pen.color();
}

void SelectedItemWrapper::setStrokeColor(const QColor &color)
{
    auto &temp = d->document->d->tempItem;
    if (!d->options.testFlag(AnnotationTool::StrokeOption) || !temp) {
        return;
    }
    auto &stroke = std::get<Traits::Stroke::Opt>(temp->traits());
    if (stroke->pen.color() == color) {
        return;
    }
    stroke->pen.setColor(color);
    Q_EMIT strokeColorChanged();
    d->document->d->setRepaintRegion(temp->renderRect());
}

QColor SelectedItemWrapper::fillColor() const
{
    auto &temp = d->document->d->tempItem;
    if (!d->options.testFlag(AnnotationTool::FillOption) || !temp) {
        return {};
    }
    auto &fill = std::get<Traits::Fill::Opt>(temp->traits()).value();
    auto &brush = std::get<Traits::Fill::Brush>(fill);
    return brush.color();
}

void SelectedItemWrapper::setFillColor(const QColor &color)
{
    auto &temp = d->document->d->tempItem;
    if (!d->options.testFlag(AnnotationTool::FillOption) || !temp) {
        return;
    }
    auto &fill = std::get<Traits::Fill::Opt>(temp->traits()).value();
    auto &brush = std::get<Traits::Fill::Brush>(fill);
    if (brush.color() == color) {
        return;
    }
    brush = color;
    Q_EMIT fillColorChanged();
    d->document->d->setRepaintRegion(temp->renderRect());
}

qreal SelectedItemWrapper::strength() const
{
    auto &temp = d->document->d->tempItem;
    if (!d->options.testFlag(AnnotationTool::StrengthOption) || !temp) {
        return {};
    }
    auto &fill = std::get<Traits::Fill::Opt>(temp->traits()).value();
    if (auto blur = std::get_if<Traits::Fill::Blur>(&fill)) {
        return blur->strength();
    } else if (auto pixelate = std::get_if<Traits::Fill::Pixelate>(&fill)) {
        return pixelate->strength();
    }
    return 0;
}

void SelectedItemWrapper::setStrength(qreal strength)
{
    auto &temp = d->document->d->tempItem;
    if (!d->options.testFlag(AnnotationTool::StrengthOption) || !temp) {
        return;
    }
    auto &fill = std::get<Traits::Fill::Opt>(temp->traits()).value();
    if (auto blur = std::get_if<Traits::Fill::Blur>(&fill); blur && blur->strength() != strength) {
        blur->setStrength(strength);
        Q_EMIT strengthChanged();
        d->document->d->setRepaintRegion(temp->renderRect());
    } else if (auto pixelate = std::get_if<Traits::Fill::Pixelate>(&fill); pixelate && pixelate->strength() != strength) {
        pixelate->setStrength(strength);
        Q_EMIT strengthChanged();
        d->document->d->setRepaintRegion(temp->renderRect());
    }
}

QFont SelectedItemWrapper::font() const
{
    auto &temp = d->document->d->tempItem;
    if (!d->options.testFlag(AnnotationTool::FontOption) || !temp) {
        return {};
    }
    auto &text = std::get<Traits::Text::Opt>(temp->traits());
    return text->font;
}

void SelectedItemWrapper::setFont(const QFont &font)
{
    auto &temp = d->document->d->tempItem;
    if (!d->options.testFlag(AnnotationTool::FontOption) || !temp) {
        return;
    }
    auto &text = std::get<Traits::Text::Opt>(temp->traits());
    if (text->font == font) {
        return;
    }
    d->document->d->setRepaintRegion(temp->renderRect());
    text->font = font;
    Traits::reInitTraits(temp->traits());
    d->document->d->setRepaintRegion(temp->renderRect());
    Q_EMIT fontChanged();
    Q_EMIT geometryPathChanged();
    Q_EMIT mousePathChanged();
}

QColor SelectedItemWrapper::fontColor() const
{
    auto &temp = d->document->d->tempItem;
    if (!d->options.testFlag(AnnotationTool::FontOption) || !temp) {
        return {};
    }
    auto &text = std::get<Traits::Text::Opt>(temp->traits());
    return text->brush.color();
}

void SelectedItemWrapper::setFontColor(const QColor &color)
{
    auto &temp = d->document->d->tempItem;
    if (!d->options.testFlag(AnnotationTool::FontOption) || !temp) {
        return;
    }
    auto &text = std::get<Traits::Text::Opt>(temp->traits());
    if (text->brush.color() == color) {
        return;
    }
    text->brush = color;
    Q_EMIT fontColorChanged();
    d->document->d->setRepaintRegion(temp->renderRect());
}

int SelectedItemWrapper::number() const
{
    auto &temp = d->document->d->tempItem;
    if (!d->options.testFlag(AnnotationTool::NumberOption) || !temp) {
        return 0;
    }
    auto &text = std::get<Traits::Text::Opt>(temp->traits());
    const auto *number = std::get_if<Traits::Text::Number>(&text.value());
    return number ? *number : 0;
}

void SelectedItemWrapper::setNumber(int number)
{
    auto &temp = d->document->d->tempItem;
    if (!d->options.testFlag(AnnotationTool::NumberOption) || !temp) {
        return;
    }
    auto &text = std::get<Traits::Text::Opt>(temp->traits());
    const auto *oldNumber = std::get_if<Traits::Text::Number>(&text.value());
    if (!oldNumber || *oldNumber == number) {
        return;
    }
    d->document->d->setRepaintRegion(temp->renderRect());
    text.value().emplace<Traits::Text::Number>(number);
    Traits::reInitTraits(temp->traits());
    d->document->d->setRepaintRegion(temp->renderRect());
    Q_EMIT numberChanged();
    Q_EMIT geometryPathChanged();
    Q_EMIT mousePathChanged();
}

QString SelectedItemWrapper::text() const
{
    auto &temp = d->document->d->tempItem;
    if (!d->options.testFlag(AnnotationTool::TextOption) || !temp) {
        return {};
    }
    auto &text = std::get<Traits::Text::Opt>(temp->traits());
    const auto *string = std::get_if<Traits::Text::String>(&text.value());
    return string ? *string : QString{};
}

void SelectedItemWrapper::setText(const QString &string)
{
    auto &temp = d->document->d->tempItem;
    if (!d->options.testFlag(AnnotationTool::TextOption) || !temp) {
        return;
    }
    auto &text = std::get<Traits::Text::Opt>(temp->traits());
    const auto *oldString = std::get_if<Traits::Text::String>(&text.value());
    if (!oldString || *oldString == string) {
        return;
    }
    d->document->d->setRepaintRegion(temp->renderRect());
    text.value().emplace<Traits::Text::String>(string);
    Traits::reInitTraits(temp->traits());
    d->document->d->setRepaintRegion(temp->renderRect());
    Q_EMIT textChanged();
    Q_EMIT geometryPathChanged();
    Q_EMIT mousePathChanged();
}

bool SelectedItemWrapper::hasShadow() const
{
    auto &temp = d->document->d->tempItem;
    if (!d->options.testFlag(AnnotationTool::ShadowOption) || !temp) {
        return false;
    }
    auto &shadow = std::get<Traits::Shadow::Opt>(temp->traits());
    return shadow ? shadow->enabled : false;
}

void SelectedItemWrapper::setShadow(bool enabled)
{
    auto &temp = d->document->d->tempItem;
    if (!d->options.testFlag(AnnotationTool::ShadowOption) || !temp) {
        return;
    }
    auto &shadow = std::get<Traits::Shadow::Opt>(temp->traits());
    if (shadow->enabled == enabled) {
        return;
    }
    d->document->d->setRepaintRegion(temp->renderRect());
    shadow->enabled = enabled;
    Traits::reInitTraits(temp->traits());
    d->document->d->setRepaintRegion(temp->renderRect());
    Q_EMIT shadowChanged();
}

QPainterPath SelectedItemWrapper::geometryPath() const
{
    auto &temp = d->document->d->tempItem;
    if (!hasSelection()) {
        return {};
    }
    return Traits::geometryPath(temp->traits());
}

QPainterPath SelectedItemWrapper::mousePath() const
{
    auto &temp = d->document->d->tempItem;
    if (!hasSelection()) {
        return {};
    }
    return Traits::interactivePath(temp->traits());
}

QMatrix4x4 SelectedItemWrapper::transform() const
{
    return d->transform;
}

QDebug operator<<(QDebug debug, const SelectedItemWrapper *wrapper)
{
    QDebugStateSaver stateSaver(debug);
    debug.nospace();
    debug << "SelectedItemWrapper(";
    if (!wrapper) {
        return debug << "0x0)";
    }
    debug << (const void *)wrapper;
    // debug << ",\n  selectedItem=" << wrapper->d->selectedItem().lock().get();
    debug << ')';
    return debug;
}

#include <moc_annotationdocument.cpp>
