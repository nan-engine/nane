#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace nane {

// Texture indices are stable until the resident cache is retired. Compare
// the actual uniform bytes as well, including shader parameters and proxies.
// Per-instance PBR values never enter a descriptor.
struct MaterialBindingKey {
    std::array<std::uint32_t, 5> maps;
    std::array<std::uint32_t, 6 * 4> uniform;
    bool operator==(const MaterialBindingKey&) const noexcept = default;
};

struct MaterialBindingHash {
    std::size_t operator()(const MaterialBindingKey& key) const noexcept {
        std::size_t hash = 0;
        const auto mix = [&hash](std::uint32_t word) {
            hash ^= word + 0x9e3779b9U + (hash << 6) + (hash >> 2);
        };
        for (auto word : key.maps) mix(word);
        for (auto word : key.uniform) mix(word);
        return hash;
    }
};

} // namespace nane
