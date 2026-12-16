// SPDX-FileCopyrightText: 2026 GotoFinal
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "../src/annotations/annotationdocument.h"
#include "../src/annotations/annotationtool.h"

#include <QColorSpace>
#include <QImage>
#include <QMatrix4x4>
#include <QTest>
#include <cmath>

using namespace Qt::StringLiterals;

class AnnotationDocumentTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testRotateAndFlipKeepCanvasOnImage_data();
    void testRotateAndFlipKeepCanvasOnImage();
    void testUndoCropAfterRotate();
    void testStraighten_data();
    void testStraighten();
    void testStraightenUndoRedo();
    void testStraightenAgainReplacesStraighten();
    void testStraightenAfterRotateAndFlip();
    void testRectangleOnStraightenedImage();
    void testStraightenToCurrentAngle();
    void testGrayImage();
    void testToneUndoRedo();
    void testSingularColorMatrixUndo();
    void testColorAdjustmentOrder();
    void testToolOptionsFollowTypeChange();
};

namespace
{
constexpr QSize ImageSize{400, 300};

QImage opaqueImage()
{
    QImage image(ImageSize, QImage::Format_RGB32);
    image.fill(QColor(200, 100, 50));
    return image;
}

// Koko's editor rotates and flips as seen on screen: applyTransform() takes a matrix
// for image coordinates, so it applies transform⁻¹ · viewerMatrix · transform.
QMatrix4x4 forViewer(const QMatrix4x4 &transform, const QMatrix4x4 &viewerMatrix)
{
    return transform.inverted() * viewerMatrix * transform;
}

QMatrix4x4 rotateForViewer(const QMatrix4x4 &transform, qreal degrees)
{
    QMatrix4x4 rotation;
    rotation.rotate(degrees, 0, 0, 1);
    return forViewer(transform, rotation);
}

QMatrix4x4 flipForViewer(const QMatrix4x4 &transform, qreal xScale, qreal yScale)
{
    QMatrix4x4 flip;
    flip.scale(xScale, yScale, 1);
    return forViewer(transform, flip);
}

void applyStep(AnnotationDocument &document, char step)
{
    switch (step) {
    case 'r':
        document.applyTransform(rotateForViewer(document.transform(), 90));
        break;
    case 'l':
        document.applyTransform(rotateForViewer(document.transform(), -90));
        break;
    case 'h':
        document.applyTransform(flipForViewer(document.transform(), -1, 1));
        break;
    case 'v':
        document.applyTransform(flipForViewer(document.transform(), 1, -1));
        break;
    }
}

bool fuzzyEqual(const QRectF &a, const QRectF &b, qreal tolerance = 1e-6)
{
    return std::abs(a.left() - b.left()) < tolerance && std::abs(a.top() - b.top()) < tolerance //
        && std::abs(a.right() - b.right()) < tolerance && std::abs(a.bottom() - b.bottom()) < tolerance;
}

int transparentOrBlackPixels(const QImage &image)
{
    int count = 0;
    for (int y = 0; y < image.height(); ++y) {
        for (int x = 0; x < image.width(); ++x) {
            const QColor color = image.pixelColor(x, y);
            count += color.alpha() < 255 || (color.red() < 100 && color.green() < 50);
        }
    }
    return count;
}
}

void AnnotationDocumentTest::testRotateAndFlipKeepCanvasOnImage_data()
{
    QTest::addColumn<QByteArray>("steps");
    QTest::newRow("rotate right") << QByteArray("r");
    QTest::newRow("rotate left twice") << QByteArray("ll");
    QTest::newRow("flip then rotate") << QByteArray("hr");
    QTest::newRow("rotate then flip") << QByteArray("rh");
    QTest::newRow("flip both then rotate") << QByteArray("hvl");
    QTest::newRow("mixed") << QByteArray("rvhlr");
}

