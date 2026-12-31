#pragma once
#include <cstdint>

namespace nane {
// Import policy. Eligibility still requires a nondeforming supported surface.
struct ClusterLodBuild {
    std::uint32_t minimum_triangles{};
    bool include_masked = true;
    bool operator==(const ClusterLodBuild&) const = default;
};
} // namespace nane
