// Shared by the diagnostic depth, camera and shadow variants only.
layout(set=0,binding=10,std430) buffer SampleFeedback { uint sampledMips[]; };
layout(set=1,binding=5,std140) uniform ProfileRecord { layout(offset=96) float traceSlot; } feedbackRecord;
void recordDepthMip(uint channel,float lod,int levels) {
    uint slot=uint(feedbackRecord.traceSlot);
    if (slot>=4096u || gl_HelperInvocation) return;
    lod=clamp(lod,0.0,float(min(30,levels-1)));
    atomicOr(sampledMips[slot*5u+channel],(1u<<uint(floor(lod)))|(1u<<uint(ceil(lod))));
}
