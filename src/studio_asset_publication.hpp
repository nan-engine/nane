#pragma once

#include <filesystem>
#include <memory>
#include <span>
#include <string>

namespace nane {

// Cold authoring path. Model, voice, prefab and localization paths retain their
// project-relative names in the staging tree, so normal loaders can verify them.
class StudioAssetPublication final {
public:
    StudioAssetPublication() noexcept;
    ~StudioAssetPublication() noexcept;
    StudioAssetPublication(const StudioAssetPublication&) = delete;
    StudioAssetPublication& operator=(const StudioAssetPublication&) = delete;

    [[nodiscard]] bool begin(const std::filesystem::path& asset_root,
        const std::filesystem::path& package, std::string& error);
    // In binary Dev, only non-game sidecars (e.g. source archives) can be
    // committed locally. Stage the whole typed package under runtime_root().
    [[nodiscard]] bool begin_editable(const std::filesystem::path& asset_root,
        const std::filesystem::path& package, std::string previous, std::string& error);
    [[nodiscard]] const std::string& revision() const noexcept { return revision_; }
    [[nodiscard]] std::filesystem::path runtime_root() const {
        return runtime_ ? runtime_->staging_root() : std::filesystem::path{};
    }
    [[nodiscard]] const std::filesystem::path& staging_root() const noexcept { return staging_; }
    [[nodiscard]] bool binary() const noexcept { return binary_; }
    [[nodiscard]] bool commit(std::span<const std::filesystem::path> entries, std::string& error);
    [[nodiscard]] static bool valid_relative_path(const std::filesystem::path& path);

private:
#if defined(_WIN32)
    struct CloseLock { void operator()(void* handle) const noexcept; };
    std::unique_ptr<void, CloseLock> lock_;
#else
    struct LockFile; // flock()ed descriptor, defined in the source file.
    std::unique_ptr<LockFile> lock_;
#endif
    std::filesystem::path root_, private_root_, workspace_, staging_;
    bool discard_workspace_ = false;
    bool binary_ = false;
    std::unique_ptr<StudioAssetPublication> runtime_;
    std::string entry_, previous_, revision_;

    [[nodiscard]] bool rollback(std::span<const std::filesystem::path> entries, std::string& error);
};

} // namespace nane
