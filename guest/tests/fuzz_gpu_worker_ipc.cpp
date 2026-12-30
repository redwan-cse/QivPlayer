// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <qiv/gfx/gpu_worker_ipc_wire.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    using namespace qiv::gpu_worker;

    if (size > 0u) {
        const std::string_view candidate_name(
            reinterpret_cast<const char*>(data),
            size < 128u ? size : 128u);
        (void)is_safe_brokered_blob_name_portable(candidate_name);
    }

    GpuIpcHeader hdr{};
    std::span<const uint8_t> body{};
    if (!validate_gpu_ipc_frame(std::span<const uint8_t>(data, size), hdr, body)) {
        return 0;
    }

    switch (static_cast<GpuIpcOpcode>(hdr.opcode)) {
        case GpuIpcOpcode::HelloReq: {
            HelloReqPayload p{};
            (void)decode_gpu_ipc_pod(body, p);
            break;
        }
        case GpuIpcOpcode::HelloRsp: {
            HelloRspPayload p{};
            (void)decode_gpu_ipc_pod(body, p);
            break;
        }
        case GpuIpcOpcode::OpenCtxReq: {
            OpenCtxReqPayload p{};
            (void)decode_gpu_ipc_pod(body, p);
            break;
        }
        case GpuIpcOpcode::OpenCtxRsp: {
            OpenCtxRspPayload p{};
            (void)decode_gpu_ipc_pod(body, p);
            break;
        }
        case GpuIpcOpcode::CloseCtxReq:
        case GpuIpcOpcode::CloseCtxRsp:
        case GpuIpcOpcode::CtxIrq: {
            CtxIdPayload p{};
            (void)decode_gpu_ipc_pod(body, p);
            break;
        }
        case GpuIpcOpcode::SyncIrq: {
            SyncIrqPayload p{};
            (void)decode_gpu_ipc_pod(body, p);
            break;
        }
        case GpuIpcOpcode::PresentRingInit: {
            PresentRingInitPayload p{};
            (void)decode_gpu_ipc_pod(body, p);
            break;
        }
        case GpuIpcOpcode::FrameReady: {
            FrameReadyPayload p{};
            (void)decode_gpu_ipc_pod(body, p);
            break;
        }
        case GpuIpcOpcode::AuthorizeCbReq: {
            AuthorizeCbReqPayload p{};
            (void)decode_gpu_ipc_pod(body, p);
            break;
        }
        case GpuIpcOpcode::CopyVideoToCbReq:
        case GpuIpcOpcode::CopyCbToVideoReq: {
            VideoCopyReqPayload p{};
            (void)decode_gpu_ipc_pod(body, p);
            break;
        }
        case GpuIpcOpcode::VideoCopyRsp: {
            VideoCopyRspPayload p{};
            (void)decode_gpu_ipc_pod(body, p);
            break;
        }
        case GpuIpcOpcode::EvictVideoHandle: {
            EvictVideoHandlePayload p{};
            (void)decode_gpu_ipc_pod(body, p);
            break;
        }
        case GpuIpcOpcode::BlobCacheGetReq:
        case GpuIpcOpcode::BlobCachePutReq: {
            std::span<const uint8_t> k{};
            std::span<const uint8_t> v{};
            (void)decode_blob_kv_payload(body, k, v);
            break;
        }
        case GpuIpcOpcode::BlobCacheLoadNamedReq:
        case GpuIpcOpcode::BlobCacheSaveNamedReq: {
            std::string_view name{};
            std::span<const uint8_t> blob{};
            uint32_t max_bytes = 0u;
            (void)decode_named_blob_payload(body, name, max_bytes, blob);
            break;
        }
        case GpuIpcOpcode::QueryMemtrackReq: {
            QueryMemtrackReqPayload p{};
            (void)decode_gpu_ipc_pod(body, p);
            break;
        }
        case GpuIpcOpcode::QueryMemtrackRsp: {
            QueryMemtrackRspPayload p{};
            (void)decode_gpu_ipc_pod(body, p);
            break;
        }
        case GpuIpcOpcode::QueryTelemetryRsp: {
            TelemetryRspPayload p{};
            (void)decode_gpu_ipc_pod(body, p);
            break;
        }
        default:
            break;
    }
    return 0;
}
