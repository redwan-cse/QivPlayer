// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace qiv::gpu_worker {

inline constexpr uint32_t kGpuIpcMagic = 0x49504751u; // "QGPI"
inline constexpr uint32_t kGpuIpcVersion = 1u;

inline constexpr uint32_t kMaxControlPayloadBytes = 4096u;
inline constexpr uint32_t kMaxBlobKeyBytes = 1u * 1024u * 1024u;
inline constexpr uint32_t kMaxBlobValueBytes = 32u * 1024u * 1024u;
inline constexpr uint32_t kMaxBlobIpcPayloadBytes = 34u * 1024u * 1024u;
inline constexpr size_t kMaxBrokeredBlobNameLen = 96u;

enum class GpuIpcOpcode : uint32_t {
    HelloReq = 1u,
    HelloRsp = 2u,
    OpenCtxReq = 3u,
    OpenCtxRsp = 4u,
    CloseCtxReq = 5u,
    CloseCtxRsp = 6u,
    CtxIrq = 7u,
    SyncIrq = 8u,
    PresentRingInit = 9u,
    PresentRingInitAck = 10u,
    FrameReady = 11u,
    AuthorizeCbReq = 12u,
    CopyVideoToCbReq = 13u,
    CopyCbToVideoReq = 14u,
    VideoCopyRsp = 15u,
    EvictVideoHandle = 16u,
    BlobCacheGetReq = 17u,
    BlobCacheGetRsp = 18u,
    BlobCachePutReq = 19u,
    BlobCachePutRsp = 20u,
    BlobCacheLoadNamedReq = 21u,
    BlobCacheLoadNamedRsp = 22u,
    BlobCacheSaveNamedReq = 23u,
    BlobCacheSaveNamedRsp = 24u,
    QueryMemtrackReq = 25u,
    QueryMemtrackRsp = 26u,
    QueryTelemetryReq = 27u,
    QueryTelemetryRsp = 28u,
    SandboxSelfTestReq = 29u,
    SandboxSelfTestRsp = 30u,
    ShutdownReq = 31u,
    ShutdownRsp = 32u,
};

struct GpuIpcHeader {
    uint32_t magic = kGpuIpcMagic;
    uint32_t version = kGpuIpcVersion;
    uint32_t opcode = 0u;
    uint32_t payload_bytes = 0u;
    uint64_t req_id = 0ULL;
};
static_assert(sizeof(GpuIpcHeader) == 24u);
static_assert(std::is_trivially_copyable_v<GpuIpcHeader>);
static_assert(std::has_unique_object_representations_v<GpuIpcHeader>);

inline constexpr uint32_t kHelloFlagPostCrashFallback = 1u << 0;

struct HelloReqPayload {
    uint32_t adapter_luid_low = 0u;
    int32_t adapter_luid_high = 0;
    uint32_t enable_vulkan = 0u;
    uint32_t parent_pid = 0u;
    uint64_t shader_cache_max_bytes = 0ULL;
    uint32_t angle_sub_backend = 0u; // 0=Auto, 1=D3D11, 2=Vulkan
    uint32_t flags = 0u;             // kHelloFlagPostCrashFallback
};
static_assert(sizeof(HelloReqPayload) == 32u);
static_assert(std::has_unique_object_representations_v<HelloReqPayload>);

struct HelloRspPayload {
    uint32_t status = 0u;
    uint32_t vulkan_active = 0u;
    uint32_t guest_vk_api_version = 0u;
    uint32_t worker_pid = 0u;
    uint32_t adapter_luid_low = 0u;
    int32_t adapter_luid_high = 0;
    char renderer_name[256]{};
    uint32_t guest_gles_version = 0x30000u;
    uint32_t angle_vulkan_active = 0u;
    uint32_t parallel_shader_compile_active = 0u;
    uint32_t reserved0 = 0u;
};
static_assert(sizeof(HelloRspPayload) == 296u);
static_assert(std::has_unique_object_representations_v<HelloRspPayload>);

