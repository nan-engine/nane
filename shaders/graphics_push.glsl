#ifndef NANE_GRAPHICS_PUSH_GLSL
#define NANE_GRAPHICS_PUSH_GLSL
layout(push_constant) uniform GraphicsPushConstants
{
#ifndef NANE_SPOM_VERTEX
    uint workloadElementCount;
    float workloadMix;
    uint frameIndex;
    uint padding;
#endif
#ifdef NANE_SPOM
    layout(offset = 16) mat4 lightViewProjection;
    layout(offset = 80) vec4 relief;  // local thickness, height midpoint, ray steps, two-sided
    layout(offset = 96) vec4 filtering;  // up-facing only, normal threshold, UV edge fade
    layout(offset = 112) vec4 uvBounds;
#endif
} pushConstants;
#endif
