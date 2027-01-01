#version 440
// Liquid Glass (modern Apple HIG optical model): clean refracting interior with a tight curved meniscus lip
// near the perimeter (refraction + whisper-subtle chromatic dispersion) and a razor-crisp dual-pole diagonal
// specular rim (primary light catch + softer opposite internal reflection), without chunky Frutiger Aero bevels.

layout(location = 0) in vec2 localPos;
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

void main()
{
    vec2 halfSize = itemSize * 0.5;
    float r = min(radius, min(halfSize.x, halfSize.y));
    vec2 p = localPos - halfSize;
    vec2 q = abs(p) - halfSize + vec2(r);
    vec2 m = max(q, vec2(0.0));
    float lenM = length(m);
    float d = lenM + min(max(q.x, q.y), 0.0) - r;
    float coverage = clamp(0.5 - d, 0.0, 1.0);
    if (coverage <= 0.0) {
        fragColor = vec4(0.0);
        return;
    }

    float edgeDist = max(-d, 0.0);
    float bevelWidth = max(thickness, 1.0);
    // 1 at the outer perimeter, tapering smoothly to 0 across the tight optical lip (`thickness` px).
    float rim = clamp(1.0 - edgeDist / bevelWidth, 0.0, 1.0);
    vec2 n = vec2(0.0);
    vec3 c;
    if (rim > 0.0) {
        // Exact analytical SDF gradient from the already-computed `q` and `lenM` (zero extra SDF evaluations).
        vec2 s = vec2(p.x >= 0.0 ? 1.0 : -1.0, p.y >= 0.0 ? 1.0 : -1.0);
        if (lenM > 1e-4) {
            n = s * (m / lenM);
        } else {
            n = q.x > q.y ? vec2(s.x, 0.0) : vec2(0.0, s.y);
        }

        // Smooth meniscus curvature (cubic smoothstep avoids a hard inner bevel crease).
        float bend = rim * rim * (3.0 - 2.0 * rim);
        vec2 shift = -n * (refraction * bend) / max(windowSize, vec2(1.0));
        if (dispersion > 1e-4) {
            c.r = textureLod(source, windowUv + shift * (1.0 + dispersion), 0.0).r;
            c.g = textureLod(source, windowUv + shift, 0.0).g;
            c.b = textureLod(source, windowUv + shift * (1.0 - dispersion), 0.0).b;
        } else {
            c = textureLod(source, windowUv + shift, 0.0).rgb;
        }
    } else {
        c = textureLod(source, windowUv, 0.0).rgb;
    }

    float luma = dot(c, vec3(0.2126, 0.7152, 0.0722));
    float lift = brightness;
    if (grain > 0.0) {
        lift += grain * noise(localPos);
    }
    c = mix(vec3(luma), c, saturation) + vec3(lift);

    if (rim > 0.0) {
        float facing = dot(n, lightDir);
        float primaryCatch = 0.0;
        // Opposite diagonal corner catches a softer internal reflection (signature Liquid Glass dual-pole rim).
        float oppositeCatch = 0.0;
        if (facing > 0.0) {
            primaryCatch = facing * facing * sqrt(facing);
        } else if (facing < 0.0) {
            float nf = -facing;
            oppositeCatch = nf * nf * nf * sqrt(nf);
        }
        // Razor-thin optical edge highlight (~1.5 px) + delicate 3-4 px inner sheen; never a wide foggy band.
        // exp(-k * x) === exp2(-(k / ln 2) * x).
        float edgeLine = exp2(-edgeDist * 1.6591008);
        float softLip = exp2(-edgeDist * 0.6492128);

        c += vec3(1.0) * specular * (primaryCatch * 1.15 + oppositeCatch * 0.58) * edgeLine;
        c += vec3(1.0) * fresnel * edgeLine;
        c += rimTint.rgb * (primaryCatch * 0.30 + oppositeCatch * 0.65) * softLip;
        c *= 1.0 - rimDarkening * (1.0 - primaryCatch) * softLip * 0.35;
    }

    fragColor = vec4(clamp(c, 0.0, 1.0), 1.0) * (coverage * qt_Opacity);
}
