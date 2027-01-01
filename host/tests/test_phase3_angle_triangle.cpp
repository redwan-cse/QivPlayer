#include <catch2/catch_test_macros.hpp>

#include "devices/device_set.hpp"
#include "gfx/angle_backend.hpp"
#include "shell/d3d11_compositor.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/win32_window.hpp"
#include "vmm/vm.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace {

// Test-harness-only staging readback used exclusively inside the verification gate
// to assert rendered pixel colors and frame-to-frame triangle rotation.
std::vector<uint8_t> snapshot_texture_rgba(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    ID3D11Texture2D* tex,
    IDXGIKeyedMutex* km,
    uint32_t& out_w,
    uint32_t& out_h) {
    if (device == nullptr || context == nullptr || tex == nullptr) {
        return {};
    }
    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    out_w = desc.Width;
    out_h = desc.Height;

    D3D11_TEXTURE2D_DESC st_desc = desc;
    st_desc.Usage = D3D11_USAGE_STAGING;
    st_desc.BindFlags = 0;
    st_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    st_desc.MiscFlags = 0;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&st_desc, nullptr, &staging))) {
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
    std::vector<uint8_t> out(static_cast<size_t>(out_w) * out_h * 4u);
    for (uint32_t y = 0; y < out_h; ++y) {
        std::memcpy(
            out.data() + static_cast<size_t>(y) * out_w * 4u,
            static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
            static_cast<size_t>(out_w) * 4u);
    }
    context->Unmap(staging.Get(), 0);
    return out;
}

size_t count_non_background_pixels(const std::vector<uint8_t>& rgba) noexcept {
    // Background clear is ~(15, 20, 36). Count pixels significantly brighter than background.
    size_t count = 0;
    for (size_t i = 0; i + 3u < rgba.size(); i += 4u) {
        const int dr = std::abs(static_cast<int>(rgba[i + 0u]) - 15);
        const int dg = std::abs(static_cast<int>(rgba[i + 1u]) - 20);
        const int db = std::abs(static_cast<int>(rgba[i + 2u]) - 36);
        if (dr + dg + db > 80) {
            ++count;
        }
    }
    return count;
}

size_t count_changed_pixels(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) noexcept {
    if (a.size() != b.size()) {
        return 0;
    }
    size_t changed = 0;
    for (size_t i = 0; i + 3u < a.size(); i += 4u) {
        const int diff = std::abs(static_cast<int>(a[i + 0u]) - static_cast<int>(b[i + 0u])) +
                         std::abs(static_cast<int>(a[i + 1u]) - static_cast<int>(b[i + 1u])) +
                         std::abs(static_cast<int>(a[i + 2u]) - static_cast<int>(b[i + 2u]));
        if (diff > 60) {
            ++changed;
        }
    }
    return changed;
}

} // namespace

