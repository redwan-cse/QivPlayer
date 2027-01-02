// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace qiv::phase7b {

namespace detail {

[[nodiscard]] inline std::string_view trim_sv(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1u);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1u);
    }
    return sv;
}

[[nodiscard]] inline std::string_view extract_xml_attr(std::string_view tag, std::string_view attr_name) noexcept {
    if (attr_name.empty()) {
        return {};
    }
    size_t pos = tag.find(attr_name);
    while (pos != std::string_view::npos) {
        const bool boundary_ok =
            (pos == 0u) || (tag[pos - 1u] == ' ' || tag[pos - 1u] == '\t' || tag[pos - 1u] == '\r' || tag[pos - 1u] == '\n');
        const size_t eq_pos = pos + attr_name.size();
        if (boundary_ok && eq_pos + 1u < tag.size() && tag[eq_pos] == '=' && tag[eq_pos + 1u] == '"') {
            const size_t val_start = eq_pos + 2u;
            const size_t val_end = tag.find('"', val_start);
            if (val_end != std::string_view::npos) {
                return tag.substr(val_start, val_end - val_start);
            }
            return {};
        }
        pos = tag.find(attr_name, pos + 1u);
    }
    return {};
}

} // namespace detail

/// Returns true iff `log_text` contains a `QIV_PCACHE_HIT` line whose `path=` ends with
/// `/<lib_name>` (or equals `<lib_name>`) AND whose `entries=` count is strictly positive (`> 0`).
[[nodiscard]] inline bool has_pcache_hit_for_lib(std::string_view log_text, std::string_view lib_name) noexcept {
    if (lib_name.empty()) {
        return false;
    }
    size_t start = 0u;
    while (start <= log_text.size()) {
        const size_t nl = log_text.find('\n', start);
        const std::string_view line =
            (nl == std::string_view::npos) ? log_text.substr(start) : log_text.substr(start, nl - start);
        if (const size_t hit_pos = line.find("QIV_PCACHE_HIT"); hit_pos != std::string_view::npos) {
            const size_t path_pos = line.find("path=", hit_pos);
            if (path_pos != std::string_view::npos) {
                const size_t path_val_start = path_pos + 5u;
                size_t path_val_end = line.find_first_of(" \t\r\n", path_val_start);
                if (path_val_end == std::string_view::npos) {
                    path_val_end = line.size();
                }
                const std::string_view path_tok = line.substr(path_val_start, path_val_end - path_val_start);
                const bool lib_matches =
                    (path_tok == lib_name) ||
                    (path_tok.size() > lib_name.size() &&
                     path_tok.ends_with(lib_name) &&
                     path_tok[path_tok.size() - lib_name.size() - 1u] == '/');
                if (lib_matches) {
                    const size_t ent_pos = line.find("entries=", path_val_end);
                    if (ent_pos != std::string_view::npos) {
                        const size_t ent_val_start = ent_pos + 8u;
                        size_t ent_val_end = line.find_first_of(" \t\r\n", ent_val_start);
                        if (ent_val_end == std::string_view::npos) {
                            ent_val_end = line.size();
                        }
                        uint64_t entries = 0ULL;
                        const auto res = std::from_chars(
                            line.data() + ent_val_start, line.data() + ent_val_end, entries);
                        if (res.ec == std::errc{} && res.ptr == line.data() + ent_val_end && entries > 0ULL) {
                            return true;
                        }
                    }
                }
            }
        }
        if (nl == std::string_view::npos) {
            break;
        }
        start = nl + 1u;
    }
    return false;
}

/// Returns true iff `dumpsys webviewupdate` output reports `pkg_name` as the active
/// `Current WebView package (name, version): (<pkg_name>, ...)`.
[[nodiscard]] inline bool has_active_webview_package(std::string_view dumpsys_text, std::string_view pkg_name) noexcept {
    if (pkg_name.empty()) {
        return false;
    }
    constexpr std::string_view kPrefix = "Current WebView package (name, version): (";
    size_t start = 0u;
    while (start <= dumpsys_text.size()) {
        const size_t nl = dumpsys_text.find('\n', start);
        const std::string_view line =
            (nl == std::string_view::npos) ? dumpsys_text.substr(start) : dumpsys_text.substr(start, nl - start);
        if (const size_t pos = line.find(kPrefix); pos != std::string_view::npos) {
            const size_t val_start = pos + kPrefix.size();
            const size_t comma = line.find(',', val_start);
            if (comma != std::string_view::npos) {
                const std::string_view active_pkg = detail::trim_sv(line.substr(val_start, comma - val_start));
                if (active_pkg == pkg_name) {
                    return true;
                }
            }
        }
        if (nl == std::string_view::npos) {
            break;
        }
        start = nl + 1u;
    }
    return false;
}

