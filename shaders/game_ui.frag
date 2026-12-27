#version 450

layout(location = 0) in vec2 inUv;
layout(location = 1) in vec4 inColor;

layout(location = 0) out vec4 outColor;

layout(push_constant) uniform GameUiPushConstants {
    vec2 invViewport;
    float sdfMode;
    float sdfSoftness;
} ui;

layout(set = 0, binding = 0) uniform sampler2D gameUiTexture;

void main()
{
    const vec4 texel = texture(gameUiTexture, inUv);
    if (ui.sdfMode < 0.0) {
        // Both the sRGB image and vertex tint are linear here. Alpha is straight.
        outColor = inColor * texel;
    } else {
        float coverage = texel.r;
        if (ui.sdfMode > 0.5) {
            const float softness = max(ui.sdfSoftness, 0.5);
            const float smoothing = clamp(fwidth(texel.r) * softness, 0.015, 0.28);
            coverage = smoothstep(0.5 - smoothing, 0.5 + smoothing, texel.r);
        }
        outColor = vec4(inColor.rgb, inColor.a * coverage);
    }
    if (outColor.a <= 0.001) {
        discard;
    }
}