struct OpenCtxReqPayload {
    uint32_t ctx_id = 0u;
    uint32_t flags = 0u;
    uint32_t uid = 0u;
    uint32_t tgid = 0u;
    uint64_t remote_section_handle = 0ULL;
    uint64_t remote_wake_event = 0ULL;
};
static_assert(sizeof(OpenCtxReqPayload) == 32u);
static_assert(std::has_unique_object_representations_v<OpenCtxReqPayload>);

struct OpenCtxRspPayload {
    uint32_t ctx_id = 0u;
    uint32_t status_errno = 0u;
};
static_assert(sizeof(OpenCtxRspPayload) == 8u);
static_assert(std::has_unique_object_representations_v<OpenCtxRspPayload>);

struct CtxIdPayload {
    uint32_t ctx_id = 0u;
    uint32_t reserved0 = 0u;
};
static_assert(sizeof(CtxIdPayload) == 8u);
static_assert(std::has_unique_object_representations_v<CtxIdPayload>);

struct SyncIrqPayload {
    uint64_t sync_id = 0ULL;
};
static_assert(sizeof(SyncIrqPayload) == 8u);
static_assert(std::has_unique_object_representations_v<SyncIrqPayload>);

struct PresentRingInitPayload {
    uint32_t surface_gen = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t reserved0 = 0u;
    uint64_t worker_nt_handles[3]{};
};
static_assert(sizeof(PresentRingInitPayload) == 40u);
static_assert(std::has_unique_object_representations_v<PresentRingInitPayload>);

struct PresentRingInitAckPayload {
    uint32_t surface_gen = 0u;
    uint32_t status = 0u;
};
static_assert(sizeof(PresentRingInitAckPayload) == 8u);
static_assert(std::has_unique_object_representations_v<PresentRingInitAckPayload>);

struct FrameReadyPayload {
    uint32_t surface_gen = 0u;
    uint32_t slot_idx = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t y_inverted = 0u;
    uint32_t reserved0 = 0u;
    uint64_t frame_seq = 0ULL;
};
static_assert(sizeof(FrameReadyPayload) == 32u);
static_assert(std::has_unique_object_representations_v<FrameReadyPayload>);

struct AuthorizeCbReqPayload {
    uint32_t color_buffer_id = 0u;
    uint32_t reserved0 = 0u;
    uint8_t token[16]{};
};
static_assert(sizeof(AuthorizeCbReqPayload) == 24u);
static_assert(std::has_unique_object_representations_v<AuthorizeCbReqPayload>);

struct VideoCopyReqPayload {
    uint32_t color_buffer_id = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t reserved0 = 0u;
    uint8_t token[16]{};
    uint64_t remote_shared_handle = 0ULL;
};
static_assert(sizeof(VideoCopyReqPayload) == 40u);
static_assert(std::has_unique_object_representations_v<VideoCopyReqPayload>);

struct VideoCopyRspPayload {
    int32_t auth_result = 0;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t reserved0 = 0u;
};
static_assert(sizeof(VideoCopyRspPayload) == 16u);
static_assert(std::has_unique_object_representations_v<VideoCopyRspPayload>);

struct EvictVideoHandlePayload {
    uint64_t remote_shared_handle = 0ULL;
};
static_assert(sizeof(EvictVideoHandlePayload) == 8u);
static_assert(std::has_unique_object_representations_v<EvictVideoHandlePayload>);

struct QueryMemtrackReqPayload {
    uint32_t uid = 0u;
    uint32_t reserved0 = 0u;
};
static_assert(sizeof(QueryMemtrackReqPayload) == 8u);
static_assert(std::has_unique_object_representations_v<QueryMemtrackReqPayload>);

struct QueryMemtrackRspPayload {
    uint32_t ok = 0u;
    uint32_t reserved0 = 0u;
    uint64_t gl_bytes = 0ULL;
    uint64_t gfx_bytes = 0ULL;
};
static_assert(sizeof(QueryMemtrackRspPayload) == 24u);
static_assert(std::has_unique_object_representations_v<QueryMemtrackRspPayload>);

