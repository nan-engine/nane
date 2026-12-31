// Diagnostic variants only. Query under uniform control flow, then attribute only
// samples whose explicit gradients match. A SPOM correction or UV seam may
// produce other gradients. In that case leave the corresponding mip unknown.
layout(set=0,binding=10,std430) buffer SampleFeedback { uint sampledMips[]; };
// The last three words track the surface maps. The bound range covers
// this frame's material slots only, even if the allocation has spare space.
uint feedbackSlots() { return uint(sampledMips.length()) / 5u; }
#ifdef NANE_PROJECT_SURFACE
// A second texture with constant, level-specific colours is sampled with
// exactly the same explicit gradients and sampler, including divergent paths.
layout(set=LIGHTING_SET,binding=23) uniform sampler2D profileFootprint;
vec4 profileSurfaceGrad(uint channel,sampler2D imageSampler,vec2 uv,vec2 dx,vec2 dy) {
    vec4 sampleValue=textureGrad(imageSampler,uv,dx,dy);
    vec4 code=textureGrad(profileFootprint,uv,dx,dy);
    int centre=int(round(code.r*(255.0/16.0)));
    uint mask=0u;
    for (int i=max(centre-1,0);i<=min(centre+1,textureQueryLevels(imageSampler)-1);++i) {
        if (code[1+(i%3)]>0.0) mask|=1u<<uint(i);
    }
    if (bitCount(mask)==0 || bitCount(mask)>2 || any(notEqual(textureSize(imageSampler,0),textureSize(profileFootprint,0))))
        mask=0x80000000u;
    if (channel<3u && !gl_HelperInvocation) atomicOr(sampledMips[feedbackSlots()*5u+channel],mask);
    return sampleValue;
}
#endif
vec2 profileDx, profileDy;
vec4 profileLod, unclampedLod;
void queryFootprint(vec2 uv,out vec4 bounded,out vec4 raw) {
    vec2 a=textureQueryLod(materialBaseColorTexture,uv);
    vec2 b=textureQueryLod(materialNormalTexture,uv);
    vec2 c=textureQueryLod(materialMetallicRoughnessTexture,uv);
    vec2 d=textureQueryLod(materialEmissiveTexture,uv);
    bounded=vec4(a.x,b.x,c.x,d.x);
    raw=vec4(a.y,b.y,c.y,d.y);
}
void queryMaterialLods() {
    profileDx=dFdx(inUv);
    profileDy=dFdy(inUv);
    queryFootprint(inUv,profileLod,unclampedLod);
}
#ifdef NANE_SPOM
bool recordedHeight=false;
void profileHeight(float mip) {
    if (recordedHeight || gl_HelperInvocation) return;
    recordedHeight=true;
    uint id=uint(materialEmission.traceSlot);
    float lod=clamp(mip,0.0,float(min(30,textureQueryLevels(heightMap)-1)));
    if (id<feedbackSlots()) atomicOr(sampledMips[id*5u+4u],(1u<<uint(floor(lod)))|(1u<<uint(ceil(lod))));
}

vec2 adjustedDx, adjustedDy;
vec4 adjustedLod, adjustedRaw;
bool knownGradient=false;
// Derivatives at a displaced hit may be different in every lane. For each lane
// construct an affine UV quad with that lane's explicit gradients. Use the
// sampler's query only if the reconstructed footprint exactly matches the draw.
void queryCorrectedLods(vec2 dx, vec2 dy) {
    adjustedDx=dx;
    adjustedDy=dy;
    uvec2 p=uvec2(gl_FragCoord.xy)&1u;
    for (uint lane=0u;lane<4u;++lane) {
        vec4 gradient=subgroupQuadBroadcast(vec4(dx,dy),lane);
        vec2 q=float(p.x)*gradient.xy+float(p.y)*gradient.zw;
        vec4 lod,raw;
        queryFootprint(q,lod,raw);
        vec2 x=dFdx(q),y=dFdy(q);
        if (all(equal(x,dx)) && all(equal(y,dy))) {
            adjustedLod=lod;
            adjustedRaw=raw;
            knownGradient=true;
        }
    }
}
#endif
vec4 profileSample(uint slot, sampler2D tex, vec2 uv, vec2 dx, vec2 dy) {
    vec4 value=textureGrad(tex,uv,dx,dy);
    bool matched=all(equal(dx,profileDx)) && all(equal(dy,profileDy));
    float level=profileLod[slot], raw=unclampedLod[slot];
#ifdef NANE_SPOM
    if (!matched && knownGradient && all(equal(dx,adjustedDx)) && all(equal(dy,adjustedDy))) {
        matched=true;
        level=adjustedLod[slot];
        raw=adjustedRaw[slot];
    }
#endif
    if (!gl_HelperInvocation) {
#ifdef NANE_STATIC_BATCH
        uint id=uint(records[(materialSlot>>8u)+6u].x);
#else
        uint id=uint(materialEmission.traceSlot);
#endif
        float lod=clamp(level,0.0,float(min(30,textureQueryLevels(tex)-1)));
        uint levels=matched ? ((1u<<uint(floor(lod)))|(1u<<uint(ceil(lod)))) : 0x80000000u;
        // Bits 16..29 describe a request relative to the bound view. They
        // are never evidence that the missing mip was actually sampled.
        uint finer=matched ? uint(clamp(ceil(-raw),0.0,14.0)) : 14u;
#ifdef NANE_MIP_STREAM
        levels=0u;
#endif
        if (finer>0u) levels|=1u<<(15u+finer);
        if (id<feedbackSlots() && levels!=0u) atomicOr(sampledMips[id*5u+slot],levels);
    }
    return value;
}
#define NANE_GRAD(slot, tex, uv, dx, dy) profileSample(slot, tex, uv, dx, dy)
