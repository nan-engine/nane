#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

namespace nane {

// Scenes own their token even while the project's GPU library is unavailable.
// Only the renderer converts a registered token to a push-constant index.
class ToneMapper {
public:
    static const ToneMapper reinhard;
    static const ToneMapper gt7;

    constexpr ToneMapper() noexcept = default;
    explicit constexpr ToneMapper(std::uint32_t legacy) noexcept
        : ToneMapper(legacy == 1 ? "reinhard" : legacy == 2 ? "gt7" : "") {}
    [[nodiscard]] constexpr bool operator==(const ToneMapper&) const noexcept = default;
    [[nodiscard]] constexpr std::string_view token() const noexcept { return name_.data(); }
    [[nodiscard]] constexpr bool project() const noexcept { return token().starts_with("project."); }

    [[nodiscard]] static constexpr std::optional<ToneMapper> parse(std::string_view name) noexcept {
        if (name == "reinhard" || name == "gt7") return ToneMapper(name);
        if (!name.starts_with("project.") || name.size() <= 8 || name.size() >= 64) return {};
        for (const char c : name.substr(8)) {
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return {};
        }
        return ToneMapper(name);
    }
private:
    std::array<char,64> name_{};
    explicit constexpr ToneMapper(std::string_view name) noexcept {
        for (std::size_t i = 0; i < name.size(); ++i) name_[i] = name[i];
    }
};

inline constexpr ToneMapper ToneMapper::reinhard{1U};
inline constexpr ToneMapper ToneMapper::gt7{2U};

[[nodiscard]] constexpr std::string_view to_token(const ToneMapper& value) noexcept {
    return value.token();
}

[[nodiscard]] constexpr std::optional<ToneMapper> parse_tone_mapper(std::string_view value) noexcept {
    return ToneMapper::parse(value);
}

} // namespace nane
