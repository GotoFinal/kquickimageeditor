// SPDX-FileCopyrightText: 2026 Noah Davis <noahadvs@gmail.com>
// SPDX-License-Identifier: LGPL-2.0-or-later

#version 440

layout(location = 0) in vec2 texCoord;
layout(location = 0) out vec4 fragColor;

vec3 unpremultiply(vec3 color, float alpha)
{
    return color / alpha;
}

vec3 premultiply(vec3 color, float alpha)
{
    return color * alpha;
}

vec3 linearColor(vec3 color) {
    bvec3 linearThreshold = lessThanEqual(color, vec3(0.04045f));
    return mix(pow((color + vec3(0.055f)) / 1.055f, vec3(2.4f)),
               color / 12.92f,
               linearThreshold);
}

vec3 sRGBColor(vec3 color) {
    bvec3 linearThreshold = lessThanEqual(color, vec3(0.0031308f));
    return mix(pow(color, vec3(1.0f / 2.4f)) * 1.055f - vec3(0.055f),
               color * 12.92f,
               linearThreshold);
}

vec3 mapMat4Vec3(mat4 mat, vec3 color)
{
    vec4 mapped = mat * vec4(color, 1.0f);
    return clamp(mapped.rgb / mapped.w, 0.0f, 1.0f);
}

vec3 adjustGamma(vec3 color, float gamma)
{
    return pow(color, vec3(gamma));
}

layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    mat4 colorMatrix;
    // Shadows, highlights and vignette, see ColorAdjustment::Tone.
    vec4 tone;
    // The part of the image in the texture: x, y, width and height in fractions of the image.
    vec4 imageRect;
    float gamma;
    float qt_Opacity;
};

layout(binding = 1) uniform sampler2D source;

const vec3 luminanceWeights = vec3(0.2126f, 0.7152f, 0.0722f);
// Match coloradjustment.cpp.
const float maxVignetteDarkening = 0.8f;
const float maxVignetteLightening = 0.6f;

float shadowCurve(float lightness, float shadows)
{
    float weight = (1.0f - lightness) * (1.0f - lightness);
    return lightness + (pow(lightness, exp2(-shadows)) - lightness) * weight;
}

float toneLuminance(float luminance)
{
    float lightness = pow(clamp(luminance, 0.0f, 1.0f), 1.0f / 3.0f);
    lightness = shadowCurve(lightness, tone.x);
    lightness = 1.0f - shadowCurve(1.0f - lightness, -tone.y);
    return lightness * lightness * lightness;
}

vec3 adjustTone(vec3 color)
{
    if (tone.x != 0.0f || tone.y != 0.0f) {
        float luminance = dot(color, luminanceWeights);
        if (luminance > 0.0f) {
            color = min(color * (toneLuminance(luminance) / luminance), vec3(1.0f));
        }
    }
    if (tone.z != 0.0f) {
        vec2 position = imageRect.xy + texCoord * imageRect.zw;
        float weight = smoothstep(0.4f, 1.0f, length(position - vec2(0.5f)) * sqrt(2.0f));
        if (tone.z < 0.0f) {
            color *= max(1.0f + tone.z * maxVignetteDarkening * weight, 0.0f);
        } else {
            color = mix(color, vec3(1.0f), min(tone.z * maxVignetteLightening * weight, 1.0f));
        }
    }
    return color;
}

void main() {
    fragColor = texture(source, texCoord);
    if (fragColor.a == 0) {
        return;
    }
    vec3 adjustedColor = unpremultiply(fragColor.rgb, fragColor.a);
    adjustedColor = linearColor(adjustedColor);
    adjustedColor = mapMat4Vec3(colorMatrix, adjustedColor);
    adjustedColor = adjustTone(adjustedColor);
    adjustedColor = adjustGamma(adjustedColor, gamma);
    adjustedColor = sRGBColor(adjustedColor);
    fragColor.rgb = premultiply(adjustedColor, fragColor.a);
    fragColor = fragColor * qt_Opacity;
}
