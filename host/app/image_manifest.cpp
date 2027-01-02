// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Host preflight reader & ABI verifier for staged Android IMAGE_MANIFEST.json (Phase 7A.5 S5.4).
//
// Traceability only, not a security boundary: whoever can replace an Android image on disk can
// replace IMAGE_MANIFEST.json.
#include "app/image_manifest.hpp"

#include <qiv/abi/qiv_asg_abi.h>
#include "qiv_gralloc_handle.h"
#include "vk_qiv_opcodes.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <format>
#include <fstream>
#include <limits>
#include <sstream>
#include <unordered_map>

#ifndef QIV_RENDER_CONTROL_ABI_SHA256
#error "QIV_RENDER_CONTROL_ABI_SHA256 must be defined by CMake from renderControl_qiv_opcodes.h"
#endif

namespace qiv::app {
namespace {

constexpr size_t kMaxManifestFileBytes = 1024u * 1024u; // 1 MiB safety cap
constexpr size_t kMaxJsonNestingDepth = 16u;
constexpr size_t kMaxJsonArrayElements = 256u;

[[nodiscard]] std::string to_lower_ascii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (const char ch : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

[[nodiscard]] bool is_hex_string(std::string_view sv, size_t expected_len) noexcept {
    if (sv.size() != expected_len) {
        return false;
    }
    return std::all_of(sv.begin(), sv.end(), [](char ch) {
        return std::isxdigit(static_cast<unsigned char>(ch)) != 0;
    });
}

[[nodiscard]] std::optional<uint64_t> parse_hex_u64(std::string_view sv) noexcept {
    if (sv.size() < 3u || sv[0] != '0' || (sv[1] != 'x' && sv[1] != 'X')) {
        return std::nullopt;
    }
    const std::string_view hex = sv.substr(2u);
    if (hex.empty() || hex.size() > 16u) {
        return std::nullopt;
    }
    uint64_t val = 0ULL;
    const auto [ptr, ec] = std::from_chars(hex.data(), hex.data() + hex.size(), val, 16);
    if (ec != std::errc{} || ptr != hex.data() + hex.size()) {
        return std::nullopt;
    }
    return val;
}

[[nodiscard]] std::optional<uint32_t> parse_uint32_token(std::string_view sv) noexcept {
    if (sv.empty()) {
        return std::nullopt;
    }
    uint64_t val = 0ULL;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val, 10);
    if (ec != std::errc{} || ptr != sv.data() + sv.size() ||
        val > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())) {
        return std::nullopt;
    }
    return static_cast<uint32_t>(val);
}

struct JsonValue {
    enum class Kind { Null, Bool, Number, String, Array, Object };
    Kind kind = Kind::Null;
    bool bool_val = false;
    std::string str_val;
    std::vector<JsonValue> arr_val;
    std::unordered_map<std::string, JsonValue> obj_val;
};

class MiniJsonParser {
public:
    explicit MiniJsonParser(std::string_view src) noexcept : src_(src) {}

