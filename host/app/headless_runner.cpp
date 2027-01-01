// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/headless_runner.hpp"

#include "devices/device_set.hpp"
#include "vmm/adb_key_cpio.hpp"
#include "vmm/vm.hpp"

#include <Windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cwchar>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace qiv::app {

namespace {

bool is_developer_component(const std::filesystem::path& comp) {
    std::wstring s = comp.wstring();
    while (!s.empty() && (s.back() == L' ' || s.back() == L'.')) {
        s.pop_back();
    }
    return _wcsicmp(s.c_str(), L".developer") == 0;
}

bool path_has_developer_segment(const std::filesystem::path& p) {
    for (const auto& part : p) {
        if (is_developer_component(part)) {
            return true;
        }
    }
    return false;
}

bool is_path_inside_developer_workspace(const std::filesystem::path& path) {
    if (path.empty()) {
        return false;
    }
    if (path_has_developer_segment(path.lexically_normal())) {
        return true;
    }
    std::error_code ec;
    const auto resolved = std::filesystem::weakly_canonical(path, ec);
    if (!ec && path_has_developer_segment(resolved)) {
        return true;
    }
    return false;
}

std::mutex g_active_vm_mutex;
std::shared_ptr<qiv::vmm::Vm> g_active_vm;
std::atomic<bool> g_ctrl_requested{false};

BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT || ctrl_type == CTRL_CLOSE_EVENT) {
        g_ctrl_requested.store(true, std::memory_order_release);
        std::shared_ptr<qiv::vmm::Vm> vm;
        {
            std::lock_guard lock(g_active_vm_mutex);
            vm = g_active_vm;
        }
        if (vm) {
            vm->request_stop();
        }
        return TRUE;
    }
    return FALSE;
}

} // namespace

