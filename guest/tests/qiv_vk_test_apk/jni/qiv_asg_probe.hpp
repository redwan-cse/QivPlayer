// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Self-contained /dev/qiv_asg wire probe helpers for Phase 7A.5 W1 two-uid ownership
// and ASG context quota hardware gates (compiles under Android NDK sdk_version: "current"
// as well as host C++23 unit tests for byte-exact wire validation).
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#ifdef __linux__
#include <chrono>
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#endif

namespace qiv::probe {

inline constexpr uint32_t kAsgMagic = 0x47534151u;
inline constexpr uint32_t kAsgVersion = 2u;
inline constexpr uint64_t kAsgSlotSize = 4ULL * 1024ULL * 1024ULL;
inline constexpr uint32_t kAsgToHostCap = 2u * 1024u * 1024u;
inline constexpr uint32_t kAsgFromHostCap = 1u * 1024u * 1024u;
inline constexpr uint32_t kAsgCtxStateActive = 1u;
inline constexpr uint32_t kAsgCtxStateError = 2u;
inline constexpr uint32_t kAsgFlagVulkanStream = 1u;

inline constexpr uint32_t kRingMagic = 0x51495652u;
inline constexpr uint32_t kRingVersion = 1u;

// renderControl_qiv opcodes (common/generated/gfx/enc/renderControl_qiv_opcodes.h)
inline constexpr uint32_t kOpRcOpenColorBuffer = 10010u;
inline constexpr uint32_t kOpRcUpdateColorBuffer = 10012u;
inline constexpr uint32_t kOpRcReadColorBuffer = 10013u;
inline constexpr uint32_t kOpRcPostColorBuffer = 10014u;
inline constexpr uint32_t kOpRcOpenColorBufferQiv = 10019u;

inline constexpr uint32_t kGlRgba = 0x1908u;
inline constexpr uint32_t kGlUnsignedByte = 0x1401u;

// Vulkan wire v3 constants (common/generated/vk/vk_qiv_opcodes.h)
inline constexpr uint32_t kVkWireProtocolVersion = 3u;
inline constexpr uint64_t kVkOpcodeTableHash = 0x4794DDA3AD649715ULL;
inline constexpr uint32_t kVkOpQueryHostCaps = 29000u;
inline constexpr uint32_t kVkOpBindAndroidColorBuffer = 29004u;
inline constexpr uint32_t kVkFormatR8G8B8A8Unorm = 37u;
inline constexpr uint32_t kVkImageUsageColorAttachment = 0x10u;

struct ProbeRingHeader {
    alignas(64) uint32_t magic;
    uint32_t version;
    uint32_t capacity;
    uint32_t mask;
    uint8_t pad0[48];

    alignas(64) uint32_t write_idx;
    uint8_t pad1[60];

    alignas(64) uint32_t read_idx;
    uint32_t host_sleeping;
    uint8_t pad2[56];
};
static_assert(sizeof(ProbeRingHeader) == 192u, "ProbeRingHeader must match QivRingHeader");
static_assert(offsetof(ProbeRingHeader, write_idx) == 64u, "write_idx offset mismatch");
static_assert(offsetof(ProbeRingHeader, read_idx) == 128u, "read_idx offset mismatch");

struct ProbeAsgContextHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t ctx_id;
    uint32_t state;
    uint32_t flags;
    uint32_t host_error;
    uint32_t to_host_offset;
    uint32_t to_host_size;
    uint32_t from_host_offset;
    uint32_t from_host_size;
    uint32_t guest_sleeping;
    uint32_t reserved0;
    uint64_t frames_presented;
    uint64_t last_color_buffer;
    uint8_t reserved[4096u - 64u];
};
static_assert(sizeof(ProbeAsgContextHeader) == 4096u, "ProbeAsgContextHeader size mismatch");

struct ProbeAsgCreateCtxIoctl {
    uint32_t flags;
    uint32_t ctx_id;
    uint64_t slot_size;
    uint64_t to_host_offset;
    uint64_t from_host_offset;
};
static_assert(sizeof(ProbeAsgCreateCtxIoctl) == 32u, "ProbeAsgCreateCtxIoctl size mismatch");

