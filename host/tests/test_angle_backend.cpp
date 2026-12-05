#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_ring.h>
#include <qiv/gfx/ring_io_stream.hpp>
#include "gfx/angle_backend.hpp"
#include "gfx/render_thread.hpp"
#include "shell/d3d11_compositor.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/win32_window.hpp"

#include "egl_qiv_enc.h"
#include "gles2_qiv_enc.h"
#include "renderControl_qiv_enc.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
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
    if (km != nullptr && FAILED(km->AcquireSync(0, 1000))) {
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

TEST_CASE("AngleBackend returns clean diagnostic when ANGLE DLLs are absent", "[gfx][angle]") {
    qiv::gfx::FramePresenter presenter;
    auto res = qiv::gfx::AngleBackend::create(
        nullptr,
        &presenter,
        std::filesystem::path("Z:\\qiv_nonexistent_angle_dir_12345"));
    REQUIRE_FALSE(res.has_value());
    REQUIRE_FALSE(res.error().empty());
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
    auto angle_res = qiv::gfx::AngleBackend::create(swapchain.device(), &presenter);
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

    std::thread render_thread([&]() {
        handler->run(channel);
    });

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

    stop_flag.store(true, std::memory_order_release);
    SetEvent(wake_ev);
    render_thread.join();
    CloseHandle(wake_ev);
}
