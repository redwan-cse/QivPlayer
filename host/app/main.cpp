// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/headless_runner.hpp"
#include "gfx/interop_probe.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/imgui_overlay.hpp"
#include "shell/telemetry.hpp"
#include "shell/win32_window.hpp"

#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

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
    uint32_t benchmark_frames = 0;
    qiv::app::HeadlessOptions headless_opts{};
};

void print_usage() {
    std::printf(
        "QivPlayer (WHPX Android-on-Windows Emulator)\n"
        "Usage: qivplayer.exe [options]\n"
        "  --headless              Boot guest kernel headlessly on COM1 serial console\n"
        "  --kernel <path>         Path to x86_64 Linux bzImage (for --headless)\n"
        "  --initramfs <path>      Path to gzip initramfs (for --headless)\n"
        "  --vcpus <N>             Number of vCPUs (default: 2)\n"
        "  --ram-mb <MB>           Initial guest RAM in MiB (default: 256)\n"
        "  --cmdline <string>      Override Linux kernel command line\n"
        "  --blk <path>[:ro]       Attach paravirtualized block disk (repeatable; append :ro for read-only)\n"
        "  --adb-port <port>       Loopback 127.0.0.1 ADB port (default: 5555; 0 disables ADB)\n"
        "  --timeout-ms <ms>       Auto-stop headless VM after <ms> milliseconds\n"
        "  --benchmark-frames <N>  Render N frames, print telemetry & verify Phase 0 gates\n"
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
        } else if (arg == "--cmdline") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --cmdline\n");
                return false;
            }
            out.headless_opts.cmdline = argv[++i];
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

    qiv::shell::HudState hud{};
    hud.pre_d3d11_mem = pre_d3d11_mem;
    hud.hardware = hardware;
    hud.adapter = swapchain.adapter_info();
    hud.vsync = !opts.uncapped;
    hud.tearing_supported = swapchain.tearing_supported();

    qiv::shell::FrameTimeTracker tracker;
    const float clear_rgba[4] = {0.06f, 0.08f, 0.12f, 1.0f};

    using Clock = std::chrono::steady_clock;
    auto prev_frame = Clock::now();
    auto last_mem_poll = prev_frame;
    hud.current_mem = qiv::shell::query_process_memory();

    uint32_t frames_rendered = 0;
    const bool benchmark_mode = (opts.benchmark_frames > 0);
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
        if (frames_rendered > 0) {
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

        swapchain.begin_frame(clear_rgba);
        overlay.render(hud);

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

        ++frames_rendered;
        if (benchmark_mode && frames_rendered >= opts.benchmark_frames) {
            break;
        }
    }

    if (device_lost) {
        return 1;
    }

    if (benchmark_mode) {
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
