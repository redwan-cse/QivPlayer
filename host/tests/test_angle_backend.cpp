#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_ring.h>
#include <qiv/gfx/ring_io_stream.hpp>
#include "gfx/angle_backend.hpp"
#include "gfx/render_thread.hpp"
#include "gfx/vulkan_backend.hpp"
#include "shell/d3d11_compositor.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/win32_window.hpp"

#include "egl_qiv_enc.h"
#include "gles2_qiv_enc.h"
#include "renderControl_qiv_enc.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace {

// Test-harness-only readback helper to verify rendered GPU pixels without adding any
// CPU readback path into QivPlayer's production AngleBackend or D3D11Compositor.
std::vector<uint8_t> read_texture_rgba_for_test(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    ID3D11Texture2D* tex,
    IDXGIKeyedMutex* km,
    uint32_t& out_w,
    uint32_t& out_h) {
    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    out_w = desc.Width;
    out_h = desc.Height;

    D3D11_TEXTURE2D_DESC staging_desc = desc;
    staging_desc.Usage = D3D11_USAGE_STAGING;
    staging_desc.BindFlags = 0;
    staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    staging_desc.MiscFlags = 0;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&staging_desc, nullptr, &staging))) {
        return {};
    }
    if (km != nullptr && km->AcquireSync(0, 1000) != S_OK) {
        return {};
    }
    context->CopyResource(staging.Get(), tex);
    if (km != nullptr) {
        (void)km->ReleaseSync(0);
    }
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        return {};
    }
    std::vector<uint8_t> pixels(static_cast<size_t>(out_w) * out_h * 4u);
    for (uint32_t y = 0; y < out_h; ++y) {
        std::memcpy(
            pixels.data() + static_cast<size_t>(y) * out_w * 4u,
            static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
            static_cast<size_t>(out_w) * 4u);
    }
    context->Unmap(staging.Get(), 0);
    return pixels;
}

} // namespace

TEST_CASE("AngleBackend returns clean diagnostic when ID3D11Device is null or ANGLE DLLs are absent", "[gfx][angle]") {
    qiv::gfx::FramePresenter presenter;

    // 1. Null device fails immediately before touching DLL search paths.
    auto null_res = qiv::gfx::AngleBackend::create(nullptr, &presenter);
    REQUIRE_FALSE(null_res.has_value());
    REQUIRE(null_res.error().find("null ID3D11Device") != std::string::npos);

    // 2. Real WARP software ID3D11Device exercises DLL search and fails cleanly when absent.
    Microsoft::WRL::ComPtr<ID3D11Device> warp_dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> warp_ctx;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL obtained = D3D_FEATURE_LEVEL_11_0;
    const HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        levels, 2, D3D11_SDK_VERSION, &warp_dev, &obtained, &warp_ctx);
    REQUIRE(SUCCEEDED(hr));
    REQUIRE(warp_dev != nullptr);

    auto absent_res = qiv::gfx::AngleBackend::create(
        warp_dev.Get(),
        &presenter,
        std::filesystem::path("Z:\\qiv_nonexistent_angle_dir_12345"));
    REQUIRE_FALSE(absent_res.has_value());
    REQUIRE(absent_res.error().find("unable to load ANGLE") != std::string::npos);
}

TEST_CASE("AngleBackend renders zero-copy D3D11 triangle via emugen, rejects invalid handles, and survives resize/minimize", "[gfx][angle][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer ANGLE Test";
    wcfg.width = 640;
    wcfg.height = 480;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto window = std::move(*win_res);

    auto sc_res = qiv::shell::D3D11SwapChain::create(window.hwnd(), 640, 480, false);
    REQUIRE(sc_res.has_value());
    auto swapchain = std::move(*sc_res);

    auto comp_res = qiv::shell::D3D11Compositor::create(swapchain.device());
    INFO((comp_res.has_value() ? std::string("OK") : comp_res.error()));
    REQUIRE(comp_res.has_value());
    auto compositor = std::move(*comp_res);

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(
        swapchain.device(), &presenter, {}, {}, qiv::gfx::ShaderDiskCache::kDefaultMaxBytes,
        {}, {}, qiv::gfx::AngleSubBackend::D3D11);
    INFO((angle_res.has_value() ? std::string("OK") : angle_res.error()));
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    REQUIRE(angle->gl_renderer_string().find("Direct3D11") != std::string::npos);
    REQUIRE(angle->cpu_readback_count() == 0u);

    constexpr uint32_t kRingCap = 256u * 1024u;
    struct alignas(64) RingBuf {
        std::byte bytes[sizeof(QivRingHeader) + kRingCap];
    };
    auto to_host_buf = std::make_unique<RingBuf>();
    auto from_host_buf = std::make_unique<RingBuf>();
    REQUIRE(qiv::abi::SpscRingView::init(to_host_buf->bytes, sizeof(to_host_buf->bytes)));
    REQUIRE(qiv::abi::SpscRingView::init(from_host_buf->bytes, sizeof(from_host_buf->bytes)));
    auto to_host = *qiv::abi::SpscRingView::attach(to_host_buf->bytes, sizeof(to_host_buf->bytes));
    auto from_host = *qiv::abi::SpscRingView::attach(from_host_buf->bytes, sizeof(from_host_buf->bytes));

    QivAsgContextHeader ctx_hdr{};
    ctx_hdr.magic = QIV_ASG_MAGIC;
    ctx_hdr.version = QIV_ASG_VERSION;
    HANDLE wake_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    REQUIRE(wake_ev != nullptr);
    std::atomic<bool> stop_flag{false};

    qiv::devices::AsgContextChannel channel(
        0u, &ctx_hdr, to_host, from_host, wake_ev, &stop_flag, [](uint32_t) {});

    auto factory = angle->create_session_factory();
    auto handler = factory(0u);
    REQUIRE(handler != nullptr);

    struct RenderThreadGuard {
        std::atomic<bool>& stop_flag;
        HANDLE wake_ev = nullptr;
        std::thread worker;
        ~RenderThreadGuard() {
            stop_flag.store(true, std::memory_order_release);
            if (wake_ev != nullptr) {
                SetEvent(wake_ev);
            }
            if (worker.joinable()) {
                worker.join();
            }
            if (wake_ev != nullptr) {
                CloseHandle(wake_ev);
                wake_ev = nullptr;
            }
        }
    };

    RenderThreadGuard rt_guard{
        stop_flag,
        wake_ev,
        std::thread([&]() { handler->run(channel); })};

    qiv::gfx::QivGuestRingIOStream guest_stream(
        to_host,
        from_host,
        [&]() { SetEvent(wake_ev); },
        nullptr);
    gfxstream::guest::ChecksumCalculator guest_cs{};
    renderControl_qiv_encoder_context_t rc_enc(&guest_stream, &guest_cs);
    egl_qiv_encoder_context_t egl_enc(&guest_stream, &guest_cs);
    gles2_qiv_encoder_context_t gl_enc(&guest_stream, &guest_cs);

    int32_t maj = 0;
    int32_t min = 0;
    REQUIRE(egl_enc.eglQivInitialize(&egl_enc, &maj, &min) == 1);
    REQUIRE(maj >= 1);

    uint32_t cfg = 0;
    REQUIRE(egl_enc.eglQivChooseConfig(&egl_enc, nullptr, 0u, &cfg, 1u) >= 1);
    REQUIRE(cfg != 0u);

    const uint32_t cb = rc_enc.rcCreateColorBuffer(&rc_enc, 256u, 256u, 0x1908u);
    REQUIRE(cb != 0u);
    const uint32_t surf = rc_enc.rcCreateWindowSurface(&rc_enc, cfg, 256u, 256u);
    REQUIRE(surf != 0u);
    REQUIRE(rc_enc.rcSetWindowColorBuffer(&rc_enc, surf, cb) == 0);
    const uint32_t ctx = rc_enc.rcCreateContext(&rc_enc, cfg, 0u, 3u);
    REQUIRE(ctx != 0u);
    REQUIRE(rc_enc.rcMakeCurrent(&rc_enc, ctx, surf, surf) == 0);

    // Compile ES 3.0 vertex + fragment shaders for a centered bright-green triangle.
    constexpr const char* kVs =
        "#version 300 es\n"
        "layout(location = 0) in vec2 aPos;\n"
        "void main() { gl_Position = vec4(aPos, 0.0, 1.0); }\n";
    constexpr const char* kFs =
        "#version 300 es\n"
        "precision mediump float;\n"
        "out vec4 oColor;\n"
        "void main() { oColor = vec4(0.0, 1.0, 0.0, 1.0); }\n";

    const GLuint vs = gl_enc.glCreateShader(&gl_enc, 0x8B31u);
    REQUIRE(vs != 0u);
    gl_enc.glShaderString(&gl_enc, vs, kVs, static_cast<GLsizei>(std::strlen(kVs)));
    gl_enc.glCompileShader(&gl_enc, vs);
    GLint ok = 0;
    gl_enc.glGetShaderiv(&gl_enc, vs, 0x8B81u, &ok);
    REQUIRE(ok == 1);

    const GLuint fs = gl_enc.glCreateShader(&gl_enc, 0x8B30u);
    REQUIRE(fs != 0u);
    gl_enc.glShaderString(&gl_enc, fs, kFs, static_cast<GLsizei>(std::strlen(kFs)));
    gl_enc.glCompileShader(&gl_enc, fs);
    ok = 0;
    gl_enc.glGetShaderiv(&gl_enc, fs, 0x8B81u, &ok);
    REQUIRE(ok == 1);

    const GLuint prog = gl_enc.glCreateProgram(&gl_enc);
    REQUIRE(prog != 0u);
    gl_enc.glAttachShader(&gl_enc, prog, vs);
    gl_enc.glAttachShader(&gl_enc, prog, fs);
    gl_enc.glLinkProgram(&gl_enc, prog);
    ok = 0;
    gl_enc.glGetProgramiv(&gl_enc, prog, 0x8B82u, &ok);
    REQUIRE(ok == 1);

    GLuint vao = 0;
    GLuint vbo = 0;
    gl_enc.glGenVertexArrays(&gl_enc, 1, &vao);
    gl_enc.glGenBuffers(&gl_enc, 1, &vbo);
    gl_enc.glBindVertexArray(&gl_enc, vao);
    gl_enc.glBindBuffer(&gl_enc, 0x8892u, vbo);
    const float verts[6] = {0.0f, 0.7f, -0.7f, -0.7f, 0.7f, -0.7f};
    gl_enc.glBufferData(&gl_enc, 0x8892u, sizeof(verts), verts, 0x88E4u);
    gl_enc.glEnableVertexAttribArray(&gl_enc, 0u);
    gl_enc.glVertexAttribPointerOffset(&gl_enc, 0u, 2, 0x1406u, 0u, 2 * sizeof(float), 0u);

    gl_enc.glViewport(&gl_enc, 0, 0, 256, 256);
    gl_enc.glClearColor(&gl_enc, 0.0f, 0.0f, 0.5f, 1.0f);
    gl_enc.glClear(&gl_enc, 0x00004000u);
    gl_enc.glUseProgram(&gl_enc, prog);
    gl_enc.glDrawArrays(&gl_enc, 0x0004u, 0, 3);
    REQUIRE(gl_enc.glGetError(&gl_enc) == 0u);
    REQUIRE(rc_enc.rcFlushWindowColorBuffer(&rc_enc, surf) == 0);

    REQUIRE(presenter.presented_frame_count() >= 1u);
    REQUIRE(angle->cpu_readback_count() == 0u);

    auto frame = presenter.latest();
    REQUIRE(frame.texture != nullptr);
    REQUIRE(frame.srv != nullptr);
    REQUIRE(frame.width == 256u);
    REQUIRE(frame.height == 256u);

    uint32_t rw = 0;
    uint32_t rh = 0;
    const auto pixels = read_texture_rgba_for_test(
        swapchain.device(), swapchain.context(), frame.texture.Get(), frame.keyed_mutex.Get(), rw, rh);
    REQUIRE(pixels.size() == 256u * 256u * 4u);

    // Center pixel (128, 128) is inside the bright-green triangle.
    const size_t center_off = (128u * 256u + 128u) * 4u;
    REQUIRE(pixels[center_off + 1u] > 200u); // Green
    REQUIRE(pixels[center_off + 0u] < 40u);  // Red
    REQUIRE(pixels[center_off + 2u] < 40u);  // Blue

    // Verify top-down orientation in ColorBuffer/PublishedFrame (apex y=+0.7 is at top row ~38,
    // base y=-0.7 is at bottom row ~217; frame.y_inverted must be false for top-down ColorBuffers).
    REQUIRE(!frame.y_inverted);
    const size_t apex_off = (56u * 256u + 128u) * 4u;
    REQUIRE(pixels[apex_off + 1u] > 200u);   // Near top apex -> Green
    const size_t top_left_off = (56u * 256u + 56u) * 4u;
    REQUIRE(pixels[top_left_off + 2u] > 100u); // Top-left outside apex -> Blue
    REQUIRE(pixels[top_left_off + 1u] < 40u);
    const size_t base_left_off = (204u * 256u + 64u) * 4u;
    REQUIRE(pixels[base_left_off + 1u] > 200u); // Bottom-left base -> Green

    // Corner pixel (4, 4) is dark blue clear color.
    const size_t corner_off = (4u * 256u + 4u) * 4u;
    REQUIRE(pixels[corner_off + 2u] > 100u); // Blue
    REQUIRE(pixels[corner_off + 1u] < 40u);  // Green

    // Review Focus #2: Invalid handles must fail cleanly without crashing.
    REQUIRE(rc_enc.rcSetWindowColorBuffer(&rc_enc, 9999u, 8888u) != 0);
    REQUIRE(rc_enc.rcFlushWindowColorBuffer(&rc_enc, 7777u) != 0);
    REQUIRE(rc_enc.rcMakeCurrent(&rc_enc, 6666u, 7777u, 7777u) != 0);
    rc_enc.rcDestroyContext(&rc_enc, 5555u);
    REQUIRE(gl_enc.glGetError(&gl_enc) == 0u);

    // Review Focus #3: Concurrent minimize (0x0) & resize during active rendering + compositing.
    const float clear_bg[4] = {0.05f, 0.05f, 0.1f, 1.0f};
    for (int i = 0; i < 30; ++i) {
        gl_enc.glClear(&gl_enc, 0x00004000u);
        gl_enc.glDrawArrays(&gl_enc, 0x0004u, 0, 3);
        REQUIRE(rc_enc.rcFlushWindowColorBuffer(&rc_enc, surf) == 0);

        if (i == 5) {
            REQUIRE(swapchain.resize(0, 0));
        } else if (i == 10) {
            REQUIRE(swapchain.resize(800, 600));
        } else if (i == 20) {
            REQUIRE(swapchain.resize(1280, 720));
        }

        auto f = presenter.latest();
        REQUIRE(f.srv != nullptr);
        swapchain.begin_frame(clear_bg);
        compositor.draw(
            swapchain.context(),
            f.srv.Get(),
            swapchain.width(),
            swapchain.height(),
            f.width,
            f.height,
            f.y_inverted,
            f.keyed_mutex.Get());
        const auto pstat = swapchain.present(false, true);
        REQUIRE(pstat != qiv::shell::PresentStatus::DeviceLost);
        REQUIRE(pstat != qiv::shell::PresentStatus::Error);
    }
    // Verify ANGLE's D3D11 state remained completely intact after 30 interleaved compositor draws.
    {
        auto f_after = presenter.latest();
        const auto post_pixels = read_texture_rgba_for_test(
            swapchain.device(), swapchain.context(), f_after.texture.Get(), f_after.keyed_mutex.Get(), rw, rh);
        REQUIRE(post_pixels.size() == 256u * 256u * 4u);
        REQUIRE(post_pixels[center_off + 1u] > 200u);
        REQUIRE(post_pixels[corner_off + 2u] > 100u);
    }
    REQUIRE(swapchain.device()->GetDeviceRemovedReason() == S_OK);

    rc_enc.rcMakeCurrent(&rc_enc, 0u, 0u, 0u);
    rc_enc.rcDestroyContext(&rc_enc, ctx);
    rc_enc.rcDestroyWindowSurface(&rc_enc, surf);
    rc_enc.rcDestroyColorBuffer(&rc_enc, cb);
    REQUIRE(egl_enc.eglQivTerminate(&egl_enc) == 1);
}