    [[nodiscard]] std::expected<JsonValue, std::string> parse_root() {
        skip_ws();
        auto val = parse_value(0u);
        if (!val.has_value()) {
            return std::unexpected(val.error());
        }
        skip_ws();
        if (pos_ != src_.size()) {
            return std::unexpected("Unexpected trailing data in IMAGE_MANIFEST.json.");
        }
        return val;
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

    [[nodiscard]] std::expected<std::string, std::string> parse_string() {
        if (pos_ >= src_.size() || src_[pos_] != '"') {
            return std::unexpected("Expected JSON string in IMAGE_MANIFEST.json.");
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
                    return std::unexpected("Unterminated escape in IMAGE_MANIFEST.json.");
                }
                const char esc = src_[pos_++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        if (pos_ + 4u > src_.size()) {
                            return std::unexpected("Truncated \\u escape in IMAGE_MANIFEST.json.");
                        }
                        const std::string_view hex = src_.substr(pos_, 4u);
                        if (!is_hex_string(hex, 4u)) {
                            return std::unexpected("Invalid \\u escape in IMAGE_MANIFEST.json.");
                        }
                        uint32_t cp = 0u;
                        (void)std::from_chars(hex.data(), hex.data() + hex.size(), cp, 16);
                        out.push_back(cp < 0x80u ? static_cast<char>(cp) : '?');
                        pos_ += 4u;
                        break;
                    }
                    default:
                        return std::unexpected("Invalid escape sequence in IMAGE_MANIFEST.json.");
                }
            } else if (static_cast<unsigned char>(c) < 0x20u) {
                return std::unexpected("Unescaped control character in IMAGE_MANIFEST.json string.");
            } else {
                out.push_back(c);
            }
        }
        return std::unexpected("Unterminated JSON string in IMAGE_MANIFEST.json.");
    }

    [[nodiscard]] std::expected<JsonValue, std::string> parse_object(size_t depth) {
        ++pos_; // consume '{'
        JsonValue val{};
        val.kind = JsonValue::Kind::Object;
        skip_ws();
        if (pos_ < src_.size() && src_[pos_] == '}') {
            ++pos_;
            return val;
        }
        while (pos_ < src_.size()) {
            skip_ws();
            auto key = parse_string();
            if (!key.has_value()) {
                return std::unexpected(key.error());
            }
            skip_ws();
            if (pos_ >= src_.size() || src_[pos_] != ':') {
                return std::unexpected("Expected ':' after object key in IMAGE_MANIFEST.json.");
            }
            ++pos_;
            skip_ws();
            auto child = parse_value(depth + 1u);
            if (!child.has_value()) {
                return std::unexpected(child.error());
            }
            val.obj_val.insert_or_assign(std::move(*key), std::move(*child));
            skip_ws();
            if (pos_ < src_.size() && src_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < src_.size() && src_[pos_] == '}') {
                ++pos_;
                return val;
            }
            return std::unexpected("Expected ',' or '}' in IMAGE_MANIFEST.json object.");
        }
        return std::unexpected("Unterminated JSON object in IMAGE_MANIFEST.json.");
    }

    [[nodiscard]] std::expected<JsonValue, std::string> parse_array(size_t depth) {
        ++pos_; // consume '['
        JsonValue val{};
        val.kind = JsonValue::Kind::Array;
        skip_ws();
        if (pos_ < src_.size() && src_[pos_] == ']') {
            ++pos_;
            return val;
        }
        while (pos_ < src_.size()) {
            skip_ws();
            auto elem = parse_value(depth + 1u);
            if (!elem.has_value()) {
                return std::unexpected(elem.error());
            }
            if (val.arr_val.size() >= kMaxJsonArrayElements) {
                return std::unexpected("JSON array exceeds maximum element cap in IMAGE_MANIFEST.json.");
            }
            val.arr_val.push_back(std::move(*elem));
            skip_ws();
            if (pos_ < src_.size() && src_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < src_.size() && src_[pos_] == ']') {
                ++pos_;
                return val;
            }
            return std::unexpected("Expected ',' or ']' in IMAGE_MANIFEST.json array.");
        }
        return std::unexpected("Unterminated JSON array in IMAGE_MANIFEST.json.");
    }

    [[nodiscard]] std::expected<JsonValue, std::string> parse_value(size_t depth) {
        if (depth > kMaxJsonNestingDepth) {
            return std::unexpected("JSON nesting too deep in IMAGE_MANIFEST.json.");
        }
        skip_ws();
        if (pos_ >= src_.size()) {
            return std::unexpected("Unexpected end of IMAGE_MANIFEST.json.");
        }
        const char c = src_[pos_];
        if (c == '{') {
            return parse_object(depth);
        }
        if (c == '[') {
            return parse_array(depth);
        }
        if (c == '"') {
            auto s = parse_string();
            if (!s.has_value()) {
                return std::unexpected(s.error());
            }
            JsonValue val{};
            val.kind = JsonValue::Kind::String;
            val.str_val = std::move(*s);
            return val;
        }
        if (src_.substr(pos_).starts_with("true")) {
            pos_ += 4u;
            JsonValue val{};
            val.kind = JsonValue::Kind::Bool;
            val.bool_val = true;
            return val;
        }
        if (src_.substr(pos_).starts_with("false")) {
            pos_ += 5u;
            JsonValue val{};
            val.kind = JsonValue::Kind::Bool;
            val.bool_val = false;
            return val;
        }
        if (src_.substr(pos_).starts_with("null")) {
            pos_ += 4u;
            return JsonValue{};
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            const size_t start = pos_;
            if (src_[pos_] == '-') {
                ++pos_;
            }
            const size_t digits_start = pos_;
            while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_])) != 0) {
                ++pos_;
            }
            if (pos_ == digits_start) {
                return std::unexpected("Malformed number in IMAGE_MANIFEST.json.");
            }
            if (pos_ < src_.size() && src_[pos_] == '.') {
                ++pos_;
                while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_])) != 0) {
                    ++pos_;
                }
            }
            if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
                ++pos_;
                if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) {
                    ++pos_;
                }
                while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_])) != 0) {
                    ++pos_;
                }
            }
            JsonValue val{};
            val.kind = JsonValue::Kind::Number;
            val.str_val = std::string(src_.substr(start, pos_ - start));
            return val;
        }
        return std::unexpected("Unexpected token in IMAGE_MANIFEST.json.");
    }

    std::string_view src_;
    size_t pos_ = 0u;
};

