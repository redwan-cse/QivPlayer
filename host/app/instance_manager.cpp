// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/instance_manager.hpp"

#include "app/device_presets.hpp"
#include "app/gms_installer.hpp"
#include "devices/qiv_gnss_location.hpp"
#include "shell/fluent_theme.hpp"

#include <bcrypt.h>
#include <winioctl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>
#include <unordered_map>

namespace qiv::app {

namespace {

void fill_random_bytes(uint8_t* dst, size_t len) noexcept {
    if (len == 0u || dst == nullptr) {
        return;
    }
    if (BCryptGenRandom(nullptr, dst, static_cast<ULONG>(len), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        // Fallback deterministic PRNG only if BCrypt fails unexpectedly.
        static uint64_t s = 0x51A7F39B2C4D8E1FULL;
        for (size_t i = 0u; i < len; ++i) {
            s = s * 6364136223846793005ULL + 1442695040888963407ULL;
            dst[i] = static_cast<uint8_t>((s >> 32) & 0xFFu);
        }
    }
}

std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8u);
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) >= 0x20u) {
                    out.push_back(c);
                }
                break;
        }
    }
    return out;
}

class FlatJsonReader {
public:
    explicit FlatJsonReader(std::string_view src) noexcept : src_(src) {
        if (src_.size() >= 3u &&
            static_cast<unsigned char>(src_[0]) == 0xEFu &&
            static_cast<unsigned char>(src_[1]) == 0xBBu &&
            static_cast<unsigned char>(src_[2]) == 0xBFu) {
            src_.remove_prefix(3u);
        }
    }

    [[nodiscard]] std::expected<std::unordered_map<std::string, std::string>, std::string> parse_object() {
        std::unordered_map<std::string, std::string> kv;
        if (!consume('{')) {
            return std::unexpected("instance.json: expected '{'");
        }
        skip_ws();
        if (peek() == '}') {
            ++pos_;
            return kv;
        }
        for (;;) {
            auto key = parse_string();
            if (!key.has_value()) {
                return std::unexpected(key.error());
            }
            if (!consume(':')) {
                return std::unexpected("instance.json: expected ':'");
            }
            skip_ws();
            if (eof()) {
                return std::unexpected("instance.json: unexpected EOF");
            }
            std::string val;
            if (peek() == '"') {
                auto s = parse_string();
                if (!s.has_value()) {
                    return std::unexpected(s.error());
                }
                val = std::move(*s);
            } else {
                const size_t start = pos_;
                while (!eof() && peek() != ',' && peek() != '}' &&
                       peek() != ' ' && peek() != '\t' && peek() != '\r' && peek() != '\n') {
                    ++pos_;
                }
                if (pos_ == start) {
                    return std::unexpected("instance.json: empty primitive value");
                }
                val = std::string(src_.substr(start, pos_ - start));
            }
            kv.emplace(std::move(*key), std::move(val));
            skip_ws();
            if (consume(',')) {
                continue;
            }
            if (consume('}')) {
                break;
            }
            return std::unexpected("instance.json: expected ',' or '}'");
        }
        return kv;
    }

private:
    void skip_ws() noexcept {
        while (pos_ < src_.size()) {
            const char c = src_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }
    [[nodiscard]] bool eof() const noexcept { return pos_ >= src_.size(); }
    [[nodiscard]] char peek() const noexcept { return pos_ < src_.size() ? src_[pos_] : '\0'; }
    bool consume(char expected) noexcept {
        skip_ws();
        if (pos_ < src_.size() && src_[pos_] == expected) {
            ++pos_;
            return true;
        }
        return false;
    }
    std::expected<std::string, std::string> parse_string() {
        skip_ws();
        if (eof() || peek() != '"') {
            return std::unexpected("instance.json: expected quoted string");
        }
        ++pos_;
        std::string out;
        while (!eof()) {
            const char c = src_[pos_++];
            if (c == '"') {
                return out;
            }
            if (c == '\\') {
                if (eof()) {
                    return std::unexpected("instance.json: truncated escape");
                }
                const char esc = src_[pos_++];
                switch (esc) {
                    case '"': case '\\': case '/': out.push_back(esc); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    default: return std::unexpected("instance.json: unsupported escape");
                }
            } else if (static_cast<unsigned char>(c) < 0x20u) {
                return std::unexpected("instance.json: control character in string");
            } else {
                out.push_back(c);
            }
            if (out.size() > 512u) {
                return std::unexpected("instance.json: string too long");
            }
        }
        return std::unexpected("instance.json: unterminated string");
    }

    std::string_view src_;
    size_t pos_ = 0u;
};

template <typename T>
std::optional<T> parse_uint(std::string_view s) noexcept {
    if (s.empty()) {
        return std::nullopt;
    }
    T val{};
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
    if (ec != std::errc{} || ptr != s.data() + s.size()) {
        return std::nullopt;
    }
    return val;
}

std::optional<double> parse_double(std::string_view s) noexcept {
    if (s.empty()) {
        return std::nullopt;
    }
    double val = 0.0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
    if (ec != std::errc{} || ptr != s.data() + s.size() || !std::isfinite(val)) {
        return std::nullopt;
    }
    return val;
}

std::string format_fixed_double(double v) {
    if (!std::isfinite(v)) {
        v = 0.0;
    }
    char buf[64]{};
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::fixed, 6);
    if (ec != std::errc{}) {
        return "0.000000";
    }
    return std::string(buf, static_cast<size_t>(ptr - buf));
}

bool is_all_digits(std::string_view s) noexcept {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) {
        return c >= '0' && c <= '9';
    });
}

std::optional<StorageSizeInfo> query_sparse_stats_from_path(const std::filesystem::path& img_path) noexcept {
    const DWORD attrs = GetFileAttributesW(img_path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
        return std::nullopt;
    }
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(img_path.c_str(), GetFileExInfoStandard, &fad) == FALSE) {
        return std::nullopt;
    }
    StorageSizeInfo info{};
    info.logical_bytes =
        (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | static_cast<uint64_t>(fad.nFileSizeLow);
    info.is_sparse = (attrs & FILE_ATTRIBUTE_SPARSE_FILE) != 0u;
    DWORD comp_hi = 0u;
    const DWORD comp_lo = GetCompressedFileSizeW(img_path.c_str(), &comp_hi);
    if (comp_lo == INVALID_FILE_SIZE && GetLastError() != NO_ERROR) {
        info.allocated_bytes = info.logical_bytes;
    } else {
        info.allocated_bytes =
            (static_cast<uint64_t>(comp_hi) << 32) | static_cast<uint64_t>(comp_lo);
    }
    return info;
}

bool is_regular_non_reparse_file(const std::filesystem::path& path) noexcept {
    if (path.empty()) {
        return false;
    }
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    if ((attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec) && !ec;
}

bool is_all_zero_buffer(const uint8_t* data, size_t len) noexcept {
    size_t i = 0u;
    while (i + sizeof(uint64_t) <= len) {
        uint64_t v = 0ULL;
        std::memcpy(&v, data + i, sizeof(v));
        if (v != 0ULL) {
            return false;
        }
        i += sizeof(uint64_t);
    }
    while (i < len) {
        if (data[i] != 0u) {
            return false;
        }
        ++i;
    }
    return true;
}

std::expected<void, std::string> copy_userdata_file(
    const std::filesystem::path& src,
    const std::filesystem::path& dst) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(src, ec) || ec) {
        return std::unexpected("Missing source userdata image: " + src.string());
    }
    std::filesystem::create_directories(dst.parent_path(), ec);
    if (ec) {
        return std::unexpected("Failed creating instance directory: " + dst.parent_path().string());
    }
    const auto tmp = dst.parent_path() / (dst.filename().string() + ".tmp");
    std::filesystem::remove(tmp, ec);
    ec.clear();

    HANDLE h_src = CreateFileW(
        src.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h_src == INVALID_HANDLE_VALUE) {
        return std::unexpected("Failed opening source userdata image: " + src.string());
    }
    LARGE_INTEGER src_size{};
    if (GetFileSizeEx(h_src, &src_size) == FALSE || src_size.QuadPart < 0) {
        CloseHandle(h_src);
        return std::unexpected("Failed querying source userdata size: " + src.string());
    }

    HANDLE h_dst = CreateFileW(
        tmp.c_str(), GENERIC_READ | GENERIC_WRITE, 0u,
        nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h_dst == INVALID_HANDLE_VALUE) {
        CloseHandle(h_src);
        return std::unexpected("Failed creating temporary userdata image: " + tmp.string());
    }

    // Enable NTFS sparse storage so copying a 16-128 GiB image skips zero holes without bloating SSD usage.
    DWORD br = 0u;
    (void)DeviceIoControl(h_dst, FSCTL_SET_SPARSE, nullptr, 0u, nullptr, 0u, &br, nullptr);

    auto copy_range = [&](uint64_t offset, uint64_t length) -> bool {
        constexpr size_t kChunk = 1024u * 1024u;
        std::vector<uint8_t> buf(kChunk);
        uint64_t pos = offset;
        uint64_t rem = length;
        while (rem > 0ULL) {
            const DWORD to_read = static_cast<DWORD>(std::min<uint64_t>(rem, kChunk));
            LARGE_INTEGER li{};
            li.QuadPart = static_cast<LONGLONG>(pos);
            if (SetFilePointerEx(h_src, li, nullptr, FILE_BEGIN) == FALSE) {
                return false;
            }
            DWORD got = 0u;
            if (ReadFile(h_src, buf.data(), to_read, &got, nullptr) == FALSE || got == 0u) {
                return false;
            }
            if (!is_all_zero_buffer(buf.data(), got)) {
                if (SetFilePointerEx(h_dst, li, nullptr, FILE_BEGIN) == FALSE) {
                    return false;
                }
                DWORD written = 0u;
                if (WriteFile(h_dst, buf.data(), got, &written, nullptr) == FALSE || written != got) {
                    return false;
                }
            }
            pos += got;
            rem -= got;
        }
        return true;
    };

    bool copy_ok = true;
    const DWORD src_attrs = GetFileAttributesW(src.c_str());
    const bool src_is_sparse =
        (src_attrs != INVALID_FILE_ATTRIBUTES) && ((src_attrs & FILE_ATTRIBUTE_SPARSE_FILE) != 0u);
    if (src_is_sparse && src_size.QuadPart > 0) {
        FILE_ALLOCATED_RANGE_BUFFER query{};
        query.FileOffset.QuadPart = 0;
        query.Length = src_size;
        std::array<FILE_ALLOCATED_RANGE_BUFFER, 64> ranges{};
        for (;;) {
            DWORD out_bytes = 0u;
            const BOOL ok = DeviceIoControl(
                h_src, FSCTL_QUERY_ALLOCATED_RANGES,
                &query, sizeof(query),
                ranges.data(), static_cast<DWORD>(ranges.size() * sizeof(FILE_ALLOCATED_RANGE_BUFFER)),
                &out_bytes, nullptr);
            const DWORD err = ok ? ERROR_SUCCESS : GetLastError();
            const size_t count = out_bytes / sizeof(FILE_ALLOCATED_RANGE_BUFFER);
            for (size_t i = 0u; i < count; ++i) {
                const uint64_t off = static_cast<uint64_t>(ranges[i].FileOffset.QuadPart);
                const uint64_t len = static_cast<uint64_t>(ranges[i].Length.QuadPart);
                if (!copy_range(off, len)) {
                    copy_ok = false;
                    break;
                }
            }
            if (!copy_ok) {
                break;
            }
            if (err == ERROR_MORE_DATA && count > 0u) {
                const LONGLONG next_off =
                    ranges[count - 1u].FileOffset.QuadPart + ranges[count - 1u].Length.QuadPart;
                if (next_off >= src_size.QuadPart) {
                    break;
                }
                query.FileOffset.QuadPart = next_off;
                query.Length.QuadPart = src_size.QuadPart - next_off;
                continue;
            }
            if (err != ERROR_SUCCESS) {
                // Fallback to streaming zero-skip copy if FSCTL_QUERY_ALLOCATED_RANGES is unsupported.
                copy_ok = copy_range(0ULL, static_cast<uint64_t>(src_size.QuadPart));
            }
            break;
        }
    } else if (src_size.QuadPart > 0) {
        copy_ok = copy_range(0ULL, static_cast<uint64_t>(src_size.QuadPart));
    }

    if (copy_ok) {
        if (SetFilePointerEx(h_dst, src_size, nullptr, FILE_BEGIN) == FALSE ||
            SetEndOfFile(h_dst) == FALSE) {
            copy_ok = false;
        }
    }
    CloseHandle(h_dst);
    CloseHandle(h_src);

    if (!copy_ok) {
        std::filesystem::remove(tmp, ec);
        return std::unexpected("Failed sparse-copying userdata image to " + dst.string());
    }
    std::filesystem::rename(tmp, dst, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return std::unexpected("Failed finalizing userdata image " + dst.string() + ": " + ec.message());
    }
    return {};
}

