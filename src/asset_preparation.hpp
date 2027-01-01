#pragma once
#include "cluster_lod.hpp"
#include "hierarchical_lod.hpp"
#include "mesh_shader_mode.hpp"
#include "packed_model_vertex.hpp"
#include "scene_visibility.hpp"
#include "shadow_coverage.hpp"
#include "cooked_texture_asset.hpp"
#include <array>
#include <atomic>
#include <condition_variable>
#include <glm/vec2.hpp>
#include <glm/vec3.hpp>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace nane {
inline constexpr std::size_t maximum_prepared_asset_bytes = 512ULL * 1024 * 1024;
struct PreparedTexture {
    std::string path, error;
    std::optional<CookedTextureAsset> texture;
    TextureMipSource deferred;
    glm::vec3 average_linear{1};
    TextureAlphaDistribution alpha_distribution{};
    std::vector<std::uint8_t> mip_chain_rgba{};
    std::vector<std::size_t> mip_byte_offsets{};
};
struct MeshletRange {
    std::uint32_t first_word = 0;
    std::uint32_t count = 0;
};
using MeshletLods = std::array<MeshletRange, model_lod_count>;
struct PreparedMeshlets {
    std::vector<std::uint32_t> words;
    std::vector<MeshletLods> submeshes;
    bool terrain = false;
};
[[nodiscard]] PreparedMeshlets prepare_meshlets(const CookedModelAsset& model, MeshShaderMode mode,
                                               std::size_t byte_budget);
struct PreparedModel {
    unsigned entry_lod{};
    std::filesystem::path root;
    std::string path, error;
    std::optional<CookedModelAsset> model;
    std::vector<PreparedTexture> textures;
    ClusterLodForest clusters;
    PreparedMeshlets meshlets;
    std::size_t upload_bytes = 0;
    std::vector<std::uint8_t> morphs{};
    std::vector<std::uint32_t> fiber_indices{};
    std::uint32_t fiber_first_index{};
    bool index_lods{};
};
// CPU-only results keyed by source section, including optional proxy
// sections. Only the submission owner decides which sections are published.
struct PreparedJointBounds {
    std::uint32_t joint{};
    Bounds bounds{};
};
struct ModelDrawOptions {
    ModelVertexFormat vertices = ModelVertexFormat::float32;
    bool spot_shadows{}, skin_shadow_lod{}, hlod{}, compact_depth{};
    [[nodiscard]] bool skin_shadow(const PreparedModel& source) const noexcept;
    [[nodiscard]] std::size_t shadow_index_limit(const PreparedModel& source) const noexcept;
};
struct PreparedSection {
    HlodShape hlod;
    glm::vec4 uv_bounds{}, lod_sphere{};
    std::array<std::uint32_t, model_lod_count> vertex_end{};
    std::optional<Bounds> geometry_bounds;
    std::vector<PreparedJointBounds> joint_bounds;
    ShadowIndexRange shadow{};
    bool closed_shadow_shell{};
};
// Rigid streams start with tightly packed XYZ. Pose indices instead address
// the existing skin pool. Both mirror original firstIndex/count for every LOD.
struct PreparedDepthGeometry {
    static constexpr std::size_t stride = 3 * sizeof(float);
    std::uint32_t positions{}, referenced{}, pose_vertices{};
    std::vector<std::uint32_t> words;
    [[nodiscard]] bool narrow() const noexcept { return (pose_vertices ? pose_vertices : positions) <= 65536U; }
    [[nodiscard]] std::size_t vertex_words() const noexcept { return pose_vertices ? 0 : 3ULL * positions; }
    [[nodiscard]] std::size_t index_words(std::size_t count) const noexcept {
        return narrow() ? ((count+5) / 6) * 3 : count;
    }
    [[nodiscard]] std::size_t bytes() const noexcept { return words.size() * sizeof(std::uint32_t); }
    void fit(std::size_t available) noexcept {
        if (bytes() > available) *this = {};
    }
};
struct PreparedDrawData {
    PreparedDepthGeometry depth;
    glm::vec3 minimum{}, maximum{};
    std::vector<PackedModelVertex> packed;
    std::vector<PreparedSection> sections;
    std::vector<std::uint32_t> shadow_indices;
    // Preserve only complete ranges. Camera geometry is unaffected.
    void fit_shadow_indices(const CookedModelAsset& model, std::size_t limit);
    [[nodiscard]] std::size_t shadow_bytes() const noexcept {
        return shadow_indices.size() * sizeof(std::uint32_t);
    }
    [[nodiscard]] std::size_t storage_bytes() const noexcept;
};
struct PreparedModelUpload {
    PreparedModel source;
    PreparedDrawData draws;
};
[[nodiscard]] PreparedDrawData prepare_model_draw_data(const PreparedModel& source, ModelDrawOptions options);

