// SPDX-License-Identifier: LGPL-2.0-or-later

#version 440

layout(location = 0) in vec2 vertexPosition;
layout(location = 1) in vec2 vertexTexCoord;
layout(location = 0) out vec2 texCoord;

layout(std140, binding = 0) uniform buf {
    mat4 matrix;
    vec4 strokeColor;
    vec4 fillColor;
    vec4 shadowOffset;
    vec4 options;
};

out gl_PerVertex { vec4 gl_Position; };

void main()
{
    texCoord = vertexTexCoord;
    gl_Position = matrix * vec4(vertexPosition, 0.0, 1.0);
}
