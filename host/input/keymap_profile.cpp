// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "input/keymap_profile.hpp"

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace qiv::input {

namespace {

class JsonScanner {
public:
    explicit JsonScanner(std::string_view src) noexcept : src_(src) {}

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
        if (pos_ >= src_.size() || src_[pos_] != '"') {
            return std::unexpected("Expected JSON string");
        }
        ++pos_;
        std::string out;
        while (pos_ < src_.size()) {
            const char c = src_[pos_++];
            if (c == '"') {
                return out;
            }
            if (c == '\\') {
                if (pos_ >= src_.size()) {
                    return std::unexpected("Unterminated escape in JSON string");
                }
                const char esc = src_[pos_++];
                switch (esc) {
                    case '"': case '\\': case '/': out.push_back(esc); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    default: return std::unexpected("Unsupported escape sequence in JSON string");
                }
            } else if (static_cast<unsigned char>(c) < 0x20u) {
                return std::unexpected("Control character inside JSON string");
            } else {
                out.push_back(c);
            }
            if (out.size() > 1024u) {
                return std::unexpected("JSON string exceeds maximum key length");
            }
        }
        return std::unexpected("Unterminated JSON string");
    }

    std::expected<double, std::string> parse_number() {
        skip_ws();
        const size_t start = pos_;
        if (pos_ < src_.size() && (src_[pos_] == '-' || src_[pos_] == '+')) {
            ++pos_;
        }
        bool has_digits = false;
        while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
            has_digits = true;
            ++pos_;
        }
        if (pos_ < src_.size() && src_[pos_] == '.') {
            ++pos_;
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
                has_digits = true;
                ++pos_;
            }
        }
        if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == '-' || src_[pos_] == '+')) {
                ++pos_;
            }
            bool exp_digits = false;
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
                exp_digits = true;
                ++pos_;
            }
            if (!exp_digits) {
                return std::unexpected("Malformed exponent in JSON number");
            }
        }
        if (!has_digits) {
            return std::unexpected("Expected JSON number");
        }
        const std::string token(src_.substr(start, pos_ - start));
        char* end_ptr = nullptr;
        const double val = std::strtod(token.c_str(), &end_ptr);
        if (end_ptr == nullptr || *end_ptr != '\0' || !std::isfinite(val)) {
            return std::unexpected("Invalid or non-finite JSON number");
        }
        return val;
    }

private:
    std::string_view src_;
    size_t pos_ = 0u;
};

[[nodiscard]] bool in_unit_range(double v) noexcept {
    return std::isfinite(v) && v >= 0.0 && v <= 1.0;
}

[[nodiscard]] std::expected<void, std::string> parse_slot_object(JsonScanner& sc, KeymapProfile& out) {
    if (!sc.consume('{')) {
        return std::unexpected("Expected '{' for slot binding");
    }
    int slot_idx = -1;
    uint32_t vk = 0u;
    double x = -1.0;
    double y = -1.0;

    bool first = true;
    while (true) {
        sc.skip_ws();
        if (sc.peek() == '}') {
            (void)sc.consume('}');
            break;
        }
        if (!first && !sc.consume(',')) {
            return std::unexpected("Expected ',' in slot binding object");
        }
        first = false;

        auto key_res = sc.parse_string();
        if (!key_res.has_value()) {
            return std::unexpected(key_res.error());
        }
        if (!sc.consume(':')) {
            return std::unexpected("Expected ':' after slot binding key");
        }
        auto val_res = sc.parse_number();
        if (!val_res.has_value()) {
            return std::unexpected(val_res.error());
        }
        const double v = *val_res;
        if (*key_res == "slot") {
            if (v < 2.0 || v > 9.0 || std::floor(v) != v) {
                return std::unexpected("Slot index must be integer in [2, 9]");
            }
            slot_idx = static_cast<int>(v);
        } else if (*key_res == "vk") {
            if (v < 1.0 || v > 255.0 || std::floor(v) != v) {
                return std::unexpected("Virtual-key code must be integer in [1, 255]");
            }
            vk = static_cast<uint32_t>(v);
        } else if (*key_res == "x") {
            if (!in_unit_range(v)) {
                return std::unexpected("Slot x coordinate must be in [0.0, 1.0]");
            }
            x = v;
        } else if (*key_res == "y") {
            if (!in_unit_range(v)) {
                return std::unexpected("Slot y coordinate must be in [0.0, 1.0]");
            }
            y = v;
        } else {
            return std::unexpected("Unknown field in slot binding: " + *key_res);
        }
    }

    if (slot_idx < 2 || slot_idx > 9 || vk == 0u || !in_unit_range(x) || !in_unit_range(y)) {
        return std::unexpected("Incomplete slot binding (requires slot, vk, x, y)");
    }
    const size_t idx = static_cast<size_t>(slot_idx - 2);
    out.slot_bindings[idx] = KeyTapBinding{vk, static_cast<float>(x), static_cast<float>(y)};
    return {};
}

} // namespace

