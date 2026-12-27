#pragma once
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace nane {
bool canonical_asset_name(std::string_view name) noexcept;
std::filesystem::path local_path(const std::filesystem::path& root, std::string_view relative,
                                 bool create_parents, std::string& error);
std::filesystem::path save_path(const std::filesystem::path& root, std::string_view name, std::string& error);
std::filesystem::path readable_save(const std::filesystem::path& root, std::string_view name, std::string& error);
struct SlotRevision {
    std::filesystem::path path;
    std::uint64_t size{},hash{};
    SlotRevision()=default;
    SlotRevision(std::filesystem::path,std::span<const std::uint8_t>,bool absent=false);
    bool missing{};
};
bool atomic_local_write(const std::filesystem::path& path, std::span<const std::byte> bytes,
                        bool backup, std::string& error, SlotRevision* revision = nullptr);
bool read_local_file(const std::filesystem::path& path, std::uintmax_t limit,
                     std::vector<std::uint8_t>& bytes, std::string& error);
} // namespace nane
