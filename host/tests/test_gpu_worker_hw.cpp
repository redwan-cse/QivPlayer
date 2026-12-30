// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_asg_abi.h>
#include <qiv/abi/qiv_ring.h>
#include <qiv/gfx/gpu_worker_ipc_wire.hpp>
#include <qiv/gfx/ring_io_stream.hpp>
#include "gfx/angle_backend.hpp"
#include "gfx/shader_disk_cache.hpp"
#include "gpu_worker/dxgi_frame_receiver.hpp"
#include "gpu_worker/gpu_sandbox.hpp"
#include "gpu_worker/gpu_worker_ipc.hpp"
#include "gpu_worker/gpu_worker_supervisor.hpp"
#include "egl_qiv_enc.h"
#include "gles2_qiv_enc.h"
#include "renderControl_qiv_enc.h"

#include <Windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace {

Microsoft::WRL::ComPtr<ID3D11Device> create_hw_d3d11_device(
    LUID* out_luid = nullptr,
    Microsoft::WRL::ComPtr<ID3D11DeviceContext>* out_ctx = nullptr) {
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels, 2u, D3D11_SDK_VERSION, &dev, &got, &ctx))) {
        return nullptr;
    }
    if (out_ctx != nullptr) {
        *out_ctx = ctx;
    }
    if (out_luid != nullptr) {
        Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_dev;
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(dev.As(&dxgi_dev)) && SUCCEEDED(dxgi_dev->GetAdapter(&adapter)) &&
            SUCCEEDED(adapter->GetDesc(&desc))) {
            *out_luid = desc.AdapterLuid;
        }
    }
    return dev;
}

std::vector<uint8_t> read_texture_rgba_for_test(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    ID3D11Texture2D* tex,
    IDXGIKeyedMutex* km) {
    if (device == nullptr || context == nullptr || tex == nullptr) {
        return {};
    }
    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    D3D11_TEXTURE2D_DESC st = desc;
    st.Usage = D3D11_USAGE_STAGING;
    st.BindFlags = 0u;
    st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    st.MiscFlags = 0u;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&st, nullptr, &staging))) {
        return {};
    }
    if (km != nullptr && km->AcquireSync(0u, 1000u) != S_OK) {
        return {};
    }
    context->CopyResource(staging.Get(), tex);
    if (km != nullptr) {
        (void)km->ReleaseSync(0u);
    }
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(staging.Get(), 0u, D3D11_MAP_READ, 0u, &mapped))) {
        return {};
    }
    std::vector<uint8_t> out(static_cast<size_t>(desc.Width) * desc.Height * 4u);
    for (uint32_t y = 0u; y < desc.Height; ++y) {
        std::memcpy(
            out.data() + static_cast<size_t>(y) * desc.Width * 4u,
            static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
            static_cast<size_t>(desc.Width) * 4u);
    }
    context->Unmap(staging.Get(), 0u);
    return out;
}

std::filesystem::path find_gpu_worker_exe() {
    wchar_t exe_buf[MAX_PATH]{};
    const DWORD n = GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
    if (n == 0u || n >= MAX_PATH) {
        return {};
    }
    const std::filesystem::path self_dir = std::filesystem::path(exe_buf).parent_path();
    const std::filesystem::path sibling = self_dir / L"qiv_gpu_worker.exe";
    if (std::filesystem::exists(sibling)) {
        return sibling;
    }
    const std::filesystem::path build_root = self_dir.parent_path().parent_path();
    const std::filesystem::path alt = build_root / L"host" / L"gpu_worker" / L"qiv_gpu_worker.exe";
    if (std::filesystem::exists(alt)) {
        return alt;
    }
    return {};
}

} // namespace

