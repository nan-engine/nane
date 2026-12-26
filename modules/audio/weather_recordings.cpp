#include "weather_recordings.hpp"
#include "audio_engine.hpp"
#include "project_bindings.hpp"
#include "thunder_recordings.hpp"

#include <algorithm>
#include <cmath>
#include <span>
#include <string_view>
#include <utility>

namespace nane {

bool WeatherRecordings::prepare(const AudioEngineOptions& options,
                                const ProjectBindings& bindings, std::string& error) {
    rate = std::min(options.sample_rate, thunder_recording_rate);
    const auto& slots = options.weather_recordings;
    // Separate budget from the evictable voice cache. Loop storage and thunder
    // takes remain pinned while the device owns the callback.
    std::size_t remaining = (std::size_t{64} * 1024 * 1024) / sizeof(float);
    const auto decode = [&](std::string_view id, std::size_t channels, std::vector<float>& out) {
        const auto path = bindings.text(id, "audio");
        CookedAudioAsset clip;
        if (path.empty() || path.ends_with(".nanecue.json")) {
            error = "Weather recording '" + std::string(id) + "' requires one audio clip.";
            return false;
        }
        if (!load_cooked_audio_asset(options.asset_root, path, clip, error, rate)) {
            error = "Weather recording '" + std::string(id) + "': " + error;
            return false;
        }
        if (!clip.frame_count || clip.frame_count > remaining / channels) {
            error = "Empty recording or weather bank exceeds 64 MiB at '" + std::string(id) + "'.";
            return false;
        }
        const auto frames = static_cast<std::size_t>(clip.frame_count);
        remaining -= frames * channels;
        if (channels == clip.channels) {
            out = std::move(clip.samples);
        } else if (channels == 1) {
            out.resize(frames);
            for (std::size_t i = 0; i < frames; ++i)
                out[i] = .5F * (clip.samples[2*i] + clip.samples[2*i+1]);
        } else {
            out.resize(2*frames);
            for (std::size_t i = 0; i < frames; ++i)
                out[2*i] = out[2*i+1] = clip.samples[i];
        }
        return true;
    };

    const std::array<std::string_view, 2> layers{slots.light_rain, slots.heavy_rain};
    std::vector<float> defaults;
    const auto samples = rain_loop_seconds * 2 * rate;
    for (std::size_t i = 0; i < rain.size(); ++i) {
        if (!layers[i].empty() && bindings.slot(layers[i])) {
            if (!decode(layers[i], 2, rain[i])) return false;
            continue;
        }
        if (defaults.empty()) {
            defaults.resize(samples * rain.size());
            if (!read_embedded_audio(embedded_rain_recordings(), rate, 2, defaults)) {
                error = "Unable to decode the built-in rain recordings.";
                return false;
            }
        }
        if (samples > remaining) {
            error = "Weather recordings exceed 64 MiB.";
            return false;
        }
        remaining -= samples;
        const auto loop = std::span{defaults}.subspan(i * samples, samples);
        rain[i].assign(loop.begin(), loop.end());
    }

    if (!slots.thunder_prefix.empty() && bindings.document().contains("slots")) {
        for (const auto& [id, unused] : bindings.document().at("slots").items()) {
            if (id.starts_with(slots.thunder_prefix) && id.size() > slots.thunder_prefix.size() &&
                !decode(id, 1, thunder.emplace_back())) return false;
        }
    }
    if (!thunder.empty()) return true;
    const auto take = thunder_take_seconds * rate;
    if (take * thunder_take_count > remaining) {
        error = "Weather recordings exceed 64 MiB.";
        return false;
    }
    defaults.resize(take * thunder_take_count);
    if (!read_embedded_mono_audio(embedded_thunder_recordings(), rate, defaults)) {
        error = "Unable to decode the built-in thunder recordings.";
        return false;
    }
    for (std::size_t i = 0; i < thunder_take_count; ++i) {
        const auto pcm = std::span{defaults}.subspan(i * take, take);
        thunder.emplace_back(pcm.begin(), pcm.end());
    }
    return true;
}

std::array<float, 2> WeatherRecordings::read_loop(std::size_t layer, double& cursor,
                                                  double step) const noexcept {
    const auto& pcm = rain[layer];
    const auto frames = pcm.size() / 2;
    const auto a = static_cast<std::size_t>(cursor);
    const auto b = a + 1 < frames ? a + 1 : 0;
    const float fraction = static_cast<float>(cursor - static_cast<double>(a));
    cursor += step; // Source rate never exceeds the mixer rate.
    if (cursor >= static_cast<double>(frames)) cursor -= static_cast<double>(frames);
    return {std::lerp(pcm[2*a], pcm[2*b], fraction),
            std::lerp(pcm[2*a+1], pcm[2*b+1], fraction)};
}

} // namespace nane