TEST_CASE("D3D11Compositor respects IDXGIKeyedMutex WAIT_TIMEOUT without releasing caller ownership", "[gfx][angle][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer KeyedMutex Timeout Test";
    wcfg.width = 256;
    wcfg.height = 256;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 256, 256, false);
    REQUIRE(sc_res.has_value());
    auto comp_res = qiv::shell::D3D11Compositor::create(sc_res->device());
    REQUIRE(comp_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(
        sc_res->device(), &presenter, {}, {}, qiv::gfx::ShaderDiskCache::kDefaultMaxBytes,
        {}, {}, qiv::gfx::AngleSubBackend::D3D11);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    const uint32_t surf = angle->create_window_surface(1u, 128u, 128u);
    const uint32_t ctx = angle->create_context(1u, 0u, 3u);
    uint32_t bound_ctx = 0u;
    uint32_t bound_surf = 0u;
    REQUIRE(angle->make_current(ctx, surf, surf, bound_ctx, bound_surf) == 0);
    angle->procs().glClearColor(0.0f, 1.0f, 0.0f, 1.0f);
    angle->procs().glClear(0x00004000u);
    REQUIRE(angle->flush_window_color_buffer(surf, bound_ctx) == 0);
    auto frame0 = presenter.latest();
    REQUIRE(frame0.srv != nullptr);
    REQUIRE(frame0.keyed_mutex != nullptr);

    // Rotate 2 more slots (3-slot ring: 0 -> 1 -> 2 -> 0) so ANGLE now actively holds slot 0's keyed mutex!
    REQUIRE(angle->flush_window_color_buffer(surf, bound_ctx) == 0);
    REQUIRE(angle->flush_window_color_buffer(surf, bound_ctx) == 0);

    // Create a scratch UI render target cleared to bright RED; compositor.draw() against slot 0
    // MUST hit WAIT_TIMEOUT (!= S_OK) and skip drawing, leaving the target RED (not GREEN).
    D3D11_TEXTURE2D_DESC rt_desc{};
    rt_desc.Width = 128;
    rt_desc.Height = 128;
    rt_desc.MipLevels = 1;
    rt_desc.ArraySize = 1;
    rt_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rt_desc.SampleDesc.Count = 1;
    rt_desc.Usage = D3D11_USAGE_DEFAULT;
    rt_desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> rt_tex;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
    REQUIRE(SUCCEEDED(sc_res->device()->CreateTexture2D(&rt_desc, nullptr, &rt_tex)));
    REQUIRE(SUCCEEDED(sc_res->device()->CreateRenderTargetView(rt_tex.Get(), nullptr, &rtv)));
    ID3D11RenderTargetView* rtv_ptr = rtv.Get();
    const float red_bg[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    D3D11_VIEWPORT vp{0.0f, 0.0f, 128.0f, 128.0f, 0.0f, 1.0f};
    sc_res->context()->OMSetRenderTargets(1, &rtv_ptr, nullptr);
    sc_res->context()->RSSetViewports(1, &vp);
    sc_res->context()->ClearRenderTargetView(rtv_ptr, red_bg);

    comp_res->draw(
        sc_res->context(), frame0.srv.Get(), 128u, 128u, frame0.width, frame0.height, frame0.y_inverted, frame0.keyed_mutex.Get());

    uint32_t rw = 0u, rh = 0u;
    const auto px = read_texture_rgba_for_test(sc_res->device(), sc_res->context(), rt_tex.Get(), nullptr, rw, rh);
    REQUIRE(px.size() == 128u * 128u * 4u);
    const size_t mid = (64u * 128u + 64u) * 4u;
    REQUIRE(px[mid + 0u] > 200u); // Still RED
    REQUIRE(px[mid + 1u] < 40u);  // NOT overwritten GREEN!

    REQUIRE(angle->make_current(0u, 0u, 0u, bound_ctx, bound_surf) == 0);
    angle->destroy_context(ctx);
    angle->destroy_window_surface(surf);
}

TEST_CASE("AngleRenderSession enforces per-context handle isolation, bound surface resize, and non-deadlocking stop on full reply ring", "[gfx][angle][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Isolation & Stop Test";
    wcfg.width = 256;
    wcfg.height = 256;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 256, 256, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    constexpr uint32_t kFixtureCap = 4096u;
    struct SessionFixture {
        struct alignas(64) Buf {
            std::byte bytes[sizeof(QivRingHeader) + kFixtureCap];
        };
        std::unique_ptr<Buf> to_host_buf = std::make_unique<Buf>();
        std::unique_ptr<Buf> from_host_buf = std::make_unique<Buf>();
        QivAsgContextHeader hdr{};
        HANDLE wake_ev = nullptr;
        std::atomic<bool> stop_flag{false};
        std::atomic<bool> exited{false};
        std::optional<qiv::abi::SpscRingView> to_host;
        std::optional<qiv::abi::SpscRingView> from_host;
        std::unique_ptr<qiv::devices::AsgContextChannel> channel;
        std::unique_ptr<qiv::devices::IAsgContextHandler> handler;
        std::thread worker;

        SessionFixture(uint32_t id, qiv::gfx::AngleBackend& backend) {
            REQUIRE(qiv::abi::SpscRingView::init(to_host_buf->bytes, sizeof(to_host_buf->bytes)));
            REQUIRE(qiv::abi::SpscRingView::init(from_host_buf->bytes, sizeof(from_host_buf->bytes)));
            to_host = *qiv::abi::SpscRingView::attach(to_host_buf->bytes, sizeof(to_host_buf->bytes));
            from_host = *qiv::abi::SpscRingView::attach(from_host_buf->bytes, sizeof(from_host_buf->bytes));
            hdr.magic = QIV_ASG_MAGIC;
            hdr.version = QIV_ASG_VERSION;
            wake_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            REQUIRE(wake_ev != nullptr);
            channel = std::make_unique<qiv::devices::AsgContextChannel>(
                id, &hdr, *to_host, *from_host, wake_ev, &stop_flag, [](uint32_t) {});
            handler = backend.create_session_factory()(id);
            worker = std::thread([this]() {
                handler->run(*channel);
                exited.store(true, std::memory_order_release);
            });
        }

        void stop_and_join() {
            stop_flag.store(true, std::memory_order_release);
            SetEvent(wake_ev);
            if (worker.joinable()) {
                worker.join();
            }
            if (wake_ev != nullptr) {
                CloseHandle(wake_ev);
                wake_ev = nullptr;
            }
        }

        ~SessionFixture() { stop_and_join(); }
    };

    SessionFixture sess_a(0u, *angle);
    SessionFixture sess_b(1u, *angle);

    qiv::gfx::QivGuestRingIOStream stream_a(
        *sess_a.to_host, *sess_a.from_host, [&]() { SetEvent(sess_a.wake_ev); }, nullptr);
    gfxstream::guest::ChecksumCalculator cs_a{};
    renderControl_qiv_encoder_context_t rc_a(&stream_a, &cs_a);
    gles2_qiv_encoder_context_t gl_a(&stream_a, &cs_a);

    qiv::gfx::QivGuestRingIOStream stream_b(
        *sess_b.to_host, *sess_b.from_host, [&]() { SetEvent(sess_b.wake_ev); }, nullptr);
    gfxstream::guest::ChecksumCalculator cs_b{};
    renderControl_qiv_encoder_context_t rc_b(&stream_b, &cs_b);

    // Session A creates & binds its objects.
    const uint32_t cb_a = rc_a.rcCreateColorBuffer(&rc_a, 128u, 128u, 0x1908u);
    const uint32_t surf_a = rc_a.rcCreateWindowSurface(&rc_a, 1u, 128u, 128u);
    const uint32_t surf_a2 = rc_a.rcCreateWindowSurface(&rc_a, 1u, 64u, 64u);
    const uint32_t ctx_a = rc_a.rcCreateContext(&rc_a, 1u, 0u, 3u);
    REQUIRE(cb_a != 0u);
    REQUIRE(surf_a != 0u);
    REQUIRE(surf_a2 != 0u);
    REQUIRE(ctx_a != 0u);
    REQUIRE(rc_a.rcMakeCurrent(&rc_a, ctx_a, surf_a, surf_a) == 0);

    // I1: Session A flushing an UNBOUND surface must fail cleanly.
    REQUIRE(rc_a.rcFlushWindowColorBuffer(&rc_a, surf_a2) != 0);

    // I1: Session B must NOT be able to access or destroy Session A's handles!
    const uint32_t cb_b = rc_b.rcCreateColorBuffer(&rc_b, 64u, 64u, 0x1908u);
    REQUIRE(cb_b != 0u);
    REQUIRE(rc_b.rcSetWindowColorBuffer(&rc_b, surf_a, cb_b) != 0);
    REQUIRE(rc_b.rcMakeCurrent(&rc_b, ctx_a, surf_a, surf_a) != 0);
    REQUIRE(rc_b.rcFlushWindowColorBuffer(&rc_b, surf_a) != 0);
    rc_b.rcDestroyContext(&rc_b, ctx_a);
    rc_b.rcDestroyWindowSurface(&rc_b, surf_a);
    rc_b.rcDestroyColorBuffer(&rc_b, cb_a);
    REQUIRE(rc_b.rcGetRendererVersion(&rc_b) == 0x00030000);

    // Session A's objects must still be intact and renderable!
    gl_a.glClearColor(&gl_a, 0.0f, 1.0f, 0.0f, 1.0f);
    gl_a.glClear(&gl_a, 0x00004000u);
    REQUIRE(rc_a.rcFlushWindowColorBuffer(&rc_a, surf_a) == 0);

    // I1: Resizing a currently-bound surface via rcSetWindowColorBuffer must rebind cleanly.
    const uint32_t cb_resized = rc_a.rcCreateColorBuffer(&rc_a, 96u, 80u, 0x1908u);
    REQUIRE(cb_resized != 0u);
    REQUIRE(rc_a.rcSetWindowColorBuffer(&rc_a, surf_a, cb_resized) == 0);
    gl_a.glClearColor(&gl_a, 0.0f, 1.0f, 0.0f, 1.0f);
    gl_a.glClear(&gl_a, 0x00004000u);
    REQUIRE(rc_a.rcFlushWindowColorBuffer(&rc_a, surf_a) == 0);
    {
        auto f = presenter.latest();
        REQUIRE(f.width == 96u);
        REQUIRE(f.height == 80u);
        uint32_t rw = 0u, rh = 0u;
        const auto px = read_texture_rgba_for_test(
            sc_res->device(), sc_res->context(), f.texture.Get(), f.keyed_mutex.Get(), rw, rh);
        REQUIRE(px.size() == 96u * 80u * 4u);
        REQUIRE(px[1] > 200u);
    }

    // C3: Fill Session B's from_host ring completely without draining, then request stop.
    // Session B's RenderThread must abort promptly instead of deadlocking inside writeFully().
    const uint32_t get_ver_pkt[2] = {10000u, 8u}; // OP_rcGetRendererVersion (4-byte reply)
    // 4096-byte from_host ring holds 1023 4-byte replies (cap - 1 usable); push 1200 requests.
    uint32_t pushed = 0u;
    const auto fill_dl = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (pushed < 1200u && std::chrono::steady_clock::now() < fill_dl) {
        bool ring = false;
        if (sess_b.to_host->push(std::as_bytes(std::span<const uint32_t>(get_ver_pkt, 2u)), ring)) {
            ++pushed;
            SetEvent(sess_b.wake_ev);
        } else {
            if (sess_b.from_host->writable_bytes() < 4u) {
                break;
            }
            std::this_thread::yield();
        }
    }
    while (sess_b.from_host->writable_bytes() >= 4u && std::chrono::steady_clock::now() < fill_dl) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(sess_b.from_host->writable_bytes() < 4u);

    sess_b.stop_flag.store(true, std::memory_order_release);
    SetEvent(sess_b.wake_ev);
    const auto stop_dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
    while (!sess_b.exited.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < stop_dl) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const bool stopped_while_full = sess_b.exited.load(std::memory_order_acquire);
    if (!stopped_while_full) {
        // Drain from_host only so the RED test can join cleanly without leaking the thread.
        std::byte sink[512];
        while (!sess_b.exited.load(std::memory_order_acquire)) {
            (void)sess_b.from_host->pop(sink);
            std::this_thread::yield();
        }
    }
    REQUIRE(stopped_while_full);
}

TEST_CASE("Cross-process ColorBuffer refcounting, EGLImageKHR interop, rcPostColorBuffer, SIGKILL survival, and SW-lock bounds", "[gfx][angle][f3][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase4 Cross-Process EGLImage Test";
    wcfg.width = 256;
    wcfg.height = 256;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 256, 256, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter);
    INFO((angle_res.has_value() ? std::string("OK") : angle_res.error()));
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    constexpr uint32_t kCap = 128u * 1024u;
    struct ProcSession {
        struct alignas(64) Buf {
            std::byte bytes[sizeof(QivRingHeader) + kCap];
        };
        std::unique_ptr<Buf> to_host_buf = std::make_unique<Buf>();
        std::unique_ptr<Buf> from_host_buf = std::make_unique<Buf>();
        QivAsgContextHeader hdr{};
        HANDLE wake_ev = nullptr;
        std::atomic<bool> stop_flag{false};
        std::optional<qiv::abi::SpscRingView> to_host;
        std::optional<qiv::abi::SpscRingView> from_host;
        std::unique_ptr<qiv::devices::AsgContextChannel> channel;
        std::unique_ptr<qiv::devices::IAsgContextHandler> handler;
        std::thread worker;

        ProcSession(uint32_t id, qiv::gfx::AngleBackend& backend) {
            REQUIRE(qiv::abi::SpscRingView::init(to_host_buf->bytes, sizeof(to_host_buf->bytes)));
            REQUIRE(qiv::abi::SpscRingView::init(from_host_buf->bytes, sizeof(from_host_buf->bytes)));
            to_host = *qiv::abi::SpscRingView::attach(to_host_buf->bytes, sizeof(to_host_buf->bytes));
            from_host = *qiv::abi::SpscRingView::attach(from_host_buf->bytes, sizeof(from_host_buf->bytes));
            hdr.magic = QIV_ASG_MAGIC;
            hdr.version = QIV_ASG_VERSION;
            wake_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            REQUIRE(wake_ev != nullptr);
            channel = std::make_unique<qiv::devices::AsgContextChannel>(
                id, &hdr, *to_host, *from_host, wake_ev, &stop_flag, [](uint32_t) {});
            handler = backend.create_session_factory()(id);
            worker = std::thread([this]() { handler->run(*channel); });
        }

        void kill() {
            stop_flag.store(true, std::memory_order_release);
            if (wake_ev != nullptr) {
                SetEvent(wake_ev);
            }
            if (worker.joinable()) {
                worker.join();
            }
            if (wake_ev != nullptr) {
                CloseHandle(wake_ev);
                wake_ev = nullptr;
            }
        }
        ~ProcSession() { kill(); }
    };

    auto app_proc = std::make_unique<ProcSession>(10u, *angle);
    ProcSession sf_proc(11u, *angle);

    qiv::gfx::QivGuestRingIOStream app_stream(
        *app_proc->to_host, *app_proc->from_host, [&]() { SetEvent(app_proc->wake_ev); }, nullptr);
    gfxstream::guest::ChecksumCalculator app_cs{};
    renderControl_qiv_encoder_context_t app_rc(&app_stream, &app_cs);
    gles2_qiv_encoder_context_t app_gl(&app_stream, &app_cs);

    qiv::gfx::QivGuestRingIOStream sf_stream(
        *sf_proc.to_host, *sf_proc.from_host, [&]() { SetEvent(sf_proc.wake_ev); }, nullptr);
    gfxstream::guest::ChecksumCalculator sf_cs{};
    renderControl_qiv_encoder_context_t sf_rc(&sf_stream, &sf_cs);
    egl_qiv_encoder_context_t sf_egl(&sf_stream, &sf_cs);
    gles2_qiv_encoder_context_t sf_gl(&sf_stream, &sf_cs);

    // 1. App (Session A) creates cb_app (128x128) with a 128-bit capability token, binds it, and renders bright RED.
    qiv::gfx::ColorBufferToken cb_app_tok{};
    const uint32_t cb_app = app_rc.rcCreateColorBufferQiv(
        &app_rc, 128u, 128u, 0x1908u, 0u, cb_app_tok.bytes.data(), static_cast<uint32_t>(cb_app_tok.bytes.size()));
    REQUIRE(cb_app != 0u);
    REQUIRE_FALSE(qiv::gfx::token_is_zero(cb_app_tok));
    const uint32_t surf_a = app_rc.rcCreateWindowSurface(&app_rc, 1u, 128u, 128u);
    const uint32_t ctx_a = app_rc.rcCreateContext(&app_rc, 1u, 0u, 3u);
    REQUIRE(surf_a != 0u);
    REQUIRE(ctx_a != 0u);
    REQUIRE(app_rc.rcSetWindowColorBuffer(&app_rc, surf_a, cb_app) == 0);
    REQUIRE(app_rc.rcMakeCurrent(&app_rc, ctx_a, surf_a, surf_a) == 0);
    app_gl.glViewport(&app_gl, 0, 0, 128, 128);
    app_gl.glClearColor(&app_gl, 1.0f, 0.0f, 0.0f, 1.0f);
    app_gl.glClear(&app_gl, 0x00004000u);
    REQUIRE(app_rc.rcFlushWindowColorBuffer(&app_rc, surf_a) == 0);

    // 1b. S1.4 capability checks: authorize_color_buffer, RNG failure, missing-id non-strikes,
    //     legacy open failure, 1-bit-flipped token failure, and 3-strike session kill.
    qiv::gfx::ColorBufferToken flipped_tok = cb_app_tok;
    flipped_tok.bytes[7] ^= 0x01u;
    const qiv::gfx::ColorBufferToken zero_tok{};

    REQUIRE(angle->authorize_color_buffer(cb_app, cb_app_tok) == qiv::gfx::ColorBufferAuthResult::Ok);
    REQUIRE(angle->authorize_color_buffer(cb_app, flipped_tok) == qiv::gfx::ColorBufferAuthResult::AccessDenied);
    REQUIRE(angle->authorize_color_buffer(cb_app, zero_tok) == qiv::gfx::ColorBufferAuthResult::AccessDenied);
    REQUIRE(angle->authorize_color_buffer(999999u, cb_app_tok) == qiv::gfx::ColorBufferAuthResult::NotFound);
    REQUIRE(angle->color_buffer_count() == 1u); // authorize_color_buffer does not alter ref_count

    {
        auto failing_rng = [](qiv::gfx::ColorBufferToken&) noexcept -> bool { return false; };
        angle->set_token_rng_for_testing(failing_rng);
        qiv::gfx::ColorBufferToken out_tok{};
        out_tok.bytes.fill(0xAAu);
        REQUIRE(angle->create_color_buffer(32u, 32u, 0x1908u, 0ULL, {}, 0u, &out_tok) == 0u);
        REQUIRE(qiv::gfx::token_is_zero(out_tok));
        angle->set_token_rng_for_testing(nullptr);
    }

    {
        ProcSession attacker_proc(12u, *angle);
        qiv::gfx::QivGuestRingIOStream atk_stream(
            *attacker_proc.to_host,
            *attacker_proc.from_host,
            [&]() { SetEvent(attacker_proc.wake_ev); },
            nullptr);
        gfxstream::guest::ChecksumCalculator atk_cs{};
        renderControl_qiv_encoder_context_t atk_rc(&atk_stream, &atk_cs);

        // Missing ColorBuffer returns -2 (ENOENT) and NEVER counts toward the 3-strike session kill.
        for (uint32_t i = 0u; i < 6u; ++i) {
            REQUIRE(atk_rc.rcOpenColorBufferQiv(&atk_rc, 999999u, flipped_tok.bytes.data(), 16u) == -2);
        }
        REQUIRE(atk_rc.rcGetRendererVersion(&atk_rc) == 0x00030000);
        REQUIRE(std::atomic_ref<uint32_t>(attacker_proc.hdr.state).load(std::memory_order_acquire) !=
                QIV_ASG_CTX_STATE_ERROR);

        // Strike 1: legacy tokenless rcOpenColorBuffer MUST always fail with -13.
        REQUIRE(atk_rc.rcOpenColorBuffer(&atk_rc, cb_app) == -13);
        REQUIRE(atk_rc.rcGetRendererVersion(&atk_rc) == 0x00030000);

        // Strike 2: 1-bit-flipped token MUST fail with -13 without granting access.
        REQUIRE(atk_rc.rcOpenColorBufferQiv(&atk_rc, cb_app, flipped_tok.bytes.data(), 16u) == -13);
        REQUIRE(atk_rc.rcGetRendererVersion(&atk_rc) == 0x00030000);

        // Strike 3: all-zero token MUST fail with -13 and terminate the offending session.
        REQUIRE(atk_rc.rcOpenColorBufferQiv(&atk_rc, cb_app, zero_tok.bytes.data(), 16u) == -13);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::atomic_ref<uint32_t>(attacker_proc.hdr.state).load(std::memory_order_acquire) !=
                   QIV_ASG_CTX_STATE_ERROR &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(std::atomic_ref<uint32_t>(attacker_proc.hdr.state).load(std::memory_order_acquire) ==
                QIV_ASG_CTX_STATE_ERROR);
        REQUIRE(std::atomic_ref<uint32_t>(attacker_proc.hdr.host_error).load(std::memory_order_acquire) == 1u);
    }

    // 2. SurfaceFlinger (Session B) imports cb_app via rcOpenColorBufferQiv + EGLImageKHR,
    //    swizzles RED->GREEN in a shader into cb_sf, and posts cb_sf via rcPostColorBuffer!
    REQUIRE(sf_rc.rcOpenColorBufferQiv(&sf_rc, cb_app, cb_app_tok.bytes.data(), 16u) == 0);
    const uint32_t img_app = sf_egl.eglQivCreateImageFromColorBuffer(&sf_egl, cb_app);
    REQUIRE(img_app != 0u);

    const uint32_t cb_sf = sf_rc.rcCreateColorBuffer(&sf_rc, 128u, 128u, 0x1908u);
    const uint32_t surf_b = sf_rc.rcCreateWindowSurface(&sf_rc, 1u, 128u, 128u);
    const uint32_t ctx_b = sf_rc.rcCreateContext(&sf_rc, 1u, 0u, 3u);
    REQUIRE(cb_sf != 0u);
    REQUIRE(surf_b != 0u);
    REQUIRE(ctx_b != 0u);
    REQUIRE(sf_rc.rcSetWindowColorBuffer(&sf_rc, surf_b, cb_sf) == 0);
    REQUIRE(sf_rc.rcMakeCurrent(&sf_rc, ctx_b, surf_b, surf_b) == 0);

    constexpr const char* kQuadVs =
        "#version 300 es\n"
        "layout(location = 0) in vec2 aPos;\n"
        "out vec2 vUv;\n"
        "void main() { vUv = aPos * 0.5 + 0.5; gl_Position = vec4(aPos, 0.0, 1.0); }\n";
    constexpr const char* kSwizzleFs =
        "#version 300 es\n"
        "precision mediump float;\n"
        "in vec2 vUv;\n"
        "uniform sampler2D uTex;\n"
        "out vec4 oColor;\n"
        "void main() { vec4 c = texture(uTex, vUv); oColor = vec4(0.0, c.r, 0.0, 1.0); }\n";

    const GLuint vs = sf_gl.glCreateShader(&sf_gl, 0x8B31u);
    sf_gl.glShaderString(&sf_gl, vs, kQuadVs, static_cast<GLsizei>(std::strlen(kQuadVs)));
    sf_gl.glCompileShader(&sf_gl, vs);
    const GLuint fs = sf_gl.glCreateShader(&sf_gl, 0x8B30u);
    sf_gl.glShaderString(&sf_gl, fs, kSwizzleFs, static_cast<GLsizei>(std::strlen(kSwizzleFs)));
    sf_gl.glCompileShader(&sf_gl, fs);
    const GLuint prog = sf_gl.glCreateProgram(&sf_gl);
    sf_gl.glAttachShader(&sf_gl, prog, vs);
    sf_gl.glAttachShader(&sf_gl, prog, fs);
    sf_gl.glLinkProgram(&sf_gl, prog);
    GLint linked = 0;
    sf_gl.glGetProgramiv(&sf_gl, prog, 0x8B82u, &linked);
    REQUIRE(linked == 1);

    GLuint tex = 0;
    sf_gl.glGenTextures(&sf_gl, 1, &tex);
    REQUIRE(tex != 0u);
    sf_gl.glActiveTexture(&sf_gl, 0x84C0u /*GL_TEXTURE0*/);
    sf_gl.glBindTexture(&sf_gl, 0x0DE1u /*GL_TEXTURE_2D*/, tex);
    sf_gl.glTexParameteri(&sf_gl, 0x0DE1u /*GL_TEXTURE_2D*/, 0x2801u /*GL_TEXTURE_MIN_FILTER*/, 0x2600 /*GL_NEAREST*/);
    sf_gl.glTexParameteri(&sf_gl, 0x0DE1u /*GL_TEXTURE_2D*/, 0x2800u /*GL_TEXTURE_MAG_FILTER*/, 0x2600 /*GL_NEAREST*/);
    sf_gl.glEGLImageTargetTexture2DOES(&sf_gl, 0x0DE1u, img_app);

    GLuint vao = 0;
    GLuint vbo = 0;
    sf_gl.glGenVertexArrays(&sf_gl, 1, &vao);
    sf_gl.glGenBuffers(&sf_gl, 1, &vbo);
    sf_gl.glBindVertexArray(&sf_gl, vao);
    sf_gl.glBindBuffer(&sf_gl, 0x8892u, vbo);
    const float quad[12] = {-1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, -1.0f, 1.0f, 1.0f, -1.0f, 1.0f, 1.0f};
    sf_gl.glBufferData(&sf_gl, 0x8892u, sizeof(quad), quad, 0x88E4u);
    sf_gl.glEnableVertexAttribArray(&sf_gl, 0u);
    sf_gl.glVertexAttribPointerOffset(&sf_gl, 0u, 2, 0x1406u, 0u, 2 * sizeof(float), 0u);

    auto draw_and_post = [&]() {
        sf_gl.glViewport(&sf_gl, 0, 0, 128, 128);
        sf_gl.glClearColor(&sf_gl, 0.0f, 0.0f, 0.0f, 1.0f);
        sf_gl.glClear(&sf_gl, 0x00004000u);
        sf_gl.glUseProgram(&sf_gl, prog);
        const GLint uloc = sf_gl.glGetUniformLocation(&sf_gl, prog, "uTex");
        sf_gl.glUniform1i(&sf_gl, uloc, 0);
        sf_gl.glDrawArrays(&sf_gl, 0x0004u, 0, 6);
        REQUIRE(sf_gl.glGetError(&sf_gl) == 0u);
        REQUIRE(sf_rc.rcFlushWindowColorBuffer(&sf_rc, surf_b) == 0);
        REQUIRE(sf_rc.rcPostColorBuffer(&sf_rc, cb_sf) == 0);
    };

    draw_and_post();
    REQUIRE(angle->cpu_readback_count() == 0u);
    {
        auto f = presenter.latest();
        REQUIRE(f.texture != nullptr);
        REQUIRE(f.width == 128u);
        REQUIRE(f.height == 128u);
        uint32_t rw = 0u, rh = 0u;
        const auto px = read_texture_rgba_for_test(
            sc_res->device(), sc_res->context(), f.texture.Get(), f.keyed_mutex.Get(), rw, rh);
        REQUIRE(px.size() == 128u * 128u * 4u);
        const size_t mid = (64u * 128u + 64u) * 4u;
        REQUIRE(px[mid + 1u] > 200u); // Swizzled GREEN from App's RED!
        REQUIRE(px[mid + 0u] < 40u);
        REQUIRE(px[mid + 2u] < 40u);
    }

    // 3. Review Focus #2: Abruptly SIGKILL Session A while Session B holds cb_app + img_app!
    app_proc->kill();
    app_proc.reset();

    // Session B must STILL sample cb_app cleanly without UAF and produce GREEN!
    draw_and_post();
    {
        auto f = presenter.latest();
        uint32_t rw = 0u, rh = 0u;
        const auto px = read_texture_rgba_for_test(
            sc_res->device(), sc_res->context(), f.texture.Get(), f.keyed_mutex.Get(), rw, rh);
        REQUIRE(px.size() == 128u * 128u * 4u);
        const size_t mid = (64u * 128u + 64u) * 4u;
        REQUIRE(px[mid + 1u] > 200u);
    }

    // 4. Sync fence round-trip + SW-lock rcUpdateColorBuffer/rcReadColorBuffer + overflow guard.
    const uint64_t sync = sf_rc.rcCreateSync(&sf_rc);
    REQUIRE(sync != 0ULL);
    REQUIRE(sf_rc.rcClientWaitSync(&sf_rc, sync, 1000000000ULL) == 1);
    sf_rc.rcDestroySync(&sf_rc, sync);

    std::vector<uint8_t> patch(4u * 4u * 4u, 0u);
    for (size_t i = 0; i < 16u; ++i) {
        patch[i * 4u + 0u] = 0xAAu;
        patch[i * 4u + 1u] = 0x55u;
        patch[i * 4u + 2u] = 0xCCu;
        patch[i * 4u + 3u] = 0xFFu;
    }
    REQUIRE(sf_rc.rcUpdateColorBuffer(
                &sf_rc, cb_sf, 8u, 8u, 4u, 4u, 0x1908u, 0x1401u, patch.data(),
                static_cast<uint32_t>(patch.size())) == 0);
    std::vector<uint8_t> readback(patch.size(), 0u);
    REQUIRE(sf_rc.rcReadColorBuffer(
                &sf_rc, cb_sf, 8u, 8u, 4u, 4u, 0x1908u, 0x1401u, readback.data(),
                static_cast<uint32_t>(readback.size())) == 0);
    REQUIRE(readback == patch);
    REQUIRE(angle->cpu_readback_count() == 0u);
    REQUIRE(angle->sw_lock_readback_count() >= 1u);

    // Overflowing coordinates (0xFFFFFFF0 + 32 wraps 32-bit!) MUST be rejected cleanly!
    REQUIRE(sf_rc.rcUpdateColorBuffer(
                &sf_rc, cb_sf, 0xFFFFFFF0u, 0u, 32u, 1u, 0x1908u, 0x1401u,
                patch.data(), static_cast<uint32_t>(patch.size())) != 0);
    REQUIRE(sf_rc.rcReadColorBuffer(
                &sf_rc, cb_sf, 0xFFFFFFF0u, 0u, 32u, 1u, 0x1908u, 0x1401u,
                readback.data(), static_cast<uint32_t>(readback.size())) != 0);

    // 5. Release Session B's image + ref on cb_app -> active refcount drops to 0, while
    //    deferred Binder-handoff grace window lets an in-flight receiver (e.g. Quickstep
    //    TaskSnapshot.writeToParcel) resurrect cb_app with intact pixels before expiry!
    REQUIRE(sf_egl.eglQivDestroyImage(&sf_egl, img_app) == 1);
    sf_rc.rcCloseColorBuffer(&sf_rc, cb_app);
    REQUIRE(sf_rc.rcGetRendererVersion(&sf_rc) == 0x00030000);
    REQUIRE(angle->color_buffer_count() == 1u); // Only cb_sf remains active

    // Wrong token on dormant buffer MUST fail with -13 WITHOUT resurrecting it!
    REQUIRE(sf_rc.rcOpenColorBufferQiv(&sf_rc, cb_app, flipped_tok.bytes.data(), 16u) == -13);
    REQUIRE(angle->color_buffer_count() == 1u);

    // Simulate Quickstep unflatten() calling importBuffer() with the valid token milliseconds after close.
    REQUIRE(sf_rc.rcOpenColorBufferQiv(&sf_rc, cb_app, cb_app_tok.bytes.data(), 16u) == 0);
    REQUIRE(angle->color_buffer_count() == 2u);
    std::vector<uint8_t> resurrected_px(4u * 4u * 4u, 0u);
    REQUIRE(sf_rc.rcReadColorBuffer(
                &sf_rc, cb_app, 64u, 64u, 4u, 4u, 0x1908u, 0x1401u, resurrected_px.data(),
                static_cast<uint32_t>(resurrected_px.size())) == 0);
    REQUIRE(resurrected_px[0] > 200u); // App's bright RED preserved across Binder handoff!
    REQUIRE(resurrected_px[1] < 40u);

    // Close receiver ref and expire dormant grace queue -> cb_app permanently reclaimed!
    sf_rc.rcCloseColorBuffer(&sf_rc, cb_app);
    REQUIRE(sf_rc.rcGetRendererVersion(&sf_rc) == 0x00030000);
    REQUIRE(angle->color_buffer_count() == 1u);
    angle->flush_dormant_color_buffers();
    REQUIRE(sf_rc.rcOpenColorBufferQiv(&sf_rc, cb_app, cb_app_tok.bytes.data(), 16u) == -2);

    sf_rc.rcMakeCurrent(&sf_rc, 0u, 0u, 0u);
    sf_rc.rcDestroyContext(&sf_rc, ctx_b);
    sf_rc.rcDestroyWindowSurface(&sf_rc, surf_b);
    sf_rc.rcDestroyColorBuffer(&sf_rc, cb_sf);
}