void AnnotationDocumentTest::testRotateAndFlipKeepCanvasOnImage()
{
    QFETCH(QByteArray, steps);
    AnnotationDocument document;
    document.setBaseImage(opaqueImage());
    for (const char step : steps) {
        applyStep(document, step);
        QVERIFY2(fuzzyEqual(document.canvasRect(), document.transform().mapRect(QRectF(QPointF(), ImageSize))),
                 qPrintable(QStringLiteral("after %1").arg(QLatin1Char(step))));
        const QImage rendered = document.renderToImage();
        QCOMPARE(rendered.size(), document.imageSize().toSize());
        QCOMPARE(transparentOrBlackPixels(rendered), 0);
    }
    for (qsizetype i = 0; i < steps.size(); ++i) {
        document.undo();
    }
    QCOMPARE(document.canvasRect(), QRectF(QPointF(), ImageSize));
    QVERIFY(document.transform().isIdentity());
}

void AnnotationDocumentTest::testUndoCropAfterRotate()
{
    AnnotationDocument document;
    document.setBaseImage(opaqueImage());
    applyStep(document, 'r');
    const QRectF rotatedCanvas = document.canvasRect();
    document.cropCanvas(QRectF(10, 20, 100, 50));
    QCOMPARE(document.canvasRect().size(), QSizeF(100, 50));
    document.undo();
    QCOMPARE(document.canvasRect(), rotatedCanvas);
    document.redo();
    QCOMPARE(document.canvasRect().size(), QSizeF(100, 50));
}

void AnnotationDocumentTest::testStraighten_data()
{
    QTest::addColumn<qreal>("degrees");
    QTest::newRow("small clockwise") << 3.5;
    QTest::newRow("counterclockwise") << -12.0;
    QTest::newRow("near limit") << 44.0;
}

void AnnotationDocumentTest::testStraighten()
{
    QFETCH(qreal, degrees);
    AnnotationDocument document;
    document.setBaseImage(opaqueImage());
    document.straighten(degrees);
    QCOMPARE(document.undoStackDepth(), 1);
    QVERIFY(std::abs(document.straightenAngle() - degrees) < 1e-4);

    const QRectF canvas = document.canvasRect();
    const qreal aspectRatio = qreal(ImageSize.width()) / ImageSize.height();
    QVERIFY(std::abs(canvas.width() / canvas.height() - aspectRatio) < 0.02);
    // The canvas must be the largest such rectangle, apart from rounding to whole pixels.
    const qreal radians = qDegreesToRadians(std::abs(degrees));
    const qreal w = ImageSize.width() / 2.0;
    const qreal h = ImageSize.height() / 2.0;
    const qreal fit = std::min(w / (w * std::cos(radians) + h * std::sin(radians)), h / (w * std::sin(radians) + h * std::cos(radians)));
    QVERIFY(canvas.width() <= ImageSize.width() * fit);
    QVERIFY(canvas.width() >= ImageSize.width() * fit - 4);
    // The canvas is centered on the image center.
    const QPointF imageCenter = document.transform().map(QPointF(w, h));
    QVERIFY(QLineF(canvas.center(), imageCenter).length() < 1.5);

    const QImage rendered = document.renderToImage();
    QCOMPARE(rendered.size(), document.imageSize().toSize());
    QCOMPARE(transparentOrBlackPixels(rendered), 0);
}

void AnnotationDocumentTest::testStraightenUndoRedo()
{
    AnnotationDocument document;
    document.setBaseImage(opaqueImage());
    document.cropCanvas(QRectF(50, 40, 200, 150));
    const QRectF croppedCanvas = document.canvasRect();
    document.straighten(-8);
    const QRectF straightenedCanvas = document.canvasRect();
    const QMatrix4x4 straightenedTransform = document.transform();
    QVERIFY(straightenedCanvas.width() < croppedCanvas.width());

    document.undo();
    QCOMPARE(document.canvasRect(), croppedCanvas);
    QVERIFY(document.transform().isIdentity());
    QCOMPARE(document.straightenAngle(), 0.0);

    document.redo();
    QCOMPARE(document.canvasRect(), straightenedCanvas);
    QCOMPARE(document.transform(), straightenedTransform);
    QCOMPARE(transparentOrBlackPixels(document.renderToImage()), 0);
}

