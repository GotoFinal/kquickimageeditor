// SPDX-FileCopyrightText: 2026 GotoFinal
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <QImage>
#include <QMatrix4x4>

namespace AutoEnhance
{
// A color adjustment in the form ColorAdjustment::adjust() and AnnotationDocument::applyColorAdjustment() take.
struct Adjustment {
    QMatrix4x4 matrix;
    float gamma = 1.0f;
};

/**
 * Find an adjustment that makes the image use the full range of brightness, gives its
 * midtones a typical brightness, reduces color casts and slightly increases saturation.
 * Every part is limited, so that dark, bright or colorful photos keep their character.
 */
Adjustment analyze(const QImage &image);

// Interpolate between no change at 0 and the full adjustment at 1.
Adjustment withStrength(const Adjustment &adjustment, qreal strength);
}