TEST_CASE("RenderThread blocks undersized glReadPixelsBuf/glTexImage2DBuf, adopts Gralloc ColorBuffers without leaks, and shares handles across same-tgid threads", "[gfx][angle][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase4 Security & Ownership Test";
    wcfg.width = 256;
    wcfg.height = 256;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 256, 256, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    constexpr uint32_t kCap = 128u * 1024u;
    struct PidSession {
        struct alignas(64) Buf {
            std::byte bytes[sizeof(QivRingHeader) + kCap];
        };
        std::unique_ptr<Buf> to_host_buf = std::make_unique<Buf>();
        std::unique_ptr<Buf> from_host_buf = std::make_unique<Buf>();
        QivAsgContextHeader hdr{};
        HANDLE wake_ev = nullptr;
        std::atomic<bool> stop_flag{false};
        std::optional<qiv::abi::SpscRingView> to_host;
        std::optional<qiv::abi::SpscRingView> from_host;
        std::unique_ptr<qiv::devices::AsgContextChannel> channel;
        std::unique_ptr<qiv::devices::IAsgContextHandler> handler;
        std::thread worker;

        PidSession(uint32_t id, uint64_t owner_pid, qiv::gfx::AngleBackend& backend) {
            REQUIRE(qiv::abi::SpscRingView::init(to_host_buf->bytes, sizeof(to_host_buf->bytes)));
            REQUIRE(qiv::abi::SpscRingView::init(from_host_buf->bytes, sizeof(from_host_buf->bytes)));
            to_host = *qiv::abi::SpscRingView::attach(to_host_buf->bytes, sizeof(to_host_buf->bytes));
            from_host = *qiv::abi::SpscRingView::attach(from_host_buf->bytes, sizeof(from_host_buf->bytes));
            hdr.magic = QIV_ASG_MAGIC;
            hdr.version = QIV_ASG_VERSION;
            wake_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            REQUIRE(wake_ev != nullptr);
            channel = std::make_unique<qiv::devices::AsgContextChannel>(
                id, &hdr, *to_host, *from_host, wake_ev, &stop_flag, [](uint32_t) {}, owner_pid);
            handler = backend.create_session_factory()(id);
            worker = std::thread([this]() { handler->run(*channel); });
        }

        void stop() {
            stop_flag.store(true, std::memory_order_release);
            if (wake_ev != nullptr) { SetEvent(wake_ev); }
            if (worker.joinable()) { worker.join(); }
            if (wake_ev != nullptr) { CloseHandle(wake_ev); wake_ev = nullptr; }
        }
        ~PidSession() { stop(); }
    };

    // 1. Gralloc pending-adopt ColorBuffer lifecycle (0 leaks after client closes!).
    PidSession alloc_sess(20u, /*owner_pid=*/1001ULL, *angle);
    PidSession proc_t1(21u, /*owner_pid=*/4242ULL, *angle);
    PidSession proc_t2(22u, /*owner_pid=*/4242ULL, *angle);
    PidSession other_proc(23u, /*owner_pid=*/9999ULL, *angle);

    qiv::gfx::QivGuestRingIOStream alloc_s(*alloc_sess.to_host, *alloc_sess.from_host, [&]() { SetEvent(alloc_sess.wake_ev); }, nullptr);
    qiv::gfx::QivGuestRingIOStream t1_s(*proc_t1.to_host, *proc_t1.from_host, [&]() { SetEvent(proc_t1.wake_ev); }, nullptr);
    qiv::gfx::QivGuestRingIOStream t2_s(*proc_t2.to_host, *proc_t2.from_host, [&]() { SetEvent(proc_t2.wake_ev); }, nullptr);
    qiv::gfx::QivGuestRingIOStream other_s(*other_proc.to_host, *other_proc.from_host, [&]() { SetEvent(other_proc.wake_ev); }, nullptr);

    gfxstream::guest::ChecksumCalculator cs{};
    renderControl_qiv_encoder_context_t alloc_rc(&alloc_s, &cs);
    renderControl_qiv_encoder_context_t t1_rc(&t1_s, &cs);
    egl_qiv_encoder_context_t t1_egl(&t1_s, &cs);
    gles2_qiv_encoder_context_t t1_gl(&t1_s, &cs);
    renderControl_qiv_encoder_context_t t2_rc(&t2_s, &cs);
    egl_qiv_encoder_context_t t2_egl(&t2_s, &cs);
    renderControl_qiv_encoder_context_t other_rc(&other_s, &cs);

    const uint32_t kPendingAdoptFmt = 0x1908u | qiv::gfx::AngleBackend::kColorBufferFlagPendingAdopt;
    REQUIRE(angle->color_buffer_count() == 0u);

    // Rollback test: allocator creates an unadopted CB; another process CANNOT destroy it; allocator CAN.
    const uint32_t cb_rollback = alloc_rc.rcCreateColorBuffer(&alloc_rc, 64u, 64u, kPendingAdoptFmt);
    REQUIRE(cb_rollback != 0u);
    REQUIRE(angle->color_buffer_count() == 1u);
    other_rc.rcDestroyColorBuffer(&other_rc, cb_rollback);
    REQUIRE(other_rc.rcGetRendererVersion(&other_rc) == 0x00030000);
    REQUIRE(angle->color_buffer_count() == 1u);
    alloc_rc.rcDestroyColorBuffer(&alloc_rc, cb_rollback);
    REQUIRE(alloc_rc.rcGetRendererVersion(&alloc_rc) == 0x00030000);
    REQUIRE(angle->color_buffer_count() == 0u);

    // Adoption + cross-thread same-tgid sharing test:
    // Allocator creates CB -> bad token MUST NOT adopt pending_adopt -> Thread 1 of PID 4242 opens
    // with token (adopts ref=1) & creates EGLImage -> Thread 2 destroys EGLImage and closes CB -> 0!
    qiv::gfx::ColorBufferToken cb_shared_tok{};
    const uint32_t cb_shared = alloc_rc.rcCreateColorBufferQiv(
        &alloc_rc, 64u, 64u, kPendingAdoptFmt, 0u, cb_shared_tok.bytes.data(), 16u);
    REQUIRE(cb_shared != 0u);
    REQUIRE_FALSE(qiv::gfx::token_is_zero(cb_shared_tok));
    REQUIRE(angle->color_buffer_count() == 1u);
    qiv::gfx::ColorBufferToken bad_shared_tok = cb_shared_tok;
    bad_shared_tok.bytes[0] ^= 0x80u;
    REQUIRE(other_rc.rcOpenColorBufferQiv(&other_rc, cb_shared, bad_shared_tok.bytes.data(), 16u) == -13);
    // Unadopted buffer is still pending_adopt, so valid open adopts ref=1 cleanly (does NOT bump to ref=2).
    REQUIRE(t1_rc.rcOpenColorBufferQiv(&t1_rc, cb_shared, cb_shared_tok.bytes.data(), 16u) == 0);
    const uint32_t img_shared = t1_egl.eglQivCreateImageFromColorBuffer(&t1_egl, cb_shared);
    REQUIRE(img_shared != 0u);
    // Unrelated PID 9999 MUST be blocked from destroying PID 4242's EGLImage.
    REQUIRE(other_rc.rcGetRendererVersion(&other_rc) == 0x00030000);
    // Thread 2 of SAME PID 4242 destroys the EGLImage & closes the ColorBuffer cleanly!
    REQUIRE(t2_egl.eglQivDestroyImage(&t2_egl, img_shared) == 1);
    t2_rc.rcCloseColorBuffer(&t2_rc, cb_shared);
    REQUIRE(t2_rc.rcGetRendererVersion(&t2_rc) == 0x00030000);
    REQUIRE(angle->color_buffer_count() == 0u);

    // 2. Host heap overflow / OOB read regression tests for glReadPixelsBuf & glTexImage2DBuf!
    const uint32_t cb_gl = t1_rc.rcCreateColorBuffer(&t1_rc, 64u, 64u, 0x1908u);
    const uint32_t surf_gl = t1_rc.rcCreateWindowSurface(&t1_rc, 1u, 64u, 64u);
    const uint32_t ctx_gl = t1_rc.rcCreateContext(&t1_rc, 1u, 0u, 3u);
    REQUIRE(t1_rc.rcSetWindowColorBuffer(&t1_rc, surf_gl, cb_gl) == 0);
    REQUIRE(t1_rc.rcMakeCurrent(&t1_rc, ctx_gl, surf_gl, surf_gl) == 0);

    t1_gl.glViewport(&t1_gl, 0, 0, 64, 64);
    t1_gl.glClearColor(&t1_gl, 0.25f, 0.5f, 0.75f, 1.0f);
    t1_gl.glClear(&t1_gl, 0x00004000u);

    // Malicious undersized glReadPixelsBuf (64x64 RGBA needs 16384 bytes; send 4096 bytes!)
    // MUST be rejected cleanly without overflowing the host reply buffer or incrementing sw_lock_readback_count!
    const uint64_t rb_before = angle->sw_lock_readback_count();
    std::vector<uint8_t> small_out(4096u, 0xEEu);
    t1_gl.glReadPixelsBuf(&t1_gl, 0, 0, 64, 64, 0x1908u, 0x1401u, small_out.data(), static_cast<uint32_t>(small_out.size()));
    REQUIRE(angle->sw_lock_readback_count() == rb_before);

    // Valid 4x4 RGBA8 glReadPixelsBuf (64 bytes) MUST succeed cleanly!
    std::vector<uint8_t> valid_out(4u * 4u * 4u, 0u);
    t1_gl.glReadPixelsBuf(&t1_gl, 0, 0, 4, 4, 0x1908u, 0x1401u, valid_out.data(), static_cast<uint32_t>(valid_out.size()));
    REQUIRE(angle->sw_lock_readback_count() == rb_before + 1u);
    REQUIRE(valid_out[3] == 255u); // Alpha == 1.0

    // Malicious undersized glTexImage2DBuf & glTexSubImage2DBuf (2048x2048 RGBA with 4 bytes!)
    // MUST be rejected cleanly without OOB reading host heap!
    GLuint tex = 0u;
    t1_gl.glGenTextures(&t1_gl, 1, &tex);
    t1_gl.glBindTexture(&t1_gl, 0x0DE1u, tex);
    const uint32_t tiny_px = 0xFFFFFFFFu;
    t1_gl.glTexImage2DBuf(&t1_gl, 0x0DE1u, 0, 0x1908, 2048, 2048, 0, 0x1908u, 0x1401u, &tiny_px, sizeof(tiny_px));
    t1_gl.glTexSubImage2DBuf(&t1_gl, 0x0DE1u, 0, 0, 0, 2048, 2048, 0x1908u, 0x1401u, &tiny_px, sizeof(tiny_px));
    REQUIRE(t1_gl.glGetError(&t1_gl) == 0u);

    // Bound PBO MUST also reject host heap pointer uploads/readbacks!
    GLuint pbo = 0u;
    t1_gl.glGenBuffers(&t1_gl, 1, &pbo);
    t1_gl.glBindBuffer(&t1_gl, 0x88EBu /*GL_PIXEL_PACK_BUFFER*/, pbo);
    t1_gl.glBufferData(&t1_gl, 0x88EBu, 64, nullptr, 0x88E4u);
    t1_gl.glReadPixelsBuf(&t1_gl, 0, 0, 4, 4, 0x1908u, 0x1401u, valid_out.data(), static_cast<uint32_t>(valid_out.size()));
    REQUIRE(angle->sw_lock_readback_count() == rb_before + 1u); // Rejected while PBO bound!
    t1_gl.glBindBuffer(&t1_gl, 0x88EBu, 0u);

    t1_rc.rcMakeCurrent(&t1_rc, 0u, 0u, 0u);
    t1_rc.rcDestroyContext(&t1_rc, ctx_gl);
    t1_rc.rcDestroyWindowSurface(&t1_rc, surf_gl);
    t1_rc.rcDestroyColorBuffer(&t1_rc, cb_gl);
    REQUIRE(t1_rc.rcGetRendererVersion(&t1_rc) == 0x00030000);
    REQUIRE(angle->color_buffer_count() == 0u);
    angle->flush_dormant_color_buffers();

    // S1.3: real AngleBackend per-uid quotas, on_behalf_uid enforcement, and release-not-close semantics.
    {
        qiv::gfx::AngleQuotaLimits tight{};
        tight.color_buffers = {6u, 2u, 2u};
        tight.window_surfaces = {6u, 2u, 2u};
        tight.gl_contexts = {6u, 2u, 2u};
        tight.egl_images = {6u, 2u, 2u};
        angle->set_quota_limits_for_testing(tight);

        const qiv::devices::GuestPrincipal sys_alloc{1000u, 100u};
        const qiv::devices::GuestPrincipal app_a{10100u, 200u};
        const qiv::devices::GuestPrincipal app_b{10101u, 201u};

        // System allocator naming app A charges app A; non-system caller naming app B or system is charged itself.
        const uint32_t cb_a1 = angle->create_color_buffer(32u, 32u, 0x1908u, 0ULL, sys_alloc, app_a.uid);
        REQUIRE(cb_a1 != 0u);
        const uint32_t cb_a2 = angle->create_color_buffer(32u, 32u, 0x1908u, 0ULL, app_a, app_b.uid);
        REQUIRE(cb_a2 != 0u);
        REQUIRE(angle->uid_usage(app_a.uid).color_buffers == 2u);
        REQUIRE(angle->uid_usage(app_b.uid).color_buffers == 0u);

        // App A is at its cap (2), while App B and System still succeed.
        REQUIRE(angle->create_color_buffer(32u, 32u, 0x1908u, 0ULL, app_a, sys_alloc.uid) == 0u);
        const uint32_t cb_b1 = angle->create_color_buffer(32u, 32u, 0x1908u, 0ULL, sys_alloc, app_b.uid);
        REQUIRE(cb_b1 != 0u);
        const uint32_t cb_sys1 = angle->create_color_buffer(32u, 32u, 0x1908u, 0ULL, sys_alloc, 0u);
        REQUIRE(cb_sys1 != 0u);

        // Closing an adopted ColorBuffer moves it to dormant without releasing quota until final erasure.
        angle->close_color_buffer(cb_b1);
        REQUIRE(angle->uid_usage(app_b.uid).color_buffers == 1u);
        // App A hitting its own cap must not evict App B's dormant ColorBuffer.
        REQUIRE(angle->create_color_buffer(32u, 32u, 0x1908u, 0ULL, app_a, 0u) == 0u);
        REQUIRE(angle->uid_usage(app_b.uid).color_buffers == 1u);
        angle->flush_dormant_color_buffers();
        REQUIRE(angle->uid_usage(app_b.uid).color_buffers == 0u);

        // Window surfaces, GL contexts, and EGL images each enforce per-uid caps and release on destroy.
        const uint32_t s_a1 = angle->create_window_surface(1u, 32u, 32u, app_a);
        const uint32_t s_a2 = angle->create_window_surface(1u, 32u, 32u, app_a);
        REQUIRE(s_a1 != 0u);
        REQUIRE(s_a2 != 0u);
        REQUIRE(angle->create_window_surface(1u, 32u, 32u, app_a) == 0u);
        const uint32_t s_b1 = angle->create_window_surface(1u, 32u, 32u, app_b);
        REQUIRE(s_b1 != 0u);

        const uint32_t c_a1 = angle->create_context(1u, 0u, 3u, app_a);
        const uint32_t c_a2 = angle->create_context(1u, 0u, 3u, app_a);
        REQUIRE(c_a1 != 0u);
        REQUIRE(c_a2 != 0u);
        REQUIRE(angle->create_context(1u, 0u, 3u, app_a) == 0u);
        const uint32_t c_b1 = angle->create_context(1u, 0u, 3u, app_b);
        REQUIRE(c_b1 != 0u);

        const uint32_t i_a1 = angle->create_image_from_color_buffer(cb_a1, app_a);
        const uint32_t i_a2 = angle->create_image_from_color_buffer(cb_a2, app_a);
        REQUIRE(i_a1 != 0u);
        REQUIRE(i_a2 != 0u);
        REQUIRE(angle->create_image_from_color_buffer(cb_a1, app_a) == 0u);
        const uint32_t i_b1 = angle->create_image_from_color_buffer(cb_sys1, app_b);
        REQUIRE(i_b1 != 0u);

        REQUIRE(angle->destroy_image(i_a1) == 1);
        REQUIRE(angle->destroy_image(i_a2) == 1);
        REQUIRE(angle->destroy_image(i_b1) == 1);
        angle->destroy_context(c_a1);
        angle->destroy_context(c_a2);
        angle->destroy_context(c_b1);
        angle->destroy_window_surface(s_a1);
        angle->destroy_window_surface(s_a2);
        angle->destroy_window_surface(s_b1);
        angle->close_color_buffer(cb_a1);
        angle->close_color_buffer(cb_a2);
        angle->close_color_buffer(cb_sys1);
        angle->flush_dormant_color_buffers();

        REQUIRE(angle->uid_usage(app_a.uid).empty());
        REQUIRE(angle->uid_usage(app_b.uid).empty());
        REQUIRE(angle->uid_usage(sys_alloc.uid).empty());
    }
}

