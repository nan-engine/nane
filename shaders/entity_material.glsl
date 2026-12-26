#ifndef NANE_ENTITY_MATERIAL_GLSL
#define NANE_ENTITY_MATERIAL_GLSL

// Packed by VulkanRenderer::set_entity_materials. Offset zero selects
// authored factors and the project-supplied fallback for custom parameters.
layout(set=2, binding=22, std430) readonly buffer EntityMaterials {
    uint words[];
} entityMaterials;

uint entityMaterialRecord(uint node) {
    return node < entityMaterials.words[0] ? entityMaterials.words[1u+node] : 0u;
}

vec4 entityMaterialFactors(uint record, uint channel) {
    uint first = record + channel;
    return uintBitsToFloat(uvec4(entityMaterials.words[first], entityMaterials.words[first+1u],
                                 entityMaterials.words[first+2u], entityMaterials.words[first+3u]));
}

float entityMaterialValue(uint record, uint index, float fallback) {
    if (record == 0u || index >= entityMaterials.words[record+8u]) return fallback;
    return uintBitsToFloat(entityMaterials.words[record+9u+index]);
}
#endif
