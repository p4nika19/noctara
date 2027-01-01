#version 440
// Single-pass opaque window backdrop (aurora or dark style + vignette + grain) for hardware rendering.
// Replaces 7 stacked full-screen alpha-blended layers (~5.8x overdraw) with 1 opaque pass (blending: false).

layout(location = 0) in vec2 qt_TexCoord0;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    float qt_Opacity;
    vec2 itemSize;
    vec4 baseColor;       // opaque base colour (straight rgb)
    vec4 c0;              // pool 0: straight rgb, a = peak alpha (<= 0 disables pool)
    vec4 c1;              // pool 1
    vec4 c2;              // pool 2
    vec4 c3;              // pool 3
    vec4 p0;              // pool 0: xy = centre (px), z = 1 / radius, w = 1 / yStretch
    vec4 p1;
    vec4 p2;
    vec4 p3;
    float poolMidWeight;  // aurora: 0.45 (3-stop gradient); dark: 0.50 (2-stop linear gradient)
    vec4 vignetteColor;   // straight rgb, a = outer alpha
    vec4 vignetteParams;  // xy = centre (px), z = 1 / radius, w = grain opacity
};

// Stateless cross-API hash in [0, 1) without sin(), matching NoiseProvider's triangular grain distribution.
float hash12(vec2 p)
{
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

vec3 blendPool(vec3 dst, vec2 pos, vec4 col, vec4 geom, float midW)
{
    if (col.a <= 0.0) {
        return dst;
    }
    vec2 d = (pos - geom.xy) * vec2(1.0, geom.w);
    float t = length(d) * geom.z;
    if (t >= 1.0) {
        return dst;
    }
    float stop = t < 0.5 ? mix(1.0, midW, t * 2.0) : mix(midW, 0.0, (t - 0.5) * 2.0);
    return mix(dst, col.rgb, col.a * stop);
}

void main()
{
    vec2 pos = qt_TexCoord0 * itemSize;
    vec3 col = baseColor.rgb;
    col = blendPool(col, pos, c0, p0, poolMidWeight);
    col = blendPool(col, pos, c1, p1, poolMidWeight);
    col = blendPool(col, pos, c2, p2, poolMidWeight);
    col = blendPool(col, pos, c3, p3, poolMidWeight);

    // Vignette: transparent up to t = 0.3, fading linearly to vignetteColor.a at t = 1.0.
    float vt = length(pos - vignetteParams.xy) * vignetteParams.z;
    float va = vignetteColor.a * clamp((vt - 0.3) * (1.0 / 0.7), 0.0, 1.0);
    col = mix(col, vignetteColor.rgb, va);

    // Triangular-distribution dithering & subtle film grain (exact premultiplied source-over equivalent).
    float noiseOpacity = vignetteParams.w;
    if (noiseOpacity > 0.0) {
        vec2 cell = floor(pos);
        float signedNoise = hash12(cell) - hash12(cell + vec2(37.0, 17.0));
        float a = abs(signedNoise) * noiseOpacity;
        float src = signedNoise > 0.0 ? a : 0.0;
        col = vec3(src) + col * (1.0 - a);
    }

    fragColor = vec4(clamp(col, 0.0, 1.0), 1.0) * qt_Opacity;
}