std::string serialize_instance_json(const InstanceConfig& cfg) {
    InstanceConfig clean = cfg;
    sanitize_gnss_config(clean);
    sanitize_display_config(clean);
    std::ostringstream oss;
    oss << "{\n"
        << "  \"id\": \"" << json_escape(clean.id) << "\",\n"
        << "  \"instance_uuid\": \"" << json_escape(clean.instance_uuid) << "\",\n"
        << "  \"name\": \"" << json_escape(clean.name) << "\",\n"
        << "  \"profile\": \"" << (clean.profile == AndroidProfile::Desktop ? "desktop" : "low") << "\",\n"
        << "  \"vcpu_count\": " << clean.vcpu_count << ",\n"
        << "  \"ram_mb\": " << clean.ram_mb << ",\n"
        << "  \"storage_gb\": " << clean.storage_gb << ",\n"
        << "  \"width\": " << clean.width << ",\n"
        << "  \"height\": " << clean.height << ",\n"
        << "  \"dpi\": " << clean.dpi << ",\n"
        << "  \"auto_dpi\": " << (clean.auto_dpi ? "true" : "false") << ",\n"
        << "  \"refresh_hz\": " << clean.refresh_hz << ",\n"
        << "  \"device_name\": \"" << json_escape(clean.device_name) << "\",\n"
        << "  \"wifi_ssid\": \"" << json_escape(clean.wifi_ssid) << "\",\n"
        << "  \"carrier_name\": \"" << json_escape(clean.carrier_name) << "\",\n"
        << "  \"mcc_mnc\": \"" << json_escape(clean.mcc_mnc) << "\",\n"
        << "  \"imei\": \"" << json_escape(clean.imei) << "\",\n"
        << "  \"phone_number\": \"" << json_escape(clean.phone_number) << "\",\n"
        << "  \"mac_addr\": \"" << format_mac_address(clean.mac_addr) << "\",\n"
        << "  \"adb_port\": " << clean.adb_port << ",\n"
        << "  \"adb_enabled\": " << (clean.adb_enabled ? "true" : "false") << ",\n"
        << "  \"net_mode\": \"" << net_mode_to_string(clean.net_mode) << "\",\n"
        << "  \"gfx_backend\": \"" << json_escape(clean.gfx_backend) << "\",\n"
        << "  \"shader_cache_max_mb\": " << clean.shader_cache_max_mb << ",\n"
        << "  \"prefer_discrete_gpu\": " << (clean.prefer_discrete_gpu ? "true" : "false") << ",\n"
        << "  \"model_preset_id\": \"" << json_escape(clean.model_preset_id) << "\",\n"
        << "  \"device_brand\": \"" << json_escape(clean.device_brand) << "\",\n"
        << "  \"device_manufacturer\": \"" << json_escape(clean.device_manufacturer) << "\",\n"
        << "  \"device_model\": \"" << json_escape(clean.device_model) << "\",\n"
        << "  \"device_code\": \"" << json_escape(clean.device_code) << "\",\n"
        << "  \"gpu_preset_id\": \"" << json_escape(clean.gpu_preset_id) << "\",\n"
        << "  \"gpu_vendor\": \"" << json_escape(clean.gpu_vendor) << "\",\n"
        << "  \"gpu_renderer\": \"" << json_escape(clean.gpu_renderer) << "\",\n"
        << "  \"identity_overrides_enabled\": " << (clean.identity_overrides_enabled ? "true" : "false") << ",\n"
        << "  \"smart_memory_reclaim\": " << (clean.smart_memory_reclaim ? "true" : "false") << ",\n"
        << "  \"audio_muted\": " << (clean.audio_muted ? "true" : "false") << ",\n"
        << "  \"audio_auto_mute_minimized\": " << (clean.audio_auto_mute_minimized ? "true" : "false") << ",\n"
        << "  \"audio_disabled\": " << (clean.audio_disabled ? "true" : "false") << ",\n"
        << "  \"audio_output_device_id\": \"" << json_escape(sanitize_audio_endpoint_id(clean.audio_output_device_id)) << "\",\n"
        << "  \"audio_input_device_id\": \"" << json_escape(sanitize_audio_endpoint_id(clean.audio_input_device_id)) << "\",\n"
        << "  \"camera_source\": \"" << json_escape(sanitize_camera_source(clean.camera_source)) << "\",\n"
        << "  \"camera_media_path\": \"" << json_escape(sanitize_camera_media_path(clean.camera_media_path)) << "\",\n"
        << "  \"gnss_mode\": \"" << json_escape(clean.gnss_mode) << "\",\n"
        << "  \"gnss_preset_id\": \"" << json_escape(clean.gnss_preset_id) << "\",\n"
        << "  \"gnss_latitude\": " << format_fixed_double(clean.gnss_latitude) << ",\n"
        << "  \"gnss_longitude\": " << format_fixed_double(clean.gnss_longitude) << ",\n"
        << "  \"gnss_altitude_m\": " << format_fixed_double(clean.gnss_altitude_m) << ",\n"
        << "  \"gnss_gpx_path\": \"" << json_escape(clean.gnss_gpx_path) << "\",\n"
        << "  \"gnss_gpx_speed_mps\": " << format_fixed_double(clean.gnss_gpx_speed_mps) << ",\n"
        << "  \"gnss_gpx_loop\": " << (clean.gnss_gpx_loop ? "true" : "false") << ",\n"
        << "  \"gnss_use_ip_center\": " << (clean.gnss_use_ip_center ? "true" : "false") << ",\n"
        << "  \"vsync\": " << (clean.vsync ? "true" : "false") << ",\n"
        << "  \"max_fps\": " << clean.max_fps << ",\n"
        << "  \"show_fps_overlay\": " << (clean.show_fps_overlay ? "true" : "false") << ",\n"
        << "  \"idle_fps_reduction_enabled\": " << (clean.idle_fps_reduction_enabled ? "true" : "false") << ",\n"
        << "  \"idle_fps_limit\": " << clean.idle_fps_limit << ",\n"
        << "  \"remember_window_geometry\": " << (clean.remember_window_geometry ? "true" : "false") << ",\n"
        << "  \"window_pos_x\": " << clean.window_pos_x << ",\n"
        << "  \"window_pos_y\": " << clean.window_pos_y << ",\n"
        << "  \"window_client_w\": " << clean.window_client_w << ",\n"
        << "  \"window_client_h\": " << clean.window_client_h << ",\n"
        << "  \"custom_cursor\": " << (clean.custom_cursor ? "true" : "false") << ",\n"
        << "  \"show_right_dock\": " << (clean.show_right_dock ? "true" : "false") << ",\n"
        << "  \"always_on_top\": " << (clean.always_on_top ? "true" : "false") << ",\n"
        << "  \"gms_enabled\": " << (clean.gms_enabled ? "true" : "false") << ",\n"
        << "  \"gms_ever_booted\": " << (clean.gms_ever_booted ? "true" : "false") << "\n"
        << "}\n";
    return oss.str();
}

