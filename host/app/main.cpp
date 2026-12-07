// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/android_profile.hpp"
#include "app/headless_runner.hpp"
#include "devices/device_set.hpp"
#include "gfx/angle_backend.hpp"
#include "gfx/interop_probe.hpp"
#include "gfx/vulkan_backend.hpp"
#include "input/keymap_profile.hpp"
#include "input/raw_input_bridge.hpp"
#include "shell/d3d11_compositor.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/imgui_overlay.hpp"
#include "shell/telemetry.hpp"
#include "shell/win32_window.hpp"
#include "vmm/vm.hpp"

#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace {

std::optional<uint32_t> parse_u32_exact(std::string_view sv, uint32_t min_val, uint32_t max_val) noexcept {
    if (sv.empty()) {
        return std::nullopt;
    }
    uint32_t val = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        return std::nullopt;
    }
    if (val < min_val || val > max_val) {
        return std::nullopt;
    }
    return val;
}

double bytes_to_mib(uint64_t bytes) noexcept {
    return static_cast<double>(bytes) / (1024.0 * 1024.0);
}

struct CliOptions {
    bool show_help = false;
    bool probe_interop = false;
    bool dump_metrics = false;
    bool uncapped = false;
    bool enable_d3d_debug = false;
    bool headless = false;
    bool autostart_triangle = false;
    uint32_t benchmark_frames = 0;
    std::filesystem::path android_dir;
    std::filesystem::path keymap_path;
    qiv::gfx::GfxBackendChoice gfx_backend = qiv::gfx::GfxBackendChoice::Auto;
    qiv::app::AndroidProfile android_profile = qiv::app::AndroidProfile::Low;
    bool ram_mb_explicit = false;
    bool vcpus_explicit = false;
    bool cmdline_explicit = false;
    qiv::app::HeadlessOptions headless_opts{};
};

void print_usage() {
    std::printf(
        "QivPlayer (WHPX Android-on-Windows Emulator)\n"
        "Usage: qivplayer.exe [options]\n"
        "  --headless              Boot guest kernel headlessly on COM1 serial console\n"
        "  --kernel <path>         Path to x86_64 Linux bzImage (windowed ANGLE or --headless)\n"
        "  --initramfs <path>      Path to gzip initramfs\n"
        "  --android-dir <dir>     Boot staged AOSP 16 images (system/vendor/userdata/ramdisk)\n"
        "  --android-profile <p>   Android profile: 'low' (Go, default) or 'desktop'\n"
        "  --gfx-backend <mode>    Host GPU backend: 'auto' (default), 'angle', or 'vulkan'\n"
        "  --keymap <path.json>    Load custom JSON keymap profile for AIM_LOCKED mode\n"
        "  --autostart-triangle    Auto-start guest Phase 3 spinning ES 3.0 triangle on boot\n"
        "  --vcpus <N>             Number of vCPUs (default: 2)\n"
        "  --ram-mb <MB>           Initial guest RAM in MiB (default: 256)\n"
        "  --cmdline <string>      Override Linux kernel command line\n"
        "  --blk <path>[:ro]       Attach paravirtualized block disk (repeatable; append :ro for read-only)\n"
        "  --adb-port <port>       Loopback 127.0.0.1 ADB port (default: 5555; 0 disables ADB)\n"
        "  --timeout-ms <ms>       Auto-stop headless VM after <ms> milliseconds\n"
        "  --benchmark-frames <N>  Render N frames, print telemetry & verify gates\n"
        "  --uncapped              Disable VSync (enable DXGI tearing if supported)\n"
        "  --probe-interop         Run headless DXGI<->Vulkan interop probe and exit\n"
        "  --dump-metrics          Print hardware profile and process memory metrics and exit\n"
        "  --d3d-debug             Request D3D11 debug layer if available\n"
        "  --help                  Show this message\n");
}

