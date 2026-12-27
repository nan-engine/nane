#include "asset_vfs.hpp"
#include "cooked_audio_asset.hpp"
#include "native_asset_path.hpp"

#include "scene_components.hpp"

#define STB_VORBIS_HEADER_ONLY
#include <extras/stb_vorbis.c>
#define MA_NO_ENGINE
#define MA_NO_NODE_GRAPH
#define MA_NO_GENERATION
#define MA_NO_ENCODING
#include <miniaudio.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <system_error>
#include <utility>

namespace nane {
namespace {

using Json = nlohmann::json;

// The wire format is little-endian IEEE float32 with interleaved channels.
// It contains no allocator, decoder or process-specific state.
constexpr std::array<char, 8> pcm_magic{'N','A','N','E','P','C','M','1'};
struct PcmHeader {
    std::array<char, 8> magic = pcm_magic;
    std::uint32_t sample_rate = default_audio_sample_rate;
    std::uint32_t channels{};
    std::uint64_t frames{};
    std::uint64_t reserved{};
};
static_assert(sizeof(PcmHeader) == 32 && std::endian::native == std::endian::little);
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);

bool has_pcm_magic(std::span<const std::uint8_t> bytes) noexcept {
    return bytes.size() >= pcm_magic.size() &&
        std::memcmp(bytes.data(), pcm_magic.data(), pcm_magic.size()) == 0;
}

bool valid_pcm(std::span<const std::uint8_t> bytes,std::uint64_t size,PcmHeader& header) noexcept {
    if (bytes.size() >= sizeof(header) && size >= bytes.size() && size <= maximum_audio_source_bytes) {
        std::memcpy(&header, bytes.data(), sizeof(header));
        const auto payload = size - sizeof(header);
        if (header.magic == pcm_magic && header.reserved == 0 &&
            header.sample_rate == default_audio_sample_rate &&
            (header.channels == 1 || header.channels == 2) && header.frames != 0 &&
            payload % (header.channels * sizeof(float)) == 0 &&
            header.frames == payload / (header.channels * sizeof(float))) return true;
    }
    return false;
}
bool parse_pcm(std::span<const std::uint8_t> bytes, std::uint64_t size,
               PcmHeader& header, std::string& error) {
    if (valid_pcm(bytes,size,header)) return true;
    error = "Invalid prepared PCM clip header or frame count.";
    return false;
}

AudioSourceFormatInfo pcm_info(const PcmHeader& header) noexcept {
    const auto duration = static_cast<double>(header.frames) / header.sample_rate;
    return {header.sample_rate, header.channels, header.frames, duration,
            duration >= 10.0 || header.frames * header.channels * sizeof(float) >= 2U * 1024U * 1024U};
}

// Read the first complete block once. A separate 32-byte probe would fetch
// that same block twice for validation on unpinned content.
AssetBytes first_clip_block(const AssetVfs& mount, const ContentEntry& entry) {
    if (entry.blocks.empty() || entry.blocks.front().size > entry.size ||
        entry.blocks.front().size < std::min<std::uint64_t>(entry.size, sizeof(PcmHeader)))
        throw std::runtime_error("Invalid audio clip block layout.");
    AssetBytes bytes(entry.blocks.front().size);
    mount.read_range(entry, 0, bytes);
    return bytes;
}

[[nodiscard]] std::filesystem::path path_from_utf8(
    const std::string_view text) {
    std::u8string encoded(text.size(), u8'\0');
    std::transform(
        text.begin(),
        text.end(),
        encoded.begin(),
        [](const char byte) {
            return static_cast<char8_t>(static_cast<unsigned char>(byte));
        });
    return std::filesystem::path(encoded);
}

[[nodiscard]] bool path_escapes_root(const std::filesystem::path& relative) {
    if (relative.is_absolute()) {
        return true;
    }
    for (const auto& component : relative.lexically_normal()) {
        if (component == "..") {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool verify_no_symlinks_within_root(
    const std::filesystem::path& canonical_root,
    const std::filesystem::path& relative,
    std::filesystem::path& out_resolved,
    std::string& error) {
    if (path_escapes_root(relative)) {
        error = "Audio asset path escapes the asset root.";
        return false;
    }
    std::error_code fs_err;
    std::filesystem::path walk = canonical_root;
    for (const auto& part : relative.lexically_normal()) {
        if (part == ".") {
            continue;
        }
        walk /= part;
        const auto status = std::filesystem::symlink_status(walk, fs_err);
        if (fs_err) {
            error = "Audio asset file does not exist or is inaccessible.";
            return false;
        }
        if (std::filesystem::is_symlink(status)) {
            error = "Symbolic links inside asset root are not followed.";
            return false;
        }
    }
    out_resolved = weakly_canonical_asset_path(walk, fs_err);
    if (fs_err ||
        !std::filesystem::is_regular_file(out_resolved, fs_err) ||
        fs_err) {
        error = "Audio asset does not resolve to a regular file.";
        return false;
    }
    const std::filesystem::path rel_check =
        std::filesystem::relative(out_resolved, canonical_root, fs_err);
    if (fs_err || path_escapes_root(rel_check)) {
        error = "Audio asset resolves outside the asset root.";
        return false;
    }
    return true;
}

[[nodiscard]] ma_result init_decoder_from_path(
    const std::filesystem::path& file_path,
    const ma_decoder_config* const config,
    ma_decoder* const decoder) noexcept {
#if defined(_WIN32)
    return ma_decoder_init_file_w(file_path.c_str(), config, decoder);
#else
    const std::string narrow = file_path.string();
    return ma_decoder_init_file(narrow.c_str(), config, decoder);
#endif
}

class ScopedMaDecoder final {
public:
    ScopedMaDecoder() = default;
    ~ScopedMaDecoder() noexcept { reset(); }

    ScopedMaDecoder(const ScopedMaDecoder&) = delete;
    ScopedMaDecoder& operator=(const ScopedMaDecoder&) = delete;

    [[nodiscard]] bool open(
        const std::filesystem::path& path,
        const ma_decoder_config* const config) noexcept {
        reset();
        if (init_decoder_from_path(path, config, &decoder_) != MA_SUCCESS) {
            return false;
        }
        initialized_ = true;
        return true;
    }

    [[nodiscard]] bool open(std::span<const unsigned char> bytes, const ma_decoder_config& config) noexcept {
        reset();
        initialized_ = ma_decoder_init_memory(bytes.data(), bytes.size(), &config, &decoder_) == MA_SUCCESS;
        return initialized_;
    }

    void reset() noexcept {
        if (initialized_) {
            ma_decoder_uninit(&decoder_);
            initialized_ = false;
        }
    }

    [[nodiscard]] ma_decoder* get() noexcept { return &decoder_; }

private:
    ma_decoder decoder_{};
    bool initialized_ = false;
};

} // namespace

bool read_embedded_mono_audio(std::span<const unsigned char> bytes, std::uint32_t rate,
                              std::span<float> output) noexcept {
    return read_embedded_audio(bytes, rate, 1, output);
}

bool read_embedded_audio(std::span<const unsigned char> bytes, std::uint32_t rate,
                         std::uint32_t channels, std::span<float> output) noexcept {
    if ((channels != 1 && channels != 2) || output.size() % channels != 0) return false;
    const auto frames = output.size() / channels;
    if (has_pcm_magic(bytes)) {
        PcmHeader header;
        if (!valid_pcm(bytes,bytes.size(),header) || rate!=header.sample_rate ||
            channels!=header.channels || frames>header.frames) return false;
        if (!output.empty()) std::memcpy(output.data(),bytes.data()+sizeof(header),output.size_bytes());
        return true;
    }
    const auto config = ma_decoder_config_init(ma_format_f32, channels, rate);
    ScopedMaDecoder decoder;
    if (!decoder.open(bytes, config)) return false;
    ma_uint64 read = 0;
    return ma_decoder_read_pcm_frames(decoder.get(), output.data(), frames, &read) == MA_SUCCESS &&
           read == frames;
}

bool prepare_wav_clip(AssetBytes& data, AudioSourceFormatInfo& info, std::string& error) {
    info = {};
    error.clear();
    PcmHeader header;
    if (has_pcm_magic(data)) {
        if (!parse_pcm(data, data.size(), header, error)) return false;
        info = pcm_info(header);
        return true;
    }
    if (data.empty() || data.size() > maximum_audio_source_bytes) {
        error = "WAV source is empty or exceeds 512 MiB.";
        return false;
    }
    auto config = ma_decoder_config_init(ma_format_f32, 0, 0);
    config.encodingFormat = ma_encoding_format_wav;
    ScopedMaDecoder decoder;
    if (!decoder.open(data, config) || decoder.get()->outputChannels == 0 ||
        decoder.get()->outputChannels > 8 || decoder.get()->outputSampleRate < 4000 ||
        decoder.get()->outputSampleRate > 384000) {
        error = "Invalid or unsupported WAV source.";
        return false;
    }
    header.channels = decoder.get()->outputChannels == 1 ? 1U : 2U;
    if (decoder.get()->outputChannels != header.channels ||
        decoder.get()->outputSampleRate != header.sample_rate) {
        config.channels = header.channels;
        config.sampleRate = header.sample_rate;
        if (!decoder.open(data, config)) {
            error = "Unable to configure WAV conversion.";
            return false;
        }
    }
    const auto stride = header.channels * sizeof(float);
    const auto max_frames = (maximum_audio_source_bytes - sizeof(header)) / stride;
    ma_uint64 estimate{};
    if (ma_decoder_get_length_in_pcm_frames(decoder.get(), &estimate) != MA_SUCCESS ||
        !estimate || estimate > max_frames) {
        error = "Invalid WAV length or prepared PCM exceeds 512 MiB.";
        return false;
    }
    AssetBytes prepared;
    prepared.reserve(sizeof(header) + estimate * stride);
    prepared.resize(sizeof(header));
    std::array<float, 4096 * 2> buffer{};
    for (;;) {
        ma_uint64 frames{};
        const auto status = ma_decoder_read_pcm_frames(decoder.get(), buffer.data(), 4096, &frames);
        if ((status != MA_SUCCESS && status != MA_AT_END) || frames > max_frames - header.frames ||
            frames > 4096 || !std::all_of(buffer.begin(), buffer.begin() + frames * header.channels,
                                           [](float v) { return std::isfinite(v); })) {
            error = "Invalid WAV samples or prepared PCM exceeds 512 MiB.";
            return false;
        }
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(buffer.data());
        prepared.insert(prepared.end(), bytes, bytes + frames * stride);
        header.frames += frames;
        if (frames == 0 || status == MA_AT_END) break;
    }
    if (!header.frames || header.frames + 1 < estimate) {
        error = "Truncated WAV payload.";
        return false;
    }
    decoder.reset();
    std::memcpy(prepared.data(), &header, sizeof(header));
    data.swap(prepared);
    info = pcm_info(header);
    return true;
}

bool inspect_audio_source_file(
    const std::filesystem::path& source_file,
    AudioSourceFormatInfo& out_info,
    std::string& error) {
    error.clear();
    out_info = {};
    std::error_code fs_err;
    if (!std::filesystem::is_regular_file(source_file, fs_err) || fs_err) {
        error = "Audio source file does not exist.";
        return false;
    }
    const std::uintmax_t file_bytes =
        std::filesystem::file_size(source_file, fs_err);
    if (fs_err || file_bytes == 0U || file_bytes > maximum_audio_source_bytes) {
        error = "Audio source file is empty or exceeds the 512 MiB limit.";
        return false;
    }

    ma_decoder_config cfg = ma_decoder_config_init(ma_format_f32, 0U, 0U);
    ScopedMaDecoder decoder;
    if (!decoder.open(source_file, &cfg)) {
        error = "Audio file header or stream is invalid or unsupported.";
        return false;
    }
    const std::uint32_t sample_rate = decoder.get()->outputSampleRate;
    const std::uint32_t channels = decoder.get()->outputChannels;
    if (sample_rate < 4'000U || sample_rate > 384'000U ||
        channels == 0U || channels > 8U) {
        error = "Audio sample rate or channel count is outside supported bounds.";
        return false;
    }

    ma_uint64 length_frames = 0U;
    if (ma_decoder_get_length_in_pcm_frames(decoder.get(), &length_frames) !=
            MA_SUCCESS ||
        length_frames == 0U) {
        // Some Ogg streams compute exact frame count by scanning packets; read
        // bounded chunks if header length was 0.
        std::array<float, 4096U> scratch{};
        const std::size_t chunk_frames = scratch.size() / channels;
        std::uint64_t counted = 0U;
        constexpr std::uint64_t max_scan_frames = 384'000ULL * 3600ULL;
        while (counted < max_scan_frames) {
            ma_uint64 read_now = 0U;
            const ma_result res = ma_decoder_read_pcm_frames(
                decoder.get(), scratch.data(), chunk_frames, &read_now);
            counted += read_now;
            if (read_now == 0U || res != MA_SUCCESS) {
                break;
            }
        }
        length_frames = counted;
    }
    if (length_frames == 0U) {
        error = "Audio stream contains zero PCM frames.";
        return false;
    }

    out_info.sample_rate = sample_rate;
    out_info.channels = channels;
    out_info.total_pcm_frames = length_frames;
    out_info.duration_seconds =
        static_cast<double>(length_frames) / static_cast<double>(sample_rate);
    out_info.stream_recommended =
        out_info.duration_seconds >= 10.0 || file_bytes >= 2ULL * 1024ULL * 1024ULL;
    return true;
}

bool resolve_sandboxed_audio_file(
    const std::filesystem::path& asset_root,
    const std::string_view relative_asset_path,
    std::filesystem::path& out_resolved_audio_file,
    std::filesystem::path& out_source_relative_path,
    std::string& out_display_name,
    bool& out_stream_recommended,
    std::string& error) {
    error.clear();
    out_resolved_audio_file.clear();
    out_source_relative_path.clear();
    out_display_name.clear();
    out_stream_recommended = false;

    if (relative_asset_path.empty() ||
        !valid_audio_asset_reference(relative_asset_path) ||
        relative_asset_path.ends_with(".nanecue.json")) {
        error = "Path is not a valid relative audio clip or .naneaudio.json manifest.";
        return false;
    }

    if (auto view = mounted_assets(asset_root)) {
        try {
            const auto requested=path_from_utf8(relative_asset_path);
            auto path=requested;
            const auto* entry=view->lookup(relative_asset_path);
            if (!entry) throw std::runtime_error("Unknown V2 audio asset");
            out_display_name=requested.stem().string();
            Json doc;
            if (relative_asset_path.ends_with(".naneaudio.json")) {
                const auto bytes=view->read_all(*entry,maximum_audio_metadata_bytes);
                doc=entry->kind=="meta" ? Json::from_msgpack(bytes) : Json::parse(bytes);
                if (doc.at("schema")!="nane.asset" || doc.at("version")!=1 || doc.at("kind")!="audio")
                    throw std::runtime_error("Incompatible audio manifest");
                path=requested.parent_path()/path_from_utf8(doc.at("source").get<std::string>());
                entry=view->lookup(content_name(path));
                out_display_name=doc.value("name",out_display_name);
            }
            if (!entry || entry->kind!="clip" || !entry->size || entry->size>maximum_audio_source_bytes)
                throw std::runtime_error("V2 audio payload missing or invalid");
            out_source_relative_path=path;
            out_resolved_audio_file=asset_root/path;
            out_stream_recommended=entry->size>=2U*1024U*1024U;
            if (!doc.is_null()) out_stream_recommended=doc.value("stream_recommended",out_stream_recommended);
            return true;
        } catch (const std::exception& ex) { error=ex.what(); return false; }
    }
    std::error_code fs_err;
    const auto root_symlink =
        std::filesystem::symlink_status(asset_root, fs_err);
    if (fs_err || std::filesystem::is_symlink(root_symlink)) {
        error = "Asset root is inaccessible or is a symbolic link.";
        return false;
    }
    auto canonical_root = weakly_canonical_asset_path(asset_root, fs_err);
    if (!fs_err) canonical_root = extended_windows_path(std::move(canonical_root));
    if (fs_err ||
        !std::filesystem::is_directory(canonical_root, fs_err) ||
        fs_err) {
        error = "Asset root is not an accessible directory.";
        return false;
    }

    const std::filesystem::path requested_rel =
        path_from_utf8(relative_asset_path).lexically_normal();
    std::filesystem::path resolved_primary;
    if (!verify_no_symlinks_within_root(
            canonical_root, requested_rel, resolved_primary, error)) {
        return false;
    }

    if (!relative_asset_path.ends_with(".naneaudio.json")) {
        const std::uintmax_t raw_bytes =
            std::filesystem::file_size(resolved_primary, fs_err);
        if (fs_err || raw_bytes == 0U ||
            raw_bytes > maximum_audio_source_bytes) {
            error = "Audio file is empty or exceeds the 512 MiB limit.";
            return false;
        }
        out_resolved_audio_file = std::move(resolved_primary);
        out_source_relative_path = requested_rel;
        out_display_name = requested_rel.stem().string();
        out_stream_recommended = raw_bytes >= 2ULL * 1024ULL * 1024ULL;
        return true;
    }

    const std::uintmax_t meta_bytes =
        std::filesystem::file_size(resolved_primary, fs_err);
    if (fs_err || meta_bytes == 0U ||
        meta_bytes > maximum_audio_metadata_bytes) {
        error = "Audio manifest is empty or exceeds the 1 MiB limit.";
        return false;
    }
    std::ifstream in(resolved_primary, std::ios::binary);
    if (!in) {
        error = "Unable to open .naneaudio.json manifest.";
        return false;
    }
    const Json doc = Json::parse(in, nullptr, false);
    if (doc.is_discarded() || !doc.is_object() ||
        doc.value("schema", std::string{}) != "nane.asset" ||
        doc.value("version", 0U) != 1U ||
        doc.value("kind", std::string{}) != "audio" ||
        !doc.contains("source") || !doc["source"].is_string()) {
        error = "Invalid .naneaudio.json schema or version.";
        return false;
    }
    const std::string& src_field = doc["source"].get_ref<const std::string&>();
    if (src_field.empty() || src_field.size() > 4096U) {
        error = "Audio manifest source path is invalid.";
        return false;
    }
    const std::filesystem::path manifest_dir_rel = requested_rel.parent_path();
    const std::filesystem::path combined_source_rel =
        (manifest_dir_rel / path_from_utf8(src_field)).lexically_normal();
    std::filesystem::path resolved_source;
    if (!verify_no_symlinks_within_root(
            canonical_root, combined_source_rel, resolved_source, error)) {
        return false;
    }
    const std::uintmax_t src_bytes =
        std::filesystem::file_size(resolved_source, fs_err);
    if (fs_err || src_bytes == 0U || src_bytes > maximum_audio_source_bytes) {
        error = "Referenced audio source is empty or exceeds 512 MiB.";
        return false;
    }

    out_resolved_audio_file = std::move(resolved_source);
    out_source_relative_path = combined_source_rel;
    out_display_name = doc.value("name", requested_rel.stem().string());
    out_stream_recommended = doc.value(
        "stream_recommended", src_bytes >= 2ULL * 1024ULL * 1024ULL);
    return true;
}

static AudioPcmRange pcm_range(std::span<const std::uint8_t> encoded,std::uint64_t file_bytes,
                               std::uint32_t target_sample_rate,std::uint64_t total_frames) {
    if (encoded.size()>=44 && !std::memcmp(encoded.data(),"RIFF",4) &&
        !std::memcmp(encoded.data()+8,"WAVEfmt ",8) && !std::memcmp(encoded.data()+36,"data",4)) {
        auto field=[&](std::size_t offset,std::size_t bytes) {
            std::uint32_t value{};
            std::memcpy(&value,encoded.data()+offset,bytes);
            return value;
        };
        const auto stride=field(32,2);
        if (field(16,4)==16 && field(20,2)==1 && field(24,4)==target_sample_rate && stride &&
            field(40,4)==total_frames*stride && file_bytes>=44 && field(40,4)<=file_bytes-44)
            return {44,stride};
    }
    return {};
}

static bool load_prepared_pcm(const AssetVfs& mount, const ContentEntry& entry,
                              std::span<const std::uint8_t> first, std::uint32_t target_rate,
                              CookedAudioAsset& asset, AudioPcmRange& usage, std::string& error) {
    PcmHeader header;
    if (!parse_pcm(first, entry.size, header, error)) return false;
    const bool native = header.sample_rate == target_rate;
    const auto frames = native ? header.frames :
        ma_convert_frames(nullptr, 0, ma_format_f32, header.channels, target_rate,
                          nullptr, header.frames, ma_format_f32, header.channels, header.sample_rate);
    if (frames > maximum_resident_audio_frames || header.frames > maximum_resident_audio_frames) {
        error = "Prepared audio exceeds the resident PCM budget; enable streaming.";
        return false;
    }
    if (!frames) {
        error = "Invalid PCM resampler length.";
        return false;
    }
    std::vector<float> samples(header.frames * header.channels);
    const auto prefix = first.subspan(sizeof(header));
    std::memcpy(samples.data(), prefix.data(), prefix.size());
    if (first.size() < entry.size) {
        // Remaining blocks go directly into the mixer's owned sample array.
        std::span bytes(reinterpret_cast<std::uint8_t*>(samples.data()), samples.size() * sizeof(float));
        mount.read_range(entry, first.size(), bytes.subspan(prefix.size()));
    }
    if (native) {
        usage = {sizeof(header), header.channels * sizeof(float)};
    } else {
        std::vector<float> converted(frames * header.channels);
        if (ma_convert_frames(converted.data(), frames, ma_format_f32, header.channels, target_rate,
                              samples.data(), header.frames, ma_format_f32, header.channels, header.sample_rate) != frames) {
            error = "Unable to resample PCM clip.";
            return false;
        }
        samples = std::move(converted);
    }
    asset.sample_rate = target_rate;
    asset.channels = header.channels;
    asset.frame_count = frames;
    asset.duration_seconds = static_cast<double>(frames) / target_rate;
    asset.samples = std::move(samples);
    return true;
}

bool load_cooked_audio_asset(
    const std::filesystem::path& asset_root,
    const std::string_view relative_asset_path,
    CookedAudioAsset& out_asset,
    std::string& error,
    const std::uint32_t target_sample_rate) {
    AudioPcmRange ignored;
    return load_cooked_audio_asset(asset_root,relative_asset_path,out_asset,error,target_sample_rate,ignored);
}

bool load_cooked_audio_asset(const std::filesystem::path& asset_root,std::string_view relative_asset_path,
    CookedAudioAsset& out_asset,std::string& error,std::uint32_t target_sample_rate,AudioPcmRange& usage) {
    error.clear();
    usage={};
    out_asset = {};
    if (target_sample_rate < 8'000U || target_sample_rate > 192'000U) {
        error = "Target audio sample rate must be in [8000, 192000].";
        return false;
    }

    std::filesystem::path resolved_file;
    std::filesystem::path source_rel;
    std::string display_name;
    bool stream_recommended = false;
    if (!resolve_sandboxed_audio_file(
            asset_root,
            relative_asset_path,
            resolved_file,
            source_rel,
            display_name,
            stream_recommended,
            error)) {
        return false;
    }

    AssetBytes encoded;
    if (auto view=mounted_assets(asset_root)) {
        try {
            const auto* entry=view->lookup(content_name(source_rel));
            if (!entry || entry->kind != "clip" || entry->size > maximum_audio_source_bytes)
                throw std::runtime_error("Missing or invalid audio clip");
            encoded = first_clip_block(*view, *entry);
            if (has_pcm_magic(encoded)) {
                if (!load_prepared_pcm(*view, *entry, encoded, target_sample_rate, out_asset, usage, error))
                    return false;
                out_asset.requested_relative_path = path_from_utf8(relative_asset_path);
                out_asset.resolved_source_relative_path = std::move(source_rel);
                out_asset.name = std::move(display_name);
                out_asset.stream_recommended = stream_recommended || out_asset.duration_seconds >= 10.0;
                return true;
            }
            const auto prefix = encoded.size();
            encoded.resize(entry->size);
            view->read_range(*entry, prefix, std::span(encoded).subspan(prefix));
        } catch (const std::exception& ex) { error=ex.what(); return false; }
    }
    // Probe native channel count so mono 3D SFX stay mono (half memory) while
    // stereo/multichannel assets fold cleanly to 2 channels.
    ma_decoder_config probe_cfg = ma_decoder_config_init(ma_format_f32, 0U, 0U);
    std::uint32_t out_channels = 2U;
    {
        ScopedMaDecoder probe;
        if (!(encoded.empty() ? probe.open(resolved_file, &probe_cfg) : probe.open(encoded,probe_cfg))) {
            error = "Unable to initialize audio decoder for asset.";
            return false;
        }
        out_channels = probe.get()->outputChannels == 1U ? 1U : 2U;
    }

    ma_decoder_config decode_cfg = ma_decoder_config_init(
        ma_format_f32, out_channels, target_sample_rate);
    ScopedMaDecoder decoder;
    if (!(encoded.empty() ? decoder.open(resolved_file, &decode_cfg) : decoder.open(encoded,decode_cfg))) {
        error = "Unable to configure audio resampler/decoder.";
        return false;
    }

    std::vector<float> pcm;
    ma_uint64 estimated_frames = 0U;
    if (ma_decoder_get_length_in_pcm_frames(decoder.get(), &estimated_frames) ==
            MA_SUCCESS &&
        estimated_frames > 0U) {
        if (estimated_frames > maximum_resident_audio_frames) {
            error =
                "Audio asset exceeds the 3-minute resident PCM cap; enable streaming.";
            return false;
        }
        const std::uint64_t reserve_samples =
            estimated_frames * static_cast<std::uint64_t>(out_channels);
        if (reserve_samples < std::numeric_limits<std::size_t>::max() / sizeof(float)) {
            pcm.reserve(static_cast<std::size_t>(reserve_samples));
        }
    }

    constexpr std::size_t chunk_frames = 4'096U;
    std::array<float, chunk_frames * 2U> chunk{};
    std::uint64_t total_frames = 0U;
    for (;;) {
        ma_uint64 frames_read = 0U;
        const ma_result res = ma_decoder_read_pcm_frames(
            decoder.get(), chunk.data(), chunk_frames, &frames_read);
        if (frames_read > 0U) {
            if (total_frames + frames_read > maximum_resident_audio_frames) {
                error =
                    "Decoded audio exceeds the 3-minute resident PCM budget; enable streaming.";
                return false;
            }
            const std::size_t sample_count =
                static_cast<std::size_t>(frames_read) * out_channels;
            pcm.insert(
                pcm.end(),
                chunk.begin(),
                chunk.begin() + static_cast<std::ptrdiff_t>(sample_count));
            total_frames += frames_read;
        }
        if (frames_read < chunk_frames || res != MA_SUCCESS) {
            break;
        }
    }
    if (total_frames == 0U) {
        error = "Decoded audio asset contains zero PCM frames.";
        return false;
    }

    out_asset.requested_relative_path = path_from_utf8(relative_asset_path);
    out_asset.resolved_source_relative_path = std::move(source_rel);
    out_asset.name = std::move(display_name);
    out_asset.sample_rate = target_sample_rate;
    out_asset.channels = out_channels;
    out_asset.frame_count = total_frames;
    out_asset.duration_seconds =
        static_cast<double>(total_frames) /
        static_cast<double>(target_sample_rate);
    out_asset.stream_recommended =
        stream_recommended || out_asset.duration_seconds >= 10.0;
    out_asset.samples = std::move(pcm);
    usage=pcm_range(encoded,encoded.size(),target_sample_rate,total_frames);
    return true;
}

struct AudioStreamReaderImpl {
    std::shared_ptr<AssetVfs> mount;
    const ContentEntry* entry{}; // observer, owned by mount
    std::uint64_t cursor{}, start{};
    // Most decoders seek back to headers. Retain the first block and the
    // current playback block independently until this decoder is closed.
    AssetBytes window,header;
    static ma_result read(ma_decoder* decoder, void* buffer, size_t requested, size_t* count) noexcept {
        return static_cast<AudioStreamReaderImpl*>(decoder->pUserData)->read_bytes(buffer, requested, count);
    }
    ma_result read_bytes(void* buffer, size_t requested, size_t* count) noexcept {
        *count=0;
        try {
            const auto& e=*entry;
            while (*count<requested && cursor<e.size) {
                const bool first=cursor<header.size();
                auto& bytes=first ? header : window;
                if (!first && (cursor<start || cursor-start>=window.size())) {
                    auto it=std::lower_bound(e.blocks.begin(),e.blocks.end(),cursor,
                        [](const auto& b,auto pos){return b.logical+b.size<=pos;});
                    if (it==e.blocks.end()) return MA_IO_ERROR;
                    bytes.resize(it->size);
                    mount->read_range(e,it->logical,bytes);
                    start=it->logical;
                }
                const auto skip=first ? cursor : cursor-start;
                const auto amount=std::min(requested-*count,bytes.size()-skip);
                std::memcpy(static_cast<std::uint8_t*>(buffer)+*count,bytes.data()+skip,amount);
                cursor+=amount;
                *count+=amount;
            }
            return *count || !requested ? MA_SUCCESS : MA_AT_END;
        } catch (...) { window.clear(); return MA_IO_ERROR; }
    }
    static ma_result seek(ma_decoder* decoder, ma_int64 offset, ma_seek_origin origin) noexcept {
        auto& self=*static_cast<AudioStreamReaderImpl*>(decoder->pUserData);
        const auto base=origin==ma_seek_origin_start ? 0ULL :
            origin==ma_seek_origin_current ? self.cursor : self.entry->size;
        if (offset < -static_cast<ma_int64>(base) || offset>static_cast<ma_int64>(self.entry->size-base))
            return MA_BAD_SEEK;
        self.cursor=static_cast<std::uint64_t>(static_cast<ma_int64>(base)+offset);
        return MA_SUCCESS;
    }

    ma_decoder decoder{};
    PcmHeader prepared{};
    ma_data_converter converter{};
    bool converting = false;
    std::uint32_t sample_rate = default_audio_sample_rate;
    double duration_seconds = 0.0;
    bool initialized = false;
    AudioPcmRange pcm{};

    ma_result read_pcm(float* stereo, std::size_t requested, ma_uint64& written) noexcept {
        const auto stride = prepared.channels * sizeof(float);
        const auto available = (entry->size - cursor) / stride;
        std::size_t copied{};
        if (!converting) {
            const auto frames = std::min<std::size_t>(requested, available);
            if (frames == 0) return MA_AT_END;
            if (read_bytes(stereo, frames * stride, &copied) != MA_SUCCESS || copied != frames * stride)
                return MA_IO_ERROR;
            if (prepared.channels == 1) {
                // Expand backwards so the mono input and stereo output can share storage.
                for (std::size_t i = frames; i-- > 0;) {
                    const float sample = stereo[i];
                    stereo[i * 2] = sample;
                    stereo[i * 2 + 1] = sample;
                }
            }
            written = frames;
            return MA_SUCCESS;
        }

        // A non-default device rate requires stateful resampling across block boundaries.
        std::array<float, 4096 * 2> input;
        ma_uint64 needed{};
        if (ma_data_converter_get_required_input_frame_count(&converter, requested, &needed) != MA_SUCCESS)
            return MA_ERROR;
        const auto frames = std::min<ma_uint64>({needed, available, 4096});
        if (frames && (read_bytes(input.data(), frames * stride, &copied) != MA_SUCCESS ||
                       copied != frames * stride)) return MA_IO_ERROR;
        ma_uint64 consumed = frames, produced = requested;
        if (ma_data_converter_process_pcm_frames(&converter, input.data(), &consumed, stereo, &produced) != MA_SUCCESS)
            return MA_ERROR;
        cursor -= (frames - consumed) * stride;
        written = produced;
        return produced || consumed ? MA_SUCCESS : MA_AT_END;
    }

    ~AudioStreamReaderImpl() noexcept {
        if (converting) ma_data_converter_uninit(&converter, nullptr);
        if (initialized) {
            ma_decoder_uninit(&decoder);
            initialized = false;
        }
    }
};

AudioStreamReader::AudioStreamReader() noexcept {}
AudioStreamReader::~AudioStreamReader() noexcept = default;
AudioStreamReader::AudioStreamReader(AudioStreamReader&&) noexcept = default;
AudioStreamReader& AudioStreamReader::operator=(AudioStreamReader&&) noexcept =
    default;

bool AudioStreamReader::open(
    const std::filesystem::path& asset_root,
    const std::string_view relative_asset_path,
    const std::uint32_t target_sample_rate,
    std::string& error) {
    close();
    if (target_sample_rate < 8'000U || target_sample_rate > 192'000U) {
        error = "Invalid streaming target sample rate.";
        return false;
    }

    std::filesystem::path resolved_file;
    std::filesystem::path source_rel;
    std::string display_name;
    bool stream_rec = false;
    if (!resolve_sandboxed_audio_file(
            asset_root,
            relative_asset_path,
            resolved_file,
            source_rel,
            display_name,
            stream_rec,
            error)) {
        return false;
    }

    auto state = std::make_unique<AudioStreamReaderImpl>();
    state->sample_rate = target_sample_rate;
    ma_decoder_config cfg =
        ma_decoder_config_init(ma_format_f32, 2U, target_sample_rate);
    state->mount=mounted_assets(asset_root);
    if (state->mount) {
        state->entry=state->mount->lookup(content_name(source_rel));
        if (!state->entry || state->entry->kind != "clip" || state->entry->size > maximum_audio_source_bytes) {
            error = "Missing or invalid audio stream";
            return false;
        }
        try {
            state->header = first_clip_block(*state->mount, *state->entry);
        } catch (const std::exception& ex) {
            error = ex.what();
            return false;
        }
        if (has_pcm_magic(state->header)) {
            auto& prepared = state->prepared;
            if (!parse_pcm(state->header, state->entry->size, prepared, error)) return false;
            state->duration_seconds = pcm_info(prepared).duration_seconds;
            state->cursor = sizeof(PcmHeader);
            if (prepared.sample_rate == target_sample_rate) {
                state->pcm = {sizeof(PcmHeader), prepared.channels * sizeof(float)};
            } else {
                auto converter_config = ma_data_converter_config_init(ma_format_f32, ma_format_f32,
                    prepared.channels, 2, prepared.sample_rate, target_sample_rate);
                converter_config.resampling = cfg.resampling;
                if (ma_data_converter_init(&converter_config, nullptr, &state->converter) != MA_SUCCESS) {
                    error = "Unable to configure prepared stream resampling.";
                    return false;
                }
                state->converting = true;
            }
            impl_ = std::move(state);
            return true;
        }
    }
    const auto status=state->mount ? ma_decoder_init(AudioStreamReaderImpl::read,AudioStreamReaderImpl::seek,
        state.get(),&cfg,&state->decoder) : init_decoder_from_path(resolved_file,&cfg,&state->decoder);
    if (status != MA_SUCCESS) {
        error = "Unable to open streaming audio decoder.";
        return false;
    }
    state->initialized = true;
    ma_uint64 length_frames = 0U;
    if (ma_decoder_get_length_in_pcm_frames(&state->decoder, &length_frames) ==
            MA_SUCCESS &&
        length_frames > 0U) {
        if (state->entry) state->pcm=pcm_range(state->header,state->entry->size,target_sample_rate,length_frames);
        state->duration_seconds =
            static_cast<double>(length_frames) /
            static_cast<double>(target_sample_rate);
    }
    impl_ = std::move(state);
    return true;
}

AudioPcmRange AudioStreamReader::pcm_range_info() const noexcept {
    return impl_ ? impl_->pcm : AudioPcmRange{};
}

void AudioStreamReader::close() noexcept {
    impl_.reset();
}

bool AudioStreamReader::is_open() const noexcept {
    return impl_ != nullptr;
}

std::uint32_t AudioStreamReader::sample_rate() const noexcept {
    return impl_ ? impl_->sample_rate : 0U;
}

double AudioStreamReader::duration_seconds() const noexcept {
    return impl_ ? impl_->duration_seconds : 0.0;
}

std::size_t AudioStreamReader::read_stereo_frames(
    const std::span<float> interleaved_stereo,
    const bool loop,
    bool& reached_end) noexcept {
    reached_end = false;
    if (!is_open() || interleaved_stereo.size() < 2U) {
        reached_end = true;
        return 0U;
    }
    const std::size_t requested_frames = interleaved_stereo.size() / 2U;
    std::size_t total_written = 0U;
    std::uint32_t wrap_guard = 0U;
    while (total_written < requested_frames) {
        const std::size_t remaining = requested_frames - total_written;
        ma_uint64 read_now = 0U;
        auto* output = interleaved_stereo.data() + total_written * 2U;
        const ma_result res = impl_->prepared.channels
            ? impl_->read_pcm(output, remaining, read_now)
            : ma_decoder_read_pcm_frames(&impl_->decoder, output, remaining, &read_now);
        total_written += static_cast<std::size_t>(read_now);
        if (total_written >= requested_frames) {
            break;
        }
        if (read_now) wrap_guard = 0;
        if ((!read_now && !impl_->prepared.channels) || res != MA_SUCCESS) {
            if (loop && (res == MA_AT_END || res == MA_SUCCESS) && wrap_guard < 2U && seek_to_start()) {
                ++wrap_guard;
                continue;
            }
            reached_end = true;
            break;
        }
    }
    return total_written;
}

bool AudioStreamReader::seek_to_start() noexcept {
    if (!is_open()) {
        return false;
    }
    if (impl_->prepared.channels) {
        if (impl_->converting && ma_data_converter_reset(&impl_->converter) != MA_SUCCESS) return false;
        impl_->cursor = sizeof(PcmHeader);
        return true;
    }
    return ma_decoder_seek_to_pcm_frame(&impl_->decoder, 0U) == MA_SUCCESS;
}

} // namespace nane