/// Strips XML comments (`<!-- ... -->`) and returns the `packageName` of the FIRST
/// `<webviewprovider ...>` element inside `<webviewproviders>...</webviewproviders>` that sets
/// `availableByDefault="true"` (matching Android 16 `WebViewUpdateServiceImpl2::mDefaultProvider`).
[[nodiscard]] inline std::string first_default_webview_provider(std::string_view xml) {
    std::string stripped;
    stripped.reserve(xml.size());
    size_t pos = 0u;
    while (pos < xml.size()) {
        const size_t c0 = xml.find("<!--", pos);
        if (c0 == std::string_view::npos) {
            stripped.append(xml.substr(pos));
            break;
        }
        stripped.append(xml.substr(pos, c0 - pos));
        const size_t c1 = xml.find("-->", c0 + 4u);
        if (c1 == std::string_view::npos) {
            break;
        }
        pos = c1 + 3u;
    }

    const size_t root0 = stripped.find("<webviewproviders>");
    const size_t root1 = stripped.find("</webviewproviders>");
    if (root0 == std::string::npos || root1 == std::string::npos || root1 <= root0) {
        return {};
    }
    const std::string_view body(stripped.data() + root0, root1 - root0);

    size_t scan = 0u;
    while (scan < body.size()) {
        const size_t t0 = body.find("<webviewprovider", scan);
        if (t0 == std::string_view::npos) {
            break;
        }
        const size_t after = t0 + 16u;
        if (after >= body.size() || (body[after] != ' ' && body[after] != '\t' && body[after] != '\r' && body[after] != '\n')) {
            scan = after;
            continue;
        }
        const size_t t1 = body.find('>', after);
        if (t1 == std::string_view::npos) {
            break;
        }
        const std::string_view open_tag = body.substr(t0, t1 - t0 + 1u);
        if (detail::extract_xml_attr(open_tag, "availableByDefault") == "true") {
            return std::string(detail::extract_xml_attr(open_tag, "packageName"));
        }
        scan = t1 + 1u;
    }
    return {};
}

/// Scans a guest serial console log for SELinux `avc: denied` (or `avc:  denied`) lines
/// mentioning QivPlayer or Phase 7B vendor HAL domains/types.
[[nodiscard]] inline std::vector<std::string> find_qiv_avc_denials_in_serial_log(std::string_view serial_log) {
    static constexpr std::string_view kDomainTokens[] = {
        "qiv_",
        "vendor_qiv_",
        "hal_gnss",
        "hal_health",
        "hal_thermal",
        "hal_power",
        "hal_memtrack",
        "hal_graphics",
        "hal_camera",
        "hal_audio",
        "hal_sensors",
        "berberis",
    };

    std::vector<std::string> hits;
    size_t start = 0u;
    while (start <= serial_log.size()) {
        const size_t nl = serial_log.find('\n', start);
        std::string_view line =
            (nl == std::string_view::npos) ? serial_log.substr(start) : serial_log.substr(start, nl - start);
        while (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1u);
        }
        if (const size_t avc_pos = line.find("avc:"); avc_pos != std::string_view::npos) {
            size_t p = avc_pos + 4u;
            while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) {
                ++p;
            }
            if (p > avc_pos + 4u && line.substr(p).starts_with("denied")) {
                const size_t after = p + 6u;
                const bool word_end =
                    (after == line.size()) || (line[after] == ' ' || line[after] == '\t' || line[after] == '{');
                if (word_end) {
                    for (const auto tok : kDomainTokens) {
                        if (line.find(tok) != std::string_view::npos) {
                            hits.emplace_back(line);
                            break;
                        }
                    }
                }
            }
        }
        if (nl == std::string_view::npos) {
            break;
        }
        start = nl + 1u;
    }
    return hits;
}

/// Returns true iff VINTF manifest XML text declares any `format="hidl"` or `format='hidl'`
/// attribute (case-insensitive, allowing whitespace around `=`).
[[nodiscard]] inline bool contains_hidl_vintf_entry(std::string_view vintf_xml) noexcept {
    auto ascii_lower = [](char c) noexcept -> char {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    auto is_ws = [](char c) noexcept -> bool {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };

    constexpr std::string_view kKey = "format";
    constexpr std::string_view kVal = "hidl";
    const size_t n = vintf_xml.size();
    for (size_t i = 0u; i + kKey.size() < n; ++i) {
        if (i > 0u && !is_ws(vintf_xml[i - 1u]) && vintf_xml[i - 1u] != '<') {
            continue;
        }
        bool key_match = true;
        for (size_t k = 0u; k < kKey.size(); ++k) {
            if (ascii_lower(vintf_xml[i + k]) != kKey[k]) {
                key_match = false;
                break;
            }
        }
        if (!key_match) {
            continue;
        }
        size_t p = i + kKey.size();
        while (p < n && is_ws(vintf_xml[p])) {
            ++p;
        }
        if (p >= n || vintf_xml[p] != '=') {
            continue;
        }
        ++p;
        while (p < n && is_ws(vintf_xml[p])) {
            ++p;
        }
        if (p >= n || (vintf_xml[p] != '"' && vintf_xml[p] != '\'')) {
            continue;
        }
        const char quote = vintf_xml[p++];
        if (p + kVal.size() >= n) {
            continue;
        }
        bool val_match = true;
        for (size_t k = 0u; k < kVal.size(); ++k) {
            if (ascii_lower(vintf_xml[p + k]) != kVal[k]) {
                val_match = false;
                break;
            }
        }
        if (val_match && vintf_xml[p + kVal.size()] == quote) {
            return true;
        }
    }
    return false;
}

} // namespace qiv::phase7b
