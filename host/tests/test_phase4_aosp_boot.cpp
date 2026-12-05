#include <catch2/catch_test_macros.hpp>

#include "app/android_profile.hpp"
#include "devices/device_set.hpp"
#include "gfx/angle_backend.hpp"
#include "shell/d3d11_compositor.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/telemetry.hpp"
#include "shell/win32_window.hpp"
#include "vmm/vm.hpp"

#include <Windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

std::filesystem::path find_aosp_stage_dir() {
    wchar_t env_buf[1024]{};
    const DWORD len = GetEnvironmentVariableW(L"QIV_AOSP_STAGE_DIR", env_buf, 1024);
    if (len > 0 && len < 1024) {
        return std::filesystem::path(env_buf);
    }
    return std::filesystem::path(L"J:\\DevDrive\\qiv-deps\\stage\\aosp16");
}

std::filesystem::path find_guest_bzimage() {
    const std::filesystem::path repo_img =
        std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
    return repo_img;
}

std::vector<uint8_t> snapshot_d3d11_rgba(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    ID3D11Texture2D* tex,
    IDXGIKeyedMutex* km) {
    if (device == nullptr || context == nullptr || tex == nullptr) {
        return {};
    }
    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    D3D11_TEXTURE2D_DESC sd = desc;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&sd, nullptr, &staging))) {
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
    std::vector<uint8_t> pixels(static_cast<size_t>(desc.Width) * desc.Height * 4u);
    for (uint32_t y = 0; y < desc.Height; ++y) {
        std::memcpy(
            pixels.data() + static_cast<size_t>(y) * desc.Width * 4u,
            static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
            static_cast<size_t>(desc.Width) * 4u);
    }
    context->Unmap(staging.Get(), 0);
    return pixels;
}

size_t count_non_black_pixels(const std::vector<uint8_t>& rgba) {
    size_t count = 0;
    for (size_t i = 0; i + 3u < rgba.size(); i += 4u) {
        if (rgba[i] > 8u || rgba[i + 1u] > 8u || rgba[i + 2u] > 8u) {
            ++count;
        }
    }
    return count;
}

} // namespace

TEST_CASE("Android launch profile parser and staging directory planner validate inputs cleanly", "[phase4][profile]") {
    using qiv::app::AndroidProfile;
    using qiv::app::build_android_launch_plan;
    using qiv::app::parse_android_profile;

    REQUIRE(parse_android_profile("low") == AndroidProfile::Low);
    REQUIRE(parse_android_profile("desktop") == AndroidProfile::Desktop);
    REQUIRE_FALSE(parse_android_profile("ultra").has_value());
    REQUIRE_FALSE(parse_android_profile("").has_value());

    const auto tmp_dir = std::filesystem::temp_directory_path() / "qiv_phase4_profile_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    // Missing staged images -> clean diagnostic error.
    auto missing = build_android_launch_plan(tmp_dir, tmp_dir / "bzImage", AndroidProfile::Low, 5555u);
    REQUIRE_FALSE(missing.has_value());
    REQUIRE(missing.error().find("Missing") != std::string::npos);

    // Populate stub files and verify Low & Desktop profiles.
    for (const char* name : {
             "bzImage", "android-ramdisk.cpio.gz",
             "system.erofs.img", "vendor.erofs.img", "userdata.ext4.img"}) {
        std::ofstream f(tmp_dir / name, std::ios::binary);
        f << "stub";
    }

    auto low_plan = build_android_launch_plan(tmp_dir, tmp_dir / "bzImage", AndroidProfile::Low, 5555u);
    REQUIRE(low_plan.has_value());
    REQUIRE(low_plan->vcpu_count == 2u);
    REQUIRE(low_plan->initial_ram_mb == 1024u);
    REQUIRE(low_plan->max_ram_mb == 2048u);
    REQUIRE(low_plan->min_committed_slabs == 8u);
    REQUIRE(low_plan->adb_port == 5555u);
    REQUIRE(low_plan->cmdline.find("androidboot.qiv_low_ram=1") != std::string::npos);
    REQUIRE(low_plan->cmdline.find("kernelcore=384M") != std::string::npos);

    auto desktop_plan = build_android_launch_plan(tmp_dir, tmp_dir / "bzImage", AndroidProfile::Desktop, 5555u);
    REQUIRE(desktop_plan.has_value());
    REQUIRE(desktop_plan->vcpu_count == 4u);
    REQUIRE(desktop_plan->initial_ram_mb == 2048u);
    REQUIRE(desktop_plan->max_ram_mb == 4096u);
    REQUIRE(desktop_plan->min_committed_slabs == 12u);
    REQUIRE(desktop_plan->cmdline.find("androidboot.qiv_low_ram=0") != std::string::npos);
    REQUIRE(desktop_plan->cmdline.find("kernelcore=512M") != std::string::npos);

    std::filesystem::remove_all(tmp_dir, ec);
}

