#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace nane {

struct AudioEngineOptions;
class ProjectBindings;

// Construct once on the host before starting the device. The mixer only reads
// samples. Each rain layer advances independently, including at its seam.
struct WeatherRecordings {
    std::uint32_t rate{};
    std::array<std::vector<float>, 2> rain; // stereo
    std::vector<std::vector<float>> thunder; // mono

    [[nodiscard]] bool prepare(const AudioEngineOptions& options,
                               const ProjectBindings& bindings, std::string& error);
    [[nodiscard]] std::array<float, 2> read_loop(std::size_t layer, double& cursor,
                                                double step) const noexcept;
};

} // namespace nane