std::expected<InstanceConfig, std::string> deserialize_instance_json(std::string_view text) {
    FlatJsonReader reader(text);
    auto kv_res = reader.parse_object();
    if (!kv_res.has_value()) {
        return std::unexpected(kv_res.error());
    }
    const auto& kv = *kv_res;
    InstanceConfig cfg{};
    if (auto it = kv.find("id"); it != kv.end()) { cfg.id = it->second; }
    if (auto it = kv.find("instance_uuid"); it != kv.end()) { cfg.instance_uuid = it->second; }
    if (auto it = kv.find("name"); it != kv.end()) { cfg.name = it->second; }
    if (auto it = kv.find("profile"); it != kv.end()) {
        if (auto p = parse_android_profile(it->second); p.has_value()) {
            cfg.profile = *p;
        }
    }
    if (auto it = kv.find("vcpu_count"); it != kv.end()) {
        if (auto v = parse_uint<uint32_t>(it->second); v.has_value()) { cfg.vcpu_count = std::clamp(*v, 1u, 16u); }
    }
    if (auto it = kv.find("ram_mb"); it != kv.end()) {
        if (auto v = parse_uint<uint32_t>(it->second); v.has_value()) { cfg.ram_mb = std::clamp(*v, 512u, 16384u); }
    }
    if (auto it = kv.find("storage_gb"); it != kv.end()) {
        if (auto v = parse_uint<uint32_t>(it->second); v.has_value()) { cfg.storage_gb = std::clamp(*v, 4u, 256u); }
    }
    if (auto it = kv.find("width"); it != kv.end()) {
        if (auto v = parse_uint<uint32_t>(it->second); v.has_value()) { cfg.width = std::clamp(*v, 540u, 3840u); }
    }
    if (auto it = kv.find("height"); it != kv.end()) {
        if (auto v = parse_uint<uint32_t>(it->second); v.has_value()) { cfg.height = std::clamp(*v, 540u, 3840u); }
    }
    if (auto it = kv.find("dpi"); it != kv.end()) {
        if (auto v = parse_uint<uint32_t>(it->second); v.has_value()) { cfg.dpi = std::clamp(*v, 120u, 640u); }
    }
    if (auto it = kv.find("auto_dpi"); it != kv.end()) {
        cfg.auto_dpi = (it->second == "true");
    }
    if (auto it = kv.find("refresh_hz"); it != kv.end()) {
        if (auto v = parse_uint<uint32_t>(it->second); v.has_value()) {
            cfg.refresh_hz = (*v == 90u || *v == 120u || *v == 144u || *v == 165u || *v == 240u)
                                 ? *v
                                 : 60u;
        }
    }
    if (auto it = kv.find("device_name"); it != kv.end()) { cfg.device_name = it->second; }
    if (auto it = kv.find("wifi_ssid"); it != kv.end()) { cfg.wifi_ssid = it->second; }
    if (auto it = kv.find("carrier_name"); it != kv.end()) { cfg.carrier_name = it->second; }
    if (auto it = kv.find("mcc_mnc"); it != kv.end()) { cfg.mcc_mnc = it->second; }
    if (auto it = kv.find("imei"); it != kv.end()) { cfg.imei = it->second; }
    if (auto it = kv.find("phone_number"); it != kv.end()) {
        if (is_valid_msisdn(it->second)) { cfg.phone_number = it->second; }
    }
    if (auto it = kv.find("mac_addr"); it != kv.end()) {
        if (auto m = parse_mac_address(it->second); m.has_value()) { cfg.mac_addr = *m; }
    }
    if (auto it = kv.find("adb_port"); it != kv.end()) {
        if (auto v = parse_uint<uint16_t>(it->second); v.has_value()) { cfg.adb_port = *v; }
    }
    if (auto it = kv.find("adb_enabled"); it != kv.end()) { cfg.adb_enabled = (it->second == "true"); }
    if (auto it = kv.find("net_mode"); it != kv.end()) {
        if (auto m = parse_net_mode(it->second); m.has_value()) { cfg.net_mode = *m; }
    }
    if (auto it = kv.find("gfx_backend"); it != kv.end()) { cfg.gfx_backend = it->second; }
    if (auto it = kv.find("shader_cache_max_mb"); it != kv.end()) {
        if (auto v = parse_uint<uint32_t>(it->second); v.has_value()) {
            cfg.shader_cache_max_mb = std::clamp(*v, 64u, 1024u);
        }
    }
    if (auto it = kv.find("prefer_discrete_gpu"); it != kv.end()) { cfg.prefer_discrete_gpu = (it->second == "true"); }
    if (auto it = kv.find("model_preset_id"); it != kv.end()) { cfg.model_preset_id = it->second; }
    if (auto it = kv.find("device_brand"); it != kv.end()) { cfg.device_brand = it->second; }
    if (auto it = kv.find("device_manufacturer"); it != kv.end()) { cfg.device_manufacturer = it->second; }
    if (auto it = kv.find("device_model"); it != kv.end()) { cfg.device_model = it->second; }
    if (auto it = kv.find("device_code"); it != kv.end()) { cfg.device_code = it->second; }
    if (auto it = kv.find("gpu_preset_id"); it != kv.end()) { cfg.gpu_preset_id = it->second; }
    if (auto it = kv.find("gpu_vendor"); it != kv.end()) { cfg.gpu_vendor = it->second; }
    if (auto it = kv.find("gpu_renderer"); it != kv.end()) { cfg.gpu_renderer = it->second; }
    if (auto it = kv.find("identity_overrides_enabled"); it != kv.end()) {
        cfg.identity_overrides_enabled = (it->second == "true") && presets_allowed_under_policy(kIdentityPolicy);
    }

    // Normalise legacy/retired/baseline/invalid identity fields onto the Phase 6I catalog (D21)
    // while strictly preserving custom user-edited device_name and userdata.
    normalize_instance_identity(cfg);
    if (auto it = kv.find("smart_memory_reclaim"); it != kv.end()) { cfg.smart_memory_reclaim = (it->second == "true"); }
    if (auto it = kv.find("audio_muted"); it != kv.end()) { cfg.audio_muted = (it->second == "true"); }
    if (auto it = kv.find("audio_auto_mute_minimized"); it != kv.end()) { cfg.audio_auto_mute_minimized = (it->second == "true"); }
    if (auto it = kv.find("audio_disabled"); it != kv.end()) { cfg.audio_disabled = (it->second == "true"); }
    if (auto it = kv.find("audio_output_device_id"); it != kv.end()) { cfg.audio_output_device_id = sanitize_audio_endpoint_id(it->second); }
    if (auto it = kv.find("audio_input_device_id"); it != kv.end()) { cfg.audio_input_device_id = sanitize_audio_endpoint_id(it->second); }
    if (auto it = kv.find("camera_source"); it != kv.end()) { cfg.camera_source = sanitize_camera_source(it->second); }
    if (auto it = kv.find("camera_media_path"); it != kv.end()) { cfg.camera_media_path = sanitize_camera_media_path(it->second); }
    if (auto it = kv.find("gnss_mode"); it != kv.end()) { cfg.gnss_mode = it->second; }
    if (auto it = kv.find("gnss_preset_id"); it != kv.end()) { cfg.gnss_preset_id = it->second; }
    if (auto it = kv.find("gnss_latitude"); it != kv.end()) {
        const auto v = parse_double(it->second);
        cfg.gnss_latitude = v.has_value() ? *v : std::numeric_limits<double>::quiet_NaN();
    }
    if (auto it = kv.find("gnss_longitude"); it != kv.end()) {
        const auto v = parse_double(it->second);
        cfg.gnss_longitude = v.has_value() ? *v : std::numeric_limits<double>::quiet_NaN();
    }
    if (auto it = kv.find("gnss_altitude_m"); it != kv.end()) {
        const auto v = parse_double(it->second);
        cfg.gnss_altitude_m = v.has_value() ? *v : std::numeric_limits<double>::quiet_NaN();
    }
    if (auto it = kv.find("gnss_gpx_path"); it != kv.end()) { cfg.gnss_gpx_path = it->second; }
    if (auto it = kv.find("gnss_gpx_speed_mps"); it != kv.end()) {
        const auto v = parse_double(it->second);
        cfg.gnss_gpx_speed_mps = v.has_value() ? *v : std::numeric_limits<double>::quiet_NaN();
    }
    if (auto it = kv.find("gnss_gpx_loop"); it != kv.end()) { cfg.gnss_gpx_loop = (it->second == "true"); }
    if (auto it = kv.find("gnss_use_ip_center"); it != kv.end()) { cfg.gnss_use_ip_center = (it->second == "true"); }
    sanitize_gnss_config(cfg);
    if (auto it = kv.find("vsync"); it != kv.end()) { cfg.vsync = (it->second == "true"); }
    if (auto it = kv.find("max_fps"); it != kv.end()) {
        if (auto v = parse_uint<uint32_t>(it->second); v.has_value()) {
            cfg.max_fps = *v;
        } else {
            cfg.max_fps = 60u;
        }
    } else {
        cfg.max_fps = cfg.refresh_hz;
    }
    if (auto it = kv.find("show_fps_overlay"); it != kv.end()) { cfg.show_fps_overlay = (it->second == "true"); }
    if (auto it = kv.find("idle_fps_reduction_enabled"); it != kv.end()) { cfg.idle_fps_reduction_enabled = (it->second == "true"); }
    if (auto it = kv.find("idle_fps_limit"); it != kv.end()) {
        if (auto v = parse_uint<uint32_t>(it->second); v.has_value()) {
            cfg.idle_fps_limit = *v;
        } else {
            cfg.idle_fps_limit = 15u;
        }
    }
    if (auto it = kv.find("remember_window_geometry"); it != kv.end()) { cfg.remember_window_geometry = (it->second == "true"); }
    auto parse_i32 = [](std::string_view sv) noexcept -> std::optional<int32_t> {
        if (sv.empty()) {
            return std::nullopt;
        }
        int32_t out = 0;
        const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
        if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
            return std::nullopt;
        }
        return out;
    };
    if (auto it = kv.find("window_pos_x"); it != kv.end()) {
        if (auto v = parse_i32(it->second); v.has_value()) { cfg.window_pos_x = *v; }
    }
    if (auto it = kv.find("window_pos_y"); it != kv.end()) {
        if (auto v = parse_i32(it->second); v.has_value()) { cfg.window_pos_y = *v; }
    }
    if (auto it = kv.find("window_client_w"); it != kv.end()) {
        if (auto v = parse_uint<uint32_t>(it->second); v.has_value()) { cfg.window_client_w = *v; }
    }
    if (auto it = kv.find("window_client_h"); it != kv.end()) {
        if (auto v = parse_uint<uint32_t>(it->second); v.has_value()) { cfg.window_client_h = *v; }
    }
    if (auto it = kv.find("custom_cursor"); it != kv.end()) { cfg.custom_cursor = (it->second == "true"); }
    sanitize_display_config(cfg);
    if (auto it = kv.find("show_right_dock"); it != kv.end()) { cfg.show_right_dock = (it->second == "true"); }
    if (auto it = kv.find("always_on_top"); it != kv.end()) { cfg.always_on_top = (it->second == "true"); }
    if (auto it = kv.find("gms_enabled"); it != kv.end()) { cfg.gms_enabled = (it->second == "true"); }
    if (auto it = kv.find("gms_ever_booted"); it != kv.end()) { cfg.gms_ever_booted = (it->second == "true"); }

    if (!is_valid_instance_id(cfg.id)) {
        return std::unexpected("instance.json: invalid instance id '" + cfg.id + "'");
    }
    return cfg;
}

} // namespace

std::optional<std::string> sanitize_cmdline_token(std::string_view raw, size_t max_len) noexcept {
    if (raw.empty() || raw.size() > max_len) {
        return std::nullopt;
    }
    for (char c : raw) {
        const bool ok = (c >= 'A' && c <= 'Z') ||
                        (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') ||
                        c == '-' || c == '_' || c == '.';
        if (!ok) {
            return std::nullopt;
        }
    }
    return std::string(raw);
}

std::string sanitize_audio_endpoint_id(std::string_view raw) {
    if (raw.empty() || raw == "default" || raw.size() > 256u) {
        return "default";
    }
    for (const char ch : raw) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (u < 0x20u || u >= 0x7Fu || ch == '"' || ch == '\\') {
            return "default";
        }
    }
    return std::string(raw);
}

std::string sanitize_camera_source(std::string_view raw) {
    if (raw == "auto_webcam" || raw == "virtual" || raw == "screen_region" ||
        raw == "image_file" || raw == "video_file") {
        return std::string(raw);
    }
    if (raw.starts_with("webcam:")) {
        const std::string_view id = raw.substr(7u);
        if (!id.empty() && id.size() <= 64u) {
            bool valid = true;
            for (char c : id) {
                const bool ok = (c >= 'A' && c <= 'Z') ||
                                (c >= 'a' && c <= 'z') ||
                                (c >= '0' && c <= '9') ||
                                c == '_' || c == '-';
                if (!ok) {
                    valid = false;
                    break;
                }
            }
            if (valid) {
                return std::string(raw);
            }
        }
    }
    return "auto_webcam";
}

std::string sanitize_camera_media_path(std::string_view raw) {
    if (raw.empty() || raw.size() > 512u) {
        return {};
    }
    for (unsigned char c : raw) {
        if (c < 0x20u || c == 0x7Fu) {
            return {};
        }
    }
    return std::string(raw);
}

