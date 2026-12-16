// SPDX-FileCopyrightText: 2026 GotoFinal
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "../src/annotations/autoenhance.h"
#include "../src/annotations/coloradjustment.h"

#include <QColor>
#include <QColorSpace>
#include <QImage>
#include <QTest>

#include <algorithm>
#include <vector>

using namespace AutoEnhance;

class AutoEnhanceTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void testDarkLowContrast();
    void testWellExposedStaysClose();
    void testColorCastIsReduced();
    void testStrength();
    void testTransparent();
    void testGrayscale();
};

namespace
{
// Each pixel gets a value from 0 to 1 along a diagonal, through a mapping to an sRGB color.
QImage gradient(auto &&colorAt)
{
    QImage image(400, 300, QImage::Format_RGB32);
    for (int y = 0; y < image.height(); ++y) {
        for (int x = 0; x < image.width(); ++x) {
            const qreal t = (qreal(x) / (image.width() - 1) + qreal(y) / (image.height() - 1)) / 2;
            image.setPixelColor(x, y, colorAt(t));
        }
    }
    return image;
}

QImage adjusted(QImage image, const Adjustment &adjustment)
{
    ColorAdjustment::adjust(image, adjustment.matrix, adjustment.gamma);
    return image;
}

std::vector<float> values(const QImage &image, auto &&valueOf)
{
    std::vector<float> result;
    for (int y = 0; y < image.height(); ++y) {
        for (int x = 0; x < image.width(); ++x) {
            result.push_back(valueOf(image.pixelColor(x, y)));
        }
    }
    std::ranges::sort(result);
    return result;
}

float lightness(const QColor &color)
{
    return color.lightnessF();
}

float percentile(const std::vector<float> &sorted, float fraction)
{
    return sorted[std::lround(fraction * (sorted.size() - 1))];
}

float meanRatio(const QImage &image, auto &&channel, auto &&reference)
{
    double sum = 0;
    double referenceSum = 0;
    for (int y = 0; y < image.height(); ++y) {
        for (int x = 0; x < image.width(); ++x) {
            const QColor color = image.pixelColor(x, y);
            sum += channel(color);
            referenceSum += reference(color);
        }
    }
    return sum / referenceSum;
}
}

void AutoEnhanceTest::testDarkLowContrast()
{
    const QImage image = gradient([](qreal t) {
        const qreal v = 0.08 + 0.35 * t;
        return QColor::fromRgbF(v, v, v);
    });
    const QImage result = adjusted(image, analyze(image));
    const auto before = values(image, lightness);
    const auto after = values(result, lightness);
    // The gain is limited, so the brightest pixels don't reach white.
    QVERIFY(percentile(after, 0.999f) > 0.75f);
    QVERIFY(percentile(after, 0.5f) > percentile(before, 0.5f) + 0.15f);
    QVERIFY(percentile(after, 0.001f) <= percentile(before, 0.001f));
}

void AutoEnhanceTest::testWellExposedStaysClose()
{
    const QImage image = gradient([](qreal t) {
        return QColor::fromRgbF(t, t, t);
    });
    const Adjustment adjustment = analyze(image);
    QVERIFY2(std::abs(adjustment.gamma - 1) < 0.1f, qPrintable(QString::number(adjustment.gamma)));
    const auto before = values(image, lightness);
    const auto after = values(adjusted(image, adjustment), lightness);
    for (const float fraction : {0.1f, 0.5f, 0.9f}) {
        QVERIFY(std::abs(percentile(after, fraction) - percentile(before, fraction)) < 0.06f);
    }
}

void AutoEnhanceTest::testColorCastIsReduced()
{
    const QImage image = gradient([](qreal t) {
        const qreal v = 0.1 + 0.8 * t;
        return QColor::fromRgbF(v * 0.85, v * 0.9, v);
    });
    const QImage result = adjusted(image, analyze(image));
    const auto blue = [](const QColor &color) {
        return color.blueF();
    };
    const auto red = [](const QColor &color) {
        return color.redF();
    };
    const float before = meanRatio(image, blue, red);
    const float after = meanRatio(result, blue, red);
    QVERIFY2(after < before - 0.03f, qPrintable(QStringLiteral("%1 -> %2").arg(before).arg(after)));
    // A cast is reduced, not removed, since it may be how the scene looked.
    QVERIFY(after > 1.01f);
}

void AutoEnhanceTest::testStrength()
{
    const QImage image = gradient([](qreal t) {
        const qreal v = 0.05 + 0.3 * t;
        return QColor::fromRgbF(v, v * 0.9, v);
    });
    const Adjustment full = analyze(image);
    const Adjustment none = withStrength(full, 0);
    QVERIFY(none.matrix.isIdentity());
    QCOMPARE(none.gamma, 1.0f);
    const Adjustment half = withStrength(full, 0.5);
    const float fullMedian = percentile(values(adjusted(image, full), lightness), 0.5f);
    const float halfMedian = percentile(values(adjusted(image, half), lightness), 0.5f);
    const float originalMedian = percentile(values(image, lightness), 0.5f);
    QVERIFY(halfMedian > originalMedian);
    QVERIFY(halfMedian < fullMedian);
}

void AutoEnhanceTest::testTransparent()
{
    QImage image(50, 50, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    const Adjustment adjustment = analyze(image);
    QVERIFY(adjustment.matrix.isIdentity());
    QCOMPARE(adjustment.gamma, 1.0f);
}

void AutoEnhanceTest::testGrayscale()
{
    QImage image = gradient([](qreal t) {
                       const qreal v = 0.08 + 0.35 * t;
                       return QColor::fromRgbF(v, v, v);
                   }).convertToFormat(QImage::Format_Grayscale8);
    image.setColorSpace(QColorSpace(QColorSpace(QColorSpace::SRgb).whitePoint(), QColorSpace::TransferFunction::SRgb));
    QCOMPARE(image.colorSpace().colorModel(), QColorSpace::ColorModel::Gray);
    const QImage result = adjusted(image, analyze(image));
    QCOMPARE(result.format(), QImage::Format_Grayscale8);
    QVERIFY(percentile(values(result, lightness), 0.5f) > percentile(values(image, lightness), 0.5f) + 0.15f);
}

QTEST_GUILESS_MAIN(AutoEnhanceTest)

#include "autoenhancetest.moc"