bool parse_args(int argc, char** argv, CliOptions& out) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            out.show_help = true;
        } else if (arg == "--headless") {
            out.headless = true;
        } else if (arg == "--autostart-triangle") {
            out.autostart_triangle = true;
        } else if (arg == "--kernel") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --kernel\n");
                return false;
            }
            out.headless_opts.kernel_path = argv[++i];
        } else if (arg == "--initramfs") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --initramfs\n");
                return false;
            }
            out.headless_opts.initramfs_path = argv[++i];
        } else if (arg == "--android-dir") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --android-dir\n");
                return false;
            }
            out.android_dir = argv[++i];
        } else if (arg == "--keymap") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --keymap\n");
                return false;
            }
            out.keymap_path = argv[++i];
        } else if (arg == "--gfx-backend") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --gfx-backend\n");
                return false;
            }
            const auto choice = qiv::gfx::parse_gfx_backend_choice(argv[++i]);
            if (!choice.has_value()) {
                std::fprintf(stderr, "Invalid --gfx-backend (expected 'auto', 'angle', or 'vulkan'): %s\n", argv[i]);
                return false;
            }
            out.gfx_backend = *choice;
        } else if (arg == "--android-profile") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --android-profile\n");
                return false;
            }
            const auto prof = qiv::app::parse_android_profile(argv[++i]);
            if (!prof.has_value()) {
                std::fprintf(stderr, "Invalid --android-profile (expected 'low' or 'desktop'): %s\n", argv[i]);
                return false;
            }
            out.android_profile = *prof;
        } else if (arg == "--cmdline") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --cmdline\n");
                return false;
            }
            out.headless_opts.cmdline = argv[++i];
            out.cmdline_explicit = true;
        } else if (arg == "--blk") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --blk\n");
                return false;
            }
            std::string_view spec = argv[++i];
            bool ro = false;
            if (spec.size() > 3u &&
                (spec.ends_with(":ro") || spec.ends_with(":RO"))) {
                ro = true;
                spec.remove_suffix(3u);
            }
            if (spec.empty()) {
                std::fprintf(stderr, "Empty disk path for --blk\n");
                return false;
            }
            out.headless_opts.blk_disks.push_back({std::filesystem::path(spec), ro});
        } else if (arg == "--adb-port") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --adb-port\n");
                return false;
            }
            const auto val = parse_u32_exact(argv[++i], 0u, 65535u);
            if (!val.has_value()) {
                std::fprintf(stderr, "Invalid --adb-port value (expected 0..65535): %s\n", argv[i]);
                return false;
            }
            out.headless_opts.adb_port = static_cast<uint16_t>(*val);
        } else if (arg == "--vcpus") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --vcpus\n");
                return false;
            }
            const auto val = parse_u32_exact(argv[++i], 1u, 64u);
            if (!val.has_value()) {
                std::fprintf(stderr, "Invalid --vcpus value (expected 1..64): %s\n", argv[i]);
                return false;
            }
            out.headless_opts.vcpu_count = *val;
            out.vcpus_explicit = true;
        } else if (arg == "--ram-mb") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --ram-mb\n");
                return false;
            }
            const auto val = parse_u32_exact(argv[++i], 64u, 65536u);
            if (!val.has_value() || (*val % 64u) != 0u) {
                std::fprintf(stderr, "Invalid --ram-mb value (expected multiple of 64 in 64..65536): %s\n", argv[i]);
                return false;
            }
            out.headless_opts.ram_mb = *val;
            out.ram_mb_explicit = true;
        } else if (arg == "--timeout-ms") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --timeout-ms\n");
                return false;
            }
            const auto val = parse_u32_exact(argv[++i], 0u, std::numeric_limits<uint32_t>::max());
            if (!val.has_value()) {
                std::fprintf(stderr, "Invalid --timeout-ms value: %s\n", argv[i]);
                return false;
            }
            out.headless_opts.timeout_ms = *val;
        } else if (arg == "--probe-interop") {
            out.probe_interop = true;
        } else if (arg == "--dump-metrics") {
            out.dump_metrics = true;
        } else if (arg == "--uncapped") {
            out.uncapped = true;
        } else if (arg == "--d3d-debug") {
            out.enable_d3d_debug = true;
        } else if (arg == "--benchmark-frames") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --benchmark-frames\n");
                return false;
            }
            const auto val = parse_u32_exact(argv[++i], 1u, 1000000u);
            if (!val.has_value()) {
                std::fprintf(stderr, "Invalid --benchmark-frames count (expected 1..1000000): %s\n", argv[i]);
                return false;
            }
            out.benchmark_frames = *val;
        } else {
            std::fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            return false;
        }
    }
    return true;
}

qiv::shell::HudInteropSummary to_hud_interop(const qiv::gfx::InteropProbeResult& res) {
    qiv::shell::HudInteropSummary s{};
    s.probed = true;
    s.ok = res.vulkan_available && res.luid_matched && res.nt_handle_import_ok &&
           res.layout_transition_ok && res.keyed_mutex_roundtrip_ok;
    s.device_name = res.vk_device_name;
    s.api_version = res.vk_api_version;
    s.diagnostic = res.diagnostic;
    return s;
}

// Offloads blocking qiv_balloon telemetry & slab reclaim RPCs off the Win32 UI thread so
// early boot or compaction stalls never freeze window message pumping.
class BalloonHudWorker {
public:
    struct Snapshot {
        uint32_t total_slabs = 0;
        uint32_t committed_slabs = 0;
        uint32_t ballooned_slabs = 0;
        uint64_t guest_mem_total_kb = 0;
        uint64_t guest_mem_available_kb = 0;
        uint64_t guest_zram_used_kb = 0;
    };

    BalloonHudWorker(qiv::devices::QivBalloonDevice* balloon, qiv::vmm::Vm* vm)
        : balloon_(balloon), vm_(vm) {
        worker_ = std::thread([this]() { run(); });
    }

    ~BalloonHudWorker() { stop(); }

    BalloonHudWorker(const BalloonHudWorker&) = delete;
    BalloonHudWorker& operator=(const BalloonHudWorker&) = delete;

