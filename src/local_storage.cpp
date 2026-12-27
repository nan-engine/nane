#include "local_storage.hpp"
#include "asset_vfs.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <memory>
#include <stdexcept>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace nane {
namespace fs = std::filesystem;
namespace {
#ifdef _WIN32
struct CloseFile { void operator()(void* file) const noexcept { CloseHandle(file); } };
using File = std::unique_ptr<void, CloseFile>;
File open_file(const fs::path& name, DWORD access, DWORD share, DWORD mode, DWORD flags) {
    const auto file = CreateFileW(name.c_str(), access, share, nullptr, mode, flags, nullptr);
    return File(file == INVALID_HANDLE_VALUE ? nullptr : file);
}
#endif

// Hold each ancestor against rename until the last I/O completes.
struct Guard {
#ifdef _WIN32
    std::vector<File> parents;
#endif
    Guard(const fs::path& path, bool create, bool probe = false) {
        if (!path.is_absolute() || !path.has_filename()) throw std::runtime_error("Invalid local path");
        auto base = path.root_path();
        for (const auto& component : path.parent_path().relative_path()) {
            if (component == "." || component == "..") throw std::runtime_error("Invalid local directory");
            base /= component;
            if (create) fs::create_directory(base);
#ifdef _WIN32
            auto file = open_file(base, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT);
            if (!file && probe && GetLastError() == ERROR_FILE_NOT_FOUND) return;
            BY_HANDLE_FILE_INFORMATION info{};
            if (!file || !GetFileInformationByHandle(file.get(), &info) ||
                (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY)
                throw std::runtime_error("Inaccessible or linked directory: " + base.string());
            parents.emplace_back(std::move(file));
#else
            if (probe && !fs::exists(base)) return;
            if (!fs::is_directory(fs::symlink_status(base))) throw std::runtime_error("Invalid directory");
#endif
        }
        check(path);
    }
    static void check(const fs::path& path) {
#ifdef _WIN32
        const DWORD attr = GetFileAttributesW(path.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES) {
            const auto code = GetLastError();
            if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return;
            throw std::system_error(code, std::system_category(), "Local file attributes");
        }
        if (attr & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))
            throw std::runtime_error("Refusing linked or non-file destination");
#else
        if (fs::is_symlink(fs::symlink_status(path))) throw std::runtime_error("Refusing link");
#endif
    }
};
}

bool canonical_asset_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > 32767 || name.back() == '/' ||
        name.find_first_of("\\:<>\"|?*") != name.npos) return false;
#ifdef _WIN32
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(), static_cast<int>(name.size()), nullptr, 0)) return false;
#endif
    while (!name.empty()) {
        const auto part = name.substr(0, name.find('/'));
        if (part.empty() || part.back() == ' ' || part.back() == '.' ||
            std::ranges::any_of(part, [](unsigned char ch) { return ch < 32; })) return false;
        auto stem = part.substr(0, part.find('.'));
        while (stem.ends_with(' ')) stem.remove_suffix(1);
        std::array<char, 8> upper{};
        if (stem.size() <= upper.size()) {
            std::ranges::transform(stem, upper.begin(), [](char c) {
                return c >= 'a' && c <= 'z' ? static_cast<char>(c - 32) : c;
            });
            const std::string_view token(upper.data(), stem.size());
            if (token == "CON" || token == "PRN" || token == "AUX" || token == "NUL" ||
                token == "CONIN$" || token == "CONOUT$") return false;
            if (token.starts_with("COM") || token.starts_with("LPT")) {
                const auto n = token.substr(3);
                if ((n.size() == 1 && n[0] >= '0' && n[0] <= '9') ||
                    n == "\xc2\xb9" || n == "\xc2\xb2" || n == "\xc2\xb3") return false;
            }
        }
        name.remove_prefix(std::min(name.size(), part.size()+1));
    }
    return true;
}

fs::path local_path(const fs::path& root, std::string_view rel, bool create, std::string& error) {
    try {
        if (!root.is_absolute() || !canonical_asset_name(rel)) throw std::runtime_error("Invalid project-relative name");
        auto path = root / fs::path(std::u8string(rel.begin(), rel.end()));
        Guard guard(path, create, !create);
        return path;
    } catch (const std::exception& e) { error = e.what(); return {}; }
}

fs::path save_path(const fs::path& root, std::string_view name, std::string& error) {
    if (name.starts_with("saves/")) name.remove_prefix(6);
    return local_path(root, "saved/profiles/default/saves/" + std::string(name), false, error);
}

fs::path readable_save(const fs::path& root, std::string_view name, std::string& error) {
    const auto path = save_path(root,name,error);
    if (path.empty()) return {};
    std::error_code ec;
    const auto status = fs::symlink_status(path,ec);
    if (status.type()!=fs::file_type::not_found || (ec && ec!=std::errc::no_such_file_or_directory)) return path;
    const auto relative=name.starts_with("saves/") ? std::string(name) : "saves/"+std::string(name);
    return local_path(root,"assets/"+relative,false,error);
}

