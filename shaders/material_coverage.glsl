#ifndef NANE_MATERIAL_COVERAGE_GLSL
#define NANE_MATERIAL_COVERAGE_GLSL
const uint kMaterialAlphaMaskBit = 1u;
const uint kMaterialTwoSidedBit = 2u;
const uint kMaterialAlphaBlendBit = 8u;
const uint kMaterialGlassBit = 16u;
const uint kMaterialDetailAaBit = 32u;
const uint kMaterialLocalResolveBit = 64u;
const uint kMaterialSkinSpecularBit = 8192u;
const uint kFoliageCardBit = 32768u;
const uint kMaterialTransparentMask = kMaterialAlphaBlendBit | kMaterialGlassBit;

bool materialIsTransparent(uint coverage)
{
    return (coverage & kMaterialTransparentMask) != 0u;
}

bool materialIsExplicitGlass(uint coverage)
{
    return (coverage & kMaterialGlassBit) != 0u;
}

// Both bits together select the distance-limited mask on a leaf card.
bool materialUsesAlpha(uint coverage, vec3 worldPosition, vec3 cameraPosition, float distanceSquared)
{
    if ((coverage & kMaterialAlphaMaskBit) == 0u) return false;
    if ((coverage & kFoliageCardBit) == 0u) return true;
    const vec3 delta = worldPosition - cameraPosition;
    return dot(delta, delta) < distanceSquared;
}

bool materialKeepsAlpha(uint coverage, float alpha)
{
    return (coverage & kMaterialAlphaMaskBit) == 0u || alpha >= float(coverage >> 16u) / 65535.0;
}

vec3 materialFaceNormal(uint coverage, vec3 normal)
{
    return (coverage & kMaterialTwoSidedBit) != 0u && !gl_FrontFacing ? -normal : normal;
}
#endif
