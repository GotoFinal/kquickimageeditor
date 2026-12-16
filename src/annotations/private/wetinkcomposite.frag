// SPDX-License-Identifier: LGPL-2.0-or-later

#version 440

layout(location = 0) in vec2 texCoord;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    mat4 matrix;
    // Premultiplied colors
    vec4 strokeColor;
    vec4 fillColor;
    // xy: shadow offset in texture coordinates
    vec4 shadowOffset;
    // x: flip y when sampling, y: opacity, z: highlighter (drawn with min blending)
    vec4 options;
};

layout(binding = 1) uniform sampler2D coverage;

vec2 sampleCoord(vec2 coord)
{
    return options.x > 0.5 ? vec2(coord.x, 1.0 - coord.y) : coord;
}

void main()
{
    const vec4 shape = texture(coverage, sampleCoord(texCoord));
    if (options.z > 0.5) {
        const float alpha = shape.r * strokeColor.a;
        const vec3 color = strokeColor.a > 0.0 ? strokeColor.rgb / strokeColor.a : vec3(0.0);
        fragColor = vec4(mix(vec3(1.0), color, alpha), 1.0);
        return;
    }
    const vec2 shadowCoord = texCoord - shadowOffset.xy;
    float shadow = 0.0;
    if (all(greaterThanEqual(shadowCoord, vec2(0.0))) && all(lessThanEqual(shadowCoord, vec2(1.0)))) {
        shadow = texture(coverage, sampleCoord(shadowCoord)).b;
    }
    vec4 color = vec4(0.0, 0.0, 0.0, shadow);
    const vec4 fill = fillColor * shape.g;
    color = fill + color * (1.0 - fill.a);
    const vec4 stroke = strokeColor * shape.r;
    color = stroke + color * (1.0 - stroke.a);
    fragColor = color * options.y;
}
