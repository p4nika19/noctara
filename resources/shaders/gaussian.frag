#version 440
// One direction of a separable Gaussian blur (run horizontally, then vertically). 2 x 12 taps plus the
// centre; the tap spacing widens with sigma so the kernel always covers 3 sigma.

layout(location = 0) in vec2 qt_TexCoord0;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    float qt_Opacity;
    vec2 direction;  // one source texel along the blur axis, in texture coordinates
    float sigma;     // standard deviation in source texels
};
layout(binding = 1) uniform sampler2D source;

const int kTaps = 12;

void main()
{
    float s = max(sigma, 0.5);
    float spacing = max(1.0, 3.0 * s / float(kTaps));
    int taps = min(kTaps, int(ceil(4.0 * s / spacing)));
    // Gaussian recurrence: g(i) = r^(i^2), where r = exp(-spacing^2 / (2 * s^2)) (1 exp2 total instead of 12).
    float r = exp2((-0.5 * 1.44269504) * (spacing * spacing) / (s * s));
    float inc = r;
    float incStep = r * r;
    float w = 1.0;

    vec3 sum = texture(source, qt_TexCoord0).rgb;
    float total = 1.0;

    if (spacing <= 1.001) {
        // Adjacent texels: pair taps (i, i + 1) using hardware bilinear filtering (13 fetches instead of 25).
        for (int i = 1; i <= kTaps; i += 2) {
            if (i > taps) {
                break;
            }
            w *= inc;
            inc *= incStep;
            float w1 = w;
            if (i + 1 <= taps) {
                w *= inc;
                inc *= incStep;
                float w2 = w;
                float wPair = w1 + w2;
                float offset = (float(i) * w1 + float(i + 1) * w2) / max(wPair, 1e-6);
                vec2 d = direction * offset;
                sum += (texture(source, qt_TexCoord0 + d).rgb + texture(source, qt_TexCoord0 - d).rgb) * wPair;
                total += 2.0 * wPair;
            } else {
                vec2 d = direction * float(i);
                sum += (texture(source, qt_TexCoord0 + d).rgb + texture(source, qt_TexCoord0 - d).rgb) * w1;
                total += 2.0 * w1;
            }
        }
    } else {
        vec2 stepDir = direction * spacing;
        for (int i = 1; i <= kTaps; ++i) {
            if (i > taps) {
                break;
            }
            w *= inc;
            inc *= incStep;
            vec2 d = stepDir * float(i);
            sum += (texture(source, qt_TexCoord0 + d).rgb + texture(source, qt_TexCoord0 - d).rgb) * w;
            total += 2.0 * w;
        }
    }
    fragColor = vec4(sum / total, 1.0);
}
