// SPDX-FileCopyrightText: 2026 Noah Davis <noahadvs@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "../src/annotations/coloradjustment.h"
#include "stackblurtest_helpers.h"
#include <QColor>
#include <QColorSpace>
#include <QColorTransform>
#include <QRgbaFloat>
#include <QImage>
#include <QObject>
#include <QTest>

using namespace Qt::StringLiterals;

class ColorAdjustmentTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void test();
    void testMatchesReference_data();
    void testMatchesReference();
    void testToneCurve();
    void testToneKeepsHue();
    void testVignette();
};

void ColorAdjustmentTest::test()
{
    using enum ImageComparison::Result;
    std::string debugString; // needed for QVERIFY2
    auto setDebugString = [&debugString]<typename Expected = void>(const auto &gotValue, const auto &forOther, const Expected *expected = nullptr) {
        if constexpr (!std::same_as<Expected, void>) {
            debugString =
                u"Got %1 for %2\n    Expected: %3"_s.arg(QDebug::toString(gotValue), QDebug::toString(forOther), QDebug::toString(*expected)).toStdString();
        } else {
            debugString = u"Got %1 for %2"_s.arg(QDebug::toString(gotValue), QDebug::toString(forOther)).toStdString();
        }
    };

    // Set up test matrices
    using Flag = QMatrix4x4::Flag;
    const QMatrix4x4 identityMatrix{};
    const QMap<QMatrix4x4::Flag, QMatrix4x4> matrices{
        {Flag::Translation,
         [] {
             QMatrix4x4 m;
             m.translate(0.125f, 0.25f, 0.375f);
             return m;
         }()},
        {Flag::Scale,
         [] {
             QMatrix4x4 m;
             m.scale(0.875f, 0.75f, 0.625f);
             return m;
         }()},
        {Flag::Rotation2D,
         [] {
             QMatrix4x4 m;
             m.rotate(45.0f, 0.0f, 0.0f, 1.0f);
             return m;
         }()},
        {Flag::Rotation,
         [] {
             QMatrix4x4 m;
             m.rotate(45.0f, 1.0f, 1.0f, 1.0f);
             return m;
         }()},
        {Flag::General,
         [] {
             QMatrix4x4 m;
             m.setRow(3, {0.25f, 0.25f, 0.25f, 1.0f});
             return m;
         }()},
    };
    // Make sure the matrices have been set correctly for the test
    for (auto it = matrices.begin(); it != matrices.end(); ++it) {
        QCOMPARE(it->flags(), it.key());
    }

    const QColorSpace sRGB = QColorSpace::SRgb;
    constexpr auto customGamma = 1.23456f;
    constexpr std::array colors{
        QColor(128, 0, 0, 192), // red 50%, alpha 75%
        QColor(0, 128, 0, 192), // green 50%, alpha 75%
        QColor(0, 0, 128, 192), // blue 50%, alpha 75%
        QColor(128, 128, 128, 192), // gray 50%, alpha 75%
    };
    constexpr auto width = 2;
    constexpr auto height = 2;
    auto getImage = [&](QImage::Format format) {
        QImage image(width, height, format);
        image.setColorSpace(sRGB);
        image.setPixelColor(0, 0, colors[0]);
        image.setPixelColor(1, 0, colors[1]);
        image.setPixelColor(0, 1, colors[2]);
        image.setPixelColor(1, 1, colors[3]);
        return image;
    };
    auto format = QImage::Format_RGBA64_Premultiplied;
    QImage image1 = getImage(format);
    QVERIFY(!image1.isNull());
    setDebugString(image1.colorSpace(), format);
    QVERIFY2(image1.colorSpace() == sRGB, debugString.c_str());
    QImage image2;
    const QMatrix4x4 *lastMatrix = &identityMatrix;
    auto testMatrix = [&](const QMatrix4x4 &matrix) {
        lastMatrix = &matrix;
        image2 = image1;
        ColorAdjustment::adjust(image2, matrix, sRGB.gamma() / sRGB.gamma());
        auto result = ImageComparison::compare<QRgb>(image1, image2);
        setDebugString(result, std::tuple{format, matrix});
        return result;
    };
    auto testGamma = [&]() {
        lastMatrix = &identityMatrix;
        image2 = image1;
        ColorAdjustment::adjust(image2, identityMatrix, customGamma / sRGB.gamma());
        auto result = ImageComparison::compare<QRgb>(image1, image2);
        setDebugString(result, std::tuple{format, sRGB.gamma(), customGamma});
        return result;
    };
    auto testMatrixWithGamma = [&](const QMatrix4x4 &matrix) {
        lastMatrix = &matrix;
        image2 = image1;
        ColorAdjustment::adjust(image2, matrix, customGamma / sRGB.gamma());
        auto result = ImageComparison::compare<QRgb>(image1, image2);
        setDebugString(result, std::tuple{format, matrix, sRGB.gamma(), customGamma});
        return result;
    };

    // with no change
    {
        const auto result = testMatrix(identityMatrix);
        QVERIFY2(result == ExactSamePixels, debugString.c_str());
    }

    // with matrix
    for (auto it = matrices.begin(); it != matrices.end(); ++it) {
        const auto result = testMatrix(*it);
        QVERIFY2(result == PixelDifferent, debugString.c_str());
    }

    // with new gamma
    {
        const auto result = testGamma();
        QVERIFY2(result == PixelDifferent, debugString.c_str());
    }

    // with matrix and new gamma
    for (auto it = matrices.begin(); it != matrices.end(); ++it) {
        const auto result = testMatrixWithGamma(*it);
        QVERIFY2(result == PixelDifferent, debugString.c_str());
    }

    // Make sure format is kept
    setDebugString(image2.format(), format);
    QVERIFY2(image2.format() == format, debugString.c_str());

    QImage img("/home/noah/Pictures/Screenshots/Screenshot_20260714_225601.png"_L1, "PNG");
    img.convertTo(QImage::Format_ARGB32_Premultiplied);
    QMatrix4x4 mat;
    mat.translate(0.1, 0.1, 0.1);
    ColorAdjustment::adjust(img, mat);
    img.save("./test.png"_L1, "PNG");
}

