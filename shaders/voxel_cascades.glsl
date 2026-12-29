#ifndef NANE_VOXEL_CASCADES
#define NANE_VOXEL_CASCADES

// Forward shading and screen-space subtraction must sample the same world
// space blend, even when storage has scrolled ahead of the camera.
float voxelCascadeWeight(vec3 position, float radius, int level, out vec3 uv) {
    vec4 grid = lighting.giGrids[level];
    if (grid.w <= 0.0 || radius >= 24.0 * grid.w) return 0.0;
    uv = (position - grid.xyz) / (64.0 * grid.w);
    vec3 edge = min(uv, 1.0 - uv);
    float inset = min(edge.x, min(edge.y, edge.z));
    // The parent is at twice the spacing. Its own fade begins exactly at
    // this level's outer radius, keeping the overlap to two grids. Preserve
    // the original falloff to open sky at the end of the configured range.
    float start = level + 1 < int(lighting.giFocus.w) ? 12.0 : 16.0;
    return (1.0 - smoothstep(start, 24.0, radius / grid.w))
         * smoothstep(0.0, 2.0 / 64.0, inset);
}

#endif
