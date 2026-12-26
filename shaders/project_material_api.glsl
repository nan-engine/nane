// Standard and subsurface models. The first four inputs and the last scalar
// are read-only by convention. Gradients are captured before the slot branch.
struct NaneMaterial {
    vec3 worldPosition;
    vec2 uv;
    vec2 uvDx;
    vec2 uvDy;
    vec3 baseColor;
    vec3 normal;  // World space
    float roughness;
    float metallic;
    float occlusion;
    vec3 emission; // Extra linear radiance
    float emissionScale;
    float opacity; // Multiplier on the transparent pass
    float parameter;
};
