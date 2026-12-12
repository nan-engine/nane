#pragma once
#include "project_plugins.hpp"

namespace nane::plugins {
struct Context {
    fs::path root;
    fs::path bin;
    std::optional<Json> reviewed{};
};

fs::path registry_path();
Json manage(const Context& context, const Json& request);
Json tool_schema();
} // namespace nane::plugins
