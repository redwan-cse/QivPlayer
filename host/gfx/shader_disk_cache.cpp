// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gfx/shader_disk_cache.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <utility>

namespace qiv::gfx {

namespace {

constexpr uint32_t kBlobFileMagic = 0x43485351u; // "QSHC"
constexpr uint32_t kBlobFileVersion = 1u;

struct DiskBlobHeader {
    uint32_t magic = kBlobFileMagic;
    uint32_t version = kBlobFileVersion;
    uint64_t checksum = 0ULL;
    uint32_t key_len = 0u;
    uint32_t val_len = 0u;
};
static_assert(sizeof(DiskBlobHeader) == 24u, "DiskBlobHeader must be 24 bytes");

uint64_t fnv1a_64_update(uint64_t h, const uint8_t* data, size_t len) noexcept {
    constexpr uint64_t kPrime = 1099511628211ULL;
    for (size_t i = 0u; i < len; ++i) {
        h ^= static_cast<uint64_t>(data[i]);
        h *= kPrime;
    }
    return h;
}

uint64_t compute_blob_checksum(
    uint32_t key_len,
    uint32_t val_len,
    std::span<const uint8_t> key,
    std::span<const uint8_t> val) noexcept {
    uint64_t h = 14695981039346656037ULL;
    const uint32_t lens[2] = {key_len, val_len};
    h = fnv1a_64_update(h, reinterpret_cast<const uint8_t*>(lens), sizeof(lens));
    h = fnv1a_64_update(h, key.data(), key.size());
    h = fnv1a_64_update(h, val.data(), val.size());
    return h;
}

// 128-bit domain-separated hex digest -> guaranteed safe filename, zero path traversal.
std::string hash_key_to_filename(std::span<const uint8_t> key) {
    uint64_t h1 = 14695981039346656037ULL;
    uint64_t h2 = 0x9E3779B97F4A7C15ULL;
    const uint64_t len64 = static_cast<uint64_t>(key.size());
    h1 = fnv1a_64_update(h1, reinterpret_cast<const uint8_t*>(&len64), sizeof(len64));
    h1 = fnv1a_64_update(h1, key.data(), key.size());

    // Reverse-pass second lane with distinct seed/multiplier for 128-bit collision resistance.
    for (size_t i = key.size(); i > 0u; --i) {
        h2 ^= static_cast<uint64_t>(key[i - 1u]) + 0x517CC1B727220A95ULL;
        h2 *= 0xD6E8FEB86659FD93ULL;
        h2 ^= (h2 >> 32);
    }
    h2 ^= len64 * 0x94D049BB133111EBULL;

    char buf[40]{};
    std::snprintf(
        buf,
        sizeof(buf),
        "%016llx%016llx.qshc",
        static_cast<unsigned long long>(h1),
        static_cast<unsigned long long>(h2));
    return std::string(buf);
}

} // namespace

std::filesystem::path default_shader_cache_dir(LUID adapter_luid, uint64_t driver_version) {
    std::filesystem::path base;
    wchar_t env_buf[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", env_buf, MAX_PATH);
    if (n > 0u && n < MAX_PATH) {
        base = std::filesystem::path(env_buf) / "QivPlayer" / "shader_cache";
    } else {
        std::error_code ec;
        base = std::filesystem::temp_directory_path(ec) / "QivPlayer" / "shader_cache";
    }

    const uint64_t luid_u64 =
        (static_cast<uint64_t>(static_cast<uint32_t>(adapter_luid.HighPart)) << 32) |
        static_cast<uint64_t>(adapter_luid.LowPart);
    char bucket[48]{};
    std::snprintf(
        bucket,
        sizeof(bucket),
        "%016llx_%016llx",
        static_cast<unsigned long long>(luid_u64),
        static_cast<unsigned long long>(driver_version));
    return base / bucket;
}

bool validate_vk_pipeline_cache_header(
    std::span<const uint8_t> blob,
    uint32_t expected_vendor_id,
    uint32_t expected_device_id,
    std::span<const uint8_t, 16> expected_uuid) noexcept {
    constexpr size_t kMinHeaderBytes = 32u;
    if (blob.size() < kMinHeaderBytes) {
        return false;
    }
    uint32_t header_size = 0u;
    uint32_t header_version = 0u;
    uint32_t vendor_id = 0u;
    uint32_t device_id = 0u;
    std::memcpy(&header_size, blob.data() + 0u, 4u);
    std::memcpy(&header_version, blob.data() + 4u, 4u);
    std::memcpy(&vendor_id, blob.data() + 8u, 4u);
    std::memcpy(&device_id, blob.data() + 12u, 4u);

    if (header_size < kMinHeaderBytes || header_size > blob.size()) {
        return false;
    }
    if (header_version != 1u) {
        return false;
    }
    if (vendor_id != expected_vendor_id || device_id != expected_device_id) {
        return false;
    }
    return std::memcmp(blob.data() + 16u, expected_uuid.data(), 16u) == 0;
}

bool write_file_atomic(
    const std::filesystem::path& path,
    std::span<const uint8_t> data) noexcept {
    try {
        std::error_code ec;
        if (path.has_parent_path()) {
            std::filesystem::create_directories(path.parent_path(), ec);
            if (ec) {
                return false;
            }
        }
        const DWORD tid = GetCurrentThreadId();
        const auto tmp = path.parent_path() /
                         (path.filename().string() + "." + std::to_string(tid) + ".tmp");
        {
            std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
            if (!ofs.is_open()) {
                return false;
            }
            if (!data.empty()) {
                ofs.write(reinterpret_cast<const char*>(data.data()),
                          static_cast<std::streamsize>(data.size()));
            }
            ofs.flush();
            if (!ofs.good()) {
                ofs.close();
                std::filesystem::remove(tmp, ec);
                return false;
            }
        }
        if (MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) == FALSE) {
            std::filesystem::remove(tmp, ec);
            return false;
        }
        return true;
    } catch (...) {
        return false;
    }
}

std::vector<uint8_t> read_file_bounded(
    const std::filesystem::path& path,
    size_t max_bytes) noexcept {
    try {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(path, ec) || ec) {
            return {};
        }
        const uint64_t fsize = std::filesystem::file_size(path, ec);
        if (ec || fsize == 0u || fsize > static_cast<uint64_t>(max_bytes)) {
            return {};
        }
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs.is_open()) {
            return {};
        }
        std::vector<uint8_t> out(static_cast<size_t>(fsize));
        ifs.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()));
        if (!ifs.good() || static_cast<size_t>(ifs.gcount()) != out.size()) {
            return {};
        }
        return out;
    } catch (...) {
        return {};
    }
}

