#define NANE_VOXEL_SAMPLING
#define LIGHTING_SET 0
#define LIGHTING_BINDING 19
#include "lighting_common.glsl"

layout(location=0) in vec2 screenUv;
layout(location=0) out vec4 outColor;
layout(set=0, binding=13, std140) uniform Frame {
    mat4 viewProjection;
    mat4 inverseViewProjection;
    vec4 globalRotation;
    vec4 cameraPosition;
} frame;
layout(push_constant) uniform Inspector {
    uvec4 display; // output extent, mode, isolated level (0 = automatic)
    uvec4 render;  // render extent, base cell as float bits, scroll ticks and HUD flag
    uvec4 ring[2];
} debugView;

const vec3 palette[5] = vec3[](vec3(0.03, 0.72, 1.00), vec3(0.33, 0.96, 0.14),
    vec3(1.00, 0.60, 0.025), vec3(1.00, 0.13, 0.12), vec3(0.66, 0.22, 1.00));

bool selected(int level) {
    return debugView.display.w == 0u || debugView.display.w == uint(level + 1);
}

// Small pixel font for a metre scale that also works in a standalone game
// without an editor UI, font atlas or additional descriptor bindings.
bool scaleGlyph(ivec2 p, int glyph) {
    const uint rows[] = uint[](
        075557u, 026227u, 071747u, 071717u, 055711u, 074717u, 074757u, 071111u,
        075757u, 075717u, 000002u, 074447u); // 0-9, dot, C
    return ((rows[glyph] >> uint(3 * (4 - p.y) + 2 - p.x)) & 1u) != 0u;
}

bool drawScale() {
    ivec2 size = ivec2(debugView.display.xy);
    int scale = clamp(size.x / 680 + 1, 1, 4);
    const int pitch = 46;
    int top = (debugView.render.w >> 31) != 0u ? 62 : 7 * scale;
    ivec2 p = ivec2(gl_FragCoord.xy) - ivec2((size.x - 5 * pitch * scale) / 2, top);
    if (p.x < 0 || p.y < 0 || p.x >= pitch * scale * 5 || p.y >= 13 * scale) return false;
    p /= scale;
    int level = p.x / pitch;
    p.x %= pitch;
    bool live = level < int(lighting.giFocus.w) && lighting.giGrids[level].w > 0.0;
    float metres = live ? lighting.giGrids[level].w : uintBitsToFloat(debugView.render.z) * float(1 << level);
    int cm = int(round(metres * 100.0));
    vec3 ink = live ? palette[level] : vec3(0.28);
    vec3 col = vec3(0.012, 0.018, 0.032);
    if (p.y <= 1 && p.x < pitch - 1) col = ink;
    if (p.y == 12 && int(debugView.display.w) == level + 1) col = vec3(1.0);
    if (p.y >= 5 && p.y < 10) {
        if (p.x >= 2 && p.x < 5 && p.y >= 6 && p.y < 9) {
            float tick = float((debugView.render.w >> (6 * level)) & 63u) / 63.0;
            col += vec3(tick);
        } else if (p.x >= 7 && p.x < 38 && (p.x-7) % 4 < 3) {
            int index = (p.x-7) / 4;
            int glyphs[8] = int[](11, level + 1, -1, cm >= 1000 ? cm / 1000 : -1,
                cm / 100 % 10, 10, cm / 10 % 10, cm % 10);
            int glyph = glyphs[index];
            if (glyph >= 0 && scaleGlyph(ivec2((p.x-7) % 4, p.y-5), glyph))
                col = !live || index < 2 ? ink : vec3(0.94);
        } else if (p.y >= 7 && p.x >= 39 && p.x < 44 && (p.y == 7 || p.x % 2 == 1)) {
            col = live ? vec3(0.94) : ink; // lowercase m
        }
    }
    outColor = vec4(col * (selected(level) ? 1.0 : 0.35), 1.0);
    return true;
}