void AnnotationDocumentTest::testStraightenAgainReplacesStraighten()
{
    AnnotationDocument document;
    document.setBaseImage(opaqueImage());
    document.straighten(10);
    document.straighten(4);
    QCOMPARE(document.undoStackDepth(), 1);
    QVERIFY(std::abs(document.straightenAngle() - 4) < 1e-4);
    document.straighten(10);
    const QRectF straightenedTo10 = document.canvasRect();
    document.straighten(0);
    QCOMPARE(document.undoStackDepth(), 0);
    QCOMPARE(document.canvasRect(), QRectF(QPointF(), ImageSize));
    document.straighten(10);
    QCOMPARE(document.canvasRect(), straightenedTo10);
}

void AnnotationDocumentTest::testStraightenAfterRotateAndFlip()
{
    AnnotationDocument document;
    document.setBaseImage(opaqueImage());
    applyStep(document, 'h');
    applyStep(document, 'r');
    document.straighten(7);
    QVERIFY(std::abs(document.straightenAngle() - 7) < 1e-4);
    QCOMPARE(transparentOrBlackPixels(document.renderToImage()), 0);

    // Rotating and flipping keep the straightened canvas on the image.
    applyStep(document, 'l');
    QVERIFY(std::abs(document.straightenAngle() - 7) < 1e-4);
    QCOMPARE(transparentOrBlackPixels(document.renderToImage()), 0);
    const QSizeF size = document.canvasRect().size();
    applyStep(document, 'v');
    QVERIFY(std::abs(document.straightenAngle() + 7) < 1e-4);
    QVERIFY2(fuzzyEqual(QRectF(QPointF(), document.canvasRect().size()), QRectF(QPointF(), size)),
             qPrintable(QStringLiteral("%1x%2 %3x%4").arg(document.canvasRect().width(), 0, 'g', 12).arg(document.canvasRect().height(), 0, 'g', 12).arg(size.width(), 0, 'g', 12).arg(size.height(), 0, 'g', 12)));
    QCOMPARE(transparentOrBlackPixels(document.renderToImage()), 0);
}

void AnnotationDocumentTest::testRectangleOnStraightenedImage()
{
    AnnotationDocument document;
    document.setBaseImage(opaqueImage());
    document.straighten(10);
    document.tool()->setType(AnnotationTool::RectangleTool);
    document.tool()->setShadow(false);
    const auto canvasToImage = document.inputTransform();
    document.beginItem(canvasToImage.map(QPointF(20, 20)));
    document.continueItem(canvasToImage.map(QPointF(150, 90)));
    document.finishItem();

    const QImage annotations = document.annotationsImage();
    for (const QPoint edgePoint : {QPoint(25, 20), QPoint(145, 20), QPoint(25, 90), QPoint(145, 90), QPoint(20, 55), QPoint(150, 55)}) {
        QVERIFY2(annotations.pixelColor(edgePoint).alpha() > 0, qPrintable(QStringLiteral("%1,%2").arg(edgePoint.x()).arg(edgePoint.y())));
    }
    QCOMPARE(annotations.pixelColor(QPoint(150, 25)).alpha(), 255);
    QCOMPARE(annotations.pixelColor(QPoint(160, 25)).alpha(), 0);
}

void AnnotationDocumentTest::testStraightenToCurrentAngle()
{
    AnnotationDocument document;
    document.setBaseImage(opaqueImage());
    document.straighten(5);
    const QRectF canvas = document.canvasRect();
    document.straighten(5);
    QCOMPARE(document.undoStackDepth(), 1);
    QCOMPARE(document.canvasRect(), canvas);

    document.undo();
    document.straighten(0);
    QCOMPARE(document.redoStackDepth(), 1);
}