ShaderDiskCache::ShaderDiskCache(
    std::filesystem::path cache_dir,
    uint64_t max_bytes)
    : cache_dir_(std::move(cache_dir)),
      max_bytes_(std::max<uint64_t>(max_bytes, 1024u)) {
    std::lock_guard lock(mutex_);
    std::error_code ec;
    if (!cache_dir_.empty()) {
        std::filesystem::create_directories(cache_dir_, ec);
        scan_existing_locked();
        evict_to_cap_locked();
    }
}

void ShaderDiskCache::scan_existing_locked() noexcept {
    try {
        entries_.clear();
        uint64_t sum = 0ULL;
        std::error_code ec;
        if (cache_dir_.empty() || !std::filesystem::is_directory(cache_dir_, ec) || ec) {
            total_bytes_.store(0ULL, std::memory_order_release);
            return;
        }
        struct DiskItem {
            std::string name;
            uint64_t size = 0u;
            std::filesystem::file_time_type mtime{};
            bool is_named = false;
        };
        std::vector<DiskItem> found;
        for (const auto& entry : std::filesystem::directory_iterator(cache_dir_, ec)) {
            if (ec || !entry.is_regular_file()) {
                continue;
            }
            const auto& p = entry.path();
            if (p.extension() == ".tmp") {
                std::filesystem::remove(p, ec);
                ec.clear();
                continue;
            }
            const std::string fname = p.filename().string();
            const bool is_qshc = (p.extension() == ".qshc");
            const bool is_named = (!is_qshc && is_safe_brokered_blob_name(fname));
            if (!is_qshc && !is_named) {
                continue;
            }
            const uint64_t sz = entry.file_size(ec);
            const auto mt = entry.last_write_time(ec);
            if (!ec) {
                found.push_back({fname, sz, mt, is_named});
            }
            ec.clear();
        }
        std::sort(found.begin(), found.end(), [](const DiskItem& a, const DiskItem& b) {
            return a.mtime < b.mtime;
        });
        for (const auto& item : found) {
            entries_[item.name] = EntryMeta{item.size, next_lru_seq_++, item.is_named};
            sum += item.size;
        }
        total_bytes_.store(sum, std::memory_order_release);
        evict_named_blobs_to_limit_locked(kMaxNamedBlobs);
        evict_to_cap_locked();
    } catch (...) {
        total_bytes_.store(0ULL, std::memory_order_release);
    }
}