std::expected<void, std::string> validate_camera_media_file(
    std::string_view source,
    std::string_view path) {
    const std::string clean_path = sanitize_camera_media_path(path);
    if (clean_path.empty()) {
        return std::unexpected("Select a valid local file path");
    }
    const int wide_len = MultiByteToWideChar(
        CP_UTF8,
        MB_ERR_INVALID_CHARS,
        clean_path.data(),
        static_cast<int>(clean_path.size()),
        nullptr,
        0);
    if (wide_len <= 0) {
        return std::unexpected("Selected media file path contains invalid UTF-8");
    }
    std::wstring wide_path(static_cast<size_t>(wide_len), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8,
            MB_ERR_INVALID_CHARS,
            clean_path.data(),
            static_cast<int>(clean_path.size()),
            wide_path.data(),
            wide_len) <= 0) {
        return std::unexpected("Selected media file path contains invalid UTF-8");
    }
    const std::filesystem::path fs_path(wide_path);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(fs_path, ec) || ec) {
        return std::unexpected("Selected media file does not exist or is unreadable");
    }
    const uint64_t sz = std::filesystem::file_size(fs_path, ec);
    if (ec || sz == 0ULL) {
        return std::unexpected("Selected media file is empty");
    }
    if (source == "image_file") {
        if (sz > 32ULL * 1024ULL * 1024ULL) {
            return std::unexpected("Image file exceeds 32 MiB limit");
        }
        return {};
    }
    if (source == "video_file") {
        if (sz > 2ULL * 1024ULL * 1024ULL * 1024ULL) {
            return std::unexpected("Video file exceeds 2 GiB limit");
        }
        return {};
    }
    return {};
}

void sanitize_gnss_config(InstanceConfig& cfg) {
    if (cfg.gnss_mode != "fixed" && cfg.gnss_mode != "gpx") {
        cfg.gnss_mode = "fixed";
    }
    const bool lat_ok = std::isfinite(cfg.gnss_latitude) &&
                        cfg.gnss_latitude >= -90.0 && cfg.gnss_latitude <= 90.0;
    const bool lon_ok = std::isfinite(cfg.gnss_longitude) &&
                        cfg.gnss_longitude >= -180.0 && cfg.gnss_longitude <= 180.0;
    if (!lat_ok || !lon_ok) {
        cfg.gnss_preset_id = "san_francisco";
        cfg.gnss_latitude = 37.7749;
        cfg.gnss_longitude = -122.4194;
        cfg.gnss_altitude_m = 16.0;
    } else if (!std::isfinite(cfg.gnss_altitude_m)) {
        cfg.gnss_altitude_m = 16.0;
    } else {
        cfg.gnss_altitude_m = std::clamp(cfg.gnss_altitude_m, -500.0, 100000.0);
    }

    if (cfg.gnss_preset_id != "custom" &&
        qiv::gnss::find_city_preset(cfg.gnss_preset_id) == nullptr) {
        const bool is_default_sf =
            std::abs(cfg.gnss_latitude - 37.7749) < 1e-4 &&
            std::abs(cfg.gnss_longitude - (-122.4194)) < 1e-4;
        cfg.gnss_preset_id = is_default_sf ? "san_francisco" : "custom";
    }

    bool gpx_path_ok = (cfg.gnss_gpx_path.size() <= 512u);
    if (gpx_path_ok) {
        for (unsigned char c : cfg.gnss_gpx_path) {
            if (c < 0x20u || c == 0x7Fu) {
                gpx_path_ok = false;
                break;
            }
        }
    }
    if (!gpx_path_ok) {
        cfg.gnss_gpx_path.clear();
        cfg.gnss_mode = "fixed";
    }
    if (cfg.gnss_mode == "gpx" && cfg.gnss_gpx_path.empty()) {
        cfg.gnss_mode = "fixed";
    }

    if (!std::isfinite(cfg.gnss_gpx_speed_mps) || cfg.gnss_gpx_speed_mps <= 0.0) {
        cfg.gnss_gpx_speed_mps = 10.0;
    } else {
        cfg.gnss_gpx_speed_mps = std::clamp(cfg.gnss_gpx_speed_mps, 0.1, 300.0);
    }
}

void sanitize_display_config(InstanceConfig& cfg) noexcept {
    switch (cfg.refresh_hz) {
        case 60u:
        case 90u:
        case 120u:
        case 144u:
        case 165u:
        case 240u:
            break;
        default:
            cfg.refresh_hz = 60u;
            break;
    }
    switch (cfg.max_fps) {
        case 15u:
        case 30u:
        case 60u:
        case 90u:
        case 120u:
        case 144u:
        case 165u:
        case 240u:
            break;
        default:
            cfg.max_fps = 60u;
            break;
    }
    switch (cfg.idle_fps_limit) {
        case 10u:
        case 15u:
        case 30u:
            break;
        default:
            cfg.idle_fps_limit = 15u;
            break;
    }
    constexpr int32_t kMinWindowCoord = -32768;
    constexpr int32_t kMaxWindowCoord = 32768;
    if (cfg.window_pos_x < kMinWindowCoord || cfg.window_pos_x > kMaxWindowCoord ||
        cfg.window_pos_y < kMinWindowCoord || cfg.window_pos_y > kMaxWindowCoord) {
        cfg.window_pos_x = INT32_MIN;
        cfg.window_pos_y = INT32_MIN;
    }
    if (cfg.window_client_w < 320u || cfg.window_client_w > 7680u ||
        cfg.window_client_h < 240u || cfg.window_client_h > 4320u) {
        cfg.window_client_w = 0u;
        cfg.window_client_h = 0u;
    }
}

std::expected<size_t, std::string> validate_gnss_gpx_file(std::string_view gpx_path) {
    if (gpx_path.empty()) {
        return std::unexpected("Select a .gpx route file first.");
    }
    if (gpx_path.size() > 512u) {
        return std::unexpected("GPX path exceeds 512 bytes.");
    }
    for (unsigned char c : gpx_path) {
        if (c < 0x20u || c == 0x7Fu) {
            return std::unexpected("GPX path contains invalid control characters.");
        }
    }
    const std::filesystem::path p(
        std::u8string_view(reinterpret_cast<const char8_t*>(gpx_path.data()), gpx_path.size()));
    std::error_code ec;
    const auto sz = std::filesystem::file_size(p, ec);
    if (ec) {
        return std::unexpected("GPX file not found or unreadable.");
    }
    if (sz == 0ULL || sz > qiv::gnss::kMaxGpxBytes) {
        return std::unexpected("GPX file is empty or exceeds the 4 MiB limit.");
    }
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) {
        return std::unexpected("Unable to open GPX file.");
    }
    std::string content(static_cast<size_t>(sz), '\0');
    if (!ifs.read(content.data(), static_cast<std::streamsize>(sz))) {
        return std::unexpected("Unable to read GPX file.");
    }
    const auto parsed = qiv::gnss::parse_gpx_route(content);
    if (!parsed.has_value()) {
        return std::unexpected(parsed.error());
    }
    return parsed->size();
}

std::string sanitize_device_name_from_display(std::string_view display_name) {
    std::string out;
    out.reserve(std::min<size_t>(display_name.size(), 32u));
    for (char c : display_name) {
        const bool ok = (c >= 'A' && c <= 'Z') ||
                        (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') ||
                        c == '-';
        if (ok) {
            if (c == '-' && (out.empty() || out.back() == '-')) {
                continue;
            }
            out.push_back(c);
        } else if (!out.empty() && out.back() != '-') {
            out.push_back('-');
        }
        if (out.size() >= 32u) {
            break;
        }
    }
    while (!out.empty() && out.back() == '-') {
        out.pop_back();
    }
    if (out.empty() || !sanitize_cmdline_token(out, 32u).has_value()) {
        return "QivPlayer";
    }
    return out;
}

std::string resolve_device_name_from_display(std::string_view display_name) {
    while (!display_name.empty() && display_name.front() == ' ') {
        display_name.remove_prefix(1u);
    }
    while (!display_name.empty() && display_name.back() == ' ') {
        display_name.remove_suffix(1u);
    }
    if (!display_name.empty() &&
        encode_boot_prop_value(display_name, kMaxBootIdentityShortLen).has_value()) {
        return std::string(display_name);
    }
    return sanitize_device_name_from_display(display_name);
}

bool is_valid_mcc_mnc(std::string_view mcc_mnc) noexcept {
    return (mcc_mnc.size() == 5u || mcc_mnc.size() == 6u) && is_all_digits(mcc_mnc);
}

bool is_valid_instance_id(std::string_view id) noexcept {
    if (id.empty() || id.size() > 48u) {
        return false;
    }
    for (char c : id) {
        const bool ok = (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') ||
                        c == '-' || c == '_';
        if (!ok) {
            return false;
        }
    }
    return id[0] != '-';
}

bool is_valid_instance_uuid(std::string_view uuid) noexcept {
    if (uuid.size() != 36u) {
        return false;
    }
    for (size_t i = 0u; i < 36u; ++i) {
        const char c = uuid[i];
        if (i == 8u || i == 13u || i == 18u || i == 23u) {
            if (c != '-') {
                return false;
            }
        } else if (i == 14u) {
            if (c != '4') {
                return false;
            }
        } else if (i == 19u) {
            if (c != '8' && c != '9' && c != 'a' && c != 'b') {
                return false;
            }
        } else {
            const bool is_lower_hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            if (!is_lower_hex) {
                return false;
            }
        }
    }
    return true;
}

std::string generate_instance_uuid() {
    std::array<uint8_t, 16> bytes{};
    fill_random_bytes(bytes.data(), bytes.size());
    bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0Fu) | 0x40u);
    bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3Fu) | 0x80u);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(36u);
    for (size_t i = 0u; i < 16u; ++i) {
        if (i == 4u || i == 6u || i == 8u || i == 10u) {
            out.push_back('-');
        }
        out.push_back(kHex[(bytes[i] >> 4) & 0x0Fu]);
        out.push_back(kHex[bytes[i] & 0x0Fu]);
    }
    return out;
}

bool win32_attr_implies_workspace_present(DWORD attrs, DWORD last_error) noexcept {
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return last_error != ERROR_FILE_NOT_FOUND && last_error != ERROR_PATH_NOT_FOUND;
    }
    return (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u;
}

std::string generate_realistic_router_ssid() {
    static constexpr std::array<std::string_view, 6> kPrefixes = {
        "TP-Link_", "TP-Link_5G_", "Tenda_", "ASUS_5G_", "NETGEAR_", "Linksys_"
    };
    std::array<uint8_t, 7> rnd{};
    fill_random_bytes(rnd.data(), rnd.size());
    const std::string_view prefix = kPrefixes[rnd[0] % kPrefixes.size()];
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(prefix);
    for (size_t i = 1u; i < rnd.size(); ++i) {
        out.push_back(kHex[(rnd[i] >> 4) & 0x0Fu]);
        out.push_back(kHex[rnd[i] & 0x0Fu]);
    }
    return out;
}