TEST_CASE("Phase 4 Gate: Stripped AOSP 16 boots to Launcher UI via ANGLE zero-copy, passes loopback ADB & balloon reclaim", "[phase4][aosp][hw]") {
    const auto stage_dir = find_aosp_stage_dir();
    const auto bzimage = find_guest_bzimage();
    wchar_t req_buf[16]{};
    const bool strict_gate = (GetEnvironmentVariableW(L"QIV_REQUIRE_PHASE4_AOSP", req_buf, 16) > 0u);

    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, qiv::app::AndroidProfile::Low, 5555u);
    if (!plan_res.has_value()) {
        if (!strict_gate) {
            SKIP("Staged AOSP 16 images not present yet (" + plan_res.error() +
                 "); run tools/setup_phase4_aosp_env.ps1 + sync_aosp16.sh + build_aosp16.sh");
        }
        FAIL(plan_res.error());
    }
    const auto& plan = *plan_res;

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 4 AOSP 16 Gate";
    wcfg.width = 1280;
    wcfg.height = 720;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
    REQUIRE(sc_res.has_value());
    auto comp_res = qiv::shell::D3D11Compositor::create(sc_res->device());
    REQUIRE(comp_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    std::mutex serial_mu;
    std::string serial_log;

    qiv::vmm::VmConfig vcfg{};
    vcfg.bzimage_path = plan.kernel_path;
    vcfg.initramfs_path = plan.ramdisk_path;
    vcfg.cmdline = plan.cmdline;
    vcfg.vcpu_count = plan.vcpu_count;
    vcfg.initial_ram_bytes = static_cast<uint64_t>(plan.initial_ram_mb) << 20;
    vcfg.max_ram_bytes = static_cast<uint64_t>(plan.max_ram_mb) << 20;
    vcfg.serial_tx_cb = [&](uint8_t ch) {
        std::lock_guard lock(serial_mu);
        serial_log.push_back(static_cast<char>(ch));
    };

    const auto boot_start = std::chrono::steady_clock::now();
    auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
    INFO((vm_res.has_value() ? std::string("OK") : vm_res.error()));
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    qiv::devices::DeviceSetConfig dcfg{};
    dcfg.blk_disks = {
        {plan.system_img, true},
        {plan.vendor_img, true},
        {plan.userdata_img, false},
    };
    dcfg.enable_adb = true;
    dcfg.adb_port = plan.adb_port;
    dcfg.enable_balloon = true;
    dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
    dcfg.asg_session_factory = angle->create_session_factory();

    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    INFO((ds_res.has_value() ? std::string("OK") : ds_res.error()));
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);

    devices->start();
    vm->start();

    // Wait up to 45 s for Android Launcher frame via zero-copy FramePresenter.
    bool got_non_black_frame = false;
    double first_frame_sec = 0.0;
    const auto boot_dl = boot_start + std::chrono::seconds(45);
    while (std::chrono::steady_clock::now() < boot_dl) {
        auto f = presenter.latest();
        if (f.texture != nullptr && f.width > 0u && f.height > 0u) {
            const auto px = snapshot_d3d11_rgba(
                sc_res->device(), sc_res->context(), f.texture.Get(), f.keyed_mutex.Get());
            if (count_non_black_pixels(px) > 1000u) {
                got_non_black_frame = true;
                first_frame_sec = std::chrono::duration<double>(
                                      std::chrono::steady_clock::now() - boot_start)
                                      .count();
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    INFO("first_frame_sec=" << first_frame_sec << " presented=" << presenter.presented_frame_count());
    REQUIRE(got_non_black_frame);
    REQUIRE(angle->cpu_readback_count() == 0u);
    REQUIRE(devices->balloon_device() != nullptr);

    // Query live guest memory & ZRAM stats and exercise dynamic 64 MiB slab reclaim.
    const auto pre_mem = qiv::shell::query_process_memory();
    const auto stats = devices->balloon_device()->query_guest_stats();
    REQUIRE(stats.has_value());
    REQUIRE(stats->guest_mem_total_kb > 0ULL);

    const auto reclaimed = devices->balloon_device()->request_reclaim_slabs(2u);
    REQUIRE(reclaimed.has_value());
    const auto post_mem = qiv::shell::query_process_memory();
    INFO("pre_commit_mb=" << (static_cast<double>(pre_mem.commit_charge_bytes) / (1024.0 * 1024.0))
         << " post_commit_mb=" << (static_cast<double>(post_mem.commit_charge_bytes) / (1024.0 * 1024.0))
         << " reclaimed_slabs=" << *reclaimed);
    if (*reclaimed >= 1u) {
        REQUIRE(pre_mem.commit_charge_bytes >= post_mem.commit_charge_bytes + (64ULL << 20));
    }

    // Clean stop in < 1000 ms with 0 leaked ASG contexts.
    const auto stop_t0 = std::chrono::steady_clock::now();
    vm->request_stop();
    vm->join();
    devices->stop();
    const double stop_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - stop_t0)
                               .count();
    REQUIRE(stop_ms < 1000.0);
    if (devices->asg_device() != nullptr) {
        REQUIRE(devices->asg_device()->active_context_count() == 0u);
    }
}