TEST_CASE("AngleBackend maintains Android top-down ColorBuffer orientation across EGLSurface, EGLImage FBO, and SW update paths", "[gfx][angle][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Orientation Test";
    wcfg.width = 128;
    wcfg.height = 128;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 128, 128, false);
    REQUIRE(sc_res.has_value());
    auto comp_res = qiv::shell::D3D11Compositor::create(sc_res->device());
    REQUIRE(comp_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    // Offscreen UI render target so we can verify D3D11Compositor's exact top-to-bottom pixels.
    D3D11_TEXTURE2D_DESC rt_desc{};
    rt_desc.Width = 128;
    rt_desc.Height = 128;
    rt_desc.MipLevels = 1;
    rt_desc.ArraySize = 1;
    rt_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rt_desc.SampleDesc.Count = 1;
    rt_desc.Usage = D3D11_USAGE_DEFAULT;
    rt_desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> ui_rt;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> ui_rtv;
    REQUIRE(SUCCEEDED(sc_res->device()->CreateTexture2D(&rt_desc, nullptr, &ui_rt)));
    REQUIRE(SUCCEEDED(sc_res->device()->CreateRenderTargetView(ui_rt.Get(), nullptr, &ui_rtv)));

    auto composite_latest_and_read = [&]() -> std::vector<uint8_t> {
        auto frame = presenter.latest();
        REQUIRE(frame.srv != nullptr);
        REQUIRE(!frame.y_inverted);
        ID3D11RenderTargetView* rtv_ptr = ui_rtv.Get();
        const float bg[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        D3D11_VIEWPORT vp{0.0f, 0.0f, 128.0f, 128.0f, 0.0f, 1.0f};
        sc_res->context()->OMSetRenderTargets(1, &rtv_ptr, nullptr);
        sc_res->context()->RSSetViewports(1, &vp);
        sc_res->context()->ClearRenderTargetView(rtv_ptr, bg);
        comp_res->draw(
            sc_res->context(), frame.srv.Get(), 128u, 128u, frame.width, frame.height, frame.y_inverted, frame.keyed_mutex.Get());
        uint32_t rw = 0u, rh = 0u;
        return read_texture_rgba_for_test(sc_res->device(), sc_res->context(), ui_rt.Get(), nullptr, rw, rh);
    };

    const uint32_t cb_app = angle->create_color_buffer(128u, 128u, 0x1908u);
    const uint32_t surf_app = angle->create_window_surface(1u, 128u, 128u);
    const uint32_t ctx = angle->create_context(1u, 0u, 3u);
    REQUIRE(cb_app != 0u);
    REQUIRE(surf_app != 0u);
    REQUIRE(ctx != 0u);

    uint32_t bound_ctx = 0u;
    uint32_t bound_surf = 0u;
    REQUIRE(angle->set_window_color_buffer(surf_app, cb_app) == 0);
    REQUIRE(angle->make_current(ctx, surf_app, surf_app, bound_ctx, bound_surf) == 0);

    // 1. Android HWUI / EGLSurface path: draw RED (alpha=0.5) on OpenGL TOP (y=[64,128))
    //    and BLUE (alpha=1.0) on OpenGL BOTTOM (y=[0,64)).
    const auto& p = angle->procs();
    p.glViewport(0, 0, 128, 128);
    p.glEnable(0x0C11u /*GL_SCISSOR_TEST*/);
    p.glScissor(0, 64, 128, 64);
    p.glClearColor(1.0f, 0.0f, 0.0f, 0.5f);
    p.glClear(0x00004000u);
    p.glScissor(0, 0, 128, 64);
    p.glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
    p.glClear(0x00004000u);
    p.glDisable(0x0C11u);
    REQUIRE(angle->flush_window_color_buffer(surf_app, bound_ctx) == 0);
    REQUIRE(angle->cpu_readback_count() == 0u);

    // Verify ColorBuffer stores Android top-down pixels (row 16 = RED alpha~128, row 112 = BLUE alpha=255).
    std::vector<uint8_t> cb_cpu(128u * 128u * 4u, 0u);
    REQUIRE(angle->read_color_buffer(
                cb_app, 0u, 0u, 128u, 128u, 0x1908u, 0x1401u, cb_cpu.data(), static_cast<uint32_t>(cb_cpu.size())) == 0);
    const size_t top_px = (16u * 128u + 64u) * 4u;
    const size_t bot_px = (112u * 128u + 64u) * 4u;
    REQUIRE(cb_cpu[top_px + 0u] > 240u);
    REQUIRE(cb_cpu[top_px + 2u] < 15u);
    REQUIRE(cb_cpu[top_px + 3u] >= 120u);
    REQUIRE(cb_cpu[top_px + 3u] <= 136u);
    REQUIRE(cb_cpu[bot_px + 2u] > 240u);
    REQUIRE(cb_cpu[bot_px + 0u] < 15u);
    REQUIRE(cb_cpu[bot_px + 3u] == 255u);

    // Verify D3D11Compositor renders RED at top of Windows window and BLUE at bottom.
    const auto comp_app = composite_latest_and_read();
    REQUIRE(comp_app[top_px + 0u] > 240u);
    REQUIRE(comp_app[top_px + 2u] < 15u);
    REQUIRE(comp_app[bot_px + 2u] > 240u);
    REQUIRE(comp_app[bot_px + 0u] < 15u);

    // 2. SurfaceFlinger kTopLeft EGLImage FBO path: composite cb_app into the TOP 32 rows of cb_sf
    //    (GL FBO y=[0,32) -> D3D11 rows 0..31 = Android top, matching SkiaGLRenderEngine kTopLeft!)
    //    and GREEN on rows 32..127, then present via post_color_buffer().
    const uint32_t cb_sf = angle->create_color_buffer(128u, 128u, 0x1908u);
    REQUIRE(cb_sf != 0u);
    const uint32_t img_app = angle->create_image_from_color_buffer(cb_app);
    const uint32_t img_sf = angle->create_image_from_color_buffer(cb_sf);
    REQUIRE(img_app != 0u);
    REQUIRE(img_sf != 0u);

    GLuint tex_app = 0u, tex_sf = 0u, fbo_app = 0u, fbo_sf = 0u;
    p.glGenTextures(1, &tex_app);
    p.glGenTextures(1, &tex_sf);
    p.glBindTexture(0x0DE1u, tex_app);
    p.glEGLImageTargetTexture2DOES(0x0DE1u, angle->resolve_egl_image(img_app));
    p.glBindTexture(0x0DE1u, tex_sf);
    p.glEGLImageTargetTexture2DOES(0x0DE1u, angle->resolve_egl_image(img_sf));
    p.glGenFramebuffers(1, &fbo_app);
    p.glGenFramebuffers(1, &fbo_sf);
    p.glBindFramebuffer(0x8CA8u /*GL_READ_FRAMEBUFFER*/, fbo_app);
    p.glFramebufferTexture2D(0x8CA8u, 0x8CE0u, 0x0DE1u, tex_app, 0);
    p.glBindFramebuffer(0x8CA9u /*GL_DRAW_FRAMEBUFFER*/, fbo_sf);
    p.glFramebufferTexture2D(0x8CA9u, 0x8CE0u, 0x0DE1u, tex_sf, 0);
    p.glClearColor(0.0f, 1.0f, 0.0f, 1.0f);
    p.glClear(0x00004000u);
    // Copy top-down cb_app (src y=0..128) non-flipped into top strip of kTopLeft ClientTarget (dst y=0..32).
    p.glBlitFramebuffer(0, 0, 128, 128, 0, 0, 128, 32, 0x00004000u, 0x2600u);
    p.glBindFramebuffer(0x8CA8u, 0u);
    p.glBindFramebuffer(0x8CA9u, 0u);
    p.glDeleteFramebuffers(1, &fbo_app);
    p.glDeleteFramebuffers(1, &fbo_sf);
    p.glDeleteTextures(1, &tex_app);
    p.glDeleteTextures(1, &tex_sf);
    p.glFlush();

    REQUIRE(angle->post_color_buffer(cb_sf) == 0);
    const auto comp_sf = composite_latest_and_read();
    const size_t strip_top = (6u * 128u + 64u) * 4u;
    const size_t strip_bot = (26u * 128u + 64u) * 4u;
    const size_t body_px = (96u * 128u + 64u) * 4u;
    REQUIRE(comp_sf[strip_top + 0u] > 240u); // Top of StatusBar strip -> RED
    REQUIRE(comp_sf[strip_top + 1u] < 15u);
    REQUIRE(comp_sf[strip_bot + 2u] > 240u); // Bottom of StatusBar strip -> BLUE (right-side-up!)
    REQUIRE(comp_sf[strip_bot + 1u] < 15u);
    REQUIRE(comp_sf[body_px + 1u] > 240u);   // Lower display body -> GREEN
    REQUIRE(comp_sf[body_px + 0u] < 15u);

    // 3. SW Gralloc rcUpdateColorBuffer top-down upload -> post_color_buffer path.
    std::vector<uint8_t> sw_buf(128u * 128u * 4u, 0u);
    for (uint32_t y = 0u; y < 128u; ++y) {
        const bool upper = (y < 64u);
        for (uint32_t x = 0u; x < 128u; ++x) {
            const size_t off = (static_cast<size_t>(y) * 128u + x) * 4u;
            sw_buf[off + 0u] = 255u;
            sw_buf[off + 1u] = upper ? 255u : 0u;   // Top = YELLOW, Bottom = MAGENTA
            sw_buf[off + 2u] = upper ? 0u : 255u;
            sw_buf[off + 3u] = 255u;
        }
    }
    REQUIRE(angle->update_color_buffer(
                cb_sf, 0u, 0u, 128u, 128u, 0x1908u, 0x1401u, sw_buf.data(), static_cast<uint32_t>(sw_buf.size())) == 0);
    REQUIRE(angle->post_color_buffer(cb_sf) == 0);
    const auto comp_sw = composite_latest_and_read();
    REQUIRE(comp_sw[top_px + 0u] > 240u);
    REQUIRE(comp_sw[top_px + 1u] > 240u); // Top = YELLOW
    REQUIRE(comp_sw[top_px + 2u] < 15u);
    REQUIRE(comp_sw[bot_px + 0u] > 240u);
    REQUIRE(comp_sw[bot_px + 1u] < 15u);
    REQUIRE(comp_sw[bot_px + 2u] > 240u); // Bottom = MAGENTA

    REQUIRE(angle->cpu_readback_count() == 0u);

    REQUIRE(angle->make_current(0u, 0u, 0u, bound_ctx, bound_surf) == 0);
    REQUIRE(angle->destroy_image(img_app) == 1);
    REQUIRE(angle->destroy_image(img_sf) == 1);
    angle->destroy_context(ctx);
    angle->destroy_window_surface(surf_app);
    angle->destroy_color_buffer(cb_app);
    angle->destroy_color_buffer(cb_sf);
    REQUIRE(angle->color_buffer_count() == 0u);
}

TEST_CASE("AngleRenderSession supports EGL_KHR_surfaceless_context, PBO texture upload, glClearBufferfv, and 3D textures", "[gfx][angle][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Surfaceless & GLES3 Test";
    wcfg.width = 256;
    wcfg.height = 256;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 256, 256, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter);
    INFO((angle_res.has_value() ? std::string("OK") : angle_res.error()));
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    constexpr uint32_t kCap = 128u * 1024u;
    struct alignas(64) Buf {
        std::byte bytes[sizeof(QivRingHeader) + kCap];
    };
    auto to_host_buf = std::make_unique<Buf>();
    auto from_host_buf = std::make_unique<Buf>();
    REQUIRE(qiv::abi::SpscRingView::init(to_host_buf->bytes, sizeof(to_host_buf->bytes)));
    REQUIRE(qiv::abi::SpscRingView::init(from_host_buf->bytes, sizeof(from_host_buf->bytes)));
    auto to_host = *qiv::abi::SpscRingView::attach(to_host_buf->bytes, sizeof(to_host_buf->bytes));
    auto from_host = *qiv::abi::SpscRingView::attach(from_host_buf->bytes, sizeof(from_host_buf->bytes));

    QivAsgContextHeader hdr{};
    hdr.magic = QIV_ASG_MAGIC;
    hdr.version = QIV_ASG_VERSION;
    HANDLE wake_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    REQUIRE(wake_ev != nullptr);
    std::atomic<bool> stop_flag{false};
    qiv::devices::AsgContextChannel channel(
        0u, &hdr, to_host, from_host, wake_ev, &stop_flag, [](uint32_t) {});
    auto handler = angle->create_session_factory()(0u);
    std::thread worker([&]() { handler->run(channel); });

    auto cleanup_thread = [&]() {
        stop_flag.store(true, std::memory_order_release);
        SetEvent(wake_ev);
        if (worker.joinable()) {
            worker.join();
        }
        if (wake_ev != nullptr) {
            CloseHandle(wake_ev);
            wake_ev = nullptr;
        }
    };

    qiv::gfx::QivGuestRingIOStream stream(
        to_host, from_host, [&]() { SetEvent(wake_ev); }, nullptr);
    gfxstream::guest::ChecksumCalculator cs{};
    renderControl_qiv_encoder_context_t rc(&stream, &cs);
    egl_qiv_encoder_context_t egl(&stream, &cs);
    gles2_qiv_encoder_context_t gl(&stream, &cs);

    const uint32_t ctx = rc.rcCreateContext(&rc, 1u, 0u, 3u);
    const uint32_t cb = rc.rcCreateColorBuffer(&rc, 64u, 64u, 0x1908u);
    const uint32_t surf = rc.rcCreateWindowSurface(&rc, 1u, 64u, 64u);
    REQUIRE(ctx != 0u);
    REQUIRE(cb != 0u);
    REQUIRE(surf != 0u);

    // Half-surfaceless (draw != 0, read == 0) MUST fail cleanly per EGL_KHR_surfaceless_context.
    REQUIRE(rc.rcMakeCurrent(&rc, ctx, surf, 0u) != 0);
    REQUIRE(rc.rcMakeCurrent(&rc, ctx, 0u, surf) != 0);

    // Surfaceless MakeCurrent(ctx, 0, 0) MUST succeed (required by Chromium SharedContextState)!
    REQUIRE(rc.rcMakeCurrent(&rc, ctx, 0u, 0u) == 0);

    // Render into offscreen EGLImage FBO via glClearBufferfvBuf while surfaceless.
    const uint32_t img = egl.eglQivCreateImageFromColorBuffer(&egl, cb);
    REQUIRE(img != 0u);
    GLuint tex = 0u, fbo = 0u;
    gl.glGenTextures(&gl, 1, &tex);
    gl.glBindTexture(&gl, 0x0DE1u, tex);
    gl.glEGLImageTargetTexture2DOES(&gl, 0x0DE1u, img);
    gl.glGenFramebuffers(&gl, 1, &fbo);
    gl.glBindFramebuffer(&gl, 0x8D40u, fbo);
    gl.glFramebufferTexture2D(&gl, 0x8D40u, 0x8CE0u, 0x0DE1u, tex, 0);
    REQUIRE(gl.glCheckFramebufferStatus(&gl, 0x8D40u) == 0x8CD5u);
    const GLfloat teal[4] = {0.0f, 0.75f, 0.75f, 1.0f};
    gl.glClearBufferfvBuf(&gl, 0x1800u /*GL_COLOR*/, 0, 4, teal);

    // Upload a 4x4 magenta patch via GL_PIXEL_UNPACK_BUFFER (PBO offset mode).
    GLuint pbo = 0u;
    gl.glGenBuffers(&gl, 1, &pbo);
    gl.glBindBuffer(&gl, 0x88ECu /*GL_PIXEL_UNPACK_BUFFER*/, pbo);
    std::vector<uint8_t> patch(4u * 4u * 4u);
    for (size_t i = 0; i < patch.size(); i += 4u) {
        patch[i + 0u] = 255u;
        patch[i + 1u] = 0u;
        patch[i + 2u] = 255u;
        patch[i + 3u] = 255u;
    }
    gl.glBufferData(&gl, 0x88ECu, static_cast<GLsizeiptr>(patch.size()), patch.data(), 0x88E0u);
    gl.glTexSubImage2DOffset(&gl, 0x0DE1u, 0, 0, 0, 4, 4, 0x1908u, 0x1401u, 0u);
    gl.glBindBuffer(&gl, 0x88ECu, 0u);

    // Exercise 3D array texture storage + 64-bit integer query.
    GLuint tex3d = 0u;
    gl.glGenTextures(&gl, 1, &tex3d);
    gl.glBindTexture(&gl, 0x8C1Au /*GL_TEXTURE_2D_ARRAY*/, tex3d);
    gl.glTexStorage3D(&gl, 0x8C1Au /*GL_TEXTURE_2D_ARRAY*/, 1, 0x8058u /*GL_RGBA8*/, 8, 8, 2);
    GLint64 max_timeout = 0;
    gl.glGetInteger64vBuf(&gl, 0x9111u /*GL_MAX_SERVER_WAIT_TIMEOUT*/, 1, &max_timeout);
    REQUIRE(gl.glGetError(&gl) == 0u);
    gl.glFinish(&gl);

    std::vector<uint8_t> out(64u * 64u * 4u, 0u);
    REQUIRE(angle->read_color_buffer(
                cb, 0u, 0u, 64u, 64u, 0x1908u, 0x1401u, out.data(), static_cast<uint32_t>(out.size())) == 0);
    // Pixel (1,1) came from PBO magenta upload; pixel (32,32) came from glClearBufferfvBuf teal clear.
    const size_t pbo_px = (1u * 64u + 1u) * 4u;
    REQUIRE(out[pbo_px + 0u] > 240u);
    REQUIRE(out[pbo_px + 1u] < 15u);
    REQUIRE(out[pbo_px + 2u] > 240u);
    const size_t clr_px = (32u * 64u + 32u) * 4u;
    REQUIRE(out[clr_px + 0u] < 15u);
    REQUIRE(out[clr_px + 1u] > 180u);
    REQUIRE(out[clr_px + 2u] > 180u);

    // Exercise EGL_KHR_gl_texture_2D_image: wrap a GL_TEXTURE_2D from ctx in an EGLImage
    // and bind it into a separate non-shared context (Chromium CompoundImageBacking / DrDc pattern).
    GLuint src_tex = 0u;
    gl.glGenTextures(&gl, 1, &src_tex);
    gl.glBindTexture(&gl, 0x0DE1u, src_tex);
    gl.glTexStorage2D(&gl, 0x0DE1u, 1, 0x8058u /*GL_RGBA8*/, 4, 4);
    gl.glTexSubImage2DBuf(
        &gl, 0x0DE1u, 0, 0, 0, 4, 4, 0x1908u, 0x1401u, patch.data(), static_cast<uint32_t>(patch.size()));
    const uint32_t tex_img = egl.eglQivCreateImageFromTexture2D(&egl, ctx, src_tex, 0);
    REQUIRE(tex_img != 0u);

    const uint32_t ctx2 = rc.rcCreateContext(&rc, 1u, 0u, 3u);
    REQUIRE(ctx2 != 0u);
    REQUIRE(rc.rcMakeCurrent(&rc, ctx2, 0u, 0u) == 0);
    GLuint dst_tex = 0u, dst_fbo = 0u;
    gl.glGenTextures(&gl, 1, &dst_tex);
    gl.glBindTexture(&gl, 0x0DE1u, dst_tex);
    gl.glEGLImageTargetTexture2DOES(&gl, 0x0DE1u, tex_img);
    gl.glGenFramebuffers(&gl, 1, &dst_fbo);
    gl.glBindFramebuffer(&gl, 0x8D40u, dst_fbo);
    gl.glFramebufferTexture2D(&gl, 0x8D40u, 0x8CE0u, 0x0DE1u, dst_tex, 0);
    REQUIRE(gl.glCheckFramebufferStatus(&gl, 0x8D40u) == 0x8CD5u);
    std::vector<uint8_t> tex_rb(4u * 4u * 4u, 0u);
    gl.glReadPixelsBuf(&gl, 0, 0, 4, 4, 0x1908u, 0x1401u, tex_rb.data(), static_cast<uint32_t>(tex_rb.size()));
    REQUIRE(gl.glGetError(&gl) == 0u);
    REQUIRE(tex_rb[0] > 240u);
    REQUIRE(tex_rb[1] < 15u);
    REQUIRE(tex_rb[2] > 240u);
    REQUIRE(egl.eglQivDestroyImage(&egl, tex_img) == 1);
    rc.rcDestroyContext(&rc, ctx2);

    // Destroy bound surfaceless context cleanly (no EGL_BAD_ACCESS).
    rc.rcDestroyContext(&rc, ctx);
    REQUIRE(egl.eglQivDestroyImage(&egl, img) == 1);
    rc.rcDestroyWindowSurface(&rc, surf);
    rc.rcDestroyColorBuffer(&rc, cb);
    cleanup_thread();
}

TEST_CASE("AngleBackend bridges shared keyed-mutex texture copies to ColorBuffer zero-copy and unblocks waiters on completion or abort", "[gfx][angle][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Vk-to-Angle Bridge Test";
    wcfg.width = 128;
    wcfg.height = 128;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 128, 128, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter);
    INFO((angle_res.has_value() ? std::string("OK") : angle_res.error()));
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    constexpr uint32_t kWidth = 64u;
    constexpr uint32_t kHeight = 64u;
    qiv::gfx::ColorBufferToken cb_tok{};
    const uint32_t cb = angle->create_color_buffer(kWidth, kHeight, 0x1908u, 0ULL, {}, 0u, &cb_tok);
    REQUIRE(cb != 0u);
    REQUIRE_FALSE(qiv::gfx::token_is_zero(cb_tok));

    uint32_t q_w = 0u;
    uint32_t q_h = 0u;
    REQUIRE(angle->get_color_buffer_dimensions(cb, q_w, q_h));
    REQUIRE(q_w == kWidth);
    REQUIRE(q_h == kHeight);
    REQUIRE_FALSE(angle->get_color_buffer_dimensions(999999u, q_w, q_h));
    REQUIRE(q_w == 0u);
    REQUIRE(q_h == 0u);

    // Create a shared NT-handle keyed-mutex texture on ui_device_ (distinct from angle_device_)
    // filled with solid RGBA (0x22, 0xCC, 0x44, 0xFF).
    D3D11_TEXTURE2D_DESC td{};
    td.Width = kWidth;
    td.Height = kHeight;
    td.MipLevels = 1u;
    td.ArraySize = 1u;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc = {1u, 0u};
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> shared_tex;
    REQUIRE(SUCCEEDED(sc_res->device()->CreateTexture2D(&td, nullptr, &shared_tex)));
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> shared_km;
    REQUIRE(SUCCEEDED(shared_tex.As(&shared_km)));

    std::vector<uint8_t> solid_rgba(static_cast<size_t>(kWidth) * kHeight * 4u);
    for (size_t i = 0; i < solid_rgba.size(); i += 4u) {
        solid_rgba[i + 0u] = 0x22u;
        solid_rgba[i + 1u] = 0xCCu;
        solid_rgba[i + 2u] = 0x44u;
        solid_rgba[i + 3u] = 0xFFu;
    }
    REQUIRE(shared_km->AcquireSync(0u, 1000u) == S_OK);
    sc_res->context()->UpdateSubresource(
        shared_tex.Get(), 0u, nullptr, solid_rgba.data(), kWidth * 4u, 0u);
    sc_res->context()->Flush();
    REQUIRE(shared_km->ReleaseSync(0u) == S_OK);

    // 1. Mark pending, confirm wait_color_buffer_vk_copy() blocks on another thread until
    //    copy_vulkan_shared_to_color_buffer() completes, and verify GPU pixels with 0 CPU readbacks.
    const uint64_t ticket = angle->mark_color_buffer_vk_copy_pending(cb);
    REQUIRE(ticket > 0ULL);
    REQUIRE_FALSE(angle->wait_color_buffer_vk_copy(cb, 20u));

    std::atomic<bool> waiter_started{false};
    std::atomic<bool> waiter_finished{false};
    std::atomic<bool> waiter_ok{false};
    std::thread waiter([&]() {
        waiter_started.store(true, std::memory_order_release);
        const bool ok = angle->wait_color_buffer_vk_copy(cb, 5000u);
        waiter_ok.store(ok, std::memory_order_release);
        waiter_finished.store(true, std::memory_order_release);
    });

    while (!waiter_started.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    REQUIRE_FALSE(waiter_finished.load(std::memory_order_acquire));

    REQUIRE(angle->copy_vulkan_shared_to_color_buffer(cb, shared_tex.Get(), shared_km.Get(), ticket));
    waiter.join();
    REQUIRE(waiter_finished.load(std::memory_order_acquire));
    REQUIRE(waiter_ok.load(std::memory_order_acquire));
    REQUIRE(angle->cpu_readback_count() == 0u);

    // Verify ColorBuffer contents via zero-copy post_color_buffer() + UI staging check.
    REQUIRE(angle->post_color_buffer(cb) == 0);
    REQUIRE(angle->cpu_readback_count() == 0u);
    {
        auto frame = presenter.latest();
        REQUIRE(frame.texture != nullptr);
        REQUIRE(frame.width == kWidth);
        REQUIRE(frame.height == kHeight);
        uint32_t rw = 0u;
        uint32_t rh = 0u;
        const auto px = read_texture_rgba_for_test(
            sc_res->device(), sc_res->context(), frame.texture.Get(), frame.keyed_mutex.Get(), rw, rh);
        REQUIRE(px.size() == solid_rgba.size());
        const size_t mid = (32u * kWidth + 32u) * 4u;
        REQUIRE(px[mid + 0u] == 0x22u);
        REQUIRE(px[mid + 1u] == 0xCCu);
        REQUIRE(px[mid + 2u] == 0x44u);
        REQUIRE(px[mid + 3u] == 0xFFu);
    }

    // 2. Abort / cancellation via complete_color_buffer_vk_copy() unblocks waiters immediately.
    const uint64_t abort_ticket = angle->mark_color_buffer_vk_copy_pending(cb);
    REQUIRE(abort_ticket > ticket);

    std::atomic<bool> abort_started{false};
    std::atomic<bool> abort_finished{false};
    std::atomic<bool> abort_ok{false};
    std::thread abort_waiter([&]() {
        abort_started.store(true, std::memory_order_release);
        const bool ok = angle->wait_color_buffer_vk_copy(cb, 5000u);
        abort_ok.store(ok, std::memory_order_release);
        abort_finished.store(true, std::memory_order_release);
    });

    while (!abort_started.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    REQUIRE_FALSE(abort_finished.load(std::memory_order_acquire));

    const auto abort_t0 = std::chrono::steady_clock::now();
    angle->complete_color_buffer_vk_copy(cb, abort_ticket, false);
    abort_waiter.join();
    const auto abort_elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - abort_t0).count();
    REQUIRE(abort_finished.load(std::memory_order_acquire));
    REQUIRE(abort_ok.load(std::memory_order_acquire));
    REQUIRE(abort_elapsed_ms < 1000);

    // 3. Concurrent AngleRenderSession (holding angle_mutex_) calling rcPostColorBuffer +
    //    glEGLImageTargetTexture2DOES while a Vulkan copy is pending MUST NOT deadlock!
    {
        constexpr uint32_t kCap = 64u * 1024u;
        struct alignas(64) Buf {
            std::byte bytes[sizeof(QivRingHeader) + kCap];
        };
        auto to_host_buf = std::make_unique<Buf>();
        auto from_host_buf = std::make_unique<Buf>();
        REQUIRE(qiv::abi::SpscRingView::init(to_host_buf->bytes, sizeof(to_host_buf->bytes)));
        REQUIRE(qiv::abi::SpscRingView::init(from_host_buf->bytes, sizeof(from_host_buf->bytes)));
        auto to_host = *qiv::abi::SpscRingView::attach(to_host_buf->bytes, sizeof(to_host_buf->bytes));
        auto from_host = *qiv::abi::SpscRingView::attach(from_host_buf->bytes, sizeof(from_host_buf->bytes));

        QivAsgContextHeader hdr{};
        hdr.magic = QIV_ASG_MAGIC;
        hdr.version = QIV_ASG_VERSION;
        HANDLE wake_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        REQUIRE(wake_ev != nullptr);
        std::atomic<bool> stop_flag{false};
        qiv::devices::AsgContextChannel channel(
            30u, &hdr, to_host, from_host, wake_ev, &stop_flag, [](uint32_t) {});
        auto handler = angle->create_session_factory()(30u);
        std::thread rt_worker([&]() { handler->run(channel); });

        qiv::gfx::QivGuestRingIOStream stream(
            to_host, from_host, [&]() { SetEvent(wake_ev); }, nullptr);
        gfxstream::guest::ChecksumCalculator cs{};
        renderControl_qiv_encoder_context_t rc(&stream, &cs);
        egl_qiv_encoder_context_t egl(&stream, &cs);
        gles2_qiv_encoder_context_t gl(&stream, &cs);

        REQUIRE(rc.rcOpenColorBufferQiv(&rc, cb, cb_tok.bytes.data(), 16u) == 0);
        const uint32_t img = egl.eglQivCreateImageFromColorBuffer(&egl, cb);
        REQUIRE(img != 0u);
        const uint32_t ctx = rc.rcCreateContext(&rc, 1u, 0u, 3u);
        REQUIRE(ctx != 0u);
        REQUIRE(rc.rcMakeCurrent(&rc, ctx, 0u, 0u) == 0);
        GLuint gl_tex = 0u;
        gl.glGenTextures(&gl, 1, &gl_tex);
        gl.glBindTexture(&gl, 0x0DE1u, gl_tex);

        // Update shared_tex to a distinct color (0x11, 0x88, 0xEE, 0xFF), mark pending,
        // issue rcPostColorBuffer from AngleRenderSession while copy runs on another thread.
        std::vector<uint8_t> blue_rgba(static_cast<size_t>(kWidth) * kHeight * 4u);
        for (size_t i = 0; i < blue_rgba.size(); i += 4u) {
            blue_rgba[i + 0u] = 0x11u;
            blue_rgba[i + 1u] = 0x88u;
            blue_rgba[i + 2u] = 0xEEu;
            blue_rgba[i + 3u] = 0xFFu;
        }
        REQUIRE(shared_km->AcquireSync(0u, 1000u) == S_OK);
        sc_res->context()->UpdateSubresource(
            shared_tex.Get(), 0u, nullptr, blue_rgba.data(), kWidth * 4u, 0u);
        sc_res->context()->Flush();
        REQUIRE(shared_km->ReleaseSync(0u) == S_OK);

        const uint64_t t_rt = angle->mark_color_buffer_vk_copy_pending(cb);
        REQUIRE(t_rt > abort_ticket);
        // S2.7 contract: RenderThread / compositor consumers never wait on a pending Vulkan copy.
        REQUIRE(rc.rcPostColorBuffer(&rc, cb) < 0);

        std::atomic<bool> copy_ok{false};
        std::thread vk_sync_sim([&]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            copy_ok.store(
                angle->copy_vulkan_shared_to_color_buffer(cb, shared_tex.Get(), shared_km.Get(), t_rt),
                std::memory_order_release);
        });

        // Vulkan producer session thread waits on its own copy before handing the frame to SurfaceFlinger.
        REQUIRE(angle->wait_color_buffer_vk_copy(cb, 5000u));
        vk_sync_sim.join();
        REQUIRE(copy_ok.load(std::memory_order_acquire));

        gl.glEGLImageTargetTexture2DOES(&gl, 0x0DE1u, img);
        const GLenum gl_err = gl.glGetError(&gl);
        const int32_t post_rc = rc.rcPostColorBuffer(&rc, cb);
        REQUIRE(gl_err == 0u);
        REQUIRE(post_rc == 0);

        auto f2 = presenter.latest();
        uint32_t rw2 = 0u;
        uint32_t rh2 = 0u;
        const auto px2 = read_texture_rgba_for_test(
            sc_res->device(), sc_res->context(), f2.texture.Get(), f2.keyed_mutex.Get(), rw2, rh2);
        REQUIRE(px2.size() == blue_rgba.size());
        const size_t mid2 = (32u * kWidth + 32u) * 4u;
        REQUIRE(px2[mid2 + 0u] == 0x11u);
        REQUIRE(px2[mid2 + 1u] == 0x88u);
        REQUIRE(px2[mid2 + 2u] == 0xEEu);

        rc.rcMakeCurrent(&rc, 0u, 0u, 0u);
        rc.rcDestroyContext(&rc, ctx);
        REQUIRE(egl.eglQivDestroyImage(&egl, img) == 1);
        rc.rcCloseColorBuffer(&rc, cb);
        REQUIRE(rc.rcGetRendererVersion(&rc) == 0x00030000);

        stop_flag.store(true, std::memory_order_release);
        SetEvent(wake_ev);
        rt_worker.join();
        CloseHandle(wake_ev);
    }

    // 4. ColorBuffer teardown unblocks any pending waiter immediately without deadlock.
    const uint32_t cb_teardown = angle->create_color_buffer(32u, 32u, 0x1908u);
    REQUIRE(cb_teardown != 0u);
    const uint64_t t_td = angle->mark_color_buffer_vk_copy_pending(cb_teardown);
    REQUIRE(t_td > 0ULL);

    std::atomic<bool> td_started{false};
    std::atomic<bool> td_finished{false};
    std::atomic<bool> td_ok{false};
    std::thread td_waiter([&]() {
        td_started.store(true, std::memory_order_release);
        td_ok.store(angle->wait_color_buffer_vk_copy(cb_teardown, 5000u), std::memory_order_release);
        td_finished.store(true, std::memory_order_release);
    });
    while (!td_started.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE_FALSE(td_finished.load(std::memory_order_acquire));

    const auto td_t0 = std::chrono::steady_clock::now();
    angle->destroy_color_buffer(cb_teardown);
    td_waiter.join();
    const auto td_elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - td_t0).count();
    REQUIRE(td_finished.load(std::memory_order_acquire));
    REQUIRE(td_ok.load(std::memory_order_acquire));
    REQUIRE(td_elapsed_ms < 1000);

    // Late copy against destroyed ColorBuffer must return false cleanly without crashing.
    REQUIRE_FALSE(angle->copy_vulkan_shared_to_color_buffer(cb_teardown, shared_tex.Get(), shared_km.Get(), t_td));

    angle->destroy_color_buffer(cb);
    REQUIRE(angle->cpu_readback_count() == 0u);
}