struct TelemetryRspPayload {
    uint64_t cpu_readbacks = 0ULL;
    uint64_t sw_lock_readbacks = 0ULL;
    uint64_t transcoded_textures = 0ULL;
    uint64_t transcoded_vram_saved = 0ULL;
    uint64_t shader_cache_hits = 0ULL;
    uint64_t shader_cache_puts = 0ULL;
    uint64_t shader_cache_bytes = 0ULL;
    uint64_t vk_submissions = 0ULL;
    uint32_t vk_active_sessions = 0u;
    uint32_t vk_live_handles = 0u;
    uint32_t vk_active_uid_devices = 0u;
    uint32_t active_contexts = 0u;
    uint32_t vk_pipeline_cache_loaded = 0u;
    uint32_t reserved0 = 0u;
    uint64_t async_pipeline_compiles = 0ULL;
};
static_assert(sizeof(TelemetryRspPayload) == 96u);
static_assert(std::has_unique_object_representations_v<TelemetryRspPayload>);

struct SandboxSelfTestRspPayload {
    uint32_t integrity_rid = 0u;
    uint32_t spawn_blocked = 0u;
    uint32_t fs_write_blocked = 0u;
    uint32_t parent_open_blocked = 0u;
    uint32_t gpu_init_ok = 0u;
    uint32_t reserved0 = 0u;
};
static_assert(sizeof(SandboxSelfTestRspPayload) == 24u);
static_assert(std::has_unique_object_representations_v<SandboxSelfTestRspPayload>);

[[nodiscard]] constexpr bool is_valid_gpu_ipc_opcode(uint32_t op) noexcept {
    return op >= static_cast<uint32_t>(GpuIpcOpcode::HelloReq) &&
           op <= static_cast<uint32_t>(GpuIpcOpcode::ShutdownRsp);
}

[[nodiscard]] constexpr bool is_blob_gpu_ipc_opcode(uint32_t op) noexcept {
    return op >= static_cast<uint32_t>(GpuIpcOpcode::BlobCacheGetReq) &&
           op <= static_cast<uint32_t>(GpuIpcOpcode::BlobCacheSaveNamedRsp);
}

[[nodiscard]] constexpr uint32_t max_payload_bytes_for_opcode(uint32_t op) noexcept {
    if (!is_valid_gpu_ipc_opcode(op)) {
        return 0u;
    }
    switch (static_cast<GpuIpcOpcode>(op)) {
        case GpuIpcOpcode::BlobCacheGetReq:
            return 8u + kMaxBlobKeyBytes;
        case GpuIpcOpcode::BlobCacheGetRsp:
            return 4u + kMaxBlobValueBytes;
        case GpuIpcOpcode::BlobCachePutReq:
        case GpuIpcOpcode::BlobCacheSaveNamedReq:
            return kMaxBlobIpcPayloadBytes;
        case GpuIpcOpcode::BlobCacheLoadNamedRsp:
            return kMaxBlobValueBytes;
        case GpuIpcOpcode::BlobCachePutRsp:
        case GpuIpcOpcode::BlobCacheLoadNamedReq:
        case GpuIpcOpcode::BlobCacheSaveNamedRsp:
        default:
            return kMaxControlPayloadBytes;
    }
}

[[nodiscard]] constexpr bool validate_gpu_ipc_header(const GpuIpcHeader& hdr) noexcept {
    if (hdr.magic != kGpuIpcMagic || hdr.version != kGpuIpcVersion) {
        return false;
    }
    if (!is_valid_gpu_ipc_opcode(hdr.opcode)) {
        return false;
    }
    return hdr.payload_bytes <= max_payload_bytes_for_opcode(hdr.opcode);
}

[[nodiscard]] inline bool validate_gpu_ipc_frame(
    std::span<const uint8_t> frame,
    GpuIpcHeader& out_hdr,
    std::span<const uint8_t>& out_body) noexcept {
    if (frame.size() < sizeof(GpuIpcHeader)) {
        return false;
    }
    std::memcpy(&out_hdr, frame.data(), sizeof(out_hdr));
    if (!validate_gpu_ipc_header(out_hdr)) {
        return false;
    }
    const size_t body_avail = frame.size() - sizeof(GpuIpcHeader);
    if (body_avail != static_cast<size_t>(out_hdr.payload_bytes)) {
        return false;
    }
    out_body = frame.subspan(sizeof(GpuIpcHeader), static_cast<size_t>(out_hdr.payload_bytes));
    return true;
}

