#ifndef NANE_CLUSTER_LIST
#define NANE_CLUSTER_LIST
// Each cell owns a count and a storage selector. Inline lists start after
// the headers. Long lists store an absolute word offset into the same SSBO.
// Selector 1 requires full evaluation, including in custom project shaders.
#ifdef NANE_SNOW_PARTICLES
// SpecId 22 identifies precipitation readers of the packed-list ABI.
layout(constant_id=22) const bool nanePackedPrecipitationLists = true;
#endif
bool clusterRange(uvec4 grid, uint id, uint count, uint offset, out uint first, out uint lengthOut) {
    first = offset == 0u ? 2u * grid.x * grid.y * grid.z + id * grid.w : offset;
    lengthOut = count;
#ifdef NANE_SNOW_PARTICLES
    if (!nanePackedPrecipitationLists && offset != 0u) return false;
#endif
    return offset != 1u;
}

uint clusterDepthSlice(float depth) {
    float v = log2(max(depth, lighting.clusterProjection.z)) * lighting.clusterLog.x + lighting.clusterLog.y;
    return min(uint(max(0., floor(v))), lighting.clusterDimensions.z - 1u);
}
#endif
