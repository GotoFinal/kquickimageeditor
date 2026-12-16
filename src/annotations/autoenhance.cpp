// SPDX-FileCopyrightText: 2026 GotoFinal
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "autoenhance.h"

#include <QColorSpace>
#include <QRgbaFloat>
#include <QVector3D>

#include <algorithm>
#include <cmath>
#include <ranges>
#include <span>
#include <vector>

namespace AutoEnhance
{
namespace
{
// Enough for stable percentiles, while analyzing in a few milliseconds.
constexpr qreal MaxSamples = 250'000;
// Rec. 709 luminance, which is also sRGB's.
constexpr QVector3D Luma{0.2126f, 0.7152f, 0.0722f};

// The brightest and darkest pixels are allowed to clip, since they are often specular
// highlights, light sources or noise.
constexpr float WhitePercentile = 0.997f;
constexpr float BlackPercentile = 0.003f;
// Two stops.
constexpr float MaxGain = 4.0f;
// Linear light, about 10% in sRGB. More would crush the shadows of hazy or low-key photos.
constexpr float MaxBlackPoint = 0.012f;

// Gray world on the midtones, halved and limited, since many scenes really are colorful.
constexpr float LowMidtonePercentile = 0.1f;
constexpr float HighMidtonePercentile = 0.97f;
constexpr float WhiteBalanceStrength = 0.5f;
constexpr float MaxWhiteBalanceGain = 1.08f;
// Dark scenes are mostly lit by colored lamps, which gray world would wrongly neutralize.
// White balance fades in between these median luminances.
constexpr float DarkSceneMedian = 0.02f;
constexpr float LitSceneMedian = 0.08f;

constexpr float Saturation = 1.08f;

// Middle gray in linear light. The gamma moves the median luminance towards it, halfway
// in terms of the exponent and within limits.
// A power curve lifts the darkest shadows the most, which turns the blacks of night photos gray.
constexpr float TargetMedian = 0.18f;
constexpr float GammaStrength = 0.5f;
constexpr float MinGamma = 0.9f;
constexpr float MaxGamma = 1.3f;

float percentile(std::vector<float> values, float fraction)
{
    const auto nth = values.begin() + std::lround(fraction * (values.size() - 1));
    std::ranges::nth_element(values, nth);
    return *nth;
}

std::vector<float> project(const std::vector<QVector3D> &colors, auto &&function)
{
    std::vector<float> values;
    values.reserve(colors.size());
    std::ranges::transform(colors, std::back_inserter(values), function);
    return values;
}

float luminance(const QVector3D &color)
{
    return QVector3D::dotProduct(color, Luma);
}

QVector3D clamped(const QVector3D &color)
{
    return {std::clamp(color.x(), 0.0f, 1.0f), std::clamp(color.y(), 0.0f, 1.0f), std::clamp(color.z(), 0.0f, 1.0f)};
}

// Opaque pixels of a downscaled copy, in linear light and clamped to SDR.
std::vector<QVector3D> linearSamples(const QImage &image)
{
    const qreal factor = std::min(1.0, std::sqrt(MaxSamples / (qreal(image.width()) * image.height())));
    const QSize size(std::max(1, qRound(image.width() * factor)), std::max(1, qRound(image.height() * factor)));
    QImage samples = image.scaled(size, Qt::IgnoreAspectRatio, Qt::FastTransformation);
    if (!samples.colorSpace().isValidTarget()) {
        samples.setColorSpace(QColorSpace::SRgb);
    }
    // Gray and CMYK images are measured in sRGB.
    const QColorSpace rgb = samples.colorSpace().colorModel() == QColorSpace::ColorModel::Rgb ? samples.colorSpace() : QColorSpace(QColorSpace::SRgb);
    samples = samples.convertedToColorSpace(rgb.withTransferFunction(QColorSpace::TransferFunction::Linear), QImage::Format_RGBA32FPx4);

    std::vector<QVector3D> colors;
    colors.reserve(size.width() * size.height());
    for (int y = 0; y < samples.height(); ++y) {
        const auto line = std::span(reinterpret_cast<const QRgbaFloat32 *>(samples.constScanLine(y)), samples.width());
        for (const QRgbaFloat32 &pixel : line) {
            if (pixel.a >= 0.5f) {
                colors.push_back(clamped({pixel.r, pixel.g, pixel.b}));
            }
        }
    }
    return colors;
}

QMatrix4x4 levelsMatrix(const std::vector<QVector3D> &colors)
{
    const float white = percentile(project(colors, [](const QVector3D &c) { return std::max({c.x(), c.y(), c.z()}); }), WhitePercentile);
    const float black = std::min(percentile(project(colors, [](const QVector3D &c) { return std::min({c.x(), c.y(), c.z()}); }), BlackPercentile), MaxBlackPoint);
    const float scale = std::clamp(1.0f / std::max(white - black, 1e-6f), 1.0f, MaxGain);
    const float offset = -black * scale;
    return QMatrix4x4(scale, 0, 0, offset, //
                      0, scale, 0, offset,
                      0, 0, scale, offset,
                      0, 0, 0, 1);
}

QMatrix4x4 whiteBalanceMatrix(const std::vector<QVector3D> &colors)
{
    const auto luminances = project(colors, luminance);
    const float median = percentile(luminances, 0.5f);
    const float strength = WhiteBalanceStrength * std::clamp((median - DarkSceneMedian) / (LitSceneMedian - DarkSceneMedian), 0.0f, 1.0f);
    if (strength <= 0) {
        return {};
    }
    const float low = percentile(luminances, LowMidtonePercentile);
    const float high = percentile(luminances, HighMidtonePercentile);
    QVector3D sum;
    int count = 0;
    for (const auto &color : colors) {
        if (const float y = luminance(color); y >= low && y <= high) {
            sum += color;
            ++count;
        }
    }
    if (count == 0 || sum.x() <= 0 || sum.y() <= 0 || sum.z() <= 0) {
        return {};
    }
    const QVector3D mean = sum / count;
    const float gray = (mean.x() + mean.y() + mean.z()) / 3;
    const auto gain = [&](float channelMean) {
        return std::clamp(std::pow(gray / channelMean, strength), 1 / MaxWhiteBalanceGain, MaxWhiteBalanceGain);
    };
    QVector3D gains(gain(mean.x()), gain(mean.y()), gain(mean.z()));
    gains /= luminance(gains);
    QMatrix4x4 matrix;
    matrix.scale(gains);
    return matrix;
}

QMatrix4x4 saturationMatrix(float saturation)
{
    QMatrix4x4 matrix;
    for (int row = 0; row < 3; ++row) {
        for (int column = 0; column < 3; ++column) {
            matrix(row, column) = (1 - saturation) * Luma[column] + (row == column ? saturation : 0);
        }
    }
    return matrix;
}

float midtoneGamma(const std::vector<QVector3D> &colors, const QMatrix4x4 &matrix)
{
    const float median = percentile(project(colors,
                                            [&](const QVector3D &color) {
                                                return luminance(clamped(matrix.map(color)));
                                            }),
                                    0.5f);
    if (median <= 0) {
        return MaxGamma;
    }
    if (median >= 1) {
        return MinGamma;
    }
    // The pipeline applies pow(color, 1 / gamma).
    const float gamma = std::log(median) / std::log(TargetMedian);
    return std::clamp(std::pow(gamma, GammaStrength), MinGamma, MaxGamma);
}
}

Adjustment analyze(const QImage &image)
{
    if (image.isNull()) {
        return {};
    }
    const auto colors = linearSamples(image);
    if (colors.empty()) {
        return {};
    }
    const QMatrix4x4 levels = levelsMatrix(colors);
    // Measured after levels, so that it doesn't count the black point's offset as a cast.
    const auto leveled = colors | std::views::transform([&](const QVector3D &color) {
                             return clamped(levels.map(color));
                         });
    const std::vector<QVector3D> leveledColors(leveled.begin(), leveled.end());
    const QMatrix4x4 matrix = saturationMatrix(Saturation) * whiteBalanceMatrix(leveledColors) * levels;
    return {matrix, midtoneGamma(colors, matrix)};
}

Adjustment withStrength(const Adjustment &adjustment, qreal strength)
{
    const QMatrix4x4 identity;
    return {identity + (adjustment.matrix - identity) * float(strength), std::pow(adjustment.gamma, float(strength))};
}
}
