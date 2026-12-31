// Each static branch is tested before loading its members. A surviving
// member keeps its individual occlusion, weather and LOD history. Only
// singleton draws can be transferred to the shared index stream.
struct HlodNode { vec4 centerError,extentError; uvec4 ranges,links; };
layout(set=1,binding=0,std430) readonly buffer HlodNodes { HlodNode nodes[]; };
layout(set=1,binding=0,std430) readonly buffer HlodSources { uint sourceNodes[]; };
layout(set=1,binding=1,std430) buffer HlodOutput { uint words[]; };
layout(set=1,binding=2,std430) readonly buffer HlodIndices { uint originalIndices[]; };
layout(push_constant) uniform HlodConfig {
    uint sourceStart;
    float pixels;
    uint rootsStart, compactedStart;
    uint loose, branches;
} hlod;
const uint kNoProxy = 0xffffffffu;
const uint kClusterOwned = 0x80000000u;

const uint kBranchLanes = 16u;
const uint kBranches = 128u / kBranchLanes;
shared uvec4 branchWork[kBranches]; // start, member count, root, level or rejected
shared uint proxyCount;
shared uvec3 proxySpans[128];

// Error is measured at the nearest point of the enclosing world AABB.
// Preserve the off-axis guard and the ordinary promotion threshold.
uint proxyLevel(HlodNode node, bool exact) {
    if (node.centerError.w < 0.0) return 0u;
    vec4 clip = config.viewProjection * vec4(node.centerError.xyz,1);
    vec3 e = node.extentError.xyz;
    vec4 radius = abs(config.viewProjection[0])*e.x + abs(config.viewProjection[1])*e.y +
                  abs(config.viewProjection[2])*e.z;
    float nearDepth = clip.w - radius.w;
    if (nearDepth <= 0.0) return 0u;
    vec2 guard = config.guardError.xy;
    vec2 edge = (abs(clip.xy) + radius.xy) / (guard * (1.0 - guard));
    float density = (config.cameraPixels.w + max(edge.x,edge.y)/nearDepth) / nearDepth;
    if (2.0 * max(max(e.x,e.y),e.z) * density > hlod.pixels) return 0u;
    float allowed = config.guardError.z * 0.8;
    if (node.extentError.w * density <= allowed) return 2u;
    if (exact || node.centerError.w * density <= allowed) return 1u;
    return 0u;
}

// Expand for the different rounding of world transforms on CPU and GPU.
// Detached branches always open, since their previous bounds are stale.
bool outsideBranch(HlodNode node) {
    if (config.flags.y==0u || node.centerError.w<0.0) return false;
    vec3 center=node.centerError.xyz;
    vec3 e=node.extentError.xyz;
    e+=(abs(center)+e+1.0)*1.0e-6;
    if (config.coverCenter.w>0.0 &&
        any(greaterThan(abs(center-config.coverCenter.xyz), e+config.coverExtent.xyz))) return true;
    for (uint i=0u; i<6u; ++i) {
        vec4 plane=config.planes[i];
        if (dot(plane.xyz,center)+plane.w+dot(abs(plane.xyz),e)<-1e-4) return true;
    }
    return false;
}

void openBranches(uint lane, uint block) {
    if (lane>=kBranches) return;
    uint branch=block*kBranches+lane;
    uvec4 work=uvec4(0u);
    if (branch<hlod.branches) {
        uint at=hlod.sourceStart+hlod.loose+branch*2u;
        uint root=sourceNodes[at];
        HlodNode node=nodes[root];
        work=uvec4(hlod.sourceStart+sourceNodes[at+1u],node.links.w,root,0u);
        if (outsideBranch(node)) {
            work.w=kNoProxy;
            atomicAdd(words[5],node.links.w);
        } else {
            work.w=proxyLevel(node,false);
            // One ancestor search per accepted branch, including when
            // several workgroups fit under the same spatial parent.
            if (work.w!=0u) {
                for (uint p=node.links.x; p!=kNoProxy; p=nodes[p].links.x) {
                    uint level=proxyLevel(nodes[p],false);
                    if (level==0u) break;
                    work.z=p;
                    work.w=level;
                }
            }
        }
    }
    branchWork[lane]=work;
}

bool selectProxy(uint leaf, uvec2 cut, uint groupIndex, uint lod, uint original) {
    if (original == 0u) return false;
    if (leaf==kNoProxy) return false;
    HlodNode node=nodes[leaf];
    if (lod==0u && (node.links.y & kClusterOwned)!=0u) return false;
    uint root=cut.x;
    uint selected=cut.y;
    if (selected==0u) {
        selected=proxyLevel(node,(node.links.y & ~kClusterOwned)==lod+1u);
        if (selected==0u) return false;
        root=leaf;
        for (uint p=node.links.x; p!=kNoProxy; p=nodes[p].links.x) {
            uint level=proxyLevel(nodes[p],false);
            if (level==0u) break;
            root=p;
            selected=level;
        }
    }
    uvec2 range = selected==2u ? node.ranges.zw : node.ranges.xy;
    if (range.y>original && proxyLevel(node,false)==2u) { range=node.ranges.zw; root=leaf; }
    if (range.y>original) return false;
    uint base=6u+node.links.z*5u;
    uint start=atomicAdd(words[base],range.y);
    if (start==0u) {
        words[base+1u]=1u;
        words[base+2u]=node.links.w;
        atomicAdd(words[0],1u);
    }
    proxySpans[atomicAdd(proxyCount,1u)]=uvec3(range,hlod.compactedStart+node.links.w+start);
    atomicAdd(words[1],1u);
    atomicAdd(words[2],range.y/3u);
    atomicAdd(words[4],original/3u);
    if (root!=leaf) {
        uint mask=1u << (root & 31u);
        if ((atomicOr(words[hlod.rootsStart+(root>>5u)],mask) & mask)==0u)
            atomicAdd(words[3],1u);
    }
    // Demand histories belong to the source even when the proxy owns the
    // draw. Depth binning would otherwise skip feedback for these objects.
    uint feedback=config.flags.z>>4u;
    if (feedback!=0u) atomicOr(indices[feedback+groupIndex],1u<<lod);
    return true;
}

void emitProxies(uint lane) {
    for (uint j=0u; j<proxyCount; ++j) {
        uvec3 span=proxySpans[j];
        for (uint i=lane; i<span.y; i+=128u)
            words[span.z+i]=originalIndices[span.x+i];
    }
}
