#pragma once
#include "contact_properties.hpp"
#include <nlohmann/json.hpp>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace nane {

// A project-wide catalog or one model's customization. No process-global
// lookup/cache: two open projects and their lifetimes are independent.
class ProjectBindings {
public:
    using Json = nlohmann::json;

    // An absent file means no overrides. A failed read keeps the last good data.
    [[nodiscard]] bool load(const std::filesystem::path& assets, std::string_view model, std::string& error);
    // Reject lost updates if another editor changed this file since load.
    [[nodiscard]] bool save(const Json& candidate, std::string& error);
    // Read the source metadata even when no instance is loaded in the scene.
    struct ModelSlots {
        bool available{}, skinned{};
        std::vector<std::string> materials;
        std::vector<std::string> clips;
    };
    [[nodiscard]] ModelSlots model_slots() const;
    [[nodiscard]] const Json& document() const noexcept { return document_; }
    [[nodiscard]] const Json* slot(std::string_view id, std::string_view type = {}) const noexcept;
    [[nodiscard]] std::string_view text(std::string_view id, std::string_view type = {}) const noexcept;
    // Per-instance properties take precedence over schema defaults.
    [[nodiscard]] const Json* field(std::string_view component, std::string_view key,
                                    const Json* instance) const noexcept;
    // Unknown components and fields are preserved for native plugins and newer schema versions.
    [[nodiscard]] bool validate_instance(std::string_view component, const Json& instance, std::string& error) const;
    [[nodiscard]] static bool validate(const Json& data, bool model, std::string& error);
    [[nodiscard]] static std::filesystem::path file(std::string_view model);
    [[nodiscard]] static bool safe_path(std::string_view path) noexcept;
    [[nodiscard]] static bool accepts_asset(std::string_view type, std::string_view path) noexcept;
private:
    bool validate_model(const Json& candidate, std::string& error) const;
    std::filesystem::path root_;
    std::string model_;
    Json document_ = Json::object();
};

// When requested by the material editor, normalized is the editable field
// dictionary including any imported legacy entries.
[[nodiscard]] bool read_contact_properties(const nlohmann::json& material,
    ContactProperties& out, std::string& error, nlohmann::json* normalized = nullptr);

} // namespace nane