TEST_CASE("DxgiFrameReceiver adopts triple-buffer read-only NT handles and rejects stale surface_gen", "[gpu_worker][hw]") {
    auto dev = create_hw_d3d11_device();
    REQUIRE(dev != nullptr);

    auto make_nt_ring = [&](uint32_t w, uint32_t h, std::array<HANDLE, 3>& out_handles,
                            std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, 3>& keep_alive) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1u;
        td.ArraySize = 1u;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1u;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        for (size_t i = 0; i < 3u; ++i) {
            REQUIRE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &keep_alive[i])));
            Microsoft::WRL::ComPtr<IDXGIResource1> res1;
            REQUIRE(SUCCEEDED(keep_alive[i].As(&res1)));
            HANDLE hnd = nullptr;
            REQUIRE(SUCCEEDED(res1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &hnd)));
            REQUIRE(hnd != nullptr);
            out_handles[i] = hnd;
        }
    };

    qiv::gpu_worker::DxgiFrameReceiver receiver(dev.Get());
    qiv::gfx::FramePresenter presenter;

    std::array<HANDLE, 3> gen1_handles{};
    std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, 3> gen1_tex{};
    make_nt_ring(64u, 64u, gen1_handles, gen1_tex);
    REQUIRE(receiver.adopt_present_ring(1u, 64u, 64u, gen1_handles));
    REQUIRE(receiver.current_generation() == 1u);

    // Valid frame for gen=1, slot=0 publishes cleanly.
    REQUIRE(receiver.on_frame_ready(1u, 0u, 1ULL, 64u, 64u, false, presenter));
    REQUIRE(presenter.presented_frame_count() == 1ULL);
    REQUIRE(presenter.latest().width == 64u);
    REQUIRE(presenter.latest().srv != nullptr);

    // Out-of-range slot rejected.
    REQUIRE_FALSE(receiver.on_frame_ready(1u, 3u, 2ULL, 64u, 64u, false, presenter));
    REQUIRE(presenter.presented_frame_count() == 1ULL);

    // Adopt gen=2 (resized to 128x128); stale gen=1 FrameReady MUST be rejected cleanly!
    std::array<HANDLE, 3> gen2_handles{};
    std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, 3> gen2_tex{};
    make_nt_ring(128u, 128u, gen2_handles, gen2_tex);
    REQUIRE(receiver.adopt_present_ring(2u, 128u, 128u, gen2_handles));
    REQUIRE(receiver.current_generation() == 2u);

    REQUIRE_FALSE(receiver.on_frame_ready(1u, 0u, 3ULL, 64u, 64u, false, presenter));
    REQUIRE(presenter.presented_frame_count() == 1ULL);

    REQUIRE(receiver.on_frame_ready(2u, 1u, 4ULL, 128u, 128u, false, presenter));
    REQUIRE(presenter.presented_frame_count() == 2ULL);
    REQUIRE(presenter.latest().width == 128u);
    REQUIRE(presenter.latest().height == 128u);

    // Review Important #3: Reject shared textures with disallowed DXGI format (e.g. R32_FLOAT).
    {
        std::array<HANDLE, 3> bad_handles{};
        std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, 3> bad_tex{};
        D3D11_TEXTURE2D_DESC btd{};
        btd.Width = 64u;
        btd.Height = 64u;
        btd.MipLevels = 1u;
        btd.ArraySize = 1u;
        btd.Format = DXGI_FORMAT_R32_FLOAT;
        btd.SampleDesc.Count = 1u;
        btd.Usage = D3D11_USAGE_DEFAULT;
        btd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        btd.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        for (size_t i = 0; i < 3u; ++i) {
            REQUIRE(SUCCEEDED(dev->CreateTexture2D(&btd, nullptr, &bad_tex[i])));
            Microsoft::WRL::ComPtr<IDXGIResource1> res1;
            REQUIRE(SUCCEEDED(bad_tex[i].As(&res1)));
            REQUIRE(SUCCEEDED(res1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &bad_handles[i])));
        }
        REQUIRE_FALSE(receiver.adopt_present_ring(3u, 64u, 64u, bad_handles));
        REQUIRE(receiver.current_generation() == 2u);
    }

    receiver.reset();
    REQUIRE(receiver.current_generation() == 0u);
}

