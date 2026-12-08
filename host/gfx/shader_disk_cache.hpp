// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <Windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace qiv::gfx {

// Returns %LOCALAPPDATA%\QivPlayer\shader_cache\<luid_hex>_<driver_hex> for per-GPU/driver cache bucketing.
[[nodiscard]] std::filesystem::path default_shader_cache_dir(
    LUID adapter_luid,
    uint64_t driver_version);

// Validates a VkPipelineCacheHeaderVersionOne header (32 bytes) against the live Vulkan physical device.
[[nodiscard]] bool validate_vk_pipeline_cache_header(
    std::span<const uint8_t> blob,
    uint32_t expected_vendor_id,
    uint32_t expected_device_id,
    std::span<const uint8_t, 16> expected_uuid) noexcept;

// Atomically writes binary data to `path` via `<path>.<tid>.tmp` + MoveFileExW(MOVEFILE_REPLACE_EXISTING).
[[nodiscard]] bool write_file_atomic(
    const std::filesystem::path& path,
    std::span<const uint8_t> data) noexcept;

// Reads a binary file up to `max_bytes`; returns empty vector on error, absence, or oversize.
[[nodiscard]] std::vector<uint8_t> read_file_bounded(
    const std::filesystem::path& path,
    size_t max_bytes) noexcept;

// Thread-safe, checksummed, atomic, size-capped LRU binary cache backing ANGLE EGL_ANDROID_blob_cache.
class ShaderDiskCache {
public:
    static constexpr uint64_t kDefaultMaxBytes = 256ULL * 1024ULL * 1024ULL;
    static constexpr size_t kMaxSingleKeyBytes = 1ULL * 1024ULL * 1024ULL;
    static constexpr size_t kMaxSingleValueBytes = 32ULL * 1024ULL * 1024ULL;

    explicit ShaderDiskCache(
        std::filesystem::path cache_dir,
        uint64_t max_bytes = kDefaultMaxBytes);

    [[nodiscard]] bool put(
        std::span<const uint8_t> key,
        std::span<const uint8_t> value) noexcept;

    // EGL_ANDROID_blob_cache contract: returns stored value byte length on hit (copying into
    // `out_value` only when `out_value.size() >= stored_len`), or 0 on miss / corrupt entry.
    [[nodiscard]] size_t get(
        std::span<const uint8_t> key,
        std::span<uint8_t> out_value) noexcept;

    [[nodiscard]] uint64_t hit_count() const noexcept {
        return hits_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t miss_count() const noexcept {
        return misses_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t put_count() const noexcept {
        return puts_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t total_bytes() const noexcept {
        return total_bytes_.load(std::memory_order_acquire);
    }
    [[nodiscard]] const std::filesystem::path& directory() const noexcept { return cache_dir_; }

private:
    struct EntryMeta {
        uint64_t file_bytes = 0u;
        uint64_t lru_seq = 0u;
    };

    void scan_existing_locked() noexcept;
    void evict_to_cap_locked() noexcept;

    std::filesystem::path cache_dir_;
    uint64_t max_bytes_ = kDefaultMaxBytes;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, EntryMeta> entries_;
    uint64_t next_lru_seq_ = 1ULL;
    std::atomic<uint64_t> hits_{0ULL};
    std::atomic<uint64_t> misses_{0ULL};
    std::atomic<uint64_t> puts_{0ULL};
    std::atomic<uint64_t> total_bytes_{0ULL};
};

} // namespace qiv::gfx
