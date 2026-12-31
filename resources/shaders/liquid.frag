#version 440
// Liquid Glass (modern Apple HIG optical model): clean refracting interior with a tight curved meniscus lip
// near the perimeter (refraction + whisper-subtle chromatic dispersion) and a razor-crisp dual-pole diagonal
// specular rim (primary light catch + softer opposite internal reflection), without chunky Frutiger Aero bevels.

layout(location = 0) in vec2 qt_TexCoord0;
layout(location = 1) in vec2 windowUv;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    float qt_Opacity;
    float ndcYSign;
    vec2 itemSize;
    vec2 windowSize;
    float radius;
    float saturation;
    float brightness;
    float refraction;
    float thickness;
    float dispersion;
    float specular;
    float fresnel;
    float rimDarkening;
    vec2 lightDir;
    vec4 rimTint;
    float grain;
};
layout(binding = 1) uniform sampler2D source;

// Cheap per-pixel hash noise in [-1, 1] (stable: depends on the pixel position only).
float noise(vec2 p)
{
    return fract(sin(dot(floor(p), vec2(12.9898, 78.233))) * 43758.5453) * 2.0 - 1.0;
}

float roundedBoxDistance(vec2 p, vec2 halfSize, float r)
{
    vec2 q = abs(p) - halfSize + vec2(r);
    return length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0) - r;
}

void main()
{
    vec2 halfSize = itemSize * 0.5;
    float r = min(radius, min(halfSize.x, halfSize.y));
    vec2 p = qt_TexCoord0 * itemSize - halfSize;
    float d = roundedBoxDistance(p, halfSize, r);
    float coverage = clamp(0.5 - d, 0.0, 1.0);

    float edgeDist = max(-d, 0.0);
    float bevelWidth = max(thickness, 1.0);
    // 1 at the outer perimeter, tapering smoothly to 0 across the tight optical lip (`thickness` px).
    float rim = clamp(1.0 - edgeDist / bevelWidth, 0.0, 1.0);
    vec2 n = vec2(0.0);
    vec3 c;
    if (rim > 0.0) {
        const float e = 0.75;
        vec2 grad = vec2(roundedBoxDistance(p + vec2(e, 0.0), halfSize, r) - roundedBoxDistance(p - vec2(e, 0.0), halfSize, r),
                         roundedBoxDistance(p + vec2(0.0, e), halfSize, r) - roundedBoxDistance(p - vec2(0.0, e), halfSize, r));
        n = length(grad) > 1e-4 ? normalize(grad) : vec2(0.0);

        // Smooth meniscus curvature (cubic smoothstep avoids a hard inner bevel crease).
        float bend = rim * rim * (3.0 - 2.0 * rim);
        vec2 shift = -n * (refraction * bend) / max(windowSize, vec2(1.0));
        c.r = textureLod(source, windowUv + shift * (1.0 + dispersion), 0.0).r;
        c.g = textureLod(source, windowUv + shift, 0.0).g;
        c.b = textureLod(source, windowUv + shift * (1.0 - dispersion), 0.0).b;
    } else {
        c = textureLod(source, windowUv, 0.0).rgb;
    }

    float luma = dot(c, vec3(0.2126, 0.7152, 0.0722));
    c = mix(vec3(luma), c, saturation) + vec3(brightness + grain * noise(qt_TexCoord0 * itemSize));

    if (rim > 0.0) {
        float facing = dot(n, lightDir);
        float primaryCatch = pow(max(facing, 0.0), 2.5);
        // Opposite diagonal corner catches a softer internal reflection (signature Liquid Glass dual-pole rim).
        float oppositeCatch = pow(max(-facing, 0.0), 3.5);
        // Razor-thin optical edge highlight (~1.5 px) + delicate 3-4 px inner sheen; never a wide foggy band.
        float edgeLine = exp(-edgeDist * 1.15);
        float softLip = exp(-edgeDist * 0.45);

        c += vec3(1.0) * specular * (primaryCatch * 1.15 + oppositeCatch * 0.58) * edgeLine;
        c += vec3(1.0) * fresnel * edgeLine;
        c += rimTint.rgb * (primaryCatch * 0.30 + oppositeCatch * 0.65) * softLip;
        c *= 1.0 - rimDarkening * (1.0 - primaryCatch) * softLip * 0.35;
    }

    fragColor = vec4(clamp(c, 0.0, 1.0), 1.0) * (coverage * qt_Opacity);
}