struct ProbeVkPacketHeader {
    uint32_t opcode;
    uint32_t packet_len;
    uint64_t sync_id;
};
static_assert(sizeof(ProbeVkPacketHeader) == 16u, "ProbeVkPacketHeader size mismatch");

struct ProbeVkReplyHeader {
    int32_t vk_result;
    uint32_t payload_bytes;
    uint64_t serial;
};
static_assert(sizeof(ProbeVkReplyHeader) == 16u, "ProbeVkReplyHeader size mismatch");

struct ProbeVkHandshakeReq {
    uint32_t wire_protocol_version;
    uint32_t reserved;
    uint64_t opcode_table_hash;
};
static_assert(sizeof(ProbeVkHandshakeReq) == 16u, "ProbeVkHandshakeReq size mismatch");

inline void append_u32(std::vector<uint8_t>& dst, uint32_t v) {
    const size_t pos = dst.size();
    dst.resize(pos + sizeof(v));
    std::memcpy(dst.data() + pos, &v, sizeof(v));
}

inline void append_u64(std::vector<uint8_t>& dst, uint64_t v) {
    const size_t pos = dst.size();
    dst.resize(pos + sizeof(v));
    std::memcpy(dst.data() + pos, &v, sizeof(v));
}

inline void append_bytes(std::vector<uint8_t>& dst, const void* src, size_t n) {
    const size_t pos = dst.size();
    dst.resize(pos + n);
    if (n > 0u) {
        std::memcpy(dst.data() + pos, src, n);
    }
}

[[nodiscard]] inline std::vector<uint8_t> build_rc_open_cb_pkt(uint32_t cb_id) {
    std::vector<uint8_t> pkt;
    pkt.reserve(12u);
    append_u32(pkt, kOpRcOpenColorBuffer);
    append_u32(pkt, 12u);
    append_u32(pkt, cb_id);
    return pkt;
}

[[nodiscard]] inline std::vector<uint8_t> build_rc_open_cb_qiv_pkt(
    uint32_t cb_id,
    const std::array<uint8_t, 16>& token) {
    std::vector<uint8_t> pkt;
    pkt.reserve(36u);
    append_u32(pkt, kOpRcOpenColorBufferQiv);
    append_u32(pkt, 36u);
    append_u32(pkt, cb_id);
    append_u32(pkt, 16u);
    append_bytes(pkt, token.data(), token.size());
    append_u32(pkt, 16u);
    return pkt;
}

[[nodiscard]] inline std::vector<uint8_t> build_rc_read_cb_pkt(
    uint32_t cb_id,
    uint32_t width,
    uint32_t height,
    uint32_t bytes) {
    std::vector<uint8_t> pkt;
    pkt.reserve(44u);
    append_u32(pkt, kOpRcReadColorBuffer);
    append_u32(pkt, 44u);
    append_u32(pkt, cb_id);
    append_u32(pkt, 0u);
    append_u32(pkt, 0u);
    append_u32(pkt, width);
    append_u32(pkt, height);
    append_u32(pkt, kGlRgba);
    append_u32(pkt, kGlUnsignedByte);
    append_u32(pkt, bytes);
    append_u32(pkt, bytes);
    return pkt;
}

[[nodiscard]] inline std::vector<uint8_t> build_rc_update_cb_pkt(
    uint32_t cb_id,
    uint32_t width,
    uint32_t height,
    const uint8_t* pixels,
    uint32_t bytes) {
    const uint32_t total_size = 44u + bytes;
    std::vector<uint8_t> pkt;
    pkt.reserve(total_size);
    append_u32(pkt, kOpRcUpdateColorBuffer);
    append_u32(pkt, total_size);
    append_u32(pkt, cb_id);
    append_u32(pkt, 0u);
    append_u32(pkt, 0u);
    append_u32(pkt, width);
    append_u32(pkt, height);
    append_u32(pkt, kGlRgba);
    append_u32(pkt, kGlUnsignedByte);
    append_u32(pkt, bytes);
    append_bytes(pkt, pixels, bytes);
    append_u32(pkt, bytes);
    return pkt;
}

