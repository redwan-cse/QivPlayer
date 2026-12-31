// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace qiv::app {

inline constexpr size_t kMaxApkBundleEntries = 512u;
inline constexpr uint64_t kMaxApkBundleUncompressedBytes = 4ULL * 1024ULL * 1024ULL * 1024ULL;
inline constexpr size_t kMaxApkEntryPathBytes = 256u;

enum class ApkPackageKind : uint8_t {
    SingleApk = 0,
    SplitBundle,
    Unsupported,
};

struct ZipEntryMeta {
    std::string path;
    uint64_t uncompressed_size = 0ULL;
    uint16_t method = 0u;
    uint32_t external_attrs = 0u;
    uint64_t local_header_offset = 0ULL;
    uint64_t compressed_size = 0ULL;
    uint16_t flags = 0u;
};

struct SplitBundlePlan {
    std::vector<std::string> apk_entries;
    // {zip_rel_path, "/sdcard/Android/obb/<pkg>/<file>.obb"}
    std::vector<std::pair<std::string, std::string>> obb_entries;
};

namespace apk_bundle_detail {

[[nodiscard]] inline char ascii_lower(char c) noexcept {
    if (c >= 'A' && c <= 'Z') {
        return static_cast<char>(c - 'A' + 'a');
    }
    return c;
}

[[nodiscard]] inline std::string to_lower_ascii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        out.push_back(ascii_lower(c));
    }
    return out;
}