    void stop() {
        {
            std::lock_guard lock(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    void trigger_manual_reclaim() {
        {
            std::lock_guard lock(mu_);
            manual_reclaim_requested_ = true;
        }
        cv_.notify_one();
    }

    void set_auto_reclaim(bool enabled) {
        std::lock_guard lock(mu_);
        if (auto_reclaim_ != enabled) {
            auto_reclaim_ = enabled;
            auto_backoff_sec_ = 0u;
            next_auto_attempt_ = std::chrono::steady_clock::time_point{};
        }
    }

    [[nodiscard]] Snapshot snapshot() const {
        std::lock_guard lock(mu_);
        return snap_;
    }

private:
    void run() {
        using Clock = std::chrono::steady_clock;
        while (true) {
            bool do_manual = false;
            bool auto_on = false;
            {
                std::unique_lock lock(mu_);
                cv_.wait_for(lock, std::chrono::seconds(1), [this]() {
                    return stop_ || manual_reclaim_requested_;
                });
                if (stop_) {
                    return;
                }
                do_manual = manual_reclaim_requested_;
                manual_reclaim_requested_ = false;
                auto_on = auto_reclaim_;
            }

            if (balloon_ == nullptr || !balloon_->is_guest_ready()) {
                continue;
            }

            if (do_manual) {
                if (const auto res = balloon_->request_reclaim_slabs(1u, 3000u); !res.has_value()) {
                    std::fprintf(stderr, "[QivBalloon] Manual reclaim failed: %s\n", res.error().c_str());
                } else {
                    std::lock_guard lock(mu_);
                    auto_backoff_sec_ = 0u;
                    next_auto_attempt_ = Clock::time_point{};
                }
            }

            Snapshot next{};
            next.ballooned_slabs = balloon_->ballooned_slab_count();
            if (vm_ != nullptr) {
                next.total_slabs = static_cast<uint32_t>(vm_->slabs().slab_count());
                next.committed_slabs = static_cast<uint32_t>(vm_->slabs().committed_slab_count());
            }
            if (const auto stats = balloon_->query_guest_stats(1000u); stats.has_value()) {
                next.guest_mem_total_kb = stats->guest_mem_total_kb;
                next.guest_mem_available_kb = stats->guest_mem_avail_kb;
                next.guest_zram_used_kb = stats->guest_zram_used_kb;

                const auto now = Clock::now();
                bool try_auto = false;
                if (auto_on && stats->guest_mem_avail_kb > (256ULL * 1024ULL)) {
                    std::lock_guard lock(mu_);
                    if (now >= next_auto_attempt_) {
                        try_auto = true;
                    }
                }
                if (try_auto) {
                    const auto res = balloon_->request_reclaim_slabs(1u, 2000u);
                    std::lock_guard lock(mu_);
                    if (res.has_value() && *res > 0u) {
                        auto_backoff_sec_ = 0u;
                        next_auto_attempt_ = now + std::chrono::seconds(2);
                    } else {
                        // Back off exponentially (5s -> 15s -> 30s) when slabs are unmovable/at floor.
                        if (auto_backoff_sec_ < 5u) {
                            auto_backoff_sec_ = 5u;
                        } else if (auto_backoff_sec_ < 15u) {
                            auto_backoff_sec_ = 15u;
                        } else {
                            auto_backoff_sec_ = 30u;
                        }
                        next_auto_attempt_ = now + std::chrono::seconds(auto_backoff_sec_);
                    }
                }
            }

            {
                std::lock_guard lock(mu_);
                snap_ = next;
            }
        }
    }

    qiv::devices::QivBalloonDevice* balloon_ = nullptr;
    qiv::vmm::Vm* vm_ = nullptr;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    bool manual_reclaim_requested_ = false;
    bool auto_reclaim_ = false;
    uint32_t auto_backoff_sec_ = 0u;
    std::chrono::steady_clock::time_point next_auto_attempt_{};
    Snapshot snap_{};
    std::thread worker_;
};

} // namespace

int main(int argc, char** argv) {
    CliOptions opts{};
    if (!parse_args(argc, argv, opts)) {
        print_usage();
        return 2;
    }
    if (opts.show_help) {
        print_usage();
        return 0;
    }

    if (opts.headless) {
        if (!opts.android_dir.empty()) {
            std::fprintf(stderr, "Error: --android-dir is not supported with --headless; omit --headless for AOSP UI mode.\n");
            return 2;
        }
        return qiv::app::run_headless(opts.headless_opts);
    }

    const auto hardware = qiv::shell::detect_host_hardware();

    if (opts.dump_metrics) {
        const auto mem = qiv::shell::query_process_memory();
        std::printf(
            "tier=%s\nhost_ram_gib=%.2f\nlogical_cpus=%u\nrecommended_vcpus=%u\n"
            "initial_ram_mb=%u\nmax_ram_mb=%u\nlow_ram_guest=%s\npin_slabs=%s\n"
            "private_ws_mb=%.2f\ntotal_ws_mb=%.2f\ncommit_mb=%.2f\n",
            qiv::shell::hardware_tier_name(hardware.tier),
            static_cast<double>(hardware.host_ram_bytes) / (1024.0 * 1024.0 * 1024.0),
            hardware.logical_cpus,
            hardware.recommended_vcpus,
            hardware.initial_ram_mb,
            hardware.max_ram_mb,
            hardware.low_ram_guest ? "true" : "false",
            hardware.pin_slabs ? "true" : "false",
            bytes_to_mib(mem.private_working_set_bytes),
            bytes_to_mib(mem.total_working_set_bytes),
            bytes_to_mib(mem.commit_charge_bytes));
        return 0;
    }

    qiv::shell::WindowConfig win_cfg{};
    win_cfg.title = L"QivPlayer";
    win_cfg.width = 1280;
    win_cfg.height = 720;
    win_cfg.visible = !opts.probe_interop;

    auto win_res = qiv::shell::Win32Window::create(win_cfg);
    if (!win_res.has_value()) {
        std::fprintf(stderr, "Failed to create Win32 window: %s\n", win_res.error().c_str());
        return 1;
    }
    auto window = std::move(*win_res);

    // Measure pure Win32 shell footprint BEFORE D3D11/DXGI/ImGui initialization.
    const auto pre_d3d11_mem = qiv::shell::query_process_memory();

    auto sc_res = qiv::shell::D3D11SwapChain::create(
        window.hwnd(), window.client_width(), window.client_height(), opts.enable_d3d_debug);
    if (!sc_res.has_value()) {
        std::fprintf(stderr, "Failed to initialize D3D11 swapchain: %s\n", sc_res.error().c_str());
        return 1;
    }
    auto swapchain = std::move(*sc_res);

    if (opts.probe_interop) {
        const auto probe = qiv::gfx::probe_dxgi_vulkan_interop(
            swapchain.device(), swapchain.adapter_info().luid, 256, 256);
        const bool ok = probe.vulkan_available && probe.luid_matched &&
                        probe.nt_handle_import_ok && probe.layout_transition_ok &&
                        probe.keyed_mutex_roundtrip_ok;
        std::printf(
            "vulkan_available=%s\nluid_matched=%s\nnt_handle_import_ok=%s\n"
            "layout_transition_ok=%s\nkeyed_mutex_roundtrip_ok=%s\n"
            "vk_device=%s\ndiagnostic=%s\n",
            probe.vulkan_available ? "true" : "false",
            probe.luid_matched ? "true" : "false",
            probe.nt_handle_import_ok ? "true" : "false",
            probe.layout_transition_ok ? "true" : "false",
            probe.keyed_mutex_roundtrip_ok ? "true" : "false",
            probe.vk_device_name.c_str(),
            probe.diagnostic.c_str());
        return ok ? 0 : 1;
    }

    qiv::shell::ImGuiOverlay overlay;
    if (!overlay.init(window.hwnd(), swapchain.device(), swapchain.context())) {
        std::fprintf(stderr, "Failed to initialize Dear ImGui overlay\n");
        return 1;
    }
    window.set_wndproc_hook([&overlay](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        return overlay.wndproc(hwnd, msg, wp, lp);
    });

    // Optional live windowed WHPX guest + ANGLE D3D11 zero-copy presentation mode.
    std::optional<qiv::shell::D3D11Compositor> compositor;
    qiv::gfx::FramePresenter presenter;
    std::unique_ptr<qiv::gfx::AngleBackend> angle_backend;
    std::unique_ptr<qiv::gfx::VulkanBackend> vulkan_backend;
    std::optional<qiv::gfx::InteropProbeResult> startup_interop_probe;
    std::unique_ptr<qiv::vmm::Vm> vm;
    std::unique_ptr<qiv::devices::DeviceSet> devices;

    std::optional<qiv::app::AndroidLaunchPlan> android_plan;
    if (!opts.android_dir.empty()) {
        std::filesystem::path kpath = opts.headless_opts.kernel_path;
        if (kpath.empty()) {
            kpath = std::filesystem::path("build") / "guest" / "bzImage";
        }
        auto plan_res = qiv::app::build_android_launch_plan(
            opts.android_dir, kpath, opts.android_profile, opts.headless_opts.adb_port);
        if (!plan_res.has_value()) {
            std::fprintf(stderr, "Failed preparing Android launch plan: %s\n", plan_res.error().c_str());
            return 1;
        }
        android_plan = std::move(*plan_res);
        opts.headless_opts.kernel_path = android_plan->kernel_path;
        opts.headless_opts.initramfs_path = android_plan->ramdisk_path;
        if (!opts.cmdline_explicit) {
            opts.headless_opts.cmdline = android_plan->cmdline;
        }
        if (!opts.vcpus_explicit) {
            opts.headless_opts.vcpu_count = android_plan->vcpu_count;
        }
        if (!opts.ram_mb_explicit) {
            opts.headless_opts.ram_mb = android_plan->initial_ram_mb;
        }
        if (opts.headless_opts.blk_disks.empty()) {
            opts.headless_opts.blk_disks.push_back({android_plan->system_img, true});
            opts.headless_opts.blk_disks.push_back({android_plan->vendor_img, true});
            opts.headless_opts.blk_disks.push_back({android_plan->userdata_img, false});
        }
    }

    qiv::input::KeymapProfile keymap = qiv::input::default_fps_profile();
    if (!opts.keymap_path.empty()) {
        auto km_res = qiv::input::load_keymap_file(opts.keymap_path);
        if (!km_res.has_value()) {
            std::fprintf(stderr, "Failed loading --keymap: %s\n", km_res.error().c_str());
            return 1;
        }
        keymap = *km_res;
    }

    const bool vm_window_mode = !opts.headless_opts.kernel_path.empty();
    if (vm_window_mode) {
        auto comp_res = qiv::shell::D3D11Compositor::create(swapchain.device());
        if (!comp_res.has_value()) {
            std::fprintf(stderr, "Failed to initialize D3D11 compositor: %s\n", comp_res.error().c_str());
            return 1;
        }
        compositor.emplace(std::move(*comp_res));

        auto angle_res = qiv::gfx::AngleBackend::create(swapchain.device(), &presenter);
        if (!angle_res.has_value()) {
            std::fprintf(stderr, "Failed to initialize ANGLE D3D11 backend: %s\n", angle_res.error().c_str());
            return 1;
        }
        angle_backend = std::move(*angle_res);

        if (opts.gfx_backend != qiv::gfx::GfxBackendChoice::Angle) {
            startup_interop_probe = qiv::gfx::probe_dxgi_vulkan_interop(
                swapchain.device(), swapchain.adapter_info().luid, 128, 128);
            const bool interop_ok = startup_interop_probe->vulkan_available &&
                                    startup_interop_probe->luid_matched &&
                                    startup_interop_probe->nt_handle_import_ok &&
                                    startup_interop_probe->layout_transition_ok &&
                                    startup_interop_probe->keyed_mutex_roundtrip_ok;
            if (qiv::gfx::resolve_gfx_backend(opts.gfx_backend, interop_ok) ==
                qiv::gfx::GfxBackendChoice::Vulkan) {
                auto vk_res = qiv::gfx::VulkanBackend::create(
                    swapchain.device(),
                    swapchain.adapter_info().luid,
                    &presenter,
                    nullptr);
                if (vk_res.has_value()) {
                    vulkan_backend = std::move(*vk_res);
                } else {
                    std::fprintf(stderr, "[QivGfx] VulkanBackend unavailable (%s); falling back to ANGLE D3D11\n",
                                 vk_res.error().c_str());
                }
            }
        }

        qiv::vmm::VmConfig vcfg{};
        vcfg.bzimage_path = opts.headless_opts.kernel_path;
        vcfg.initramfs_path = opts.headless_opts.initramfs_path;
        vcfg.cmdline = opts.headless_opts.cmdline;
        if (opts.autostart_triangle &&
            vcfg.cmdline.find("qiv.autostart=gles_triangle") == std::string::npos) {
            vcfg.cmdline += " qiv.autostart=gles_triangle";
        }
        vcfg.vcpu_count = opts.headless_opts.vcpu_count;
        vcfg.initial_ram_bytes = static_cast<uint64_t>(opts.headless_opts.ram_mb) << 20;
        const uint64_t planned_max = android_plan.has_value()
                                         ? (static_cast<uint64_t>(android_plan->max_ram_mb) << 20)
                                         : (512ULL << 20);
        vcfg.max_ram_bytes = std::max<uint64_t>(vcfg.initial_ram_bytes, planned_max);
        vcfg.serial_tx_cb = [](uint8_t ch) {
            std::fputc(static_cast<int>(ch), stdout);
            if (ch == '\n') {
                std::fflush(stdout);
            }
        };

        auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
        if (!vm_res.has_value()) {
            std::fprintf(stderr, "Failed to create guest VM: %s\n", vm_res.error().c_str());
            return 1;
        }
        vm = std::move(*vm_res);

        qiv::devices::DeviceSetConfig dcfg{};
        for (const auto& blk : opts.headless_opts.blk_disks) {
            dcfg.blk_disks.push_back({blk.path, blk.read_only});
        }
        dcfg.enable_adb = (opts.headless_opts.adb_port != 0u);
        dcfg.adb_port = opts.headless_opts.adb_port;
        dcfg.enable_balloon = true;
        dcfg.enable_touch = true;
        dcfg.enable_audio = true;
        dcfg.enable_net = true;
        if (android_plan.has_value()) {
            dcfg.balloon_min_committed_slabs = android_plan->min_committed_slabs;
        }
        dcfg.asg_session_factory = vulkan_backend
                                       ? vulkan_backend->create_session_factory(angle_backend.get())
                                       : angle_backend->create_session_factory();

        auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
        if (!ds_res.has_value()) {
            std::fprintf(stderr, "Failed to attach paravirt devices: %s\n", ds_res.error().c_str());
            return 1;
        }
        devices = std::move(*ds_res);
        if (vulkan_backend && devices->asg_device() != nullptr) {
            vulkan_backend->set_asg_device(devices->asg_device());
        }
        devices->start();
        vm->start();
    }

    qiv::shell::HudState hud{};
    hud.pre_d3d11_mem = pre_d3d11_mem;
    hud.hardware = hardware;
    hud.adapter = swapchain.adapter_info();
    hud.vsync = !opts.uncapped;
    hud.tearing_supported = swapchain.tearing_supported();
    if (startup_interop_probe.has_value()) {
        hud.interop = to_hud_interop(*startup_interop_probe);
    }
    if (vm_window_mode && (vulkan_backend || angle_backend)) {
        hud.gfx.active = true;
        hud.gfx.vulkan_active = (vulkan_backend != nullptr);
        hud.gfx.renderer_name = vulkan_backend
                                    ? vulkan_backend->renderer_label()
                                    : angle_backend->gl_renderer_string();
    }

    std::unique_ptr<qiv::input::RawInputBridge> input_bridge;
    if (devices && devices->touch_device() != nullptr) {
        hud.input.active = true;
        qiv::input::RawInputBridge::Callbacks icb{};
        icb.ui_wants_mouse = [&overlay, &hud]() {
            return (hud.visible || hud.toolbar_visible) && overlay.wants_mouse();
        };
        icb.ui_wants_keyboard = [&overlay, &hud]() {
            return (hud.visible || hud.toolbar_visible) && overlay.wants_keyboard();
        };
        icb.on_toggle_hud = [&hud]() { hud.visible = !hud.visible; };
        input_bridge = std::make_unique<qiv::input::RawInputBridge>(
            window.hwnd(), devices->touch_device(), keymap, std::move(icb));
        input_bridge->set_viewport(swapchain.width(), swapchain.height(), 1280u, 720u);
    }

    window.set_wndproc_hook([&overlay, &hud, &input_bridge](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) -> std::optional<LRESULT> {
        const bool aim_locked = input_bridge && input_bridge->mode() == qiv::input::InputMode::AimLocked;
        const bool focus_lifecycle_msg = (msg == WM_KILLFOCUS || msg == WM_ACTIVATE);
        if ((focus_lifecycle_msg || !aim_locked) && (hud.visible || hud.toolbar_visible)) {
            if (auto res = overlay.wndproc(hwnd, msg, wp, lp); res.has_value() && !focus_lifecycle_msg) {
                return res;
            }
        }
        if (input_bridge) {
            if (auto res = input_bridge->handle_message(hwnd, msg, wp, lp); res.has_value()) {
                return res;
            }
        }
        return std::nullopt;
    });

    qiv::shell::FrameTimeTracker tracker;
    const float clear_rgba[4] = {0.06f, 0.08f, 0.12f, 1.0f};

    using Clock = std::chrono::steady_clock;
    auto prev_frame = Clock::now();
    auto last_mem_poll = prev_frame;
    hud.current_mem = qiv::shell::query_process_memory();
    const bool benchmark_mode = (opts.benchmark_frames > 0);
    std::unique_ptr<BalloonHudWorker> balloon_hud_worker;
    if (devices && devices->balloon_device() != nullptr) {
        hud.memory.balloon_active = true;
        if (!benchmark_mode && vm) {
            balloon_hud_worker = std::make_unique<BalloonHudWorker>(devices->balloon_device(), vm.get());
        }
    }

    uint32_t frames_rendered = 0;
    const auto benchmark_start = Clock::now();
    bool benchmark_armed = !(benchmark_mode && vm_window_mode);
    bool device_lost = false;

    while (window.pump_messages()) {
        if (window.is_minimized()) {
            Sleep(16);
            prev_frame = Clock::now();
            continue;
        }

        uint32_t new_w = 0;
        uint32_t new_h = 0;
        if (window.consume_resize_pending(new_w, new_h)) {
            if (!swapchain.resize(new_w, new_h)) {
                const HRESULT removed = swapchain.device()->GetDeviceRemovedReason();
                std::fprintf(stderr, "SwapChain resize(%u, %u) failed (device_removed_reason=0x%08X)\n",
                             new_w, new_h, static_cast<unsigned>(removed));
                device_lost = true;
                break;
            }
        }

        if (hud.request_probe_interop) {
            hud.request_probe_interop = false;
            const auto probe = qiv::gfx::probe_dxgi_vulkan_interop(
                swapchain.device(), swapchain.adapter_info().luid, 256, 256);
            hud.interop = to_hud_interop(probe);
        }

        if (!swapchain.wait_for_next_frame(1000)) {
            const HRESULT removed = swapchain.device()->GetDeviceRemovedReason();
            if (removed != S_OK) {
                std::fprintf(stderr, "D3D11 device lost while waiting for frame (reason=0x%08X)\n",
                             static_cast<unsigned>(removed));
                device_lost = true;
                break;
            }
            continue;
        }

        const auto now = Clock::now();
        if (benchmark_armed && frames_rendered > 0) {
            const double dt_ms = std::chrono::duration<double, std::milli>(now - prev_frame).count();
            tracker.record_frame_ms(dt_ms);
            hud.fps = tracker.fps();
            hud.p50_ms = tracker.p50_ms();
            hud.p99_ms = tracker.p99_ms();
        }
        prev_frame = now;

        if (!benchmark_mode &&
            std::chrono::duration<double, std::milli>(now - last_mem_poll).count() >= 250.0) {
            hud.current_mem = qiv::shell::query_process_memory();
            last_mem_poll = now;
        }

        // Non-blocking HUD sync with background BalloonHudWorker (never blocks UI thread).
        if (balloon_hud_worker) {
            balloon_hud_worker->set_auto_reclaim(hud.memory.auto_reclaim);
            if (hud.memory.request_reclaim_slabs) {
                hud.memory.request_reclaim_slabs = false;
                balloon_hud_worker->trigger_manual_reclaim();
            }
            const auto snap = balloon_hud_worker->snapshot();
            hud.memory.total_slabs = snap.total_slabs;
            hud.memory.committed_slabs = snap.committed_slabs;
            hud.memory.ballooned_slabs = snap.ballooned_slabs;
            hud.memory.guest_mem_total_kb = snap.guest_mem_total_kb;
            hud.memory.guest_mem_available_kb = snap.guest_mem_available_kb;
            hud.memory.guest_zram_used_kb = snap.guest_zram_used_kb;
        }

        swapchain.begin_frame(clear_rgba);
        if (vm_window_mode && compositor.has_value()) {
            const auto gframe = presenter.latest();
            hud.gfx.guest_frames = presenter.presented_frame_count();
            hud.gfx.active_contexts = (devices && devices->asg_device())
                                          ? devices->asg_device()->active_context_count()
                                          : 0u;
            hud.gfx.cpu_readbacks =
                (angle_backend ? angle_backend->cpu_readback_count() : 0ULL) +
                (vulkan_backend ? vulkan_backend->cpu_readback_count() : 0ULL);
            hud.gfx.transcoded_textures =
                (angle_backend ? angle_backend->transcoded_texture_count() : 0ULL) +
                (vulkan_backend ? vulkan_backend->transcoded_texture_count() : 0ULL);
            hud.gfx.transcoded_vram_saved_bytes =
                (angle_backend ? angle_backend->transcoded_vram_saved_bytes() : 0ULL) +
                (vulkan_backend ? vulkan_backend->transcoded_vram_saved_bytes() : 0ULL);
            hud.gfx.frame_width = gframe.width;
            hud.gfx.frame_height = gframe.height;
            if (gframe.srv != nullptr) {
                if (input_bridge) {
                    input_bridge->set_viewport(swapchain.width(), swapchain.height(), gframe.width, gframe.height);
                }
                compositor->draw(
                    swapchain.context(),
                    gframe.srv.Get(),
                    swapchain.width(),
                    swapchain.height(),
                    gframe.width,
                    gframe.height,
                    gframe.y_inverted,
                    gframe.keyed_mutex.Get());
            }
        }
        if (input_bridge && devices && devices->touch_device() != nullptr) {
            hud.input.aim_locked = (input_bridge->mode() == qiv::input::InputMode::AimLocked);
            hud.input.active_touches = input_bridge->active_touch_count();
            hud.input.events_pushed = devices->touch_device()->events_pushed();
            hud.input.events_dropped = devices->touch_device()->events_dropped();
        }
        overlay.render(hud);
        if (hud.pending_nav_action != qiv::shell::HudNavAction::None) {
            const auto action = hud.pending_nav_action;
            hud.pending_nav_action = qiv::shell::HudNavAction::None;
            if (action == qiv::shell::HudNavAction::ToggleHud) {
                hud.visible = !hud.visible;
            } else if (input_bridge) {
                switch (action) {
                    case qiv::shell::HudNavAction::Back:
                        input_bridge->send_android_key_click(158u); // KEY_BACK
                        break;
                    case qiv::shell::HudNavAction::Home:
                        input_bridge->send_android_key_click(172u); // KEY_HOMEPAGE
                        break;
                    case qiv::shell::HudNavAction::Recents:
                        input_bridge->send_android_key_click(580u); // KEY_APPSELECT -> APP_SWITCH
                        break;
                    case qiv::shell::HudNavAction::VolumeUp:
                        input_bridge->send_android_key_click(115u); // KEY_VOLUMEUP
                        break;
                    case qiv::shell::HudNavAction::VolumeDown:
                        input_bridge->send_android_key_click(114u); // KEY_VOLUMEDOWN
                        break;
                    case qiv::shell::HudNavAction::Power:
                        input_bridge->send_android_key_click(116u); // KEY_POWER
                        break;
                    case qiv::shell::HudNavAction::ToggleAimLock:
                        input_bridge->toggle_aim_lock();
                        break;
                    case qiv::shell::HudNavAction::ToggleHud:
                    case qiv::shell::HudNavAction::None:
                        break;
                }
            }
        }

        const auto status = swapchain.present(hud.vsync, !hud.vsync);
        if (status == qiv::shell::PresentStatus::DeviceLost) {
            const HRESULT reason = swapchain.device()->GetDeviceRemovedReason();
            std::fprintf(stderr, "D3D11 device lost during Present (hr=0x%08X, reason=0x%08X)\n",
                         static_cast<unsigned>(swapchain.last_present_hr()),
                         static_cast<unsigned>(reason));
            device_lost = true;
            break;
        }
        if (status == qiv::shell::PresentStatus::Error) {
            std::fprintf(stderr, "DXGI Present failed with HRESULT 0x%08X\n",
                         static_cast<unsigned>(swapchain.last_present_hr()));
            device_lost = true;
            break;
        }
        if (status == qiv::shell::PresentStatus::Occluded && !benchmark_mode) {
            Sleep(16);
        }

        if (!benchmark_armed) {
            if (presenter.presented_frame_count() > 0u) {
                benchmark_armed = true;
                frames_rendered = 0;
                prev_frame = Clock::now();
            } else if (std::chrono::duration<double, std::milli>(Clock::now() - benchmark_start).count() > 8000.0) {
                break;
            }
        } else {
            ++frames_rendered;
            if (benchmark_mode && frames_rendered >= opts.benchmark_frames) {
                break;
            }
        }
    }

    // Strict reverse-order teardown BEFORE D3D11SwapChain destruction.
    if (input_bridge) {
        input_bridge->force_release_and_unlock();
        window.set_wndproc_hook({});
        input_bridge.reset();
    }
    if (balloon_hud_worker) {
        balloon_hud_worker->stop();
        balloon_hud_worker.reset();
    }
    if (vm) {
        vm->request_stop();
        vm->join();
    }
    // Shut down VulkanBackend (and join VulkanSyncThread) BEFORE destroying DeviceSet/QivAsgDevice
    // so signal_sync_irq callbacks cannot race with QivAsgDevice destruction.
    if (vulkan_backend) {
        vulkan_backend->set_asg_device(nullptr);
        vulkan_backend->shutdown();
    }
    if (devices) {
        devices->stop();
        devices.reset();
    }
    vm.reset();
    vulkan_backend.reset();
    angle_backend.reset();
    compositor.reset();

    if (device_lost) {
        return 1;
    }

    if (benchmark_mode) {
        if (vm_window_mode) {
            std::printf(
                "frames=%u\nguest_frames=%llu\ncpu_readbacks=%llu\navg_fps=%.2f\np50_ms=%.3f\np99_ms=%.3f\n",
                frames_rendered,
                static_cast<unsigned long long>(presenter.presented_frame_count()),
                static_cast<unsigned long long>(hud.gfx.cpu_readbacks),
                tracker.fps(),
                tracker.p50_ms(),
                tracker.p99_ms());
            const bool ok = (tracker.fps() >= 120.0 || !opts.uncapped) &&
                            (presenter.presented_frame_count() > 0u) &&
                            (hud.gfx.cpu_readbacks == 0u);
            return ok ? 0 : 1;
        }
        // Measure D3D11 + DXGI + ImGui footprint BEFORE loading the Vulkan ICD.
        const auto d3d11_imgui_mem = qiv::shell::query_process_memory();

        const auto probe = qiv::gfx::probe_dxgi_vulkan_interop(
            swapchain.device(), swapchain.adapter_info().luid, 256, 256);
        const bool interop_ok = probe.vulkan_available && probe.luid_matched &&
                                probe.nt_handle_import_ok && probe.layout_transition_ok &&
                                probe.keyed_mutex_roundtrip_ok;
        const auto post_interop_mem = qiv::shell::query_process_memory();

        const double pre_d3d11_ws_mb = bytes_to_mib(pre_d3d11_mem.private_working_set_bytes);
        const double d3d11_imgui_ws_mb = bytes_to_mib(d3d11_imgui_mem.private_working_set_bytes);
        const double total_ws_mb = bytes_to_mib(d3d11_imgui_mem.total_working_set_bytes);
        const double post_interop_ws_mb = bytes_to_mib(post_interop_mem.private_working_set_bytes);
        const double commit_mb = bytes_to_mib(d3d11_imgui_mem.commit_charge_bytes);
        const double avg_fps = tracker.fps();
        const double p50_ms = tracker.p50_ms();
        const double p99_ms = tracker.p99_ms();

        std::printf(
            "frames=%u\n"
            "pre_d3d11_ws_mb=%.2f\n"
            "d3d11_imgui_ws_mb=%.2f\n"
            "total_ws_mb=%.2f\n"
            "post_interop_ws_mb=%.2f\n"
            "commit_mb=%.2f\n"
            "avg_fps=%.2f\n"
            "p50_ms=%.3f\n"
            "p99_ms=%.3f\n"
            "interop_ok=%s\n"
            "interop_device=%s\n"
            "interop_diagnostic=%s\n",
            frames_rendered,
            pre_d3d11_ws_mb,
            d3d11_imgui_ws_mb,
            total_ws_mb,
            post_interop_ws_mb,
            commit_mb,
            avg_fps,
            p50_ms,
            p99_ms,
            interop_ok ? "true" : "false",
            probe.vk_device_name.c_str(),
            probe.diagnostic.c_str());

        const bool fps_gate_ok = opts.uncapped ? (avg_fps >= 120.0) : (avg_fps > 0.0);
        const bool gate_passed =
            (pre_d3d11_ws_mb < 20.0) &&
            (d3d11_imgui_ws_mb <= 110.0) &&
            fps_gate_ok &&
            interop_ok;

        return gate_passed ? 0 : 1;
    }

    return 0;
}