SlotRevision::SlotRevision(fs::path file,std::span<const std::uint8_t> bytes,bool absent)
    :path(std::move(file)),size(bytes.size()),hash(asset_hash(bytes)),missing(absent) {}

bool atomic_local_write(const fs::path& path, std::span<const std::byte> bytes, bool backup, std::string& error,
                        SlotRevision* revision) {
    try {
        if (path.empty()) throw std::runtime_error("Missing local destination");
        const auto dest = fs::absolute(path);
        Guard guard(dest, true);
        auto previous = dest;
        previous += ".bak";
#ifdef _WIN32
        auto lock = dest;
        lock += ".writing";
        auto writer = open_file(lock, GENERIC_WRITE | DELETE, 0, CREATE_NEW,
                                FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE);
        if (!writer) throw std::runtime_error("Local destination is busy or read-only: " + dest.string());
        SlotRevision pending;
        if (revision) {
            if (revision->path == dest) {
                std::vector<std::uint8_t> current;
                if (revision->missing ? fs::exists(dest) :
                    (!read_local_file(dest,revision->size,current,error) || current.size()!=revision->size || asset_hash(current)!=revision->hash))
                    throw std::runtime_error("Save changed in another session. Reload before writing.");
            }
            pending=SlotRevision(dest,{reinterpret_cast<const std::uint8_t*>(bytes.data()),bytes.size()});
        }
        // Keep the temporary component short even when the original path approaches MAX_PATH.
        auto temp=dest.parent_path()/(L".n"+std::to_wstring(GetCurrentProcessId())+L"-"+
            std::to_wstring(GetCurrentThreadId())+L"-"+std::to_wstring(GetTickCount64())+L".tmp");
        auto output = open_file(temp, GENERIC_WRITE, 0, CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
        if (!output) {
            const auto code=GetLastError();
            throw std::runtime_error("Cannot create local transaction for "+content_name(dest)+
                                     ", Win32 error "+std::to_string(code));
        }
        try {
            while (!bytes.empty()) {
                const auto size = static_cast<DWORD>(std::min<std::size_t>(bytes.size(), 1U << 24));
                DWORD written{};
                if (!WriteFile(output.get(), bytes.data(), size, &written, nullptr) || written != size)
                    throw std::runtime_error("Incomplete local write");
                bytes = bytes.subspan(written);
            }
            if (!FlushFileBuffers(output.get())) throw std::runtime_error("Local flush failed");
            output.reset();
            Guard::check(dest);
            if (backup && fs::exists(dest)) {
                Guard::check(previous);
                if (!ReplaceFileW(dest.c_str(), temp.c_str(), previous.c_str(), 0, nullptr, nullptr))
                    throw std::runtime_error("Replace slot failed, Win32 error " + std::to_string(GetLastError()));
            } else if (!MoveFileExW(temp.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                throw std::runtime_error("Publish local file failed, Win32 error " + std::to_string(GetLastError()));
            }
            if (revision) *revision=std::move(pending);
        } catch (...) {
            output.reset();
            DeleteFileW(temp.c_str());
            throw;
        }
#else
        auto temp = dest;
        temp += ".tmp";
        std::ofstream out(temp, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        out.close();
        if (!out) throw std::runtime_error("Local write failed");
        if (backup && fs::exists(dest)) fs::copy_file(dest, previous, fs::copy_options::overwrite_existing);
        fs::rename(temp, dest);
#endif
        return true;
    } catch (const std::exception& e) { error = e.what(); return false; }
}

bool read_local_file(const fs::path& path, std::uintmax_t limit, std::vector<std::uint8_t>& bytes, std::string& error) {
    try {
        const auto dest = fs::absolute(path);
        Guard guard(dest, false);
#ifdef _WIN32
        auto file = open_file(dest, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT);
        BY_HANDLE_FILE_INFORMATION info{};
        LARGE_INTEGER len{};
        if (!file || !GetFileInformationByHandle(file.get(), &info) ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || !GetFileSizeEx(file.get(), &len) ||
            len.QuadPart < 0 || static_cast<std::uint64_t>(len.QuadPart) > limit)
            throw std::runtime_error("Invalid or oversized local file: " + path.string());
        bytes.resize(static_cast<std::size_t>(len.QuadPart));
        for (std::size_t pos = 0; pos < bytes.size();) {
            const auto size = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - pos, 1U << 24));
            DWORD got{};
            if (!ReadFile(file.get(), bytes.data()+pos, size, &got, nullptr) || got != size)
                throw std::runtime_error("Incomplete local read");
            pos += got;
        }
#else
        const auto size = fs::file_size(dest);
        if (size > limit) throw std::runtime_error("Oversized file");
        bytes.resize(size);
        std::ifstream in(dest, std::ios::binary);
        if (!in.read(reinterpret_cast<char*>(bytes.data()), size)) throw std::runtime_error("Incomplete local read");
#endif
        return true;
    } catch (const std::exception& e) { error = e.what(); return false; }
}
} // namespace nane
