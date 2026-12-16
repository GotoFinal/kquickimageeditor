// SPDX-License-Identifier: LGPL-2.0-or-later

#version 440

layout(location = 0) in vec2 position;
layout(location = 1) flat in vec4 vShapeA;
layout(location = 2) flat in vec4 vShapeB;

// r: stroke coverage, g: fill coverage, b: shadow alpha. Combined with max blending.
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    mat4 documentToPixel;
    mat4 pixelToClip;
    vec4 params;
};

const float RectangleFill = 1.0;

// Integral of a triangle kernel with half width w from -infinity to x.
// StackBlur weights pixels with such a kernel.
float blurredStep(float x, float w)
{
    const float t = clamp(x / w, -1.0, 1.0);
    return t < 0.0 ? 0.5 * (1.0 + t) * (1.0 + t) : 1.0 - 0.5 * (1.0 - t) * (1.0 - t);
}

// Pixel coverage of the band [-halfWidth, halfWidth] at distance d from its center.
float bandCoverage(float d, float halfWidth)
{
    return clamp(min(d + 0.5, halfWidth) - max(d - 0.5, -halfWidth), 0.0, 1.0);
}

void main()
{
    const float blur = max(params.x, 0.5);
    if (vShapeB.w < 0.5) {
        const vec2 start = vShapeA.xy;
        const vec2 end = vShapeA.zw;
        const float halfWidth = vShapeB.x;
        const float len = length(end - start);
        const vec2 dir = len > 1e-4 ? (end - start) / len : vec2(1.0, 0.0);
        const vec2 rel = position - start;
        const float along = dot(rel, dir);
        const float across = abs(dot(rel, vec2(-dir.y, dir.x)));
        // Cap flags: FlatStart + FlatEnd
        const bool flatStart = mod(vShapeB.y + 0.5, 2.0) >= 1.0;
        const bool flatEnd = vShapeB.y >= 1.5;
        float d;
        float alongCoverage = 1.0;
        float alongShadow = 1.0;
        if (along < 0.0 && !flatStart) {
            d = length(rel);
        } else if (along > len && !flatEnd) {
            d = length(position - end);
        } else {
            d = across;
            if (flatStart) {
                alongCoverage *= clamp(along + 0.5, 0.0, 1.0);
                alongShadow *= blurredStep(along, blur);
            }
            if (flatEnd) {
                alongCoverage *= clamp(len - along + 0.5, 0.0, 1.0);
                alongShadow *= blurredStep(len - along, blur);
            }
        }
        const float coverage = bandCoverage(d, halfWidth) * alongCoverage;
        const float shadow = (blurredStep(halfWidth - d, blur) - blurredStep(-halfWidth - d, blur)) * alongShadow;
        fragColor = vec4(coverage, 0.0, shadow * params.y, 0.0);
    } else {
        const vec2 xAxis = vShapeB.xy;
        const vec2 rel = position - vShapeA.xy;
        const vec2 q = vec2(dot(rel, xAxis), dot(rel, vec2(-xAxis.y, xAxis.x)));
        const vec2 halfSize = max(vShapeA.zw, vec2(1e-3));
        float inside;
        if (vShapeB.w < RectangleFill + 0.5) {
            const vec2 outside = abs(q) - halfSize;
            inside = -(length(max(outside, 0.0)) + min(max(outside.x, outside.y), 0.0));
        } else {
            const vec2 scaled = q / halfSize;
            const float f = dot(scaled, scaled) - 1.0;
            const vec2 gradient = 2.0 * q / (halfSize * halfSize);
            inside = -f / max(length(gradient), 1e-6);
        }
        const float coverage = clamp(inside + 0.5, 0.0, 1.0);
        fragColor = vec4(0.0, coverage, blurredStep(inside, blur) * params.z, 0.0);
    }
}
