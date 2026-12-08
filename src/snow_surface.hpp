#pragma once

#include "snow_settings.hpp"
#include <glm/geometric.hpp>
#include <glm/vec3.hpp>

#include <glm/vec2.hpp>
#include <glm/common.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <cassert>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace nane {

struct TerrainVertex {
    float position[3];
    std::int16_t normal_x, normal_z;
};
static_assert(sizeof(TerrainVertex) == 16);

// Triangle strip rows run from +Z to -Z.
// The CPU field supplies both the rendered height and synchronous sole contact queries.
class SnowSurface {
public:
    static constexpr int columns = 513;
    static constexpr int rows = 385;
    static constexpr unsigned triangles = 2U * (columns-1) * (rows-1);
    static constexpr unsigned indices = (2U * columns + 1U) * (rows-1) - 1U;
    static constexpr int count = columns * rows;

    void configure(const SnowSurfaceSettings& settings) {
        if (settings == settings_ || !settings.valid()) return;
        if (!settings.enabled) {
            settings_ = settings;
            rest_heights_.clear();
            vertices_.clear();
            return;
        }
        rest_heights_.resize(count);
        vertices_.resize(count);
        settings_ = settings;
        spacing_ = {settings.size[0] / (columns - 1), settings.size[1] / (rows - 1)};
        corner_ = {settings.center[0] - settings.size[0] * 0.5F, settings.center[2] + settings.size[1] * 0.5F};
        for (int row = 0; row < rows; ++row) {
            for (int col = 0; col < columns; ++col) {
                const auto i = index(col,row);
                const float x = corner_.x + col * spacing_.x, z = corner_.y - row * spacing_.y;
                const float edge = std::min({col * spacing_.x, (columns - 1 - col) * spacing_.x,
                                             row * spacing_.y, (rows - 1 - row) * spacing_.y});
                const float drift = 1.0F + 0.31F * std::sin(x * 0.73F + z * 0.28F)
                    + 0.17F * std::cos(z * 1.35F - x * 0.43F) + 0.05F * std::sin(5.0F * z + std::sin(1.2F * x));
                const float rest = settings.center[1] + settings.depth * drift * glm::smoothstep(0.0F, 0.65F, edge);
                rest_heights_[i] = rest;
                vertices_[i] = {{x, rest, z}, 0, 0};
            }
        }
        reset();
    }

    [[nodiscard]] bool enabled() const noexcept { return settings_.enabled; }

    void reset() noexcept {
        if (!enabled()) return;
        disturbed_ = {};
        refill_pending_ = 0;
        for (int i = 0; i < count; ++i) vertices_[i].position[1] = rest_heights_[i];
        update_normals({0, columns - 1, 0, rows - 1});
    }

    [[nodiscard]] std::optional<float> height(glm::vec2 xz) const noexcept {
        if (!enabled()) return {};
        const auto g = grid(xz);
        if (!(g.x >= 0 && g.y >= 0 && g.x <= columns - 1 && g.y <= rows - 1)) return {};
        const int x = std::min(static_cast<int>(g.x), columns - 2), z = std::min(static_cast<int>(g.y), rows - 2);
        const float u = g.x - x, v = g.y - z;
        const float a = elevation(x,z), b = elevation(x+1,z), c = elevation(x,z+1), d = elevation(x+1,z+1);
        // Terrain strip has the diagonal from top-left to bottom-right.
        return u > v ? a + u*(b-a) + v*(d-b) : a + v*(c-a) + u*(d-c);
    }

    bool press(glm::vec3 sole, glm::vec2 forward, float pressure) noexcept {
        const glm::vec2 center{sole.x, sole.z};
        const auto top = height(center);
        const float heading_length = glm::length(forward);
        if (!top || !(sole.y >= settings_.center[1] - 0.08F && sole.y <= *top + 0.06F) ||
            !(heading_length > 0.0001F && std::isfinite(heading_length)) || !(pressure > 0 && pressure <= 1)) return false;
        forward /= heading_length;
        const glm::vec2 right{forward.y, -forward.x};
        const auto g = grid(center);
        constexpr float reach = 0.27F;
        const Rect r{std::max(0, static_cast<int>(std::floor(g.x - reach/spacing_.x))),
            std::min(columns-1, static_cast<int>(std::ceil(g.x + reach/spacing_.x))),
            std::max(0, static_cast<int>(std::floor(g.y - reach/spacing_.y))),
            std::min(rows-1, static_cast<int>(std::ceil(g.y + reach/spacing_.y)))};
        bool changed = false;
        for (int z = r.z0; z <= r.z1; ++z) {
            for (int x = r.x0; x <= r.x1; ++x) {
                const auto i = index(x,z);
                auto& p = vertices_[i].position;
                const glm::vec2 rel{p[0] - center.x, p[2] - center.y};
                const float along = glm::dot(rel, forward);
                const float width = std::lerp(0.061F, 0.084F, glm::smoothstep(-0.09F, 0.08F, along));
                // Rounded heel and broader toe; the annulus receives displaced powder.
                const float side = glm::dot(rel, right) / width;
                const float end = std::max(std::abs(along) - 0.075F, 0.0F) / 0.086F;
                const float radius = std::sqrt(side*side + end*end);
                if (radius >= 1.62F) continue;
                const float rest = rest_heights_[i];
                const float loose = rest - settings_.center[1];
                const float bowl = 1.0F - glm::smoothstep(0.55F, 1.10F, radius);
                const float rim = 1.0F - std::min(1.0F, std::abs(radius - 1.32F) / 0.30F);
                const float before = p[1];
                // A boot loads its heel and forefoot more heavily than its arch.
                const float arch = glm::smoothstep(-0.080F, -0.032F, along) * (1.0F - glm::smoothstep(-0.015F, 0.045F, along));
                const float load = (1.0F - 0.28F*arch) * pressure;
                if (bowl > 0) p[1] = std::min(before, rest - std::min(0.15F, loose * 0.82F) * load * bowl);
                else if (before >= rest) p[1] = std::max(before, rest + std::min(0.036F, loose * 0.19F) * pressure * rim);
                changed |= p[1] != before;
            }
        }
        if (changed) {
            disturbed_.include(r);
            update_normals(r);
        }
        return changed;
    }