TEST_CASE("qiv_gpu_worker.exe executes out-of-process ANGLE context and zero-copy DXGI frame hand-off", "[gpu_worker][hw]") {
    using namespace qiv::gpu_worker;

    const auto worker_exe = find_gpu_worker_exe();
    INFO("Expected qiv_gpu_worker.exe beside qiv_host_tests.exe");
    REQUIRE_FALSE(worker_exe.empty());

    LUID luid{};
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ui_ctx;
    auto ui_dev = create_hw_d3d11_device(&luid, &ui_ctx);
    REQUIRE(ui_dev != nullptr);
    REQUIRE(ui_ctx != nullptr);

    const uint64_t nonce = 0x7B6A0003ULL ^ (static_cast<uint64_t>(GetTickCount64()) << 16);
    auto pipe_res = create_private_gpu_pipe(GetCurrentProcessId(), nonce, nullptr);
    REQUIRE(pipe_res.has_value());
    auto server = std::move(*pipe_res);

    HANDLE stop_evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    REQUIRE(stop_evt != nullptr);

    std::wstring cmd = L"\"" + worker_exe.wstring() + L"\" --pipe \"" + server.pipe_name() + L"\"";
    std::vector<wchar_t> cmd_mut(cmd.begin(), cmd.end());
    cmd_mut.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    REQUIRE(CreateProcessW(
        worker_exe.c_str(), cmd_mut.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW, nullptr, worker_exe.parent_path().c_str(), &si, &pi) != FALSE);

    struct ProcGuard {
        PROCESS_INFORMATION pi{};
        HANDLE stop_evt = nullptr;
        ~ProcGuard() {
            if (pi.hProcess != nullptr) {
                if (WaitForSingleObject(pi.hProcess, 2000u) != WAIT_OBJECT_0) {
                    (void)TerminateProcess(pi.hProcess, 1u);
                    (void)WaitForSingleObject(pi.hProcess, 2000u);
                }
                CloseHandle(pi.hProcess);
            }
            if (pi.hThread != nullptr) {
                CloseHandle(pi.hThread);
            }
            if (stop_evt != nullptr) {
                CloseHandle(stop_evt);
            }
        }
    } proc_guard{pi, stop_evt};

    REQUIRE(server.accept_client(stop_evt, 5000u));

    DxgiFrameReceiver receiver(ui_dev.Get());
    qiv::gfx::FramePresenter presenter;
    std::atomic<uint32_t> blob_reqs{0u};
    std::atomic<uint32_t> ctx_irqs{0u};
    std::atomic<uint32_t> ring_inits{0u};
    std::mutex pipe_write_mu;

    auto send_srv = [&](GpuIpcOpcode op, uint64_t req_id, std::span<const std::byte> b) -> bool {
        std::lock_guard lock(pipe_write_mu);
        return server.write_message(op, req_id, b, stop_evt, 5000u);
    };

    // Helper that pumps worker-initiated brokered cache / present-ring / event packets
    // while waiting for the expected host->worker RPC response.
    auto wait_for_rsp = [&](GpuIpcOpcode expected_op, std::vector<uint8_t>& out_body, uint32_t timeout_ms) -> bool {
        const auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < dl) {
            GpuIpcHeader hdr{};
            std::vector<uint8_t> body;
            if (!server.read_message(hdr, body, stop_evt, 500u)) {
                continue;
            }
            const auto op = static_cast<GpuIpcOpcode>(hdr.opcode);
            if (op == expected_op) {
                out_body = std::move(body);
                return true;
            }
            if (op == GpuIpcOpcode::BlobCacheGetReq) {
                blob_reqs.fetch_add(1u, std::memory_order_relaxed);
                const uint32_t zero = 0u;
                (void)send_srv(GpuIpcOpcode::BlobCacheGetRsp, hdr.req_id,
                               std::as_bytes(std::span<const uint32_t, 1>(&zero, 1)));
            } else if (op == GpuIpcOpcode::BlobCachePutReq) {
                blob_reqs.fetch_add(1u, std::memory_order_relaxed);
                const uint32_t ok = 1u;
                (void)send_srv(GpuIpcOpcode::BlobCachePutRsp, hdr.req_id,
                               std::as_bytes(std::span<const uint32_t, 1>(&ok, 1)));
            } else if (op == GpuIpcOpcode::BlobCacheLoadNamedReq) {
                blob_reqs.fetch_add(1u, std::memory_order_relaxed);
                (void)send_srv(GpuIpcOpcode::BlobCacheLoadNamedRsp, hdr.req_id, {});
            } else if (op == GpuIpcOpcode::BlobCacheSaveNamedReq) {
                blob_reqs.fetch_add(1u, std::memory_order_relaxed);
                const uint32_t ok = 1u;
                (void)send_srv(GpuIpcOpcode::BlobCacheSaveNamedRsp, hdr.req_id,
                               std::as_bytes(std::span<const uint32_t, 1>(&ok, 1)));
            } else if (op == GpuIpcOpcode::PresentRingInit) {
                PresentRingInitPayload init{};
                PresentRingInitAckPayload ack{};
                ack.status = 22u;
                if (decode_gpu_ipc_pod(body, init)) {
                    ack.surface_gen = init.surface_gen;
                    std::array<HANDLE, 3> local_h{};
                    bool dup_ok = true;
                    for (size_t i = 0; i < 3u; ++i) {
                        HANDLE src = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(init.worker_nt_handles[i]));
                        if (DuplicateHandle(pi.hProcess, src, GetCurrentProcess(), &local_h[i],
                                            0u, FALSE, DUPLICATE_SAME_ACCESS) == FALSE) {
                            dup_ok = false;
                            break;
                        }
                    }
                    if (dup_ok && receiver.adopt_present_ring(init.surface_gen, init.width, init.height, local_h)) {
                        ack.status = 0u;
                        ring_inits.fetch_add(1u, std::memory_order_relaxed);
                    } else {
                        for (HANDLE h : local_h) {
                            if (h != nullptr) { CloseHandle(h); }
                        }
                    }
                }
                (void)send_srv(GpuIpcOpcode::PresentRingInitAck, hdr.req_id,
                               std::as_bytes(std::span<const PresentRingInitAckPayload, 1>(&ack, 1)));
            } else if (op == GpuIpcOpcode::FrameReady) {
                FrameReadyPayload fr{};
                if (decode_gpu_ipc_pod(body, fr)) {
                    (void)receiver.on_frame_ready(
                        fr.surface_gen, fr.slot_idx, fr.frame_seq, fr.width, fr.height, fr.y_inverted != 0u, presenter);
                }
            } else if (op == GpuIpcOpcode::CtxIrq) {
                ctx_irqs.fetch_add(1u, std::memory_order_relaxed);
            }
        }
        return false;
    };

    // 1. Hello handshake.
    HelloReqPayload hreq{};
    hreq.adapter_luid_low = luid.LowPart;
    hreq.adapter_luid_high = luid.HighPart;
    hreq.enable_vulkan = 1u;
    hreq.parent_pid = GetCurrentProcessId();
    hreq.shader_cache_max_bytes = 64ULL * 1024ULL * 1024ULL;
    REQUIRE(send_srv(
        GpuIpcOpcode::HelloReq, 1ULL,
        std::as_bytes(std::span<const HelloReqPayload, 1>(&hreq, 1))));

    std::vector<uint8_t> body;
    REQUIRE(wait_for_rsp(GpuIpcOpcode::HelloRsp, body, 15000u));
    HelloRspPayload hrsp{};
    REQUIRE(decode_gpu_ipc_pod(body, hrsp));
    REQUIRE(hrsp.status == 0u);
    REQUIRE(hrsp.worker_pid == pi.dwProcessId);

    // 2. Allocate anonymous 4 MiB section + wake_event, duplicate into worker, open ASG context.
    constexpr DWORD kSlotLo = static_cast<DWORD>(QIV_ASG_SLOT_SIZE & 0xFFFFFFFFULL);
    HANDLE sec = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT, 0u, kSlotLo, nullptr);
    REQUIRE(sec != nullptr);
    void* slot_view = MapViewOfFile(sec, FILE_MAP_READ | FILE_MAP_WRITE, 0u, 0u, static_cast<SIZE_T>(QIV_ASG_SLOT_SIZE));
    REQUIRE(slot_view != nullptr);
    auto* slot_bytes = static_cast<uint8_t*>(slot_view);
    std::memset(slot_bytes, 0, static_cast<size_t>(QIV_ASG_SLOT_SIZE));

    constexpr size_t kToSz = sizeof(QivRingHeader) + QIV_ASG_TO_HOST_RING_CAPACITY;
    constexpr size_t kFromSz = sizeof(QivRingHeader) + QIV_ASG_FROM_HOST_RING_CAPACITY;
    REQUIRE(qiv::abi::SpscRingView::init(slot_bytes + QIV_ASG_TO_HOST_OFFSET, kToSz));
    REQUIRE(qiv::abi::SpscRingView::init(slot_bytes + QIV_ASG_FROM_HOST_OFFSET, kFromSz));
    auto to_host = *qiv::abi::SpscRingView::attach(slot_bytes + QIV_ASG_TO_HOST_OFFSET, kToSz);
    auto from_host = *qiv::abi::SpscRingView::attach(slot_bytes + QIV_ASG_FROM_HOST_OFFSET, kFromSz);
    auto* asg_hdr = reinterpret_cast<QivAsgContextHeader*>(slot_bytes);
    asg_hdr->magic = QIV_ASG_MAGIC;
    asg_hdr->version = QIV_ASG_VERSION;
    asg_hdr->ctx_id = 0u;
    asg_hdr->state = QIV_ASG_CTX_STATE_ACTIVE;

    HANDLE wake_evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    REQUIRE(wake_evt != nullptr);

    HANDLE remote_sec = nullptr;
    HANDLE remote_evt = nullptr;
    REQUIRE(DuplicateHandle(GetCurrentProcess(), sec, pi.hProcess, &remote_sec,
                            FILE_MAP_READ | FILE_MAP_WRITE, FALSE, 0u) != FALSE);
    REQUIRE(DuplicateHandle(GetCurrentProcess(), wake_evt, pi.hProcess, &remote_evt,
                            EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, 0u) != FALSE);

    OpenCtxReqPayload oreq{};
    oreq.ctx_id = 0u;
    oreq.flags = 0u;
    oreq.uid = 1000u;
    oreq.tgid = 200u;
    oreq.remote_section_handle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(remote_sec));
    oreq.remote_wake_event = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(remote_evt));
    REQUIRE(send_srv(
        GpuIpcOpcode::OpenCtxReq, 2ULL,
        std::as_bytes(std::span<const OpenCtxReqPayload, 1>(&oreq, 1))));
    REQUIRE(wait_for_rsp(GpuIpcOpcode::OpenCtxRsp, body, 5000u));
    OpenCtxRspPayload orsp{};
    REQUIRE(decode_gpu_ipc_pod(body, orsp));
    REQUIRE(orsp.status_errno == 0u);

    // 3. Run real cross-process ANGLE clear + rcFBPost on a background thread while main thread pumps pipe!
    std::atomic<bool> guest_done{false};
    std::atomic<bool> guest_ok{false};
    std::thread guest_thr([&]() {
        qiv::gfx::QivGuestRingIOStream guest_stream(
            to_host, from_host, [&]() { SetEvent(wake_evt); }, nullptr);
        gfxstream::guest::ChecksumCalculator cs{};
        renderControl_qiv_encoder_context_t rc_enc(&guest_stream, &cs);
        egl_qiv_encoder_context_t egl_enc(&guest_stream, &cs);
        gles2_qiv_encoder_context_t gl_enc(&guest_stream, &cs);

        int32_t maj = 0, min = 0;
        if (rc_enc.rcGetRendererVersion(&rc_enc) != 0x00030000) { guest_done = true; return; }
        if (egl_enc.eglQivInitialize(&egl_enc, &maj, &min) != 1 || maj < 1) { guest_done = true; return; }
        uint32_t cfg = 0u;
        if (egl_enc.eglQivChooseConfig(&egl_enc, nullptr, 0u, &cfg, 1u) < 1 || cfg == 0u) { guest_done = true; return; }
        const uint32_t cb = rc_enc.rcCreateColorBuffer(&rc_enc, 64u, 64u, 0x1908u);
        const uint32_t surf = rc_enc.rcCreateWindowSurface(&rc_enc, cfg, 64u, 64u);
        const uint32_t ctx = rc_enc.rcCreateContext(&rc_enc, cfg, 0u, 3u);
        if (cb == 0u || surf == 0u || ctx == 0u) { guest_done = true; return; }
        if (rc_enc.rcSetWindowColorBuffer(&rc_enc, surf, cb) != 0) { guest_done = true; return; }
        if (rc_enc.rcMakeCurrent(&rc_enc, ctx, surf, surf) != 0) { guest_done = true; return; }

        gl_enc.glViewport(&gl_enc, 0, 0, 64, 64);
        gl_enc.glClearColor(&gl_enc, 0.1f, 0.9f, 0.3f, 1.0f);
        gl_enc.glClear(&gl_enc, 0x00004000u);
        gl_enc.glFinish(&gl_enc);
        if (rc_enc.rcFlushWindowColorBuffer(&rc_enc, surf) != 0) { guest_done = true; return; }
        guest_ok.store(true, std::memory_order_release);
        guest_done.store(true, std::memory_order_release);
    });

    // Pump pipe until guest finishes AND presenter receives the cross-process DXGI frame!
    const auto render_dl = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while ((!guest_done.load(std::memory_order_acquire) || presenter.presented_frame_count() == 0ULL) &&
           std::chrono::steady_clock::now() < render_dl) {
        std::vector<uint8_t> dummy;
        (void)wait_for_rsp(GpuIpcOpcode::ShutdownRsp, dummy, 150u);
    }
    guest_thr.join();

    REQUIRE(guest_ok.load(std::memory_order_acquire));
    REQUIRE(ctx_irqs.load(std::memory_order_acquire) > 0u);
    REQUIRE(ring_inits.load(std::memory_order_acquire) >= 1u);
    REQUIRE(presenter.presented_frame_count() >= 1ULL);

    // Verify rendered green pixels arrived zero-copy across processes on UI ID3D11Device!
    const auto latest = presenter.latest();
    REQUIRE(latest.texture != nullptr);
    REQUIRE(latest.width == 64u);
    REQUIRE(latest.height == 64u);
    const auto px = read_texture_rgba_for_test(ui_dev.Get(), ui_ctx.Get(), latest.texture.Get(), latest.keyed_mutex.Get());
    REQUIRE(px.size() == 64u * 64u * 4u);
    const size_t center = (32u * 64u + 32u) * 4u;
    REQUIRE(px[center + 1u] >= 200u); // Green channel ~0.9 * 255 = 230
    REQUIRE(px[center + 0u] <= 50u);  // Red channel ~0.1 * 255 = 26

    // 4. Query telemetry: cpu_readbacks must be 0.
    REQUIRE(send_srv(GpuIpcOpcode::QueryTelemetryReq, 3ULL, {}));
    REQUIRE(wait_for_rsp(GpuIpcOpcode::QueryTelemetryRsp, body, 5000u));
    TelemetryRspPayload tel{};
    REQUIRE(decode_gpu_ipc_pod(body, tel));
    REQUIRE(tel.cpu_readbacks == 0ULL);

    // 5. Close context + graceful shutdown -> exit code 0.
    CtxIdPayload creq{0u, 0u};
    REQUIRE(send_srv(
        GpuIpcOpcode::CloseCtxReq, 4ULL,
        std::as_bytes(std::span<const CtxIdPayload, 1>(&creq, 1))));
    REQUIRE(wait_for_rsp(GpuIpcOpcode::CloseCtxRsp, body, 5000u));

    REQUIRE(send_srv(GpuIpcOpcode::ShutdownReq, 5ULL, {}));
    REQUIRE(wait_for_rsp(GpuIpcOpcode::ShutdownRsp, body, 10000u));

    REQUIRE(WaitForSingleObject(pi.hProcess, 5000u) == WAIT_OBJECT_0);
    DWORD exit_code = 99u;
    REQUIRE(GetExitCodeProcess(pi.hProcess, &exit_code) != FALSE);
    REQUIRE(exit_code == 0u);

    receiver.reset();
    UnmapViewOfFile(slot_view);
    CloseHandle(sec);
    CloseHandle(wake_evt);
}

