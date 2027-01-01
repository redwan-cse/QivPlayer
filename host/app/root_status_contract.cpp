// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/root_status_contract.hpp"

#include <charconv>
#include <cstdint>
#include <string>
#include <string_view>

namespace qiv::app {

namespace {

constexpr size_t kMaxParsedStringBytes = 256u;

bool is_lower_hex(char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

bool is_any_hex(char c) noexcept {
    return is_lower_hex(c) || (c >= 'A' && c <= 'F');
}

uint32_t hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') {
        return static_cast<uint32_t>(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return static_cast<uint32_t>(c - 'a') + 10u;
    }
    return static_cast<uint32_t>(c - 'A') + 10u;
}

bool is_alpha_num(char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

bool is_version_tail_char(char c) noexcept {
    return is_alpha_num(c) || c == '.' || c == '_' || c == '+' || c == '-';
}

bool is_valid_build_id(std::string_view s) noexcept {
    if (s.empty() || s.size() > 64u || !is_alpha_num(s[0])) {
        return false;
    }
    for (size_t i = 1u; i < s.size(); ++i) {
        if (!is_version_tail_char(s[i])) {
            return false;
        }
    }
    return true;
}

bool is_valid_semver_like(std::string_view s) noexcept {
    if (s.empty() || s.size() > 32u || s[0] < '0' || s[0] > '9') {
        return false;
    }
    for (size_t i = 1u; i < s.size(); ++i) {
        if (!is_version_tail_char(s[i])) {
            return false;
        }
    }
    return true;
}

bool is_valid_utf8(std::string_view s) noexcept {
    size_t i = 0u;
    while (i < s.size()) {
        const uint8_t b0 = static_cast<uint8_t>(s[i]);
        if (b0 < 0x80u) {
            ++i;
            continue;
        }
        if ((b0 & 0xE0u) == 0xC0u) {
            if (i + 1u >= s.size() || b0 < 0xC2u) {
                return false;
            }
            const uint8_t b1 = static_cast<uint8_t>(s[i + 1u]);
            if ((b1 & 0xC0u) != 0x80u) {
                return false;
            }
            i += 2u;
            continue;
        }
        if ((b0 & 0xF0u) == 0xE0u) {
            if (i + 2u >= s.size()) {
                return false;
            }
            const uint8_t b1 = static_cast<uint8_t>(s[i + 1u]);
            const uint8_t b2 = static_cast<uint8_t>(s[i + 2u]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) {
                return false;
            }
            const uint32_t cp =
                (static_cast<uint32_t>(b0 & 0x0Fu) << 12) |
                (static_cast<uint32_t>(b1 & 0x3Fu) << 6) |
                static_cast<uint32_t>(b2 & 0x3Fu);
            if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) {
                return false;
            }
            i += 3u;
            continue;
        }
        if ((b0 & 0xF8u) == 0xF0u) {
            if (i + 3u >= s.size() || b0 > 0xF4u) {
                return false;
            }
            const uint8_t b1 = static_cast<uint8_t>(s[i + 1u]);
            const uint8_t b2 = static_cast<uint8_t>(s[i + 2u]);
            const uint8_t b3 = static_cast<uint8_t>(s[i + 3u]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) {
                return false;
            }
            const uint32_t cp =
                (static_cast<uint32_t>(b0 & 0x07u) << 18) |
                (static_cast<uint32_t>(b1 & 0x3Fu) << 12) |
                (static_cast<uint32_t>(b2 & 0x3Fu) << 6) |
                static_cast<uint32_t>(b3 & 0x3Fu);
            if (cp < 0x10000u || cp > 0x10FFFFu) {
                return false;
            }
            i += 4u;
            continue;
        }
        return false;
    }
    return true;
}

void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

void append_uint(std::string& out, uint64_t value) {
    char buf[32]{};
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
    if (ec == std::errc{}) {
        out.append(buf, static_cast<size_t>(ptr - buf));
    }
}

void append_json_string(std::string& out, std::string_view s) {
    out.push_back('"');
    for (char c : s) {
        switch (c) {
            case '"': out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\b': out.append("\\b"); break;
            case '\f': out.append("\\f"); break;
            case '\n': out.append("\\n"); break;
            case '\r': out.append("\\r"); break;
            case '\t': out.append("\\t"); break;
            default:
                out.push_back(c);
                break;
        }
    }
    out.push_back('"');
}

void append_nullable_string(std::string& out, const std::optional<std::string>& s) {
    if (s.has_value()) {
        append_json_string(out, *s);
    } else {
        out.append("null");
    }
}

bool is_valid_enum_root_mode(RootMode v) noexcept {
    return v == RootMode::Stock || v == RootMode::Developer;
}

bool is_valid_enum_running_mode(RootRunningMode v) noexcept {
    return v == RootRunningMode::Stock || v == RootRunningMode::Developer ||
           v == RootRunningMode::Stopped || v == RootRunningMode::Unknown;
}

bool is_valid_enum_phase(RootPhase v) noexcept {
    return v == RootPhase::Off || v == RootPhase::Preparing || v == RootPhase::Booting ||
           v == RootPhase::Verifying || v == RootPhase::Active || v == RootPhase::Degraded ||
           v == RootPhase::Restoring || v == RootPhase::RecoveryRequired;
}

bool is_valid_enum_runtime_state(RootRuntimeState v) noexcept {
    return v == RootRuntimeState::Responding || v == RootRuntimeState::Absent ||
           v == RootRuntimeState::Unknown || v == RootRuntimeState::Incompatible;
}

bool is_valid_enum_manager_state(RootManagerState v) noexcept {
    return v == RootManagerState::Verified || v == RootManagerState::Absent ||
           v == RootManagerState::Unknown || v == RootManagerState::Incompatible;
}

bool is_valid_enum_error_code(RootErrorCode v) noexcept {
    return v == RootErrorCode::None || v == RootErrorCode::RuntimeUnavailable ||
           v == RootErrorCode::ManagerUnavailable || v == RootErrorCode::Incompatible ||
           v == RootErrorCode::AmbiguousPair || v == RootErrorCode::Busy ||
           v == RootErrorCode::Timeout || v == RootErrorCode::StockMissing;
}

bool is_valid_enum_op_kind(RootOperationKind v) noexcept {
    return v == RootOperationKind::Enable || v == RootOperationKind::Update ||
           v == RootOperationKind::Reopen || v == RootOperationKind::Retry ||
           v == RootOperationKind::Stock;
}

bool is_valid_enum_op_stage(RootOperationStage v) noexcept {
    return v == RootOperationStage::Journal || v == RootOperationStage::Copying ||
           v == RootOperationStage::Published || v == RootOperationStage::Booting ||
           v == RootOperationStage::Verifying || v == RootOperationStage::Committed ||
           v == RootOperationStage::Cancelled;
}

bool validate_observation_window(uint64_t observed_at_ms, uint64_t expires_at_ms) noexcept {
    if (observed_at_ms > kMaxRootSafeInt || expires_at_ms == 0u || expires_at_ms > kMaxRootSafeInt) {
        return false;
    }
    if (expires_at_ms <= observed_at_ms) {
        return false;
    }
    return (expires_at_ms - observed_at_ms) <= kMaxRootObservationTtlMs;
}

class StrictJsonCursor {
public:
    explicit StrictJsonCursor(std::string_view src) noexcept : src_(src) {}