TEST_CASE("AngleRenderSession rejects kAsgFlagVulkanStream immediately without touching emugen", "[gfx][angle][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Vulkan Stream Rejection Test";
    wcfg.width = 64;
    wcfg.height = 64;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 64, 64, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter);
    INFO((angle_res.has_value() ? std::string("OK") : angle_res.error()));
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    constexpr uint32_t kCap = 4096u;
    struct alignas(64) RingBuf {
        std::byte bytes[sizeof(QivRingHeader) + kCap];
    };
    auto to_host_buf = std::make_unique<RingBuf>();
    auto from_host_buf = std::make_unique<RingBuf>();
    REQUIRE(qiv::abi::SpscRingView::init(to_host_buf->bytes, sizeof(to_host_buf->bytes)));
    REQUIRE(qiv::abi::SpscRingView::init(from_host_buf->bytes, sizeof(from_host_buf->bytes)));
    auto to_host = *qiv::abi::SpscRingView::attach(to_host_buf->bytes, sizeof(to_host_buf->bytes));
    auto from_host = *qiv::abi::SpscRingView::attach(from_host_buf->bytes, sizeof(from_host_buf->bytes));

    // Seed an invalid packet in to_host to prove AngleRenderSession::run() never touches emugen.
    const uint32_t sentinel_pkt[2] = {0xDEADBEEFu, 8u};
    bool ring_unused = false;
    REQUIRE(to_host.push(std::as_bytes(std::span<const uint32_t>(sentinel_pkt, 2u)), ring_unused));
    REQUIRE(to_host.readable_bytes() == 8u);

    QivAsgContextHeader hdr{};
    hdr.magic = QIV_ASG_MAGIC;
    hdr.version = QIV_ASG_VERSION;
    hdr.state = QIV_ASG_CTX_STATE_ACTIVE;
    hdr.flags = qiv::gfx::VulkanBackend::kAsgFlagVulkanStream; // 1u
    hdr.host_error = 0u;

    HANDLE wake_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    REQUIRE(wake_ev != nullptr);
    std::atomic<bool> stop_flag{false};
    std::atomic<uint32_t> notify_calls{0u};

    qiv::devices::AsgContextChannel channel(
        7u, &hdr, to_host, from_host, wake_ev, &stop_flag,
        [&](uint32_t) { notify_calls.fetch_add(1u, std::memory_order_release); });

    auto handler = angle->create_session_factory()(7u);
    REQUIRE(handler != nullptr);
    handler->run(channel);

    REQUIRE(hdr.host_error == 95u); // ENOTSUP
    REQUIRE(hdr.state == QIV_ASG_CTX_STATE_ERROR);
    REQUIRE(notify_calls.load(std::memory_order_acquire) == 1u);
    REQUIRE(to_host.readable_bytes() == 8u);

    CloseHandle(wake_ev);
}

TEST_CASE("F9 Present Bridge: failed Vulkan copies drop frames, classify WAIT_ABANDONED/device-removed, and slow client never stalls compositor",
          "[gfx][angle][f9][hw]") {
    // 1. Keyed-mutex acquire + D3D11 device-removed classification.
    REQUIRE(qiv::gfx::AngleBackend::classify_keyed_mutex_acquire(S_OK, S_OK) ==
            qiv::gfx::VkCopyAcquireStatus::Ok);
    REQUIRE(qiv::gfx::AngleBackend::classify_keyed_mutex_acquire(
                static_cast<HRESULT>(WAIT_TIMEOUT), S_OK) ==
            qiv::gfx::VkCopyAcquireStatus::Timeout);
    REQUIRE(qiv::gfx::AngleBackend::classify_keyed_mutex_acquire(
                static_cast<HRESULT>(WAIT_ABANDONED), S_OK) ==
            qiv::gfx::VkCopyAcquireStatus::Abandoned);
    REQUIRE(qiv::gfx::AngleBackend::classify_keyed_mutex_acquire(S_OK, DXGI_ERROR_DEVICE_REMOVED) ==
            qiv::gfx::VkCopyAcquireStatus::DeviceRemoved);
    REQUIRE(qiv::gfx::AngleBackend::classify_keyed_mutex_acquire(DXGI_ERROR_DEVICE_RESET, S_OK) ==
            qiv::gfx::VkCopyAcquireStatus::DeviceRemoved);
    REQUIRE(qiv::gfx::AngleBackend::classify_keyed_mutex_acquire(E_FAIL, S_OK) ==
            qiv::gfx::VkCopyAcquireStatus::Invalid);

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer F9 Present Bridge Test";
    wcfg.width = 64;
    wcfg.height = 64;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 64, 64, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter);
    INFO((angle_res.has_value() ? std::string("OK") : angle_res.error()));
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    const uint32_t cb1 = angle->create_color_buffer(64u, 64u, 0x1908u);
    const uint32_t cb2 = angle->create_color_buffer(64u, 64u, 0x1908u);
    REQUIRE(cb1 != 0u);
    REQUIRE(cb2 != 0u);

    // Seed valid frame on cb1 first so presenter has a valid last frame.
    const std::vector<uint8_t> solid(64u * 64u * 4u, 0xAAu);
    REQUIRE(angle->update_color_buffer(cb1, 0u, 0u, 64u, 64u, 0x1908u, 0x1401u, solid.data(),
                                       static_cast<uint32_t>(solid.size())) == 0);
    REQUIRE(angle->post_color_buffer(cb1) == 0);
    const uint64_t valid_frames_before = presenter.presented_frame_count();
    REQUIRE(valid_frames_before == 1ULL);
    REQUIRE(angle->dropped_vk_frames_count() == 0ULL);

    // 2. Failed copy (via complete_color_buffer_vk_copy(..., false) and via null shared texture)
    //    must drop frame cleanly without advancing FramePresenter!
    {
        const uint64_t t1 = angle->mark_color_buffer_vk_copy_pending(cb1);
        REQUIRE(t1 > 0ULL);
        angle->complete_color_buffer_vk_copy(cb1, t1, false);
        REQUIRE_FALSE(angle->consume_color_buffer_vk_copy_ok(cb1));
        REQUIRE(angle->post_color_buffer(cb1) < 0);
        REQUIRE(presenter.presented_frame_count() == valid_frames_before);
        REQUIRE(angle->dropped_vk_frames_count() == 1ULL);
    }
    {
        const uint64_t t2 = angle->mark_color_buffer_vk_copy_pending(cb1);
        REQUIRE(t2 > 0ULL);
        REQUIRE_FALSE(angle->copy_vulkan_shared_to_color_buffer(cb1, nullptr, nullptr, t2));
        REQUIRE_FALSE(angle->consume_color_buffer_vk_copy_ok(cb1));
        REQUIRE(angle->post_color_buffer(cb1) < 0);
        REQUIRE(presenter.presented_frame_count() == valid_frames_before);
        REQUIRE(angle->dropped_vk_frames_count() == 2ULL);
    }

    // 3. Slow Vulkan client on cb1 (pending for 400 ms on app thread) does NOT stall cb2 / compositor!
    {
        const uint64_t slow_t = angle->mark_color_buffer_vk_copy_pending(cb1);
        REQUIRE(slow_t > 0ULL);
        std::atomic<bool> slow_active{true};
        std::thread slow_client([&]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            angle->complete_color_buffer_vk_copy(cb1, slow_t, false);
            slow_active.store(false, std::memory_order_release);
        });

        uint32_t cb2_posts = 0u;
        int64_t max_post_ms = 0;
        while (slow_active.load(std::memory_order_acquire) || cb2_posts < 35u) {
            const auto pt0 = std::chrono::steady_clock::now();
            REQUIRE(angle->post_color_buffer(cb2) == 0);
            const auto pt_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - pt0).count();
            if (pt_ms > max_post_ms) {
                max_post_ms = pt_ms;
            }
            ++cb2_posts;
            if (cb2_posts >= 60u && !slow_active.load(std::memory_order_acquire)) {
                break;
            }
        }
        slow_client.join();
        REQUIRE(cb2_posts >= 35u);
        REQUIRE(max_post_ms < 50);
    }

    angle->destroy_color_buffer(cb2);
    angle->destroy_color_buffer(cb1);
    REQUIRE(angle->cpu_readback_count() == 0u);
}

TEST_CASE("SurfaceFlinger try_resolve_egl_image drops failed Vulkan frames and avoids double counting",
          "[gfx][angle][f9][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer F9 SF Resolve Gate Test";
    wcfg.width = 64;
    wcfg.height = 64;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 64, 64, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    const uint32_t cb = angle->create_color_buffer(64u, 64u, 0x1908u);
    REQUIRE(cb != 0u);
    const std::vector<uint8_t> solid(64u * 64u * 4u, 0x7Fu);
    REQUIRE(angle->update_color_buffer(cb, 0u, 0u, 64u, 64u, 0x1908u, 0x1401u, solid.data(),
                                       static_cast<uint32_t>(solid.size())) == 0);

    const uint32_t img_id = angle->create_image_from_color_buffer(cb);
    REQUIRE(img_id != 0u);

    uint32_t pending_cb = 999u;
    REQUIRE(angle->try_resolve_egl_image(img_id, pending_cb) != nullptr);
    REQUIRE(pending_cb == 0u);
    REQUIRE(angle->dropped_vk_frames_count() == 0ULL);
    REQUIRE(angle->vk_copy_abandoned_count() == 0ULL);
    REQUIRE(angle->vk_copy_device_removed_count() == 0ULL);

    // Pending copy reports pending_cb cleanly without stalling.
    const uint64_t t1 = angle->mark_color_buffer_vk_copy_pending(cb);
    REQUIRE(t1 > 0ULL);
    pending_cb = 0u;
    REQUIRE(angle->try_resolve_egl_image(img_id, pending_cb) == nullptr);
    REQUIRE(pending_cb == cb);

    // Failed Vulkan copy increments dropped_vk_frames_count immediately and blocks SurfaceFlinger resolve.
    angle->complete_color_buffer_vk_copy(cb, t1, false);
    REQUIRE(angle->dropped_vk_frames_count() == 1ULL);
    pending_cb = 999u;
    REQUIRE(angle->try_resolve_egl_image(img_id, pending_cb) == nullptr);
    REQUIRE(pending_cb == 0u);

    // Subsequent post_color_buffer rejects the failed frame without double-counting the same ticket.
    REQUIRE(angle->post_color_buffer(cb) < 0);
    REQUIRE(angle->dropped_vk_frames_count() == 1ULL);

    // A subsequent valid copy clears the gate and restores EGLImage resolution.
    const uint64_t t2 = angle->mark_color_buffer_vk_copy_pending(cb);
    angle->complete_color_buffer_vk_copy(cb, t2, true);
    pending_cb = 999u;
    REQUIRE(angle->try_resolve_egl_image(img_id, pending_cb) != nullptr);
    REQUIRE(pending_cb == 0u);
    REQUIRE(angle->dropped_vk_frames_count() == 1ULL);

    REQUIRE(angle->destroy_image(img_id) == 1);
    angle->destroy_color_buffer(cb);
}

TEST_CASE("S1.3 AngleResourceQuota enforces per-uid caps, system reserves, and charge_uid for all GL object types",
          "[gfx][angle][f8]") {
    using qiv::devices::GuestPrincipal;
    using qiv::devices::charge_uid;
    using qiv::gfx::AngleObjectKind;
    using qiv::gfx::AngleQuotaLimits;
    using qiv::gfx::AngleResourceQuota;

    // 1. Default Design 3.2 limits match the spec exactly.
    AngleResourceQuota quota;
    const auto lim = quota.limits();
    REQUIRE(lim.color_buffers.total == 4096u);
    REQUIRE(lim.color_buffers.reserved_for_system == 1024u);
    REQUIRE(lim.color_buffers.per_app_uid == 512u);
    REQUIRE(lim.window_surfaces.total == 1024u);
    REQUIRE(lim.window_surfaces.reserved_for_system == 256u);
    REQUIRE(lim.window_surfaces.per_app_uid == 64u);
    REQUIRE(lim.gl_contexts.total == 512u);
    REQUIRE(lim.gl_contexts.reserved_for_system == 128u);
    REQUIRE(lim.gl_contexts.per_app_uid == 64u);
    REQUIRE(lim.egl_images.total == 4096u);
    REQUIRE(lim.egl_images.reserved_for_system == 1024u);
    REQUIRE(lim.egl_images.per_app_uid == 512u);

    // 2. charge_uid: system caller honours non-zero on_behalf_uid; non-system caller is always charged itself.
    const GuestPrincipal sys_alloc{1000u, 10u};
    const GuestPrincipal sys_user10{1001000u, 11u};
    const GuestPrincipal app_a{10100u, 20u};
    const GuestPrincipal app_b{10101u, 21u};
    const GuestPrincipal app_user10{1010100u, 22u};
    REQUIRE(sys_alloc.is_system());
    REQUIRE(sys_user10.is_system());
    REQUIRE_FALSE(app_a.is_system());
    REQUIRE_FALSE(app_user10.is_system());

    REQUIRE(charge_uid(sys_alloc, app_a.uid) == app_a.uid);
    REQUIRE(charge_uid(sys_alloc, 0u) == sys_alloc.uid);
    REQUIRE(charge_uid(sys_user10, app_user10.uid) == app_user10.uid);
    REQUIRE(charge_uid(app_a, app_b.uid) == app_a.uid);
    REQUIRE(charge_uid(app_a, sys_alloc.uid) == app_a.uid);
    REQUIRE(charge_uid(app_a, 0u) == app_a.uid);

    // 3. Verify every one of the 4 global caps has a working per-uid cap + system reserve underneath it.
    struct CaseSpec {
        AngleObjectKind kind;
        AngleQuotaLimits::Bucket bucket;
    };
    const std::array<CaseSpec, 4> cases{{
        {AngleObjectKind::ColorBuffer, lim.color_buffers},
        {AngleObjectKind::WindowSurface, lim.window_surfaces},
        {AngleObjectKind::GlContext, lim.gl_contexts},
        {AngleObjectKind::EglImage, lim.egl_images},
    }};

    for (const auto& c : cases) {
        AngleResourceQuota q;
        const uint32_t app_pool = c.bucket.total - c.bucket.reserved_for_system;

        // App A fills its per-uid cap; next acquire for App A fails while App B and System still succeed.
        for (uint32_t i = 0u; i < c.bucket.per_app_uid; ++i) {
            const uint32_t uid = (c.kind == AngleObjectKind::ColorBuffer)
                                     ? charge_uid(sys_alloc, app_a.uid)
                                     : app_a.uid;
            REQUIRE(q.try_acquire(c.kind, uid));
        }
        REQUIRE_FALSE(q.try_acquire(c.kind, charge_uid(app_a, app_b.uid)));
        REQUIRE_FALSE(q.try_acquire(c.kind, charge_uid(sys_alloc, app_a.uid)));

        // App B and System can still allocate cleanly.
        REQUIRE(q.try_acquire(c.kind, app_b.uid));
        REQUIRE(q.try_acquire(c.kind, sys_alloc.uid));
        q.release(c.kind, app_b.uid);
        q.release(c.kind, sys_alloc.uid);

        // Fill the entire app pool across distinct app uids; system reserve must stay protected.
        uint32_t app_count = c.bucket.per_app_uid;
        std::vector<std::pair<uint32_t, uint32_t>> extra_apps;
        uint32_t next_uid = 10200u;
        while (app_count < app_pool) {
            const uint32_t take = std::min(c.bucket.per_app_uid, app_pool - app_count);
            for (uint32_t i = 0u; i < take; ++i) {
                REQUIRE(q.try_acquire(c.kind, next_uid));
            }
            extra_apps.emplace_back(next_uid, take);
            app_count += take;
            ++next_uid;
        }
        REQUIRE(q.app_used(c.kind) == app_pool);
        REQUIRE_FALSE(q.try_acquire(c.kind, next_uid)); // Blocked by system reserve.

        // System principal can still claim the entire reserved_for_system slice up to total.
        for (uint32_t i = 0u; i < c.bucket.reserved_for_system; ++i) {
            REQUIRE(q.try_acquire(c.kind, sys_alloc.uid));
        }
        REQUIRE(q.system_used(c.kind) == c.bucket.reserved_for_system);
        REQUIRE(q.total_used(c.kind) == c.bucket.total);
        REQUIRE_FALSE(q.try_acquire(c.kind, sys_alloc.uid)); // Blocked by global total.

        // Release everything and verify all counters and tracked uids return to 0.
        for (uint32_t i = 0u; i < c.bucket.reserved_for_system; ++i) {
            q.release(c.kind, sys_alloc.uid);
        }
        for (const auto& [uid, cnt] : extra_apps) {
            for (uint32_t i = 0u; i < cnt; ++i) {
                q.release(c.kind, uid);
            }
        }
        for (uint32_t i = 0u; i < c.bucket.per_app_uid; ++i) {
            q.release(c.kind, app_a.uid);
        }
        REQUIRE(q.total_used(c.kind) == 0u);
        REQUIRE(q.app_used(c.kind) == 0u);
        REQUIRE(q.system_used(c.kind) == 0u);
        REQUIRE(q.tracked_uid_count() == 0u);
    }
}

TEST_CASE("S1.4 ColorBufferToken minting and constant-time equality reject every single-bit difference",
          "[gfx][angle][f3]") {
    using qiv::gfx::ColorBufferToken;
    using qiv::gfx::mint_color_buffer_token;
    using qiv::gfx::token_equal;
    using qiv::gfx::token_is_zero;

    const ColorBufferToken zero{};
    REQUIRE(token_is_zero(zero));
    REQUIRE(token_equal(zero, zero));

    std::vector<ColorBufferToken> minted;
    minted.reserve(64u);
    for (size_t i = 0u; i < 64u; ++i) {
        ColorBufferToken tok{};
        REQUIRE(mint_color_buffer_token(tok));
        REQUIRE_FALSE(token_is_zero(tok));
        REQUIRE(token_equal(tok, tok));
        REQUIRE_FALSE(token_equal(tok, zero));
        for (const auto& prev : minted) {
            REQUIRE_FALSE(token_equal(prev, tok));
        }
        minted.push_back(tok);
    }

    // Flipping any single bit across all 128 bits must fail token_equal.
    const ColorBufferToken base = minted.front();
    for (size_t byte_idx = 0u; byte_idx < base.bytes.size(); ++byte_idx) {
        for (uint8_t bit = 0u; bit < 8u; ++bit) {
            ColorBufferToken mutated = base;
            mutated.bytes[byte_idx] ^= static_cast<uint8_t>(1u << bit);
            REQUIRE_FALSE(token_equal(base, mutated));
            REQUIRE_FALSE(token_equal(mutated, base));

            ColorBufferToken single_bit{};
            single_bit.bytes[byte_idx] = static_cast<uint8_t>(1u << bit);
            REQUIRE_FALSE(token_is_zero(single_bit));
        }
    }
}