[[nodiscard]] const JsonValue* find_field(const JsonValue& obj, const std::string& key) noexcept {
    if (obj.kind != JsonValue::Kind::Object) {
        return nullptr;
    }
    const auto it = obj.obj_val.find(key);
    return (it == obj.obj_val.end()) ? nullptr : &it->second;
}

} // namespace

ImageAbi host_image_abi() {
    ImageAbi abi{};
    abi.asg = static_cast<uint32_t>(QIV_ASG_VERSION);
    abi.vk_wire = static_cast<uint32_t>(QIV_VK_WIRE_PROTOCOL_VERSION);
    abi.vk_opcode_hash = static_cast<uint64_t>(QIV_VK_OPCODE_TABLE_HASH);
    abi.gralloc_handle_ints = static_cast<uint32_t>(QIV_GRALLOC_HANDLE_NUM_INTS);
    abi.render_control_sha256 = to_lower_ascii(QIV_RENDER_CONTROL_ABI_SHA256);
    return abi;
}

std::string abi_mismatch(
    const ImageAbi& image,
    const ImageAbi& host,
    std::string_view image_commit) {
    const std::string_view commit_label = image_commit.empty() ? "unknown" : image_commit;
    const auto format_line = [&](std::string_view what, std::string_view have, std::string_view want) {
        return std::format(
            "This Android image does not match this QivPlayer build: {} is {} in the image "
            "(built from {}), and this build needs {}.",
            what, have, commit_label, want);
    };

    if (image.asg != host.asg) {
        return format_line(
            "the graphics control ring version",
            std::to_string(image.asg),
            std::to_string(host.asg));
    }
    if (image.vk_wire != host.vk_wire) {
        return format_line(
            "the Vulkan wire version",
            std::to_string(image.vk_wire),
            std::to_string(host.vk_wire));
    }
    if (image.vk_opcode_hash != host.vk_opcode_hash) {
        return format_line(
            "the Vulkan opcode table",
            std::format("0x{:016x}", image.vk_opcode_hash),
            std::format("0x{:016x}", host.vk_opcode_hash));
    }
    if (image.gralloc_handle_ints != host.gralloc_handle_ints) {
        return format_line(
            "the buffer handle size",
            std::to_string(image.gralloc_handle_ints),
            std::to_string(host.gralloc_handle_ints));
    }
    const std::string image_rc = to_lower_ascii(image.render_control_sha256);
    const std::string host_rc = to_lower_ascii(host.render_control_sha256);
    if (image_rc != host_rc) {
        return format_line(
            "the renderControl opcode table",
            image_rc.empty() ? "<missing>" : std::string_view(image_rc),
            host_rc);
    }
    return {};
}

