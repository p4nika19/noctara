#version 440
// Clips a layer texture to a rounded rectangle with a one-pixel anti-aliased edge, matching Rectangle and
// RimLight radii exactly at any aspect ratio, DPI and corner-radius setting (including live window resizes).

layout(location = 0) in vec2 qt_TexCoord0;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    float qt_Opacity;
    vec2 itemSize;
    float radius;
};
layout(binding = 1) uniform sampler2D source;

float roundedBoxDistance(vec2 p, vec2 halfSize, float r)
{
    vec2 q = abs(p) - halfSize + vec2(r);
    return length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0) - r;
}

void main()
{
    vec2 halfSize = itemSize * 0.5;
    float r = min(radius, min(halfSize.x, halfSize.y));
    float d = roundedBoxDistance(qt_TexCoord0 * itemSize - halfSize, halfSize, r);
    float coverage = clamp(0.5 - d, 0.0, 1.0);
    if (coverage <= 0.0) {
        fragColor = vec4(0.0);
        return;
    }
    fragColor = texture(source, qt_TexCoord0) * (coverage * qt_Opacity);
}