KeymapProfile default_fps_profile() noexcept {
    KeymapProfile p{};
    // Sensible default mobile FPS layout for Slots 2..9 (user-overridable via --keymap JSON).
    p.slot_bindings[0] = {0x20u /*VK_SPACE: Jump*/,   0.92f, 0.72f}; // Slot 2
    p.slot_bindings[1] = {0x52u /*R: Reload*/,        0.84f, 0.84f}; // Slot 3
    p.slot_bindings[2] = {0x43u /*C: Crouch*/,        0.92f, 0.88f}; // Slot 4
    p.slot_bindings[3] = {0x45u /*E: Interact*/,      0.76f, 0.62f}; // Slot 5
    p.slot_bindings[4] = {0x31u /*1: Primary*/,       0.45f, 0.90f}; // Slot 6
    p.slot_bindings[5] = {0x32u /*2: Secondary*/,     0.55f, 0.90f}; // Slot 7
    return p;
}

std::expected<KeymapProfile, std::string> parse_keymap_json(std::string_view json) {
    if (json.empty() || json.size() > KeymapProfile::kMaxJsonBytes) {
        return std::unexpected("Keymap JSON must be between 1 and 262144 bytes");
    }

    KeymapProfile out = default_fps_profile();
    JsonScanner sc(json);
    if (!sc.consume('{')) {
        return std::unexpected("Keymap JSON must start with '{'");
    }

    bool first = true;
    while (true) {
        sc.skip_ws();
        if (sc.peek() == '}') {
            (void)sc.consume('}');
            break;
        }
        if (!first && !sc.consume(',')) {
            return std::unexpected("Expected ',' between top-level keymap fields");
        }
        first = false;

        auto key_res = sc.parse_string();
        if (!key_res.has_value()) {
            return std::unexpected(key_res.error());
        }
        if (!sc.consume(':')) {
            return std::unexpected("Expected ':' after keymap field name");
        }

        const std::string& k = *key_res;
        if (k == "slots") {
            out.slot_bindings = {};
            if (!sc.consume('[')) {
                return std::unexpected("Expected '[' for slots array");
            }
            bool first_slot = true;
            size_t count = 0u;
            while (true) {
                sc.skip_ws();
                if (sc.peek() == ']') {
                    (void)sc.consume(']');
                    break;
                }
                if (!first_slot && !sc.consume(',')) {
                    return std::unexpected("Expected ',' in slots array");
                }
                first_slot = false;
                if (++count > KeymapProfile::kMaxTapSlots) {
                    return std::unexpected("Too many slot bindings (max 8 for Slots 2..9)");
                }
                auto sres = parse_slot_object(sc, out);
                if (!sres.has_value()) {
                    return std::unexpected(sres.error());
                }
            }
            continue;
        }

        auto num_res = sc.parse_number();
        if (!num_res.has_value()) {
            return std::unexpected(num_res.error());
        }
        const double v = *num_res;
        if (k == "toggle_aim_vk") {
            if (v < 1.0 || v > 255.0 || std::floor(v) != v) {
                return std::unexpected("toggle_aim_vk must be integer in [1, 255]");
            }
            out.toggle_aim_vk = static_cast<uint32_t>(v);
        } else if (k == "wasd_center_x") {
            if (!in_unit_range(v)) {
                return std::unexpected("wasd_center_x out of [0.0, 1.0]");
            }
            out.wasd_center_x = static_cast<float>(v);
        } else if (k == "wasd_center_y") {
            if (!in_unit_range(v)) {
                return std::unexpected("wasd_center_y out of [0.0, 1.0]");
            }
            out.wasd_center_y = static_cast<float>(v);
        } else if (k == "wasd_radius") {
            if (!std::isfinite(v) || v <= 0.0 || v > 0.45) {
                return std::unexpected("wasd_radius out of (0.0, 0.45]");
            }
            out.wasd_radius = static_cast<float>(v);
        } else if (k == "aim_anchor_x") {
            if (!in_unit_range(v)) {
                return std::unexpected("aim_anchor_x out of [0.0, 1.0]");
            }
            out.aim_anchor_x = static_cast<float>(v);
        } else if (k == "aim_anchor_y") {
            if (!in_unit_range(v)) {
                return std::unexpected("aim_anchor_y out of [0.0, 1.0]");
            }
            out.aim_anchor_y = static_cast<float>(v);
        } else if (k == "aim_sensitivity") {
            if (!std::isfinite(v) || v <= 0.0 || v > 0.1) {
                return std::unexpected("aim_sensitivity out of (0.0, 0.1]");
            }
            out.aim_sensitivity = static_cast<float>(v);
        } else if (k == "aim_margin") {
            if (!std::isfinite(v) || v < 0.01 || v > 0.45) {
                return std::unexpected("aim_margin out of [0.01, 0.45]");
            }
            out.aim_margin = static_cast<float>(v);
        } else {
            return std::unexpected("Unknown keymap field: " + k);
        }
    }

    sc.skip_ws();
    if (!sc.eof()) {
        return std::unexpected("Unexpected trailing tokens after keymap JSON object");
    }
    return out;
}

