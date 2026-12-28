// Word offsets into the frame-owned storage buffer (renderer_lighting.cpp).
layout(set = 0, binding = 8, std430) buffer LocalLightClusterBuffer {
    uint clusterData[];
};
layout(push_constant) uniform ClusterBuild { uint poolWords; uint fill; } build;
layout(local_size_x = 64) in;

uint cellCount() {
    return lighting.clusterDimensions.x * lighting.clusterDimensions.y * lighting.clusterDimensions.z;
}
uint statisticsBase() { return uint(clusterData.length()) - 5u; }
uint outputCounter() { return statisticsBase() + 4u; }
uint poolBase() { return 2u * cellCount(); }