TEST_CASE("RestartCircuitBreaker enforces 3-in-60s restart limit, Vulkan->ANGLE fallback, and sliding window expiry", "[gpu_worker][sandbox]") {
    using namespace qiv::gpu_worker;

    RestartCircuitBreaker cb;
    // Crashes 1..3 inside 60s -> Restart.
    REQUIRE(cb.on_crash(1000ULL, true) == RestartAction::Restart);
    REQUIRE(cb.on_crash(10000ULL, true) == RestartAction::Restart);
    REQUIRE(cb.on_crash(20000ULL, true) == RestartAction::Restart);
    // Crash 4 inside 60s while Vulkan is active -> FallbackAngleOnly.
    REQUIRE(cb.on_crash(30000ULL, true) == RestartAction::FallbackAngleOnly);
    // Crash 5 inside 60s (now ANGLE-only) -> HaltWithBanner.
    REQUIRE(cb.on_crash(40000ULL, false) == RestartAction::HaltWithBanner);

    // ANGLE-only breaker halts directly on 4th crash within 60s.
    RestartCircuitBreaker angle_cb;
    REQUIRE(angle_cb.on_crash(0ULL, false) == RestartAction::Restart);
    REQUIRE(angle_cb.on_crash(1000ULL, false) == RestartAction::Restart);
    REQUIRE(angle_cb.on_crash(2000ULL, false) == RestartAction::Restart);
    REQUIRE(angle_cb.on_crash(3000ULL, false) == RestartAction::HaltWithBanner);

    // Sliding window expiry: crashes separated by > 60s never trip circuit breaker.
    RestartCircuitBreaker spaced_cb;
    for (uint64_t i = 0; i < 6ULL; ++i) {
        REQUIRE(spaced_cb.on_crash(i * 65000ULL, false) == RestartAction::Restart);
    }
}

