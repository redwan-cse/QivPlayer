// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace qiv::app {

struct HeadlessDiskOption {
    std::filesystem::path path;
    bool read_only = false;
};

struct HeadlessOptions {
    std::filesystem::path kernel_path;
    std::filesystem::path initramfs_path;
    std::string cmdline = "console=ttyS0,115200 earlycon=uart8250,io,0x3f8 acpi=force panic=-1 quiet";
    uint32_t vcpu_count = 2;
    uint32_t ram_mb = 256;
    uint32_t timeout_ms = 0; // 0 = run interactively until Ctrl+C / Ctrl+]
    std::vector<HeadlessDiskOption> blk_disks;
    uint16_t adb_port = 5555; // 0 = disable ADB bridge; non-zero binds strictly to 127.0.0.1
};

[[nodiscard]] int run_headless(const HeadlessOptions& opts);

} // namespace qiv::app