TEST_CASE("Phase 3 Gate: Guest Linux gles_triangle renders >=120 FPS spinning ES 3.0 triangle zero-copy via ANGLE D3D11", "[phase3][hw]") {
    const std::filesystem::path root(QIV_SOURCE_DIR);
    const auto bzimage = root / "build" / "guest" / "bzImage";
    const auto initramfs = root / "build" / "guest" / "initramfs.cpio.gz";
    REQUIRE(std::filesystem::exists(bzimage));
    REQUIRE(std::filesystem::exists(initramfs));

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 3 Gate";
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
    REQUIRE(comp_res.has_value());
    auto compositor = std::move(*comp_res);

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(
        swapchain.device(), &presenter, {}, {},
        qiv::gfx::ShaderDiskCache::kDefaultMaxBytes, {}, {},
        qiv::gfx::AngleSubBackend::D3D11);
    INFO((angle_res.has_value() ? std::string("OK") : angle_res.error()));
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);
    INFO("gl_renderer=" << angle->gl_renderer_string());
    REQUIRE(angle->gl_renderer_string().find("Direct3D11") != std::string::npos);

    std::mutex serial_mu;
    std::string serial_log;
    qiv::vmm::VmConfig vcfg{};
    vcfg.bzimage_path = bzimage;
    vcfg.initramfs_path = initramfs;
    vcfg.vcpu_count = 2;
    vcfg.initial_ram_bytes = 256ULL << 20;
    vcfg.max_ram_bytes = 512ULL << 20;
    vcfg.serial_tx_cb = [&](uint8_t ch) {
        std::lock_guard lock(serial_mu);
        serial_log.push_back(static_cast<char>(ch));
    };

    auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    qiv::devices::DeviceSetConfig dcfg{};
    dcfg.asg_session_factory = angle->create_session_factory();
    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);

    devices->start();
    vm->start();

    auto wait_for_serial = [&](const std::string& needle, int timeout_ms) -> bool {
        const auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < dl) {
            {
                std::lock_guard lock(serial_mu);
                if (serial_log.find(needle) != std::string::npos) {
                    return true;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return false;
    };

    auto send_cmd = [&](const std::string& cmd) {
        vm->send_serial_input(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(cmd.data()), cmd.size()));
    };

    REQUIRE(wait_for_serial("QIV_PHASE1_READY", 5000));

    // Launch guest ES 3.0 triangle dynamically linked against libEGL_qiv.so + libGLESv2_qiv.so.
    send_cmd("/bin/gles_triangle --width 640 --height 480 --frames 300 --angle-step 0.05\n");

    std::vector<uint8_t> snap_early;
    uint32_t sw1 = 0, sh1 = 0, sw2 = 0, sh2 = 0;
    uint64_t early_fc = 0u;
    uint64_t last_compared_fc = 0u;
    uint64_t best_fc = 0u;
    size_t best_diff_pixels = 0u;
    size_t tri_pixels_best = 0u;
    size_t compared_snapshots = 0u;
    bool has_best = false;
    constexpr size_t kMinChangedPixels = 5000u;
    const float clear_bg[4] = {0.06f, 0.08f, 0.12f, 1.0f};

    auto evaluate_candidate = [&](ID3D11Texture2D* tex, IDXGIKeyedMutex* km, uint64_t cand_fc) {
        if (snap_early.empty() || tex == nullptr) {
            return;
        }
        uint32_t cw = 0u, ch = 0u;
        auto snap_cand = snapshot_texture_rgba(
            swapchain.device(), swapchain.context(), tex, km, cw, ch);
        if (snap_cand.empty()) {
            return;
        }
        ++compared_snapshots;
        last_compared_fc = cand_fc;
        const size_t cand_diff = count_changed_pixels(snap_early, snap_cand);
        if (!has_best || cand_diff > best_diff_pixels) {
            has_best = true;
            best_diff_pixels = cand_diff;
            best_fc = cand_fc;
            sw2 = cw;
            sh2 = ch;
            tri_pixels_best = count_non_background_pixels(snap_cand);
        }
    };

    const auto run_dl = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    bool done_seen = false;
    while (std::chrono::steady_clock::now() < run_dl) {
        const uint64_t fc = presenter.presented_frame_count();
        auto f = presenter.latest();
        if (f.srv != nullptr) {
            swapchain.begin_frame(clear_bg);
            compositor.draw(
                swapchain.context(), f.srv.Get(),
                swapchain.width(), swapchain.height(),
                f.width, f.height, f.y_inverted, f.keyed_mutex.Get());
            (void)swapchain.present(false, true);

            if (snap_early.empty() && fc >= 1u) {
                snap_early = snapshot_texture_rgba(
                    swapchain.device(), swapchain.context(), f.texture.Get(), f.keyed_mutex.Get(), sw1, sh1);
                if (!snap_early.empty()) {
                    early_fc = fc;
                    last_compared_fc = fc;
                }
            } else if (!snap_early.empty() && best_diff_pixels <= kMinChangedPixels && fc > last_compared_fc) {
                evaluate_candidate(f.texture.Get(), f.keyed_mutex.Get(), fc);
            }
        }
        {
            std::lock_guard lock(serial_mu);
            const size_t done_pos = serial_log.find("QIV_TRIANGLE_DONE");
            if (done_pos != std::string::npos && serial_log.find('\n', done_pos) != std::string::npos) {
                done_seen = true;
                if (best_diff_pixels <= kMinChangedPixels) {
                    const uint64_t final_fc = presenter.presented_frame_count();
                    auto f_last = presenter.latest();
                    if (snap_early.empty() && f_last.texture != nullptr) {
                        snap_early = snapshot_texture_rgba(
                            swapchain.device(), swapchain.context(),
                            f_last.texture.Get(), f_last.keyed_mutex.Get(), sw1, sh1);
                        if (!snap_early.empty()) {
                            early_fc = final_fc;
                            last_compared_fc = final_fc;
                        }
                    } else if (final_fc > last_compared_fc || compared_snapshots == 0u) {
                        evaluate_candidate(f_last.texture.Get(), f_last.keyed_mutex.Get(), final_fc);
                    }
                }
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    std::string log_copy;
    {
        std::lock_guard lock(serial_mu);
        log_copy = serial_log;
    }
    INFO(log_copy);
    REQUIRE(done_seen);
    REQUIRE(presenter.presented_frame_count() >= 300u);
    REQUIRE(angle->cpu_readback_count() == 0u);

    // Parse QIV_TRIANGLE_DONE frames=<N> elapsed_ms=<M> fps=<F> gl_err=0x<E>
    const size_t pos = log_copy.find("QIV_TRIANGLE_DONE");
    REQUIRE(pos != std::string::npos);
    unsigned long long parsed_frames = 0;
    double parsed_elapsed_ms = 0.0;
    double parsed_fps = 0.0;
    unsigned parsed_err = 0xFFFFu;
    const int matched = sscanf_s(
        log_copy.c_str() + pos,
        "QIV_TRIANGLE_DONE frames=%llu elapsed_ms=%lf fps=%lf gl_err=0x%x",
        &parsed_frames, &parsed_elapsed_ms, &parsed_fps, &parsed_err);
    REQUIRE(matched == 4);
    REQUIRE(parsed_frames == 300ULL);
    REQUIRE(parsed_err == 0u);
    REQUIRE(parsed_fps >= 120.0);

    // Verify rendered pixels exist AND rotated between early and best later snapshot.
    REQUIRE(sw1 == 640u);
    REQUIRE(sh1 == 480u);
    REQUIRE(sw2 == 640u);
    REQUIRE(sh2 == 480u);
    REQUIRE(compared_snapshots >= 1u);
    const size_t tri_pixels_early = count_non_background_pixels(snap_early);
    std::printf(
        "[Phase3] early_fc=%llu best_fc=%llu best_diff=%zu compared=%zu tri_early=%zu tri_best=%zu fps=%.2f\n",
        static_cast<unsigned long long>(early_fc),
        static_cast<unsigned long long>(best_fc),
        best_diff_pixels,
        compared_snapshots,
        tri_pixels_early,
        tri_pixels_best,
        parsed_fps);
    std::fflush(stdout);
    INFO("early_fc=" << early_fc
         << " best_fc=" << best_fc
         << " best_diff=" << best_diff_pixels
         << " compared=" << compared_snapshots
         << " tri_early=" << tri_pixels_early
         << " tri_best=" << tri_pixels_best
         << " fps=" << parsed_fps);
    REQUIRE(tri_pixels_early > 10000u);
    REQUIRE(tri_pixels_best > 10000u);
    REQUIRE(best_diff_pixels > kMinChangedPixels);

    // Verify 4 MiB slot was decommitted cleanly on normal guest exit.
    const auto reclaim_dl = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (devices->asg_device()->active_context_count() != 0u &&
           std::chrono::steady_clock::now() < reclaim_dl) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(devices->asg_device()->active_context_count() == 0u);
    REQUIRE(devices->asg_device()->aperture_committed_bytes() == 0u);

    // Review Focus #1: Abrupt SIGKILL while rendering must reclaim slot & join RenderThread.
    const uint64_t before_kill_frames = presenter.presented_frame_count();
    send_cmd("/bin/gles_triangle --width 320 --height 240 --frames 0 &\n");
    const auto active_dl = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while ((devices->asg_device()->active_context_count() == 0u ||
            presenter.presented_frame_count() <= before_kill_frames + 5u) &&
           std::chrono::steady_clock::now() < active_dl) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(devices->asg_device()->active_context_count() == 1u);
    REQUIRE(devices->asg_device()->aperture_committed_bytes() == QIV_ASG_SLOT_SIZE);

    send_cmd("kill -9 $! 2>/dev/null; wait 2>/dev/null; printf 'SIGKILL_%s\\n' CLEAN\n");
    REQUIRE(wait_for_serial("SIGKILL_CLEAN", 3000));

    const auto kill_reclaim_dl = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (devices->asg_device()->active_context_count() != 0u &&
           std::chrono::steady_clock::now() < kill_reclaim_dl) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(devices->asg_device()->active_context_count() == 0u);
    REQUIRE(devices->asg_device()->aperture_committed_bytes() == 0u);

    // Clean fast VM stop and 0 HLT exits.
    const auto stop_t0 = std::chrono::steady_clock::now();
    vm->request_stop();
    vm->join();
    devices->stop();
    const double stop_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - stop_t0).count();
    const auto stats = vm->aggregate_exit_stats();

    devices.reset();
    vm.reset();
    angle.reset();

    INFO("phase3_fps=" << parsed_fps << " stop_ms=" << stop_ms << " halt_exits=" << stats.halt_exits);
    REQUIRE(stats.halt_exits == 0u);
    REQUIRE(stop_ms < 500.0);
}