std::expected<KeymapProfile, std::string> load_keymap_file(const std::filesystem::path& path) {
    std::error_code ec;
    const auto sz = std::filesystem::file_size(path, ec);
    if (ec || sz == 0u || sz > KeymapProfile::kMaxJsonBytes) {
        return std::unexpected("Keymap file missing, empty, or exceeds 256 KiB: " + path.string());
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        return std::unexpected("Failed opening keymap file: " + path.string());
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return parse_keymap_json(ss.str());
}

std::string serialize_keymap_json(const KeymapProfile& profile) {
    const uint32_t toggle_vk = std::clamp(profile.toggle_aim_vk, 1u, 255u);
    const float wasd_x = std::clamp(profile.wasd_center_x, 0.0f, 1.0f);
    const float wasd_y = std::clamp(profile.wasd_center_y, 0.0f, 1.0f);
    const float wasd_r = std::clamp(profile.wasd_radius, 0.01f, 0.45f);
    const float aim_x = std::clamp(profile.aim_anchor_x, 0.0f, 1.0f);
    const float aim_y = std::clamp(profile.aim_anchor_y, 0.0f, 1.0f);
    const float aim_s = std::clamp(profile.aim_sensitivity, 0.0001f, 0.1f);
    const float aim_m = std::clamp(profile.aim_margin, 0.01f, 0.45f);

    char hdr[512]{};
    (void)std::snprintf(
        hdr, sizeof(hdr),
        "{\n"
        "  \"toggle_aim_vk\": %u,\n"
        "  \"wasd_center_x\": %.4f,\n"
        "  \"wasd_center_y\": %.4f,\n"
        "  \"wasd_radius\": %.4f,\n"
        "  \"aim_anchor_x\": %.4f,\n"
        "  \"aim_anchor_y\": %.4f,\n"
        "  \"aim_sensitivity\": %.6f,\n"
        "  \"aim_margin\": %.4f,\n"
        "  \"slots\": [",
        toggle_vk,
        static_cast<double>(wasd_x),
        static_cast<double>(wasd_y),
        static_cast<double>(wasd_r),
        static_cast<double>(aim_x),
        static_cast<double>(aim_y),
        static_cast<double>(aim_s),
        static_cast<double>(aim_m));

    std::string out(hdr);
    bool first = true;
    for (size_t i = 0u; i < KeymapProfile::kMaxTapSlots; ++i) {
        const auto& s = profile.slot_bindings[i];
        if (s.win_vk == 0u || s.win_vk > 255u) {
            continue;
        }
        if (!first) {
            out += ",";
        }
        first = false;
        char row[160]{};
        (void)std::snprintf(
            row, sizeof(row),
            "\n    {\"slot\": %u, \"vk\": %u, \"x\": %.4f, \"y\": %.4f}",
            static_cast<unsigned>(i + 2u),
            s.win_vk,
            static_cast<double>(std::clamp(s.x, 0.0f, 1.0f)),
            static_cast<double>(std::clamp(s.y, 0.0f, 1.0f)));
        out += row;
    }
    if (!first) {
        out += "\n  ";
    }
    out += "]\n}\n";
    return out;
}

std::expected<void, std::string> save_keymap_file(
    const std::filesystem::path& path,
    const KeymapProfile& profile) {
    if (path.empty()) {
        return std::unexpected("Keymap output path is empty");
    }
    std::error_code ec;
    if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    const std::string json = serialize_keymap_json(profile);
    std::filesystem::path tmp = path;
    tmp += L".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            return std::unexpected("Failed opening temporary keymap file: " + tmp.string());
        }
        ofs.write(json.data(), static_cast<std::streamsize>(json.size()));
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            std::filesystem::remove(tmp, ec);
            return std::unexpected("Failed writing temporary keymap file: " + tmp.string());
        }
    }
    if (MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == FALSE) {
        std::filesystem::remove(tmp, ec);
        return std::unexpected("Failed committing keymap file: " + path.string());
    }
    return {};
}