void ShaderDiskCache::evict_to_cap_locked() noexcept {
    try {
        uint64_t cur = total_bytes_.load(std::memory_order_acquire);
        if (cur <= max_bytes_ || entries_.empty()) {
            return;
        }
        std::vector<std::pair<std::string, EntryMeta>> ordered(entries_.begin(), entries_.end());
        std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
            return a.second.lru_seq < b.second.lru_seq;
        });
        std::error_code ec;
        for (const auto& [name, meta] : ordered) {
            if (cur <= max_bytes_) {
                break;
            }
            const auto target = cache_dir_ / name;
            std::filesystem::remove(target, ec);
            if (ec) {
                std::error_code exists_ec;
                const bool still_exists = std::filesystem::exists(target, exists_ec);
                ec.clear();
                if (still_exists || exists_ec) {
                    continue;
                }
            }
            entries_.erase(name);
            cur = (cur >= meta.file_bytes) ? (cur - meta.file_bytes) : 0ULL;
        }
        total_bytes_.store(cur, std::memory_order_release);
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "[QivShaderCache] Warning: LRU eviction aborted: %s\n", ex.what());
    } catch (...) {
        std::fprintf(stderr, "[QivShaderCache] Warning: LRU eviction aborted (unknown exception)\n");
    }
}

void ShaderDiskCache::evict_named_blobs_to_limit_locked(size_t max_named_blobs) noexcept {
    try {
        std::vector<std::pair<std::string, EntryMeta>> named;
        for (const auto& kv : entries_) {
            if (kv.second.is_named) {
                named.push_back(kv);
            }
        }
        if (named.size() <= max_named_blobs) {
            return;
        }
        std::sort(named.begin(), named.end(), [](const auto& a, const auto& b) {
            return a.second.lru_seq < b.second.lru_seq;
        });
        size_t to_evict = named.size() - max_named_blobs;
        uint64_t cur = total_bytes_.load(std::memory_order_acquire);
        std::error_code ec;
        for (size_t i = 0; i < named.size() && to_evict > 0u; ++i) {
            const auto& [name, meta] = named[i];
            const auto target = cache_dir_ / name;
            std::filesystem::remove(target, ec);
            if (ec) {
                std::error_code exists_ec;
                const bool still_exists = std::filesystem::exists(target, exists_ec);
                ec.clear();
                if (still_exists || exists_ec) {
                    continue;
                }
            }
            entries_.erase(name);
            cur = (cur >= meta.file_bytes) ? (cur - meta.file_bytes) : 0ULL;
            --to_evict;
        }
        total_bytes_.store(cur, std::memory_order_release);
    } catch (...) {
        std::fprintf(stderr, "[QivShaderCache] Warning: named-blob cap eviction aborted\n");
    }
}

