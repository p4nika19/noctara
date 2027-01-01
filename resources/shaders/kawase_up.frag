#version 440
// Dual Kawase upsample pass: eight taps on a diamond (edges weighted 2x), written into a texture twice the
// size of the source. Together with the downsample chain this approximates a wide Gaussian very cheaply.

layout(location = 0) in vec2 qt_TexCoord0;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    float qt_Opacity;
    vec2 texel;    // 1 / source texture size
    float offset;  // tap distance in source texels
};
layout(binding = 1) uniform sampler2D source;

void main()
{
    vec2 o = texel * offset;
    vec2 uv = qt_TexCoord0;
    vec3 sum = texture(source, uv + vec2(-2.0 * o.x, 0.0)).rgb;
    sum += texture(source, uv + vec2(-o.x, o.y)).rgb * 2.0;
    sum += texture(source, uv + vec2(0.0, 2.0 * o.y)).rgb;
    sum += texture(source, uv + vec2(o.x, o.y)).rgb * 2.0;
    sum += texture(source, uv + vec2(2.0 * o.x, 0.0)).rgb;
    sum += texture(source, uv + vec2(o.x, -o.y)).rgb * 2.0;
    sum += texture(source, uv + vec2(0.0, -2.0 * o.y)).rgb;
    sum += texture(source, uv + vec2(-o.x, -o.y)).rgb * 2.0;
    fragColor = vec4(sum * (1.0 / 12.0), 1.0);
}
