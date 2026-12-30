// Logical coordinates stay local to the build volume. Only the surface SSBO
// wraps, so DDA rays still terminate at the logical boundary.
layout(push_constant) uniform VoxelWork {
    uvec4 batch; // clear (0), commit (2), or raster lanes per triangle (1/64); counts and physical origin
    vec4 originCell;
    uvec2 dirtyBounds;
    uint cascade;
    uvec4 child; // Child origin in parent cells, packed ring offset.
} work;
#include "voxel_ring.glsl"
uint residentBase() { return residentBase(work.cascade); }
uint voxelIndex(ivec3 cell) { return ringIndex(cell, work.batch.w); }