[[nodiscard]] inline bool ends_with_icase(std::string_view s, std::string_view suffix) noexcept {
    if (s.size() < suffix.size()) {
        return false;
    }
    const size_t off = s.size() - suffix.size();
    for (size_t i = 0u; i < suffix.size(); ++i) {
        if (ascii_lower(s[off + i]) != ascii_lower(suffix[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline uint16_t read_u16_le(std::span<const uint8_t> b, size_t off) noexcept {
    return static_cast<uint16_t>(b[off]) |
           static_cast<uint16_t>(static_cast<uint16_t>(b[off + 1u]) << 8);
}

[[nodiscard]] inline uint32_t read_u32_le(std::span<const uint8_t> b, size_t off) noexcept {
    return static_cast<uint32_t>(b[off]) |
           (static_cast<uint32_t>(b[off + 1u]) << 8) |
           (static_cast<uint32_t>(b[off + 2u]) << 16) |
           (static_cast<uint32_t>(b[off + 3u]) << 24);
}

[[nodiscard]] inline uint64_t read_u64_le(std::span<const uint8_t> b, size_t off) noexcept {
    return static_cast<uint64_t>(read_u32_le(b, off)) |
           (static_cast<uint64_t>(read_u32_le(b, off + 4u)) << 32);
}

enum class SplitAbiKind : uint8_t {
    UniversalOrOther = 0,
    X86_64,
    Arm64V8a,
    Arm32,
    X86_32,
    UnsupportedAbi,
};

[[nodiscard]] inline bool has_delimited_token(std::string_view normalized, std::string_view token) noexcept {
    size_t pos = 0u;
    while ((pos = normalized.find(token, pos)) != std::string_view::npos) {
        const bool left_ok = (pos == 0u) ||
                             normalized[pos - 1u] == '.' ||
                             normalized[pos - 1u] == '_' ||
                             normalized[pos - 1u] == '/';
        const size_t end = pos + token.size();
        const bool right_ok = (end == normalized.size()) ||
                              normalized[end] == '.' ||
                              normalized[end] == '_';
        if (left_ok && right_ok) {
            return true;
        }
        pos += 1u;
    }
    return false;
}

[[nodiscard]] inline SplitAbiKind classify_apk_abi_split(std::string_view rel_path) {
    const size_t slash = rel_path.rfind('/');
    const std::string_view filename = (slash == std::string_view::npos)
                                          ? rel_path
                                          : rel_path.substr(slash + 1u);
    std::string norm;
    norm.reserve(filename.size());
    for (char c : filename) {
        norm.push_back((c == '-') ? '_' : ascii_lower(c));
    }
    if (norm.ends_with(".apk")) {
        norm.resize(norm.size() - 4u);
    }

    if (has_delimited_token(norm, "x86_64") || has_delimited_token(norm, "amd64")) {
        return SplitAbiKind::X86_64;
    }
    if (has_delimited_token(norm, "arm64_v8a") || has_delimited_token(norm, "arm64")) {
        return SplitAbiKind::Arm64V8a;
    }
    if (has_delimited_token(norm, "armeabi_v7a") || has_delimited_token(norm, "armeabi") ||
        has_delimited_token(norm, "armv7")) {
        return SplitAbiKind::Arm32;
    }
    if (has_delimited_token(norm, "x86") || has_delimited_token(norm, "i686")) {
        return SplitAbiKind::X86_32;
    }
    if (has_delimited_token(norm, "mips") || has_delimited_token(norm, "mips64") ||
        has_delimited_token(norm, "riscv64")) {
        return SplitAbiKind::UnsupportedAbi;
    }
    return SplitAbiKind::UniversalOrOther;
}

[[nodiscard]] inline bool is_primary_base_apk_name(std::string_view rel_path) noexcept {
    const size_t slash = rel_path.rfind('/');
    const std::string_view filename = (slash == std::string_view::npos)
                                          ? rel_path
                                          : rel_path.substr(slash + 1u);
    const std::string lower = to_lower_ascii(filename);
    return lower == "base.apk" ||
           (!lower.starts_with("config.") && !lower.starts_with("split_config."));
}

[[nodiscard]] inline bool is_safe_obb_filename(std::string_view name) noexcept {
    if (name.size() < 5u || name.size() > 160u || !ends_with_icase(name, ".obb")) {
        return false;
    }
    if (name.find("..") != std::string_view::npos) {
        return false;
    }
    for (char c : name) {
        const bool ok = (c >= 'A' && c <= 'Z') ||
                        (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') ||
                        c == '.' || c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline bool is_valid_utf8(std::string_view s) noexcept {
    size_t i = 0u;
    while (i < s.size()) {
        const unsigned char b0 = static_cast<unsigned char>(s[i]);
        if (b0 <= 0x7Fu) {
            ++i;
            continue;
        }
        if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1u >= s.size()) {
                return false;
            }
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1u]);
            if ((b1 & 0xC0u) != 0x80u) {
                return false;
            }
            i += 2u;
            continue;
        }
        if (b0 >= 0xE0u && b0 <= 0xEFu) {
            if (i + 2u >= s.size()) {
                return false;
            }
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1u]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2u]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) {
                return false;
            }
            // Reject overlong 3-byte sequences and UTF-16 surrogates (U+D800..U+DFFF).
            if ((b0 == 0xE0u && b1 < 0xA0u) || (b0 == 0xEDu && b1 >= 0xA0u)) {
                return false;
            }
            i += 3u;
            continue;
        }
        if (b0 >= 0xF0u && b0 <= 0xF4u) {
            if (i + 3u >= s.size()) {
                return false;
            }
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1u]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2u]);
            const unsigned char b3 = static_cast<unsigned char>(s[i + 3u]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) {
                return false;
            }
            if ((b0 == 0xF0u && b1 < 0x90u) || (b0 == 0xF4u && b1 >= 0x90u)) {
                return false;
            }
            i += 4u;
            continue;
        }
        return false;
    }
    return true;
}

[[nodiscard]] inline bool is_win32_reserved_basename(std::string_view seg) noexcept {
    const size_t dot = seg.find('.');
    const std::string_view stem = (dot == std::string_view::npos) ? seg : seg.substr(0u, dot);
    if (stem.size() < 3u || stem.size() > 4u) {
        return false;
    }
    char lo[4]{};
    for (size_t i = 0u; i < stem.size(); ++i) {
        lo[i] = ascii_lower(stem[i]);
    }
    const std::string_view s(lo, stem.size());
    if (s == "con" || s == "prn" || s == "aux" || s == "nul") {
        return true;
    }
    if (s.size() == 4u && (s.starts_with("com") || s.starts_with("lpt")) &&
        s[3] >= '1' && s[3] <= '9') {
        return true;
    }
    return false;
}

} // namespace apk_bundle_detail

[[nodiscard]] inline ApkPackageKind classify_apk_package_path(std::string_view utf8_path) noexcept {
    if (utf8_path.empty() || utf8_path.size() > 1024u) {
        return ApkPackageKind::Unsupported;
    }
    if (apk_bundle_detail::ends_with_icase(utf8_path, ".apk")) {
        return ApkPackageKind::SingleApk;
    }
    if (apk_bundle_detail::ends_with_icase(utf8_path, ".apks") ||
        apk_bundle_detail::ends_with_icase(utf8_path, ".xapk") ||
        apk_bundle_detail::ends_with_icase(utf8_path, ".apkm")) {
        return ApkPackageKind::SplitBundle;
    }
    return ApkPackageKind::Unsupported;
}

