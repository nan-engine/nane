#ifndef NANE_VISIBILITY_BINS_COMMON_GLSL
#define NANE_VISIBILITY_BINS_COMMON_GLSL

// Camera and four shadow ranges precede one word per source per LOD.
// A command owns [firstInstance, firstInstance + groupSize) in this tail.
#define kBinCountsBase (5u * kModelLods * config.flags.x)
#define kScratchBase (kBinCountsBase + kModelLods * config.flags.x)
const uint kDepthBins = 16u;
const uint kBinCommandMask = 0x1fffffu;
const uint kBinFade = 1u << 26u;
const uint kBinOldLodShift = 27u;
uint binShift(uint bin) { return (bin & 7u) * 4u; }

#endif
