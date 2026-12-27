#pragma once
#include "asset_vfs.hpp"
#include <nlohmann/json.hpp>
namespace nane {
// A sequential view of typed rows and sparse component columns. The document
// never owns a JSON array of nodes in the prepared path.
struct PreparedRows {
    struct Node {
        std::string name,kind;
        std::uint32_t parent{UINT32_MAX};
        bool visible{},expanded{};
        std::array<double,3> translation{},rotation{},scale{};
        std::array<double,4> color{};
        nlohmann::json properties;
    };
    PreparedRows(const AssetVfs&,const ContentEntry&,nlohmann::json& globals);
    void next(Node& out);
    std::uint32_t count{};
private:
    struct Column {
        std::string key;
        std::size_t at{}, end{};
    };
    std::vector<Column> columns_;
    AssetBytes payload_;
    std::size_t at_{}, rows_end_{};
    std::uint32_t next_{};
};
AssetBytes compile_document(nlohmann::json document, ContentEntry& entry);
nlohmann::json restore_document(const AssetVfs& view, const ContentEntry& entry);
}