[[nodiscard]] inline std::vector<uint8_t> build_rc_post_cb_pkt(uint32_t cb_id) {
    std::vector<uint8_t> pkt;
    pkt.reserve(12u);
    append_u32(pkt, kOpRcPostColorBuffer);
    append_u32(pkt, 12u);
    append_u32(pkt, cb_id);
    return pkt;
}

[[nodiscard]] inline std::vector<uint8_t> build_vk_handshake_pkt(uint64_t sync_id) {
    std::vector<uint8_t> pkt;
    pkt.reserve(32u);
    append_u32(pkt, kVkOpQueryHostCaps);
    append_u32(pkt, 32u);
    append_u64(pkt, sync_id);
    append_u32(pkt, kVkWireProtocolVersion);
    append_u32(pkt, 0u);
    append_u64(pkt, kVkOpcodeTableHash);
    return pkt;
}

[[nodiscard]] inline std::vector<uint8_t> build_vk_bind_cb_pkt(
    uint64_t sync_id,
    uint32_t cb_id,
    const std::array<uint8_t, 16>& token) {
    std::vector<uint8_t> pkt;
    pkt.reserve(48u);
    append_u32(pkt, kVkOpBindAndroidColorBuffer);
    append_u32(pkt, 48u);
    append_u64(pkt, sync_id);
    append_u32(pkt, cb_id);
    append_u32(pkt, kVkFormatR8G8B8A8Unorm);
    append_u32(pkt, kVkImageUsageColorAttachment);
    append_u32(pkt, 0u);
    append_bytes(pkt, token.data(), token.size());
    return pkt;
}

#ifdef __linux__

inline constexpr unsigned long kAsgIoctlCreateCtx =
    _IOWR('Q', 0x01, ProbeAsgCreateCtxIoctl);
inline constexpr unsigned long kAsgIoctlNotify = _IO('Q', 0x02);
inline constexpr unsigned long kAsgIoctlWait = _IOW('Q', 0x03, uint32_t);

class RawAsgRing {
public:
    bool attach(uint8_t* base, size_t total_bytes) noexcept {
        if (base == nullptr || total_bytes <= sizeof(ProbeRingHeader)) {
            return false;
        }
        auto* h = reinterpret_cast<ProbeRingHeader*>(base);
        if (h->magic != kRingMagic || h->version != kRingVersion ||
            h->capacity == 0u || (h->capacity & (h->capacity - 1u)) != 0u ||
            h->mask != (h->capacity - 1u) ||
            h->capacity > total_bytes - sizeof(ProbeRingHeader)) {
            return false;
        }
        hdr_ = h;
        data_ = base + sizeof(ProbeRingHeader);
        cap_ = h->capacity;
        mask_ = h->mask;
        return true;
    }