TEST_CASE("Sandboxed qiv_gpu_worker.exe enforces Low-IL confinement while initializing GPU stack", "[gpu_worker][sandbox][hw]") {
    using namespace qiv::gpu_worker;

    const auto worker_exe = find_gpu_worker_exe();
    REQUIRE_FALSE(worker_exe.empty());

    LUID luid{};
    auto ui_dev = create_hw_d3d11_device(&luid);
    REQUIRE(ui_dev != nullptr);

    qiv::gfx::FramePresenter presenter;
    const auto temp_cache =
        std::filesystem::temp_directory_path() /
        ("qiv_gpu_sandbox_test_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(temp_cache, ec);

    GpuWorkerConfig cfg{};
    cfg.ui_d3d_device = ui_dev.Get();
    cfg.adapter_luid = luid;
    cfg.presenter = &presenter;
    cfg.shader_cache_dir = temp_cache;
    cfg.shader_cache_max_bytes = 32ULL * 1024ULL * 1024ULL;
    cfg.enable_vulkan = true;
    cfg.enable_sandbox = true;
    cfg.worker_exe_path = worker_exe;

    auto sup_res = GpuWorkerSupervisor::create(cfg);
    INFO((sup_res.has_value() ? std::string("OK") : sup_res.error()));
    REQUIRE(sup_res.has_value());
    auto sup = std::move(*sup_res);

    auto self_test = sup->run_sandbox_self_test();
    REQUIRE(self_test.has_value());
    CHECK(self_test->integrity_rid == static_cast<uint32_t>(SECURITY_MANDATORY_LOW_RID));
    CHECK(self_test->spawn_blocked == 1u);
    CHECK(self_test->fs_write_blocked == 1u);
    CHECK(self_test->parent_open_blocked == 1u);
    CHECK(self_test->gpu_init_ok == 1u);

    sup->shutdown();
    std::filesystem::remove_all(temp_cache, ec);
}

TEST_CASE("GpuWorkerSupervisor recovers from abrupt TerminateProcess mid-session without deadlock or leak", "[gpu_worker][hw]") {
    using namespace qiv::gpu_worker;

    const auto worker_exe = find_gpu_worker_exe();
    REQUIRE_FALSE(worker_exe.empty());

    LUID luid{};
    auto ui_dev = create_hw_d3d11_device(&luid);
    REQUIRE(ui_dev != nullptr);

    qiv::gfx::FramePresenter presenter;
    const auto temp_cache =
        std::filesystem::temp_directory_path() /
        ("qiv_gpu_recovery_test_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(temp_cache, ec);

    GpuWorkerConfig cfg{};
    cfg.ui_d3d_device = ui_dev.Get();
    cfg.adapter_luid = luid;
    cfg.presenter = &presenter;
    cfg.shader_cache_dir = temp_cache;
    cfg.shader_cache_max_bytes = 32ULL * 1024ULL * 1024ULL;
    cfg.enable_vulkan = true;
    cfg.enable_sandbox = true;
    cfg.worker_exe_path = worker_exe;

    auto sup_res = GpuWorkerSupervisor::create(cfg);
    INFO((sup_res.has_value() ? std::string("OK") : sup_res.error()));
    REQUIRE(sup_res.has_value());
    auto sup = std::move(*sup_res);

    const DWORD pid_before = sup->worker_pid();
    REQUIRE(pid_before != 0u);

    // Helper to open a real ASG context slot on supervisor, render a frame, and close cleanly.
    auto render_one_frame = [&](uint32_t ctx_id, float r, float g, float b) -> bool {
        constexpr DWORD kSlotLo = static_cast<DWORD>(QIV_ASG_SLOT_SIZE & 0xFFFFFFFFULL);
        HANDLE sec = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT, 0u, kSlotLo, nullptr);
        if (sec == nullptr) { return false; }
        void* view = MapViewOfFile(sec, FILE_MAP_READ | FILE_MAP_WRITE, 0u, 0u, static_cast<SIZE_T>(QIV_ASG_SLOT_SIZE));
        if (view == nullptr) { CloseHandle(sec); return false; }
        auto* bytes = static_cast<uint8_t*>(view);
        std::memset(bytes, 0, static_cast<size_t>(QIV_ASG_SLOT_SIZE));
        constexpr size_t kToSz = sizeof(QivRingHeader) + QIV_ASG_TO_HOST_RING_CAPACITY;
        constexpr size_t kFromSz = sizeof(QivRingHeader) + QIV_ASG_FROM_HOST_RING_CAPACITY;
        (void)qiv::abi::SpscRingView::init(bytes + QIV_ASG_TO_HOST_OFFSET, kToSz);
        (void)qiv::abi::SpscRingView::init(bytes + QIV_ASG_FROM_HOST_OFFSET, kFromSz);
        auto to_host = *qiv::abi::SpscRingView::attach(bytes + QIV_ASG_TO_HOST_OFFSET, kToSz);
        auto from_host = *qiv::abi::SpscRingView::attach(bytes + QIV_ASG_FROM_HOST_OFFSET, kFromSz);
        auto* hdr = reinterpret_cast<QivAsgContextHeader*>(bytes);
        hdr->magic = QIV_ASG_MAGIC;
        hdr->version = QIV_ASG_VERSION;
        hdr->ctx_id = ctx_id;
        hdr->state = QIV_ASG_CTX_STATE_ACTIVE;
        HANDLE wake_evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (wake_evt == nullptr) { UnmapViewOfFile(view); CloseHandle(sec); return false; }

        const auto open_res = sup->on_open_ctx(ctx_id, 0u, {.uid = 1000u, .tgid = 200u}, sec, wake_evt);
        bool ok = open_res.has_value();
        if (ok) {
            qiv::gfx::QivGuestRingIOStream guest_stream(
                to_host, from_host, [&]() { SetEvent(wake_evt); }, nullptr);
            gfxstream::guest::ChecksumCalculator cs{};
            renderControl_qiv_encoder_context_t rc_enc(&guest_stream, &cs);
            egl_qiv_encoder_context_t egl_enc(&guest_stream, &cs);
            gles2_qiv_encoder_context_t gl_enc(&guest_stream, &cs);
            int32_t maj = 0, min = 0;
            uint32_t egl_cfg = 0u;
            const uint32_t cb = (egl_enc.eglQivInitialize(&egl_enc, &maj, &min) == 1 &&
                                 egl_enc.eglQivChooseConfig(&egl_enc, nullptr, 0u, &egl_cfg, 1u) >= 1)
                                    ? rc_enc.rcCreateColorBuffer(&rc_enc, 64u, 64u, 0x1908u)
                                    : 0u;
            const uint32_t surf = (cb != 0u) ? rc_enc.rcCreateWindowSurface(&rc_enc, egl_cfg, 64u, 64u) : 0u;
            const uint32_t gl_ctx = (surf != 0u) ? rc_enc.rcCreateContext(&rc_enc, egl_cfg, 0u, 3u) : 0u;
            if (gl_ctx != 0u &&
                rc_enc.rcSetWindowColorBuffer(&rc_enc, surf, cb) == 0 &&
                rc_enc.rcMakeCurrent(&rc_enc, gl_ctx, surf, surf) == 0) {
                gl_enc.glViewport(&gl_enc, 0, 0, 64, 64);
                gl_enc.glClearColor(&gl_enc, r, g, b, 1.0f);
                gl_enc.glClear(&gl_enc, 0x00004000u);
                gl_enc.glFinish(&gl_enc);
                ok = (rc_enc.rcFlushWindowColorBuffer(&rc_enc, surf) == 0);
            } else {
                ok = false;
            }
            sup->on_close_ctx(ctx_id);
        }
        UnmapViewOfFile(view);
        CloseHandle(sec);
        CloseHandle(wake_evt);
        return ok;
    };

    REQUIRE(render_one_frame(0u, 0.2f, 0.8f, 0.4f));
    const auto wait_frames = [&](uint64_t min_frames) {
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (presenter.presented_frame_count() < min_frames && std::chrono::steady_clock::now() < dl) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return presenter.presented_frame_count() >= min_frames;
    };
    REQUIRE(wait_frames(1ULL));
    const uint64_t frames_before_kill = presenter.presented_frame_count();

    // Verify IVideoColorBufferImporter RPC returns cleanly (NotFound for dummy CB).
    qiv::gfx::ColorBufferToken dummy_tok{};
    REQUIRE(sup->authorize_color_buffer(99999u, dummy_tok) == qiv::gfx::ColorBufferAuthResult::NotFound);

    // Review Focus #3: Abruptly kill worker mid-session -> supervisor must auto-recover!
    REQUIRE(sup->terminate_worker_for_test());
    const auto rdl = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while ((sup->restart_count() < 1u || sup->worker_pid() == 0u || sup->worker_pid() == pid_before) &&
           std::chrono::steady_clock::now() < rdl) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    REQUIRE(sup->restart_count() == 1u);
    REQUIRE(sup->worker_pid() != 0u);
    REQUIRE(sup->worker_pid() != pid_before);

    // Replacement worker must accept a new context and present another frame zero-copy!
    REQUIRE(render_one_frame(1u, 0.9f, 0.2f, 0.2f));
    REQUIRE(wait_frames(frames_before_kill + 1ULL));

    // Non-blocking async telemetry cache (Minors #7 & #8): request_telemetry_refresh +
    // cached_telemetry_snapshot never blocks UI thread on IPC and plumbs vk_pipeline_cache_loaded.
    sup->request_telemetry_refresh();
    const auto t_snap0 = std::chrono::steady_clock::now();
    const auto fast_snap = sup->cached_telemetry_snapshot();
    const auto snap_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - t_snap0).count();
    REQUIRE(snap_us < 5000);
    REQUIRE(fast_snap.cpu_readbacks == 0ULL);

    const auto sync_snap = sup->telemetry_snapshot();
    REQUIRE(sync_snap.cpu_readbacks == 0ULL);
    const auto poll_dl = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (sup->cached_telemetry_snapshot().vk_pipeline_cache_loaded != sync_snap.vk_pipeline_cache_loaded &&
           std::chrono::steady_clock::now() < poll_dl) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(sup->cached_telemetry_snapshot().vk_pipeline_cache_loaded == sync_snap.vk_pipeline_cache_loaded);

    sup->shutdown();

    // Review Important #4: Non-zero unmatched adapter_luid must fail closed instead of picking wrong GPU.
    {
        GpuWorkerConfig bad_luid_cfg = cfg;
        bad_luid_cfg.adapter_luid.LowPart = 0xDEAD1234u;
        bad_luid_cfg.adapter_luid.HighPart = 0x5678;
        auto bad_res = GpuWorkerSupervisor::create(bad_luid_cfg);
        REQUIRE_FALSE(bad_res.has_value());
    }

    std::filesystem::remove_all(temp_cache, ec);
}

