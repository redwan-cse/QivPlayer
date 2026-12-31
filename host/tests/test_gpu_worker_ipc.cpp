// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_asg_abi.h>
#include <qiv/abi/qiv_ring.h>
#include <qiv/gfx/gpu_worker_ipc_wire.hpp>
#include <qiv/gfx/ring_io_stream.hpp>
#include "gfx/angle_backend.hpp"
#include "gfx/shader_disk_cache.hpp"
#include "gfx/video_cb_importer.hpp"
#include "gpu_worker/gpu_worker_ipc.hpp"
#include "renderControl_qiv_opcodes.h"

#include <d3d11.h>
#include <wrl/client.h>
#include <optional>

#include <Windows.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <thread>
#include <vector>

TEST_CASE("GpuWorkerIpc wire framing validates headers, bounds, and rejects malformed payloads", "[gpu_worker][ipc]") {
    using namespace qiv::gpu_worker;

    // 1. Valid OpenCtxReq round-trip.
    OpenCtxReqPayload req{};
    req.ctx_id = 7u;
    req.flags = 1u;
    req.uid = 10123u;
    req.tgid = 4567u;
    req.remote_section_handle = 0x1234ULL;
    req.remote_wake_event = 0x5678ULL;

    const auto framed = encode_gpu_ipc_message(
        GpuIpcOpcode::OpenCtxReq,
        99ULL,
        std::as_bytes(std::span<const OpenCtxReqPayload, 1>(&req, 1)));
    REQUIRE(framed.size() == sizeof(GpuIpcHeader) + sizeof(OpenCtxReqPayload));

    GpuIpcHeader hdr{};
    std::span<const uint8_t> body{};
    REQUIRE(validate_gpu_ipc_frame(framed, hdr, body));
    REQUIRE(hdr.magic == kGpuIpcMagic);
    REQUIRE(hdr.version == kGpuIpcVersion);
    REQUIRE(hdr.opcode == static_cast<uint32_t>(GpuIpcOpcode::OpenCtxReq));
    REQUIRE(hdr.req_id == 99ULL);
    REQUIRE(hdr.payload_bytes == sizeof(OpenCtxReqPayload));

    OpenCtxReqPayload decoded{};
    REQUIRE(decode_gpu_ipc_pod(body, decoded));
    REQUIRE(decoded.ctx_id == 7u);
    REQUIRE(decoded.flags == 1u);
    REQUIRE(decoded.uid == 10123u);
    REQUIRE(decoded.tgid == 4567u);
    REQUIRE(decoded.remote_section_handle == 0x1234ULL);
    REQUIRE(decoded.remote_wake_event == 0x5678ULL);

    // 2. Reject bad magic, bad version, unknown opcode, truncated payload, and oversized control payload.
    {
        auto bad_magic = framed;
        bad_magic[0] ^= 0xFFu;
        REQUIRE_FALSE(validate_gpu_ipc_frame(bad_magic, hdr, body));
    }
    {
        auto bad_ver = framed;
        GpuIpcHeader h{};
        std::memcpy(&h, bad_ver.data(), sizeof(h));
        h.version = 99u;
        std::memcpy(bad_ver.data(), &h, sizeof(h));
        REQUIRE_FALSE(validate_gpu_ipc_frame(bad_ver, hdr, body));
    }
    {
        auto bad_op = framed;
        GpuIpcHeader h{};
        std::memcpy(&h, bad_op.data(), sizeof(h));
        h.opcode = 0xFFFFu;
        std::memcpy(bad_op.data(), &h, sizeof(h));
        REQUIRE_FALSE(validate_gpu_ipc_frame(bad_op, hdr, body));
    }
    {
        auto trunc = std::span<const uint8_t>(framed.data(), framed.size() - 1u);
        REQUIRE_FALSE(validate_gpu_ipc_frame(trunc, hdr, body));
    }
    {
        // Control opcode OpenCtxReq must not exceed kMaxControlPayloadBytes.
        GpuIpcHeader huge{};
        huge.magic = kGpuIpcMagic;
        huge.version = kGpuIpcVersion;
        huge.opcode = static_cast<uint32_t>(GpuIpcOpcode::OpenCtxReq);
        huge.payload_bytes = kMaxControlPayloadBytes + 1u;
        REQUIRE_FALSE(validate_gpu_ipc_header(huge));
    }
    {
        // Blob opcode must reject > kMaxBlobIpcPayloadBytes (34 MiB).
        GpuIpcHeader huge_blob{};
        huge_blob.magic = kGpuIpcMagic;
        huge_blob.version = kGpuIpcVersion;
        huge_blob.opcode = static_cast<uint32_t>(GpuIpcOpcode::BlobCachePutReq);
        huge_blob.payload_bytes = kMaxBlobIpcPayloadBytes + 1u;
        REQUIRE_FALSE(validate_gpu_ipc_header(huge_blob));
    }
    {
        // Tight per-opcode payload caps (Minor #1): small blob requests/responses stay <= 4 KiB
        // and key/value-only opcodes are bounded to their exact wire envelope.
        REQUIRE(max_payload_bytes_for_opcode(static_cast<uint32_t>(GpuIpcOpcode::BlobCacheGetReq)) ==
                8u + kMaxBlobKeyBytes);
        REQUIRE(max_payload_bytes_for_opcode(static_cast<uint32_t>(GpuIpcOpcode::BlobCacheGetRsp)) ==
                4u + kMaxBlobValueBytes);
        REQUIRE(max_payload_bytes_for_opcode(static_cast<uint32_t>(GpuIpcOpcode::BlobCachePutReq)) ==
                kMaxBlobIpcPayloadBytes);
        REQUIRE(max_payload_bytes_for_opcode(static_cast<uint32_t>(GpuIpcOpcode::BlobCachePutRsp)) ==
                kMaxControlPayloadBytes);
        REQUIRE(max_payload_bytes_for_opcode(static_cast<uint32_t>(GpuIpcOpcode::BlobCacheLoadNamedReq)) ==
                kMaxControlPayloadBytes);
        REQUIRE(max_payload_bytes_for_opcode(static_cast<uint32_t>(GpuIpcOpcode::BlobCacheLoadNamedRsp)) ==
                kMaxBlobValueBytes);
        REQUIRE(max_payload_bytes_for_opcode(static_cast<uint32_t>(GpuIpcOpcode::BlobCacheSaveNamedReq)) ==
                kMaxBlobIpcPayloadBytes);
        REQUIRE(max_payload_bytes_for_opcode(static_cast<uint32_t>(GpuIpcOpcode::BlobCacheSaveNamedRsp)) ==
                kMaxControlPayloadBytes);

        GpuIpcHeader oversized_put_rsp{};
        oversized_put_rsp.magic = kGpuIpcMagic;
        oversized_put_rsp.version = kGpuIpcVersion;
        oversized_put_rsp.opcode = static_cast<uint32_t>(GpuIpcOpcode::BlobCachePutRsp);
        oversized_put_rsp.payload_bytes = kMaxControlPayloadBytes + 1u;
        REQUIRE_FALSE(validate_gpu_ipc_header(oversized_put_rsp));
    }
    {
        // Phase 7B.6B HelloReqPayload (32B), HelloRspPayload (296B), and TelemetryRspPayload (96B)
        // round-trip GLES capability, ANGLE sub-backend, parallel shader compile, and async pipeline counts.
        static_assert(sizeof(HelloReqPayload) == 32u);
        static_assert(sizeof(HelloRspPayload) == 296u);
        static_assert(sizeof(TelemetryRspPayload) == 96u);

        HelloReqPayload hreq{};
        hreq.adapter_luid_low = 0x1122u;
        hreq.adapter_luid_high = 3;
        hreq.enable_vulkan = 1u;
        hreq.parent_pid = 4242u;
        hreq.shader_cache_max_bytes = 256ULL << 20;
        hreq.angle_sub_backend = 2u;
        hreq.flags = kHelloFlagPostCrashFallback;
        const auto hreq_framed = encode_gpu_ipc_message(
            GpuIpcOpcode::HelloReq, 100ULL,
            std::as_bytes(std::span<const HelloReqPayload, 1>(&hreq, 1)));
        REQUIRE(validate_gpu_ipc_frame(hreq_framed, hdr, body));
        HelloReqPayload hreq_dec{};
        REQUIRE(decode_gpu_ipc_pod(body, hreq_dec));
        REQUIRE(hreq_dec.angle_sub_backend == 2u);
        REQUIRE(hreq_dec.flags == kHelloFlagPostCrashFallback);

        HelloRspPayload hrsp{};
        hrsp.status = 0u;
        hrsp.vulkan_active = 1u;
        hrsp.guest_vk_api_version = (1u << 22) | (3u << 12);
        hrsp.guest_gles_version = 0x30002u;
        hrsp.angle_vulkan_active = 1u;
        hrsp.parallel_shader_compile_active = 1u;
        const auto hrsp_framed = encode_gpu_ipc_message(
            GpuIpcOpcode::HelloRsp, 100ULL,
            std::as_bytes(std::span<const HelloRspPayload, 1>(&hrsp, 1)));
        REQUIRE(validate_gpu_ipc_frame(hrsp_framed, hdr, body));
        HelloRspPayload hrsp_dec{};
        REQUIRE(decode_gpu_ipc_pod(body, hrsp_dec));
        REQUIRE(hrsp_dec.guest_gles_version == 0x30002u);
        REQUIRE(hrsp_dec.angle_vulkan_active == 1u);
        REQUIRE(hrsp_dec.parallel_shader_compile_active == 1u);

        TelemetryRspPayload tel{};
        tel.vk_pipeline_cache_loaded = 1u;
        tel.async_pipeline_compiles = 77ULL;
        const auto tel_framed = encode_gpu_ipc_message(
            GpuIpcOpcode::QueryTelemetryRsp,
            101ULL,
            std::as_bytes(std::span<const TelemetryRspPayload, 1>(&tel, 1)));
        REQUIRE(validate_gpu_ipc_frame(tel_framed, hdr, body));
        TelemetryRspPayload tel_dec{};
        REQUIRE(decode_gpu_ipc_pod(body, tel_dec));
        REQUIRE(tel_dec.vk_pipeline_cache_loaded == 1u);
        REQUIRE(tel_dec.async_pipeline_compiles == 77ULL);
    }
}