bool is_valid_luhn_imei(std::string_view imei) noexcept {
    if (imei.size() != 15u || !is_all_digits(imei)) {
        return false;
    }
    int sum = 0;
    for (size_t i = 0u; i < 15u; ++i) {
        int d = imei[i] - '0';
        if ((i % 2u) == 1u) {
            d *= 2;
            if (d > 9) {
                d -= 9;
            }
        }
        sum += d;
    }
    return (sum % 10) == 0;
}

std::string generate_luhn_imei() {
    // Realistic synthetic TAC prefix (35391809) + 6 CSPRNG digits + Luhn check digit.
    std::string digits = "35391809";
    std::array<uint8_t, 6> rnd{};
    fill_random_bytes(rnd.data(), rnd.size());
    for (uint8_t b : rnd) {
        digits.push_back(static_cast<char>('0' + (b % 10u)));
    }
    int sum = 0;
    for (size_t i = 0u; i < 14u; ++i) {
        int d = digits[i] - '0';
        if ((i % 2u) == 1u) {
            d *= 2;
            if (d > 9) {
                d -= 9;
            }
        }
        sum += d;
    }
    const int check = (10 - (sum % 10)) % 10;
    digits.push_back(static_cast<char>('0' + check));
    return digits;
}

std::array<uint8_t, 6> generate_local_unicast_mac() {
    std::array<uint8_t, 6> mac{};
    fill_random_bytes(mac.data(), mac.size());
    mac[0] = static_cast<uint8_t>((mac[0] & 0xFCu) | 0x02u); // locally administered + unicast
    return mac;
}

std::string format_mac_address(const std::array<uint8_t, 6>& mac) {
    char buf[24]{};
    std::snprintf(
        buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x",
        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return std::string(buf);
}

std::optional<std::array<uint8_t, 6>> parse_mac_address(std::string_view text) noexcept {
    if (text.size() != 17u) {
        return std::nullopt;
    }
    std::array<uint8_t, 6> out{};
    for (size_t i = 0u; i < 6u; ++i) {
        if (i > 0u && text[i * 3u - 1u] != ':') {
            return std::nullopt;
        }
        uint32_t v = 0u;
        const auto [ptr, ec] = std::from_chars(
            text.data() + i * 3u, text.data() + i * 3u + 2u, v, 16);
        if (ec != std::errc{} || ptr != text.data() + i * 3u + 2u || v > 255u) {
            return std::nullopt;
        }
        out[i] = static_cast<uint8_t>(v);
    }
    return out;
}

std::optional<NetMode> parse_net_mode(std::string_view mode) noexcept {
    if (mode == "wifi") {
        return NetMode::Wifi;
    }
    if (mode == "ethernet" || mode == "eth") {
        return NetMode::Ethernet;
    }
    return std::nullopt;
}

const char* net_mode_to_string(NetMode mode) noexcept {
    return (mode == NetMode::Ethernet) ? "ethernet" : "wifi";
}

uint32_t compute_recommended_dpi(uint32_t width, uint32_t height) noexcept {
    return qiv::shell::compute_recommended_android_dpi(width, height);
}

void apply_hardware_defaults(InstanceConfig& cfg, const qiv::shell::HardwareProfile& hw) noexcept {
    cfg.profile = hw.low_ram_guest ? AndroidProfile::Low : AndroidProfile::Desktop;
    cfg.vcpu_count = std::clamp(hw.recommended_vcpus, 1u, 16u);
    cfg.ram_mb = std::clamp(hw.initial_ram_mb, 512u, 16384u);
    cfg.storage_gb = std::clamp(hw.default_storage_gb, 4u, 256u);
    cfg.width = std::clamp(hw.default_width, 540u, 3840u);
    cfg.height = std::clamp(hw.default_height, 540u, 3840u);
    cfg.dpi = std::clamp(hw.default_dpi, 120u, 640u);
    cfg.auto_dpi = true;
    cfg.refresh_hz = (hw.default_refresh_hz == 120u) ? 120u : 60u;
    cfg.max_fps = cfg.refresh_hz;
    cfg.smart_memory_reclaim = hw.aggressive_balloon_reclaim || cfg.smart_memory_reclaim;
}

namespace {

void set_device_identity(InstanceConfig& cfg, DeviceIdentity dev) {
    cfg.model_preset_id = std::move(dev.preset_id);
    cfg.device_brand = std::move(dev.brand);
    cfg.device_manufacturer = std::move(dev.manufacturer);
    cfg.device_model = std::move(dev.model);
    cfg.device_code = std::move(dev.device_code);
}

void set_gpu_identity(InstanceConfig& cfg, GpuIdentity gpu) {
    cfg.gpu_preset_id = std::move(gpu.preset_id);
    cfg.gpu_vendor = std::move(gpu.vendor);
    cfg.gpu_renderer = std::move(gpu.renderer);
}

} // namespace

void apply_default_identity(InstanceConfig& cfg) {
    if (!presets_allowed_under_policy(kIdentityPolicy)) {
        set_device_identity(cfg, default_device_identity_for_policy(kIdentityPolicy));
        set_gpu_identity(cfg, default_gpu_identity_for_policy(kIdentityPolicy));
        cfg.identity_overrides_enabled = false;
        return;
    }
    // Keep D17 as the default reference configuration; PresetsOptIn leaves identity_overrides_enabled=false
    // so OEM overrides are not activated until explicit user selection (S3.6 Owner Q1 & Q2).
    set_device_identity(cfg, default_reference_device_identity());
    set_gpu_identity(cfg, default_reference_gpu_identity());
    cfg.identity_overrides_enabled = default_overrides_enabled_for_policy(kIdentityPolicy);
}

void apply_baseline_identity(InstanceConfig& cfg) {
    const InstanceConfig baseline{};
    set_device_identity(cfg, DeviceIdentity{baseline.model_preset_id, baseline.device_brand,
                                            baseline.device_manufacturer, baseline.device_model,
                                            baseline.device_code});
    set_gpu_identity(cfg, GpuIdentity{baseline.gpu_preset_id, baseline.gpu_vendor, baseline.gpu_renderer});
    cfg.identity_overrides_enabled = false;
}

void normalize_instance_identity(InstanceConfig& cfg) {
    set_device_identity(cfg, normalize_device_identity(DeviceIdentity{
        cfg.model_preset_id, cfg.device_brand, cfg.device_manufacturer, cfg.device_model, cfg.device_code}));
    set_gpu_identity(cfg, normalize_gpu_identity(GpuIdentity{
        cfg.gpu_preset_id, cfg.gpu_vendor, cfg.gpu_renderer}));
    if (!presets_allowed_under_policy(kIdentityPolicy)) {
        cfg.identity_overrides_enabled = false;
    }
}

uint64_t compute_userdata_logical_bytes(uint32_t target_gb) noexcept {
    constexpr uint64_t kDecimalGB = 1000000000ULL;
    constexpr uint64_t kAlign4MiB = 4ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kMin2GiB = 2ULL * 1024ULL * 1024ULL * 1024ULL;

    const uint32_t clamped_gb = std::clamp(target_gb, 4u, 256u);
    // Monotonic OS reserve: 25% of target_gb capped at 8 GB -> preserves every milestone
    // (8->6, 16->12, 32->24, 64->56, 128->120, 256->248) without discontinuities.
    const uint32_t os_reserve_gb = std::min<uint32_t>(8u, clamped_gb / 4u);
    const uint64_t raw_bytes =
        static_cast<uint64_t>(clamped_gb - os_reserve_gb) * kDecimalGB;
    const uint64_t aligned = (raw_bytes / kAlign4MiB) * kAlign4MiB;
    return std::max(kMin2GiB, aligned);
}

uint32_t min_storage_tier_gb_for_logical_bytes(uint64_t logical_bytes) noexcept {
    for (uint32_t gb = 4u; gb <= 256u; ++gb) {
        if (compute_userdata_logical_bytes(gb) >= logical_bytes) {
            return gb;
        }
    }
    return 256u;
}

std::expected<StorageSizeInfo, std::string> ensure_userdata_sparse_size(
    const std::filesystem::path& img_path,
    uint32_t target_gb) {
    std::error_code ec;
    if (img_path.empty() || !std::filesystem::is_regular_file(img_path, ec) || ec) {
        return std::unexpected("ensure_userdata_sparse_size: missing file " + img_path.string());
    }
    const uint32_t clamped_gb = std::clamp(target_gb, 4u, 256u);
    const uint64_t target_bytes = compute_userdata_logical_bytes(clamped_gb);

    HANDLE h = CreateFileW(
        img_path.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        char buf[192];
        std::snprintf(buf, sizeof(buf), "ensure_userdata_sparse_size: CreateFileW failed (err=%lu)",
                      static_cast<unsigned long>(GetLastError()));
        return std::unexpected(std::string(buf));
    }

    DWORD br = 0u;
    (void)DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0u, nullptr, 0u, &br, nullptr);

    LARGE_INTEGER cur_size{};
    if (GetFileSizeEx(h, &cur_size) == FALSE || cur_size.QuadPart < 0) {
        const DWORD err = GetLastError();
        CloseHandle(h);
        char buf[192];
        std::snprintf(buf, sizeof(buf), "ensure_userdata_sparse_size: GetFileSizeEx failed (err=%lu)",
                      static_cast<unsigned long>(err));
        return std::unexpected(std::string(buf));
    }

    // Strictly grow-only: never truncate/shrink an existing ext4 userdata filesystem.
    if (static_cast<uint64_t>(cur_size.QuadPart) < target_bytes) {
        LARGE_INTEGER new_size{};
        new_size.QuadPart = static_cast<LONGLONG>(target_bytes);
        if (SetFilePointerEx(h, new_size, nullptr, FILE_BEGIN) == FALSE ||
            SetEndOfFile(h) == FALSE) {
            const DWORD err = GetLastError();
            CloseHandle(h);
            char buf[192];
            std::snprintf(buf, sizeof(buf), "ensure_userdata_sparse_size: SetEndOfFile(%u GB) failed (err=%lu)",
                          clamped_gb, static_cast<unsigned long>(err));
            return std::unexpected(std::string(buf));
        }
        (void)FlushFileBuffers(h);
    }
    CloseHandle(h);

    auto stats = query_sparse_stats_from_path(img_path);
    if (!stats.has_value()) {
        return std::unexpected("ensure_userdata_sparse_size: failed querying file stats after resize");
    }
    return *stats;
}

std::optional<StorageSizeInfo> query_userdata_storage_stats(
    const std::filesystem::path& img_path) noexcept {
    return query_sparse_stats_from_path(img_path);
}