bool ShaderDiskCache::put(
    std::span<const uint8_t> key,
    std::span<const uint8_t> value) noexcept {
    if (cache_dir_.empty() || key.empty() || value.empty() ||
        key.size() > kMaxSingleKeyBytes || value.size() > kMaxSingleValueBytes) {
        return false;
    }
    const uint64_t total_file_bytes =
        sizeof(DiskBlobHeader) + static_cast<uint64_t>(key.size()) + static_cast<uint64_t>(value.size());
    if (total_file_bytes > max_bytes_) {
        return false;
    }

    try {
        DiskBlobHeader hdr{};
        hdr.magic = kBlobFileMagic;
        hdr.version = kBlobFileVersion;
        hdr.key_len = static_cast<uint32_t>(key.size());
        hdr.val_len = static_cast<uint32_t>(value.size());
        hdr.checksum = compute_blob_checksum(hdr.key_len, hdr.val_len, key, value);

        std::vector<uint8_t> buf(static_cast<size_t>(total_file_bytes));
        std::memcpy(buf.data(), &hdr, sizeof(hdr));
        std::memcpy(buf.data() + sizeof(hdr), key.data(), key.size());
        std::memcpy(buf.data() + sizeof(hdr) + key.size(), value.data(), value.size());

        const std::string fname = hash_key_to_filename(key);
        const auto full_path = cache_dir_ / fname;

        std::lock_guard lock(mutex_);
        if (!write_file_atomic(full_path, buf)) {
            return false;
        }

        uint64_t cur = total_bytes_.load(std::memory_order_acquire);
        if (auto it = entries_.find(fname); it != entries_.end()) {
            cur = (cur >= it->second.file_bytes) ? (cur - it->second.file_bytes) : 0ULL;
        }
        entries_[fname] = EntryMeta{total_file_bytes, next_lru_seq_++};
        cur += total_file_bytes;
        total_bytes_.store(cur, std::memory_order_release);
        evict_to_cap_locked();
        puts_.fetch_add(1ULL, std::memory_order_relaxed);
        return true;
    } catch (...) {
        return false;
    }
}

size_t ShaderDiskCache::get_internal(
    std::span<const uint8_t> key,
    std::span<uint8_t> out_value,
    std::vector<uint8_t>* out_copy) noexcept {
    if (out_copy != nullptr) {
        out_copy->clear();
    }
    if (cache_dir_.empty() || key.empty() || key.size() > kMaxSingleKeyBytes) {
        misses_.fetch_add(1ULL, std::memory_order_relaxed);
        return 0u;
    }

    try {
        const std::string fname = hash_key_to_filename(key);
        const auto full_path = cache_dir_ / fname;

        std::lock_guard lock(mutex_);
        auto drop_corrupt = [&]() noexcept {
            std::error_code ec;
            std::filesystem::remove(full_path, ec);
            if (auto it = entries_.find(fname); it != entries_.end()) {
                const uint64_t cur = total_bytes_.load(std::memory_order_acquire);
                total_bytes_.store(
                    cur >= it->second.file_bytes ? (cur - it->second.file_bytes) : 0ULL,
                    std::memory_order_release);
                entries_.erase(it);
            }
            misses_.fetch_add(1ULL, std::memory_order_relaxed);
        };

        std::error_code ec;
        if (!std::filesystem::is_regular_file(full_path, ec) || ec) {
            misses_.fetch_add(1ULL, std::memory_order_relaxed);
            return 0u;
        }

        const uint64_t max_allowed =
            sizeof(DiskBlobHeader) + static_cast<uint64_t>(kMaxSingleKeyBytes) +
            static_cast<uint64_t>(kMaxSingleValueBytes);
        const auto raw = read_file_bounded(full_path, static_cast<size_t>(max_allowed));
        if (raw.size() < sizeof(DiskBlobHeader)) {
            drop_corrupt();
            return 0u;
        }

        DiskBlobHeader hdr{};
        std::memcpy(&hdr, raw.data(), sizeof(hdr));
        if (hdr.magic != kBlobFileMagic || hdr.version != kBlobFileVersion ||
            hdr.key_len != key.size() || hdr.val_len == 0u || hdr.val_len > kMaxSingleValueBytes) {
            drop_corrupt();
            return 0u;
        }
        const uint64_t expected_size =
            sizeof(DiskBlobHeader) + static_cast<uint64_t>(hdr.key_len) + static_cast<uint64_t>(hdr.val_len);
        if (raw.size() != expected_size) {
            drop_corrupt();
            return 0u;
        }

        const std::span<const uint8_t> stored_key(raw.data() + sizeof(hdr), hdr.key_len);
        const std::span<const uint8_t> stored_val(raw.data() + sizeof(hdr) + hdr.key_len, hdr.val_len);
        if (std::memcmp(stored_key.data(), key.data(), key.size()) != 0) {
            // Hash collision with a different key — treat as miss without deleting the other entry.
            misses_.fetch_add(1ULL, std::memory_order_relaxed);
            return 0u;
        }
        if (compute_blob_checksum(hdr.key_len, hdr.val_len, stored_key, stored_val) != hdr.checksum) {
            drop_corrupt();
            return 0u;
        }

        if (auto it = entries_.find(fname); it != entries_.end()) {
            it->second.lru_seq = next_lru_seq_++;
        } else {
            entries_[fname] = EntryMeta{expected_size, next_lru_seq_++};
            total_bytes_.fetch_add(expected_size, std::memory_order_relaxed);
        }

        if (out_copy != nullptr) {
            out_copy->assign(stored_val.begin(), stored_val.end());
            hits_.fetch_add(1ULL, std::memory_order_relaxed);
        } else if (!out_value.empty() && out_value.size() >= hdr.val_len) {
            std::memcpy(out_value.data(), stored_val.data(), hdr.val_len);
            hits_.fetch_add(1ULL, std::memory_order_relaxed);
        }
        return hdr.val_len;
    } catch (...) {
        if (out_copy != nullptr) {
            out_copy->clear();
        }
        misses_.fetch_add(1ULL, std::memory_order_relaxed);
        return 0u;
    }
}

