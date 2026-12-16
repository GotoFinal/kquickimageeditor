// SPDX-License-Identifier: LGPL-2.0-or-later

#version 440

// Corner of the quad covering one shape, each component -1 or 1.
layout(location = 0) in vec2 corner;
// In document coordinates. Segment: start.xy, end.xy. Rectangle or ellipse fill: center.xy, half size.xy.
layout(location = 1) in vec4 shapeA;
// Segment: half width, cap flags, unused, kind. Fill: x axis direction.xy, unused, kind.
layout(location = 2) in vec4 shapeB;

// The same, but in pixels.
layout(location = 0) out vec2 position;
layout(location = 1) flat out vec4 vShapeA;
layout(location = 2) flat out vec4 vShapeB;

layout(std140, binding = 0) uniform buf {
    mat4 documentToPixel;
    mat4 pixelToClip;
    // x: shadow blur half width in pixels, y: stroke shadow alpha, z: fill shadow alpha, w: pixels per document unit
    vec4 params;
};

out gl_PerVertex { vec4 gl_Position; };

vec2 toPixel(vec2 p)
{
    return (documentToPixel * vec4(p, 0.0, 1.0)).xy;
}

void main()
{
    const float margin = params.x + 1.0;
    vec2 p;
    if (shapeB.w < 0.5) {
        const vec2 start = toPixel(shapeA.xy);
        const vec2 end = toPixel(shapeA.zw);
        const float halfWidth = shapeB.x * params.w;
        const float len = length(end - start);
        const vec2 dir = len > 1e-4 ? (end - start) / len : vec2(1.0, 0.0);
        const vec2 normal = vec2(-dir.y, dir.x);
        const float extent = max(halfWidth, 0.5) + margin;
        p = (corner.x < 0.0 ? start - dir * extent : end + dir * extent) + normal * extent * corner.y;
        vShapeA = vec4(start, end);
        vShapeB = vec4(halfWidth, shapeB.yzw);
    } else {
        const vec2 center = toPixel(shapeA.xy);
        const vec2 xAxis = normalize(mat2(documentToPixel) * shapeB.xy);
        const vec2 yAxis = vec2(-xAxis.y, xAxis.x);
        const vec2 halfSize = shapeA.zw * params.w;
        p = center + xAxis * (halfSize.x + margin) * corner.x + yAxis * (halfSize.y + margin) * corner.y;
        vShapeA = vec4(center, halfSize);
        vShapeB = vec4(xAxis, shapeB.zw);
    }
    position = p;
    gl_Position = pixelToClip * vec4(p, 0.0, 1.0);
}