TEST_CASE("S2.7 wait_color_buffer_vk_copy is restricted to Vulkan session threads only",
          "[gfx][angle][f9]") {
    namespace fs = std::filesystem;
    const fs::path gfx_dir = fs::path(QIV_SOURCE_DIR) / "host" / "gfx";
    REQUIRE(fs::exists(gfx_dir));

    uint32_t vulkan_session_call_sites = 0u;
    for (const auto& entry : fs::directory_iterator(gfx_dir)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const std::string name = entry.path().filename().string();
        if (!name.ends_with(".cpp") && !name.ends_with(".hpp")) {
            continue;
        }
        std::ifstream ifs(entry.path());
        REQUIRE(ifs.is_open());
        std::string line;
        uint32_t lineno = 0u;
        while (std::getline(ifs, line)) {
            ++lineno;
            if (line.find("wait_color_buffer_vk_copy") == std::string::npos) {
                continue;
            }
            // Strip leading whitespace to skip pure comments.
            const size_t first_non_ws = line.find_first_not_of(" \t");
            if (first_non_ws != std::string::npos &&
                line.compare(first_non_ws, 2u, "//") == 0) {
                continue;
            }
            if (name == "angle_backend.hpp") {
                continue; // declaration only
            }
            if (name == "vulkan_cmd_replay.cpp") {
                ++vulkan_session_call_sites;
                continue;
            }
            if (name == "angle_backend.cpp") {
                // Only the definitions of wait_color_buffer_vk_copy(_impl) and the wrapper delegation are allowed.
                const bool is_def_or_wrapper =
                    (line.find("bool AngleBackend::wait_color_buffer_vk_copy") != std::string::npos) ||
                    (line.find("return wait_color_buffer_vk_copy_impl(") != std::string::npos);
                INFO("Unexpected wait_color_buffer_vk_copy call in " << name << ":" << lineno << " -> " << line);
                REQUIRE(is_def_or_wrapper);
                continue;
            }
            INFO("Forbidden wait_color_buffer_vk_copy reference in " << name << ":" << lineno << " -> " << line);
            REQUIRE(false);
        }
    }
    REQUIRE(vulkan_session_call_sites == 2u);
}

TEST_CASE("S2.7 Compositor consumers never wait on a pending Vulkan copy and drop cleanly",
          "[gfx][angle][f9][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer S2.7 Non-Blocking Consumer Test";
    wcfg.width = 64;
    wcfg.height = 64;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 64, 64, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    std::atomic<bool> inject_device_removed{false};
    qiv::gfx::AngleVkCopyTestHooks hooks{};
    hooks.override_acquire = [&](uint32_t, uint64_t) -> std::optional<qiv::gfx::VkCopyAcquireStatus> {
        if (inject_device_removed.exchange(false, std::memory_order_acq_rel)) {
            return qiv::gfx::VkCopyAcquireStatus::DeviceRemoved;
        }
        return std::nullopt;
    };
    auto angle_res = qiv::gfx::AngleBackend::create(
        sc_res->device(), &presenter, {}, {}, qiv::gfx::ShaderDiskCache::kDefaultMaxBytes, std::move(hooks));
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    constexpr uint32_t kW = 32u;
    constexpr uint32_t kH = 32u;
    const uint32_t cb = angle->create_color_buffer(kW, kH, 0x1908u);
    REQUIRE(cb != 0u);
    REQUIRE(angle->color_buffer_vk_copy_state(cb) == qiv::gfx::VkCopyState::None);
    const uint32_t img_id = angle->create_image_from_color_buffer(cb);
    REQUIRE(img_id != 0u);

    // Create a shared keyed-mutex texture on the UI D3D11 device filled with blue pixels.
    D3D11_TEXTURE2D_DESC td{};
    td.Width = kW;
    td.Height = kH;
    td.MipLevels = 1u;
    td.ArraySize = 1u;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc = {1u, 0u};
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> shared_tex;
    REQUIRE(SUCCEEDED(sc_res->device()->CreateTexture2D(&td, nullptr, &shared_tex)));
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> shared_km;
    REQUIRE(SUCCEEDED(shared_tex.As(&shared_km)));
    std::vector<uint8_t> blue(kW * kH * 4u, 0u);
    for (size_t i = 0u; i < blue.size(); i += 4u) {
        blue[i + 0u] = 0x11u;
        blue[i + 1u] = 0x22u;
        blue[i + 2u] = 0xEEu;
        blue[i + 3u] = 0xFFu;
    }
    REQUIRE(shared_km->AcquireSync(0u, 1000u) == S_OK);
    sc_res->context()->UpdateSubresource(shared_tex.Get(), 0u, nullptr, blue.data(), kW * 4u, 0u);
    sc_res->context()->Flush();
    REQUIRE(shared_km->ReleaseSync(0u) == S_OK);

    // Seed initial green frame and present it so we have a valid baseline frame up.
    std::vector<uint8_t> green(kW * kH * 4u, 0u);
    for (size_t i = 0u; i < green.size(); i += 4u) {
        green[i + 0u] = 0x10u;
        green[i + 1u] = 0xD0u;
        green[i + 2u] = 0x20u;
        green[i + 3u] = 0xFFu;
    }
    REQUIRE(angle->update_color_buffer(cb, 0u, 0u, kW, kH, 0x1908u, 0x1401u, green.data(),
                                       static_cast<uint32_t>(green.size())) == 0);
    REQUIRE(angle->post_color_buffer(cb) == 0);
    const uint64_t frames_before = presenter.presented_frame_count();

    auto measure_ms = [](auto&& fn) -> int64_t {
        const auto t0 = std::chrono::steady_clock::now();
        fn();
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - t0)
            .count();
    };

    // Begin a copy ticket and NEVER complete it. Every consumer path must return within 200 ms.
    const uint64_t t1 = angle->mark_color_buffer_vk_copy_pending(cb);
    REQUIRE(t1 > 0ULL);
    REQUIRE(angle->color_buffer_vk_copy_state(cb) == qiv::gfx::VkCopyState::Pending);

    // 1. post_color_buffer: returns < 0 in < 200 ms, counts drop once, keeps previous frame up.
    int32_t post_rc = 0;
    const int64_t post_ms = measure_ms([&]() { post_rc = angle->post_color_buffer(cb); });
    REQUIRE(post_ms < 200);
    REQUIRE(post_rc < 0);
    REQUIRE(presenter.presented_frame_count() == frames_before);
    REQUIRE(angle->dropped_vk_frames_count() == 1ULL);

    // 2. resolve_egl_image: returns nullptr in < 200 ms without double-counting the same ticket.
    qiv::gfx::QivEglImageKHR resolved = reinterpret_cast<qiv::gfx::QivEglImageKHR>(static_cast<uintptr_t>(1u));
    const int64_t resolve_ms = measure_ms([&]() { resolved = angle->resolve_egl_image(img_id); });
    REQUIRE(resolve_ms < 200);
    REQUIRE(resolved == nullptr);
    REQUIRE(angle->dropped_vk_frames_count() == 1ULL);

    // 3. read_color_buffer: returns last complete (green) contents in < 200 ms without waiting.
    std::vector<uint8_t> readback(kW * kH * 4u, 0u);
    int32_t read_rc = -1;
    const int64_t read_ms = measure_ms([&]() {
        read_rc = angle->read_color_buffer(
            cb, 0u, 0u, kW, kH, 0x1908u, 0x1401u, readback.data(), static_cast<uint32_t>(readback.size()));
    });
    REQUIRE(read_ms < 200);
    REQUIRE(read_rc == 0);
    REQUIRE(readback[0] == 0x10u);
    REQUIRE(readback[1] == 0xD0u);
    REQUIRE(readback[2] == 0x20u);

    // 4. update_color_buffer: supersedes pending ticket in < 200 ms and writes red pixels cleanly.
    std::vector<uint8_t> red(kW * kH * 4u, 0u);
    for (size_t i = 0u; i < red.size(); i += 4u) {
        red[i + 0u] = 0xE0u;
        red[i + 1u] = 0x20u;
        red[i + 2u] = 0x30u;
        red[i + 3u] = 0xFFu;
    }
    int32_t upd_rc = -1;
    const int64_t upd_ms = measure_ms([&]() {
        upd_rc = angle->update_color_buffer(
            cb, 0u, 0u, kW, kH, 0x1908u, 0x1401u, red.data(), static_cast<uint32_t>(red.size()));
    });
    REQUIRE(upd_ms < 200);
    REQUIRE(upd_rc == 0);
    REQUIRE(angle->color_buffer_vk_copy_state(cb) == qiv::gfx::VkCopyState::Ok);

    // A late copy for superseded ticket t1 must do nothing and preserve the red CPU upload!
    REQUIRE_FALSE(angle->copy_vulkan_shared_to_color_buffer(cb, shared_tex.Get(), shared_km.Get(), t1));
    REQUIRE(angle->color_buffer_vk_copy_state(cb) == qiv::gfx::VkCopyState::Ok);
    std::vector<uint8_t> after_late(kW * kH * 4u, 0u);
    REQUIRE(angle->read_color_buffer(
                cb, 0u, 0u, kW, kH, 0x1908u, 0x1401u, after_late.data(), static_cast<uint32_t>(after_late.size())) ==
            0);
    REQUIRE(after_late[0] == 0xE0u);
    REQUIRE(after_late[1] == 0x20u);
    REQUIRE(after_late[2] == 0x30u);

    // After CPU overwrite, post succeeds immediately and presents the new red frame.
    REQUIRE(angle->post_color_buffer(cb) == 0);
    REQUIRE(presenter.presented_frame_count() == frames_before + 1ULL);

    // 5. DeviceRemoved injected via backend configuration hook settles ticket as Failed;
    //    next post returns at once (< 200 ms) without double counting.
    const uint64_t t_devrem = angle->mark_color_buffer_vk_copy_pending(cb);
    REQUIRE(t_devrem > t1);
    const uint64_t drops_before_devrem = angle->dropped_vk_frames_count();
    inject_device_removed.store(true, std::memory_order_release);
    REQUIRE_FALSE(angle->copy_vulkan_shared_to_color_buffer(cb, shared_tex.Get(), shared_km.Get(), t_devrem));
    REQUIRE(angle->vk_copy_device_removed_count() == 1ULL);
    REQUIRE(angle->color_buffer_vk_copy_state(cb) == qiv::gfx::VkCopyState::Failed);
    REQUIRE(angle->dropped_vk_frames_count() == drops_before_devrem + 1ULL);

    int32_t devrem_post_rc = 0;
    const int64_t devrem_post_ms = measure_ms([&]() { devrem_post_rc = angle->post_color_buffer(cb); });
    REQUIRE(devrem_post_ms < 200);
    REQUIRE(devrem_post_rc < 0);
    REQUIRE(angle->dropped_vk_frames_count() == drops_before_devrem + 1ULL);

    REQUIRE(angle->destroy_image(img_id) == 1);
    angle->destroy_color_buffer(cb);
}

TEST_CASE("ANGLE search dirs ignore QIV_ANGLE_DIR and hard-coded paths when dev fallback is OFF",
          "[gfx][angle][f10]") {
    const auto tmp_dir = std::filesystem::temp_directory_path() / "qiv_s47_angle_env_probe";
    std::error_code ec;
    std::filesystem::create_directories(tmp_dir, ec);
    REQUIRE_FALSE(ec);

    struct ScopedEnvRestore {
        std::wstring prev;
        bool had_prev = false;
        std::filesystem::path dir_to_clean;
        ScopedEnvRestore(const std::filesystem::path& tmp) : dir_to_clean(tmp) {
            wchar_t buf[2048]{};
            const DWORD len = GetEnvironmentVariableW(L"QIV_ANGLE_DIR", buf, 2048);
            if (len > 0 && len < 2048) {
                had_prev = true;
                prev.assign(buf, len);
            }
            SetEnvironmentVariableW(L"QIV_ANGLE_DIR", tmp.c_str());
        }
        ~ScopedEnvRestore() {
            SetEnvironmentVariableW(L"QIV_ANGLE_DIR", had_prev ? prev.c_str() : nullptr);
            std::error_code rm_ec;
            std::filesystem::remove_all(dir_to_clean, rm_ec);
        }
    } env_guard(tmp_dir);

    wchar_t exe_buf[MAX_PATH]{};
    const DWORD exe_len = GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
    REQUIRE(exe_len > 0);
    const auto expected_exe_dir =
        std::filesystem::weakly_canonical(std::filesystem::path(exe_buf).parent_path(), ec);
    REQUIRE_FALSE(ec);

    const auto dirs = qiv::gfx::build_angle_search_dirs();
#if defined(QIV_DEV_ANGLE_FALLBACK)
    REQUIRE(dirs.size() == 2u);
    REQUIRE(dirs[0] == expected_exe_dir);
    REQUIRE(dirs[1] == std::filesystem::weakly_canonical(tmp_dir, ec));
#else
    REQUIRE(dirs.size() == 1u);
    REQUIRE(dirs[0] == expected_exe_dir);
#endif

    // Missing-ANGLE diagnostic must name the exact directory searched and never cite QIV_ANGLE_DIR
    // when dev fallback is off.
    const std::string err = qiv::gfx::format_missing_angle_error(dirs);
    REQUIRE(err.find(expected_exe_dir.string()) != std::string::npos);
#if !defined(QIV_DEV_ANGLE_FALLBACK)
    REQUIRE(err.find("QIV_ANGLE_DIR") == std::string::npos);
#endif
}

TEST_CASE("AngleBackend window surface destroy flushes deferred D3D11 UI handles without Present",
          "[gfx][angle][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer ANGLE Handle Leak Test";
    wcfg.width = 640;
    wcfg.height = 480;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto window = std::move(*win_res);

    auto sc_res = qiv::shell::D3D11SwapChain::create(window.hwnd(), 640, 480, false);
    REQUIRE(sc_res.has_value());
    auto swapchain = std::move(*sc_res);

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(swapchain.device(), &presenter);
    INFO((angle_res.has_value() ? std::string("OK") : angle_res.error()));
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    auto query_handles = []() -> DWORD {
        DWORD count = 0u;
        REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &count) != FALSE);
        return count;
    };

    // Warm up one cycle so one-time D3D11/DXGI runtime caches settle before baseline.
    {
        const uint32_t warm_surf = angle->create_window_surface(1u, 320u, 240u);
        REQUIRE(warm_surf != 0u);
        angle->destroy_window_surface(warm_surf);
    }
    const DWORD baseline_handles = query_handles();

    // Create and destroy 40 window surfaces without calling SwapChain::Present()
    // (modeling headless/minimized app launches during soak). Without flushing
    // deferred D3D11 destruction on ui_device_, each 3-slot shared keyed-mutex
    // surface leaks ~6 OS handles (~240 handles across 40 cycles).
    constexpr int kCycles = 40;
    for (int i = 0; i < kCycles; ++i) {
        const uint32_t surf = angle->create_window_surface(1u, 320u, 240u);
        REQUIRE(surf != 0u);
        angle->destroy_window_surface(surf);
    }

    const DWORD after_handles = query_handles();
    const int64_t growth = static_cast<int64_t>(after_handles) - static_cast<int64_t>(baseline_handles);
    INFO("baseline_handles=" << baseline_handles << " after_handles=" << after_handles
                             << " growth=" << growth);
    REQUIRE(growth <= 32);
}

TEST_CASE("AngleBackend per-UID ColorBuffer byte accounting tracks live create, close, and SIGKILL release", "[hal][memtrack][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.width = 320;
    wcfg.height = 240;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto window = std::move(*win_res);

    auto sc_res = qiv::shell::D3D11SwapChain::create(window.hwnd(), 320, 240, false);
    REQUIRE(sc_res.has_value());
    auto swapchain = std::move(*sc_res);

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(swapchain.device(), &presenter);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    constexpr uint32_t kUidA = 10100u;
    constexpr uint32_t kUidB = 10101u;
    REQUIRE(angle->uid_color_buffer_bytes(kUidA) == 0ULL);
    REQUIRE(angle->uid_color_buffer_bytes(kUidB) == 0ULL);

    qiv::gfx::ColorBufferToken tok_a{};
    const uint32_t cb_a = angle->create_color_buffer(
        256u, 256u, 0x1908u, 0ULL, qiv::devices::GuestPrincipal{kUidA, 500u}, 0u, &tok_a);
    REQUIRE(cb_a != 0u);
    REQUIRE(angle->uid_color_buffer_bytes(kUidA) == 256ULL * 256ULL * 4ULL);
    REQUIRE(angle->uid_color_buffer_bytes(kUidB) == 0ULL);

    // Acquire a process group for UID B, hold a 512x256 ColorBuffer, then release group (SIGKILL).
    std::shared_ptr<qiv::gfx::ProcessResourceGroup> grp_b;
    uint32_t cb_b = 0u;
    {
        std::lock_guard lock(angle->angle_mutex());
        grp_b = angle->acquire_process_group_locked(501u, qiv::devices::GuestPrincipal{kUidB, 501u});
        REQUIRE(grp_b != nullptr);
        qiv::gfx::ColorBufferToken tok_b{};
        cb_b = angle->create_color_buffer(
            512u, 256u, 0x1908u, grp_b->group_id, qiv::devices::GuestPrincipal{kUidB, 501u}, 0u, &tok_b);
        REQUIRE(cb_b != 0u);
        grp_b->held_color_buffers[cb_b] = 1u;
    }
    REQUIRE(angle->uid_color_buffer_bytes(kUidB) == 512ULL * 256ULL * 4ULL);
    REQUIRE(angle->uid_color_buffer_bytes(kUidA) == 256ULL * 256ULL * 4ULL);

    // Closing UID A's ColorBuffer drops UID A live bytes to exact 0 immediately.
    angle->close_color_buffer(cb_a);
    REQUIRE(angle->uid_color_buffer_bytes(kUidA) == 0ULL);
    REQUIRE(angle->uid_color_buffer_bytes(kUidB) == 512ULL * 256ULL * 4ULL);

    // Releasing UID B's process group (modeling SIGKILL) drops UID B live bytes to exact 0.
    {
        std::lock_guard lock(angle->angle_mutex());
        angle->release_process_group_locked(grp_b);
    }
    REQUIRE(angle->uid_color_buffer_bytes(kUidB) == 0ULL);
}

