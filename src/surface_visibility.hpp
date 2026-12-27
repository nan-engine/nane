#pragma once

namespace nane {
// A single completed camera list, independent of shadow and material passes.
struct SurfaceVisibilityStats {
    unsigned generated{}, frustum_rejected{}, occlusion_rejected{}, submitted{};
    bool valid{}, hiz_active{};
};
} // namespace nane
