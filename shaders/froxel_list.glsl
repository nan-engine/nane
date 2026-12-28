// One end offset per froxel along the view column, followed by a
// shared list of unique indices in increasing minimum-depth order.
// Ends just before the four statistics words and one allocation counter.
layout(push_constant) uniform VolumeRange { uint first; uint end; } eligible;
const uint volumeListCapacity = 1024u;
uint volumeListBase(uvec4 grid, uint xy, uint words) {
    return words - 5u - (grid.x * grid.y - xy) * (grid.z + volumeListCapacity);
}