TEST_CASE("AngleBackend ANGLE Vulkan ES 3.2 zero-copy presentation, video bridge, resize safety, and D3D11 fallback",
          "[gfx][angle][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer ANGLE Vulkan Test";
    wcfg.width = 320;
    wcfg.height = 240;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto window = std::move(*win_res);

    auto sc_res = qiv::shell::D3D11SwapChain::create(window.hwnd(), 320, 240, false);
    REQUIRE(sc_res.has_value());
    auto swapchain = std::move(*sc_res);

    // A. Explicit ANGLE Vulkan mode -> ES 3.2 + zero-copy D3D11 presentation + video/Vulkan bridge + resize safety.
    {
        qiv::gfx::FramePresenter presenter;
        auto angle_res = qiv::gfx::AngleBackend::create(
            swapchain.device(), &presenter, {}, {}, qiv::gfx::ShaderDiskCache::kDefaultMaxBytes,
            {}, {}, qiv::gfx::AngleSubBackend::Vulkan);
        INFO((angle_res.has_value() ? std::string("OK") : angle_res.error()));
        REQUIRE(angle_res.has_value());
        auto angle = std::move(*angle_res);

        REQUIRE(angle->is_vulkan_backend());
        REQUIRE(angle->backed_gles_version() == 0x30002u);
        REQUIRE(angle->gl_version_string().find("3.2") != std::string::npos);

        // 1. Attached ColorBuffer clear green -> flush -> zero-copy UI D3D11 delivery.
        qiv::gfx::ColorBufferToken cb_tok{};
        const uint32_t cb = angle->create_color_buffer(64u, 64u, 0x1908u, 0ULL, {}, 0u, &cb_tok);
        REQUIRE(cb != 0u);
        const uint32_t surf = angle->create_window_surface(1u, 64u, 64u);
        REQUIRE(surf != 0u);
        const uint32_t ctx = angle->create_context(1u, 0u, 0x30002u);
        REQUIRE(ctx != 0u);
        REQUIRE(angle->set_window_color_buffer(surf, cb) == 0);
        uint32_t bctx = 0u, bsurf = 0u;
        {
            std::lock_guard lock(angle->angle_mutex());
            REQUIRE(angle->make_current(ctx, surf, surf, bctx, bsurf) == 0);
            angle->procs().glViewport(0, 0, 64, 64);
            angle->procs().glClearColor(0.0f, 1.0f, 0.0f, 1.0f);
            angle->procs().glClear(0x00004000u);
            angle->procs().glFinish();
        }
        REQUIRE(angle->flush_window_color_buffer(surf, ctx) == 0);
        REQUIRE(angle->cpu_readback_count() == 0ULL);

        auto frame = presenter.latest();
        REQUIRE(frame.texture != nullptr);
        REQUIRE(frame.width == 64u);
        REQUIRE(frame.height == 64u);
        uint32_t rw = 0u, rh = 0u;
        auto px = read_texture_rgba_for_test(
            swapchain.device(), swapchain.context(), frame.texture.Get(), frame.keyed_mutex.Get(), rw, rh);
        REQUIRE(px.size() == 64u * 64u * 4u);
        const size_t mid = (32u * 64u + 32u) * 4u;
        CHECK(px[mid + 0u] <= 4u);
        CHECK(px[mid + 1u] >= 250u);
        CHECK(px[mid + 2u] <= 4u);
        CHECK(px[mid + 3u] >= 250u);

        // 2. Software-lock update_color_buffer + read_color_buffer round-trip in ANGLE Vulkan mode.
        std::vector<uint8_t> upload(64u * 64u * 4u);
        for (size_t i = 0; i < upload.size(); i += 4u) {
            upload[i + 0u] = 0x11u;
            upload[i + 1u] = 0x22u;
            upload[i + 2u] = 0x33u;
            upload[i + 3u] = 0xFFu;
        }
        REQUIRE(angle->update_color_buffer(cb, 0u, 0u, 64u, 64u, 0x1908u, 0x1401u,
                                           upload.data(), static_cast<uint32_t>(upload.size())) == 0);
        std::vector<uint8_t> readback(64u * 64u * 4u, 0u);
        REQUIRE(angle->read_color_buffer(cb, 0u, 0u, 64u, 64u, 0x1908u, 0x1401u,
                                         readback.data(), static_cast<uint32_t>(readback.size())) == 0);
        CHECK(readback[0] == 0x11u);
        CHECK(readback[1] == 0x22u);
        CHECK(readback[2] == 0x33u);
        CHECK(readback[3] == 0xFFu);
        REQUIRE(angle->cpu_readback_count() == 0ULL);

        // 3. Cross-device shared D3D11 <-> ANGLE Vulkan video bridge round-trip (zero CPU readbacks).
        auto make_shared_tex = [&](uint8_t r, uint8_t g, uint8_t b,
                                   Microsoft::WRL::ComPtr<ID3D11Texture2D>& out_tex,
                                   Microsoft::WRL::ComPtr<IDXGIKeyedMutex>& out_km,
                                   HANDLE& out_nt) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = 64u;
            td.Height = 64u;
            td.MipLevels = 1u;
            td.ArraySize = 1u;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc = {1u, 0u};
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
            REQUIRE(SUCCEEDED(swapchain.device()->CreateTexture2D(&td, nullptr, &out_tex)));
            REQUIRE(SUCCEEDED(out_tex.As(&out_km)));
            Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
            REQUIRE(SUCCEEDED(swapchain.device()->CreateRenderTargetView(out_tex.Get(), nullptr, &rtv)));
            REQUIRE(out_km->AcquireSync(0u, 1000u) == S_OK);
            const float c[4] = {r / 255.0f, g / 255.0f, b / 255.0f, 1.0f};
            swapchain.context()->ClearRenderTargetView(rtv.Get(), c);
            swapchain.context()->Flush();
            REQUIRE(out_km->ReleaseSync(0u) == S_OK);
            Microsoft::WRL::ComPtr<IDXGIResource1> res1;
            REQUIRE(SUCCEEDED(out_tex.As(&res1)));
            REQUIRE(SUCCEEDED(res1->CreateSharedHandle(
                nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &out_nt)));
            REQUIRE(out_nt != nullptr);
        };

        Microsoft::WRL::ComPtr<ID3D11Texture2D> vid_src, vid_dst;
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> vid_src_km, vid_dst_km;
        HANDLE h_src = nullptr, h_dst = nullptr;
        make_shared_tex(255u, 0u, 255u, vid_src, vid_src_km, h_src);
        make_shared_tex(0u, 0u, 0u, vid_dst, vid_dst_km, h_dst);

        REQUIRE(angle->copy_video_shared_to_color_buffer(cb, cb_tok, h_src, 64u, 64u) ==
                qiv::gfx::ColorBufferAuthResult::Ok);
        uint32_t out_vw = 0u, out_vh = 0u;
        REQUIRE(angle->copy_color_buffer_to_video_shared(cb, cb_tok, h_dst, out_vw, out_vh) ==
                qiv::gfx::ColorBufferAuthResult::Ok);
        REQUIRE(out_vw == 64u);
        REQUIRE(out_vh == 64u);
        auto dst_px = read_texture_rgba_for_test(
            swapchain.device(), swapchain.context(), vid_dst.Get(), vid_dst_km.Get(), rw, rh);
        REQUIRE(dst_px.size() == 64u * 64u * 4u);
        CHECK(dst_px[mid + 0u] >= 250u);
        CHECK(dst_px[mid + 1u] <= 4u);
        CHECK(dst_px[mid + 2u] >= 250u);
        angle->evict_video_shared_handle(h_src);
        angle->evict_video_shared_handle(h_dst);
        CloseHandle(h_src);
        CloseHandle(h_dst);
        REQUIRE(angle->cpu_readback_count() == 0ULL);

        // 4. Review Focus #3: Rapid resize (64x64 -> 128x128 -> 256x144) with brief UI KeyedMutex hold.
        const std::pair<uint32_t, uint32_t> sizes[] = {{64u, 64u}, {128u, 128u}, {256u, 144u}};
        for (const auto [w, h] : sizes) {
            const uint32_t rcb = angle->create_color_buffer(w, h, 0x1908u);
            REQUIRE(rcb != 0u);
            REQUIRE(angle->set_window_color_buffer(surf, rcb, ctx, surf, surf) == 0);
            auto cur_frame = presenter.latest();
            std::thread ui_hold;
            if (cur_frame.keyed_mutex) {
                ui_hold = std::thread([km = cur_frame.keyed_mutex]() {
                    if (km->AcquireSync(0u, 500u) == S_OK) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(15));
                        (void)km->ReleaseSync(0u);
                    }
                });
            }
            {
                std::lock_guard lock(angle->angle_mutex());
                angle->procs().glViewport(0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h));
                angle->procs().glClearColor(0.0f, 0.5f, 1.0f, 1.0f);
                angle->procs().glClear(0x00004000u);
                angle->procs().glFinish();
            }
            REQUIRE(angle->flush_window_color_buffer(surf, ctx) == 0);
            if (ui_hold.joinable()) {
                ui_hold.join();
            }
            angle->close_color_buffer(rcb);
        }
        REQUIRE(angle->cpu_readback_count() == 0ULL);

        {
            std::lock_guard lock(angle->angle_mutex());
            REQUIRE(angle->make_current(0u, 0u, 0u, bctx, bsurf) == 0);
        }
        angle->destroy_context(ctx);
        angle->destroy_window_surface(surf);
        angle->close_color_buffer(cb);
    }

    // B. Explicit ANGLE D3D11 mode stays ES 3.0 with 0 readbacks.
    {
        qiv::gfx::FramePresenter presenter;
        auto angle_res = qiv::gfx::AngleBackend::create(
            swapchain.device(), &presenter, {}, {}, qiv::gfx::ShaderDiskCache::kDefaultMaxBytes,
            {}, {}, qiv::gfx::AngleSubBackend::D3D11);
        REQUIRE(angle_res.has_value());
        REQUIRE_FALSE((*angle_res)->is_vulkan_backend());
        REQUIRE((*angle_res)->backed_gles_version() == 0x30000u);
        REQUIRE((*angle_res)->cpu_readback_count() == 0ULL);
    }

    // C. Review Focus #2: Software WARP device (no matching hardware Vulkan LUID) falls back cleanly to D3D11.
    {
        Microsoft::WRL::ComPtr<ID3D11Device> warp_dev;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> warp_ctx;
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
        REQUIRE(SUCCEEDED(D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels, 2u, D3D11_SDK_VERSION, &warp_dev, &got, &warp_ctx)));
        qiv::gfx::FramePresenter presenter;
        auto warp_angle = qiv::gfx::AngleBackend::create(
            warp_dev.Get(), &presenter, {}, {}, qiv::gfx::ShaderDiskCache::kDefaultMaxBytes,
            {}, {}, qiv::gfx::AngleSubBackend::Auto);
        INFO((warp_angle.has_value() ? std::string("OK") : warp_angle.error()));
        REQUIRE(warp_angle.has_value());
        REQUIRE_FALSE((*warp_angle)->is_vulkan_backend());
        REQUIRE((*warp_angle)->backed_gles_version() == 0x30000u);
    }
}

TEST_CASE("OpenGL ES 3.1/3.2 host dispatch: compute SSBO, indirect draw, CopyImageSubData, internalformat, and ES 3.0 null-proc safety",
          "[gfx][angle][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer ES 3.2 Host Dispatch Test";
    wcfg.width = 256;
    wcfg.height = 256;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 256, 256, false);
    REQUIRE(sc_res.has_value());

    constexpr uint32_t kCap = 128u * 1024u;
    struct MiniSession {
        struct alignas(64) Buf {
            std::byte bytes[sizeof(QivRingHeader) + kCap];
        };
        std::unique_ptr<Buf> to_host_buf = std::make_unique<Buf>();
        std::unique_ptr<Buf> from_host_buf = std::make_unique<Buf>();
        QivAsgContextHeader hdr{};
        HANDLE wake_ev = nullptr;
        std::atomic<bool> stop_flag{false};
        std::optional<qiv::abi::SpscRingView> to_host;
        std::optional<qiv::abi::SpscRingView> from_host;
        std::unique_ptr<qiv::devices::AsgContextChannel> channel;
        std::unique_ptr<qiv::devices::IAsgContextHandler> handler;
        std::thread worker;

        MiniSession(uint32_t id, qiv::gfx::AngleBackend& backend) {
            REQUIRE(qiv::abi::SpscRingView::init(to_host_buf->bytes, sizeof(to_host_buf->bytes)));
            REQUIRE(qiv::abi::SpscRingView::init(from_host_buf->bytes, sizeof(from_host_buf->bytes)));
            to_host = *qiv::abi::SpscRingView::attach(to_host_buf->bytes, sizeof(to_host_buf->bytes));
            from_host = *qiv::abi::SpscRingView::attach(from_host_buf->bytes, sizeof(from_host_buf->bytes));
            hdr.magic = QIV_ASG_MAGIC;
            hdr.version = QIV_ASG_VERSION;
            wake_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            REQUIRE(wake_ev != nullptr);
            channel = std::make_unique<qiv::devices::AsgContextChannel>(
                id, &hdr, *to_host, *from_host, wake_ev, &stop_flag, [](uint32_t) {});
            handler = backend.create_session_factory()(id);
            worker = std::thread([this]() { handler->run(*channel); });
        }
        ~MiniSession() {
            stop_flag.store(true, std::memory_order_release);
            if (wake_ev != nullptr) { SetEvent(wake_ev); }
            if (worker.joinable()) { worker.join(); }
            if (wake_ev != nullptr) { CloseHandle(wake_ev); }
        }
    };

    // A. Review Focus #1: ES 3.1/3.2 opcodes sent to an ES 3.0 ANGLE D3D11 worker never crash.
    {
        qiv::gfx::FramePresenter presenter;
        auto angle_res = qiv::gfx::AngleBackend::create(
            sc_res->device(), &presenter, {}, {}, qiv::gfx::ShaderDiskCache::kDefaultMaxBytes,
            {}, {}, qiv::gfx::AngleSubBackend::D3D11);
        REQUIRE(angle_res.has_value());
        REQUIRE((*angle_res)->backed_gles_version() == 0x30000u);

        MiniSession sess(100u, **angle_res);
        qiv::gfx::QivGuestRingIOStream stream(
            *sess.to_host, *sess.from_host, [&]() { SetEvent(sess.wake_ev); }, nullptr);
        gfxstream::guest::ChecksumCalculator cs{};
        renderControl_qiv_encoder_context_t rc(&stream, &cs);
        gles2_qiv_encoder_context_t gl(&stream, &cs);

        const uint32_t surf = rc.rcCreateWindowSurface(&rc, 1u, 64u, 64u);
        const uint32_t ctx = rc.rcCreateContext(&rc, 1u, 0u, 0x30000u);
        REQUIRE(surf != 0u);
        REQUIRE(ctx != 0u);
        REQUIRE(rc.rcMakeCurrent(&rc, ctx, surf, surf) == 0);

        gl.glDispatchCompute(&gl, 1u, 1u, 1u);
        gl.glMemoryBarrier(&gl, 0xFFFFFFFFu);
        gl.glCopyImageSubData(&gl, 0u, 0x0DE1u, 0, 0, 0, 0, 0u, 0x0DE1u, 0, 0, 0, 0, 4, 4, 1);
        gl.glPatchParameteri(&gl, 0x8E72u, 3);
        gl.glTexBuffer(&gl, 0x8C2Au, 0x8058u, 0u);
        (void)gl.glGetProgramResourceIndex(&gl, 0u, 0x92E6u, "Data");
        (void)gl.glGetGraphicsResetStatus(&gl);

        // Session must stay alive and responsive after ES 3.1/3.2 calls on an ES 3.0 worker.
        REQUIRE(rc.rcGetRendererVersion(&rc) == 0x00030000);
        (void)gl.glGetError(&gl);
        REQUIRE(std::atomic_ref<uint32_t>(sess.hdr.state).load(std::memory_order_acquire) !=
                QIV_ASG_CTX_STATE_ERROR);
        REQUIRE(rc.rcMakeCurrent(&rc, 0u, 0u, 0u) == 0);
        rc.rcDestroyContext(&rc, ctx);
        rc.rcDestroyWindowSurface(&rc, surf);
    }

    // B. Real ES 3.2 ANGLE Vulkan execution: compute SSBO, introspection, indirect draw + separate vertex binding,
    //    CopyImageSubData, DrawElementsBaseVertex, and real glGetInternalformativBuf.
    {
        qiv::gfx::FramePresenter presenter;
        auto angle_res = qiv::gfx::AngleBackend::create(
            sc_res->device(), &presenter, {}, {}, qiv::gfx::ShaderDiskCache::kDefaultMaxBytes,
            {}, {}, qiv::gfx::AngleSubBackend::Vulkan);
        INFO((angle_res.has_value() ? std::string("OK") : angle_res.error()));
        REQUIRE(angle_res.has_value());
        REQUIRE((*angle_res)->is_vulkan_backend());
        REQUIRE((*angle_res)->backed_gles_version() == 0x30002u);

        MiniSession sess(101u, **angle_res);
        qiv::gfx::QivGuestRingIOStream stream(
            *sess.to_host, *sess.from_host, [&]() { SetEvent(sess.wake_ev); }, nullptr);
        gfxstream::guest::ChecksumCalculator cs{};
        renderControl_qiv_encoder_context_t rc(&stream, &cs);
        gles2_qiv_encoder_context_t gl(&stream, &cs);

        const uint32_t surf = rc.rcCreateWindowSurface(&rc, 1u, 64u, 64u);
        const uint32_t ctx = rc.rcCreateContext(&rc, 1u, 0u, 0x30002u);
        REQUIRE(surf != 0u);
        REQUIRE(ctx != 0u);
        REQUIRE(rc.rcMakeCurrent(&rc, ctx, surf, surf) == 0);

        // 1. ES 3.1 Compute Shader writing 0x13579BDFu + idx into an SSBO.
        constexpr const char* kComputeSrc =
            "#version 310 es\n"
            "layout(local_size_x = 16, local_size_y = 1, local_size_z = 1) in;\n"
            "layout(std430, binding = 0) buffer OutBuf { uint data[]; };\n"
            "void main() {\n"
            "    uint i = gl_GlobalInvocationID.x;\n"
            "    data[i] = 0x13579BDFu + i;\n"
            "}\n";
        const GLuint cs_id = gl.glCreateShader(&gl, 0x91B9u /*GL_COMPUTE_SHADER*/);
        REQUIRE(cs_id != 0u);
        gl.glShaderString(&gl, cs_id, kComputeSrc, static_cast<GLsizei>(std::strlen(kComputeSrc)));
        gl.glCompileShader(&gl, cs_id);
        GLint compiled = 0;
        gl.glGetShaderiv(&gl, cs_id, 0x8B81u, &compiled);
        REQUIRE(compiled == 1);

        const GLuint cprog = gl.glCreateProgram(&gl);
        gl.glAttachShader(&gl, cprog, cs_id);
        gl.glLinkProgram(&gl, cprog);
        GLint linked = 0;
        gl.glGetProgramiv(&gl, cprog, 0x8B82u, &linked);
        REQUIRE(linked == 1);

        // Introspect SSBO block via ES 3.1 program interface query opcodes.
        GLint num_ssbo = 0;
        gl.glGetProgramInterfaceivBuf(&gl, cprog, 0x92E6u /*GL_SHADER_STORAGE_BLOCK*/, 0x92F5u /*GL_ACTIVE_RESOURCES*/, 1, &num_ssbo);
        REQUIRE(num_ssbo == 1);
        const GLuint blk_idx = gl.glGetProgramResourceIndex(&gl, cprog, 0x92E6u, "OutBuf");
        REQUIRE(blk_idx == 0u);
        GLsizei name_len = 0;
        char blk_name[64]{};
        gl.glGetProgramResourceNameBuf(&gl, cprog, 0x92E6u, blk_idx, 64, &name_len, blk_name);
        REQUIRE(std::string(blk_name) == "OutBuf");
        const GLenum prop = 0x9302u /*GL_BUFFER_BINDING*/;
        GLsizei prop_len = 0;
        GLint binding_val = -1;
        gl.glGetProgramResourceivBuf(&gl, cprog, 0x92E6u, blk_idx, 1, &prop, 1, &prop_len, &binding_val);
        REQUIRE(prop_len == 1);
        REQUIRE(binding_val == 0);

        GLuint ssbo = 0u;
        gl.glGenBuffers(&gl, 1, &ssbo);
        REQUIRE(ssbo != 0u);
        std::array<uint32_t, 16> zeros{};
        gl.glBindBuffer(&gl, 0x90D2u /*GL_SHADER_STORAGE_BUFFER*/, ssbo);
        gl.glBufferData(&gl, 0x90D2u, static_cast<GLsizeiptr>(sizeof(zeros)), zeros.data(), 0x88E8u /*GL_DYNAMIC_DRAW*/);
        gl.glBindBufferBase(&gl, 0x90D2u, 0u, ssbo);
        gl.glUseProgram(&gl, cprog);
        gl.glDispatchCompute(&gl, 1u, 1u, 1u);
        gl.glMemoryBarrier(&gl, 0x00002000u /*GL_SHADER_STORAGE_BARRIER_BIT*/ | 0x00000200u /*GL_BUFFER_UPDATE_BARRIER_BIT*/);

        std::array<uint32_t, 16> out_vals{};
        const GLboolean read_ok = gl.glGetBufferSubDataBuf(
            &gl, 0x90D2u, 0, static_cast<uint32_t>(sizeof(out_vals)), out_vals.data());
        REQUIRE(read_ok == 1u);
        for (uint32_t i = 0u; i < 16u; ++i) {
            CHECK(out_vals[i] == 0x13579BDFu + i);
        }

        // 2. Real MSAA internalformat query (GL_RENDERBUFFER + GL_RGBA8).
        GLint num_sample_counts = 0;
        gl.glGetInternalformativBuf(&gl, 0x8D41u /*GL_RENDERBUFFER*/, 0x8058u /*GL_RGBA8*/, 0x9380u /*GL_NUM_SAMPLE_COUNTS*/, 1, &num_sample_counts);
        REQUIRE(num_sample_counts >= 1);
        std::vector<GLint> samples(static_cast<size_t>(std::min(num_sample_counts, 16)), 0);
        gl.glGetInternalformativBuf(&gl, 0x8D41u, 0x8058u, 0x80A9u /*GL_SAMPLES*/, static_cast<GLsizei>(samples.size()), samples.data());
        REQUIRE(samples[0] >= 4);

        // 3. DrawArraysIndirect + separate vertex binding + CopyImageSubData + DrawElementsBaseVertex.
        constexpr const char* kVs =
            "#version 310 es\n"
            "layout(location = 0) in vec2 aPos;\n"
            "void main() { gl_Position = vec4(aPos, 0.0, 1.0); }\n";
        constexpr const char* kFs =
            "#version 310 es\n"
            "precision mediump float;\n"
            "uniform vec4 uColor;\n"
            "out vec4 oColor;\n"
            "void main() { oColor = uColor; }\n";
        const GLuint vs = gl.glCreateShader(&gl, 0x8B31u);
        gl.glShaderString(&gl, vs, kVs, static_cast<GLsizei>(std::strlen(kVs)));
        gl.glCompileShader(&gl, vs);
        const GLuint fs = gl.glCreateShader(&gl, 0x8B30u);
        gl.glShaderString(&gl, fs, kFs, static_cast<GLsizei>(std::strlen(kFs)));
        gl.glCompileShader(&gl, fs);
        const GLuint rprog = gl.glCreateProgram(&gl);
        gl.glAttachShader(&gl, rprog, vs);
        gl.glAttachShader(&gl, rprog, fs);
        gl.glLinkProgram(&gl, rprog);
        linked = 0;
        gl.glGetProgramiv(&gl, rprog, 0x8B82u, &linked);
        REQUIRE(linked == 1);
        const GLint u_color = gl.glGetUniformLocation(&gl, rprog, "uColor");
        REQUIRE(u_color >= 0);

        GLuint texs[2]{};
        gl.glGenTextures(&gl, 2, texs);
        for (GLuint t : texs) {
            gl.glBindTexture(&gl, 0x0DE1u, t);
            gl.glTexStorage2D(&gl, 0x0DE1u, 1, 0x8058u /*GL_RGBA8*/, 16, 16);
        }
        GLuint fbos[2]{};
        gl.glGenFramebuffers(&gl, 2, fbos);
        gl.glBindFramebuffer(&gl, 0x8D40u, fbos[0]);
        gl.glFramebufferTexture2D(&gl, 0x8D40u, 0x8CE0u, 0x0DE1u, texs[0], 0);
        REQUIRE(gl.glCheckFramebufferStatus(&gl, 0x8D40u) == 0x8CD5u);
        gl.glBindFramebuffer(&gl, 0x8D40u, fbos[1]);
        gl.glFramebufferTexture2D(&gl, 0x8D40u, 0x8CE0u, 0x0DE1u, texs[1], 0);
        REQUIRE(gl.glCheckFramebufferStatus(&gl, 0x8D40u) == 0x8CD5u);

        GLuint vao = 0u, vbo = 0u, ind = 0u, ibo = 0u;
        gl.glGenVertexArrays(&gl, 1, &vao);
        gl.glGenBuffers(&gl, 1, &vbo);
        gl.glGenBuffers(&gl, 1, &ind);
        gl.glGenBuffers(&gl, 1, &ibo);
        gl.glBindVertexArray(&gl, vao);
        // 6 vertices: 0..2 fullscreen triangle (for indirect), 3..5 fullscreen triangle (for basevertex=3).
        const float verts[12] = {
            -1.0f, -1.0f,  3.0f, -1.0f, -1.0f, 3.0f,
            -1.0f, -1.0f,  3.0f, -1.0f, -1.0f, 3.0f,
        };
        gl.glBindBuffer(&gl, 0x8892u, vbo);
        gl.glBufferData(&gl, 0x8892u, sizeof(verts), verts, 0x88E4u);
        gl.glEnableVertexAttribArray(&gl, 0u);
        gl.glVertexAttribFormat(&gl, 0u, 2, 0x1406u, 0u, 0u);
        gl.glVertexAttribBinding(&gl, 0u, 1u);
        gl.glBindVertexBuffer(&gl, 1u, vbo, 0, static_cast<GLsizei>(2u * sizeof(float)));

        const uint32_t indirect_cmd[4] = {3u, 1u, 0u, 0u};
        gl.glBindBuffer(&gl, 0x8F3Fu /*GL_DRAW_INDIRECT_BUFFER*/, ind);
        gl.glBufferData(&gl, 0x8F3Fu, sizeof(indirect_cmd), indirect_cmd, 0x88E4u);

        gl.glBindFramebuffer(&gl, 0x8D40u, fbos[0]);
        gl.glViewport(&gl, 0, 0, 16, 16);
        gl.glClearColor(&gl, 0.0f, 0.0f, 0.0f, 1.0f);
        gl.glClear(&gl, 0x00004000u);
        gl.glUseProgram(&gl, rprog);
        gl.glUniform4f(&gl, u_color, 0.0f, 0.8f, 0.9f, 1.0f);
        gl.glDrawArraysIndirectOffset(&gl, 0x0004u, 0u);

        // Copy texs[0] -> texs[1] using ES 3.2 glCopyImageSubData and verify pixel.
        gl.glCopyImageSubData(&gl, texs[0], 0x0DE1u, 0, 0, 0, 0, texs[1], 0x0DE1u, 0, 0, 0, 0, 16, 16, 1);
        gl.glBindFramebuffer(&gl, 0x8D40u, fbos[1]);
        uint8_t px[4]{};
        gl.glReadPixelsBuf(&gl, 8, 8, 1, 1, 0x1908u, 0x1401u, px, 4u);
        CHECK(px[0] <= 4u);
        CHECK(px[1] >= 195u);
        CHECK(px[2] >= 220u);

        // DrawElementsBaseVertex with basevertex=3 -> bright yellow into fbos[1].
        const uint16_t indices[3] = {0u, 1u, 2u};
        gl.glBindBuffer(&gl, 0x8893u /*GL_ELEMENT_ARRAY_BUFFER*/, ibo);
        gl.glBufferData(&gl, 0x8893u, sizeof(indices), indices, 0x88E4u);
        gl.glUniform4f(&gl, u_color, 1.0f, 1.0f, 0.0f, 1.0f);
        gl.glDrawElementsBaseVertexOffset(&gl, 0x0004u, 3, 0x1403u /*GL_UNSIGNED_SHORT*/, 0u, 3);
        gl.glReadPixelsBuf(&gl, 8, 8, 1, 1, 0x1908u, 0x1401u, px, 4u);
        CHECK(px[0] >= 250u);
        CHECK(px[1] >= 250u);
        CHECK(px[2] <= 4u);
        REQUIRE(gl.glGetError(&gl) == 0u);

        REQUIRE(rc.rcMakeCurrent(&rc, 0u, 0u, 0u) == 0);
        rc.rcDestroyContext(&rc, ctx);
        rc.rcDestroyWindowSurface(&rc, surf);
    }
}