std::expected<AndroidLaunchPlan, std::string> build_android_launch_plan(
    const std::filesystem::path& android_dir,
    const std::filesystem::path& kernel_path,
    const InstanceConfig& cfg,
    const std::filesystem::path& userdata_override,
    const std::filesystem::path& gms_overlay_path) {
    const auto safe_ssid = sanitize_cmdline_token(cfg.wifi_ssid, 32u);
    if (!safe_ssid.has_value()) {
        return std::unexpected("Invalid or unsafe Wi-Fi SSID for kernel cmdline: '" + cfg.wifi_ssid + "'");
    }
    const auto safe_dev_name = encode_boot_prop_value(cfg.device_name, kMaxBootIdentityShortLen);
    if (!safe_dev_name.has_value()) {
        return std::unexpected("Invalid or unsafe device_name for kernel cmdline: '" + cfg.device_name + "'");
    }
    const std::string safe_hostname = sanitize_device_name_from_display(cfg.device_name);
    const auto safe_carrier = sanitize_cmdline_token(cfg.carrier_name, 32u);
    if (!safe_carrier.has_value()) {
        return std::unexpected("Invalid or unsafe carrier_name for kernel cmdline: '" + cfg.carrier_name + "'");
    }
    if (!is_valid_mcc_mnc(cfg.mcc_mnc)) {
        return std::unexpected("Invalid mcc_mnc (expected 5-6 digits): '" + cfg.mcc_mnc + "'");
    }
    if (!is_valid_luhn_imei(cfg.imei)) {
        return std::unexpected("Invalid IMEI (expected 15-digit Luhn-valid value): '" + cfg.imei + "'");
    }

    const uint16_t effective_adb_port = cfg.adb_enabled ? cfg.adb_port : 0u;
    auto base_plan = build_android_launch_plan(android_dir, kernel_path, cfg.profile, effective_adb_port);
    if (!base_plan.has_value()) {
        return std::unexpected(base_plan.error());
    }
    AndroidLaunchPlan plan = std::move(*base_plan);

    std::error_code ec;
    if (!userdata_override.empty()) {
        if (!std::filesystem::is_regular_file(userdata_override, ec) || ec) {
            return std::unexpected("Missing instance userdata image: " + userdata_override.string());
        }
        plan.userdata_img = userdata_override;
    }

    plan.vcpu_count = std::clamp(cfg.vcpu_count, 1u, 16u);
    plan.initial_ram_mb = std::clamp(cfg.ram_mb, 512u, 16384u);
    plan.max_ram_mb = std::max(plan.initial_ram_mb * 2u, plan.max_ram_mb);
    plan.adb_port = effective_adb_port;

    // Synchronize androidboot.qiv_low_ram with actual configured guest RAM (>= 3 GiB disables Android Go low_ram
    // so Chromium and Play Services do not suffer aggressive lmkd renderer OOM kills).
    const bool want_low_ram = (plan.initial_ram_mb < 3072u);
    const std::string low_ram_from = want_low_ram ? "androidboot.qiv_low_ram=0" : "androidboot.qiv_low_ram=1";
    const std::string low_ram_to = want_low_ram ? "androidboot.qiv_low_ram=1" : "androidboot.qiv_low_ram=0";
    if (const size_t pos = plan.cmdline.find(low_ram_from); pos != std::string::npos) {
        plan.cmdline.replace(pos, low_ram_from.size(), low_ram_to);
    }

    if (!gms_overlay_path.empty()) {
        if (!kExperimentalPlayFlowEnabled) {
            return std::unexpected(
                "Experimental Google Play integration is disabled in public production builds "
                "pending licensing review.");
        }
        if (!std::filesystem::is_regular_file(gms_overlay_path, ec) || ec) {
            return std::unexpected("Missing GMS overlay image: " + gms_overlay_path.string());
        }
        plan.gms_overlay_img = gms_overlay_path;
    }

    plan.cmdline += " virt_wifi.ssid=" + *safe_ssid;
    plan.cmdline += (cfg.net_mode == NetMode::Ethernet)
                        ? " androidboot.qiv_net_mode=eth"
                        : " androidboot.qiv_net_mode=wifi";
    plan.cmdline += " androidboot.qiv_device_name=" + *safe_dev_name;
    plan.cmdline += " androidboot.qiv_hostname=" + safe_hostname;
    plan.cmdline += " androidboot.qiv_carrier=" + *safe_carrier;
    plan.cmdline += " androidboot.qiv_mcc_mnc=" + cfg.mcc_mnc;
    plan.cmdline += " androidboot.qiv_imei=" + cfg.imei;
    if (is_valid_msisdn(cfg.phone_number)) {
        plan.cmdline += " androidboot.qiv_msisdn=" + cfg.phone_number;
    }
    if (should_emit_identity_overrides(kIdentityPolicy, cfg.identity_overrides_enabled)) {
        if (const auto enc_brand = encode_boot_prop_value(cfg.device_brand, kMaxBootIdentityShortLen);
            enc_brand.has_value() && *enc_brand != "QivPlayer") {
            plan.cmdline += " androidboot.qiv_brand=" + *enc_brand;
        }
        if (const auto enc_mfr = encode_boot_prop_value(cfg.device_manufacturer, kMaxBootIdentityShortLen);
            enc_mfr.has_value() && *enc_mfr != "QivPlayer") {
            plan.cmdline += " androidboot.qiv_manufacturer=" + *enc_mfr;
        }
        if (const auto enc_model = encode_boot_prop_value(cfg.device_model, kMaxBootIdentityLongLen);
            enc_model.has_value() && *enc_model != "QivPlayer") {
            plan.cmdline += " androidboot.qiv_model=" + *enc_model;
        }
        if (const auto enc_dev = encode_boot_prop_value(cfg.device_code, kMaxBootIdentityShortLen);
            enc_dev.has_value() && *enc_dev != "qivplayer") {
            plan.cmdline += " androidboot.qiv_device=" + *enc_dev;
        }
        if (cfg.gpu_preset_id != "default" && (!cfg.gpu_vendor.empty() || !cfg.gpu_renderer.empty())) {
            if (const auto enc_gv = encode_boot_prop_value(cfg.gpu_vendor, kMaxBootIdentityShortLen); enc_gv.has_value()) {
                plan.cmdline += " androidboot.qiv_gpu_vendor=" + *enc_gv;
            }
            if (const auto enc_gr = encode_boot_prop_value(cfg.gpu_renderer, kMaxBootIdentityLongLen); enc_gr.has_value()) {
                plan.cmdline += " androidboot.qiv_gpu_renderer=" + *enc_gr;
            }
            if (const GpuModelPreset* gp = find_gpu_model_preset(cfg.gpu_preset_id); gp != nullptr) {
                if (const auto enc_bp = encode_boot_prop_value(gp->board_platform, kMaxBootIdentityShortLen); enc_bp.has_value()) {
                    plan.cmdline += " androidboot.qiv_board_platform=" + *enc_bp;
                }
                if (const auto enc_sm = encode_boot_prop_value(gp->soc_manufacturer, kMaxBootIdentityShortLen); enc_sm.has_value()) {
                    plan.cmdline += " androidboot.qiv_soc_manufacturer=" + *enc_sm;
                }
                if (const auto enc_smod = encode_boot_prop_value(gp->soc_model, kMaxBootIdentityShortLen); enc_smod.has_value()) {
                    plan.cmdline += " androidboot.qiv_soc_model=" + *enc_smod;
                }
            }
        }
    }
    const uint32_t clamped_w = std::clamp(cfg.width, 540u, 3840u);
    const uint32_t clamped_h = std::clamp(cfg.height, 540u, 3840u);
    const uint32_t clamped_dpi = std::clamp(cfg.dpi, 120u, 640u);
    const uint32_t clamped_hz = (cfg.refresh_hz == 240u || cfg.refresh_hz == 165u ||
                                 cfg.refresh_hz == 144u || cfg.refresh_hz == 120u ||
                                 cfg.refresh_hz == 90u)
                                    ? cfg.refresh_hz
                                    : 60u;
    plan.cmdline += " androidboot.qiv_width=" + std::to_string(clamped_w);
    plan.cmdline += " androidboot.qiv_height=" + std::to_string(clamped_h);
    plan.cmdline += " androidboot.qiv_dpi=" + std::to_string(clamped_dpi);
    plan.cmdline += " androidboot.qiv_refresh_hz=" + std::to_string(clamped_hz);
    if (!plan.gms_overlay_img.empty()) {
        plan.cmdline += " androidboot.qiv_gms_overlay=1";
    }
    return plan;
}

InstanceLock::InstanceLock(
    HANDLE handle,
    std::filesystem::path lock_path,
    std::string instance_id,
    std::string instance_uuid) noexcept
    : handle_(handle),
      lock_path_(std::move(lock_path)),
      instance_id_(std::move(instance_id)),
      instance_uuid_(std::move(instance_uuid)) {}

InstanceLock::~InstanceLock() {
    release();
}

InstanceLock::InstanceLock(InstanceLock&& other) noexcept
    : handle_(other.handle_),
      lock_path_(std::move(other.lock_path_)),
      instance_id_(std::move(other.instance_id_)),
      instance_uuid_(std::move(other.instance_uuid_)) {
    other.handle_ = INVALID_HANDLE_VALUE;
    other.instance_id_.clear();
    other.instance_uuid_.clear();
}

InstanceLock& InstanceLock::operator=(InstanceLock&& other) noexcept {
    if (this != &other) {
        release();
        handle_ = other.handle_;
        lock_path_ = std::move(other.lock_path_);
        instance_id_ = std::move(other.instance_id_);
        instance_uuid_ = std::move(other.instance_uuid_);
        other.handle_ = INVALID_HANDLE_VALUE;
        other.instance_id_.clear();
        other.instance_uuid_.clear();
    }
    return *this;
}

void InstanceLock::release() noexcept {
    if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
        CloseHandle(handle_);
        handle_ = INVALID_HANDLE_VALUE;
    }
    instance_id_.clear();
    instance_uuid_.clear();
}

InstanceManager::InstanceManager(std::filesystem::path instances_root)
    : root_(std::move(instances_root)) {}

std::filesystem::path InstanceManager::instance_dir(std::string_view id) const {
    if (!is_valid_instance_id(id)) {
        return {};
    }
    return root_ / std::string(id);
}

std::filesystem::path InstanceManager::config_path(std::string_view id) const {
    const auto dir = instance_dir(id);
    return dir.empty() ? std::filesystem::path{} : (dir / "instance.json");
}

std::filesystem::path InstanceManager::userdata_path(std::string_view id) const {
    const auto dir = instance_dir(id);
    return dir.empty() ? std::filesystem::path{} : (dir / "userdata.ext4.img");
}

std::filesystem::path InstanceManager::lock_path(std::string_view id) const {
    const auto dir = instance_dir(id);
    return dir.empty() ? std::filesystem::path{} : (dir / "instance.lock");
}

std::filesystem::path InstanceManager::thumbnail_path(std::string_view id) const {
    const auto dir = instance_dir(id);
    return dir.empty() ? std::filesystem::path{} : (dir / "thumb.png");
}

std::filesystem::path InstanceManager::developer_root() const {
    return root_ / ".developer";
}

std::filesystem::path InstanceManager::developer_instance_dir(std::string_view instance_uuid) const {
    if (!is_valid_instance_uuid(instance_uuid)) {
        return {};
    }
    return developer_root() / std::string(instance_uuid);
}

