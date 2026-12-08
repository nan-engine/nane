layout(local_size_x = 64) in;
layout(triangles, max_vertices = 64, max_primitives = 96) out;
out gl_MeshPerVertexEXT { invariant vec4 gl_Position; } gl_MeshVerticesEXT[];

layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer MeshWords { uint data[]; };
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer MeshFrustum {
    layout(offset = 128) vec4 planes[6];
};
layout(push_constant) uniform MeshDraw {
    layout(offset = 16) MeshWords vertices;
    MeshWords topology;
    uint firstMeshletWords[6];
    uint firstInstance;
    uint instanceStride;
    uint vertexStrideWords;
    uint firstLod;
    uvec2 frustumAddress;
} meshDraw;
