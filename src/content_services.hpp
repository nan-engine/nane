#pragma once
#include "nane_services.h"
#include <array>
#include <filesystem>
#include <memory>

namespace nane {
class AudioEngine;
class ContentServices {
public:
    ContentServices(const std::filesystem::path& root,AudioEngine* audio);
    ~ContentServices();
    void refresh();
    void begin_startup_sharing();
    void finish_startup_sharing();
    void attach_audio(AudioEngine*);
    ContentServices(const ContentServices&)=delete;
    ContentServices& operator=(const ContentServices&)=delete;
    std::array<NaneService,2> tables{};
private:
    struct State;
    std::unique_ptr<State> state_;
};
}