    size_t push(const uint8_t* src, size_t len) noexcept {
        if (hdr_ == nullptr || len == 0u) {
            return 0u;
        }
        const uint32_t w = __atomic_load_n(&hdr_->write_idx, __ATOMIC_RELAXED);
        const uint32_t r = __atomic_load_n(&hdr_->read_idx, __ATOMIC_ACQUIRE);
        const uint32_t used = w - r;
        if (used >= cap_) {
            return 0u;
        }
        const uint32_t free_bytes = cap_ - used;
        const uint32_t n = (len < free_bytes) ? static_cast<uint32_t>(len) : free_bytes;
        const uint32_t off = w & mask_;
        const uint32_t first = (n < (cap_ - off)) ? n : (cap_ - off);
        std::memcpy(data_ + off, src, first);
        if (first < n) {
            std::memcpy(data_, src + first, n - first);
        }
        __atomic_store_n(&hdr_->write_idx, w + n, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        return n;
    }

    size_t pop(uint8_t* dst, size_t len) noexcept {
        if (hdr_ == nullptr || len == 0u) {
            return 0u;
        }
        const uint32_t r = __atomic_load_n(&hdr_->read_idx, __ATOMIC_RELAXED);
        const uint32_t w = __atomic_load_n(&hdr_->write_idx, __ATOMIC_ACQUIRE);
        const uint32_t avail = w - r;
        if (avail == 0u || avail > cap_) {
            return 0u;
        }
        const uint32_t n = (len < avail) ? static_cast<uint32_t>(len) : avail;
        const uint32_t off = r & mask_;
        const uint32_t first = (n < (cap_ - off)) ? n : (cap_ - off);
        std::memcpy(dst, data_ + off, first);
        if (first < n) {
            std::memcpy(dst + first, data_, n - first);
        }
        __atomic_store_n(&hdr_->read_idx, r + n, __ATOMIC_RELEASE);
        return n;
    }

private:
    ProbeRingHeader* hdr_ = nullptr;
    uint8_t* data_ = nullptr;
    uint32_t cap_ = 0u;
    uint32_t mask_ = 0u;
};

class RawAsgChannel {
public:
    RawAsgChannel() = default;
    ~RawAsgChannel() { close(); }

    RawAsgChannel(const RawAsgChannel&) = delete;
    RawAsgChannel& operator=(const RawAsgChannel&) = delete;

    bool open(uint32_t flags, int& out_errno) noexcept {
        close();
        out_errno = 0;
        const int fd = ::open("/dev/qiv_asg", O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            out_errno = errno;
            return false;
        }
        ProbeAsgCreateCtxIoctl req{};
        req.flags = flags;
        if (::ioctl(fd, kAsgIoctlCreateCtx, &req) < 0) {
            out_errno = errno;
            (void)::close(fd);
            return false;
        }
        if (req.slot_size < kAsgSlotSize) {
            out_errno = EIO;
            (void)::close(fd);
            return false;
        }
        void* mem = ::mmap(nullptr, static_cast<size_t>(req.slot_size), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mem == MAP_FAILED) {
            out_errno = errno;
            (void)::close(fd);
            return false;
        }
        auto* base = static_cast<uint8_t*>(mem);
        auto* hdr = reinterpret_cast<ProbeAsgContextHeader*>(base);
        if (hdr->magic != kAsgMagic || hdr->version != kAsgVersion) {
            out_errno = EINVAL;
            (void)::munmap(mem, static_cast<size_t>(req.slot_size));
            (void)::close(fd);
            return false;
        }
        if (!to_host_.attach(base + req.to_host_offset, sizeof(ProbeRingHeader) + kAsgToHostCap) ||
            !from_host_.attach(base + req.from_host_offset, sizeof(ProbeRingHeader) + kAsgFromHostCap)) {
            out_errno = EINVAL;
            (void)::munmap(mem, static_cast<size_t>(req.slot_size));
            (void)::close(fd);
            return false;
        }
        fd_ = fd;
        mapped_ = mem;
        mapped_size_ = static_cast<size_t>(req.slot_size);
        hdr_ = hdr;
        return true;
    }

    void close() noexcept {
        hdr_ = nullptr;
        if (mapped_ != nullptr) {
            (void)::munmap(mapped_, mapped_size_);
            mapped_ = nullptr;
            mapped_size_ = 0u;
        }
        if (fd_ >= 0) {
            (void)::close(fd_);
            fd_ = -1;
        }
    }

    bool host_killed() const noexcept {
        if (hdr_ == nullptr) {
            return true;
        }
        const uint32_t state = __atomic_load_n(&hdr_->state, __ATOMIC_ACQUIRE);
        const uint32_t herr = __atomic_load_n(&hdr_->host_error, __ATOMIC_ACQUIRE);
        return state == kAsgCtxStateError && herr != 0u;
    }

