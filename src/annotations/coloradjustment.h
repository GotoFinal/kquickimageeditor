// SPDX-FileCopyrightText: 2026 Noah Davis <noahadvs@gmail.com>
// SPDX-License-Identifier: LGPL-2.0-or-later

#pragma once

#include "utils.h"
#include <QImage>
#include <QMatrix4x4>
#include <QMetaEnum>
#include <QtCompilerDetection>

#include <array>

namespace ColorAdjustment
{
constexpr bool isValidGammaAdjustment(auto gamma)
{
    return gamma > Utils::fuzzyEpsilon<float>() && gamma <= std::numeric_limits<float>::max()
        && !Utils::fuzzyCompare<float>(gamma, 1.0f);
}
/**
Apply a normalized RGB 4x4 matrix and a gamma to an image in a linear colorspace.

The matrix row order is red, green, blue, projection/attenuation.
We will refer to these rows as `r4[0…3]`, `g4[0…3]`, `b4[0…3]` and `w4[0…3]`.
`w4` is not for white, 'w' is just a commonly used variable for projections.
`r4`, `g4` and `b4` can scale, translate, rotate and shear.
`w4[0…2]` can attenuate red, green and blue. `w4[3]` is a global divisor.
With a floating point grayscale image, `w4` would work like this:
```c++
// A gray image is mapped as colors with equal red, green and blue, and the
// result is the average of the three. This shows how the red result is computed.
// This constructor is column-major, but operations are row-major.
//     QMatrix4x4{  r4,   g4,   b4,   w4}: "Rows", but laid out like columns.
QMatrix4x4 matrix{0.5f, 0.0f, 0.0f,-0.5f, // red scale, _, _, red attenuation
                  0.0f, 1.0f, 0.0f, 0.0f,
                  0.0f, 0.0f, 1.0f, 0.0f,
                  0.5f, 0.0f, 0,0f, 1.5f}; // red translation, _, _, divisor
QVector4D r4 = matrix.row(0); // {red scale, _, _, red translation}
QVector4D w4 = matrix.row(3); // {red attenuation, _, _, divisor}
// If we were using an integer format, we'd to normalize the channel values.
auto gray = float32Data[i];
gray = std::clamp((gray * r4[0] + r4[3]) / (gray * w4[0] + w4[3]), 0.0f, 1.0f);
// If we were using an integer format, we'd denormalize and round.
float32Data[0] = gray;
```
Floating point grayscale is not a real QImage format, but we used it here
because it's easy to explain with. It's harder to explain how `w4` works with
multiple channels since every channel can affect every other channel. Read the
source code of `QMatrix4x4::map(const QVector3D &point)` to understand how `w4`
works with RGB channels.
*/
void adjust(QImage &image, const QMatrix4x4 &matrix, float gamma = 1.0f);

/**
Changes to the tones of an image that a matrix can't express, applied in a
linear colorspace after the matrix and before the gamma. Each typically goes
from -1 to 1, and adjustments made one after another add up.
*/
struct Tone {
    // Lightens or darkens the dark parts of the image.
    float shadows = 0;
    // Lightens or darkens the bright parts of the image.
    float highlights = 0;
    // Lightens or darkens the image towards its corners.
    float vignette = 0;

    bool isIdentity() const
    {
        return Utils::fuzzyIsNull<float>(shadows) && Utils::fuzzyIsNull<float>(highlights) && Utils::fuzzyIsNull<float>(vignette);
    }
    Tone operator+(const Tone &other) const
    {
        return {shadows + other.shadows, highlights + other.highlights, vignette + other.vignette};
    }
    Tone operator-() const
    {
        return {-shadows, -highlights, -vignette};
    }
    bool operator==(const Tone &) const = default;
};

// The weights of red, green and blue in the luminance of a linear color.
constexpr std::array<float, 3> LuminanceWeights{0.2126f, 0.7152f, 0.0722f};

/**
The luminance that @p luminance, from 0 to 1, gets from the shadows and
highlights of @p tone. coloradjustment.frag has the same curve.
*/
float toneLuminance(float luminance, const Tone &tone);

/**
How much of the vignette applies at @p x and @p y, both from 0 to 1 across the
image. coloradjustment.frag has the same function.
*/
float vignetteWeight(float x, float y);

/**
Apply @p tone after @p matrix and before @p gamma.
*/
void adjust(QImage &image, const QMatrix4x4 &matrix, float gamma, const Tone &tone);
}