bool InstanceManager::has_developer_workspace(std::string_view instance_uuid) const noexcept {
    if (!is_valid_instance_uuid(instance_uuid)) {
        return false;
    }
    try {
        const auto dir = developer_instance_dir(instance_uuid);
        if (dir.empty()) {
            return false;
        }
        const DWORD attrs = GetFileAttributesW(dir.c_str());
        const DWORD err = (attrs == INVALID_FILE_ATTRIBUTES) ? GetLastError() : ERROR_SUCCESS;
        return win32_attr_implies_workspace_present(attrs, err);
    } catch (...) {
        return true;
    }
}

std::expected<uint16_t, std::string> InstanceManager::allocate_next_adb_port() const {
    std::set<uint16_t> used;
    for (const auto& inst : list_instances()) {
        if (inst.adb_port != 0u) {
            used.insert(inst.adb_port);
        }
    }
    for (uint32_t port = 5555u; port <= 65533u; port += 2u) {
        const auto p16 = static_cast<uint16_t>(port);
        if (!used.contains(p16)) {
            return p16;
        }
    }
    return std::unexpected("No free loopback ADB ports remain for a new instance");
}

std::expected<std::string, std::string> InstanceManager::make_unique_id(
    std::string_view display_name) const {
    std::string slug;
    for (char c : display_name) {
        if (c >= 'A' && c <= 'Z') {
            slug.push_back(static_cast<char>(c - 'A' + 'a'));
        } else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            slug.push_back(c);
        } else if ((c == ' ' || c == '-' || c == '_') && !slug.empty() && slug.back() != '-') {
            slug.push_back('-');
        }
        if (slug.size() >= 32u) {
            break;
        }
    }
    while (!slug.empty() && slug.back() == '-') {
        slug.pop_back();
    }
    if (slug.empty() || !is_valid_instance_id(slug)) {
        slug = "device";
    }
    std::error_code ec;
    if (!std::filesystem::exists(instance_dir(slug), ec)) {
        return slug;
    }
    for (int i = 2; i < 1000; ++i) {
        std::string cand = slug + "-" + std::to_string(i);
        if (!std::filesystem::exists(instance_dir(cand), ec)) {
            return cand;
        }
    }
    static constexpr char kHex[] = "0123456789abcdef";
    for (int attempt = 0; attempt < 32; ++attempt) {
        std::array<uint8_t, 4> rnd{};
        fill_random_bytes(rnd.data(), rnd.size());
        std::string cand = slug + "-";
        for (uint8_t b : rnd) {
            cand.push_back(kHex[(b >> 4) & 0x0Fu]);
            cand.push_back(kHex[b & 0x0Fu]);
        }
        if (is_valid_instance_id(cand) && !std::filesystem::exists(instance_dir(cand), ec)) {
            return cand;
        }
    }
    return std::unexpected("Unable to allocate unique instance directory ID");
}

std::expected<InstanceConfig, std::string> InstanceManager::ensure_default_instance(
    const std::filesystem::path& template_userdata,
    AndroidProfile default_profile,
    const qiv::shell::HardwareProfile* hardware_defaults) {
    std::error_code ec;
    const bool has_cfg = std::filesystem::is_regular_file(config_path("default"), ec) && !ec;
    const bool has_ud = std::filesystem::is_regular_file(userdata_path("default"), ec) && !ec;
    if (has_cfg && has_ud) {
        return load_instance("default");
    }
    if (has_cfg && !has_ud) {
        // Preserve existing identity/settings; only recreate the missing userdata disk cleanly.
        auto existing = load_instance("default");
        if (!existing.has_value()) {
            return std::unexpected(existing.error());
        }
        if (auto cp = copy_userdata_file(template_userdata, userdata_path("default")); !cp.has_value()) {
            return std::unexpected(cp.error());
        }
        if (existing->gms_ever_booted) {
            existing->gms_ever_booted = false;
            if (auto sv = save_instance(*existing); !sv.has_value()) {
                return std::unexpected(sv.error());
            }
        }
        return existing;
    }

    InstanceConfig cfg{};
    cfg.id = "default";
    cfg.instance_uuid = generate_instance_uuid();
    cfg.name = "QivPlayer (Default)";
    cfg.profile = default_profile;
    cfg.vcpu_count = (default_profile == AndroidProfile::Desktop) ? 4u : 2u;
    cfg.ram_mb = (default_profile == AndroidProfile::Desktop) ? 4096u : 2048u;
    cfg.storage_gb = (default_profile == AndroidProfile::Desktop) ? 64u : 16u;
    cfg.width = (default_profile == AndroidProfile::Desktop) ? 1920u : 1280u;
    cfg.height = (default_profile == AndroidProfile::Desktop) ? 1080u : 720u;
    cfg.dpi = 320u;
    cfg.refresh_hz = 60u;
    if (hardware_defaults != nullptr) {
        apply_hardware_defaults(cfg, *hardware_defaults);
    }
    cfg.device_name = "QivPlayer";
    cfg.wifi_ssid = generate_realistic_router_ssid();
    cfg.carrier_name = "T-Mobile";
    cfg.mcc_mnc = "310260";
    cfg.imei = generate_luhn_imei();
    cfg.mac_addr = generate_local_unicast_mac();
    cfg.adb_port = 5555u;
    cfg.net_mode = NetMode::Wifi;
    apply_default_identity(cfg);

    if (auto cp = copy_userdata_file(template_userdata, userdata_path("default")); !cp.has_value()) {
        return std::unexpected(cp.error());
    }
    if (auto sv = save_instance(cfg); !sv.has_value()) {
        return std::unexpected(sv.error());
    }
    return cfg;
}

std::expected<InstanceConfig, std::string> InstanceManager::create_instance(
    std::string_view display_name,
    const std::filesystem::path& template_userdata,
    AndroidProfile profile,
    const qiv::shell::HardwareProfile* hardware_defaults) {
    auto id_res = make_unique_id(display_name);
    if (!id_res.has_value()) {
        return std::unexpected(id_res.error());
    }
    auto port_res = allocate_next_adb_port();
    if (!port_res.has_value()) {
        return std::unexpected(port_res.error());
    }
    const std::string& id = *id_res;
    InstanceConfig cfg{};
    cfg.id = id;
    cfg.instance_uuid = generate_instance_uuid();
    cfg.name = display_name.empty() ? id : std::string(display_name);
    cfg.profile = profile;
    cfg.vcpu_count = (profile == AndroidProfile::Desktop) ? 4u : 2u;
    cfg.ram_mb = (profile == AndroidProfile::Desktop) ? 4096u : 2048u;
    cfg.storage_gb = (profile == AndroidProfile::Desktop) ? 64u : 16u;
    cfg.width = (profile == AndroidProfile::Desktop) ? 1920u : 1280u;
    cfg.height = (profile == AndroidProfile::Desktop) ? 1080u : 720u;
    cfg.dpi = 320u;
    cfg.refresh_hz = 60u;
    if (hardware_defaults != nullptr) {
        apply_hardware_defaults(cfg, *hardware_defaults);
    }
    cfg.device_name = resolve_device_name_from_display(cfg.name);
    cfg.wifi_ssid = generate_realistic_router_ssid();
    cfg.carrier_name = "T-Mobile";
    cfg.mcc_mnc = "310260";
    cfg.imei = generate_luhn_imei();
    cfg.mac_addr = generate_local_unicast_mac();
    cfg.adb_port = *port_res;
    cfg.net_mode = NetMode::Wifi;
    apply_default_identity(cfg);

    if (auto cp = copy_userdata_file(template_userdata, userdata_path(id)); !cp.has_value()) {
        return std::unexpected(cp.error());
    }
    if (auto sv = save_instance(cfg); !sv.has_value()) {
        return std::unexpected(sv.error());
    }
    return cfg;
}

std::expected<InstanceConfig, std::string> InstanceManager::clone_instance(
    std::string_view src_id,
    std::string_view new_display_name) {
    if (is_instance_running(src_id)) {
        return std::unexpected("Cannot clone running instance '" + std::string(src_id) + "'; power it off first");
    }
    auto src_cfg = load_instance(src_id);
    if (!src_cfg.has_value()) {
        return std::unexpected(src_cfg.error());
    }
    auto id_res = make_unique_id(new_display_name);
    if (!id_res.has_value()) {
        return std::unexpected(id_res.error());
    }
    auto port_res = allocate_next_adb_port();
    if (!port_res.has_value()) {
        return std::unexpected(port_res.error());
    }
    InstanceConfig dst = *src_cfg;
    dst.id = *id_res;
    dst.instance_uuid = generate_instance_uuid();
    dst.name = new_display_name.empty() ? dst.id : std::string(new_display_name);
    dst.device_name = resolve_device_name_from_display(dst.name);
    dst.wifi_ssid = generate_realistic_router_ssid();
    dst.imei = generate_luhn_imei();
    dst.mac_addr = generate_local_unicast_mac();
    dst.adb_port = *port_res;

    if (auto cp = copy_userdata_file(userdata_path(src_id), userdata_path(dst.id)); !cp.has_value()) {
        return std::unexpected(cp.error());
    }
    if (auto sv = save_instance(dst); !sv.has_value()) {
        return std::unexpected(sv.error());
    }
    return dst;
}

std::expected<InstanceConfig, std::string> InstanceManager::rename_instance(
    std::string_view id,
    std::string_view new_display_name) {
    if (new_display_name.empty()) {
        return std::unexpected("Instance display name cannot be empty");
    }
    auto cfg = load_instance(id);
    if (!cfg.has_value()) {
        return std::unexpected(cfg.error());
    }
    cfg->name = std::string(new_display_name);
    cfg->device_name = resolve_device_name_from_display(new_display_name);
    if (auto sv = save_instance(*cfg); !sv.has_value()) {
        return std::unexpected(sv.error());
    }
    return *cfg;
}

std::expected<void, std::string> InstanceManager::delete_instance(std::string_view id) {
    if (!is_valid_instance_id(id)) {
        return std::unexpected("Invalid instance id");
    }
    if (is_instance_running(id)) {
        return std::unexpected("Cannot delete running instance '" + std::string(id) + "'");
    }
    auto cfg = load_instance(id);
    if (!cfg.has_value()) {
        return std::unexpected(cfg.error());
    }
    if (has_developer_workspace(cfg->instance_uuid)) {
        return std::unexpected(
            "Instance has an active developer workspace; remove developer workspace first in Developer options");
    }
    const auto all = list_instances();
    const bool found = std::any_of(
        all.begin(), all.end(), [&](const InstanceConfig& c) { return c.id == id; });
    if (!found) {
        return std::unexpected("Instance not found: '" + std::string(id) + "'");
    }
    if (all.size() <= 1u) {
        return std::unexpected(
            "Cannot delete the last remaining instance; at least one instance must remain");
    }
    std::error_code ec;
    std::filesystem::remove_all(instance_dir(id), ec);
    if (ec) {
        return std::unexpected("Failed deleting instance '" + std::string(id) + "': " + ec.message());
    }
    return {};
}

std::string InstanceManager::resolve_preferred_instance_id() const {
    const auto all = list_instances();
    if (all.empty()) {
        return "default";
    }
    for (const auto& c : all) {
        if (c.id == "default") {
            return c.id;
        }
    }
    return all.front().id;
}