TEST_CASE("Brokered ShaderDiskCache sanitizes named blobs and blocks path traversal", "[gpu_worker][ipc]") {
    REQUIRE(qiv::gfx::is_safe_brokered_blob_name("vk_pcache_sys.bin"));
    REQUIRE(qiv::gfx::is_safe_brokered_blob_name("vk_pcache_uid_10123.bin"));
    REQUIRE_FALSE(qiv::gfx::is_safe_brokered_blob_name(""));
    REQUIRE_FALSE(qiv::gfx::is_safe_brokered_blob_name("."));
    REQUIRE_FALSE(qiv::gfx::is_safe_brokered_blob_name(".."));
    REQUIRE_FALSE(qiv::gfx::is_safe_brokered_blob_name("../escape.bin"));
    REQUIRE_FALSE(qiv::gfx::is_safe_brokered_blob_name("sub\\escape.bin"));
    // Reject Windows reserved device names (case-insensitive, with or without extension) and trailing dot.
    REQUIRE_FALSE(qiv::gfx::is_safe_brokered_blob_name("CON"));
    REQUIRE_FALSE(qiv::gfx::is_safe_brokered_blob_name("con.bin"));
    REQUIRE_FALSE(qiv::gfx::is_safe_brokered_blob_name("PRN.txt"));
    REQUIRE_FALSE(qiv::gfx::is_safe_brokered_blob_name("aux"));
    REQUIRE_FALSE(qiv::gfx::is_safe_brokered_blob_name("NUL.bin"));
    REQUIRE_FALSE(qiv::gfx::is_safe_brokered_blob_name("COM1"));
    REQUIRE_FALSE(qiv::gfx::is_safe_brokered_blob_name("com9.bin"));
    REQUIRE_FALSE(qiv::gfx::is_safe_brokered_blob_name("LPT1"));
    REQUIRE_FALSE(qiv::gfx::is_safe_brokered_blob_name("lpt9.dat"));
    REQUIRE_FALSE(qiv::gfx::is_safe_brokered_blob_name("trailing_dot."));
    // Valid lookalikes remain allowed.
    REQUIRE(qiv::gfx::is_safe_brokered_blob_name("console.bin"));
    REQUIRE(qiv::gfx::is_safe_brokered_blob_name("com10.bin"));

    // Enum bounds validation on VideoCopyRspPayload::auth_result (no UB cast on hostile worker reply).
    REQUIRE(qiv::gpu_worker::decode_valid_color_buffer_auth_result(0) == 0);
    REQUIRE(qiv::gpu_worker::decode_valid_color_buffer_auth_result(-2) == -2);
    REQUIRE(qiv::gpu_worker::decode_valid_color_buffer_auth_result(-13) == -13);
    REQUIRE(qiv::gpu_worker::decode_valid_color_buffer_auth_result(1) == -2);
    REQUIRE(qiv::gpu_worker::decode_valid_color_buffer_auth_result(255) == -2);
    REQUIRE(qiv::gpu_worker::decode_valid_color_buffer_auth_result(-999) == -2);
    REQUIRE_FALSE(qiv::gfx::is_safe_brokered_blob_name("sub/escape.bin"));
    REQUIRE_FALSE(qiv::gfx::is_safe_brokered_blob_name("C:evil.bin"));
    REQUIRE_FALSE(qiv::gfx::is_safe_brokered_blob_name(".hidden"));
    REQUIRE_FALSE(qiv::gfx::is_safe_brokered_blob_name(std::string(97u, 'a')));

    const auto tmp_dir = std::filesystem::temp_directory_path() /
                         ("qiv_7b6a_cache_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);

    qiv::gfx::ShaderDiskCache disk_cache(tmp_dir, 1024ULL * 1024ULL);
    qiv::gfx::IBlobCacheStore& store = disk_cache;

    const std::vector<uint8_t> payload{0xDEu, 0xADu, 0xBEu, 0xEFu, 0x01u, 0x02u};
    REQUIRE(store.save_named_blob("vk_pcache_uid_10123.bin", payload));
    const auto loaded = store.load_named_blob("vk_pcache_uid_10123.bin", 4096u);
    REQUIRE(loaded == payload);

    // Traversal names must fail closed without creating files outside cache_dir.
    REQUIRE_FALSE(store.save_named_blob("..\\outside.bin", payload));
    REQUIRE(store.load_named_blob("..\\outside.bin", 4096u).empty());

    std::filesystem::remove_all(tmp_dir, ec);
}

TEST_CASE("Private GPU worker pipe round-trips messages and cancels cleanly on stop_event", "[gpu_worker][ipc]") {
    using namespace qiv::gpu_worker;

    const uint64_t nonce = 0x55AA11223344ULL ^ static_cast<uint64_t>(GetTickCount64());
    auto server_res = create_private_gpu_pipe(GetCurrentProcessId(), nonce, nullptr);
    INFO((server_res.has_value() ? std::string("OK") : server_res.error()));
    REQUIRE(server_res.has_value());
    auto server = std::move(*server_res);

    HANDLE stop_evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    REQUIRE(stop_evt != nullptr);

    std::expected<GpuIpcPipe, std::string> client_res = std::unexpected("not run");
    std::thread connector([&]() {
        client_res = connect_private_gpu_pipe(server.pipe_name(), stop_evt, 3000u);
    });

    REQUIRE(server.accept_client(stop_evt, 3000u));
    connector.join();
    INFO((client_res.has_value() ? std::string("OK") : client_res.error()));
    REQUIRE(client_res.has_value());
    auto client = std::move(*client_res);

    // Round-trip a QueryMemtrackReq message.
    QueryMemtrackReqPayload mreq{};
    mreq.uid = 10420u;
    REQUIRE(client.write_message(
        GpuIpcOpcode::QueryMemtrackReq,
        77ULL,
        std::as_bytes(std::span<const QueryMemtrackReqPayload, 1>(&mreq, 1)),
        stop_evt,
        2000u));

    GpuIpcHeader rx_hdr{};
    std::vector<uint8_t> rx_body;
    REQUIRE(server.read_message(rx_hdr, rx_body, stop_evt, 2000u));
    REQUIRE(rx_hdr.opcode == static_cast<uint32_t>(GpuIpcOpcode::QueryMemtrackReq));
    REQUIRE(rx_hdr.req_id == 77ULL);
    QueryMemtrackReqPayload rx_req{};
    REQUIRE(decode_gpu_ipc_pod(rx_body, rx_req));
    REQUIRE(rx_req.uid == 10420u);

    // Cancellable read must unwind immediately when stop_evt is signaled (no hang on wedged worker).
    std::atomic<bool> read_returned{false};
    bool read_ok = true;
    std::thread reader([&]() {
        GpuIpcHeader h{};
        std::vector<uint8_t> b;
        read_ok = server.read_message(h, b, stop_evt, 10000u);
        read_returned.store(true, std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    SetEvent(stop_evt);
    reader.join();
    REQUIRE(read_returned.load(std::memory_order_acquire));
    REQUIRE_FALSE(read_ok);

    CloseHandle(stop_evt);
}

TEST_CASE("QivHostRingIOStream backpressure invokes unlock wait callback and enforces bounded timeout (#21)", "[gpu_worker][ipc]") {
    constexpr size_t kCap = 4096u;
    struct alignas(64) CacheLine { uint8_t b[64]; };
    constexpr size_t kTotalBytes = sizeof(QivRingHeader) + kCap;
    std::vector<CacheLine> mem((kTotalBytes + 63u) / 64u);
    auto* raw_mem = reinterpret_cast<uint8_t*>(mem.data());
    REQUIRE(qiv::abi::SpscRingView::init(raw_mem, kTotalBytes));
    auto ring_opt = qiv::abi::SpscRingView::attach(raw_mem, kTotalBytes);
    REQUIRE(ring_opt.has_value());
    auto ring = *ring_opt;

    // Fill the ring completely so writable_bytes() == 0 (simulating a hung guest that stopped draining).
    std::vector<std::byte> filler(kCap, std::byte{0x42});
    bool unused_db = false;
    REQUIRE(ring.push(filler, unused_db));
    REQUIRE(ring.writable_bytes() == 0u);

    std::atomic<uint32_t> wait_cb_calls{0u};
    qiv::gfx::QivHostRingIOStream stream(
        ring,
        []() {},
        nullptr,
        4096u,
        [&]() {
            wait_cb_calls.fetch_add(1u, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        },
        40u /* max_wait_ms */);

    const uint32_t reply_word = 0x00030000u;
    const auto t0 = std::chrono::steady_clock::now();
    const int rc = stream.writeFully(&reply_word, sizeof(reply_word));
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();

    REQUIRE(rc == -1);
    REQUIRE(stream.timed_out());
    REQUIRE(wait_cb_calls.load(std::memory_order_relaxed) >= 1u);
    REQUIRE(elapsed_ms < 500);
}

TEST_CASE("Hung ANGLE context stalling reply ring does not starve sibling context (#21)", "[gpu_worker][ipc][angle][hw]") {
    Microsoft::WRL::ComPtr<ID3D11Device> d3d_dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3d_ctx;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL got_level = D3D_FEATURE_LEVEL_11_0;
    const HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        levels, 2u, D3D11_SDK_VERSION, &d3d_dev, &got_level, &d3d_ctx);
    REQUIRE(SUCCEEDED(hr));
    REQUIRE(d3d_dev != nullptr);

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(d3d_dev.Get(), &presenter);
    INFO((angle_res.has_value() ? std::string("OK") : angle_res.error()));
    REQUIRE(angle_res.has_value());
    auto& angle = **angle_res;
    auto factory = angle.create_session_factory();

    struct LocalSlot {
        struct alignas(64) CacheLine { uint8_t b[64]; };
        std::vector<CacheLine> mem;
        HANDLE wake_evt = nullptr;
        std::atomic<bool> stop_flag{false};
        std::unique_ptr<qiv::devices::IAsgContextHandler> handler;
        std::unique_ptr<qiv::devices::AsgContextChannel> channel;
        std::thread worker;
        std::optional<qiv::abi::SpscRingView> to_host;
        std::optional<qiv::abi::SpscRingView> from_host;

        uint8_t* raw() noexcept { return reinterpret_cast<uint8_t*>(mem.data()); }

        ~LocalSlot() {
            stop_flag.store(true, std::memory_order_release);
            if (wake_evt != nullptr) {
                SetEvent(wake_evt);
            }
            if (worker.joinable()) {
                worker.join();
            }
            if (wake_evt != nullptr) {
                CloseHandle(wake_evt);
            }
        }
    };

    auto make_slot = [&](uint32_t ctx_id, uint32_t uid) {
        auto s = std::make_unique<LocalSlot>();
        s->mem.resize(static_cast<size_t>(QIV_ASG_SLOT_SIZE) / 64u);
        std::memset(s->raw(), 0, static_cast<size_t>(QIV_ASG_SLOT_SIZE));
        constexpr size_t kToSz = sizeof(QivRingHeader) + QIV_ASG_TO_HOST_RING_CAPACITY;
        constexpr size_t kFromSz = sizeof(QivRingHeader) + QIV_ASG_FROM_HOST_RING_CAPACITY;
        REQUIRE(qiv::abi::SpscRingView::init(s->raw() + QIV_ASG_TO_HOST_OFFSET, kToSz));
        REQUIRE(qiv::abi::SpscRingView::init(s->raw() + QIV_ASG_FROM_HOST_OFFSET, kFromSz));
        auto to_res = qiv::abi::SpscRingView::attach(s->raw() + QIV_ASG_TO_HOST_OFFSET, kToSz);
        auto from_res = qiv::abi::SpscRingView::attach(s->raw() + QIV_ASG_FROM_HOST_OFFSET, kFromSz);
        REQUIRE(to_res.has_value());
        REQUIRE(from_res.has_value());
        s->to_host.emplace(*to_res);
        s->from_host.emplace(*from_res);
        auto* hdr = reinterpret_cast<QivAsgContextHeader*>(s->raw() + QIV_ASG_CTX_HEADER_OFFSET);
        hdr->magic = QIV_ASG_MAGIC;
        hdr->version = QIV_ASG_VERSION;
        hdr->ctx_id = ctx_id;
        hdr->state = QIV_ASG_CTX_STATE_ACTIVE;
        s->wake_evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        REQUIRE(s->wake_evt != nullptr);
        s->handler = factory(ctx_id);
        s->channel = std::make_unique<qiv::devices::AsgContextChannel>(
            ctx_id, hdr, *s->to_host, *s->from_host, s->wake_evt, &s->stop_flag,
            [](uint32_t) {}, uid, qiv::devices::GuestPrincipal{.uid = uid, .tgid = uid});
        return s;
    };

    auto slot_hung = make_slot(0u, 10500u);
    auto slot_healthy = make_slot(1u, 10501u);

    // Pre-fill slot_hung's from_host reply ring completely so its reply write blocks.
    std::vector<std::byte> fill(QIV_ASG_FROM_HOST_RING_CAPACITY, std::byte{0x11});
    bool db = false;
    REQUIRE(slot_hung->from_host->push(fill, db));
    REQUIRE(slot_hung->from_host->writable_bytes() == 0u);

    slot_hung->worker = std::thread([&]() { slot_hung->handler->run(*slot_hung->channel); });
    slot_healthy->worker = std::thread([&]() { slot_healthy->handler->run(*slot_healthy->channel); });

    // Send rcGetRendererVersion (8-byte emugen packet: opcode + packet_len=8) to hung context.
    const uint32_t rc_get_ver[2] = {OP_rcGetRendererVersion, 8u};
    REQUIRE(slot_hung->to_host->push(std::as_bytes(std::span<const uint32_t, 2>(rc_get_ver, 2)), db));
    SetEvent(slot_hung->wake_evt);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    // While slot_hung is stalled on its full reply ring, slot_healthy MUST still complete quickly!
    const auto t0 = std::chrono::steady_clock::now();
    REQUIRE(slot_healthy->to_host->push(std::as_bytes(std::span<const uint32_t, 2>(rc_get_ver, 2)), db));
    SetEvent(slot_healthy->wake_evt);

    int32_t ver_reply = 0;
    const auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(800);
    while (slot_healthy->from_host->readable_bytes() < sizeof(ver_reply) &&
           std::chrono::steady_clock::now() < dl) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(slot_healthy->from_host->pop(std::as_writable_bytes(std::span<int32_t, 1>(&ver_reply, 1))) == sizeof(ver_reply));
    const auto healthy_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    REQUIRE(ver_reply == 0x00030000);
    REQUIRE(healthy_ms < 800);

    // Wait for hung context to hit its 2000ms timeout and mark ETIMEDOUT / ERROR.
    auto* hung_hdr = reinterpret_cast<QivAsgContextHeader*>(slot_hung->raw() + QIV_ASG_CTX_HEADER_OFFSET);
    const auto hung_dl = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (std::atomic_ref<uint32_t>(hung_hdr->state).load(std::memory_order_acquire) != QIV_ASG_CTX_STATE_ERROR &&
           std::chrono::steady_clock::now() < hung_dl) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(std::atomic_ref<uint32_t>(hung_hdr->state).load(std::memory_order_acquire) == QIV_ASG_CTX_STATE_ERROR);
    REQUIRE(std::atomic_ref<uint32_t>(hung_hdr->host_error).load(std::memory_order_acquire) == 110u);
}