int run_headless(const HeadlessOptions& opts) {
    if (opts.kernel_path.empty()) {
        std::fprintf(stderr, "Missing required --kernel <path> for --headless mode\n");
        return 2;
    }
    if (is_path_inside_developer_workspace(opts.kernel_path)) {
        std::fprintf(stderr, "Refusing --kernel path inside managed .developer workspace in --headless mode\n");
        return 2;
    }
    if (!opts.initramfs_path.empty() && is_path_inside_developer_workspace(opts.initramfs_path)) {
        std::fprintf(stderr, "Refusing --initramfs path inside managed .developer workspace in --headless mode\n");
        return 2;
    }
    for (const auto& d : opts.blk_disks) {
        if (is_path_inside_developer_workspace(d.path)) {
            std::fprintf(stderr, "Refusing --blk path inside managed .developer workspace in --headless mode\n");
            return 2;
        }
    }

    qiv::vmm::VmConfig vm_cfg{};
    vm_cfg.bzimage_path = opts.kernel_path;
    vm_cfg.initramfs_path = opts.initramfs_path;
    if (opts.adb_port != 0u && !opts.initramfs_path.empty()) {
        vm_cfg.extra_initramfs_cpio = qiv::vmm::load_local_adb_key_initramfs_overlay();
    }
    vm_cfg.cmdline = opts.cmdline;
    vm_cfg.vcpu_count = opts.vcpu_count;
    vm_cfg.initial_ram_bytes = static_cast<uint64_t>(opts.ram_mb) << 20;
    vm_cfg.max_ram_bytes = std::max<uint64_t>(vm_cfg.initial_ram_bytes, 512ULL << 20);
    vm_cfg.serial_tx_cb = [](uint8_t ch) {
        std::fputc(static_cast<int>(ch), stdout);
        std::fflush(stdout);
    };

    const auto start_time = std::chrono::steady_clock::now();
    auto vm_res = qiv::vmm::Vm::create_and_load(vm_cfg);
    if (!vm_res.has_value()) {
        std::fprintf(stderr, "Failed to create/load headless VM: %s\n", vm_res.error().c_str());
        return 1;
    }
    std::shared_ptr<qiv::vmm::Vm> vm = std::move(*vm_res);

    qiv::devices::DeviceSetConfig dev_cfg{};
    for (const auto& d : opts.blk_disks) {
        dev_cfg.blk_disks.push_back({.image_path = d.path, .read_only = d.read_only});
    }
    if (opts.adb_port != 0u) {
        dev_cfg.enable_adb = true;
        dev_cfg.adb_port = opts.adb_port;
    }
    dev_cfg.enable_gnss = true;
    auto dev_res = qiv::devices::DeviceSet::create(*vm, dev_cfg);
    if (!dev_res.has_value()) {
        std::fprintf(stderr, "Failed to initialize paravirt devices: %s\n", dev_res.error().c_str());
        return 1;
    }
    auto devices = std::move(*dev_res);
    // Strict #18 unwind guard: ensures Vm joins BEFORE DeviceSet stops on any early exit/exception.
    qiv::devices::VmBeforeDeviceSetGuard vm_dev_guard(vm.get(), devices.get());
    devices->start();

    g_ctrl_requested.store(false, std::memory_order_release);
    {
        std::lock_guard lock(g_active_vm_mutex);
        g_active_vm = vm;
    }
    SetConsoleCtrlHandler(&console_ctrl_handler, TRUE);

    // Put console stdin into raw mode when attached to an interactive terminal (RAII restore).
    const HANDLE stdin_handle = GetStdHandle(STD_INPUT_HANDLE);
    DWORD orig_console_mode = 0;
    const bool is_console = (stdin_handle != INVALID_HANDLE_VALUE) &&
                            (GetConsoleMode(stdin_handle, &orig_console_mode) != FALSE);
    struct ConsoleModeGuard {
        HANDLE h = INVALID_HANDLE_VALUE;
        DWORD mode = 0;
        bool active = false;
        ~ConsoleModeGuard() {
            if (active) {
                SetConsoleMode(h, mode);
            }
        }
    };
    ConsoleModeGuard console_guard{stdin_handle, orig_console_mode, is_console};
    if (is_console) {
        DWORD raw_mode = orig_console_mode;
        raw_mode &= ~(ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT);
        raw_mode |= ENABLE_PROCESSED_INPUT;
        SetConsoleMode(stdin_handle, raw_mode);
    }

    std::atomic<bool> stdin_stop{false};
    std::thread stdin_thread;
    if (is_console && opts.timeout_ms == 0) {
        stdin_thread = std::thread([&]() {
            while (!stdin_stop.load(std::memory_order_acquire) && !vm->stop_requested()) {
                const DWORD wait_res = WaitForSingleObject(stdin_handle, 50);
                if (wait_res != WAIT_OBJECT_0) {
                    continue;
                }
                INPUT_RECORD rec{};
                DWORD read_count = 0;
                if (!ReadConsoleInputA(stdin_handle, &rec, 1, &read_count) || read_count == 0) {
                    continue;
                }
                if (rec.EventType == KEY_EVENT && rec.Event.KeyEvent.bKeyDown) {
                    const char ch = rec.Event.KeyEvent.uChar.AsciiChar;
                    if (ch == 0x1D) { // Ctrl+] exits headless console cleanly
                        vm->request_stop();
                        break;
                    }
                    if (ch != 0) {
                        const uint8_t b = static_cast<uint8_t>(ch == '\r' ? '\n' : ch);
                        vm->send_serial_input(std::span<const uint8_t>(&b, 1));
                    }
                }
            }
        });
    }

    if (g_ctrl_requested.load(std::memory_order_acquire)) {
        vm->request_stop();
    } else {
        vm->start();
    }

    if (opts.timeout_ms > 0) {
        const auto deadline = start_time + std::chrono::milliseconds(opts.timeout_ms);
        while (!vm->stop_requested() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        vm->request_stop();
    } else {
        while (!vm->stop_requested()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
    }

    stdin_stop.store(true, std::memory_order_release);
    // Stop Vm vCPUs BEFORE stopping/destroying DeviceSet (#18).
    vm->request_stop();
    vm->join();
    if (stdin_thread.joinable()) {
        stdin_thread.join();
    }
    vm_dev_guard.teardown();
    devices.reset();

    // Clear g_active_vm under mutex BEFORE unregistering handler so any in-flight
    // console_ctrl_handler thread either holds its own shared_ptr copy or observes nullptr.
    {
        std::lock_guard lock(g_active_vm_mutex);
        g_active_vm.reset();
    }
    SetConsoleCtrlHandler(&console_ctrl_handler, FALSE);

    std::fflush(stdout);
    const double elapsed_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start_time).count();
    const auto stats = vm->aggregate_exit_stats();
    std::fprintf(
        stderr,
        "\n[QivPlayer Headless] elapsed_ms=%.2f io=%llu mmio=%llu halt=%llu msr=%llu cpuid=%llu canceled=%llu unhandled=%llu\n",
        elapsed_ms,
        static_cast<unsigned long long>(stats.io_exits),
        static_cast<unsigned long long>(stats.mmio_exits),
        static_cast<unsigned long long>(stats.halt_exits),
        static_cast<unsigned long long>(stats.msr_exits),
        static_cast<unsigned long long>(stats.cpuid_exits),
        static_cast<unsigned long long>(stats.canceled_exits),
        static_cast<unsigned long long>(stats.unhandled_exits));

    return (stats.unhandled_exits == 0) ? 0 : 1;
}

} // namespace qiv::app