    [[nodiscard]] bool eof() const noexcept { return pos_ >= src_.size(); }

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

    [[nodiscard]] char peek() const noexcept {
        return pos_ < src_.size() ? src_[pos_] : '\0';
    }

    bool consume(char expected) noexcept {
        skip_ws();
        if (pos_ < src_.size() && src_[pos_] == expected) {
            ++pos_;
            return true;
        }
        return false;
    }

    bool consume_literal(std::string_view lit) noexcept {
        skip_ws();
        if (src_.size() - pos_ < lit.size()) {
            return false;
        }
        if (src_.substr(pos_, lit.size()) == lit) {
            pos_ += lit.size();
            return true;
        }
        return false;
    }

    [[nodiscard]] std::expected<std::string, std::string> parse_string() {
        skip_ws();
        if (eof() || src_[pos_] != '"') {
            return std::unexpected("expected JSON string");
        }
        ++pos_;
        std::string out;
        while (!eof()) {
            const char c = src_[pos_++];
            const uint8_t u = static_cast<uint8_t>(c);
            if (c == '"') {
                return out;
            }
            if (u < 0x20u) {
                return std::unexpected("unescaped control character in JSON string");
            }
            if (c == '\\') {
                if (eof()) {
                    return std::unexpected("truncated escape sequence in JSON string");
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
                        auto hi = parse_hex4();
                        if (!hi.has_value()) {
                            return std::unexpected(hi.error());
                        }
                        if (*hi >= 0xDC00u && *hi <= 0xDFFFu) {
                            return std::unexpected("unpaired low UTF-16 surrogate in JSON string");
                        }
                        uint32_t cp = *hi;
                        if (*hi >= 0xD800u && *hi <= 0xDBFFu) {
                            if (src_.size() - pos_ < 2u || src_[pos_] != '\\' || src_[pos_ + 1u] != 'u') {
                                return std::unexpected("unpaired high UTF-16 surrogate in JSON string");
                            }
                            pos_ += 2u;
                            auto lo = parse_hex4();
                            if (!lo.has_value()) {
                                return std::unexpected(lo.error());
                            }
                            if (*lo < 0xDC00u || *lo > 0xDFFFu) {
                                return std::unexpected("invalid low UTF-16 surrogate in JSON string");
                            }
                            cp = 0x10000u + (((*hi - 0xD800u) << 10) | (*lo - 0xDC00u));
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default:
                        return std::unexpected("unsupported escape sequence in JSON string");
                }
            } else {
                out.push_back(c);
            }
            if (out.size() > kMaxParsedStringBytes) {
                return std::unexpected("JSON string exceeds length limit");
            }
        }
        return std::unexpected("unterminated JSON string");
    }

    // Strict unsigned decimal integer token: ^(0|[1-9][0-9]*)$ within [0..2^53-1].
    [[nodiscard]] std::expected<uint64_t, std::string> parse_safe_uint() {
        skip_ws();
        if (eof()) {
            return std::unexpected("expected unsigned integer");
        }
        const char first = src_[pos_];
        if (first < '0' || first > '9') {
            return std::unexpected("expected unsigned decimal integer token");
        }
        if (first == '0') {
            ++pos_;
            if (!eof()) {
                const char next = src_[pos_];
                if ((next >= '0' && next <= '9') || next == '.' || next == 'e' || next == 'E') {
                    return std::unexpected("invalid integer syntax");
                }
            }
            return uint64_t{0u};
        }
        uint64_t value = 0u;
        while (!eof()) {
            const char c = src_[pos_];
            if (c < '0' || c > '9') {
                if (c == '.' || c == 'e' || c == 'E') {
                    return std::unexpected("non-integer numeric token rejected");
                }
                break;
            }
            const uint64_t digit = static_cast<uint64_t>(c - '0');
            if (value > (kMaxRootSafeInt - digit) / 10u) {
                return std::unexpected("integer exceeds 2^53-1");
            }
            value = value * 10u + digit;
            ++pos_;
        }
        return value;
    }

    [[nodiscard]] std::expected<bool, std::string> parse_bool() {
        if (consume_literal("true")) {
            return true;
        }
        if (consume_literal("false")) {
            return false;
        }
        return std::unexpected("expected JSON boolean");
    }

    [[nodiscard]] std::expected<std::optional<std::string>, std::string> parse_nullable_string() {
        skip_ws();
        if (consume_literal("null")) {
            return std::nullopt;
        }
        auto s = parse_string();
        if (!s.has_value()) {
            return std::unexpected(s.error());
        }
        return std::optional<std::string>(std::move(*s));
    }

    template <typename Fn>
    [[nodiscard]] std::expected<uint32_t, std::string> parse_object(Fn&& on_field) {
        if (!consume('{')) {
            return std::unexpected("expected '{'");
        }
        skip_ws();
        if (peek() == '}') {
            ++pos_;
            return uint32_t{0u};
        }
        uint32_t seen_mask = 0u;
        for (;;) {
            auto key = parse_string();
            if (!key.has_value()) {
                return std::unexpected(key.error());
            }
            if (!consume(':')) {
                return std::unexpected("expected ':' after JSON key");
            }
            auto bit_res = on_field(*key, seen_mask);
            if (!bit_res.has_value()) {
                return std::unexpected(bit_res.error());
            }
            seen_mask |= *bit_res;
            skip_ws();
            if (consume(',')) {
                skip_ws();
                if (peek() != '"') {
                    return std::unexpected("expected key after ','");
                }
                continue;
            }
            if (consume('}')) {
                return seen_mask;
            }
            return std::unexpected("expected ',' or '}'");
        }
    }

    [[nodiscard]] std::expected<void, std::string> expect_end() {
        skip_ws();
        if (!eof()) {
            return std::unexpected("trailing characters after JSON document");
        }
        return {};
    }

private:
    [[nodiscard]] std::expected<uint32_t, std::string> parse_hex4() {
        if (src_.size() - pos_ < 4u) {
            return std::unexpected("truncated \\uXXXX escape");
        }
        uint32_t val = 0u;
        for (size_t i = 0u; i < 4u; ++i) {
            const char c = src_[pos_ + i];
            if (!is_any_hex(c)) {
                return std::unexpected("invalid hex digit in \\uXXXX escape");
            }
            val = (val << 4) | hex_value(c);
        }
        pos_ += 4u;
        return val;
    }

    std::string_view src_;
    size_t pos_ = 0u;
};

std::expected<uint32_t, std::string> claim_bit(uint32_t seen_mask, uint32_t bit, std::string_view label) {
    if ((seen_mask & bit) != 0u) {
        return std::unexpected("duplicate key '" + std::string(label) + "'");
    }
    return bit;
}

std::expected<RootRuntimeObservation, std::string> parse_runtime_obs(StrictJsonCursor& cur) {
    RootRuntimeObservation obs{};
    obs.source.clear();
    constexpr uint32_t kAllBits = 0x0Fu;
    auto mask = cur.parse_object([&](std::string_view key, uint32_t seen)
                                     -> std::expected<uint32_t, std::string> {
        if (key == "state") {
            auto bit = claim_bit(seen, 1u << 0, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto s = cur.parse_string();
            if (!s.has_value()) { return std::unexpected(s.error()); }
            auto parsed = parse_root_runtime_state(*s);
            if (!parsed.has_value()) { return std::unexpected("invalid runtime.state"); }
            obs.state = *parsed;
            return *bit;
        }
        if (key == "source") {
            auto bit = claim_bit(seen, 1u << 1, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto s = cur.parse_string();
            if (!s.has_value()) { return std::unexpected(s.error()); }
            obs.source = std::move(*s);
            return *bit;
        }
        if (key == "observedAtMs") {
            auto bit = claim_bit(seen, 1u << 2, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_safe_uint();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            obs.observed_at_ms = *v;
            return *bit;
        }
        if (key == "expiresAtMs") {
            auto bit = claim_bit(seen, 1u << 3, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_safe_uint();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            obs.expires_at_ms = *v;
            return *bit;
        }
        return std::unexpected("unknown key in runtime object");
    });
    if (!mask.has_value()) {
        return std::unexpected(mask.error());
    }
    if (*mask != kAllBits) {
        return std::unexpected("missing required key in runtime object");
    }
    return obs;
}

std::expected<RootManagerObservation, std::string> parse_manager_obs(StrictJsonCursor& cur) {
    RootManagerObservation obs{};
    obs.source.clear();
    constexpr uint32_t kAllBits = 0x0Fu;
    auto mask = cur.parse_object([&](std::string_view key, uint32_t seen)
                                     -> std::expected<uint32_t, std::string> {
        if (key == "state") {
            auto bit = claim_bit(seen, 1u << 0, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto s = cur.parse_string();
            if (!s.has_value()) { return std::unexpected(s.error()); }
            auto parsed = parse_root_manager_state(*s);
            if (!parsed.has_value()) { return std::unexpected("invalid manager.state"); }
            obs.state = *parsed;
            return *bit;
        }
        if (key == "source") {
            auto bit = claim_bit(seen, 1u << 1, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto s = cur.parse_string();
            if (!s.has_value()) { return std::unexpected(s.error()); }
            obs.source = std::move(*s);
            return *bit;
        }
        if (key == "observedAtMs") {
            auto bit = claim_bit(seen, 1u << 2, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_safe_uint();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            obs.observed_at_ms = *v;
            return *bit;
        }
        if (key == "expiresAtMs") {
            auto bit = claim_bit(seen, 1u << 3, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_safe_uint();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            obs.expires_at_ms = *v;
            return *bit;
        }
        return std::unexpected("unknown key in manager object");
    });
    if (!mask.has_value()) {
        return std::unexpected(mask.error());
    }
    if (*mask != kAllBits) {
        return std::unexpected("missing required key in manager object");
    }
    return obs;
}

std::expected<void, std::string> precheck_json_envelope(std::string_view json, size_t max_bytes) {
    if (json.empty()) {
        return std::unexpected("empty JSON document");
    }
    if (json.size() > max_bytes) {
        return std::unexpected("JSON document exceeds byte limit");
    }
    if (json.size() >= 3u &&
        static_cast<uint8_t>(json[0]) == 0xEFu &&
        static_cast<uint8_t>(json[1]) == 0xBBu &&
        static_cast<uint8_t>(json[2]) == 0xBFu) {
        return std::unexpected("UTF-8 BOM rejected in strict JSON");
    }
    if (!is_valid_utf8(json)) {
        return std::unexpected("invalid UTF-8 sequence in JSON document");
    }
    return {};
}

std::string sanitize_diag_token(std::string_view raw) {
    if (raw.empty() || raw.size() > 64u) {
        return "redacted";
    }
    for (char c : raw) {
        if (!is_alpha_num(c) && c != '.' && c != '_' && c != '-') {
            return "redacted";
        }
    }
    return std::string(raw);
}

} // namespace

const char* root_mode_to_string(RootMode v) noexcept {
    switch (v) {
        case RootMode::Stock: return "stock";
        case RootMode::Developer: return "developer";
        default: return "unknown";
    }
}

std::optional<RootMode> parse_root_mode(std::string_view s) noexcept {
    if (s == "stock") { return RootMode::Stock; }
    if (s == "developer") { return RootMode::Developer; }
    return std::nullopt;
}

const char* root_running_mode_to_string(RootRunningMode v) noexcept {
    switch (v) {
        case RootRunningMode::Stock: return "stock";
        case RootRunningMode::Developer: return "developer";
        case RootRunningMode::Stopped: return "stopped";
        case RootRunningMode::Unknown: return "unknown";
        default: return "unknown";
    }
}

std::optional<RootRunningMode> parse_root_running_mode(std::string_view s) noexcept {
    if (s == "stock") { return RootRunningMode::Stock; }
    if (s == "developer") { return RootRunningMode::Developer; }
    if (s == "stopped") { return RootRunningMode::Stopped; }
    if (s == "unknown") { return RootRunningMode::Unknown; }
    return std::nullopt;
}

const char* root_phase_to_string(RootPhase v) noexcept {
    switch (v) {
        case RootPhase::Off: return "off";
        case RootPhase::Preparing: return "preparing";
        case RootPhase::Booting: return "booting";
        case RootPhase::Verifying: return "verifying";
        case RootPhase::Active: return "active";
        case RootPhase::Degraded: return "degraded";
        case RootPhase::Restoring: return "restoring";
        case RootPhase::RecoveryRequired: return "recoveryRequired";
        default: return "unknown";
    }
}

std::optional<RootPhase> parse_root_phase(std::string_view s) noexcept {
    if (s == "off") { return RootPhase::Off; }
    if (s == "preparing") { return RootPhase::Preparing; }
    if (s == "booting") { return RootPhase::Booting; }
    if (s == "verifying") { return RootPhase::Verifying; }
    if (s == "active") { return RootPhase::Active; }
    if (s == "degraded") { return RootPhase::Degraded; }
    if (s == "restoring") { return RootPhase::Restoring; }
    if (s == "recoveryRequired") { return RootPhase::RecoveryRequired; }
    return std::nullopt;
}

const char* root_runtime_state_to_string(RootRuntimeState v) noexcept {
    switch (v) {
        case RootRuntimeState::Responding: return "responding";
        case RootRuntimeState::Absent: return "absent";
        case RootRuntimeState::Unknown: return "unknown";
        case RootRuntimeState::Incompatible: return "incompatible";
        default: return "unknown";
    }
}

std::optional<RootRuntimeState> parse_root_runtime_state(std::string_view s) noexcept {
    if (s == "responding") { return RootRuntimeState::Responding; }
    if (s == "absent") { return RootRuntimeState::Absent; }
    if (s == "unknown") { return RootRuntimeState::Unknown; }
    if (s == "incompatible") { return RootRuntimeState::Incompatible; }
    return std::nullopt;
}

const char* root_manager_state_to_string(RootManagerState v) noexcept {
    switch (v) {
        case RootManagerState::Verified: return "verified";
        case RootManagerState::Absent: return "absent";
        case RootManagerState::Unknown: return "unknown";
        case RootManagerState::Incompatible: return "incompatible";
        default: return "unknown";
    }
}

std::optional<RootManagerState> parse_root_manager_state(std::string_view s) noexcept {
    if (s == "verified") { return RootManagerState::Verified; }
    if (s == "absent") { return RootManagerState::Absent; }
    if (s == "unknown") { return RootManagerState::Unknown; }
    if (s == "incompatible") { return RootManagerState::Incompatible; }
    return std::nullopt;
}

const char* root_error_code_to_string(RootErrorCode v) noexcept {
    switch (v) {
        case RootErrorCode::None: return "none";
        case RootErrorCode::RuntimeUnavailable: return "runtimeUnavailable";
        case RootErrorCode::ManagerUnavailable: return "managerUnavailable";
        case RootErrorCode::Incompatible: return "incompatible";
        case RootErrorCode::AmbiguousPair: return "ambiguousPair";
        case RootErrorCode::Busy: return "busy";
        case RootErrorCode::Timeout: return "timeout";
        case RootErrorCode::StockMissing: return "stockMissing";
        default: return "unknown";
    }
}

std::optional<RootErrorCode> parse_root_error_code(std::string_view s) noexcept {
    if (s == "runtimeUnavailable") { return RootErrorCode::RuntimeUnavailable; }
    if (s == "managerUnavailable") { return RootErrorCode::ManagerUnavailable; }
    if (s == "incompatible") { return RootErrorCode::Incompatible; }
    if (s == "ambiguousPair") { return RootErrorCode::AmbiguousPair; }
    if (s == "busy") { return RootErrorCode::Busy; }
    if (s == "timeout") { return RootErrorCode::Timeout; }
    if (s == "stockMissing") { return RootErrorCode::StockMissing; }
    return std::nullopt;
}

const char* root_operation_kind_to_string(RootOperationKind v) noexcept {
    switch (v) {
        case RootOperationKind::Enable: return "enable";
        case RootOperationKind::Update: return "update";
        case RootOperationKind::Reopen: return "reopen";
        case RootOperationKind::Retry: return "retry";
        case RootOperationKind::Stock: return "stock";
        default: return "unknown";
    }
}

std::optional<RootOperationKind> parse_root_operation_kind(std::string_view s) noexcept {
    if (s == "enable") { return RootOperationKind::Enable; }
    if (s == "update") { return RootOperationKind::Update; }
    if (s == "reopen") { return RootOperationKind::Reopen; }
    if (s == "retry") { return RootOperationKind::Retry; }
    if (s == "stock") { return RootOperationKind::Stock; }
    return std::nullopt;
}

const char* root_operation_stage_to_string(RootOperationStage v) noexcept {
    switch (v) {
        case RootOperationStage::Journal: return "journal";
        case RootOperationStage::Copying: return "copying";
        case RootOperationStage::Published: return "published";
        case RootOperationStage::Booting: return "booting";
        case RootOperationStage::Verifying: return "verifying";
        case RootOperationStage::Committed: return "committed";
        case RootOperationStage::Cancelled: return "cancelled";
        default: return "unknown";
    }
}

std::optional<RootOperationStage> parse_root_operation_stage(std::string_view s) noexcept {
    if (s == "journal") { return RootOperationStage::Journal; }
    if (s == "copying") { return RootOperationStage::Copying; }
    if (s == "published") { return RootOperationStage::Published; }
    if (s == "booting") { return RootOperationStage::Booting; }
    if (s == "verifying") { return RootOperationStage::Verifying; }
    if (s == "committed") { return RootOperationStage::Committed; }
    if (s == "cancelled") { return RootOperationStage::Cancelled; }
    return std::nullopt;
}

bool is_valid_root_contract_uuid(std::string_view uuid) noexcept {
    if (uuid.size() != 36u) {
        return false;
    }
    for (size_t i = 0u; i < 36u; ++i) {
        const char c = uuid[i];
        if (i == 8u || i == 13u || i == 18u || i == 23u) {
            if (c != '-') {
                return false;
            }
        } else if (!is_lower_hex(c)) {
            return false;
        }
    }
    return true;
}

bool is_valid_sha256_hex(std::string_view digest) noexcept {
    if (digest.size() != 64u) {
        return false;
    }
    for (char c : digest) {
        if (!is_lower_hex(c)) {
            return false;
        }
    }
    return true;
}

RootRuntimeState effective_runtime_state(
    const RootStatusSnapshot& s,
    uint64_t now_ms) noexcept {
    if (now_ms < s.runtime.observed_at_ms || now_ms >= s.runtime.expires_at_ms) {
        return RootRuntimeState::Unknown;
    }
    return s.runtime.state;
}

RootManagerState effective_manager_state(
    const RootStatusSnapshot& s,
    uint64_t now_ms) noexcept {
    if (now_ms < s.manager.observed_at_ms || now_ms >= s.manager.expires_at_ms) {
        return RootManagerState::Unknown;
    }
    return s.manager.state;
}

std::expected<void, std::string> validate_root_status_snapshot(const RootStatusSnapshot& s) {
    if (s.schema != kRootStatusSchemaVersion) {
        return std::unexpected("unsupported schema version");
    }
    if (!is_valid_root_contract_uuid(s.instance_id)) {
        return std::unexpected("invalid instanceId UUID");
    }
    if (s.generation > kMaxRootSafeInt) {
        return std::unexpected("generation exceeds 2^53-1");
    }
    if (!is_valid_root_contract_uuid(s.boot_id)) {
        return std::unexpected("invalid bootId UUID");
    }
    if (s.sequence == 0u || s.sequence > kMaxRootSafeInt) {
        return std::unexpected("sequence out of range [1..2^53-1]");
    }
    if (s.requested_mode.has_value() && !is_valid_enum_root_mode(*s.requested_mode)) {
        return std::unexpected("invalid requestedMode");
    }
    if (!is_valid_enum_root_mode(s.selected_mode)) {
        return std::unexpected("invalid selectedMode");
    }
    if (!is_valid_enum_running_mode(s.running_mode)) {
        return std::unexpected("invalid runningMode");
    }
    if (!is_valid_enum_phase(s.phase)) {
        return std::unexpected("invalid phase");
    }
    if (!is_valid_enum_runtime_state(s.runtime.state) || s.runtime.source != kRootRuntimeSource) {
        return std::unexpected("invalid runtime observation state or source");
    }
    if (!validate_observation_window(s.runtime.observed_at_ms, s.runtime.expires_at_ms)) {
        return std::unexpected("invalid runtime observation TTL window");
    }
    if (!is_valid_enum_manager_state(s.manager.state) || s.manager.source != kRootManagerSource) {
        return std::unexpected("invalid manager observation state or source");
    }
    if (!validate_observation_window(s.manager.observed_at_ms, s.manager.expires_at_ms)) {
        return std::unexpected("invalid manager observation TTL window");
    }
    if (!is_valid_build_id(s.build_id)) {
        return std::unexpected("invalid buildId format");
    }
    if (s.magisk_version.has_value() && !is_valid_semver_like(*s.magisk_version)) {
        return std::unexpected("invalid magiskVersion format");
    }
    if (s.qiv_root_version.has_value() && !is_valid_semver_like(*s.qiv_root_version)) {
        return std::unexpected("invalid qivRootVersion format");
    }
    if (!is_valid_enum_error_code(s.error_code)) {
        return std::unexpected("invalid errorCode");
    }

    // Enforce all 8 allOf phase invariants from status.schema.json.
    switch (s.phase) {
        case RootPhase::Active:
            if (s.requested_mode.has_value() ||
                s.selected_mode != RootMode::Developer ||
                s.running_mode != RootRunningMode::Developer ||
                s.runtime.state != RootRuntimeState::Responding ||
                s.manager.state != RootManagerState::Verified ||
                s.error_code != RootErrorCode::None ||
                s.retryable ||
                !s.magisk_version.has_value()) {
                return std::unexpected("active phase invariant violated");
            }
            break;
        case RootPhase::Off:
            if (s.requested_mode.has_value() ||
                s.selected_mode != RootMode::Stock ||
                (s.running_mode != RootRunningMode::Stock &&
                 s.running_mode != RootRunningMode::Stopped)) {
                return std::unexpected("off phase invariant violated");
            }
            break;
        case RootPhase::Degraded:
            if (s.requested_mode.has_value() ||
                s.selected_mode != RootMode::Developer ||
                s.running_mode != RootRunningMode::Developer) {
                return std::unexpected("degraded phase invariant violated");
            }
            break;
        case RootPhase::Preparing:
        case RootPhase::Booting:
            if (s.requested_mode != RootMode::Developer) {
                return std::unexpected("preparing/booting phase invariant violated");
            }
            break;
        case RootPhase::Verifying:
            if (s.requested_mode != RootMode::Developer ||
                s.running_mode != RootRunningMode::Developer) {
                return std::unexpected("verifying phase invariant violated");
            }
            break;
        case RootPhase::Restoring:
            if (s.requested_mode != RootMode::Stock) {
                return std::unexpected("restoring phase invariant violated");
            }
            break;
        case RootPhase::RecoveryRequired:
            if (s.requested_mode.has_value()) {
                return std::unexpected("recoveryRequired phase invariant violated");
            }
            break;
        default:
            return std::unexpected("invalid phase");
    }
    return {};
}

std::expected<std::string, std::string> serialize_root_status_json(const RootStatusSnapshot& s) {
    if (auto v = validate_root_status_snapshot(s); !v.has_value()) {
        return std::unexpected(v.error());
    }
    std::string out;
    out.reserve(512u);
    out.append("{\"schema\":");
    append_uint(out, s.schema);
    out.append(",\"instanceId\":");
    append_json_string(out, s.instance_id);
    out.append(",\"generation\":");
    append_uint(out, s.generation);
    out.append(",\"bootId\":");
    append_json_string(out, s.boot_id);
    out.append(",\"sequence\":");
    append_uint(out, s.sequence);
    out.append(",\"requestedMode\":");
    if (s.requested_mode.has_value()) {
        append_json_string(out, root_mode_to_string(*s.requested_mode));
    } else {
        out.append("null");
    }
    out.append(",\"selectedMode\":");
    append_json_string(out, root_mode_to_string(s.selected_mode));
    out.append(",\"runningMode\":");
    append_json_string(out, root_running_mode_to_string(s.running_mode));
    out.append(",\"phase\":");
    append_json_string(out, root_phase_to_string(s.phase));
    out.append(",\"runtime\":{\"state\":");
    append_json_string(out, root_runtime_state_to_string(s.runtime.state));
    out.append(",\"source\":\"daemonVersion\",\"observedAtMs\":");
    append_uint(out, s.runtime.observed_at_ms);
    out.append(",\"expiresAtMs\":");
    append_uint(out, s.runtime.expires_at_ms);
    out.append("},\"manager\":{\"state\":");
    append_json_string(out, root_manager_state_to_string(s.manager.state));
    out.append(",\"source\":\"packageIdentity\",\"observedAtMs\":");
    append_uint(out, s.manager.observed_at_ms);
    out.append(",\"expiresAtMs\":");
    append_uint(out, s.manager.expires_at_ms);
    out.append("},\"buildId\":");
    append_json_string(out, s.build_id);
    out.append(",\"magiskVersion\":");
    append_nullable_string(out, s.magisk_version);
    out.append(",\"qivRootVersion\":");
    append_nullable_string(out, s.qiv_root_version);
    out.append(",\"errorCode\":");
    if (s.error_code == RootErrorCode::None) {
        out.append("null");
    } else {
        append_json_string(out, root_error_code_to_string(s.error_code));
    }
    out.append(",\"retryable\":");
    out.append(s.retryable ? "true" : "false");
    out.push_back('}');

    if (out.size() > kMaxRootStatusJsonBytes) {
        return std::unexpected("serialized status JSON exceeds 4096 UTF-8 bytes");
    }
    return out;
}

std::expected<RootStatusSnapshot, std::string> parse_root_status_json(
    std::string_view json,
    std::optional<RootSessionContext> session) {
    if (auto env = precheck_json_envelope(json, kMaxRootStatusJsonBytes); !env.has_value()) {
        return std::unexpected(env.error());
    }
    StrictJsonCursor cur(json);
    RootStatusSnapshot s{};
    s.runtime.source.clear();
    s.manager.source.clear();

    constexpr uint32_t kAllBits = 0xFFFFu;
    auto mask = cur.parse_object([&](std::string_view key, uint32_t seen)
                                     -> std::expected<uint32_t, std::string> {
        if (key == "schema") {
            auto bit = claim_bit(seen, 1u << 0, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_safe_uint();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            if (*v != kRootStatusSchemaVersion) { return std::unexpected("unsupported schema version"); }
            s.schema = static_cast<uint32_t>(*v);
            return *bit;
        }
        if (key == "instanceId") {
            auto bit = claim_bit(seen, 1u << 1, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_string();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            s.instance_id = std::move(*v);
            return *bit;
        }
        if (key == "generation") {
            auto bit = claim_bit(seen, 1u << 2, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_safe_uint();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            s.generation = *v;
            return *bit;
        }
        if (key == "bootId") {
            auto bit = claim_bit(seen, 1u << 3, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_string();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            s.boot_id = std::move(*v);
            return *bit;
        }
        if (key == "sequence") {
            auto bit = claim_bit(seen, 1u << 4, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_safe_uint();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            s.sequence = *v;
            return *bit;
        }
        if (key == "requestedMode") {
            auto bit = claim_bit(seen, 1u << 5, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_nullable_string();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            if (!v->has_value()) {
                s.requested_mode = std::nullopt;
            } else {
                auto parsed = parse_root_mode(**v);
                if (!parsed.has_value()) { return std::unexpected("invalid requestedMode"); }
                s.requested_mode = *parsed;
            }
            return *bit;
        }
        if (key == "selectedMode") {
            auto bit = claim_bit(seen, 1u << 6, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_string();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            auto parsed = parse_root_mode(*v);
            if (!parsed.has_value()) { return std::unexpected("invalid selectedMode"); }
            s.selected_mode = *parsed;
            return *bit;
        }
        if (key == "runningMode") {
            auto bit = claim_bit(seen, 1u << 7, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_string();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            auto parsed = parse_root_running_mode(*v);
            if (!parsed.has_value()) { return std::unexpected("invalid runningMode"); }
            s.running_mode = *parsed;
            return *bit;
        }
        if (key == "phase") {
            auto bit = claim_bit(seen, 1u << 8, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_string();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            auto parsed = parse_root_phase(*v);
            if (!parsed.has_value()) { return std::unexpected("invalid phase"); }
            s.phase = *parsed;
            return *bit;
        }
        if (key == "runtime") {
            auto bit = claim_bit(seen, 1u << 9, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = parse_runtime_obs(cur);
            if (!v.has_value()) { return std::unexpected(v.error()); }
            s.runtime = std::move(*v);
            return *bit;
        }
        if (key == "manager") {
            auto bit = claim_bit(seen, 1u << 10, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = parse_manager_obs(cur);
            if (!v.has_value()) { return std::unexpected(v.error()); }
            s.manager = std::move(*v);
            return *bit;
        }
        if (key == "buildId") {
            auto bit = claim_bit(seen, 1u << 11, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_string();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            s.build_id = std::move(*v);
            return *bit;
        }
        if (key == "magiskVersion") {
            auto bit = claim_bit(seen, 1u << 12, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_nullable_string();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            s.magisk_version = std::move(*v);
            return *bit;
        }
        if (key == "qivRootVersion") {
            auto bit = claim_bit(seen, 1u << 13, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_nullable_string();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            s.qiv_root_version = std::move(*v);
            return *bit;
        }
        if (key == "errorCode") {
            auto bit = claim_bit(seen, 1u << 14, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_nullable_string();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            if (!v->has_value()) {
                s.error_code = RootErrorCode::None;
            } else {
                auto parsed = parse_root_error_code(**v);
                if (!parsed.has_value()) { return std::unexpected("invalid errorCode"); }
                s.error_code = *parsed;
            }
            return *bit;
        }
        if (key == "retryable") {
            auto bit = claim_bit(seen, 1u << 15, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_bool();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            s.retryable = *v;
            return *bit;
        }
        return std::unexpected("unknown key in root status JSON");
    });
    if (!mask.has_value()) {
        return std::unexpected(mask.error());
    }
    if (*mask != kAllBits) {
        return std::unexpected("missing required key in root status JSON");
    }
    if (auto end = cur.expect_end(); !end.has_value()) {
        return std::unexpected(end.error());
    }
    if (auto valid = validate_root_status_snapshot(s); !valid.has_value()) {
        return std::unexpected(valid.error());
    }

    if (session.has_value()) {
        if (s.instance_id != session->instance_id) {
            return std::unexpected("status instanceId mismatch");
        }
        if (s.generation != session->generation) {
            return std::unexpected("status generation mismatch");
        }
        if (s.boot_id != session->boot_id) {
            return std::unexpected("status bootId mismatch");
        }
        if (s.sequence <= session->last_sequence) {
            return std::unexpected("status sequence is not strictly increasing");
        }
        if (s.runtime.observed_at_ms > session->now_ms ||
            s.manager.observed_at_ms > session->now_ms) {
            return std::unexpected("status observation timestamp is in the future");
        }
        const bool runtime_fresh = session->now_ms < s.runtime.expires_at_ms;
        const bool manager_fresh = session->now_ms < s.manager.expires_at_ms;
        if (!runtime_fresh && !manager_fresh) {
            return std::unexpected("both status observations have expired");
        }
        if (s.phase == RootPhase::Active && (!runtime_fresh || !manager_fresh)) {
            return std::unexpected("active status claim has expired observation");
        }
    }
    return s;
}

std::string format_sanitized_root_diagnostic(
    const RootStatusSnapshot& s,
    std::string_view tuple_id) {
    std::string out;
    out.reserve(256u);
    out.append("tuple=");
    out.append(sanitize_diag_token(tuple_id));
    out.append(" schema=");
    append_uint(out, s.schema);
    out.append(" instance=");
    out.append(is_valid_root_contract_uuid(s.instance_id) ? s.instance_id : "invalid");
    out.append(" gen=");
    append_uint(out, s.generation);
    out.append(" boot=");
    out.append(is_valid_root_contract_uuid(s.boot_id) ? s.boot_id : "invalid");
    out.append(" seq=");
    append_uint(out, s.sequence);
    out.append(" phase=");
    out.append(root_phase_to_string(s.phase));
    out.append(" req=");
    out.append(s.requested_mode.has_value() ? root_mode_to_string(*s.requested_mode) : "none");
    out.append(" sel=");
    out.append(root_mode_to_string(s.selected_mode));
    out.append(" run=");
    out.append(root_running_mode_to_string(s.running_mode));
    out.append(" rt=");
    out.append(root_runtime_state_to_string(s.runtime.state));
    out.append(" mgr=");
    out.append(root_manager_state_to_string(s.manager.state));
    out.append(" err=");
    out.append(root_error_code_to_string(s.error_code));
    out.append(" retryable=");
    out.append(s.retryable ? "true" : "false");
    out.append(" build=");
    out.append(is_valid_build_id(s.build_id) ? s.build_id : "invalid");
    out.append(" magisk=");
    out.append(s.magisk_version.has_value()
                   ? (is_valid_semver_like(*s.magisk_version) ? *s.magisk_version : "invalid")
                   : "none");
    out.append(" qivroot=");
    out.append(s.qiv_root_version.has_value()
                   ? (is_valid_semver_like(*s.qiv_root_version) ? *s.qiv_root_version : "invalid")
                   : "none");
    return out;
}

std::expected<void, std::string> validate_root_state_record(const RootStateRecord& r) {
    if (r.schema != kRootStatusSchemaVersion) {
        return std::unexpected("unsupported state.json schema");
    }
    if (!is_valid_root_contract_uuid(r.instance_uuid)) {
        return std::unexpected("invalid state.json instanceUuid");
    }
    if (!is_valid_enum_root_mode(r.selected_mode)) {
        return std::unexpected("invalid state.json selectedMode");
    }
    if (r.generation > kMaxRootSafeInt ||
        r.last_committed_generation > kMaxRootSafeInt ||
        r.epoch > kMaxRootSafeInt) {
        return std::unexpected("state.json counter exceeds 2^53-1");
    }
    if (r.selected_mode == RootMode::Stock && r.generation != 0u) {
        return std::unexpected("state.json stock mode must have generation 0");
    }
    if (r.selected_mode == RootMode::Developer &&
        (r.generation == 0u || r.last_committed_generation == 0u)) {
        return std::unexpected("state.json developer mode requires committed generation");
    }
    if (r.generation > 0u && r.last_committed_generation < r.generation) {
        return std::unexpected("state.json lastCommittedGeneration must be >= generation");
    }
    return {};
}

std::expected<std::string, std::string> serialize_root_state_json(const RootStateRecord& r) {
    if (auto v = validate_root_state_record(r); !v.has_value()) {
        return std::unexpected(v.error());
    }
    std::string out;
    out.reserve(256u);
    out.append("{\"schema\":");
    append_uint(out, r.schema);
    out.append(",\"instanceUuid\":");
    append_json_string(out, r.instance_uuid);
    out.append(",\"selectedMode\":");
    append_json_string(out, root_mode_to_string(r.selected_mode));
    out.append(",\"generation\":");
    append_uint(out, r.generation);
    out.append(",\"lastCommittedGeneration\":");
    append_uint(out, r.last_committed_generation);
    out.append(",\"epoch\":");
    append_uint(out, r.epoch);
    out.append(",\"ambiguous\":");
    out.append(r.ambiguous ? "true" : "false");
    out.push_back('}');
    if (out.size() > kMaxRootJournalJsonBytes) {
        return std::unexpected("serialized state.json exceeds byte limit");
    }
    return out;
}

std::expected<RootStateRecord, std::string> parse_root_state_json(std::string_view json) {
    if (auto env = precheck_json_envelope(json, kMaxRootJournalJsonBytes); !env.has_value()) {
        return std::unexpected(env.error());
    }
    StrictJsonCursor cur(json);
    RootStateRecord r{};
    constexpr uint32_t kAllBits = 0x7Fu;
    auto mask = cur.parse_object([&](std::string_view key, uint32_t seen)
                                     -> std::expected<uint32_t, std::string> {
        if (key == "schema") {
            auto bit = claim_bit(seen, 1u << 0, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_safe_uint();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            if (*v != kRootStatusSchemaVersion) { return std::unexpected("unsupported state.json schema"); }
            r.schema = static_cast<uint32_t>(*v);
            return *bit;
        }
        if (key == "instanceUuid") {
            auto bit = claim_bit(seen, 1u << 1, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_string();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            r.instance_uuid = std::move(*v);
            return *bit;
        }
        if (key == "selectedMode") {
            auto bit = claim_bit(seen, 1u << 2, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_string();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            auto parsed = parse_root_mode(*v);
            if (!parsed.has_value()) { return std::unexpected("invalid state.json selectedMode"); }
            r.selected_mode = *parsed;
            return *bit;
        }
        if (key == "generation") {
            auto bit = claim_bit(seen, 1u << 3, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_safe_uint();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            r.generation = *v;
            return *bit;
        }
        if (key == "lastCommittedGeneration") {
            auto bit = claim_bit(seen, 1u << 4, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_safe_uint();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            r.last_committed_generation = *v;
            return *bit;
        }
        if (key == "epoch") {
            auto bit = claim_bit(seen, 1u << 5, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_safe_uint();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            r.epoch = *v;
            return *bit;
        }
        if (key == "ambiguous") {
            auto bit = claim_bit(seen, 1u << 6, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_bool();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            r.ambiguous = *v;
            return *bit;
        }
        return std::unexpected("unknown key in state.json");
    });
    if (!mask.has_value()) {
        return std::unexpected(mask.error());
    }
    if (*mask != kAllBits) {
        return std::unexpected("missing required key in state.json");
    }
    if (auto end = cur.expect_end(); !end.has_value()) {
        return std::unexpected(end.error());
    }
    if (auto valid = validate_root_state_record(r); !valid.has_value()) {
        return std::unexpected(valid.error());
    }
    return r;
}

std::expected<void, std::string> validate_root_operation_record(const RootOperationRecord& r) {
    if (r.schema != kRootStatusSchemaVersion) {
        return std::unexpected("unsupported operation.json schema");
    }
    if (!is_valid_root_contract_uuid(r.instance_uuid)) {
        return std::unexpected("invalid operation.json instanceUuid");
    }
    if (!is_valid_enum_op_kind(r.kind)) {
        return std::unexpected("invalid operation.json kind");
    }
    if (!is_valid_enum_op_stage(r.stage)) {
        return std::unexpected("invalid operation.json stage");
    }
    if (r.epoch == 0u || r.epoch > kMaxRootSafeInt ||
        r.candidate_generation > kMaxRootSafeInt ||
        r.source_generation > kMaxRootSafeInt) {
        return std::unexpected("operation.json counter out of range");
    }
    if (!is_valid_root_contract_uuid(r.boot_id)) {
        return std::unexpected("invalid operation.json bootId");
    }
    if (r.kind == RootOperationKind::Stock) {
        if (r.candidate_generation != 0u) {
            return std::unexpected("stock operation must target generation 0");
        }
    } else if (r.candidate_generation == 0u) {
        return std::unexpected("developer operation requires positive candidateGeneration");
    } else if (r.kind != RootOperationKind::Reopen &&
               r.candidate_generation == r.source_generation) {
        return std::unexpected("operation candidateGeneration must differ from sourceGeneration");
    }
    return {};
}

std::expected<std::string, std::string> serialize_root_operation_json(const RootOperationRecord& r) {
    if (auto v = validate_root_operation_record(r); !v.has_value()) {
        return std::unexpected(v.error());
    }
    std::string out;
    out.reserve(320u);
    out.append("{\"schema\":");
    append_uint(out, r.schema);
    out.append(",\"instanceUuid\":");
    append_json_string(out, r.instance_uuid);
    out.append(",\"kind\":");
    append_json_string(out, root_operation_kind_to_string(r.kind));
    out.append(",\"epoch\":");
    append_uint(out, r.epoch);
    out.append(",\"candidateGeneration\":");
    append_uint(out, r.candidate_generation);
    out.append(",\"sourceGeneration\":");
    append_uint(out, r.source_generation);
    out.append(",\"bootId\":");
    append_json_string(out, r.boot_id);
    out.append(",\"stage\":");
    append_json_string(out, root_operation_stage_to_string(r.stage));
    out.append(",\"writerExited\":");
    out.append(r.writer_exited ? "true" : "false");
    out.push_back('}');
    if (out.size() > kMaxRootJournalJsonBytes) {
        return std::unexpected("serialized operation.json exceeds byte limit");
    }
    return out;
}

std::expected<RootOperationRecord, std::string> parse_root_operation_json(std::string_view json) {
    if (auto env = precheck_json_envelope(json, kMaxRootJournalJsonBytes); !env.has_value()) {
        return std::unexpected(env.error());
    }
    StrictJsonCursor cur(json);
    RootOperationRecord r{};
    constexpr uint32_t kAllBits = 0x1FFu;
    auto mask = cur.parse_object([&](std::string_view key, uint32_t seen)
                                     -> std::expected<uint32_t, std::string> {
        if (key == "schema") {
            auto bit = claim_bit(seen, 1u << 0, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_safe_uint();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            if (*v != kRootStatusSchemaVersion) { return std::unexpected("unsupported operation.json schema"); }
            r.schema = static_cast<uint32_t>(*v);
            return *bit;
        }
        if (key == "instanceUuid") {
            auto bit = claim_bit(seen, 1u << 1, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_string();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            r.instance_uuid = std::move(*v);
            return *bit;
        }
        if (key == "kind") {
            auto bit = claim_bit(seen, 1u << 2, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_string();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            auto parsed = parse_root_operation_kind(*v);
            if (!parsed.has_value()) { return std::unexpected("invalid operation.json kind"); }
            r.kind = *parsed;
            return *bit;
        }
        if (key == "epoch") {
            auto bit = claim_bit(seen, 1u << 3, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_safe_uint();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            r.epoch = *v;
            return *bit;
        }
        if (key == "candidateGeneration") {
            auto bit = claim_bit(seen, 1u << 4, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_safe_uint();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            r.candidate_generation = *v;
            return *bit;
        }
        if (key == "sourceGeneration") {
            auto bit = claim_bit(seen, 1u << 5, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_safe_uint();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            r.source_generation = *v;
            return *bit;
        }
        if (key == "bootId") {
            auto bit = claim_bit(seen, 1u << 6, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_string();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            r.boot_id = std::move(*v);
            return *bit;
        }
        if (key == "stage") {
            auto bit = claim_bit(seen, 1u << 7, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_string();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            auto parsed = parse_root_operation_stage(*v);
            if (!parsed.has_value()) { return std::unexpected("invalid operation.json stage"); }
            r.stage = *parsed;
            return *bit;
        }
        if (key == "writerExited") {
            auto bit = claim_bit(seen, 1u << 8, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_bool();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            r.writer_exited = *v;
            return *bit;
        }
        return std::unexpected("unknown key in operation.json");
    });
    if (!mask.has_value()) {
        return std::unexpected(mask.error());
    }
    if (*mask != kAllBits) {
        return std::unexpected("missing required key in operation.json");
    }
    if (auto end = cur.expect_end(); !end.has_value()) {
        return std::unexpected(end.error());
    }
    if (auto valid = validate_root_operation_record(r); !valid.has_value()) {
        return std::unexpected(valid.error());
    }
    return r;
}

std::expected<void, std::string> validate_root_generation_hashes(const RootGenerationHashes& h) {
    if (!is_valid_sha256_hex(h.kernel_sha256) ||
        !is_valid_sha256_hex(h.system_sha256) ||
        !is_valid_sha256_hex(h.vendor_sha256) ||
        !is_valid_sha256_hex(h.ramdisk_sha256) ||
        !is_valid_sha256_hex(h.initial_userdata_sha256)) {
        return std::unexpected("invalid SHA-256 hex digest in generation hashes");
    }
    return {};
}

std::expected<void, std::string> validate_root_boot_manifest(const RootBootManifest& m) {
    if (m.schema != kRootStatusSchemaVersion) {
        return std::unexpected("unsupported boot.json schema");
    }
    if (!is_valid_root_contract_uuid(m.instance_uuid)) {
        return std::unexpected("invalid boot.json instanceUuid");
    }
    if (m.generation == 0u || m.generation > kMaxRootSafeInt) {
        return std::unexpected("invalid boot.json generation");
    }
    return validate_root_generation_hashes(m.hashes);
}

std::expected<std::string, std::string> serialize_root_boot_manifest_json(const RootBootManifest& m) {
    if (auto v = validate_root_boot_manifest(m); !v.has_value()) {
        return std::unexpected(v.error());
    }
    std::string out;
    out.reserve(512u);
    out.append("{\"schema\":");
    append_uint(out, m.schema);
    out.append(",\"instanceUuid\":");
    append_json_string(out, m.instance_uuid);
    out.append(",\"generation\":");
    append_uint(out, m.generation);
    out.append(",\"kernelSha256\":");
    append_json_string(out, m.hashes.kernel_sha256);
    out.append(",\"systemSha256\":");
    append_json_string(out, m.hashes.system_sha256);
    out.append(",\"vendorSha256\":");
    append_json_string(out, m.hashes.vendor_sha256);
    out.append(",\"ramdiskSha256\":");
    append_json_string(out, m.hashes.ramdisk_sha256);
    out.append(",\"initialUserdataSha256\":");
    append_json_string(out, m.hashes.initial_userdata_sha256);
    out.push_back('}');
    if (out.size() > kMaxRootJournalJsonBytes) {
        return std::unexpected("serialized boot.json exceeds byte limit");
    }
    return out;
}

std::expected<RootBootManifest, std::string> parse_root_boot_manifest_json(std::string_view json) {
    if (auto env = precheck_json_envelope(json, kMaxRootJournalJsonBytes); !env.has_value()) {
        return std::unexpected(env.error());
    }
    StrictJsonCursor cur(json);
    RootBootManifest m{};
    constexpr uint32_t kAllBits = 0xFFu;
    auto mask = cur.parse_object([&](std::string_view key, uint32_t seen)
                                     -> std::expected<uint32_t, std::string> {
        if (key == "schema") {
            auto bit = claim_bit(seen, 1u << 0, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_safe_uint();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            if (*v != kRootStatusSchemaVersion) { return std::unexpected("unsupported boot.json schema"); }
            m.schema = static_cast<uint32_t>(*v);
            return *bit;
        }
        if (key == "instanceUuid") {
            auto bit = claim_bit(seen, 1u << 1, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_string();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            m.instance_uuid = std::move(*v);
            return *bit;
        }
        if (key == "generation") {
            auto bit = claim_bit(seen, 1u << 2, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_safe_uint();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            m.generation = *v;
            return *bit;
        }
        if (key == "kernelSha256") {
            auto bit = claim_bit(seen, 1u << 3, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_string();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            m.hashes.kernel_sha256 = std::move(*v);
            return *bit;
        }
        if (key == "systemSha256") {
            auto bit = claim_bit(seen, 1u << 4, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_string();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            m.hashes.system_sha256 = std::move(*v);
            return *bit;
        }
        if (key == "vendorSha256") {
            auto bit = claim_bit(seen, 1u << 5, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_string();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            m.hashes.vendor_sha256 = std::move(*v);
            return *bit;
        }
        if (key == "ramdiskSha256") {
            auto bit = claim_bit(seen, 1u << 6, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_string();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            m.hashes.ramdisk_sha256 = std::move(*v);
            return *bit;
        }
        if (key == "initialUserdataSha256") {
            auto bit = claim_bit(seen, 1u << 7, key);
            if (!bit.has_value()) { return std::unexpected(bit.error()); }
            auto v = cur.parse_string();
            if (!v.has_value()) { return std::unexpected(v.error()); }
            m.hashes.initial_userdata_sha256 = std::move(*v);
            return *bit;
        }
        return std::unexpected("unknown key in boot.json");
    });
    if (!mask.has_value()) {
        return std::unexpected(mask.error());
    }
    if (*mask != kAllBits) {
        return std::unexpected("missing required key in boot.json");
    }
    if (auto end = cur.expect_end(); !end.has_value()) {
        return std::unexpected(end.error());
    }
    if (auto valid = validate_root_boot_manifest(m); !valid.has_value()) {
        return std::unexpected(valid.error());
    }
    return m;
}

} // namespace qiv::app