TEST_CASE("Phase 7B.6B Review Fix Regressions: video VkImage lifetime, timeout fence safety, retired bounds, D3D11 fallback, and post-fallback ES3 downgrade",
          "[gfx][angle][hw][phase7b6b_review]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer 7B.6B Review Fix Test";
    wcfg.width = 256;
    wcfg.height = 256;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 256, 256, false);
    REQUIRE(sc_res.has_value());
    auto& swapchain = *sc_res;

    auto make_shared_rgba_tex = [&](uint32_t w, uint32_t h, uint32_t rgba_pixel,
                                    Microsoft::WRL::ComPtr<ID3D11Texture2D>& out_tex,
                                    Microsoft::WRL::ComPtr<IDXGIKeyedMutex>& out_km,
                                    HANDLE& out_nt_handle) {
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
        REQUIRE(SUCCEEDED(swapchain.device()->CreateTexture2D(&td, nullptr, &out_tex)));
        REQUIRE(SUCCEEDED(out_tex.As(&out_km)));
        if (rgba_pixel != 0u) {
            std::vector<uint32_t> px(static_cast<size_t>(w) * h, rgba_pixel);
            REQUIRE(out_km->AcquireSync(0u, 1000u) == S_OK);
            swapchain.context()->UpdateSubresource(out_tex.Get(), 0u, nullptr, px.data(), w * 4u, 0u);
            swapchain.context()->Flush();
            REQUIRE(out_km->ReleaseSync(0u) == S_OK);
        }
        Microsoft::WRL::ComPtr<IDXGIResource1> res1;
        REQUIRE(SUCCEEDED(out_tex.As(&res1)));
        REQUIRE(SUCCEEDED(res1->CreateSharedHandle(
            nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &out_nt_handle)));
        REQUIRE(out_nt_handle != nullptr);
    };

    // 1. Critical #1: Concurrent evict_video_shared_handle during copy_video_shared_to_color_buffer
    //    must NEVER destroy the imported VkImage while a copy thread still holds a reference.
    SECTION("Critical #1: video shared VkImage stays alive across concurrent eviction and cleans up after transfer") {
        qiv::gfx::FramePresenter presenter;
        std::atomic<bool> evict_armed{false};
        std::atomic<bool> destroyed_mid_borrow{false};
        HANDLE evict_target = nullptr;
        qiv::gfx::AngleBackend* raw_angle = nullptr;

        qiv::gfx::AngleVkCopyTestHooks hooks{};
        hooks.before_video_copy_transfer = [&]() -> bool {
            if (!evict_armed.load(std::memory_order_acquire) || raw_angle == nullptr || evict_target == nullptr) {
                return true;
            }
            const uint64_t before = raw_angle->vk_images_destroyed_count();
            raw_angle->evict_video_shared_handle(evict_target);
            const uint64_t after = raw_angle->vk_images_destroyed_count();
            if (after > before) {
                destroyed_mid_borrow.store(true, std::memory_order_release);
                return false; // Avoid submitting destroyed VkImage to GPU driver during RED verification.
            }
            return true;
        };

        auto angle_res = qiv::gfx::AngleBackend::create(
            swapchain.device(), &presenter, {}, {}, qiv::gfx::ShaderDiskCache::kDefaultMaxBytes,
            hooks, {}, qiv::gfx::AngleSubBackend::Vulkan);
        REQUIRE(angle_res.has_value());
        raw_angle = angle_res->get();

        qiv::gfx::ColorBufferToken tok{};
        const uint32_t cb = raw_angle->create_color_buffer(64u, 64u, 0x1908u, 0ULL, {}, 0u, &tok);
        REQUIRE(cb != 0u);

        Microsoft::WRL::ComPtr<ID3D11Texture2D> src_tex;
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> src_km;
        HANDLE h_src = nullptr;
        make_shared_rgba_tex(64u, 64u, 0xFF00FF00u, src_tex, src_km, h_src);
        evict_target = h_src;

        // Warm cache once.
        REQUIRE(raw_angle->copy_video_shared_to_color_buffer(cb, tok, h_src, 64u, 64u) ==
                qiv::gfx::ColorBufferAuthResult::Ok);
        const uint64_t baseline_destroyed = raw_angle->vk_images_destroyed_count();

        // Arm deterministic eviction right after resolve_video_shared_surface_locked returns.
        evict_armed.store(true, std::memory_order_release);
        const auto copy_rc = raw_angle->copy_video_shared_to_color_buffer(cb, tok, h_src, 64u, 64u);
        evict_armed.store(false, std::memory_order_release);

        CHECK_FALSE(destroyed_mid_borrow.load(std::memory_order_acquire));
        CHECK(copy_rc == qiv::gfx::ColorBufferAuthResult::Ok);
        CHECK(raw_angle->vk_images_destroyed_count() >= baseline_destroyed + 1ULL);

        // Verify transferred pixel is actually green (0, 255, 0, 255).
        std::vector<uint8_t> rb(64u * 64u * 4u, 0u);
        if (copy_rc == qiv::gfx::ColorBufferAuthResult::Ok) {
            REQUIRE(raw_angle->read_color_buffer(cb, 0u, 0u, 64u, 64u, 0x1908u, 0x1401u, rb.data(),
                                                 static_cast<uint32_t>(rb.size())) == 0);
            const size_t mid = (32u * 64u + 32u) * 4u;
            CHECK(rb[mid + 0u] <= 4u);
            CHECK(rb[mid + 1u] >= 250u);
            CHECK(rb[mid + 2u] <= 4u);
        }

        // Concurrent 2-thread stress race: copy vs evict across 80 iterations.
        if (!destroyed_mid_borrow.load(std::memory_order_acquire)) {
            std::atomic<bool> stop_race{false};
            std::thread evictor([&]() {
                while (!stop_race.load(std::memory_order_acquire)) {
                    raw_angle->evict_video_shared_handle(h_src);
                    std::this_thread::yield();
                }
            });
            for (int i = 0; i < 80; ++i) {
                CHECK(raw_angle->copy_video_shared_to_color_buffer(cb, tok, h_src, 64u, 64u) ==
                      qiv::gfx::ColorBufferAuthResult::Ok);
            }
            stop_race.store(true, std::memory_order_release);
            evictor.join();
            raw_angle->evict_video_shared_handle(h_src);
        }

        CloseHandle(h_src);
        raw_angle->close_color_buffer(cb);
    }

    // 2. Important #2: After VK_TIMEOUT, transfer refuses to reset in-flight fence/cmdbuf and
    //    recovers once signaled; retired images are NOT unsafely drained inline without queue_wait_idle.
    SECTION("Important #2: in-flight fence guard on VK_TIMEOUT and no unsafe inline retired drain") {
        qiv::gfx::FramePresenter presenter;
        std::atomic<bool> force_timeout{false};
        qiv::gfx::AngleVkCopyTestHooks hooks{};
        hooks.force_vk_wait_timeout = [&]() {
            return force_timeout.load(std::memory_order_acquire);
        };

        auto angle_res = qiv::gfx::AngleBackend::create(
            swapchain.device(), &presenter, {}, {}, qiv::gfx::ShaderDiskCache::kDefaultMaxBytes,
            hooks, {}, qiv::gfx::AngleSubBackend::Vulkan);
        REQUIRE(angle_res.has_value());
        auto& angle = **angle_res;

        const uint32_t cb1 = angle.create_color_buffer(64u, 64u, 0x1908u);
        const uint32_t cb2 = angle.create_color_buffer(64u, 64u, 0x1908u);
        REQUIRE(cb1 != 0u);
        REQUIRE(cb2 != 0u);

        // Retire cb2 into retired queue (1 < threshold 8), then post cb1: inline transfer must NOT
        // destroy retired images without vkQueueWaitIdle.
        angle.close_color_buffer(cb2);
        angle.flush_dormant_color_buffers();
        REQUIRE(angle.pending_retired_vk_images() == 1u);
        REQUIRE(angle.post_color_buffer(cb1) == 0);
        CHECK(angle.pending_retired_vk_images() == 1u);

        // Trigger VK_TIMEOUT on post_color_buffer(cb1): fence/cmdbuf remain marked in-flight.
        force_timeout.store(true, std::memory_order_release);
        CHECK(angle.post_color_buffer(cb1) != 0);
        CHECK(angle.vk_xfer_in_flight_for_test());

        // Second post while still timed out must skip resetting fence/cmdbuf and fail cleanly.
        const uint64_t skipped_before = angle.vk_xfer_skipped_while_in_flight_for_test();
        CHECK(angle.post_color_buffer(cb1) != 0);
        CHECK(angle.vk_xfer_skipped_while_in_flight_for_test() == skipped_before + 1ULL);

        // Once the fence is no longer timing out, real GPU wait succeeds and transfers resume cleanly.
        force_timeout.store(false, std::memory_order_release);
        CHECK(angle.post_color_buffer(cb1) == 0);
        CHECK_FALSE(angle.vk_xfer_in_flight_for_test());

        angle.close_color_buffer(cb1);
    }

    // 3. Important #3: Repeated failed/unposted copy_vulkan_shared_to_color_buffer keeps retired bounded.
    SECTION("Important #3: retired VkImages stay bounded across repeated failed Vulkan shared copies") {
        qiv::gfx::FramePresenter presenter;
        auto angle_res = qiv::gfx::AngleBackend::create(
            swapchain.device(), &presenter, {}, {}, qiv::gfx::ShaderDiskCache::kDefaultMaxBytes,
            {}, {}, qiv::gfx::AngleSubBackend::Vulkan);
        REQUIRE(angle_res.has_value());
        auto& angle = **angle_res;

        const uint32_t cb = angle.create_color_buffer(64u, 64u, 0x1908u);
        REQUIRE(cb != 0u);

        // Mismatched 32x32 shared texture: vk_import_d3d11_nt_handle succeeds, then dimension check
        // fails without posting any frame; TempVkGuard retires each temporary import.
        Microsoft::WRL::ComPtr<ID3D11Texture2D> bad_tex;
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> bad_km;
        HANDLE h_bad = nullptr;
        make_shared_rgba_tex(32u, 32u, 0xFFFF0000u, bad_tex, bad_km, h_bad);
        CloseHandle(h_bad);

        for (int i = 0; i < 16; ++i) {
            REQUIRE_FALSE(angle.copy_vulkan_shared_to_color_buffer(cb, bad_tex.Get(), bad_km.Get(), 0ULL));
        }
        CHECK(angle.pending_retired_vk_images() < 8u);
        angle.close_color_buffer(cb);
    }

    // 4. Important #4: Post-try_init_vk failure under Auto falls back cleanly to ANGLE D3D11;
    //    explicit AngleSubBackend::Vulkan still fails closed.
    SECTION("Important #4: post-try_init_vk failure falls back to ANGLE D3D11 in Auto mode") {
        qiv::gfx::FramePresenter presenter;
        qiv::gfx::AngleVkCopyTestHooks hooks{};
        hooks.fail_vk_post_init = true;

        auto auto_res = qiv::gfx::AngleBackend::create(
            swapchain.device(), &presenter, {}, {}, qiv::gfx::ShaderDiskCache::kDefaultMaxBytes,
            hooks, {}, qiv::gfx::AngleSubBackend::Auto);
        INFO((auto_res.has_value() ? std::string("OK") : auto_res.error()));
        REQUIRE(auto_res.has_value());
        CHECK_FALSE((*auto_res)->is_vulkan_backend());
        CHECK((*auto_res)->backed_gles_version() == 0x30000u);

        auto explicit_vk_res = qiv::gfx::AngleBackend::create(
            swapchain.device(), &presenter, {}, {}, qiv::gfx::ShaderDiskCache::kDefaultMaxBytes,
            hooks, {}, qiv::gfx::AngleSubBackend::Vulkan);
        CHECK_FALSE(explicit_vk_res.has_value());
    }

    // 5. Important #5: Normal ANGLE D3D11 rejects 0x30002, while post-crash FallbackAngleOnly
    //    permits clamping 0x30002 -> 0x30000 for an already-booted ES 3.2 guest.
    SECTION("Important #5: post-crash fallback ES 3.x downgrade allows ES 3.2 request on D3D11 worker") {
        qiv::gfx::FramePresenter presenter;
        auto d3d_res = qiv::gfx::AngleBackend::create(
            swapchain.device(), &presenter, {}, {}, qiv::gfx::ShaderDiskCache::kDefaultMaxBytes,
            {}, {}, qiv::gfx::AngleSubBackend::D3D11);
        REQUIRE(d3d_res.has_value());
        auto& angle = **d3d_res;
        REQUIRE(angle.backed_gles_version() == 0x30000u);

        // Normal non-fallback D3D11 boot keeps strict 0x30002 rejection (Review Focus #4).
        REQUIRE(angle.create_context(1u, 0u, 0x30002u) == 0u);

        // Post-crash FallbackAngleOnly enables ES 3.x minor clamp so SurfaceFlinger/SystemUI recover.
        angle.set_allow_post_fallback_es3_downgrade(true);
        const uint32_t ctx = angle.create_context(1u, 0u, 0x30002u);
        REQUIRE(ctx != 0u);
        CHECK(angle.context_gl_major(ctx) == 3u);
        const uint32_t surf = angle.create_window_surface(1u, 64u, 64u);
        REQUIRE(surf != 0u);
        uint32_t bctx = 0u, bsurf = 0u;
        {
            std::lock_guard lock(angle.angle_mutex());
            REQUIRE(angle.make_current(ctx, surf, surf, bctx, bsurf) == 0);
            REQUIRE(angle.make_current(0u, 0u, 0u, bctx, bsurf) == 0);
        }
        angle.destroy_context(ctx);
        angle.destroy_window_surface(surf);
    }
}

TEST_CASE("Phase 7B.6B Deferred Minors HW: real 2x/4x MSAA default surfaces and zero redundant angle_device_ in Vulkan mode",
          "[gfx][angle][hw][phase7b6b_minors]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer 7B.6B Minors HW Test";
    wcfg.width = 256;
    wcfg.height = 256;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 256, 256, false);
    REQUIRE(sc_res.has_value());
    auto& swapchain = *sc_res;

    // Minor #7: ANGLE Vulkan skips creating redundant angle_device_, while D3D11 still creates it.
    {
        qiv::gfx::FramePresenter presenter;
        auto vk_res = qiv::gfx::AngleBackend::create(
            swapchain.device(), &presenter, {}, {}, qiv::gfx::ShaderDiskCache::kDefaultMaxBytes,
            {}, {}, qiv::gfx::AngleSubBackend::Vulkan);
        REQUIRE(vk_res.has_value());
        auto& vk_angle = **vk_res;
        REQUIRE(vk_angle.is_vulkan_backend());
        CHECK_FALSE(vk_angle.has_dedicated_angle_d3d11_device_for_test());

        // Minor #1A: EGLConfig id=8 (4x MSAA) backs a REAL multisampled default framebuffer and resolves cleanly on flush.
        const uint32_t cb = vk_angle.create_color_buffer(64u, 64u, 0x1908u);
        const uint32_t surf = vk_angle.create_window_surface(8u, 64u, 64u);
        const uint32_t ctx = vk_angle.create_context(8u, 0u, 0x30002u);
        REQUIRE(cb != 0u);
        REQUIRE(surf != 0u);
        REQUIRE(ctx != 0u);
        REQUIRE(vk_angle.set_window_color_buffer(surf, cb, 0u, 0u, 0u) == 0);

        uint32_t bctx = 0u, bsurf = 0u;
        GLint sample_buffers = -1;
        GLint samples = -1;
        {
            std::lock_guard lock(vk_angle.angle_mutex());
            REQUIRE(vk_angle.make_current(ctx, surf, surf, bctx, bsurf) == 0);
            vk_angle.procs().glGetIntegerv(0x80A8u /*GL_SAMPLE_BUFFERS*/, &sample_buffers);
            vk_angle.procs().glGetIntegerv(0x80A9u /*GL_SAMPLES*/, &samples);
            vk_angle.procs().glViewport(0, 0, 64, 64);
            vk_angle.procs().glClearColor(0.0f, 0.8f, 1.0f, 1.0f);
            vk_angle.procs().glClear(0x00004000u);
            vk_angle.procs().glFinish();
        }
        CHECK(sample_buffers == 1);
        CHECK(samples >= 4);
        REQUIRE(vk_angle.flush_window_color_buffer(surf, ctx) == 0);

        std::vector<uint8_t> px(64u * 64u * 4u, 0u);
        REQUIRE(vk_angle.read_color_buffer(cb, 0u, 0u, 64u, 64u, 0x1908u, 0x1401u, px.data(),
                                           static_cast<uint32_t>(px.size())) == 0);
        const size_t mid = (32u * 64u + 32u) * 4u;
        CHECK(px[mid + 0u] <= 4u);
        CHECK(px[mid + 1u] >= 198u);
        CHECK(px[mid + 2u] >= 250u);
        CHECK(vk_angle.cpu_readback_count() == 0ULL);

        {
            std::lock_guard lock(vk_angle.angle_mutex());
            REQUIRE(vk_angle.make_current(0u, 0u, 0u, bctx, bsurf) == 0);
        }
        vk_angle.destroy_context(ctx);
        vk_angle.destroy_window_surface(surf);
        vk_angle.close_color_buffer(cb);
    }

    {
        qiv::gfx::FramePresenter presenter;
        auto d3d_res = qiv::gfx::AngleBackend::create(
            swapchain.device(), &presenter, {}, {}, qiv::gfx::ShaderDiskCache::kDefaultMaxBytes,
            {}, {}, qiv::gfx::AngleSubBackend::D3D11);
        REQUIRE(d3d_res.has_value());
        CHECK((*d3d_res)->has_dedicated_angle_d3d11_device_for_test());
    }
}

TEST_CASE("AngleBackend shared ANGLE Vulkan EGLDisplay stays alive when sibling instance destructs",
          "[gfx][angle][hw][shared_display_refcount]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Shared Display Refcount Test";
    wcfg.width = 256;
    wcfg.height = 256;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 256, 256, false);
    REQUIRE(sc_res.has_value());
    auto& swapchain = *sc_res;

    class CountingBlobCache final : public qiv::gfx::IBlobCacheStore {
    public:
        bool put(std::span<const uint8_t>, std::span<const uint8_t>) noexcept override {
            puts.fetch_add(1u, std::memory_order_relaxed);
            return true;
        }
        size_t get(std::span<const uint8_t>, std::span<uint8_t>) noexcept override {
            gets.fetch_add(1u, std::memory_order_relaxed);
            return 0u;
        }
        std::vector<uint8_t> load_named_blob(std::string_view, size_t) noexcept override { return {}; }
        bool save_named_blob(std::string_view, std::span<const uint8_t>) noexcept override { return true; }
        uint64_t hit_count() const noexcept override { return 0u; }
        uint64_t miss_count() const noexcept override { return gets.load(std::memory_order_relaxed); }
        uint64_t put_count() const noexcept override { return puts.load(std::memory_order_relaxed); }
        uint64_t total_bytes() const noexcept override { return 0u; }
        uint64_t total_ops() const noexcept {
            return gets.load(std::memory_order_relaxed) + puts.load(std::memory_order_relaxed);
        }
        std::atomic<uint64_t> gets{0u};
        std::atomic<uint64_t> puts{0u};
    };

    auto shared_cache = std::make_shared<CountingBlobCache>();

    qiv::gfx::FramePresenter primary_presenter;
    auto primary_res = qiv::gfx::AngleBackend::create(
        swapchain.device(), &primary_presenter, {}, {}, qiv::gfx::ShaderDiskCache::kDefaultMaxBytes,
        {}, shared_cache, qiv::gfx::AngleSubBackend::Vulkan);
    REQUIRE(primary_res.has_value());
    auto primary = std::move(*primary_res);
    REQUIRE(primary->is_vulkan_backend());

    // Create and destroy an overlapping ANGLE Vulkan sibling sharing the same IBlobCacheStore.
    {
        qiv::gfx::FramePresenter sibling_presenter;
        auto sibling_res = qiv::gfx::AngleBackend::create(
            swapchain.device(), &sibling_presenter, {}, {}, qiv::gfx::ShaderDiskCache::kDefaultMaxBytes,
            {}, shared_cache, qiv::gfx::AngleSubBackend::Vulkan);
        REQUIRE(sibling_res.has_value());
        REQUIRE((*sibling_res)->is_vulkan_backend());
    }

    const uint64_t ops_before = shared_cache->total_ops();

    // Sibling destruction must NOT have eglTerminate()'d primary's shared EGLDisplay/VkDevice
    // nor evicted the still-referenced shared_cache from g_angle_blob_caches.
    const uint32_t cb = primary->create_color_buffer(64u, 64u, 0x1908u);
    const uint32_t surf = primary->create_window_surface(1u, 64u, 64u);
    const uint32_t ctx = primary->create_context(1u, 0u, 0x30002u);
    REQUIRE(cb != 0u);
    REQUIRE(surf != 0u);
    REQUIRE(ctx != 0u);
    REQUIRE(primary->set_window_color_buffer(surf, cb, 0u, 0u, 0u) == 0);

    uint32_t bctx = 0u, bsurf = 0u;
    {
        std::lock_guard lock(primary->angle_mutex());
        REQUIRE(primary->make_current(ctx, surf, surf, bctx, bsurf) == 0);
        // Compile and link a unique GLSL program to trigger ANGLE's EGL blob-cache callbacks.
        const char* vs_src =
            "#version 300 es\n"
            "layout(location=0) in vec2 p;\n"
            "void main(){ gl_Position = vec4(p, 0.0, 1.0); }\n";
        const char* fs_src =
            "#version 300 es\n"
            "precision mediump float;\n"
            "out vec4 o;\n"
            "void main(){ o = vec4(0.123, 0.456, 0.789, 1.0); }\n";
        const GLuint vs = primary->procs().glCreateShader(0x8B31u /*GL_VERTEX_SHADER*/);
        const GLuint fs = primary->procs().glCreateShader(0x8B30u /*GL_FRAGMENT_SHADER*/);
        primary->procs().glShaderSource(vs, 1, &vs_src, nullptr);
        primary->procs().glShaderSource(fs, 1, &fs_src, nullptr);
        primary->procs().glCompileShader(vs);
        primary->procs().glCompileShader(fs);
        const GLuint prog = primary->procs().glCreateProgram();
        primary->procs().glAttachShader(prog, vs);
        primary->procs().glAttachShader(prog, fs);
        primary->procs().glLinkProgram(prog);
        primary->procs().glUseProgram(prog);
        primary->procs().glViewport(0, 0, 64, 64);
        primary->procs().glClearColor(0.0f, 0.8f, 1.0f, 1.0f);
        primary->procs().glClear(0x00004000u);
        primary->procs().glFinish();
        primary->procs().glDeleteProgram(prog);
        primary->procs().glDeleteShader(vs);
        primary->procs().glDeleteShader(fs);
        REQUIRE(primary->make_current(0u, 0u, 0u, bctx, bsurf) == 0);
    }
    REQUIRE(shared_cache->total_ops() > ops_before);
    REQUIRE(primary->flush_window_color_buffer(surf, ctx) == 0);
    REQUIRE(primary->post_color_buffer(cb) == 0);
    REQUIRE(primary_presenter.presented_frame_count() >= 1u);
    REQUIRE(primary->cpu_readback_count() == 0ULL);

    primary->destroy_context(ctx);
    primary->destroy_window_surface(surf);
    primary->close_color_buffer(cb);
}
