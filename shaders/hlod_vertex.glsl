// The address table lives in the ordinary indexed surface lookup slot.
// A block is a span of local model indices, independent of material and
// upload page boundaries. Only the source mesh's own indices are emitted.
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer HlodVertices { uint data[]; };
layout(set=3,binding=6,std430) readonly buffer HlodPages { uvec4 vertexBlocks[]; };

vec4 hlodDirection(uint value) {
    ivec4 v = ivec4(bitfieldExtract(int(value),0,10), bitfieldExtract(int(value),10,10),
                    bitfieldExtract(int(value),20,10), bitfieldExtract(int(value),30,2));
    return max(vec4(v)/vec4(511.0,511.0,511.0,1.0),vec4(-1.0));
}

uint hlodVertex(out vec3 pos, out vec3 normal, out vec2 uv, out vec4 tangent, out uint material) {
    const uint index=uint(gl_VertexIndex);
    const uvec4 entry=vertexBlocks[index>>8u]; // hlod_block_shift
    HlodVertices src=HlodVertices(entry.xy);
    const bool compact=(entry.z & 0x80000000u)!=0u;
    const uint v=(index & 255u)*(compact ? 7u : 12u);
    pos=uintBitsToFloat(uvec3(src.data[v],src.data[v+1],src.data[v+2]));
#ifndef NANE_HLOD_DEPTH
    if (compact) {
        normal=hlodDirection(src.data[v+3]).xyz;
        uv=uintBitsToFloat(uvec2(src.data[v+4],src.data[v+5]));
        tangent=hlodDirection(src.data[v+6]);
    } else {
        normal=uintBitsToFloat(uvec3(src.data[v+3],src.data[v+4],src.data[v+5]));
        uv=uintBitsToFloat(uvec2(src.data[v+6],src.data[v+7]));
        tangent=uintBitsToFloat(uvec4(src.data[v+8],src.data[v+9],src.data[v+10],src.data[v+11]));
    }
    material=entry.w;
#endif
    return entry.z & 0x7fffffffu;
}
