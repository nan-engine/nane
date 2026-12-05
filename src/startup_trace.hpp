#pragma once

#include <SDL3/SDL_stdinc.h>

#include <chrono>
#include <cstdio>
#include <string_view>

namespace nane {
// Call at process entry before constructing the host, then at coarse loading
// boundaries only. Stderr stays separate from the MCP protocol on stdout.
inline void trace_startup(const char* phase) noexcept {
    using Clock = std::chrono::steady_clock;
    static const bool enabled = [] {
        const char* value = SDL_getenv("NANE_PROFILE_STARTUP");
        return value && std::string_view(value) == "1";
    }();
    if (!enabled) return;
    static const auto start = Clock::now();
    const double elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    std::fprintf(stderr, "startup %8.2f ms  %s\n", elapsed, phase);
}
} // namespace nane