std::expected<ImageManifest, std::string> parse_image_manifest(std::string_view json) {
    if (json.empty()) {
        return std::unexpected("IMAGE_MANIFEST.json is empty.");
    }
    if (json.size() > kMaxManifestFileBytes) {
        return std::unexpected("IMAGE_MANIFEST.json exceeds maximum allowed size.");
    }

    MiniJsonParser parser(json);
    auto root_res = parser.parse_root();
    if (!root_res.has_value()) {
        return std::unexpected(root_res.error());
    }
    const JsonValue& root = *root_res;
    if (root.kind != JsonValue::Kind::Object) {
        return std::unexpected("IMAGE_MANIFEST.json root must be a JSON object.");
    }

    ImageManifest out{};

    const JsonValue* schema_v = find_field(root, "schema");
    if (schema_v == nullptr || schema_v->kind != JsonValue::Kind::Number) {
        return std::unexpected("IMAGE_MANIFEST.json is missing numeric field 'schema'.");
    }
    const auto schema_num = parse_uint32_token(schema_v->str_val);
    if (!schema_num.has_value() || *schema_num != kImageManifestSchemaVersion) {
        return std::unexpected(
            "Unsupported IMAGE_MANIFEST.json schema version (expected 1).");
    }
    out.schema = *schema_num;

    const JsonValue* commit_v = find_field(root, "repo_commit");
    if (commit_v == nullptr || commit_v->kind != JsonValue::Kind::String || commit_v->str_val.empty()) {
        return std::unexpected("IMAGE_MANIFEST.json is missing string field 'repo_commit'.");
    }
    out.repo_commit = commit_v->str_val;

    if (const JsonValue* dirty_v = find_field(root, "repo_dirty");
        dirty_v != nullptr && dirty_v->kind == JsonValue::Kind::Bool) {
        out.repo_dirty = dirty_v->bool_val;
    }

    const JsonValue* flavour_v = find_field(root, "flavour");
    if (flavour_v == nullptr || flavour_v->kind != JsonValue::Kind::String ||
        (flavour_v->str_val != "dev" && flavour_v->str_val != "shipping")) {
        return std::unexpected("IMAGE_MANIFEST.json field 'flavour' must be 'dev' or 'shipping'.");
    }
    out.flavour = flavour_v->str_val;

    if (const JsonValue* lunch_v = find_field(root, "lunch_target");
        lunch_v != nullptr && lunch_v->kind == JsonValue::Kind::String) {
        out.lunch_target = lunch_v->str_val;
    }

    if (const JsonValue* kernel_v = find_field(root, "kernel");
        kernel_v != nullptr && kernel_v->kind == JsonValue::Kind::Object) {
        if (const JsonValue* kf_v = find_field(*kernel_v, "flavour");
            kf_v != nullptr && kf_v->kind == JsonValue::Kind::String) {
            out.kernel_flavour = kf_v->str_val;
        }
    }

    if (const JsonValue* signing_v = find_field(root, "signing");
        signing_v != nullptr && signing_v->kind == JsonValue::Kind::Object) {
        if (const JsonValue* sk_v = find_field(*signing_v, "kind");
            sk_v != nullptr && sk_v->kind == JsonValue::Kind::String) {
            out.signing_kind = sk_v->str_val;
        }
        if (const JsonValue* certs_v = find_field(*signing_v, "cert_sha256"); certs_v != nullptr) {
            if (certs_v->kind != JsonValue::Kind::Array) {
                return std::unexpected("IMAGE_MANIFEST.json field 'signing.cert_sha256' must be an array.");
            }
            if (certs_v->arr_val.size() > 64u) {
                return std::unexpected("IMAGE_MANIFEST.json field 'signing.cert_sha256' exceeds maximum entry count.");
            }
            out.signing_cert_sha256.reserve(certs_v->arr_val.size());
            for (const auto& item : certs_v->arr_val) {
                if (item.kind != JsonValue::Kind::String) {
                    return std::unexpected("IMAGE_MANIFEST.json field 'signing.cert_sha256' must contain only strings.");
                }
                out.signing_cert_sha256.push_back(to_lower_ascii(item.str_val));
            }
        }
    }

    const JsonValue* abi_v = find_field(root, "abi");
    if (abi_v == nullptr || abi_v->kind != JsonValue::Kind::Object) {
        return std::unexpected("IMAGE_MANIFEST.json is missing object field 'abi'.");
    }

    const JsonValue* asg_v = find_field(*abi_v, "asg");
    const JsonValue* vk_wire_v = find_field(*abi_v, "vk_wire");
    const JsonValue* vk_hash_v = find_field(*abi_v, "vk_opcode_hash");
    const JsonValue* gralloc_v = find_field(*abi_v, "gralloc_handle_ints");
    const JsonValue* rc_sha_v = find_field(*abi_v, "render_control_sha256");

    if (asg_v == nullptr || asg_v->kind != JsonValue::Kind::Number) {
        return std::unexpected("IMAGE_MANIFEST.json is missing numeric field 'abi.asg'.");
    }
    const auto asg_num = parse_uint32_token(asg_v->str_val);
    if (!asg_num.has_value()) {
        return std::unexpected("IMAGE_MANIFEST.json field 'abi.asg' is not a valid uint32.");
    }
    out.abi.asg = *asg_num;

    if (vk_wire_v == nullptr || vk_wire_v->kind != JsonValue::Kind::Number) {
        return std::unexpected("IMAGE_MANIFEST.json is missing numeric field 'abi.vk_wire'.");
    }
    const auto vk_wire_num = parse_uint32_token(vk_wire_v->str_val);
    if (!vk_wire_num.has_value()) {
        return std::unexpected("IMAGE_MANIFEST.json field 'abi.vk_wire' is not a valid uint32.");
    }
    out.abi.vk_wire = *vk_wire_num;

    if (vk_hash_v == nullptr || vk_hash_v->kind != JsonValue::Kind::String) {
        return std::unexpected("IMAGE_MANIFEST.json is missing string field 'abi.vk_opcode_hash'.");
    }
    const auto vk_hash_num = parse_hex_u64(vk_hash_v->str_val);
    if (!vk_hash_num.has_value()) {
        return std::unexpected("IMAGE_MANIFEST.json field 'abi.vk_opcode_hash' must be a 0x-prefixed 64-bit hex string.");
    }
    out.abi.vk_opcode_hash = *vk_hash_num;

    if (gralloc_v == nullptr || gralloc_v->kind != JsonValue::Kind::Number) {
        return std::unexpected("IMAGE_MANIFEST.json is missing numeric field 'abi.gralloc_handle_ints'.");
    }
    const auto gralloc_num = parse_uint32_token(gralloc_v->str_val);
    if (!gralloc_num.has_value()) {
        return std::unexpected("IMAGE_MANIFEST.json field 'abi.gralloc_handle_ints' is not a valid uint32.");
    }
    out.abi.gralloc_handle_ints = *gralloc_num;

    if (rc_sha_v == nullptr || rc_sha_v->kind != JsonValue::Kind::String ||
        !is_hex_string(rc_sha_v->str_val, 64u)) {
        return std::unexpected("IMAGE_MANIFEST.json field 'abi.render_control_sha256' must be a 64-char hex SHA-256.");
    }
    out.abi.render_control_sha256 = to_lower_ascii(rc_sha_v->str_val);

    return out;
}