std::optional<std::string> sanitize_keymap_profile_name(std::string_view raw) {
    size_t start = 0u;
    size_t end = raw.size();
    while (start < end && raw[start] == ' ') {
        ++start;
    }
    while (end > start && raw[end - 1u] == ' ') {
        --end;
    }
    const std::string_view trimmed = raw.substr(start, end - start);
    if (trimmed.empty() || trimmed.size() > 40u || trimmed == "." || trimmed == "..") {
        return std::nullopt;
    }
    for (char c : trimmed) {
        const bool ok = (c >= 'A' && c <= 'Z') ||
                        (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') ||
                        c == ' ' || c == '_' || c == '-';
        if (!ok) {
            return std::nullopt;
        }
    }
    return std::string(trimmed);
}

bool is_reserved_keymap_profile_name(std::string_view raw) noexcept {
    size_t start = 0u;
    size_t end = raw.size();
    while (start < end && raw[start] == ' ') {
        ++start;
    }
    while (end > start && raw[end - 1u] == ' ') {
        --end;
    }
    const std::string_view trimmed = raw.substr(start, end - start);
    constexpr std::string_view kReserved = "default fps";
    if (trimmed.size() != kReserved.size()) {
        return false;
    }
    for (size_t i = 0u; i < trimmed.size(); ++i) {
        const char c = (trimmed[i] >= 'A' && trimmed[i] <= 'Z')
                           ? static_cast<char>(trimmed[i] - 'A' + 'a')
                           : trimmed[i];
        if (c != kReserved[i]) {
            return false;
        }
    }
    return true;
}

std::filesystem::path default_keymaps_dir() {
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (len > 0u && len < MAX_PATH) {
        return std::filesystem::path(buf) / "QivPlayer" / "keymaps";
    }
    return std::filesystem::current_path() / "keymaps";
}

std::vector<std::string> list_keymap_profiles(const std::filesystem::path& dir) {
    std::vector<std::string> out;
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec) || ec) {
        return out;
    }
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) {
            break;
        }
        if (!entry.is_regular_file(ec) || ec) {
            continue;
        }
        const auto ext = entry.path().extension().string();
        if (ext != ".json" && ext != ".JSON") {
            continue;
        }
        const auto clean = sanitize_keymap_profile_name(entry.path().stem().string());
        if (clean.has_value() && !is_reserved_keymap_profile_name(*clean)) {
            out.push_back(*clean);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::string format_vk_label(uint32_t win_vk) {
    if (win_vk == 0u) {
        return "--";
    }
    if ((win_vk >= 'A' && win_vk <= 'Z') || (win_vk >= '0' && win_vk <= '9')) {
        return std::string(1u, static_cast<char>(win_vk));
    }
    if (win_vk >= 0x70u && win_vk <= 0x7Bu) {
        return "F" + std::to_string(win_vk - 0x70u + 1u);
    }
    switch (win_vk) {
        case 0x01u: return "LMB";
        case 0x02u: return "RMB";
        case 0x04u: return "MMB";
        case 0x05u: return "X1";
        case 0x06u: return "X2";
        case 0x08u: return "Bksp";
        case 0x09u: return "Tab";
        case 0x0Du: return "Enter";
        case 0x10u: case 0xA0u: case 0xA1u: return "Shift";
        case 0x11u: case 0xA2u: case 0xA3u: return "Ctrl";
        case 0x12u: case 0xA4u: case 0xA5u: return "Alt";
        case 0x14u: return "Caps";
        case 0x1Bu: return "Esc";
        case 0x20u: return "Space";
        case 0x25u: return "Left";
        case 0x26u: return "Up";
        case 0x27u: return "Right";
        case 0x28u: return "Down";
        case 0xBAu: return ";";
        case 0xBBu: return "=";
        case 0xBCu: return ",";
        case 0xBDu: return "-";
        case 0xBEu: return ".";
        case 0xBFu: return "/";
        case 0xC0u: return "`";
        case 0xDBu: return "[";
        case 0xDCu: return "\\";
        case 0xDDu: return "]";
        case 0xDEu: return "'";
        default: break;
    }
    char buf[16]{};
    (void)std::snprintf(buf, sizeof(buf), "K%02X", win_vk);
    return std::string(buf);
}

} // namespace qiv::input
