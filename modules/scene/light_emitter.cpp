#include "light_emitter.hpp"

#include <nlohmann/json.hpp>
#include <type_traits>

namespace nane {
bool read_light_emitter(const nlohmann::json& data, LightEmitter& out) {
    if (!data.is_object()) return false;
    LightEmitter e;
    const auto read = [&](const char* key, auto& value, float lo, float hi) {
        const auto it = data.find(key);
        if (it == data.end()) return true;
        using T = std::remove_reference_t<decltype(value)>;
        if (!(std::is_integral_v<T> ? it->is_number_integer() : it->is_number()) ||
            !std::isfinite(it->get<double>()) || *it < lo || *it > hi) return false;
        value = it->get<T>();
        return true;
    };
    unsigned shape = 0;
    if (!read("initial_gain", e.initial_gain, 0.F, 1.F) ||
        !read("profile", e.profile, 0.F, float(GpuPunctualLight::max_profile)) ||
        !read("shape", shape, 0, 4) || !read("width", e.width, .001F, 1000) ||
        !read("shadow_near", e.shadow_near, 0.F, 500.F) || !read("density", e.density, 0.F, .25F) ||
        !read("height", e.height, .001F, 1000) || !read("columns", e.columns, 1, maximum_local_lights) ||
        !read("rows", e.rows, 1, maximum_local_lights)) return false;
    e.shape = static_cast<LightEmitter::Shape>(shape);
    if (!e.valid()) return false;
    out = e;
    return true;
}
} // namespace nane