std::expected<ImageManifest, std::string> load_image_manifest(
    const std::filesystem::path& android_dir) {
    const std::filesystem::path manifest_path = android_dir / kImageManifestFileName;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(manifest_path, ec) || ec) {
        return std::unexpected(
            "This Android image is missing " + std::string(kImageManifestFileName) +
            " in " + android_dir.string() +
            ". Rebuild or restage the Android image matching this QivPlayer build.");
    }
    const auto file_size = std::filesystem::file_size(manifest_path, ec);
    if (ec || file_size == 0u || file_size > kMaxManifestFileBytes) {
        return std::unexpected(
            "Invalid " + std::string(kImageManifestFileName) + " size in " + android_dir.string() + ".");
    }
    std::ifstream in(manifest_path, std::ios::binary);
    if (!in.is_open()) {
        return std::unexpected("Could not open " + manifest_path.string() + ".");
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return parse_image_manifest(ss.str());
}

std::expected<ImageManifest, std::string> verify_stage_image_manifest(
    const std::filesystem::path& android_dir) {
    auto loaded = load_image_manifest(android_dir);
    if (!loaded.has_value()) {
        return std::unexpected(loaded.error());
    }
    const std::string mismatch = abi_mismatch(loaded->abi, host_image_abi(), loaded->repo_commit);
    if (!mismatch.empty()) {
        return std::unexpected(mismatch);
    }
    return loaded;
}

