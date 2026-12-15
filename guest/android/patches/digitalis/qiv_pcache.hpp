// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(__ANDROID__) || defined(__linux__)
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#ifdef __ANDROID__
#include <android/log.h>
#include <link.h>
#include <sys/syscall.h>
#endif

namespace qiv::pcache {

inline constexpr uint32_t kPcacheMagic = 0x48435051u; // "QPCH"
inline constexpr uint32_t kPcacheVersion = 2u;
inline constexpr uint32_t kMaxPcacheEntriesPerLib = 4096u;
inline constexpr uint32_t kMaxPcacheEntries = kMaxPcacheEntriesPerLib;
inline constexpr uint32_t kPcacheFlagHotGear2 = 1u;
inline constexpr uint32_t kPcacheFlushStride = 64u;

struct QivPcacheHeader {
    uint32_t magic;
    uint32_t version;
    uint64_t lib_fingerprint;
    uint32_t entry_count;
    uint32_t reserved;
    uint64_t payload_fnv64;
};

struct PcacheEntry {
    uint64_t guest_offset;
    uint32_t insn_count;
    uint32_t flags;
};

static_assert(sizeof(QivPcacheHeader) == 32u, "QivPcacheHeader must be 32 bytes");
static_assert(sizeof(PcacheEntry) == 16u, "PcacheEntry must be 16 bytes");

enum class PcacheLoadStatus : uint8_t {
    Hit = 0,
    Miss,
    Corrupt,
};

[[nodiscard]] inline constexpr bool is_early_flush_milestone(size_t total_entries) noexcept {
    return total_entries == 1u || total_entries == 8u || total_entries == 32u;
}

[[nodiscard]] inline uint64_t fnv1a_64(const uint8_t* data, size_t len, uint64_t seed = 14695981039346656037ULL) noexcept {
    uint64_t h = seed;
    for (size_t i = 0u; i < len; ++i) {
        h ^= static_cast<uint64_t>(data[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

[[nodiscard]] inline uint64_t compute_library_fingerprint(
    std::string_view lib_path,
    uint64_t file_size,
    uint64_t content_or_mtime_tag) noexcept {
    uint64_t h = fnv1a_64(reinterpret_cast<const uint8_t*>(lib_path.data()), lib_path.size());
    h = fnv1a_64(reinterpret_cast<const uint8_t*>(&file_size), sizeof(file_size), h);
    h = fnv1a_64(reinterpret_cast<const uint8_t*>(&content_or_mtime_tag), sizeof(content_or_mtime_tag), h);
    return (h == 0ULL) ? 1ULL : h;
}

[[nodiscard]] inline std::vector<uint8_t> serialize_pcache(
    uint64_t fingerprint,
    const std::vector<PcacheEntry>& entries) {
    const uint32_t count = (entries.size() > kMaxPcacheEntriesPerLib)
                               ? kMaxPcacheEntriesPerLib
                               : static_cast<uint32_t>(entries.size());
    const size_t payload_bytes = static_cast<size_t>(count) * sizeof(PcacheEntry);
    std::vector<uint8_t> out(sizeof(QivPcacheHeader) + payload_bytes, 0u);
    if (payload_bytes > 0u) {
        std::memcpy(out.data() + sizeof(QivPcacheHeader), entries.data(), payload_bytes);
    }

    QivPcacheHeader hdr{};
    hdr.magic = kPcacheMagic;
    hdr.version = kPcacheVersion;
    hdr.lib_fingerprint = fingerprint;
    hdr.entry_count = count;
    hdr.reserved = 0u;
    hdr.payload_fnv64 = fnv1a_64(out.data() + sizeof(QivPcacheHeader), payload_bytes);
    std::memcpy(out.data(), &hdr, sizeof(hdr));
    return out;
}

[[nodiscard]] inline PcacheLoadStatus validate_and_load_pcache(
    const uint8_t* data,
    size_t len,
    uint64_t expected_fingerprint,
    std::vector<PcacheEntry>& out_entries,
    uint64_t exec_span_bytes = 0ULL) {
    out_entries.clear();
    if (data == nullptr || len < sizeof(QivPcacheHeader)) {
        return PcacheLoadStatus::Corrupt;
    }

    QivPcacheHeader hdr{};
    std::memcpy(&hdr, data, sizeof(hdr));
    if (hdr.magic != kPcacheMagic || hdr.version != kPcacheVersion ||
        hdr.entry_count > kMaxPcacheEntriesPerLib) {
        return PcacheLoadStatus::Corrupt;
    }

    const size_t expected_total =
        sizeof(QivPcacheHeader) + static_cast<size_t>(hdr.entry_count) * sizeof(PcacheEntry);
    if (len != expected_total) {
        return PcacheLoadStatus::Corrupt;
    }

    const size_t payload_bytes = static_cast<size_t>(hdr.entry_count) * sizeof(PcacheEntry);
    const uint64_t computed_crc = fnv1a_64(data + sizeof(QivPcacheHeader), payload_bytes);
    if (computed_crc != hdr.payload_fnv64) {
        return PcacheLoadStatus::Corrupt;
    }

    if (hdr.lib_fingerprint != expected_fingerprint) {
        return PcacheLoadStatus::Miss;
    }

    out_entries.resize(hdr.entry_count);
    if (payload_bytes > 0u) {
        std::memcpy(out_entries.data(), data + sizeof(QivPcacheHeader), payload_bytes);
    }
    if (exec_span_bytes > 0ULL) {
        for (const auto& entry : out_entries) {
            // ARM64 instructions are strictly 4-byte aligned and must lie inside the loaded executable span.
            if (entry.guest_offset >= exec_span_bytes || (entry.guest_offset & 3ULL) != 0ULL) {
                out_entries.clear();
                return PcacheLoadStatus::Corrupt;
            }
        }
    }
    return PcacheLoadStatus::Hit;
}

namespace detail {

[[nodiscard]] inline bool parse_hex_u64(std::string_view sv, uint64_t& out) noexcept {
    if (sv.empty() || sv.size() > 16u) {
        return false;
    }
    uint64_t val = 0ULL;
    for (const char c : sv) {
        uint64_t nibble = 0ULL;
        if (c >= '0' && c <= '9') {
            nibble = static_cast<uint64_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            nibble = static_cast<uint64_t>(c - 'a') + 10ULL;
        } else if (c >= 'A' && c <= 'F') {
            nibble = static_cast<uint64_t>(c - 'A') + 10ULL;
        } else {
            return false;
        }
        val = (val << 4u) | nibble;
    }
    out = val;
    return true;
}

[[nodiscard]] inline bool matches_library_path(std::string_view mapped_path, std::string_view target_path) noexcept {
    if (mapped_path.empty() || target_path.empty()) {
        return false;
    }
    if (target_path.find('/') != std::string_view::npos) {
        return mapped_path == target_path;
    }
    if (mapped_path == target_path) {
        return true;
    }
    if (mapped_path.size() <= target_path.size()) {
        return false;
    }
    const size_t prefix_len = mapped_path.size() - target_path.size();
    return mapped_path[prefix_len - 1u] == '/' &&
           mapped_path.substr(prefix_len) == target_path;
}

[[nodiscard]] inline bool is_arm64_guest_path(std::string_view mapped_path) noexcept {
    return mapped_path.find("/arm64/") != std::string_view::npos ||
           mapped_path.find("/arm64-v8a/") != std::string_view::npos ||
           mapped_path.find("/berberis_extract/") != std::string_view::npos;
}

} // namespace detail

// Pure portable parser for Linux /proc/self/maps code-bearing ranges of a mapped library.
// Merges multiple segments belonging to the SAME file path while NEVER merging distinct
// files that merely share a basename. When a matched file has host r-xp segments, returns
// their merged span; when a guest ARM64 library is mapped by Berberis's MmapForGuest (which
// strips host PROT_EXEC via ToHostProt -> r--p), falls back to the file's merged read-only
// (r--p/r--s) span so the ELF load base and all guest .text PCs are deterministically covered.
// When target_path is a bare basename matching both a host x86_64 library and an ARM64 guest
// library, prefers the ARM64 guest path.
[[nodiscard]] inline bool parse_proc_maps_exec_range(
    std::string_view maps_text,
    std::string_view target_path,
    uint64_t& out_base,
    uint64_t& out_size) noexcept {
    out_base = 0ULL;
    out_size = 0ULL;
    if (maps_text.empty() || target_path.empty()) {
        return false;
    }

    struct MatchedFileRange {
        std::string_view path;
        uint64_t exec_min = 0ULL;
        uint64_t exec_max = 0ULL;
        bool has_exec = false;
        uint64_t ro_min = 0ULL;
        uint64_t ro_max = 0ULL;
        bool has_ro = false;
    };
    constexpr size_t kMaxDistinctMatches = 64u;
    MatchedFileRange matches[kMaxDistinctMatches]{};
    size_t match_count = 0u;

    size_t pos = 0u;
    while (pos < maps_text.size()) {
        const size_t nl = maps_text.find('\n', pos);
        const size_t line_end = (nl == std::string_view::npos) ? maps_text.size() : nl;
        std::string_view line = maps_text.substr(pos, line_end - pos);
        pos = (nl == std::string_view::npos) ? maps_text.size() : (nl + 1u);

        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
            line.remove_suffix(1u);
        }
        if (line.empty()) {
            continue;
        }

        const size_t dash = line.find('-');
        if (dash == std::string_view::npos) {
            continue;
        }
        const size_t sp0 = line.find(' ', dash + 1u);
        if (sp0 == std::string_view::npos) {
            continue;
        }
        uint64_t seg_start = 0ULL;
        uint64_t seg_end = 0ULL;
        if (!detail::parse_hex_u64(line.substr(0u, dash), seg_start) ||
            !detail::parse_hex_u64(line.substr(dash + 1u, sp0 - dash - 1u), seg_end) ||
            seg_end <= seg_start) {
            continue;
        }

        auto next_token = [&](size_t& cursor) -> std::string_view {
            while (cursor < line.size() && (line[cursor] == ' ' || line[cursor] == '\t')) {
                ++cursor;
            }
            const size_t tok_start = cursor;
            while (cursor < line.size() && line[cursor] != ' ' && line[cursor] != '\t') {
                ++cursor;
            }
            return line.substr(tok_start, cursor - tok_start);
        };

        size_t cur = sp0 + 1u;
        const std::string_view perms = next_token(cur);
        if (perms.size() < 4u) {
            continue;
        }
        const bool is_exec = (perms[2] == 'x');
        const bool is_ro = (perms[0] == 'r' && perms[1] == '-' && perms[2] == '-');
        if (!is_exec && !is_ro) {
            continue;
        }
        // Skip offset, dev, inode fields.
        if (next_token(cur).empty() || next_token(cur).empty() || next_token(cur).empty()) {
            continue;
        }
        while (cur < line.size() && (line[cur] == ' ' || line[cur] == '\t')) {
            ++cur;
        }
        if (cur >= line.size()) {
            continue;
        }
        const std::string_view mapped_path = line.substr(cur);
        if (!detail::matches_library_path(mapped_path, target_path)) {
            continue;
        }

        auto update_entry = [&](MatchedFileRange& m) {
            if (is_exec) {
                if (!m.has_exec || seg_start < m.exec_min) {
                    m.exec_min = seg_start;
                }
                if (!m.has_exec || seg_end > m.exec_max) {
                    m.exec_max = seg_end;
                }
                m.has_exec = true;
            } else if (is_ro) {
                if (!m.has_ro || seg_start < m.ro_min) {
                    m.ro_min = seg_start;
                }
                if (!m.has_ro || seg_end > m.ro_max) {
                    m.ro_max = seg_end;
                }
                m.has_ro = true;
            }
        };

        bool merged = false;
        for (size_t i = 0u; i < match_count; ++i) {
            if (matches[i].path == mapped_path) {
                update_entry(matches[i]);
                merged = true;
                break;
            }
        }
        if (!merged && match_count < kMaxDistinctMatches) {
            matches[match_count] = MatchedFileRange{};
            matches[match_count].path = mapped_path;
            update_entry(matches[match_count]);
            ++match_count;
        }
    }

    if (match_count == 0u) {
        return false;
    }

    size_t selected = 0u;
    if (target_path.find('/') == std::string_view::npos) {
        for (size_t i = 0u; i < match_count; ++i) {
            if (detail::is_arm64_guest_path(matches[i].path)) {
                selected = i;
                break;
            }
        }
    }

    const MatchedFileRange& chosen = matches[selected];
    if (chosen.has_exec && chosen.exec_max > chosen.exec_min) {
        out_base = chosen.exec_min;
        out_size = chosen.exec_max - chosen.exec_min;
        return true;
    }
    if (chosen.has_ro && chosen.ro_max > chosen.ro_min) {
        out_base = chosen.ro_min;
        out_size = chosen.ro_max - chosen.ro_min;
        return true;
    }
    return false;
}

struct PcacheFlushBatch {
    std::string path;
    std::string cache_path;
    uint64_t fingerprint = 0ULL;
    uint64_t flush_seq = 0ULL;
    std::vector<PcacheEntry> entries;
};

// Serializes atomic profile writes outside HotPcRegistry::mu_ and drops stale
// out-of-order flush batches using monotonic sequence numbers per cache_path.
class PcacheFlushCoordinator {
public:
    PcacheFlushCoordinator() = default;
    PcacheFlushCoordinator(const PcacheFlushCoordinator&) = delete;
    PcacheFlushCoordinator& operator=(const PcacheFlushCoordinator&) = delete;

    template <typename WriteFn>
    bool commit_batch(const PcacheFlushBatch& batch, WriteFn&& write_fn) {
        if (batch.cache_path.empty()) {
            return false;
        }
        std::lock_guard<std::mutex> io_lock(io_mu_);
        uint64_t& last_seq = last_committed_seq_[batch.cache_path];
        if (batch.flush_seq == 0ULL) {
            // Initial empty-seed write must never overwrite a profile already flushed.
            if (last_seq > 0ULL) {
                return false;
            }
        } else if (batch.flush_seq <= last_seq) {
            // Stale out-of-order snapshot; never regress a newer on-disk profile.
            return false;
        }
        const bool ok = static_cast<bool>(write_fn(batch));
        if (ok && batch.flush_seq > last_seq) {
            last_seq = batch.flush_seq;
        }
        return ok;
    }

    [[nodiscard]] uint64_t last_committed_seq(const std::string& cache_path) const {
        std::lock_guard<std::mutex> io_lock(io_mu_);
        const auto it = last_committed_seq_.find(cache_path);
        return (it == last_committed_seq_.end()) ? 0ULL : it->second;
    }

private:
    mutable std::mutex io_mu_;
    std::unordered_map<std::string, uint64_t> last_committed_seq_;
};

// Thread-safe, ASLR-independent Hot-PC Gear-2 profile registry.
// Stores hot guest offsets relative to each loaded library's executable base address so
// warm launches promote known hot regions straight to Gear-2 regardless of ASLR load base.
class HotPcRegistry {
public:
    HotPcRegistry() = default;
    HotPcRegistry(const HotPcRegistry&) = delete;
    HotPcRegistry& operator=(const HotPcRegistry&) = delete;

    [[nodiscard]] bool is_library_registered(
        uint64_t base_addr,
        uint64_t end_addr,
        uint64_t fingerprint) const noexcept {
        if (end_addr <= base_addr || lib_count_.load(std::memory_order_acquire) == 0u) {
            return false;
        }
        std::shared_lock<std::shared_mutex> lock(mu_);
        for (const auto& existing : libs_) {
            if (existing.base_addr == base_addr &&
                existing.end_addr == end_addr &&
                existing.fingerprint == fingerprint) {
                return true;
            }
        }
        return false;
    }

    void register_library(
        std::string_view path,
        uint64_t base_addr,
        uint64_t end_addr,
        uint64_t fingerprint,
        const std::vector<PcacheEntry>& loaded_entries,
        std::string_view cache_path = {}) {
        if (end_addr <= base_addr) {
            return;
        }
        const uint64_t lib_span = end_addr - base_addr;

        std::unique_lock<std::shared_mutex> lock(mu_);
        for (auto& existing : libs_) {
            if (existing.base_addr == base_addr &&
                existing.end_addr == end_addr &&
                existing.fingerprint == fingerprint) {
                if (existing.path.empty() && !path.empty()) {
                    existing.path = std::string(path);
                }
                if (existing.cache_path.empty() && !cache_path.empty()) {
                    existing.cache_path = std::string(cache_path);
                }
                for (const auto& entry : loaded_entries) {
                    if (existing.hot_offsets.size() >= kMaxPcacheEntriesPerLib) {
                        break;
                    }
                    if ((entry.flags & kPcacheFlagHotGear2) != 0u &&
                        entry.guest_offset < lib_span &&
                        (entry.guest_offset & 3ULL) == 0ULL) {
                        existing.hot_offsets.insert(entry.guest_offset);
                    }
                }
                return;
            }
        }

        // Evict any stale overlapping address mapping OR same-path / same-cache_path slot
        // (e.g., library unloaded and reloaded at a non-overlapping ASLR base).
        libs_.erase(
            std::remove_if(
                libs_.begin(),
                libs_.end(),
                [base_addr, end_addr, path, cache_path](const LibrarySlot& slot) noexcept {
                    const bool addr_overlap = slot.base_addr < end_addr && base_addr < slot.end_addr;
                    const bool same_path = !path.empty() && slot.path == path;
                    const bool same_cache = !cache_path.empty() && slot.cache_path == cache_path;
                    return addr_overlap || same_path || same_cache;
                }),
            libs_.end());

        LibrarySlot slot{};
        slot.path = std::string(path);
        slot.cache_path = std::string(cache_path);
        slot.base_addr = base_addr;
        slot.end_addr = end_addr;
        slot.fingerprint = fingerprint;
        const size_t initial_cap = std::min<size_t>(loaded_entries.size(), kMaxPcacheEntriesPerLib);
        slot.hot_offsets.reserve(initial_cap);
        for (const auto& entry : loaded_entries) {
            if (slot.hot_offsets.size() >= kMaxPcacheEntriesPerLib) {
                break;
            }
            if ((entry.flags & kPcacheFlagHotGear2) != 0u &&
                entry.guest_offset < lib_span &&
                (entry.guest_offset & 3ULL) == 0ULL) {
                slot.hot_offsets.insert(entry.guest_offset);
            }
        }

        auto insert_pos = std::lower_bound(
            libs_.begin(),
            libs_.end(),
            base_addr,
            [](const LibrarySlot& existing, uint64_t addr) noexcept {
                return existing.base_addr < addr;
            });
        libs_.insert(insert_pos, std::move(slot));
        lib_count_.store(libs_.size(), std::memory_order_release);
    }

    [[nodiscard]] bool is_known_hot_pc(uint64_t guest_pc) noexcept {
        if (lib_count_.load(std::memory_order_acquire) == 0u) {
            return false;
        }
        std::shared_lock<std::shared_mutex> lock(mu_);
        auto it = std::upper_bound(
            libs_.begin(),
            libs_.end(),
            guest_pc,
            [](uint64_t pc, const LibrarySlot& slot) noexcept {
                return pc < slot.base_addr;
            });
        if (it == libs_.begin()) {
            return false;
        }
        --it;
        if (guest_pc < it->base_addr || guest_pc >= it->end_addr) {
            return false;
        }
        const uint64_t offset = guest_pc - it->base_addr;
        if (it->hot_offsets.find(offset) != it->hot_offsets.end()) {
            warm_promotions_.fetch_add(1ULL, std::memory_order_relaxed);
            return true;
        }
        return false;
    }

    // Portable API: records a promoted hot PC and emits a flush snapshot strictly every
    // kPcacheFlushStride (64) new entries.
    [[nodiscard]] bool record_hot_pc(
        uint64_t guest_pc,
        std::vector<PcacheEntry>* out_flush_snapshot = nullptr) {
        return record_hot_pc_impl(guest_pc, out_flush_snapshot, nullptr, /*enable_early_milestones=*/false);
    }

    // Runtime persistence API: triggers early bootstrap flushes at total entries {1, 8, 32}
    // (so apps terminated via SIGKILL / am force-stop before std::atexit still persist hot PCs)
    // and every kPcacheFlushStride (64) new entries thereafter, stamping a monotonic flush_seq.
    [[nodiscard]] bool record_hot_pc_for_flush(
        uint64_t guest_pc,
        PcacheFlushBatch* out_flush_batch) {
        return record_hot_pc_impl(guest_pc, nullptr, out_flush_batch, /*enable_early_milestones=*/true);
    }

    [[nodiscard]] std::vector<PcacheFlushBatch> take_dirty_snapshots() {
        std::vector<PcacheFlushBatch> batches;
        std::unique_lock<std::shared_mutex> lock(mu_);
        for (auto& slot : libs_) {
            if (!slot.dirty || slot.hot_offsets.empty()) {
                continue;
            }
            PcacheFlushBatch batch{};
            batch.path = slot.path;
            batch.cache_path = slot.cache_path;
            batch.fingerprint = slot.fingerprint;
            batch.flush_seq = ++next_flush_seq_;
            batch.entries = build_sorted_entries(slot);
            batches.push_back(std::move(batch));
            slot.dirty = false;
            slot.pending_since_flush = 0u;
        }
        return batches;
    }

    [[nodiscard]] std::vector<PcacheEntry> export_entries(std::string_view path) const {
        std::shared_lock<std::shared_mutex> lock(mu_);
        for (const auto& slot : libs_) {
            if (slot.path == path) {
                return build_sorted_entries(slot);
            }
        }
        return {};
    }

    [[nodiscard]] uint64_t warm_promotion_count() const noexcept {
        return warm_promotions_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] bool try_claim_warm_promotion_log() noexcept {
        return !warm_log_emitted_.exchange(true, std::memory_order_acq_rel);
    }

    [[nodiscard]] size_t library_count() const noexcept {
        return lib_count_.load(std::memory_order_acquire);
    }

private:
    struct LibrarySlot {
        std::string path;
        std::string cache_path;
        uint64_t base_addr = 0ULL;
        uint64_t end_addr = 0ULL;
        uint64_t fingerprint = 0ULL;
        std::unordered_set<uint64_t> hot_offsets;
        uint32_t pending_since_flush = 0u;
        bool dirty = false;
    };

    [[nodiscard]] static std::vector<PcacheEntry> build_sorted_entries(const LibrarySlot& slot) {
        std::vector<uint64_t> offsets;
        offsets.reserve(slot.hot_offsets.size());
        for (const uint64_t off : slot.hot_offsets) {
            offsets.push_back(off);
        }
        std::sort(offsets.begin(), offsets.end());
        std::vector<PcacheEntry> out;
        out.reserve(offsets.size());
        for (const uint64_t off : offsets) {
            out.push_back(PcacheEntry{off, 0u, kPcacheFlagHotGear2});
        }
        return out;
    }

    [[nodiscard]] bool record_hot_pc_impl(
        uint64_t guest_pc,
        std::vector<PcacheEntry>* out_flush_snapshot,
        PcacheFlushBatch* out_flush_batch,
        bool enable_early_milestones) {
        if (out_flush_snapshot != nullptr) {
            out_flush_snapshot->clear();
        }
        if (out_flush_batch != nullptr) {
            *out_flush_batch = PcacheFlushBatch{};
        }
        if (lib_count_.load(std::memory_order_acquire) == 0u) {
            return false;
        }

        std::unique_lock<std::shared_mutex> lock(mu_);
        auto it = std::upper_bound(
            libs_.begin(),
            libs_.end(),
            guest_pc,
            [](uint64_t pc, const LibrarySlot& slot) noexcept {
                return pc < slot.base_addr;
            });
        if (it == libs_.begin()) {
            return false;
        }
        --it;
        if (guest_pc < it->base_addr || guest_pc >= it->end_addr) {
            return false;
        }

        const uint64_t offset = guest_pc - it->base_addr;
        if (it->hot_offsets.find(offset) != it->hot_offsets.end()) {
            return false;
        }
        if (it->hot_offsets.size() >= kMaxPcacheEntriesPerLib) {
            return false;
        }

        it->hot_offsets.insert(offset);
        it->dirty = true;
        ++it->pending_since_flush;

        const bool hit_early_milestone =
            enable_early_milestones && is_early_flush_milestone(it->hot_offsets.size());
        if (hit_early_milestone || it->pending_since_flush >= kPcacheFlushStride) {
            if (out_flush_snapshot != nullptr) {
                *out_flush_snapshot = build_sorted_entries(*it);
                it->pending_since_flush = 0u;
                it->dirty = false;
            } else if (out_flush_batch != nullptr) {
                out_flush_batch->path = it->path;
                out_flush_batch->cache_path = it->cache_path;
                out_flush_batch->fingerprint = it->fingerprint;
                out_flush_batch->flush_seq = ++next_flush_seq_;
                out_flush_batch->entries = build_sorted_entries(*it);
                it->pending_since_flush = 0u;
                it->dirty = false;
            }
        }
        return true;
    }

    mutable std::shared_mutex mu_;
    std::vector<LibrarySlot> libs_;
    uint64_t next_flush_seq_ = 0ULL;
    std::atomic<size_t> lib_count_{0u};
    std::atomic<uint64_t> warm_promotions_{0ULL};
    std::atomic<bool> warm_log_emitted_{false};
};

#if defined(__ANDROID__) || defined(__linux__)

[[nodiscard]] inline bool pcache_stat_is_private(const struct stat& st, uid_t expected_uid) noexcept {
    if (!S_ISDIR(st.st_mode)) {
        return false;
    }
    return st.st_uid == expected_uid && (st.st_mode & (S_IRWXG | S_IRWXO)) == 0;
}

// A cache directory is usable only when it is a real directory (not a symlink),
// owned by the calling effective UID, with zero group/world permissions.
[[nodiscard]] inline bool pcache_dir_is_private(const char* path) noexcept {
    if (path == nullptr || path[0] == '\0') {
        return false;
    }
    struct stat st {};
    if (::lstat(path, &st) != 0) {
        return false;
    }
    return pcache_stat_is_private(st, ::geteuid());
}

// Normalizes the directory supplied by NativeBridgeCallbacks::initialize().
// Android passes "<app_data_dir>/code_cache" (mode 2771 with cache-group write);
// stripping "/code_cache" anchors storage under the app's own 0700 data directory.
[[nodiscard]] inline std::string normalize_app_private_dir(std::string_view raw_dir) {
    while (raw_dir.size() > 1u && raw_dir.back() == '/') {
        raw_dir.remove_suffix(1u);
    }
    if (raw_dir.empty() || raw_dir.front() != '/') {
        return {};
    }
    constexpr std::string_view kCodeCacheSuffix = "/code_cache";
    if (raw_dir.size() > kCodeCacheSuffix.size() &&
        raw_dir.substr(raw_dir.size() - kCodeCacheSuffix.size()) == kCodeCacheSuffix) {
        raw_dir.remove_suffix(kCodeCacheSuffix.size());
    }
    size_t pos = 0u;
    while (pos < raw_dir.size()) {
        const size_t slash = raw_dir.find('/', pos);
        const std::string_view seg =
            (slash == std::string_view::npos) ? raw_dir.substr(pos) : raw_dir.substr(pos, slash - pos);
        if (seg == "..") {
            return {};
        }
        if (slash == std::string_view::npos) {
            break;
        }
        pos = slash + 1u;
    }
    return std::string(raw_dir);
}

[[nodiscard]] inline bool pcache_prepare(const std::string& private_dir, std::string& out_dir) {
    out_dir.clear();
    const std::string base = normalize_app_private_dir(private_dir);
    if (base.empty() || !pcache_dir_is_private(base.c_str())) {
        return false; // No cache is better than an unverified or shared directory.
    }
    std::string candidate = base + "/berberis_pcache";
    if (::mkdir(candidate.c_str(), 0700) != 0 && errno != EEXIST) {
        return false;
    }
    if (!pcache_dir_is_private(candidate.c_str())) {
        return false;
    }
    out_dir = std::move(candidate);
    return true;
}

[[nodiscard]] inline bool read_pcache_file_private(
    const char* path,
    std::vector<uint8_t>& out,
    bool& out_file_exists,
    bool& out_foreign_owned) noexcept {
    out.clear();
    out_file_exists = false;
    out_foreign_owned = false;
    if (path == nullptr || path[0] == '\0') {
        return false;
    }
    const uid_t my_uid = ::geteuid();
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) {
        return false;
    }
    struct stat cst {};
    bool ok = false;
    if (::fstat(fd, &cst) == 0) {
        if (cst.st_uid != my_uid) {
            out_foreign_owned = true;
        } else if (S_ISREG(cst.st_mode) && (cst.st_mode & (S_IRWXG | S_IRWXO)) == 0) {
            out_file_exists = true;
            if (cst.st_size > 0 && cst.st_size <= 2 * 1024 * 1024) {
                out.resize(static_cast<size_t>(cst.st_size));
                size_t got = 0u;
                while (got < out.size()) {
                    const ssize_t r = ::read(fd, out.data() + got, out.size() - got);
                    if (r < 0) {
                        if (errno == EINTR) {
                            continue;
                        }
                        out.clear();
                        break;
                    }
                    if (r == 0) {
                        out.clear();
                        break;
                    }
                    got += static_cast<size_t>(r);
                }
                ok = (got == out.size() && !out.empty());
            }
        }
    }
    ::close(fd);
    return ok;
}

#endif // defined(__ANDROID__) || defined(__linux__)

#ifdef __ANDROID__

#if defined(__GNUC__) || defined(__clang__)
#define QIV_PCACHE_EXPORT __attribute__((visibility("default")))
#else
#define QIV_PCACHE_EXPORT
#endif

namespace detail {

// Preserves thread-local errno across Berberis JIT runtime hooks, where translated
// guest code jumps directly into TranslateRegion / HandleLiteCounterThresholdReached
// without saving errno.
class ScopedErrno {
public:
    ScopedErrno() noexcept : saved_(errno) {}
    ~ScopedErrno() noexcept { errno = saved_; }
    ScopedErrno(const ScopedErrno&) = delete;
    ScopedErrno& operator=(const ScopedErrno&) = delete;

private:
    int saved_;
};

} // namespace detail

// Default-visibility immortal singletons shared across native_bridge.cc and
// runtime/arm64/translator_x86_64.cc inside libberberis_arm64.so (immune to
// static-destruction order races with std::atexit or live guest threads).
QIV_PCACHE_EXPORT inline HotPcRegistry& global_registry() noexcept {
    static HotPcRegistry* const instance = new HotPcRegistry();
    return *instance;
}

QIV_PCACHE_EXPORT inline PcacheFlushCoordinator& global_flush_coordinator() noexcept {
    static PcacheFlushCoordinator* const instance = new PcacheFlushCoordinator();
    return *instance;
}

class AppPrivateDirStore {
public:
    void set(const char* raw_dir) noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        if (raw_dir == nullptr || raw_dir[0] == '\0') {
            dir_.clear();
            return;
        }
        dir_ = normalize_app_private_dir(raw_dir);
    }

    [[nodiscard]] std::string get() const {
        std::lock_guard<std::mutex> lock(mu_);
        return dir_;
    }

private:
    mutable std::mutex mu_;
    std::string dir_;
};

QIV_PCACHE_EXPORT inline AppPrivateDirStore& global_private_dir() noexcept {
    static AppPrivateDirStore* const instance = new AppPrivateDirStore();
    return *instance;
}

inline void set_app_private_dir(const char* private_dir) noexcept {
    global_private_dir().set(private_dir);
}

inline bool write_pcache_atomic_unlocked(
    const std::string& cache_path,
    uint64_t fingerprint,
    const std::vector<PcacheEntry>& entries) noexcept {
    if (cache_path.empty()) {
        return false;
    }
    const std::vector<uint8_t> blob = serialize_pcache(fingerprint, entries);
    static std::atomic<uint32_t> s_tmp_seq{0u};
    const long tid = ::syscall(SYS_gettid);
    const uint32_t seq = s_tmp_seq.fetch_add(1u, std::memory_order_relaxed);
    char tmp_buf[320]{};
    const int n = std::snprintf(
        tmp_buf,
        sizeof(tmp_buf),
        "%s.tmp.%d.%ld.%u",
        cache_path.c_str(),
        static_cast<int>(::getpid()),
        tid,
        seq);
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(tmp_buf)) {
        return false;
    }

    const int wfd = ::open(tmp_buf, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (wfd < 0) {
        return false;
    }
    size_t written = 0u;
    while (written < blob.size()) {
        const ssize_t w = ::write(wfd, blob.data() + written, blob.size() - written);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (w == 0) {
            break;
        }
        written += static_cast<size_t>(w);
    }
    ::close(wfd);
    if (written == blob.size() && ::rename(tmp_buf, cache_path.c_str()) == 0) {
        return true;
    }
    ::unlink(tmp_buf);
    return false;
}

inline bool write_pcache_batch_serialized(const PcacheFlushBatch& batch) noexcept {
    return global_flush_coordinator().commit_batch(
        batch,
        [](const PcacheFlushBatch& b) noexcept {
            return write_pcache_atomic_unlocked(b.cache_path, b.fingerprint, b.entries);
        });
}

// Registered once via std::atexit; spawns zero background threads and flushes all
// dirty hot-PC profiles atomically on process exit.
inline void flush_all_dirty_profiles() noexcept {
    const detail::ScopedErrno preserve_errno;
    const std::vector<PcacheFlushBatch> batches = global_registry().take_dirty_snapshots();
    size_t flushed = 0u;
    for (const auto& batch : batches) {
        if (!batch.cache_path.empty() && write_pcache_batch_serialized(batch)) {
            ++flushed;
        }
    }
    if (flushed > 0u) {
        __android_log_print(
            ANDROID_LOG_INFO,
            "berberis",
            "QIV_PCACHE_FLUSHED profiles=%zu warm_promotions=%llu",
            flushed,
            static_cast<unsigned long long>(global_registry().warm_promotion_count()));
    }
}

namespace detail {

struct DlPhdrSearchCtx {
    std::string_view target;
    std::string_view resolved;
    uint64_t base = 0ULL;
    uint64_t size = 0ULL;
    bool found = false;
    bool found_arm64 = false;
};

inline int dl_phdr_find_exec_range_cb(struct dl_phdr_info* info, size_t /*size*/, void* data) noexcept {
    auto* ctx = static_cast<DlPhdrSearchCtx*>(data);
    if (info == nullptr || info->dlpi_name == nullptr || info->dlpi_name[0] == '\0') {
        return 0;
    }
    const std::string_view name(info->dlpi_name);
    const bool matched =
        matches_library_path(name, ctx->target) ||
        (!ctx->resolved.empty() && matches_library_path(name, ctx->resolved));
    if (!matched) {
        return 0;
    }
    const bool arm64_match = is_arm64_guest_path(name);
    if (ctx->found && !arm64_match) {
        return 0;
    }

    bool has_exec = false;
    uint64_t min_start = UINT64_MAX;
    uint64_t max_end = 0ULL;
    for (ElfW(Half) i = 0u; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr)& ph = info->dlpi_phdr[i];
        if (ph.p_type != PT_LOAD || (ph.p_flags & PF_X) == 0u || ph.p_memsz == 0u) {
            continue;
        }
        const uint64_t seg_start = static_cast<uint64_t>(info->dlpi_addr) + static_cast<uint64_t>(ph.p_vaddr);
        const uint64_t seg_end = seg_start + static_cast<uint64_t>(ph.p_memsz);
        if (!has_exec || seg_start < min_start) {
            min_start = seg_start;
        }
        if (!has_exec || seg_end > max_end) {
            max_end = seg_end;
        }
        has_exec = true;
    }
    if (has_exec && max_end > min_start) {
        ctx->base = min_start;
        ctx->size = max_end - min_start;
        ctx->found = true;
        ctx->found_arm64 = arm64_match;
        if (arm64_match || ctx->target.find('/') != std::string_view::npos) {
            return 1;
        }
    }
    return 0;
}

inline bool discover_library_exec_range(
    const char* libpath,
    uint64_t& out_base,
    uint64_t& out_size) noexcept {
    out_base = 0ULL;
    out_size = 0ULL;
    if (libpath == nullptr || libpath[0] == '\0') {
        return false;
    }

    char resolved_buf[PATH_MAX]{};
    std::string_view resolved_sv;
    if (::realpath(libpath, resolved_buf) != nullptr) {
        resolved_sv = std::string_view(resolved_buf);
    }

    // Primary path: scan /proc/self/maps (guest ARM64 .so files are mapped by the
    // guest ARM64 linker via mmap and appear here, not in the host linker solist).
    const int mfd = ::open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (mfd >= 0) {
        std::string maps;
        maps.reserve(65536u);
        char chunk[8192];
        constexpr size_t kMaxMapsBytes = 4u * 1024u * 1024u;
        while (maps.size() < kMaxMapsBytes) {
            const ssize_t r = ::read(mfd, chunk, sizeof(chunk));
            if (r < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if (r == 0) {
                break;
            }
            maps.append(chunk, static_cast<size_t>(r));
        }
        ::close(mfd);

        if (parse_proc_maps_exec_range(maps, libpath, out_base, out_size)) {
            return true;
        }
        if (!resolved_sv.empty() && resolved_sv != std::string_view(libpath) &&
            parse_proc_maps_exec_range(maps, resolved_sv, out_base, out_size)) {
            return true;
        }
    }

    // Secondary fallback: dl_iterate_phdr for host-linker-tracked images.
    DlPhdrSearchCtx ctx{};
    ctx.target = std::string_view(libpath);
    ctx.resolved = resolved_sv;
    ::dl_iterate_phdr(&dl_phdr_find_exec_range_cb, &ctx);
    if (ctx.found) {
        out_base = ctx.base;
        out_size = ctx.size;
        return true;
    }
    return false;
}

} // namespace detail

// Synchronous, zero-Zygote-thread persistent Hot-PC Gear-2 profile hook invoked
// strictly AFTER guest_loader_->DlOpenExt() succeeds inside NdktNativeBridge::LoadGuestLibrary().
inline void on_guest_library_loaded(
    const char* libpath,
    uint64_t base_addr = 0ULL,
    uint64_t size_bytes = 0ULL) noexcept {
    if (libpath == nullptr || libpath[0] == '\0') {
        return;
    }
    const detail::ScopedErrno preserve_errno;

    static std::atomic<bool> s_atexit_registered{false};
    if (!s_atexit_registered.exchange(true, std::memory_order_acq_rel)) {
        (void)std::atexit(&flush_all_dirty_profiles);
    }

    struct stat st{};
    const char* bang = std::strstr(libpath, "!/");
    if (bang != nullptr) {
        const std::string apk_path(libpath, static_cast<size_t>(bang - libpath));
        if (::stat(apk_path.c_str(), &st) != 0) {
            return;
        }
    } else if (::stat(libpath, &st) != 0) {
        return;
    }

    // Fingerprint using path + size + content hash (first/last 4 KiB) rather than mtime,
    // so identical re-extracted APK libraries never spuriously invalidate the persistent cache
    // across 1-second mtime boundaries while updated binaries always produce a new fingerprint.
    uint64_t content_tag = static_cast<uint64_t>(st.st_mtime);
    if (bang == nullptr) {
        const int lfd = ::open(libpath, O_RDONLY | O_CLOEXEC);
        if (lfd >= 0) {
            uint8_t sample[4096]{};
            uint64_t h = 14695981039346656037ULL;
            const ssize_t head_n = ::pread(lfd, sample, sizeof(sample), 0);
            if (head_n > 0) {
                h = fnv1a_64(sample, static_cast<size_t>(head_n), h);
            }
            if (st.st_size > static_cast<off_t>(sizeof(sample))) {
                const ssize_t tail_n = ::pread(
                    lfd, sample, sizeof(sample), st.st_size - static_cast<off_t>(sizeof(sample)));
                if (tail_n > 0) {
                    h = fnv1a_64(sample, static_cast<size_t>(tail_n), h);
                }
            }
            ::close(lfd);
            content_tag = h;
        }
    }
    const uint64_t fp = compute_library_fingerprint(
        libpath,
        static_cast<uint64_t>(st.st_size),
        content_tag);

    if (base_addr == 0ULL || size_bytes == 0ULL) {
        (void)detail::discover_library_exec_range(libpath, base_addr, size_bytes);
    }
    if (base_addr == 0ULL || size_bytes == 0ULL) {
        return;
    }
    if (global_registry().is_library_registered(base_addr, base_addr + size_bytes, fp)) {
        return;
    }

    // Store .pcache strictly inside the app's own 0700 private directory captured at initialize().
    std::string cache_dir;
    const std::string app_private_dir = global_private_dir().get();
    if (!pcache_prepare(app_private_dir, cache_dir)) {
        global_registry().register_library(
            libpath, base_addr, base_addr + size_bytes, fp, {}, {});
        return;
    }

    const uid_t my_uid = ::geteuid();
    char path_buf[PATH_MAX]{};
    const uint64_t name_hash = fnv1a_64(
        reinterpret_cast<const uint8_t*>(libpath), std::strlen(libpath));
    const int pn = std::snprintf(
        path_buf,
        sizeof(path_buf),
        "%s/u%u_%016llx.pcache",
        cache_dir.c_str(),
        static_cast<unsigned>(my_uid),
        static_cast<unsigned long long>(name_hash));
    if (pn <= 0 || static_cast<size_t>(pn) >= sizeof(path_buf)) {
        global_registry().register_library(
            libpath, base_addr, base_addr + size_bytes, fp, {}, {});
        return;
    }
    const std::string cache_path(path_buf);

    std::vector<uint8_t> existing;
    bool file_exists = false;
    bool foreign_owned = false;
    (void)read_pcache_file_private(path_buf, existing, file_exists, foreign_owned);

    if (foreign_owned) {
        __android_log_print(
            ANDROID_LOG_WARN,
            "berberis",
            "QIV_PCACHE_FOREIGN_OWNER path=%s cache=%s",
            libpath,
            path_buf);
        global_registry().register_library(
            libpath, base_addr, base_addr + size_bytes, fp, {}, {});
        return;
    }

    std::vector<PcacheEntry> loaded;
    PcacheLoadStatus status = PcacheLoadStatus::Miss;
    if (file_exists) {
        status = validate_and_load_pcache(existing.data(), existing.size(), fp, loaded, size_bytes);
        if (status == PcacheLoadStatus::Hit) {
            global_registry().register_library(
                libpath, base_addr, base_addr + size_bytes, fp, loaded, cache_path);
            __android_log_print(
                ANDROID_LOG_INFO,
                "berberis",
                "QIV_PCACHE_HIT path=%s entries=%zu base=0x%llx size=0x%llx cache=%s",
                libpath,
                loaded.size(),
                static_cast<unsigned long long>(base_addr),
                static_cast<unsigned long long>(size_bytes),
                path_buf);
            return;
        }
        if (status == PcacheLoadStatus::Corrupt) {
            ::unlink(path_buf);
            __android_log_print(
                ANDROID_LOG_WARN,
                "berberis",
                "QIV_PCACHE_CORRUPT_RECOVERED path=%s cache=%s",
                libpath,
                path_buf);
        }
    }

    // Seed an empty valid v2 profile atomically BEFORE registering the library so no
    // concurrent thread promoting hot PCs can race and be overwritten back to 0 entries.
    PcacheFlushBatch seed_batch{};
    seed_batch.path = libpath;
    seed_batch.cache_path = cache_path;
    seed_batch.fingerprint = fp;
    seed_batch.flush_seq = 0ULL;
    const bool seeded = write_pcache_batch_serialized(seed_batch);
    global_registry().register_library(
        libpath, base_addr, base_addr + size_bytes, fp, {}, cache_path);
    if (seeded) {
        __android_log_print(
            ANDROID_LOG_INFO,
            "berberis",
            "QIV_PCACHE_POPULATED path=%s entries=0 base=0x%llx size=0x%llx cache=%s",
            libpath,
            static_cast<unsigned long long>(base_addr),
            static_cast<unsigned long long>(size_bytes),
            path_buf);
    }
}

[[nodiscard]] inline bool is_known_hot_pc(uint64_t pc) noexcept {
    return global_registry().is_known_hot_pc(pc);
}

// Emits QIV_PCACHE_WARM_PROMOTED strictly once per process when the first persisted hot PC
// actually promotes to Gear-2 HeavyOptimizeAndInstallRegion, preserving hot-path logd silence
// and thread-local errno.
inline void note_warm_promotion(uint64_t pc) noexcept {
    if (!global_registry().try_claim_warm_promotion_log()) {
        return;
    }
    const detail::ScopedErrno preserve_errno;
    __android_log_print(
        ANDROID_LOG_INFO,
        "berberis",
        "QIV_PCACHE_WARM_PROMOTED pc=0x%llx count=%llu",
        static_cast<unsigned long long>(pc),
        static_cast<unsigned long long>(global_registry().warm_promotion_count()));
}

inline void record_hot_pc(uint64_t pc) noexcept {
    const detail::ScopedErrno preserve_errno;
    PcacheFlushBatch batch{};
    (void)global_registry().record_hot_pc_for_flush(pc, &batch);
    if (!batch.cache_path.empty() && !batch.entries.empty()) {
        (void)write_pcache_batch_serialized(batch);
    }
}

#endif // __ANDROID__

} // namespace qiv::pcache
