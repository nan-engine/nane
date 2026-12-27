#pragma once
#include "frame_plugin.hpp"
#include "nane_services.h"
#include <filesystem>
#include <memory>
#include <string>

namespace nane {
class ProjectPluginHost final {
public:
    ProjectPluginHost() noexcept;
    ~ProjectPluginHost() noexcept;
    ProjectPluginHost(const ProjectPluginHost&) = delete;
    ProjectPluginHost& operator=(const ProjectPluginHost&) = delete;
    void load(const std::filesystem::path& root, FramePluginServices& services, bool editor);
    void load(const std::filesystem::path& root, FramePluginServices& services, bool editor,
              std::unique_ptr<class ContentServices> content);
    [[nodiscard]] NaneServices services() const noexcept;
    [[nodiscard]] bool reload_bindings(std::string& error);
    void update(float seconds, ComponentPhase phase = ComponentPhase::play);
    void render(const PluginFrame& frame) const noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace nane