[[nodiscard]] inline bool is_valid_android_package_name(std::string_view pkg) noexcept {
    if (pkg.size() < 3u || pkg.size() > 128u) {
        return false;
    }
    size_t seg_count = 0u;
    size_t pos = 0u;
    while (pos <= pkg.size()) {
        const size_t dot = pkg.find('.', pos);
        const std::string_view seg = (dot == std::string_view::npos)
                                         ? pkg.substr(pos)
                                         : pkg.substr(pos, dot - pos);
        if (seg.empty()) {
            return false;
        }
        const char first = seg[0];
        if (!((first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z'))) {
            return false;
        }
        for (char c : seg) {
            const bool ok = (c >= 'A' && c <= 'Z') ||
                            (c >= 'a' && c <= 'z') ||
                            (c >= '0' && c <= '9') ||
                            c == '_';
            if (!ok) {
                return false;
            }
        }
        ++seg_count;
        if (dot == std::string_view::npos) {
            break;
        }
        pos = dot + 1u;
    }
    return seg_count >= 2u;
}

// Rejects empty paths, >256 bytes, invalid UTF-8, control/NUL chars, backslashes, drive/ADS colons,
// bsdtar/Win32 glob & invalid chars (* ? [ ] " < > |), leading/trailing '/', empty segments ('//'),
// '.' / '..' traversal segments, trailing '.' or ' ' in segments, and Win32 reserved device names.
[[nodiscard]] inline bool is_safe_zip_relative_path(std::string_view rel) noexcept {
    if (rel.empty() || rel.size() > kMaxApkEntryPathBytes) {
        return false;
    }
    if (rel.front() == '/' || rel.front() == '\\' || rel.back() == '/') {
        return false;
    }
    if (!apk_bundle_detail::is_valid_utf8(rel)) {
        return false;
    }
    for (unsigned char c : rel) {
        if (c < 0x20u || c == 0x7Fu || c == '\\' || c == ':' ||
            c == '*' || c == '?' || c == '[' || c == ']' ||
            c == '"' || c == '<' || c == '>' || c == '|') {
            return false;
        }
    }
    size_t pos = 0u;
    while (pos < rel.size()) {
        const size_t slash = rel.find('/', pos);
        const std::string_view seg = (slash == std::string_view::npos)
                                         ? rel.substr(pos)
                                         : rel.substr(pos, slash - pos);
        if (seg.empty() || seg == "." || seg == ".." ||
            seg.back() == '.' || seg.back() == ' ' ||
            apk_bundle_detail::is_win32_reserved_basename(seg)) {
            return false;
        }
        if (slash == std::string_view::npos) {
            break;
        }
        pos = slash + 1u;
    }
    return true;
}

// Cross-checks a ZIP Local File Header (30-byte fixed header + filename bytes)
// against its Central Directory ZipEntryMeta to reject CD-vs-LFH spoofing before extraction.
[[nodiscard]] inline std::expected<void, std::string> verify_zip_local_file_header(
    std::span<const uint8_t> lfh_bytes,
    const ZipEntryMeta& expected) {
    using namespace apk_bundle_detail;
    constexpr size_t kLfhFixedSize = 30u;
    if (lfh_bytes.size() < kLfhFixedSize) {
        return std::unexpected("Truncated ZIP Local File Header");
    }
    if (read_u32_le(lfh_bytes, 0u) != 0x04034B50u) {
        return std::unexpected("Invalid ZIP Local File Header signature");
    }
    const uint16_t lfh_flags = read_u16_le(lfh_bytes, 6u);
    if ((lfh_flags & 0x0001u) != 0u) {
        return std::unexpected("Encrypted ZIP entry is not supported");
    }
    const uint16_t lfh_method = read_u16_le(lfh_bytes, 8u);
    if ((lfh_method != 0u && lfh_method != 8u) || lfh_method != expected.method) {
        return std::unexpected("ZIP Local File Header compression method disagrees with Central Directory");
    }
    const uint16_t lfh_name_len = read_u16_le(lfh_bytes, 26u);
    if (lfh_name_len != expected.path.size() ||
        lfh_bytes.size() - kLfhFixedSize < static_cast<size_t>(lfh_name_len)) {
        return std::unexpected("ZIP Local File Header filename length disagrees with Central Directory");
    }
    const std::string_view lfh_name(
        reinterpret_cast<const char*>(lfh_bytes.data() + kLfhFixedSize), lfh_name_len);
    if (lfh_name != expected.path) {
        return std::unexpected("ZIP Local File Header filename disagrees with Central Directory");
    }
    const bool has_data_desc = (lfh_flags & 0x0008u) != 0u;
    const uint32_t lfh_uncomp = read_u32_le(lfh_bytes, 22u);
    if (!has_data_desc && lfh_uncomp != 0xFFFFFFFFu &&
        expected.uncompressed_size < 0xFFFFFFFFULL &&
        static_cast<uint64_t>(lfh_uncomp) != expected.uncompressed_size) {
        return std::unexpected("ZIP Local File Header uncompressed size disagrees with Central Directory");
    }
    return {};
}

[[nodiscard]] inline std::expected<std::vector<ZipEntryMeta>, std::string> parse_zip_central_directory(
    std::span<const uint8_t> tail_or_file,
    uint64_t total_file_bytes = 0ULL) {
    using namespace apk_bundle_detail;
    constexpr size_t kEocdMinSize = 22u;
    constexpr size_t kMaxCommentLen = 65535u;
    if (tail_or_file.size() < kEocdMinSize) {
        return std::unexpected("ZIP archive is too small to contain an EOCD record");
    }

    const uint64_t file_size = (total_file_bytes >= tail_or_file.size())
                                   ? total_file_bytes
                                   : static_cast<uint64_t>(tail_or_file.size());
    const uint64_t slice_base = file_size - static_cast<uint64_t>(tail_or_file.size());

    // Locate EOCD record scanning backward from end of buffer.
    const size_t min_eocd_pos =
        (tail_or_file.size() > kEocdMinSize + kMaxCommentLen)
            ? (tail_or_file.size() - kEocdMinSize - kMaxCommentLen)
            : 0u;
    size_t eocd_pos = std::string::npos;
    for (size_t pos = tail_or_file.size() - kEocdMinSize;; --pos) {
        if (read_u32_le(tail_or_file, pos) == 0x06054B50u) {
            const uint16_t comment_len = read_u16_le(tail_or_file, pos + 20u);
            if (pos + kEocdMinSize + static_cast<size_t>(comment_len) == tail_or_file.size()) {
                eocd_pos = pos;
                break;
            }
        }
        if (pos == min_eocd_pos) {
            break;
        }
    }
    if (eocd_pos == std::string::npos) {
        return std::unexpected("ZIP archive missing valid End of Central Directory (EOCD)");
    }

    const uint16_t disk_num = read_u16_le(tail_or_file, eocd_pos + 4u);
    const uint16_t cd_disk = read_u16_le(tail_or_file, eocd_pos + 6u);
    if (disk_num != 0u || cd_disk != 0u) {
        return std::unexpected("Multi-disk ZIP archives are not supported");
    }

    uint64_t cd_entries = read_u16_le(tail_or_file, eocd_pos + 10u);
    uint64_t cd_size = read_u32_le(tail_or_file, eocd_pos + 12u);
    uint64_t cd_offset = read_u32_le(tail_or_file, eocd_pos + 16u);

    // Optional ZIP64 EOCD Locator (20 bytes immediately preceding EOCD).
    if ((cd_entries == 0xFFFFu || cd_size == 0xFFFFFFFFu || cd_offset == 0xFFFFFFFFu) &&
        eocd_pos >= 20u && read_u32_le(tail_or_file, eocd_pos - 20u) == 0x07064B50u) {
        const uint32_t z64_disk = read_u32_le(tail_or_file, eocd_pos - 16u);
        const uint64_t z64_eocd_off = read_u64_le(tail_or_file, eocd_pos - 12u);
        const uint32_t total_disks = read_u32_le(tail_or_file, eocd_pos - 4u);
        if (z64_disk != 0u || total_disks > 1u) {
            return std::unexpected("Multi-disk ZIP64 archives are not supported");
        }
        if (z64_eocd_off < slice_base || z64_eocd_off > file_size ||
            (z64_eocd_off - slice_base) + 56ULL > tail_or_file.size()) {
            return std::unexpected("ZIP64 EOCD offset is out of bounds");
        }
        const size_t z64_pos = static_cast<size_t>(z64_eocd_off - slice_base);
        if (read_u32_le(tail_or_file, z64_pos) != 0x06064B50u) {
            return std::unexpected("Invalid ZIP64 EOCD signature");
        }
        cd_entries = read_u64_le(tail_or_file, z64_pos + 32u);
        cd_size = read_u64_le(tail_or_file, z64_pos + 40u);
        cd_offset = read_u64_le(tail_or_file, z64_pos + 48u);
    }

    if (cd_entries == 0ULL) {
        return std::unexpected("ZIP archive contains zero entries");
    }
    if (cd_entries > kMaxApkBundleEntries) {
        return std::unexpected("ZIP archive exceeds maximum allowed entry count (512)");
    }
    if (cd_offset < slice_base || cd_offset > file_size || cd_size > file_size - cd_offset) {
        return std::unexpected("ZIP Central Directory lies outside archive bounds");
    }
    const size_t cd_start = static_cast<size_t>(cd_offset - slice_base);
    if (cd_size > tail_or_file.size() - cd_start) {
        return std::unexpected("ZIP Central Directory truncated inside buffer");
    }
    const size_t cd_end = cd_start + static_cast<size_t>(cd_size);

    std::vector<ZipEntryMeta> out;
    out.reserve(static_cast<size_t>(cd_entries));
    std::unordered_set<std::string> seen_lower_paths;
    seen_lower_paths.reserve(static_cast<size_t>(cd_entries));
    uint64_t total_uncompressed = 0ULL;

    size_t cur = cd_start;
    for (uint64_t i = 0ULL; i < cd_entries; ++i) {
        constexpr size_t kCdHeaderSize = 46u;
        if (cur > cd_end || cd_end - cur < kCdHeaderSize) {
            return std::unexpected("Truncated ZIP Central Directory entry header");
        }
        if (read_u32_le(tail_or_file, cur) != 0x02014B50u) {
            return std::unexpected("Invalid ZIP Central Directory header signature");
        }
        const uint16_t version_made_by = read_u16_le(tail_or_file, cur + 4u);
        const uint16_t flags = read_u16_le(tail_or_file, cur + 8u);
        const uint16_t method = read_u16_le(tail_or_file, cur + 10u);
        uint64_t comp_size = read_u32_le(tail_or_file, cur + 20u);
        uint64_t uncomp_size = read_u32_le(tail_or_file, cur + 24u);
        const uint16_t name_len = read_u16_le(tail_or_file, cur + 28u);
        const uint16_t extra_len = read_u16_le(tail_or_file, cur + 30u);
        const uint16_t comment_len = read_u16_le(tail_or_file, cur + 32u);
        const uint32_t external_attrs = read_u32_le(tail_or_file, cur + 38u);
        uint64_t local_off = read_u32_le(tail_or_file, cur + 42u);

        if ((flags & 0x0001u) != 0u) {
            return std::unexpected("Encrypted ZIP archives are not supported");
        }
        if (method != 0u && method != 8u) {
            return std::unexpected("ZIP archive uses unsupported compression method");
        }

        const size_t tail_bytes = static_cast<size_t>(name_len) +
                                  static_cast<size_t>(extra_len) +
                                  static_cast<size_t>(comment_len);
        if (cd_end - (cur + kCdHeaderSize) < tail_bytes) {
            return std::unexpected("Truncated ZIP Central Directory entry payload");
        }

        const size_t name_off = cur + kCdHeaderSize;
        const size_t extra_off = name_off + name_len;
        const std::string_view raw_name(
            reinterpret_cast<const char*>(tail_or_file.data() + name_off), name_len);

        // Parse ZIP64 extra field (0x0001) in strict PKWARE order when 32-bit sentinels are present.
        const bool need_z64_uncomp = (uncomp_size == 0xFFFFFFFFu);
        const bool need_z64_comp = (comp_size == 0xFFFFFFFFu);
        const bool need_z64_off = (local_off == 0xFFFFFFFFu);
        if (need_z64_uncomp || need_z64_comp || need_z64_off) {
            bool resolved_z64 = false;
            size_t epos = extra_off;
            const size_t eend = extra_off + extra_len;
            while (eend - epos >= 4u) {
                const uint16_t hdr_id = read_u16_le(tail_or_file, epos);
                const uint16_t hdr_sz = read_u16_le(tail_or_file, epos + 2u);
                epos += 4u;
                if (eend - epos < hdr_sz) {
                    return std::unexpected("Malformed ZIP extra field");
                }
                if (hdr_id == 0x0001u) {
                    size_t zpos = epos;
                    const size_t zend = epos + hdr_sz;
                    if (need_z64_uncomp) {
                        if (zend - zpos < 8u) {
                            return std::unexpected("Truncated ZIP64 uncompressed size extra field");
                        }
                        uncomp_size = read_u64_le(tail_or_file, zpos);
                        zpos += 8u;
                    }
                    if (need_z64_comp) {
                        if (zend - zpos < 8u) {
                            return std::unexpected("Truncated ZIP64 compressed size extra field");
                        }
                        comp_size = read_u64_le(tail_or_file, zpos);
                        zpos += 8u;
                    }
                    if (need_z64_off) {
                        if (zend - zpos < 8u) {
                            return std::unexpected("Truncated ZIP64 local header offset extra field");
                        }
                        local_off = read_u64_le(tail_or_file, zpos);
                        zpos += 8u;
                    }
                    resolved_z64 = true;
                    break;
                }
                epos += hdr_sz;
            }
            if (!resolved_z64) {
                return std::unexpected("Missing required ZIP64 extra field");
            }
        }

        if (local_off > file_size || file_size - local_off < 30ULL) {
            return std::unexpected("ZIP local file header offset lies outside archive bounds");
        }

        // Review Focus #4: Reject Unix symlinks (0120000) and Windows reparse points (0x0400).
        const uint32_t unix_mode = (external_attrs >> 16) & 0170000u;
        if (unix_mode == 0120000u) {
            return std::unexpected("ZIP archive contains forbidden symlink entry");
        }
        const uint8_t host_os = static_cast<uint8_t>(version_made_by >> 8);
        if ((host_os == 0u || host_os == 10u || host_os == 14u) &&
            ((external_attrs & 0x0400u) != 0u)) {
            return std::unexpected("ZIP archive contains forbidden Windows reparse/symlink entry");
        }

        // Validate path safety (directory entries ending with '/' must be 0 bytes and safe when stripped).
        const bool is_dir_entry = !raw_name.empty() && raw_name.back() == '/';
        const std::string_view canonical_rel =
            is_dir_entry ? raw_name.substr(0u, raw_name.size() - 1u) : raw_name;
        if (is_dir_entry) {
            if (uncomp_size != 0ULL) {
                return std::unexpected("ZIP directory entry has non-zero uncompressed size");
            }
            if (!is_safe_zip_relative_path(canonical_rel)) {
                return std::unexpected("ZIP archive contains unsafe directory path");
            }
        } else {
            if (!is_safe_zip_relative_path(canonical_rel)) {
                return std::unexpected("ZIP archive contains unsafe path (traversal, absolute, glob, reserved, or control chars)");
            }
        }

        // Reject duplicate or ASCII case-insensitive colliding paths (NTFS collision protection).
        if (!seen_lower_paths.insert(to_lower_ascii(canonical_rel)).second) {
            return std::unexpected("ZIP archive contains duplicate or case-colliding entry paths");
        }

        // Overflow-checked uncompressed decompression-bomb limit (<= 4 GiB total).
        if (uncomp_size > kMaxApkBundleUncompressedBytes ||
            total_uncompressed > kMaxApkBundleUncompressedBytes - uncomp_size) {
            return std::unexpected("ZIP archive exceeds 4 GiB uncompressed size cap");
        }
        total_uncompressed += uncomp_size;

        if (!is_dir_entry) {
            out.push_back(ZipEntryMeta{
                .path = std::string(raw_name),
                .uncompressed_size = uncomp_size,
                .method = method,
                .external_attrs = external_attrs,
                .local_header_offset = local_off,
                .compressed_size = comp_size,
                .flags = flags,
            });
        }
        cur = extra_off + extra_len + comment_len;
    }

    return out;
}

[[nodiscard]] inline std::expected<SplitBundlePlan, std::string> plan_split_apk_bundle(
    std::span<const ZipEntryMeta> entries) {
    using namespace apk_bundle_detail;

    std::vector<std::string> universal_apks;
    std::vector<std::string> x86_64_apks;
    std::vector<std::string> arm64_apks;
    bool saw_32bit_or_unsupported_abi = false;
    SplitBundlePlan plan{};

    for (const auto& e : entries) {
        if (!is_safe_zip_relative_path(e.path)) {
            return std::unexpected("Unsafe entry path in split bundle plan");
        }
        if (e.path.starts_with("__MACOSX/")) {
            continue;
        }
        if (ends_with_icase(e.path, ".apk")) {
            switch (classify_apk_abi_split(e.path)) {
                case SplitAbiKind::X86_64:
                    x86_64_apks.push_back(e.path);
                    break;
                case SplitAbiKind::Arm64V8a:
                    arm64_apks.push_back(e.path);
                    break;
                case SplitAbiKind::Arm32:
                case SplitAbiKind::X86_32:
                case SplitAbiKind::UnsupportedAbi:
                    saw_32bit_or_unsupported_abi = true;
                    break;
                case SplitAbiKind::UniversalOrOther:
                    universal_apks.push_back(e.path);
                    break;
            }
            continue;
        }

        // Map valid Android/obb/<pkg>/<file>.obb entries.
        const std::string lower_path = to_lower_ascii(e.path);
        if (lower_path.starts_with("android/obb/")) {
            const std::string_view rest = std::string_view(e.path).substr(12u);
            const size_t slash = rest.find('/');
            if (slash != std::string_view::npos && rest.find('/', slash + 1u) == std::string_view::npos) {
                const std::string_view pkg = rest.substr(0u, slash);
                const std::string_view fname = rest.substr(slash + 1u);
                if (is_valid_android_package_name(pkg) && is_safe_obb_filename(fname)) {
                    plan.obb_entries.emplace_back(
                        e.path,
                        "/sdcard/Android/obb/" + std::string(pkg) + "/" + std::string(fname));
                }
            }
        }
    }

    if (saw_32bit_or_unsupported_abi && x86_64_apks.empty() && arm64_apks.empty()) {
        return std::unexpected(
            "Bundle contains only 32-bit ABI splits (armeabi-v7a/x86); 32-bit ABI support arrives in Phase 7C.");
    }

    plan.apk_entries = std::move(universal_apks);
    if (!x86_64_apks.empty()) {
        plan.apk_entries.insert(plan.apk_entries.end(), x86_64_apks.begin(), x86_64_apks.end());
    } else if (!arm64_apks.empty()) {
        plan.apk_entries.insert(plan.apk_entries.end(), arm64_apks.begin(), arm64_apks.end());
    }

    if (plan.apk_entries.empty()) {
        return std::unexpected("Bundle contains no installable .apk files");
    }

    // Order deterministically with primary/base APK first.
    std::stable_sort(
        plan.apk_entries.begin(),
        plan.apk_entries.end(),
        [](const std::string& a, const std::string& b) {
            const bool a_base = is_primary_base_apk_name(a);
            const bool b_base = is_primary_base_apk_name(b);
            if (a_base != b_base) {
                return a_base;
            }
            return a < b;
        });
    std::sort(plan.obb_entries.begin(), plan.obb_entries.end());
    return plan;
}

#ifdef _WIN32

struct StagedApkBundle {
    std::filesystem::path staging_dir;
    std::vector<std::filesystem::path> apk_paths;
    // {staged_host_obb_path, "/sdcard/Android/obb/<pkg>/<file>.obb"}
    std::vector<std::pair<std::filesystem::path, std::string>> obb_files;

    StagedApkBundle() = default;
    ~StagedApkBundle() noexcept;
    StagedApkBundle(StagedApkBundle&& other) noexcept;
    StagedApkBundle& operator=(StagedApkBundle&& other) noexcept;
    StagedApkBundle(const StagedApkBundle&) = delete;
    StagedApkBundle& operator=(const StagedApkBundle&) = delete;

    void cleanup() noexcept;
};

[[nodiscard]] std::expected<StagedApkBundle, std::string> stage_apk_bundle_for_install(
    const std::filesystem::path& bundle_path,
    const std::atomic<bool>* cancel = nullptr);

#endif

} // namespace qiv::app