void ColorAdjustmentTest::testMatchesReference_data()
{
    QTest::addColumn<QImage::Format>("format");
    QTest::addColumn<int>("tolerance");
    QTest::newRow("RGB32") << QImage::Format_RGB32 << 1;
    QTest::newRow("ARGB32") << QImage::Format_ARGB32 << 1;
    QTest::newRow("ARGB32_Premultiplied") << QImage::Format_ARGB32_Premultiplied << 2;
    QTest::newRow("RGBA8888") << QImage::Format_RGBA8888 << 1;
    QTest::newRow("RGBA64") << QImage::Format_RGBA64 << 1;
    QTest::newRow("RGBA64_Premultiplied") << QImage::Format_RGBA64_Premultiplied << 1;
    QTest::newRow("RGBA32FPx4") << QImage::Format_RGBA32FPx4 << 1;
    QTest::newRow("Grayscale8") << QImage::Format_Grayscale8 << 1;
}

void ColorAdjustmentTest::testMatchesReference()
{
    QFETCH(QImage::Format, format);
    QFETCH(int, tolerance);
    QImage image(400, 300, format);
    image.setColorSpace(QColorSpace::SRgb);
    for (int y = 0; y < image.height(); ++y) {
        for (int x = 0; x < image.width(); ++x) {
            image.setPixelColor(x, y, QColor(x * 255 / 399, y * 255 / 299, (x + y) % 256, 128 + (x * y) % 128));
        }
    }
    QMatrix4x4 matrix(1.2f, 0.1f, -0.05f, -0.01f, //
                      0.0f, 0.9f, 0.1f, 0.02f,
                      0.05f, 0.0f, 1.1f, 0.0f,
                      0.0f, 0.0f, 0.0f, 1.0f);
    constexpr float gamma = 1.3f;
    QImage adjusted = image;
    ColorAdjustment::adjust(adjusted, matrix, gamma);
    QCOMPARE(adjusted.format(), format);

    const QColorSpace linear = QColorSpace(QColorSpace::SRgb).withTransferFunction(QColorSpace::TransferFunction::Linear);
    const QColorTransform toLinear = QColorSpace(QColorSpace::SRgb).transformationToColorSpace(linear);
    const QColorTransform toSRgb = linear.transformationToColorSpace(QColorSpace::SRgb);
    const bool gray = format == QImage::Format_Grayscale8;
    int worst = 0;
    for (int y = 0; y < image.height(); ++y) {
        for (int x = 0; x < image.width(); ++x) {
            const QColor original = image.pixelColor(x, y);
            QRgbaFloat32 color = toLinear.map(QRgbaFloat32{float(original.redF()), float(original.greenF()), float(original.blueF()), 1.0f});
            const QVector3D mapped = matrix.map(QVector3D(color.r, color.g, color.b));
            color = {mapped.x(), mapped.y(), mapped.z(), 1.0f};
            if (gray) {
                color.r = color.g = color.b = (mapped.x() + mapped.y() + mapped.z()) / 3;
            }
            for (float *channel : {&color.r, &color.g, &color.b}) {
                *channel = std::pow(std::clamp(*channel, 0.0f, 1.0f), 1 / gamma);
            }
            color = toSRgb.map(color);
            const QColor result = adjusted.pixelColor(x, y);
            for (const auto [expected, actual] : {std::pair{color.r, result.redF()}, {color.g, result.greenF()}, {color.b, result.blueF()}}) {
                worst = std::max(worst, int(std::lround(std::abs(expected - actual) * 255)));
            }
        }
    }
    QVERIFY2(worst <= tolerance, qPrintable(QString::number(worst)));
}