[[nodiscard]] inline std::vector<uint8_t> encode_gpu_ipc_message(
    GpuIpcOpcode opcode,
    uint64_t req_id,
    std::span<const std::byte> body) {
    if (body.size() > max_payload_bytes_for_opcode(static_cast<uint32_t>(opcode))) {
        return {};
    }
    GpuIpcHeader hdr{};
    hdr.magic = kGpuIpcMagic;
    hdr.version = kGpuIpcVersion;
    hdr.opcode = static_cast<uint32_t>(opcode);
    hdr.payload_bytes = static_cast<uint32_t>(body.size());
    hdr.req_id = req_id;

    std::vector<uint8_t> out(sizeof(GpuIpcHeader) + body.size());
    std::memcpy(out.data(), &hdr, sizeof(hdr));
    if (!body.empty()) {
        std::memcpy(out.data() + sizeof(hdr), body.data(), body.size());
    }
    return out;
}

template <typename Pod>
[[nodiscard]] inline bool decode_gpu_ipc_pod(std::span<const uint8_t> body, Pod& out) noexcept {
    static_assert(std::is_trivially_copyable_v<Pod>);
    static_assert(std::has_unique_object_representations_v<Pod>);
    if (body.size() != sizeof(Pod)) {
        return false;
    }
    std::memcpy(&out, body.data(), sizeof(Pod));
    return true;
}

// Strict filename allowlist preventing path traversal and Windows reserved device names
// from a compromised GPU worker.
[[nodiscard]] constexpr bool is_safe_brokered_blob_name_portable(std::string_view name) noexcept {
    if (name.empty() || name.size() > kMaxBrokeredBlobNameLen) {
        return false;
    }
    if (name.front() == '.' || name.back() == '.') {
        return false;
    }
    char prev = '\0';
    for (const char ch : name) {
        const bool is_alpha = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
        const bool is_digit = (ch >= '0' && ch <= '9');
        const bool is_punct = (ch == '_' || ch == '-' || ch == '.');
        if (!is_alpha && !is_digit && !is_punct) {
            return false;
        }
        if (ch == '.' && prev == '.') {
            return false;
        }
        prev = ch;
    }

    // Reject Windows reserved device basenames (CON, PRN, AUX, NUL, COM1-9, LPT1-9),
    // case-insensitively, whether bare or with an extension (e.g. "con.bin").
    const size_t dot = name.find('.');
    const std::string_view stem = (dot == std::string_view::npos) ? name : name.substr(0u, dot);
    auto ascii_upper = [](char c) constexpr noexcept -> char {
        return (c >= 'a' && c <= 'z') ? static_cast<char>(c - ('a' - 'A')) : c;
    };
    auto stem_eq3 = [&](char a, char b, char c) constexpr noexcept -> bool {
        return stem.size() == 3u &&
               ascii_upper(stem[0]) == a &&
               ascii_upper(stem[1]) == b &&
               ascii_upper(stem[2]) == c;
    };
    if (stem_eq3('C', 'O', 'N') || stem_eq3('P', 'R', 'N') ||
        stem_eq3('A', 'U', 'X') || stem_eq3('N', 'U', 'L')) {
        return false;
    }
    if (stem.size() == 4u && stem[3] >= '1' && stem[3] <= '9') {
        const bool is_com = ascii_upper(stem[0]) == 'C' && ascii_upper(stem[1]) == 'O' && ascii_upper(stem[2]) == 'M';
        const bool is_lpt = ascii_upper(stem[0]) == 'L' && ascii_upper(stem[1]) == 'P' && ascii_upper(stem[2]) == 'T';
        if (is_com || is_lpt) {
            return false;
        }
    }
    return true;
}

// Clamps untrusted VideoCopyRspPayload::auth_result wire values to valid ColorBufferAuthResult
// discriminants (0 = Ok, -2 = NotFound, -13 = AccessDenied; any other value -> -2 = NotFound).
[[nodiscard]] constexpr int32_t decode_valid_color_buffer_auth_result(int32_t raw) noexcept {
    return (raw == 0 || raw == -2 || raw == -13) ? raw : -2;
}

