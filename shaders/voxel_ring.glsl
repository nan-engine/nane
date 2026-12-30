uvec3 unpackVoxel(uint packed) { return uvec3(packed, packed >> 7, packed >> 14) & 127u; }
// Bank zero is staging. Every cascade owns a complete, independently wrapped resident bank.
uint residentBase(uint level) { return (level + 1u) * (128u * 128u * 128u); }
uint ringIndex(ivec3 cell, uint offset) {
    uvec3 p = (uvec3(cell) + unpackVoxel(offset)) & 127u;
    return p.x + 128u * (p.y + 128u * p.z);
}