size_t ShaderDiskCache::get(
    std::span<const uint8_t> key,
    std::span<uint8_t> out_value) noexcept {
    return get_internal(key, out_value, nullptr);
}

std::vector<uint8_t> ShaderDiskCache::get_copy(std::span<const uint8_t> key) noexcept {
    std::vector<uint8_t> out;
    (void)get_internal(key, {}, &out);
    return out;
}

std::vector<uint8_t> ShaderDiskCache::load_named_blob(
    std::string_view name,
    size_t max_bytes) noexcept {
    if (cache_dir_.empty() || !is_safe_brokered_blob_name(name) || max_bytes == 0u) {
        return {};
    }
    const size_t clamped = std::min<size_t>(max_bytes, kMaxSingleValueBytes);
    std::lock_guard lock(mutex_);
    const std::string key_name(name);
    auto blob = read_file_bounded(cache_dir_ / key_name, clamped);
    if (!blob.empty()) {
        if (auto it = entries_.find(key_name); it != entries_.end()) {
            it->second.lru_seq = next_lru_seq_++;
        }
    }
    return blob;
}

bool ShaderDiskCache::save_named_blob(
    std::string_view name,
    std::span<const uint8_t> data) noexcept {
    if (cache_dir_.empty() || !is_safe_brokered_blob_name(name) ||
        data.empty() || data.size() > kMaxSingleValueBytes ||
        data.size() > max_bytes_) {
        return false;
    }
    std::lock_guard lock(mutex_);
    const std::string key_name(name);
    const bool already_tracked = (entries_.find(key_name) != entries_.end());
    if (!already_tracked && kMaxNamedBlobs > 0u) {
        evict_named_blobs_to_limit_locked(kMaxNamedBlobs - 1u);
    }
    if (!write_file_atomic(cache_dir_ / key_name, data)) {
        return false;
    }

    const uint64_t new_bytes = static_cast<uint64_t>(data.size());
    uint64_t cur = total_bytes_.load(std::memory_order_acquire);
    if (auto it = entries_.find(key_name); it != entries_.end()) {
        cur = (cur >= it->second.file_bytes) ? (cur - it->second.file_bytes) : 0ULL;
        it->second.file_bytes = new_bytes;
        it->second.lru_seq = next_lru_seq_++;
        it->second.is_named = true;
    } else {
        entries_[key_name] = EntryMeta{new_bytes, next_lru_seq_++, true};
    }
    total_bytes_.store(cur + new_bytes, std::memory_order_release);
    evict_named_blobs_to_limit_locked(kMaxNamedBlobs);
    evict_to_cap_locked();
    return true;
}

} // namespace qiv::gfx