    void refill(float metres) noexcept {
        if (!enabled() || disturbed_.empty() || !(metres > 0)) return;
        refill_pending_ += metres;
        if (refill_pending_ < 0.003F) return;
        bool remains = false;
        for (int z = disturbed_.z0; z <= disturbed_.z1; ++z) {
            for (int x = disturbed_.x0; x <= disturbed_.x1; ++x) {
                const auto i = index(x,z);
                auto& h = vertices_[i].position[1];
                h += std::clamp(rest_heights_[i] - h, -refill_pending_, refill_pending_);
                remains |= h != rest_heights_[i];
            }
        }
        update_normals(disturbed_);
        refill_pending_ = 0;
        if (!remains) disturbed_ = {};
    }

    [[nodiscard]] std::uint64_t revision() const noexcept { return revision_; }
    [[nodiscard]] std::span<const TerrainVertex> changed_vertices(std::uint64_t since, std::size_t& first) const noexcept {
        if (!enabled() || since == revision_) return {};
        std::size_t begin = 0, end = rows;
        while (begin < end && row_revision_[begin] <= since) ++begin;
        while (end > begin && row_revision_[end - 1] <= since) --end;
        first = begin * columns;
        return std::span{vertices_}.subspan(first, (end - begin) * columns);
    }

private:
    struct Rect {
        int x0 = columns, x1 = -1, z0 = rows, z1 = -1;
        bool empty() const noexcept { return x0 > x1; }
        void include(Rect r) noexcept {
            x0 = std::min(x0,r.x0); x1 = std::max(x1,r.x1);
            z0 = std::min(z0,r.z0); z1 = std::max(z1,r.z1);
        }
    };
    glm::vec2 grid(glm::vec2 p) const noexcept { return {(p.x-corner_.x)/spacing_.x, (corner_.y-p.y)/spacing_.y}; }
    static std::size_t index(int x, int z) noexcept {
        assert(x >= 0 && x < columns && z >= 0 && z < rows);
        return static_cast<std::size_t>(z) * columns + static_cast<std::size_t>(x);
    }
    float elevation(int x, int z) const noexcept { return vertices_[index(x,z)].position[1]; }
    void update_normals(Rect r) noexcept {
        ++revision_;
        for (int z = std::max(0,r.z0-1); z <= std::min(rows-1,r.z1+1); ++z) {
            row_revision_[z] = revision_;
            const int za = std::max(0,z-1), zb = std::min(rows-1,z+1);
            for (int x = std::max(0,r.x0-1); x <= std::min(columns-1,r.x1+1); ++x) {
                const int xa = std::max(0,x-1), xb = std::min(columns-1,x+1);
                const auto i = index(x,z);
                const auto n = glm::normalize(glm::vec3{(elevation(xa,z)-elevation(xb,z))/((xb-xa)*spacing_.x),
                    1.0F, (elevation(x,zb)-elevation(x,za))/((zb-za)*spacing_.y)});
                auto& v = vertices_[i];
                v.normal_x = static_cast<std::int16_t>(std::lround(n.x * 32767));
                // Reserve the low five bits of the Z normal for compaction in the shared SNORM vertex layout.
                const int nz = std::clamp(static_cast<int>(std::lround(n.z * 1023)), -1023, 1022);
                const float packed = std::clamp((rest_heights_[i] - v.position[1]) / 0.13F, 0.0F, 1.0F);
                v.normal_z = static_cast<std::int16_t>(nz * 32 + std::lround(packed * 31));
            }
        }
    }
    SnowSurfaceSettings settings_{};
    glm::vec2 corner_{}, spacing_{1.0F};
    std::vector<float> rest_heights_;
    std::vector<TerrainVertex> vertices_;
    std::array<std::uint64_t, rows> row_revision_{};
    std::uint64_t revision_ = 0;
    Rect disturbed_{};
    float refill_pending_ = 0;
};
} // namespace nane
