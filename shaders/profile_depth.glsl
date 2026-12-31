// Shared by the diagnostic depth, camera and shadow variants only.
layout(set=0,binding=10,std430) buffer SampleFeedback { uint sampledMips[]; };
// The last three words track the surface maps. The bound range covers
// this frame's material slots only, even if the allocation has spare space.
uint feedbackSlots() { return uint(sampledMips.length()) / 5u; }
layout(set=1,binding=5,std140) uniform ProfileRecord { layout(offset=96) float traceSlot; } feedbackRecord;
void recordDepthMip(uint channel,float lod,int levels) {
    uint slot=uint(feedbackRecord.traceSlot);
    if (slot>=feedbackSlots() || gl_HelperInvocation) return;
    lod=clamp(lod,0.0,float(min(30,levels-1)));
    atomicOr(sampledMips[slot*5u+channel],(1u<<uint(floor(lod)))|(1u<<uint(ceil(lod))));
}