void ColorAdjustmentTest::testToneCurve()
{
    using ColorAdjustment::Tone;
    using ColorAdjustment::toneLuminance;
    for (const float luminance : {0.0f, 0.01f, 0.2f, 0.5f, 1.0f}) {
        QCOMPARE_LT(std::abs(toneLuminance(luminance, Tone{}) - luminance), 1e-6f);
    }

    QCOMPARE_GT(toneLuminance(0.01f, Tone{.shadows = 1}), 0.03f);
    QCOMPARE_LT(toneLuminance(0.01f, Tone{.shadows = -1}), 0.005f);
    QCOMPARE_GT(toneLuminance(0.6f, Tone{.highlights = 1}), 0.7f);
    QCOMPARE_LT(toneLuminance(0.6f, Tone{.highlights = -1}), 0.5f);
    // Black and white stay where they are.
    for (const Tone tone : {Tone{.shadows = 1}, Tone{.shadows = -1}, Tone{.highlights = 1}, Tone{.highlights = -1}}) {
        QCOMPARE(toneLuminance(0, tone), 0);
        QCOMPARE_LT(std::abs(toneLuminance(1, tone) - 1), 1e-6f);
    }

    for (const float shadows : {-2.0f, -1.0f, 1.0f, 2.0f}) {
        for (const float highlights : {-2.0f, -1.0f, 1.0f, 2.0f}) {
            float previous = 0;
            for (int i = 0; i <= 1000; ++i) {
                const float luminance = toneLuminance(i / 1000.0f, Tone{shadows, highlights, 0});
                QCOMPARE_GE(luminance, previous);
                previous = luminance;
            }
        }
    }
}

void ColorAdjustmentTest::testToneKeepsHue()
{
    QImage image(1, 1, QImage::Format_RGBA32FPx4);
    image.setColorSpace(QColorSpace::SRgbLinear);
    auto pixel = reinterpret_cast<QRgbaFloat32 *>(image.bits());
    *pixel = {0.04f, 0.02f, 0.01f, 1};
    ColorAdjustment::adjust(image, {}, 1, ColorAdjustment::Tone{.shadows = 1});

    QCOMPARE_GT(pixel->r, 0.04f);
    QCOMPARE_LT(std::abs(pixel->g / pixel->r - 0.5f), 1e-6f);
    QCOMPARE_LT(std::abs(pixel->b / pixel->r - 0.25f), 1e-6f);
}

void ColorAdjustmentTest::testVignette()
{
    QImage image(101, 51, QImage::Format_RGB32);
    image.fill(QColor(128, 128, 128));
    image.setColorSpace(QColorSpace::SRgb);
    QImage darkened = image;
    ColorAdjustment::adjust(darkened, {}, 1, ColorAdjustment::Tone{.vignette = -1});
    QImage lightened = image;
    ColorAdjustment::adjust(lightened, {}, 1, ColorAdjustment::Tone{.vignette = 1});

    QCOMPARE(darkened.pixelColor(50, 25), image.pixelColor(50, 25));
    QCOMPARE(lightened.pixelColor(50, 25), image.pixelColor(50, 25));
    for (const QPoint corner : {QPoint(0, 0), QPoint(100, 0), QPoint(0, 50), QPoint(100, 50)}) {
        QCOMPARE_LT(darkened.pixelColor(corner).red(), 70);
        QCOMPARE_GT(lightened.pixelColor(corner).red(), 200);
    }
    QCOMPARE(darkened.pixelColor(0, 0), darkened.pixelColor(100, 50));
    QCOMPARE_LT(darkened.pixelColor(0, 0).red(), darkened.pixelColor(0, 25).red());
}

QTEST_GUILESS_MAIN(ColorAdjustmentTest)

#include "coloradjustmenttest.moc"