void AnnotationDocumentTest::testGrayImage()
{
    QImage image(ImageSize, QImage::Format_Grayscale8);
    image.fill(QColor(100, 100, 100));
    image.setColorSpace(QColorSpace(QColorSpace(QColorSpace::SRgb).whitePoint(), QColorSpace::TransferFunction::SRgb));
    AnnotationDocument document;
    document.setBaseImage(image);

    const QImage rendered = document.renderToImage();
    QCOMPARE(rendered.colorSpace().colorModel(), QColorSpace::ColorModel::Rgb);
    QCOMPARE(rendered.pixelColor(10, 10), QColor(100, 100, 100));
    QVERIFY(!document.autoColorAdjustment()[u"matrix"_s].value<QMatrix4x4>().isIdentity());
}

void AnnotationDocumentTest::testToneUndoRedo()
{
    QImage image(ImageSize, QImage::Format_RGB32);
    image.fill(QColor(40, 40, 40));
    image.setColorSpace(QColorSpace::SRgb);
    AnnotationDocument document;
    document.setBaseImage(image);

    document.applyColorAdjustment({}, 1, 1, 0, 0);
    QCOMPARE(document.undoStackDepth(), 1);
    const int lifted = document.renderToImage().pixelColor(200, 150).red();
    QCOMPARE_GT(lifted, 60);

    document.applyColorAdjustment({}, 1, 0, 0, -1);
    QCOMPARE_LT(document.renderToImage().pixelColor(0, 0).red(), lifted);

    document.undo();
    QCOMPARE(document.renderToImage().pixelColor(0, 0).red(), lifted);
    document.undo();
    QCOMPARE(document.renderToImage().pixelColor(200, 150), QColor(40, 40, 40));
    document.redo();
    QCOMPARE(document.renderToImage().pixelColor(200, 150).red(), lifted);
}

void AnnotationDocumentTest::testSingularColorMatrixUndo()
{
    QImage image(ImageSize, QImage::Format_RGB32);
    image.fill(QColor(200, 40, 40));
    image.setColorSpace(QColorSpace::SRgb);
    AnnotationDocument document;
    document.setBaseImage(image);

    const QMatrix4x4 gray(0.2126f, 0.7152f, 0.0722f, 0, 0.2126f, 0.7152f, 0.0722f, 0, 0.2126f, 0.7152f, 0.0722f, 0, 0, 0, 0, 1);
    document.applyColorAdjustment(gray);
    const QColor grayed = document.renderToImage().pixelColor(10, 10);
    QCOMPARE(grayed.red(), grayed.blue());

    document.undo();
    QCOMPARE(document.renderToImage().pixelColor(10, 10), QColor(200, 40, 40));
    document.redo();
    QCOMPARE(document.renderToImage().pixelColor(10, 10), grayed);
}

void AnnotationDocumentTest::testColorAdjustmentOrder()
{
    QImage image(ImageSize, QImage::Format_RGB32);
    image.fill(QColor(100, 100, 100));
    image.setColorSpace(QColorSpace::SRgb);
    AnnotationDocument document;
    document.setBaseImage(image);

    QMatrix4x4 warm;
    warm.scale(1.5f, 1, 0.5f);
    document.applyColorAdjustment(warm);
    const QMatrix4x4 gray(0.2126f, 0.7152f, 0.0722f, 0, 0.2126f, 0.7152f, 0.0722f, 0, 0.2126f, 0.7152f, 0.0722f, 0, 0, 0, 0, 1);
    document.applyColorAdjustment(gray);

    const QColor color = document.renderToImage().pixelColor(10, 10);
    QCOMPARE(color.red(), color.blue());
}

void AnnotationDocumentTest::testToolOptionsFollowTypeChange()
{
    AnnotationTool tool(nullptr);
    tool.setType(AnnotationTool::NoTool);
    const QRectF cropRect(10, 20, 30, 40);
    connect(&tool, &AnnotationTool::typeChanged, &tool, [&tool, cropRect] {
        tool.setGeometry(cropRect);
    });
    tool.setType(AnnotationTool::CropTool);
    QVERIFY(tool.options().testFlag(AnnotationTool::GeometryOption));
    QCOMPARE(tool.geometry(), cropRect);
}

QTEST_MAIN(AnnotationDocumentTest)

#include "annotationdocumenttest.moc"
