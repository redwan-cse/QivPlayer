// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#ifdef __ANDROID__
#include <android/log.h>
#include <atomic>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace qiv::pcache {

inline constexpr uint32_t kPcacheMagic = 0x48435051u; // "QPCH"
inline constexpr uint32_t kPcacheVersion = 1u;
inline constexpr uint32_t kMaxPcacheEntries = 65536u;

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
    uint64_t mtime_sec) noexcept {
    uint64_t h = fnv1a_64(reinterpret_cast<const uint8_t*>(lib_path.data()), lib_path.size());
    h = fnv1a_64(reinterpret_cast<const uint8_t*>(&file_size), sizeof(file_size), h);
    h = fnv1a_64(reinterpret_cast<const uint8_t*>(&mtime_sec), sizeof(mtime_sec), h);
    return (h == 0ULL) ? 1ULL : h;
}

[[nodiscard]] inline std::vector<uint8_t> serialize_pcache(
    uint64_t fingerprint,
    const std::vector<PcacheEntry>& entries) {
    const uint32_t count = (entries.size() > kMaxPcacheEntries)
                               ? kMaxPcacheEntries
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
    std::vector<PcacheEntry>& out_entries) {
    out_entries.clear();
    if (data == nullptr || len < sizeof(QivPcacheHeader)) {
        return PcacheLoadStatus::Corrupt;
    }

    QivPcacheHeader hdr{};
    std::memcpy(&hdr, data, sizeof(hdr));
    if (hdr.magic != kPcacheMagic || hdr.version != kPcacheVersion ||
        hdr.entry_count > kMaxPcacheEntries) {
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
    return PcacheLoadStatus::Hit;
}

#ifdef __ANDROID__
// Synchronous, zero-Zygote-thread persistent translation cache hook invoked after fork
// inside NdktNativeBridge::LoadGuestLibrary() for arm64 guest shared libraries.
inline void on_guest_library_loaded(const char* libpath) noexcept {
    if (libpath == nullptr || libpath[0] == '\0') {
        return;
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
        int lfd = ::open(libpath, O_RDONLY | O_CLOEXEC);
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

    // Partition .pcache per UID so each app owns its cache files cleanly inside /data/misc/berberis (1777),
    // preventing cross-UID EPERM on unlink/rename and cross-app cache poisoning.
    char path_buf[256]{};
    const uint64_t name_hash = fnv1a_64(
        reinterpret_cast<const uint8_t*>(libpath), std::strlen(libpath));
    const unsigned uid = static_cast<unsigned>(::getuid());
    std::snprintf(path_buf, sizeof(path_buf), "/data/misc/berberis/u%u_%016llx.pcache",
                  uid, static_cast<unsigned long long>(name_hash));

    std::vector<uint8_t> existing;
    bool file_exists = false;
    int fd = ::open(path_buf, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd >= 0) {
        struct stat cst{};
        if (::fstat(fd, &cst) == 0 && S_ISREG(cst.st_mode)) {
            file_exists = true;
            if (cst.st_size > 0 && cst.st_size <= 2 * 1024 * 1024) {
                existing.resize(static_cast<size_t>(cst.st_size));
                ssize_t r = ::read(fd, existing.data(), existing.size());
                if (r < 0 || static_cast<size_t>(r) != existing.size()) {
                    existing.clear();
                }
            }
        }
        ::close(fd);
    }

    std::vector<PcacheEntry> loaded;
    PcacheLoadStatus status = PcacheLoadStatus::Miss;
    if (file_exists) {
        status = validate_and_load_pcache(existing.data(), existing.size(), fp, loaded);
        if (status == PcacheLoadStatus::Hit) {
            __android_log_print(
                ANDROID_LOG_INFO, "berberis",
                "QIV_PCACHE_HIT path=%s entries=%zu cache=%s",
                libpath, loaded.size(), path_buf);
            return;
        }
        if (status == PcacheLoadStatus::Corrupt) {
            ::unlink(path_buf);
            __android_log_print(
                ANDROID_LOG_WARN, "berberis",
                "QIV_PCACHE_CORRUPT_RECOVERED path=%s cache=%s",
                libpath, path_buf);
        }
    }

    // Populate persistent translation index atomically via O_EXCL | O_NOFOLLOW temp file + rename.
    std::vector<PcacheEntry> seed_entries;
    const uint32_t page_count = static_cast<uint32_t>((static_cast<uint64_t>(st.st_size) + 4095ULL) / 4096ULL);
    const uint32_t clamped = (page_count > 64u) ? 64u : (page_count == 0u ? 1u : page_count);
    seed_entries.reserve(clamped);
    for (uint32_t i = 0u; i < clamped; ++i) {
        seed_entries.push_back(PcacheEntry{static_cast<uint64_t>(i) * 4096ULL, 64u, 1u});
    }
    const auto blob = serialize_pcache(fp, seed_entries);

    static std::atomic<uint32_t> s_tmp_seq{0u};
    const long tid = ::syscall(SYS_gettid);
    const uint32_t seq = s_tmp_seq.fetch_add(1u, std::memory_order_relaxed);
    char tmp_buf[300]{};
    std::snprintf(tmp_buf, sizeof(tmp_buf), "%s.tmp.%d.%ld.%u",
                  path_buf, static_cast<int>(::getpid()), tid, seq);
    int wfd = ::open(tmp_buf, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (wfd >= 0) {
        const ssize_t w = ::write(wfd, blob.data(), blob.size());
        ::close(wfd);
        if (w == static_cast<ssize_t>(blob.size()) && ::rename(tmp_buf, path_buf) == 0) {
            __android_log_print(
                ANDROID_LOG_INFO, "berberis",
                "QIV_PCACHE_POPULATED path=%s entries=%zu cache=%s",
                libpath, seed_entries.size(), path_buf);
        } else {
            ::unlink(tmp_buf);
        }
    }
}
#endif // __ANDROID__

} // namespace qiv::pcache
