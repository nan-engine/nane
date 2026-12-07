#ifndef NANE_VISIBILITY_BINS_COMMON_GLSL
#define NANE_VISIBILITY_BINS_COMMON_GLSL

// Camera and four shadow ranges precede the bins. flags.x is the number of source records.
#define kBinCountsBase (5u * kModelLods * config.flags.x)
const uint kDepthBins = 16u;
const uint kMaxBinnedCommands = 4096u * kModelLods;
#define kScratchBase (kBinCountsBase + kMaxBinnedCommands * kDepthBins)

#endif