TEST_CASE("Low-IL sandboxed qiv_gpu_worker.exe initializes ANGLE Vulkan ES 3.2 and explicit D3D11 fallback cleanly",
          "[gpu_worker][hw]") {
    using namespace qiv::gpu_worker;

    const auto worker_exe = find_gpu_worker_exe();
    REQUIRE_FALSE(worker_exe.empty());

    LUID luid{};
    auto ui_dev = create_hw_d3d11_device(&luid);
    REQUIRE(ui_dev != nullptr);

    const auto temp_cache =
        std::filesystem::temp_directory_path() /
        ("qiv_gpu_angle_vk_test_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(temp_cache, ec);

    // 1. Low-IL sandboxed worker with AngleSubBackend::Auto -> initializes ANGLE Vulkan ES 3.2 on supported GPU.
    {
        qiv::gfx::FramePresenter presenter;
        GpuWorkerConfig cfg{};
        cfg.ui_d3d_device = ui_dev.Get();
        cfg.adapter_luid = luid;
        cfg.presenter = &presenter;
        cfg.shader_cache_dir = temp_cache;
        cfg.shader_cache_max_bytes = 32ULL * 1024ULL * 1024ULL;
        cfg.enable_vulkan = true;
        cfg.angle_sub_backend = qiv::gfx::AngleSubBackend::Auto;
        cfg.enable_sandbox = true;
        cfg.worker_exe_path = worker_exe;

        auto sup_res = GpuWorkerSupervisor::create(cfg);
        INFO((sup_res.has_value() ? std::string("OK") : sup_res.error()));
        REQUIRE(sup_res.has_value());
        auto sup = std::move(*sup_res);

        REQUIRE(sup->worker_integrity_rid() == 0x1000u);
        REQUIRE(sup->angle_vulkan_active());
        REQUIRE(sup->guest_gles_version() == 0x30002u);
        REQUIRE(sup->telemetry_snapshot().cpu_readbacks == 0ULL);
        sup->shutdown();
    }

    // 2. Explicit AngleSubBackend::D3D11 stays honest ES 3.0.
    {
        qiv::gfx::FramePresenter presenter;
        GpuWorkerConfig cfg{};
        cfg.ui_d3d_device = ui_dev.Get();
        cfg.adapter_luid = luid;
        cfg.presenter = &presenter;
        cfg.shader_cache_dir = temp_cache;
        cfg.shader_cache_max_bytes = 32ULL * 1024ULL * 1024ULL;
        cfg.enable_vulkan = false;
        cfg.angle_sub_backend = qiv::gfx::AngleSubBackend::D3D11;
        cfg.enable_sandbox = true;
        cfg.worker_exe_path = worker_exe;

        auto sup_res = GpuWorkerSupervisor::create(cfg);
        INFO((sup_res.has_value() ? std::string("OK") : sup_res.error()));
        REQUIRE(sup_res.has_value());
        auto sup = std::move(*sup_res);

        REQUIRE(sup->worker_integrity_rid() == 0x1000u);
        REQUIRE_FALSE(sup->angle_vulkan_active());
        REQUIRE(sup->guest_gles_version() == 0x30000u);
        sup->shutdown();
    }

    std::filesystem::remove_all(temp_cache, ec);
}
