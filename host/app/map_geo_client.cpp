// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/map_geo_client.hpp"

#include <Windows.h>
#include <winhttp.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <vector>

namespace qiv::app {

namespace {

constexpr uint64_t kMaxDiskCacheBytes = 64ULL * 1024ULL * 1024ULL;
constexpr auto kTileTtl = std::chrono::hours(24 * 7);
constexpr auto kMinNominatimSpacing = std::chrono::milliseconds(1100);
constexpr size_t kMaxPendingTiles = 48u;

struct WinHttpGuard {
    HINTERNET h = nullptr;
    WinHttpGuard() = default;
    explicit WinHttpGuard(HINTERNET handle) noexcept : h(handle) {}
    ~WinHttpGuard() {
        if (h != nullptr) {
            WinHttpCloseHandle(h);
        }
    }
    WinHttpGuard(const WinHttpGuard&) = delete;
    WinHttpGuard& operator=(const WinHttpGuard&) = delete;
};

bool is_valid_png_signature(const std::vector<uint8_t>& bytes) noexcept {
    static constexpr uint8_t kPngSig[8] = {0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au};
    return bytes.size() >= 16u && std::memcmp(bytes.data(), kPngSig, sizeof(kPngSig)) == 0;
}

std::wstring ascii_to_wide(std::string_view sv) {
    std::wstring out;
    out.reserve(sv.size());
    for (char c : sv) {
        out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
    }
    return out;
}

bool is_reparse_or_symlink(const std::filesystem::path& p) noexcept {
    const DWORD attrs = GetFileAttributesW(p.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
        return true;
    }
    std::error_code ec;
    return std::filesystem::is_symlink(p, ec);
}

} // namespace

MapGeoClient::~MapGeoClient() {
    stop();
}

void MapGeoClient::start(std::filesystem::path tile_cache_dir) {
    std::lock_guard lock(mu_);
    if (running_) {
        return;
    }
    cache_dir_ = std::move(tile_cache_dir);
    stop_requested_ = false;
    running_ = true;
    offline_hint_.store(false, std::memory_order_release);
    worker_ = std::thread([this]() { worker_loop(); });
}

void MapGeoClient::stop() noexcept {
    {
        std::lock_guard lock(mu_);
        if (!running_) {
            return;
        }
        stop_requested_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    std::lock_guard lock(mu_);
    running_ = false;
    worker_busy_ = false;
    pending_tiles_.clear();
    queued_or_inflight_.clear();
    ready_tiles_.clear();
    failed_tiles_.clear();
    pending_search_.reset();
    search_outcome_.reset();
    pending_ip_geo_ = false;
    ip_geo_outcome_.reset();
}

void MapGeoClient::request_tile(const MapTileKey& key) {
    const int z = clamp_map_zoom(key.z);
    const int max_tile = 1 << z;
    if (key.y < 0 || key.y >= max_tile) {
        return;
    }
    const MapTileKey norm{z, wrap_tile_x(key.x, z), key.y};
    {
        std::lock_guard lock(mu_);
        if (!running_ || stop_requested_) {
            return;
        }
        if (queued_or_inflight_.contains(norm)) {
            return;
        }
        if (pending_tiles_.size() >= kMaxPendingTiles) {
            const MapTileKey dropped = pending_tiles_.front();
            pending_tiles_.pop_front();
            queued_or_inflight_.erase(dropped);
            if (failed_tiles_.size() < 256u) {
                failed_tiles_.push_back(dropped);
            }
        }
        queued_or_inflight_.insert(norm);
        pending_tiles_.push_back(norm);
    }
    cv_.notify_one();
}

std::vector<ReadyMapTile> MapGeoClient::poll_ready_tiles() {
    std::lock_guard lock(mu_);
    std::vector<ReadyMapTile> out;
    out.swap(ready_tiles_);
    return out;
}

std::vector<MapTileKey> MapGeoClient::poll_failed_tiles() {
    std::lock_guard lock(mu_);
    std::vector<MapTileKey> out;
    out.swap(failed_tiles_);
    return out;
}

bool MapGeoClient::has_pending_work() const noexcept {
    std::lock_guard lock(mu_);
    return worker_busy_ ||
           pending_ip_geo_ ||
           pending_search_.has_value() ||
           !pending_tiles_.empty() ||
           !ready_tiles_.empty() ||
           !failed_tiles_.empty() ||
           search_outcome_.has_value() ||
           ip_geo_outcome_.has_value();
}

uint64_t MapGeoClient::request_search(std::string query) {
    std::lock_guard lock(mu_);
    const uint64_t id = next_search_id_++;
    if (!running_ || stop_requested_) {
        return id;
    }
    pending_search_ = std::make_pair(id, std::move(query));
    cv_.notify_one();
    return id;
}

std::optional<SearchOutcome> MapGeoClient::poll_search_result() {
    std::lock_guard lock(mu_);
    if (!search_outcome_.has_value()) {
        return std::nullopt;
    }
    auto out = std::move(*search_outcome_);
    search_outcome_.reset();
    return out;
}

void MapGeoClient::request_approximate_ip_location() {
    {
        std::lock_guard lock(mu_);
        if (!running_ || stop_requested_) {
            return;
        }
        pending_ip_geo_ = true;
    }
    cv_.notify_one();
}

std::optional<IpGeoOutcome> MapGeoClient::poll_ip_geo_result() {
    std::lock_guard lock(mu_);
    if (!ip_geo_outcome_.has_value()) {
        return std::nullopt;
    }
    auto out = std::move(*ip_geo_outcome_);
    ip_geo_outcome_.reset();
    return out;
}

std::filesystem::path MapGeoClient::tile_cache_path(const MapTileKey& key) const {
    return cache_dir_ / std::to_string(key.z) / std::to_string(key.x) / (std::to_string(key.y) + ".png");
}

void MapGeoClient::prune_disk_cache_if_needed() {
    if (cache_dir_.empty()) {
        return;
    }
    std::error_code ec;
    if (!std::filesystem::exists(cache_dir_, ec) || is_reparse_or_symlink(cache_dir_)) {
        return;
    }
    struct CachedFile {
        std::filesystem::path path;
        uint64_t size = 0ULL;
        std::filesystem::file_time_type mtime{};
    };
    std::vector<CachedFile> files;
    uint64_t total_bytes = 0ULL;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(
             cache_dir_, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (ec) {
            break;
        }
        if (is_reparse_or_symlink(entry.path())) {
            continue;
        }
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        const uint64_t sz = entry.file_size(ec);
        if (ec) {
            continue;
        }
        const auto mt = entry.last_write_time(ec);
        files.push_back(CachedFile{entry.path(), sz, mt});
        total_bytes += sz;
    }
    if (total_bytes <= kMaxDiskCacheBytes) {
        return;
    }
    std::sort(files.begin(), files.end(), [](const CachedFile& a, const CachedFile& b) {
        return a.mtime < b.mtime;
    });
    const uint64_t target = (kMaxDiskCacheBytes * 3ULL) / 4ULL;
    for (const auto& f : files) {
        if (total_bytes <= target) {
            break;
        }
        if (is_reparse_or_symlink(f.path)) {
            continue;
        }
        std::filesystem::remove(f.path, ec);
        if (!ec && total_bytes >= f.size) {
            total_bytes -= f.size;
        }
    }
}

std::expected<std::vector<uint8_t>, std::string> MapGeoClient::https_get_allowlisted(
    std::string_view url,
    size_t max_bytes) const {
    if (!is_allowed_map_geo_url(url)) {
        return std::unexpected("Refused non-allowlisted map/geo URL");
    }

    const std::string_view rest = url.substr(std::string_view("https://").size());
    const size_t slash = rest.find('/');
    if (slash == std::string_view::npos || slash == 0u) {
        return std::unexpected("Malformed HTTPS URL");
    }
    const std::wstring host = ascii_to_wide(rest.substr(0u, slash));
    const std::wstring path = ascii_to_wide(rest.substr(slash));

    WinHttpGuard session(WinHttpOpen(
        L"QivPlayer/0.7 (+https://github.com/redwan-cse/QivPlayer)",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0u));
    if (session.h == nullptr) {
        return std::unexpected("Offline or WinHTTP unavailable");
    }
    (void)WinHttpSetTimeouts(session.h, 5000, 5000, 5000, 5000);
    const bool tls_ok = enforce_tls12_or_newer_policy(
        WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2,
        WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3,
        [&](uint32_t mask) noexcept -> bool {
            DWORD flags = static_cast<DWORD>(mask);
            return WinHttpSetOption(
                       session.h, WINHTTP_OPTION_SECURE_PROTOCOLS, &flags, sizeof(flags)) != FALSE;
        });
    if (!tls_ok) {
        return std::unexpected("Failed enforcing TLS 1.2+ protocol policy");
    }

    WinHttpGuard connect(WinHttpConnect(session.h, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0u));
    if (connect.h == nullptr) {
        return std::unexpected("Failed connecting to HTTPS host");
    }

    WinHttpGuard req(WinHttpOpenRequest(
        connect.h, L"GET", path.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
    if (req.h == nullptr) {
        return std::unexpected("WinHttpOpenRequest failed");
    }

    // Strictly disable automatic redirects so a compromised upstream cannot redirect off-allowlist or downgrade to HTTP.
    DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    (void)WinHttpSetOption(req.h, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));

    if (WinHttpSendRequest(req.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0u, WINHTTP_NO_REQUEST_DATA, 0u, 0u, 0u) == FALSE ||
        WinHttpReceiveResponse(req.h, nullptr) == FALSE) {
        return std::unexpected("Network unreachable (offline)");
    }

    DWORD status_code = 0u;
    DWORD status_size = sizeof(status_code);
    if (WinHttpQueryHeaders(
            req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &status_size, WINHTTP_NO_HEADER_INDEX) == FALSE ||
        status_code != 200u) {
        return std::unexpected("HTTPS request returned HTTP " + std::to_string(status_code));
    }

    std::vector<uint8_t> body;
    body.reserve(std::min<size_t>(max_bytes, 32768u));
    for (;;) {
        DWORD avail = 0u;
        if (WinHttpQueryDataAvailable(req.h, &avail) == FALSE) {
            return std::unexpected("Failed reading HTTPS response");
        }
        if (avail == 0u) {
            break;
        }
        if (static_cast<size_t>(avail) > max_bytes - body.size()) {
            return std::unexpected("HTTPS response exceeds safety size cap");
        }
        const size_t prev = body.size();
        body.resize(prev + static_cast<size_t>(avail));
        DWORD got = 0u;
        if (WinHttpReadData(req.h, body.data() + prev, avail, &got) == FALSE) {
            return std::unexpected("WinHttpReadData failed");
        }
        body.resize(prev + static_cast<size_t>(got));
        if (got == 0u) {
            break;
        }
    }
    return body;
}

void MapGeoClient::worker_loop() {
    uint32_t tiles_written = 0u;

    for (;;) {
        bool do_ip = false;
        std::optional<std::pair<uint64_t, std::string>> do_search;
        std::optional<MapTileKey> do_tile;

        {
            std::unique_lock lock(mu_);
            cv_.wait(lock, [this]() {
                return stop_requested_ || pending_ip_geo_ ||
                       pending_search_.has_value() || !pending_tiles_.empty();
            });
            if (stop_requested_) {
                break;
            }
            if (pending_ip_geo_) {
                do_ip = true;
                pending_ip_geo_ = false;
                worker_busy_ = true;
            } else if (pending_search_.has_value()) {
                do_search = std::move(pending_search_);
                pending_search_.reset();
                worker_busy_ = true;
            } else if (!pending_tiles_.empty()) {
                do_tile = pending_tiles_.back(); // LIFO prioritizes newest visible viewport tiles.
                pending_tiles_.pop_back();
                worker_busy_ = true;
            }
        }

        if (do_ip) {
            auto raw = https_get_allowlisted("https://get.geojs.io/v1/ip/geo.json", kMaxIpGeoJsonBytes);
            IpGeoOutcome out{};
            if (!raw.has_value()) {
                offline_hint_.store(true, std::memory_order_release);
                out.result = std::unexpected(raw.error());
            } else {
                offline_hint_.store(false, std::memory_order_release);
                const std::string_view sv(reinterpret_cast<const char*>(raw->data()), raw->size());
                out.result = parse_ip_geo_json(sv);
            }
            std::lock_guard lock(mu_);
            ip_geo_outcome_ = std::move(out);
            worker_busy_ = false;
            continue;
        }

        if (do_search.has_value()) {
            const auto now = std::chrono::steady_clock::now();
            if (last_nominatim_time_.time_since_epoch().count() != 0 &&
                (now - last_nominatim_time_) < kMinNominatimSpacing) {
                const auto wait_for_dur = kMinNominatimSpacing - (now - last_nominatim_time_);
                std::unique_lock lock(mu_);
                cv_.wait_for(lock, wait_for_dur, [this]() { return stop_requested_; });
                if (stop_requested_) {
                    worker_busy_ = false;
                    break;
                }
            }
            last_nominatim_time_ = std::chrono::steady_clock::now();

            const std::string encoded = encode_query_component(do_search->second);
            SearchOutcome out{do_search->first, std::unexpected("Enter a place name or address")};
            if (!encoded.empty()) {
                const std::string url =
                    "https://nominatim.openstreetmap.org/search?format=json&limit=6&q=" + encoded;
                auto raw = https_get_allowlisted(url, kMaxNominatimJsonBytes);
                if (!raw.has_value()) {
                    offline_hint_.store(true, std::memory_order_release);
                    out.result = std::unexpected(raw.error());
                } else {
                    offline_hint_.store(false, std::memory_order_release);
                    const std::string_view sv(reinterpret_cast<const char*>(raw->data()), raw->size());
                    out.result = parse_nominatim_search_json(sv);
                }
            }
            std::lock_guard lock(mu_);
            search_outcome_ = std::move(out);
            worker_busy_ = false;
            continue;
        }

        if (do_tile.has_value()) {
            const MapTileKey key = *do_tile;
            std::vector<uint8_t> png_bytes;
            bool loaded_from_cache = false;

            if (!cache_dir_.empty()) {
                const auto p = tile_cache_path(key);
                std::error_code ec;
                if (!is_reparse_or_symlink(p) && std::filesystem::is_regular_file(p, ec) && !ec) {
                    const auto mtime = std::filesystem::last_write_time(p, ec);
                    const auto age = std::filesystem::file_time_type::clock::now() - mtime;
                    const uint64_t sz = std::filesystem::file_size(p, ec);
                    if (!ec && age <= kTileTtl && sz >= 16ULL && sz <= kMaxTilePngBytes) {
                        std::ifstream ifs(p, std::ios::binary);
                        png_bytes.resize(static_cast<size_t>(sz));
                        if (ifs.read(reinterpret_cast<char*>(png_bytes.data()), static_cast<std::streamsize>(sz)) &&
                            is_valid_png_signature(png_bytes)) {
                            loaded_from_cache = true;
                        } else {
                            png_bytes.clear();
                        }
                    }
                }
            }

            if (!loaded_from_cache) {
                char url_buf[128]{};
                std::snprintf(
                    url_buf, sizeof(url_buf),
                    "https://tile.openstreetmap.org/%d/%d/%d.png", key.z, key.x, key.y);
                auto fetched = https_get_allowlisted(url_buf, kMaxTilePngBytes);
                if (fetched.has_value() && is_valid_png_signature(*fetched)) {
                    offline_hint_.store(false, std::memory_order_release);
                    png_bytes = std::move(*fetched);
                    if (!cache_dir_.empty() && !is_reparse_or_symlink(cache_dir_)) {
                        const auto p = tile_cache_path(key);
                        std::error_code ec;
                        std::filesystem::create_directories(p.parent_path(), ec);
                        const auto tmp = std::filesystem::path(p.wstring() + L".tmp");
                        if (!is_reparse_or_symlink(p.parent_path()) && !is_reparse_or_symlink(p) &&
                            !is_reparse_or_symlink(tmp)) {
                            {
                                std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
                                if (ofs.is_open()) {
                                    ofs.write(
                                        reinterpret_cast<const char*>(png_bytes.data()),
                                        static_cast<std::streamsize>(png_bytes.size()));
                                }
                            }
                            std::filesystem::rename(tmp, p, ec);
                            if (ec) {
                                std::filesystem::remove(tmp, ec);
                            } else if ((++tiles_written % 8u) == 0u) {
                                prune_disk_cache_if_needed();
                            }
                        }
                    }
                } else {
                    offline_hint_.store(true, std::memory_order_release);
                }
            }

            std::lock_guard lock(mu_);
            queued_or_inflight_.erase(key);
            if (!png_bytes.empty()) {
                ready_tiles_.push_back(ReadyMapTile{key, std::move(png_bytes)});
            } else if (failed_tiles_.size() < 256u) {
                failed_tiles_.push_back(key);
            }
            worker_busy_ = false;
        }
    }
}

bool is_reparse_or_symlink(const std::filesystem::path& p) noexcept {
    const DWORD attrs = GetFileAttributesW(p.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
        return true;
    }
    std::error_code ec;
    return std::filesystem::is_symlink(p, ec);
}

} // namespace qiv::app
