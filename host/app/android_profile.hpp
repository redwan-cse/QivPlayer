// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "app/image_manifest.hpp"

#include <qiv/gfx/vk_wire_codec.hpp>

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace qiv::app {

enum class AndroidProfile {
    Low,
    Desktop,
};

struct AndroidLaunchPlan {
    std::filesystem::path kernel_path;
    std::filesystem::path ramdisk_path;
    std::filesystem::path system_img;
    std::filesystem::path vendor_img;
    std::filesystem::path userdata_img;
    std::filesystem::path gms_overlay_img;
    uint32_t vcpu_count = 2u;
    uint32_t initial_ram_mb = 1024u;
    uint32_t max_ram_mb = 2048u;
    uint32_t min_committed_slabs = 8u;
    uint16_t adb_port = 5555u;
    std::string cmdline;
};

[[nodiscard]] inline std::optional<AndroidProfile> parse_android_profile(std::string_view name) noexcept {
    if (name == "low") {
        return AndroidProfile::Low;
    }
    if (name == "desktop") {
        return AndroidProfile::Desktop;
    }
    return std::nullopt;
}

[[nodiscard]] inline std::expected<AndroidLaunchPlan, std::string> build_android_launch_plan(
    const std::filesystem::path& android_dir,
    const std::filesystem::path& kernel_path,
    AndroidProfile profile,
    uint16_t adb_port) {
    std::error_code ec;
    if (android_dir.empty() || !std::filesystem::is_directory(android_dir, ec) || ec) {
        return std::unexpected("Missing Android staging directory: " + android_dir.string());
    }

    AndroidLaunchPlan plan{};
    plan.kernel_path = kernel_path;
    plan.ramdisk_path = android_dir / "android-ramdisk.cpio.gz";
    plan.system_img = android_dir / "system.erofs.img";
    plan.vendor_img = android_dir / "vendor.erofs.img";
    plan.userdata_img = android_dir / "userdata.ext4.img";
    plan.adb_port = adb_port;

    const std::filesystem::path* required_files[] = {
        &plan.kernel_path,
        &plan.ramdisk_path,
        &plan.system_img,
        &plan.vendor_img,
        &plan.userdata_img,
    };
    for (const auto* p : required_files) {
        if (p->empty() || !std::filesystem::is_regular_file(*p, ec) || ec) {
            return std::unexpected("Missing required Android image file: " + p->string());
        }
    }

    // Host preflight (Phase 7A.5 S5.4): reject missing or ABI-mismatched IMAGE_MANIFEST.json
    // before launching the VM so mismatched image/host pairs surface a clear diagnostic.
    // Traceability only, not a security boundary: kernel/host handshakes enforce ABI at runtime.
    const auto manifest_res = verify_stage_image_manifest(android_dir);
    if (!manifest_res.has_value()) {
        return std::unexpected(manifest_res.error());
    }

    // SELinux enforcing mode with least-privilege vendor & system_ext policies.
    if (profile == AndroidProfile::Desktop) {
        plan.vcpu_count = 4u;
        plan.initial_ram_mb = 4096u;
        plan.max_ram_mb = 8192u;
        plan.min_committed_slabs = 12u; // 768 MiB floor
        plan.cmdline =
            "console=ttyS0,115200 earlycon=uart8250,io,0x3f8 acpi=force panic=-1 random.trust_cpu=on "
            "kernelcore=512M androidboot.hardware=qivplayer androidboot.qiv_low_ram=0 "
            "androidboot.selinux=enforcing init=/init";
    } else {
        plan.vcpu_count = 2u;
        plan.initial_ram_mb = 1024u;
        plan.max_ram_mb = 2048u;
        plan.min_committed_slabs = 8u; // 512 MiB floor
        plan.cmdline =
            "console=ttyS0,115200 earlycon=uart8250,io,0x3f8 acpi=force panic=-1 random.trust_cpu=on "
            "kernelcore=384M androidboot.hardware=qivplayer androidboot.qiv_low_ram=1 "
            "androidboot.selinux=enforcing init=/init";
    }
    return plan;
}

// Sets the vendor hardware SKU kernel cmdline token (`androidboot.product.vendor.sku=vk12|vk11|angle`)
// consumed by Android 16 SystemConfig (`ro.boot.product.vendor.sku`) to load
// `/vendor/etc/permissions/sku_<sku>/*.xml` strictly matching the highest fully backed guest
// Vulkan API version from qiv::gfx::gfx_sku_for().
inline void append_gfx_sku_cmdline(
    std::string& cmdline,
    bool vulkan_active,
    uint32_t guest_vk_api_version) {
    constexpr std::string_view kKeyPrefix = "androidboot.product.vendor.sku=";
    std::string rebuilt;
    rebuilt.reserve(cmdline.size() + kKeyPrefix.size() + 8u);

    size_t pos = 0u;
    while (pos < cmdline.size()) {
        while (pos < cmdline.size() && (cmdline[pos] == ' ' || cmdline[pos] == '\t')) {
            ++pos;
        }
        if (pos >= cmdline.size()) {
            break;
        }
        size_t end = pos;
        while (end < cmdline.size() && cmdline[end] != ' ' && cmdline[end] != '\t') {
            ++end;
        }
        const std::string_view token(cmdline.data() + pos, end - pos);
        if (!token.starts_with(kKeyPrefix)) {
            if (!rebuilt.empty()) {
                rebuilt.push_back(' ');
            }
            rebuilt.append(token);
        }
        pos = end;
    }

    if (!rebuilt.empty()) {
        rebuilt.push_back(' ');
    }
    rebuilt.append(kKeyPrefix);
    rebuilt.append(qiv::gfx::gfx_sku_for(vulkan_active, guest_vk_api_version));
    cmdline = std::move(rebuilt);
}

// Sets `androidboot.qiv_gles_version=196610` strictly when the host GPU worker actually
// backed OpenGL ES 3.2 (0x30002); fails closed to `196608` (ES 3.0) for all other values.
inline void append_gles_version_cmdline(
    std::string& cmdline,
    uint32_t backed_gles_version) {
    constexpr std::string_view kKeyPrefix = "androidboot.qiv_gles_version=";
    std::string rebuilt;
    rebuilt.reserve(cmdline.size() + kKeyPrefix.size() + 8u);

    size_t pos = 0u;
    while (pos < cmdline.size()) {
        while (pos < cmdline.size() && (cmdline[pos] == ' ' || cmdline[pos] == '\t')) {
            ++pos;
        }
        if (pos >= cmdline.size()) {
            break;
        }
        size_t end = pos;
        while (end < cmdline.size() && cmdline[end] != ' ' && cmdline[end] != '\t') {
            ++end;
        }
        const std::string_view token(cmdline.data() + pos, end - pos);
        if (!token.starts_with(kKeyPrefix)) {
            if (!rebuilt.empty()) {
                rebuilt.push_back(' ');
            }
            rebuilt.append(token);
        }
        pos = end;
    }

    if (!rebuilt.empty()) {
        rebuilt.push_back(' ');
    }
    rebuilt.append(kKeyPrefix);
    rebuilt.append((backed_gles_version == 0x30002u) ? "196610" : "196608");
    cmdline = std::move(rebuilt);
}

} // namespace qiv::app
