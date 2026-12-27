#pragma once

#include "binary_store.hpp"
#include "store.hpp"
#include <stdexcept>

namespace nane::team {
// Only engine-linked hosts include this adapter. The Team DLL copies the
// callbacks and never retains a view across catalog generations.
inline CanvasStorage canvas_storage() noexcept {
    return {binary_store,
            [](const fs::path& assets, std::string_view name, std::size_t limit) -> std::optional<Json> {
                const auto view = binary_view(assets);
                if (!view) throw std::runtime_error("Cannot open the binary Canvas catalog.");
                const auto* entry = view->lookup(name);
                if (!entry) return std::nullopt;
                if (entry->kind != "meta") throw std::runtime_error("Unexpected Canvas asset type.");
                return Json::from_msgpack(view->read_all(*entry, limit));
            },
            store_document, erase_document};
}
} // namespace nane::team
