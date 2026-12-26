#pragma once

#include <nlohmann/json_fwd.hpp>
#include <string>
#include <string_view>

namespace nane {
// Use the same schema for project catalog validation, the Inspector and Play.
[[nodiscard]] bool validate_gameplay_defaults(const nlohmann::json& slots, std::string& error);
[[nodiscard]] bool add_gameplay_defaults(nlohmann::json& slots, std::string_view prefix);
} // namespace nane
