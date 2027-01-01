// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vmm/adb_key_cpio.hpp"

#include <Windows.h>

#include <cstdio>
#include <cstring>
#include <fstream>

namespace qiv::vmm {

namespace {

bool is_base64_char(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') ||
           c == '+' || c == '/' || c == '=';
}

bool is_comment_char(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') ||
           c == '.' || c == '_' || c == '@' || c == '-';
}

bool is_valid_cpio_filename(std::string_view name) noexcept {
    if (name.empty() || name.size() > 128u || name[0] == '/' || name[0] == '\\') {
        return false;
    }
    if (name.find("..") != std::string_view::npos) {
        return false;
    }
    for (char c : name) {
        const bool ok = (c >= 'A' && c <= 'Z') ||
                        (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') ||
                        c == '.' || c == '_' || c == '-' || c == '/';
        if (!ok) {
            return false;
        }
    }
    return true;
}

void append_bytes(std::vector<std::byte>& dst, std::string_view src) {
    const size_t old_sz = dst.size();
    dst.resize(old_sz + src.size());
    if (!src.empty()) {
        std::memcpy(dst.data() + old_sz, src.data(), src.size());
    }
}

void append_pad4(std::vector<std::byte>& dst) {
    const size_t pad = (4u - (dst.size() % 4u)) % 4u;
    for (size_t i = 0u; i < pad; ++i) {
        dst.push_back(std::byte{0});
    }
}

void append_newc_record(
    std::vector<std::byte>& out,
    uint32_t ino,
    uint32_t mode,
    uint32_t nlink,
    std::string_view name,
    std::string_view payload) {
    char hdr[111]{};
    const uint32_t namesize = static_cast<uint32_t>(name.size() + 1u);
    const uint32_t filesize = static_cast<uint32_t>(payload.size());
    std::snprintf(
        hdr, sizeof(hdr),
        "070701%08X%08X0000000000000000%08X00000000%08X00000000000000000000000000000000%08X00000000",
        ino, mode, nlink, filesize, namesize);
    append_bytes(out, std::string_view(hdr, 110u));
    append_bytes(out, name);
    out.push_back(std::byte{0});
    append_pad4(out);
    append_bytes(out, payload);
    append_pad4(out);
}

bool has_reparse_ancestor(const std::filesystem::path& path) noexcept {
    std::error_code ec;
    std::filesystem::path cur = std::filesystem::absolute(path, ec);
    if (ec || cur.empty()) {
        return true;
    }
    const auto root = cur.root_path();
    while (!cur.empty() && cur != root) {
        const DWORD attrs = GetFileAttributesW(cur.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            return true;
        }
        if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
            return true;
        }
        const auto parent = cur.parent_path();
        if (parent == cur) {
            break;
        }
        cur = parent;
    }
    return false;
}

bool is_regular_non_reparse_file(const std::filesystem::path& path) noexcept {
    if (path.empty()) {
        return false;
    }
    if (has_reparse_ancestor(path)) {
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

std::filesystem::path find_local_adb_pubkey_path() {
    wchar_t env_buf[MAX_PATH]{};
    std::error_code ec;
    if (const DWORD n = GetEnvironmentVariableW(L"ANDROID_USER_HOME", env_buf, MAX_PATH);
        n > 0u && n < MAX_PATH) {
        const auto cand = std::filesystem::path(env_buf) / L"adbkey.pub";
        if (std::filesystem::is_regular_file(cand, ec) && !ec) {
            return cand;
        }
    }
    if (const DWORD n = GetEnvironmentVariableW(L"USERPROFILE", env_buf, MAX_PATH);
        n > 0u && n < MAX_PATH) {
        const auto cand = std::filesystem::path(env_buf) / L".android" / L"adbkey.pub";
        if (std::filesystem::is_regular_file(cand, ec) && !ec) {
            return cand;
        }
    }
    return {};
}

} // namespace

std::optional<std::string> validate_adb_pubkey_line(std::string_view raw) {
    while (!raw.empty() && (raw.back() == '\r' || raw.back() == '\n')) {
        raw.remove_suffix(1u);
    }
    if (raw.empty()) {
        return std::nullopt;
    }
    // Reject any embedded newline or control characters outright.
    for (char c : raw) {
        if (static_cast<unsigned char>(c) < 0x20u || static_cast<unsigned char>(c) > 0x7Eu) {
            return std::nullopt;
        }
    }

    const size_t sp = raw.find(' ');
    const std::string_view key_b64 = (sp == std::string_view::npos) ? raw : raw.substr(0u, sp);
    if (key_b64.size() < 128u || key_b64.size() > 1536u) {
        return std::nullopt;
    }
    for (char c : key_b64) {
        if (!is_base64_char(c)) {
            return std::nullopt;
        }
    }

    if (sp == std::string_view::npos) {
        return std::string(key_b64);
    }

    const std::string_view comment = raw.substr(sp + 1u);
    if (comment.empty() || comment.size() > 64u) {
        return std::nullopt;
    }
    for (char c : comment) {
        if (!is_comment_char(c)) {
            return std::nullopt;
        }
    }

    std::string out;
    out.reserve(key_b64.size() + 1u + comment.size());
    out.append(key_b64);
    out.push_back(' ');
    out.append(comment);
    return out;
}

std::optional<std::vector<std::byte>> build_single_file_newc_cpio(
    std::string_view filename,
    std::string_view content,
    uint32_t mode) {
    if (!is_valid_cpio_filename(filename) || content.size() > 65536u) {
        return std::nullopt;
    }
    std::vector<std::byte> out;
    out.reserve(256u + filename.size() + content.size());
    append_newc_record(out, 1u, mode, 1u, filename, content);
    append_newc_record(out, 0u, 0u, 1u, "TRAILER!!!", {});
    return out;
}

std::vector<std::byte> concat_initramfs_cpio(
    std::span<const std::byte> base,
    std::span<const std::byte> overlay) {
    if (overlay.empty()) {
        return std::vector<std::byte>(base.begin(), base.end());
    }
    const size_t pad = (4u - (base.size() % 4u)) % 4u;
    std::vector<std::byte> combined;
    combined.reserve(base.size() + pad + overlay.size());
    combined.insert(combined.end(), base.begin(), base.end());
    combined.insert(combined.end(), pad, std::byte{0});
    combined.insert(combined.end(), overlay.begin(), overlay.end());
    return combined;
}

std::expected<std::vector<std::byte>, std::string>
load_adb_key_initramfs_overlay_from_file_checked(
    const std::filesystem::path& pubkey_path) {
    if (pubkey_path.empty()) {
        return std::unexpected("adbkey.pub path is empty");
    }
    if (!is_regular_non_reparse_file(pubkey_path)) {
        return std::unexpected("adbkey.pub is missing, non-regular, or traverses a reparse point");
    }
    std::ifstream ifs(pubkey_path, std::ios::binary);
    if (!ifs.is_open()) {
        return std::unexpected("failed to open adbkey.pub");
    }
    std::string raw(2049u, '\0');
    ifs.read(raw.data(), 2049);
    const std::streamsize got = ifs.gcount();
    if (got <= 0 || got > 2048) {
        return std::unexpected("adbkey.pub is empty or exceeds 2048 bytes");
    }
    raw.resize(static_cast<size_t>(got));

    const auto validated = validate_adb_pubkey_line(raw);
    std::string payload;
    if (validated.has_value()) {
        payload = *validated;
    } else {
        // Fallback for valid Windows adbkey.pub files whose optional "<USER>@<HOST>" comment
        // contains spaces or non-ASCII UTF-8 characters (e.g. "John Doe@PC" or "José@PC").
        // Still strictly reject embedded newlines, ASCII control chars, shell metacharacters,
        // or malformed/oversized base64 key tokens.
        std::string_view sv(raw);
        while (!sv.empty() && (sv.back() == '\r' || sv.back() == '\n')) {
            sv.remove_suffix(1u);
        }
        if (sv.empty()) {
            return std::unexpected("adbkey.pub is empty after trimming line endings");
        }
        for (char c : sv) {
            const unsigned char u = static_cast<unsigned char>(c);
            if (u < 0x20u || u == 0x7Fu) {
                return std::unexpected("adbkey.pub contains embedded newline or control characters");
            }
        }
        const size_t sp = sv.find(' ');
        if (sp == std::string_view::npos) {
            return std::unexpected("adbkey.pub failed single-line validation");
        }
        const std::string_view key_b64 = sv.substr(0u, sp);
        if (key_b64.size() < 128u || key_b64.size() > 1536u) {
            return std::unexpected("adbkey.pub base64 key length is out of range");
        }
        for (char c : key_b64) {
            if (!is_base64_char(c)) {
                return std::unexpected("adbkey.pub contains invalid base64 characters");
            }
        }
        const std::string_view comment = sv.substr(sp + 1u);
        if (comment.empty() || comment.size() > 128u) {
            return std::unexpected("adbkey.pub comment length is out of range");
        }
        for (char c : comment) {
            if (c == ';' || c == '&' || c == '|' || c == '$' || c == '`' ||
                c == '"' || c == '\'' || c == '\\' || c == '<' || c == '>') {
                return std::unexpected("adbkey.pub comment contains disallowed shell metacharacters");
            }
        }
        payload.reserve(key_b64.size() + 10u);
        payload.append(key_b64);
        payload.append(" qiv@host");
    }
    payload.push_back('\n');
    auto cpio = build_single_file_newc_cpio("qiv_host_adb_key", payload, 0100600u);
    if (!cpio.has_value()) {
        return std::unexpected("failed to build newc CPIO archive for qiv_host_adb_key");
    }
    return std::move(*cpio);
}

std::vector<std::byte> load_adb_key_initramfs_overlay_from_file(
    const std::filesystem::path& pubkey_path) {
    auto res = load_adb_key_initramfs_overlay_from_file_checked(pubkey_path);
    return res.has_value() ? std::move(*res) : std::vector<std::byte>{};
}

std::vector<std::byte> load_local_adb_key_initramfs_overlay() {
    const auto path = find_local_adb_pubkey_path();
    if (path.empty()) {
        return {};
    }
    return load_adb_key_initramfs_overlay_from_file(path);
}

} // namespace qiv::vmm