[[nodiscard]] inline std::vector<uint8_t> encode_blob_kv_payload(
    std::span<const uint8_t> key,
    std::span<const uint8_t> val) {
    if (key.empty() || key.size() > kMaxBlobKeyBytes || val.size() > kMaxBlobValueBytes) {
        return {};
    }
    const uint32_t klen = static_cast<uint32_t>(key.size());
    const uint32_t vlen = static_cast<uint32_t>(val.size());
    std::vector<uint8_t> out(8u + key.size() + val.size());
    std::memcpy(out.data() + 0u, &klen, 4u);
    std::memcpy(out.data() + 4u, &vlen, 4u);
    std::memcpy(out.data() + 8u, key.data(), key.size());
    if (!val.empty()) {
        std::memcpy(out.data() + 8u + key.size(), val.data(), val.size());
    }
    return out;
}

[[nodiscard]] inline bool decode_blob_kv_payload(
    std::span<const uint8_t> body,
    std::span<const uint8_t>& out_key,
    std::span<const uint8_t>& out_val) noexcept {
    if (body.size() < 8u) {
        return false;
    }
    uint32_t klen = 0u;
    uint32_t vlen = 0u;
    std::memcpy(&klen, body.data() + 0u, 4u);
    std::memcpy(&vlen, body.data() + 4u, 4u);
    if (klen == 0u || klen > kMaxBlobKeyBytes || vlen > kMaxBlobValueBytes) {
        return false;
    }
    const size_t avail = body.size() - 8u;
    if (static_cast<size_t>(klen) > avail || static_cast<size_t>(vlen) != avail - static_cast<size_t>(klen)) {
        return false;
    }
    out_key = body.subspan(8u, klen);
    out_val = body.subspan(8u + klen, vlen);
    return true;
}

[[nodiscard]] inline std::vector<uint8_t> encode_named_blob_payload(
    std::string_view name,
    uint32_t max_bytes,
    std::span<const uint8_t> data) {
    if (!is_safe_brokered_blob_name_portable(name) || data.size() > kMaxBlobValueBytes) {
        return {};
    }
    const uint32_t nlen = static_cast<uint32_t>(name.size());
    const uint32_t dlen = static_cast<uint32_t>(data.size());
    std::vector<uint8_t> out(12u + name.size() + data.size());
    std::memcpy(out.data() + 0u, &nlen, 4u);
    std::memcpy(out.data() + 4u, &max_bytes, 4u);
    std::memcpy(out.data() + 8u, &dlen, 4u);
    std::memcpy(out.data() + 12u, name.data(), name.size());
    if (!data.empty()) {
        std::memcpy(out.data() + 12u + name.size(), data.data(), data.size());
    }
    return out;
}

[[nodiscard]] inline bool decode_named_blob_payload(
    std::span<const uint8_t> body,
    std::string_view& out_name,
    uint32_t& out_max_bytes,
    std::span<const uint8_t>& out_data) noexcept {
    if (body.size() < 12u) {
        return false;
    }
    uint32_t nlen = 0u;
    uint32_t max_b = 0u;
    uint32_t dlen = 0u;
    std::memcpy(&nlen, body.data() + 0u, 4u);
    std::memcpy(&max_b, body.data() + 4u, 4u);
    std::memcpy(&dlen, body.data() + 8u, 4u);
    if (nlen == 0u || nlen > kMaxBrokeredBlobNameLen || dlen > kMaxBlobValueBytes) {
        return false;
    }
    const size_t avail = body.size() - 12u;
    if (static_cast<size_t>(nlen) > avail || static_cast<size_t>(dlen) != avail - static_cast<size_t>(nlen)) {
        return false;
    }
    const std::string_view name(reinterpret_cast<const char*>(body.data() + 12u), nlen);
    if (!is_safe_brokered_blob_name_portable(name)) {
        return false;
    }
    out_name = name;
    out_max_bytes = max_b;
    out_data = body.subspan(12u + nlen, dlen);
    return true;
}

} // namespace qiv::gpu_worker
