// SPDX-FileCopyrightText: 2026 GotoFinal
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "../src/annotations/annotationdocument.h"

#include <QColorSpace>
#include <QImage>
#include <QMatrix4x4>
#include <QTest>

class AnnotationDocumentTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testColorAdjustmentOrder();
};

namespace
{
constexpr QSize ImageSize{400, 300};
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

QTEST_MAIN(AnnotationDocumentTest)

#include "annotationdocumenttest.moc"