    bool wait_for_host_killed(uint32_t timeout_ms = 1000u) const noexcept {
        const auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < dl) {
            if (host_killed()) {
                return true;
            }
            if (fd_ >= 0) {
                uint32_t slice = 5u;
                (void)::ioctl(fd_, kAsgIoctlWait, &slice);
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
        return host_killed();
    }

    bool send_all(const uint8_t* data, size_t len, uint32_t timeout_ms = 5000u) noexcept {
        const auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        size_t sent = 0u;
        while (sent < len) {
            const size_t n = to_host_.push(data + sent, len - sent);
            if (n > 0u) {
                sent += n;
                (void)::ioctl(fd_, kAsgIoctlNotify);
                continue;
            }
            if (host_killed() || std::chrono::steady_clock::now() >= dl) {
                return false;
            }
            (void)::ioctl(fd_, kAsgIoctlNotify);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    bool recv_all(uint8_t* dst, size_t len, uint32_t timeout_ms = 5000u) noexcept {
        const auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        size_t got = 0u;
        while (got < len) {
            const size_t n = from_host_.pop(dst + got, len - got);
            if (n > 0u) {
                got += n;
                continue;
            }
            // Drain-first check: host writes reply before marking host_error=1.
            if (host_killed()) {
                const size_t tail = from_host_.pop(dst + got, len - got);
                got += tail;
                if (got >= len) {
                    return true;
                }
                return false;
            }
            if (std::chrono::steady_clock::now() >= dl) {
                return false;
            }
            uint32_t slice = 10u;
            (void)::ioctl(fd_, kAsgIoctlWait, &slice);
        }
        return true;
    }

private:
    int fd_ = -1;
    void* mapped_ = nullptr;
    size_t mapped_size_ = 0u;
    ProbeAsgContextHeader* hdr_ = nullptr;
    RawAsgRing to_host_;
    RawAsgRing from_host_;
};

struct CrossUidProbeResult {
    bool transport_ok = false;
    int32_t old_open_rc = 0;
    int32_t zero_open_rc = 0;
    int32_t read_rc = 0;
    uint32_t read_nonzero_bytes = 0u;
    int32_t update_rc = 0;
    int32_t post_rc = 0;
    int32_t strike3_open_rc = 0;
    bool strike3_killed = false;
    int32_t vk_hs_rc = -1;
    int32_t vk_bind_rc = 0;
    bool vk_poisoned = false;
};

inline CrossUidProbeResult run_cross_uid_cb_probe(uint32_t target_cb) {
    CrossUidProbeResult res{};

    // Part 1: renderControl attacks over an ANGLE/renderControl ASG channel (flags = 0).
    {
        RawAsgChannel ch;
        int err = 0;
        if (!ch.open(0u, err)) {
            return res;
        }

        // 1. Legacy rcOpenColorBuffer(target_cb) -> expect -13 (strike 1)
        const auto p_old = build_rc_open_cb_pkt(target_cb);
        if (!ch.send_all(p_old.data(), p_old.size()) ||
            !ch.recv_all(reinterpret_cast<uint8_t*>(&res.old_open_rc), sizeof(res.old_open_rc))) {
            return res;
        }

        // 2. New rcOpenColorBufferQiv(target_cb, all-zero token) -> expect -13 (strike 2)
        const std::array<uint8_t, 16> zero_tok{};
        const auto p_zero = build_rc_open_cb_qiv_pkt(target_cb, zero_tok);
        if (!ch.send_all(p_zero.data(), p_zero.size()) ||
            !ch.recv_all(reinterpret_cast<uint8_t*>(&res.zero_open_rc), sizeof(res.zero_open_rc))) {
            return res;
        }

        // 3. rcReadColorBuffer(target_cb) without holding it -> expect -1 and 0 leaked pixel bytes
        constexpr uint32_t kRectW = 4u;
        constexpr uint32_t kRectH = 4u;
        constexpr uint32_t kRectBytes = kRectW * kRectH * 4u;
        const auto p_read = build_rc_read_cb_pkt(target_cb, kRectW, kRectH, kRectBytes);
        std::array<uint8_t, kRectBytes + sizeof(int32_t)> read_reply{};
        read_reply.fill(0xCCu);
        if (!ch.send_all(p_read.data(), p_read.size()) ||
            !ch.recv_all(read_reply.data(), read_reply.size())) {
            return res;
        }
        std::memcpy(&res.read_rc, read_reply.data() + kRectBytes, sizeof(res.read_rc));
        for (size_t i = 0u; i < kRectBytes; ++i) {
            if (read_reply[i] != 0u) {
                ++res.read_nonzero_bytes;
            }
        }

        // 4. rcUpdateColorBuffer(target_cb) with bright red pixels -> expect -1
        std::array<uint8_t, kRectBytes> red_pixels{};
        for (size_t i = 0u; i + 3u < red_pixels.size(); i += 4u) {
            red_pixels[i + 0u] = 0xFFu;
            red_pixels[i + 1u] = 0x00u;
            red_pixels[i + 2u] = 0x00u;
            red_pixels[i + 3u] = 0xFFu;
        }
        const auto p_upd = build_rc_update_cb_pkt(
            target_cb, kRectW, kRectH, red_pixels.data(), kRectBytes);
        if (!ch.send_all(p_upd.data(), p_upd.size()) ||
            !ch.recv_all(reinterpret_cast<uint8_t*>(&res.update_rc), sizeof(res.update_rc))) {
            return res;
        }

        // 5. rcPostColorBuffer(target_cb) -> expect -1
        const auto p_post = build_rc_post_cb_pkt(target_cb);
        if (!ch.send_all(p_post.data(), p_post.size()) ||
            !ch.recv_all(reinterpret_cast<uint8_t*>(&res.post_rc), sizeof(res.post_rc))) {
            return res;
        }

        // 6. Strike-3 rcOpenColorBufferQiv(target_cb, forged non-zero token) -> expect -13 + killed
        std::array<uint8_t, 16> forged_tok{};
        forged_tok.fill(0x5Au);
        const auto p_strike3 = build_rc_open_cb_qiv_pkt(target_cb, forged_tok);
        if (!ch.send_all(p_strike3.data(), p_strike3.size()) ||
            !ch.recv_all(reinterpret_cast<uint8_t*>(&res.strike3_open_rc), sizeof(res.strike3_open_rc))) {
            return res;
        }
        res.strike3_killed = ch.wait_for_host_killed(1000u);
    }

    // Part 2: Vulkan bind attack over a Vulkan ASG channel (flags = kAsgFlagVulkanStream).
    {
        RawAsgChannel vk_ch;
        int err = 0;
        if (!vk_ch.open(kAsgFlagVulkanStream, err)) {
            return res;
        }

        const auto p_hs = build_vk_handshake_pkt(1ULL);
        ProbeVkReplyHeader hs_reply{};
        if (!vk_ch.send_all(p_hs.data(), p_hs.size()) ||
            !vk_ch.recv_all(reinterpret_cast<uint8_t*>(&hs_reply), sizeof(hs_reply))) {
            return res;
        }
        res.vk_hs_rc = hs_reply.vk_result;
        if (hs_reply.payload_bytes > 0u) {
            std::vector<uint8_t> caps_payload(hs_reply.payload_bytes);
            if (!vk_ch.recv_all(caps_payload.data(), caps_payload.size())) {
                return res;
            }
        }

        const std::array<uint8_t, 16> zero_tok{};
        const auto p_bind = build_vk_bind_cb_pkt(2ULL, target_cb, zero_tok);
        ProbeVkReplyHeader bind_reply{};
        if (!vk_ch.send_all(p_bind.data(), p_bind.size()) ||
            !vk_ch.recv_all(reinterpret_cast<uint8_t*>(&bind_reply), sizeof(bind_reply))) {
            return res;
        }
        res.vk_bind_rc = bind_reply.vk_result;
        if (bind_reply.payload_bytes > 0u) {
            std::vector<uint8_t> bind_payload(bind_reply.payload_bytes);
            (void)vk_ch.recv_all(bind_payload.data(), bind_payload.size());
        }
        res.vk_poisoned = vk_ch.wait_for_host_killed(1000u);
    }

    res.transport_ok = true;
    return res;
}

#endif // __linux__

} // namespace qiv::probe