std::expected<void, std::string> validate_owner_signed_shipping_manifest(
    const ImageManifest& manifest) {
    if (manifest.flavour != "shipping") {
        return std::unexpected(
            "IMAGE_MANIFEST.json flavour must be 'shipping' (got '" + manifest.flavour + "').");
    }
    if (manifest.lunch_target != "qivplayer_x86_64-bp4a-user") {
        return std::unexpected(
            "Shipping manifest lunch_target must be 'qivplayer_x86_64-bp4a-user' (got '" +
            manifest.lunch_target + "').");
    }
    if (manifest.repo_dirty) {
        return std::unexpected("Shipping manifest cannot have repo_dirty=true.");
    }
    if (manifest.kernel_flavour != "shipping") {
        return std::unexpected(
            "Shipping manifest kernel.flavour must be 'shipping' (got '" +
            manifest.kernel_flavour + "').");
    }
    if (manifest.signing_kind != "owner-release-keys") {
        return std::unexpected(
            "Shipping manifest signing.kind must be 'owner-release-keys' (got '" +
            manifest.signing_kind + "').");
    }
    if (manifest.signing_cert_sha256.empty()) {
        return std::unexpected("Shipping manifest signing.cert_sha256 must not be empty.");
    }
    for (const auto& digest : manifest.signing_cert_sha256) {
        if (!is_hex_string(digest, 64u)) {
            return std::unexpected(
                "Shipping manifest signing.cert_sha256 contains an invalid SHA-256 entry.");
        }
    }
    return {};
}

std::optional<std::string> read_stage_image_flavour(
    const std::filesystem::path& android_dir) {
    auto loaded = load_image_manifest(android_dir);
    if (!loaded.has_value()) {
        return std::nullopt;
    }
    return loaded->flavour;
}

std::string format_matching_image_manifest_json(
    std::string_view repo_commit,
    std::string_view flavour) {
    const ImageAbi abi = host_image_abi();
    return std::format(
        "{{\n"
        "  \"schema\": 1,\n"
        "  \"repo_commit\": \"{}\",\n"
        "  \"repo_dirty\": false,\n"
        "  \"flavour\": \"{}\",\n"
        "  \"lunch_target\": \"qivplayer_x86_64-bp4a-userdebug\",\n"
        "  \"abi\": {{\n"
        "    \"asg\": {},\n"
        "    \"vk_wire\": {},\n"
        "    \"vk_opcode_hash\": \"0x{:016x}\",\n"
        "    \"gralloc_handle_ints\": {},\n"
        "    \"render_control_sha256\": \"{}\"\n"
        "  }}\n"
        "}}\n",
        repo_commit,
        flavour,
        abi.asg,
        abi.vk_wire,
        abi.vk_opcode_hash,
        abi.gralloc_handle_ints,
        abi.render_control_sha256);
}

} // namespace qiv::app
