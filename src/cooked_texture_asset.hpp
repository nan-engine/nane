#pragma once

#include <array>
#include <bit>
#include <memory>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nane {

inline constexpr std::uint32_t cooked_texture_schema_version = 1U;

// Equal-probability samples of mip-zero alpha for coarse voxel coverage.
struct TextureAlphaDistribution {
    std::array<std::uint8_t, 32> quantiles{};
    TextureAlphaDistribution() noexcept { quantiles.fill(255); }
    [[nodiscard]] float coverage(float cutoff) const noexcept;
};

enum class CookedTextureSemantic : std::uint8_t {
    unspecified,
    base_color,
    normal,
    metallic,
    roughness,
    ambient_occlusion,
    emissive,
    data,
    metallic_roughness,
    displacement,
};

enum class CookedTextureColorSpace : std::uint8_t {
    unspecified,
    srgb,
    linear,
};

// The importer, editor, metadata reader and MCP all use the same channel names.
struct TextureUsage {
    CookedTextureSemantic semantic;
    const char* token;
    const char* label;
    [[nodiscard]] constexpr const char* color_space() const noexcept {
        if (semantic == CookedTextureSemantic::unspecified) return "unspecified";
        return semantic == CookedTextureSemantic::base_color || semantic == CookedTextureSemantic::emissive ?
               "srgb" : "linear";
    }
};
inline constexpr std::array texture_usages{
    TextureUsage{CookedTextureSemantic::base_color, "base_color", "Base color / landscape detail (sRGB)"},
    TextureUsage{CookedTextureSemantic::emissive, "emissive", "Emission (sRGB)"},
    TextureUsage{CookedTextureSemantic::normal, "normal", "Normal (linear)"},
    TextureUsage{CookedTextureSemantic::metallic_roughness, "metallic_roughness", "Metallic and roughness (linear)"},
    TextureUsage{CookedTextureSemantic::displacement, "displacement", "Displacement (linear)"},
    TextureUsage{CookedTextureSemantic::metallic, "metallic", "Metallic (linear)"},
    TextureUsage{CookedTextureSemantic::roughness, "roughness", "Roughness (linear)"},
    TextureUsage{CookedTextureSemantic::ambient_occlusion, "ambient_occlusion", "Ambient occlusion (linear)"},
    TextureUsage{CookedTextureSemantic::data, "data", "Other data (linear)"},
    TextureUsage{CookedTextureSemantic::unspecified, "unspecified", "Unspecified"}
};
[[nodiscard]] constexpr std::optional<CookedTextureSemantic> parse_texture_usage(std::string_view token) noexcept {
    for (const auto& item : texture_usages)
        if (token == item.token) return item.semantic;
    return std::nullopt;
}

enum class CookedTexturePixelFormat : std::uint8_t {
    rgba8_unorm,
    bc7_unorm,
    bc4_unorm,
    bc1_rgb, bc1_rgba, bc2, bc3, bc4_snorm, bc5, bc5_snorm, bc6h_ufloat, bc6h_sfloat,
};

[[nodiscard]] constexpr bool is_block_compressed_format(
    const CookedTexturePixelFormat format) noexcept {
    return format >= CookedTexturePixelFormat::bc7_unorm && format <= CookedTexturePixelFormat::bc6h_sfloat;
}

[[nodiscard]] constexpr std::uint32_t texture_block_byte_size(
    const CookedTexturePixelFormat format) noexcept {
    switch (format) {
        case CookedTexturePixelFormat::rgba8_unorm:
            return 4U;
        case CookedTexturePixelFormat::bc2:
        case CookedTexturePixelFormat::bc3:
        case CookedTexturePixelFormat::bc5:
        case CookedTexturePixelFormat::bc5_snorm:
        case CookedTexturePixelFormat::bc6h_ufloat:
        case CookedTexturePixelFormat::bc6h_sfloat:
        case CookedTexturePixelFormat::bc7_unorm:
            return 16U;
        case CookedTexturePixelFormat::bc1_rgb:
        case CookedTexturePixelFormat::bc1_rgba:
        case CookedTexturePixelFormat::bc4_snorm:
        case CookedTexturePixelFormat::bc4_unorm:
            return 8U;
    }
    return 0U;
}

struct CookedTextureAsset {
    std::filesystem::path metadata_relative_path{};
    std::filesystem::path source_relative_path{};
    std::string name{};
    CookedTextureSemantic semantic =
        CookedTextureSemantic::unspecified;
    CookedTextureColorSpace color_space =
        CookedTextureColorSpace::unspecified;
    CookedTexturePixelFormat pixel_format =
        CookedTexturePixelFormat::rgba8_unorm;
    std::uint32_t width = 0U;
    std::uint32_t height = 0U;
    std::uint32_t row_stride_bytes = 0U;
    std::uint32_t mip_levels = 1U;
    std::vector<std::size_t> mip_byte_offsets{};
    std::optional<std::array<float, 3U>> average_linear{};
    std::vector<std::uint8_t> pixels{};
    bool clamp_to_edge = false;
    // Baked mip ordinal represented by pixels[0]. Kept inside the previous tail padding.
    std::uint8_t first_mip{};
    // Packed linear data may use A as an independent scalar, not opacity.
    bool independent_channels{};

