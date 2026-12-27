#pragma once
#include "project_bindings.hpp"
#include "scene_uuid.hpp"
#include "nane_editor_panels.h"

#include <array>
#include <map>
#include <vector>

namespace nane {
class AudioEngine;
class Renderer;
struct AssetEntry;
struct SceneNode;
struct AudioSourceComponent;

class BindingEditor final {
    using Json = nlohmann::json;
    struct Schema {
        Json spec;
        std::vector<NanePropertyV1> fields;
        std::vector<std::vector<const char*>> choices;
        std::string defaults;
        NaneEditorComponentV1 table{};
        explicit Schema(const Json& descriptor);
        Schema(const Schema&) = delete;
        Schema& operator=(const Schema&) = delete;
    };
    std::map<std::string, Schema> schemas_;
    struct Page {
        ProjectBindings saved;
        Json draft;
        std::array<char,128> filter{}, name{};
        int kind{}, channel{}, index{};
        std::size_t first{};
        bool dirty{}, ready{};
        std::string target, status;
        ProjectBindings::ModelSlots metadata;
    };
    Page project_, model_;
    bool model_open_{}, focus_model_{};
    std::filesystem::path root_;
    std::array<char,128> component_name_{}, field_name_{};
    int field_kind_ = 8;
    std::array<char,128> contact_name_{};
    int contact_kind_{};
    void edit_schemas(const AssetEntry* selection);

    bool load(Page& page, std::string_view model);
    void register_schemas();

public:
    bool choose_audio(AudioSourceComponent& source) const;
    bool choose_shader(std::string& selected, float& parameter) const;
    bool draw_contacts(Json& entries, const AssetEntry* selection);
    void open(const std::filesystem::path& root);
    bool open_model(std::string_view model, std::string& error, bool focus = true);
    std::string_view open_model_path() const noexcept {
        return model_open_ ? std::string_view(model_.target) : std::string_view{};
    }
    bool model_window(Renderer& renderer, AudioEngine* audio, const AssetEntry* selection, bool editable);
    // MCP and Inspector share the saved catalog, validation and dirty-page ownership.
    bool access(std::string_view model, const Json& request, bool reload,
                Json& result, std::string& error);
    bool validate_component(const SceneNode& node, std::string_view key,
                            const Json& fields, std::string& error) const;
    void register_types(const SceneNode& node,
        std::map<std::string,const NaneEditorComponentV1*,std::less<>>& types) const;
    // True when saved or explicitly reloaded data should be applied to the scene.
    bool draw(Renderer& renderer, AudioEngine* audio, const AssetEntry* selection,
              std::string_view model, SceneUuid selected = {});
};
} // namespace nane
