"""Run a synthetic project on the native Vulkan surface path without opening a game."""
from pathlib import Path
import json
import os
import subprocess
import sys
import tempfile


# This tiny test provider changes a block from a strip to four triangles.
# Its output is deterministic, so tests can check statistics and pixels.
topology = """#version 460
layout(local_size_x=8) in;
layout(push_constant) uniform Config {
    vec2 corner; float spacing; uint width;
    uint block; uint across; uint vertices; uint indices;
    uvec4 parameters[4];
} pc;
layout(std430,binding=0) readonly buffer Input { uvec2 samples[]; };
layout(std430,binding=1) writeonly buffer Points { uvec4 vertices[]; };
layout(std430,binding=2) writeonly buffer Index { uint indices[]; };
layout(std430,binding=3) writeonly buffer Totals { uvec2 counts[]; };
layout(std430,binding=4) readonly buffer Ranges { uvec4 ranges[]; };
layout(std430,binding=5) readonly buffer Jobs { uint dirty[]; };
void main() {
    uint id=dirty[gl_WorkGroupID.x], i=gl_LocalInvocationIndex;
    uvec4 r=ranges[id];
    uvec2 lo=uvec2(id%pc.across,id/pc.across)*pc.block;
    uvec2 hi=min(lo+pc.block,uvec2(pc.width-1u)), center=(lo+hi)/2u;
    if (pc.parameters[0].y==16u) {
        // Fixed density for occlusion tests. A visible and a hidden block
        // always cost the same number of triangles before culling.
        if (r.z<289u || r.w<560u) { if (i==0u) counts[id]=uvec2(0); return; }
        for (uint j=i;j<289u;j+=8u) {
            uvec2 a=lo+uvec2(j%17u,j/17u)*2u;
            vec2 xz=pc.corner+vec2(a)*pc.spacing*vec2(1,-1);
            float y=uintBitsToFloat(samples[a.y*pc.width+a.x].x);
            vertices[r.x+j]=uvec4(floatBitsToUint(vec3(xz.x,y,xz.y)),1);
        }
        for (uint j=i;j<560u;j+=8u) {
            uint row=j/35u,x=j%35u;
            indices[r.y+j]=x==34u?~0u:17u*(row+1u-x%2u)+x/2u;
        }
        if (i==0u) counts[id]=uvec2(560,512);
        return;
    }
    uvec2 sampleData=samples[center.y*pc.width+center.x];
    bool fan=(sampleData.y & 0xff0000u)!=0u;
    if (r.z<5u || r.w<16u || pc.parameters[3].w!=17u || pc.parameters[0].x!=0u) {
        if (i==0u) counts[id]=pc.parameters[0].x==2u?uvec2(r.w+1u,2u):uvec2(0u);
        return;
    }
    if (i==0u) counts[id]=fan?uvec2(16,4):uvec2(4,2);
    if (i>4u) return;
    uvec2 a[5]=uvec2[5](lo,uvec2(hi.x,lo.y),hi,uvec2(lo.x,hi.y),center);
    vec2 xz=pc.corner+vec2(a[i])*pc.spacing*vec2(1,-1);
    float y=uintBitsToFloat(samples[a[i].y*pc.width+a[i].x].x);
    vertices[r.x+i]=uvec4(floatBitsToUint(vec3(xz.x,y,xz.y)),1);
    if (i==4u) return;
    if (fan) {
        uint k=r.y+i*4u;
        indices[k]=i; indices[k+1]=(i+1u)%4u; indices[k+2]=4u; indices[k+3]=~0u;
    } else indices[r.y+i]=uvec4(3,0,2,1)[i];
}
"""

patches = """#version 460
layout(local_size_x=7,local_size_y=7) in;
layout(push_constant) uniform Push { vec2 corner; float spacing; uint stage; } pc;
layout(std430,binding=1) writeonly buffer Points { uvec4 vertices[]; };
layout(std430,binding=4) readonly buffer Stationary { vec4 fixedInput[]; };
layout(std430,binding=5) readonly buffer Moving { vec4 movingInput[]; };
void main() {
    if (pc.stage!=4u && pc.stage!=5u) return;
    uint id=gl_WorkGroupID.x;
    vec4 p=pc.stage==4u?fixedInput[id]:movingInput[id];
    vec3 v=p.xyz+vec3(float(gl_LocalInvocationID.x)-3.,0.,3.-float(gl_LocalInvocationID.y))*p.w;
    uint first=385u*385u+64u*64u*49u+(pc.stage==5u?2048u*49u:0u);
    vertices[first+49u*id+gl_LocalInvocationIndex]=uvec4(floatBitsToUint(v),0);
}
"""


def smoke():
    exe = Path(sys.argv[1]).resolve(strict=True)
    env = dict(os.environ, VK_LAYER_ENABLES="VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT")
    with tempfile.TemporaryDirectory(prefix="nane-surface-gpu-") as tmp:
        root = Path(tmp)
        family = root / "assets/shaders/fixture"
        family.mkdir(parents=True)
        for shader in (exe.parent / "shaders").glob("*.spv"):
            (family / shader.name).write_bytes(shader.read_bytes())
        for name, source in (("surface_topology", topology), ("snow_work", patches)):
            file = root / (name + ".comp")
            file.write_text(source, encoding="utf-8")
            output = family / (file.name + ".spv")
            subprocess.run(["glslangValidator", "-V", "--target-env", "vulkan1.3", "--target-env",
                            "spirv1.5", "-o", output, file], cwd=root, check=True)
            subprocess.run(["spirv-val", "--target-env", "vulkan1.3", output], cwd=root, check=True)
        runs = [["--stock"], [], [str(family), *sys.argv[2:]]]
        if "--profile-hiz" in sys.argv[2:]:
            # Hold the scene's own visibility and pyramid cost constant. In
            # the control run only the surface stage uses the frustum shader.
            control = root / "control/shaders"
            control.mkdir(parents=True)
            shader = "surface_draw.comp.spv"
            (control / shader).write_bytes((family / shader).read_bytes())
            (control / "stages.json").write_text(json.dumps({
                "version": 1, "stages": {"surface_draw_hiz.comp.spv": shader}
            }), encoding="utf-8")
            runs.append([str(family), "--profile-scene-only", str(control.parent)])
        for args in runs:
            result = subprocess.run([exe, *args], cwd=root, env=env, stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, text=True, errors="replace")
            print(result.stdout)
            result.check_returncode()
            if any(key in result.stdout for key in ("VUID-", "SYNC-HAZARD", "Validation Error")):
                raise RuntimeError("Vulkan validation failed")


if __name__ == "__main__":
    smoke()