// Resident paths are an owned snapshot at the queue boundary.
[[nodiscard]] PreparedModel prepare_model_asset(std::filesystem::path root, std::string path,
    std::span<const std::string> resident_textures = {}, bool clustered = false, MeshShaderMode mesh_shaders = MeshShaderMode::off, unsigned requested_lod = 0);

struct BatchPreparedAssets {
    std::vector<PreparedTexture> shared_textures{};
    std::vector<PreparedModel> models{};
};

// Prepares a batch of models for cold scene loading using the shared Windows
// worker pool (running inline on the caller when model_paths.size() == 1).
// Each shared texture is decoded at most once per batch.
[[nodiscard]] BatchPreparedAssets prepare_model_assets_batch(
    const std::filesystem::path& root,
    std::span<const std::string> model_paths,
    std::span<const std::string> resident_textures = {}, bool clustered = false, MeshShaderMode mesh_shaders = MeshShaderMode::off);

// Precomputes CPU RGBA8 mipmap levels into `entry.mip_chain_rgba` and
// `entry.mip_byte_offsets` when `base` has partial/cutout alpha (leaving fully
// opaque textures with alpha == 255 everywhere fast/untouched). sRGB textures
// average RGB in linear light; when 0 < alpha_cutoff <= 1, alpha values are
// scaled per mip level to preserve cutout coverage across mid and far mips.
void build_texture_mip_chain(
    const CookedTextureAsset &base,
    float alpha_cutoff,
    PreparedTexture &entry,
    std::size_t &in_out_upload_bytes);

// The submission owner supplies one snapshot for a whole request list.
// The worker delivers a FIFO prefix as soon as it is ready. Both decoded
// data and additional draw data apply backpressure to the producer.
class AssetPreparation final {
  public:
    struct Source {
        std::filesystem::path root;
        std::string path;
        unsigned requested_lod{};
    };
    AssetPreparation() = default;
    ~AssetPreparation() noexcept { stop(); }
    AssetPreparation(const AssetPreparation &) = delete;
    AssetPreparation &operator=(const AssetPreparation &) = delete;
    AssetPreparation(AssetPreparation &&) = delete;
    AssetPreparation &operator=(AssetPreparation &&) = delete;

    void start();
    void stop() noexcept;
    [[nodiscard]] bool accepting() const noexcept { return accepting_.load(std::memory_order_acquire); }
    [[nodiscard]] bool request(std::vector<Source> sources, std::vector<std::string> resident_textures = {},
                               bool clustered = false, MeshShaderMode mesh_shaders = MeshShaderMode::off,
                               ModelDrawOptions draw_options = {});
    [[nodiscard]] std::vector<PreparedModelUpload> poll();
    // The owner samples this at publication, excluding the in-progress model.
    [[nodiscard]] std::size_t high_water_bytes() const noexcept { return high_water_bytes_; }

  private:
    struct Request {
        std::vector<Source> sources;
        std::vector<std::string> resident_textures;
        bool clustered = false;
        MeshShaderMode mesh_shaders = MeshShaderMode::off;
        ModelDrawOptions draw_options{};
    };
    std::mutex mutex_;
    std::condition_variable wake_;
    std::optional<Request> next_;
    std::vector<PreparedModelUpload> results_;
    std::atomic<bool> ready_{false}, accepting_{false};
    std::size_t ready_bytes_ = 0, high_water_bytes_ = 0;
    bool stopping_ = false;
    std::jthread worker_;
};
} // namespace nane