    [[nodiscard]] bool supports_pbr_detail() const noexcept {
        return independent_channels && !clamp_to_edge && semantic == CookedTextureSemantic::data &&
            color_space == CookedTextureColorSpace::linear &&
            (pixel_format == CookedTexturePixelFormat::rgba8_unorm ||
             (pixel_format == CookedTexturePixelFormat::bc7_unorm &&
              mip_levels == static_cast<std::uint32_t>(std::bit_width(width | height))));
    }
};

enum class CookedTextureLoadErrorCode : std::uint8_t {
    invalid_asset_root,
    invalid_path,
    symbolic_link,
    file_not_found,
    file_too_large,
    io_error,
    invalid_json,
    unsupported_schema,
    unsupported_format,
    limit_exceeded,
    decode_failed,
};

struct CookedTextureLoadError {
    CookedTextureLoadErrorCode code =
        CookedTextureLoadErrorCode::io_error;
    std::string message{};
    std::filesystem::path path{};
};

class CookedTextureLoadResult final {
public:
    explicit CookedTextureLoadResult(CookedTextureAsset asset)
        : asset_(std::move(asset)) {}
    explicit CookedTextureLoadResult(CookedTextureLoadError error)
        : error_(std::move(error)) {}

    [[nodiscard]] explicit operator bool() const noexcept {
        return asset_.has_value();
    }
    [[nodiscard]] CookedTextureAsset& value() & {
        return *asset_;
    }
    [[nodiscard]] const CookedTextureAsset& value() const& {
        return *asset_;
    }
    [[nodiscard]] CookedTextureAsset&& value() && {
        return std::move(*asset_);
    }
    [[nodiscard]] CookedTextureAsset* operator->() noexcept {
        return &value();
    }
    [[nodiscard]] const CookedTextureAsset* operator->() const noexcept {
        return &value();
    }
    [[nodiscard]] CookedTextureAsset& operator*() & {
        return value();
    }
    [[nodiscard]] const CookedTextureAsset& operator*() const& {
        return value();
    }
    [[nodiscard]] const CookedTextureLoadError& error() const& {
        return error_;
    }

private:
    std::optional<CookedTextureAsset> asset_{};
    CookedTextureLoadError error_{};
};

struct CookedTextureLoadOptions {
    std::uintmax_t maximum_metadata_bytes =
        1ULL * 1024ULL * 1024ULL;
    std::uintmax_t maximum_source_file_bytes =
        512ULL * 1024ULL * 1024ULL;
    std::uint64_t maximum_pixels = 67'108'864ULL;
    std::uint32_t maximum_dimension = 16'384U;
    std::uint64_t maximum_decoded_bytes =
        256ULL * 1024ULL * 1024ULL;
    // Includes the returned RGBA8 pixels and temporary decoder surfaces.
    std::uint64_t maximum_working_bytes =
        512ULL * 1024ULL * 1024ULL;
    std::size_t maximum_name_bytes = 255U;
    std::size_t maximum_reference_bytes = 4096U;
};

// Loads an imported .nanetexture.json and returns owned pixel or block data.
// JPEG/PNG data is decoded with pinned stb_image; OpenEXR is
// decoded through pinned OpenEXR, including DWA-compressed normal maps.
// Pre-cooked .nanetex containers supply BC7/BC4 blocks and mip levels directly.
// Every referenced path remains beneath asset_root and symbolic links are
// rejected.
[[nodiscard]] CookedTextureLoadResult load_cooked_texture_asset(
    const std::filesystem::path& asset_root,
    const std::filesystem::path& texture_metadata_relative_path,
    const CookedTextureLoadOptions& options = {});

class AssetVfs;
struct ContentEntry;
struct TextureMipSource {
    std::shared_ptr<AssetVfs> mount;
    const ContentEntry* source{}; // observer, immutable for the lifetime of mount
    const ContentEntry* metadata{}; // observer, same mount
    std::uint32_t width{},height{};
    std::size_t bytes{};
    static constexpr std::size_t limit=16U<<20;
};
[[nodiscard]] CookedTextureLoadResult load_cooked_texture_asset(
    const std::filesystem::path&, const std::filesystem::path&,const CookedTextureLoadOptions&,
    std::optional<TextureAlphaDistribution>& prepared_alpha, TextureMipSource* deferred=nullptr);

} // namespace nane
