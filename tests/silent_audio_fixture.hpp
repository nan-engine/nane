#pragma once

#include <array>
#include <filesystem>
#include <fstream>

namespace nane::test {
inline bool write_silent_mp3(const std::filesystem::path& path) {
    // Twelve independent MPEG-1 Layer III frames at 128 kbit/s and 44100 Hz.
    // Empty side information encodes zero coefficients in both channels.
    constexpr std::array<unsigned char, 417> frame{0xff, 0xfb, 0x90, 0};
    std::ofstream file(path, std::ios::binary);
    for (int i = 0; i != 12; ++i)
        file.write(reinterpret_cast<const char*>(frame.data()), static_cast<std::streamsize>(frame.size()));
    file.close();
    return file.good();
}
} // namespace nane::test
