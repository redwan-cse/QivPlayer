// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "app/map_tile_math.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <expected>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace qiv::app {

struct ReadyMapTile {
    MapTileKey key{};
    std::vector<uint8_t> png_bytes;
};

struct SearchOutcome {
    uint64_t request_id = 0ULL;
    std::expected<std::vector<GeoSearchResult>, std::string> result;
};

struct IpGeoOutcome {
    std::expected<IpGeoResult, std::string> result;
};

// Enforces TLS 1.2+ on a WinHTTP session handle: tries TLS 1.2 | TLS 1.3 first,
// falls back to TLS 1.2 alone if the OS build does not support TLS 1.3, and fails closed otherwise.
template <typename SetOptionFn>
[[nodiscard]] bool enforce_tls12_or_newer_policy(
    uint32_t tls12_flag,
    uint32_t tls13_flag,
    SetOptionFn&& set_option) noexcept {
    if (set_option(tls12_flag | tls13_flag)) {
        return true;
    }
    return set_option(tls12_flag);
}

// Privacy-first asynchronous HTTPS client for the interactive Virtual Location picker:
// - Runs ONLY while the picker window is open (0% idle CPU & 0 sockets when closed).
// - Enforces strict HTTPS allowlist ({tile.openstreetmap.org, nominatim.openstreetmap.org, get.geojs.io}).
// - Never calls Windows OS Location / WinRT Geolocation APIs.
// - Bounds disk tile cache (<= 64 MiB, 7-day TTL) and paces Nominatim searches (>= 1100 ms).
class MapGeoClient {
public:
    MapGeoClient() = default;
    ~MapGeoClient();

    MapGeoClient(const MapGeoClient&) = delete;
    MapGeoClient& operator=(const MapGeoClient&) = delete;

    void start(std::filesystem::path tile_cache_dir);
    void stop() noexcept;

    void request_tile(const MapTileKey& key);
    [[nodiscard]] std::vector<ReadyMapTile> poll_ready_tiles();
    [[nodiscard]] std::vector<MapTileKey> poll_failed_tiles();

    [[nodiscard]] uint64_t request_search(std::string query);
    [[nodiscard]] std::optional<SearchOutcome> poll_search_result();

    void request_approximate_ip_location();
    [[nodiscard]] std::optional<IpGeoOutcome> poll_ip_geo_result();

    // True only while work is queued, in-flight on the worker thread, or waiting to be polled.
    // Guarantees the Virtual Location utility window returns cleanly to INFINITE idle sleep.
    [[nodiscard]] bool has_pending_work() const noexcept;

    [[nodiscard]] bool is_offline_hint() const noexcept {
        return offline_hint_.load(std::memory_order_acquire);
    }

private:
    struct TileKeyHash {
        size_t operator()(const MapTileKey& k) const noexcept {
            const uint64_t v =
                (static_cast<uint64_t>(static_cast<uint32_t>(k.z)) << 48) ^
                (static_cast<uint64_t>(static_cast<uint32_t>(k.x)) << 24) ^
                static_cast<uint64_t>(static_cast<uint32_t>(k.y));
            return std::hash<uint64_t>{}(v);
        }
    };

    void worker_loop();
    void prune_disk_cache_if_needed();
    [[nodiscard]] std::filesystem::path tile_cache_path(const MapTileKey& key) const;
    [[nodiscard]] std::expected<std::vector<uint8_t>, std::string> https_get_allowlisted(
        std::string_view url,
        size_t max_bytes) const;

    std::filesystem::path cache_dir_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool running_ = false;
    bool stop_requested_ = false;
    bool worker_busy_ = false;

    std::deque<MapTileKey> pending_tiles_;
    std::unordered_set<MapTileKey, TileKeyHash> queued_or_inflight_;
    std::vector<ReadyMapTile> ready_tiles_;
    std::vector<MapTileKey> failed_tiles_;

    uint64_t next_search_id_ = 1ULL;
    std::optional<std::pair<uint64_t, std::string>> pending_search_;
    std::optional<SearchOutcome> search_outcome_;

    bool pending_ip_geo_ = false;
    std::optional<IpGeoOutcome> ip_geo_outcome_;

    std::chrono::steady_clock::time_point last_nominatim_time_{};
    std::atomic<bool> offline_hint_{false};
    std::thread worker_;
};

} // namespace qiv::app