std::expected<InstanceConfig, std::string> InstanceManager::load_instance(std::string_view id) const {
    if (!is_valid_instance_id(id)) {
        return std::unexpected("Invalid instance id: '" + std::string(id) + "'");
    }
    std::ifstream ifs(config_path(id), std::ios::binary);
    if (!ifs.is_open()) {
        return std::unexpected("Instance not found: '" + std::string(id) + "'");
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    ifs.close();
    auto cfg = deserialize_instance_json(oss.str());
    if (!cfg.has_value()) {
        return std::unexpected(cfg.error());
    }
    if (!is_valid_instance_uuid(cfg->instance_uuid)) {
        cfg->instance_uuid = generate_instance_uuid();
        if (auto sv = save_instance(*cfg); !sv.has_value()) {
            return std::unexpected(
                "Failed persisting migrated instance_uuid for '" + cfg->id + "': " + sv.error());
        }
    }
    return cfg;
}

std::expected<InstanceConfig, std::string> InstanceManager::load_stock_instance_strict(
    std::string_view id) const {
    if (!is_valid_instance_id(id)) {
        return std::unexpected("Invalid instance id: '" + std::string(id) + "'");
    }
    const auto cfg_path = config_path(id);
    if (!is_regular_non_reparse_file(cfg_path)) {
        return std::unexpected(
            "stockMissing: missing or non-regular stock config '" + cfg_path.string() + "'");
    }
    const auto ud_path = userdata_path(id);
    if (!is_regular_non_reparse_file(ud_path)) {
        return std::unexpected(
            "stockMissing: missing or non-regular stock userdata '" + ud_path.string() + "'");
    }
    return load_instance(id);
}

std::expected<void, std::string> InstanceManager::save_instance(const InstanceConfig& cfg) const {
    if (!is_valid_instance_id(cfg.id)) {
        return std::unexpected("Invalid instance id: '" + cfg.id + "'");
    }
    std::error_code ec;
    const auto dir = instance_dir(cfg.id);
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        return std::unexpected("Failed creating instance dir: " + dir.string());
    }
    const auto final_path = config_path(cfg.id);
    static std::atomic<uint64_t> g_save_seq{0u};
    const uint64_t seq = g_save_seq.fetch_add(1u, std::memory_order_relaxed);
    const std::string tmp_name =
        "instance.json." + std::to_string(GetCurrentProcessId()) + "." +
        std::to_string(GetCurrentThreadId()) + "." + std::to_string(seq) + ".tmp";
    const auto tmp_path = dir / tmp_name;
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return std::unexpected("Failed writing " + tmp_path.string());
        }
        const std::string body = serialize_instance_json(cfg);
        ofs.write(body.data(), static_cast<std::streamsize>(body.size()));
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            std::filesystem::remove(tmp_path, ec);
            return std::unexpected("Failed flushing " + tmp_path.string());
        }
    }
    BOOL replaced = FALSE;
    for (int attempt = 0; attempt < 16; ++attempt) {
        replaced = MoveFileExW(
            tmp_path.c_str(),
            final_path.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        if (replaced != FALSE) {
            break;
        }
        const DWORD err = GetLastError();
        if (err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION) {
            break;
        }
        Sleep(5u);
    }
    if (replaced == FALSE) {
        std::filesystem::remove(tmp_path, ec);
        return std::unexpected("Failed atomically saving " + final_path.string());
    }
    return {};
}

std::vector<InstanceConfig> InstanceManager::list_instances() const {
    std::vector<InstanceConfig> out;
    std::error_code ec;
    if (!std::filesystem::is_directory(root_, ec) || ec) {
        return out;
    }
    for (const auto& entry : std::filesystem::directory_iterator(root_, ec)) {
        std::error_code entry_ec;
        if (ec || !entry.is_directory(entry_ec) || entry_ec) {
            continue;
        }
        const std::string id = entry.path().filename().string();
        if (id.empty() || id.front() == '.') {
            continue;
        }
        if (auto cfg = load_instance(id); cfg.has_value()) {
            out.push_back(std::move(*cfg));
        }
    }
    std::sort(out.begin(), out.end(), [](const InstanceConfig& a, const InstanceConfig& b) {
        if (a.id == "default") { return true; }
        if (b.id == "default") { return false; }
        return a.adb_port < b.adb_port;
    });
    return out;
}

namespace {

std::string read_instance_uuid_readonly(const std::filesystem::path& cfg_path) noexcept {
    constexpr size_t kMaxConfigReadBytes = 65536u;
    try {
        if (cfg_path.empty() || !is_regular_non_reparse_file(cfg_path)) {
            return {};
        }
        std::ifstream ifs(cfg_path, std::ios::binary);
        if (!ifs.is_open()) {
            return {};
        }
        std::string text;
        text.resize(kMaxConfigReadBytes + 1u);
        ifs.read(text.data(), static_cast<std::streamsize>(text.size()));
        const auto got = static_cast<size_t>(ifs.gcount());
        if (got == 0u || got > kMaxConfigReadBytes) {
            return {};
        }
        text.resize(got);
        FlatJsonReader reader(text);
        auto kv = reader.parse_object();
        if (!kv.has_value()) {
            return {};
        }
        const auto it = kv->find("instance_uuid");
        if (it == kv->end() || !is_valid_instance_uuid(it->second)) {
            return {};
        }
        return it->second;
    } catch (...) {
        return {};
    }
}

} // namespace

std::expected<InstanceLock, std::string> InstanceManager::acquire_lock(std::string_view id) const {
    if (!is_valid_instance_id(id)) {
        return std::unexpected("Invalid instance id");
    }
    std::error_code ec;
    std::filesystem::create_directories(instance_dir(id), ec);
    const auto lp = lock_path(id);
    const HANDLE h = CreateFileW(
        lp.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        0u, // Exclusive lock: blocks any concurrent second QivPlayer process for this instance
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return std::unexpected("Instance '" + std::string(id) + "' is already running (lock held)");
    }
    std::string uuid = read_instance_uuid_readonly(config_path(id));
    return InstanceLock(h, lp, std::string(id), std::move(uuid));
}

bool InstanceManager::is_instance_running(std::string_view id) const {
    if (!is_valid_instance_id(id)) {
        return false;
    }
    std::error_code ec;
    const auto lp = lock_path(id);
    if (!std::filesystem::exists(lp, ec)) {
        return false;
    }
    const HANDLE h = CreateFileW(
        lp.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        0u,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return true;
    }
    CloseHandle(h);
    return false;
}

InstanceStopSignal::~InstanceStopSignal() {
    release();
}

InstanceStopSignal::InstanceStopSignal(InstanceStopSignal&& other) noexcept
    : handle_(other.handle_) {
    other.handle_ = nullptr;
}

InstanceStopSignal& InstanceStopSignal::operator=(InstanceStopSignal&& other) noexcept {
    if (this != &other) {
        release();
        handle_ = other.handle_;
        other.handle_ = nullptr;
    }
    return *this;
}

bool InstanceStopSignal::is_signaled() const noexcept {
    return handle_ != nullptr && WaitForSingleObject(handle_, 0u) == WAIT_OBJECT_0;
}

void InstanceStopSignal::release() noexcept {
    if (handle_ != nullptr) {
        CloseHandle(handle_);
        handle_ = nullptr;
    }
}

std::wstring InstanceManager::stop_event_name(std::string_view id) const {
    if (!is_valid_instance_id(id)) {
        return {};
    }
    // Scope event name by normalized instances_root hash so isolated test roots never collide
    // with a user's live QivPlayer instance while matching across all processes sharing the root.
    std::error_code ec;
    const auto norm_root = std::filesystem::weakly_canonical(root_, ec);
    const std::wstring root_w = (!ec && !norm_root.empty()) ? norm_root.wstring() : root_.wstring();
    uint64_t hash = 14695981039346656037ULL;
    for (wchar_t ch : root_w) {
        const wchar_t lc = (ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch - L'A' + L'a') : ch;
        hash ^= static_cast<uint64_t>(lc);
        hash *= 1099511628211ULL;
    }
    wchar_t hex[20]{};
    (void)std::swprintf(hex, 20, L"%016llx", static_cast<unsigned long long>(hash));
    std::wstring name = L"Local\\QivPlayer_Stop_";
    name.append(hex);
    name.push_back(L'_');
    for (char c : id) {
        name.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
    }
    return name;
}

std::expected<InstanceStopSignal, std::string> InstanceManager::create_stop_signal(
    std::string_view id) const {
    const std::wstring name = stop_event_name(id);
    if (name.empty()) {
        return std::unexpected("Invalid instance id");
    }
    const HANDLE h = CreateEventW(nullptr, TRUE, FALSE, name.c_str());
    if (h == nullptr) {
        return std::unexpected("Failed creating stop signal event for instance '" + std::string(id) + "'");
    }
    (void)ResetEvent(h);
    return InstanceStopSignal(h);
}

bool InstanceManager::signal_instance_stop(std::string_view id) const noexcept {
    if (!is_valid_instance_id(id)) {
        return false;
    }
    std::wstring name;
    try {
        name = stop_event_name(id);
    } catch (...) {
        return false;
    }
    if (name.empty()) {
        return false;
    }
    const HANDLE h = OpenEventW(EVENT_MODIFY_STATE, FALSE, name.c_str());
    if (h == nullptr) {
        return false;
    }
    const BOOL ok = SetEvent(h);
    CloseHandle(h);
    return ok != FALSE;
}

std::expected<InstanceConfig, std::string> InstanceManager::rotate_instance_display(
    std::string_view id) {
    auto cfg = load_instance(id);
    if (!cfg.has_value()) {
        return std::unexpected(cfg.error());
    }
    std::swap(cfg->width, cfg->height);
    if (cfg->auto_dpi) {
        cfg->dpi = compute_recommended_dpi(cfg->width, cfg->height);
    }
    if (auto sv = save_instance(*cfg); !sv.has_value()) {
        return std::unexpected(sv.error());
    }
    return *cfg;
}

std::expected<InstanceConfig, std::string> InstanceManager::disable_gms_safe(
    std::string_view id,
    bool wipe_userdata,
    const std::filesystem::path& template_userdata) {
    if (is_instance_running(id)) {
        return std::unexpected("Power off instance '" + std::string(id) + "' before changing Google Play state");
    }
    auto cfg = load_instance(id);
    if (!cfg.has_value()) {
        return std::unexpected(cfg.error());
    }
    if (cfg->gms_ever_booted && !wipe_userdata) {
        return std::unexpected(
            "Instance '" + cfg->name +
            "' has already booted with Google Play Store. To return to pure GMS-free AOSP without "
            "orphaned /data/app packages, confirm userdata wipe or create a fresh GMS-free instance.");
    }
    if (wipe_userdata) {
        if (auto cp = copy_userdata_file(template_userdata, userdata_path(id)); !cp.has_value()) {
            return std::unexpected(cp.error());
        }
        cfg->gms_ever_booted = false;
    }
    cfg->gms_enabled = false;
    if (auto sv = save_instance(*cfg); !sv.has_value()) {
        return std::unexpected(sv.error());
    }
    return *cfg;
}

} // namespace qiv::app
