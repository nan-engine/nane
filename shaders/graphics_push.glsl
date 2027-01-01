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
#if defined(NANE_SPOM_VISIBILITY) || defined(NANE_SPOM_RESOLVE)
    layout(offset = 16) uvec2 spomKeys; // per-draw instance bias and triangle stride
#else
    layout(offset = 16) mat4 lightViewProjection;
#endif
    layout(offset = 80) vec4 relief;  // local thickness, height midpoint, ray steps, two-sided
    layout(offset = 96) vec4 filtering;  // up-facing only, normal threshold, UV edge fade
    layout(offset = 112) vec4 uvBounds;
#endif
} pushConstants;
#endif
