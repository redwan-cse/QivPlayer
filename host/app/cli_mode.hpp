// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "gfx/gfx_backend_choice.hpp"

#include <cstdint>
#include <string_view>

namespace qiv::app {

struct RendererCliSelection {
    qiv::gfx::GfxBackendChoice requested = qiv::gfx::GfxBackendChoice::Auto;
    bool explicit_flag = false;
};

// Resolves the effective graphics renderer from CLI options and persisted instance settings.
// With no explicit renderer option, defaults to ANGLE D3D11 (Decision D2) until the Phase 7A.5
// proof gate passes; explicit "vulkan" opts into Vulkan with automatic fallback to ANGLE.
[[nodiscard]] qiv::gfx::GfxBackendChoice resolve_renderer_selection(
    const RendererCliSelection& cli,
    std::string_view instance_gfx_backend,
    bool prefer_angle_auto,
    bool vulkan_interop_ok) noexcept;

enum class LaunchMode : uint8_t {
    Manager = 0,
    Settings,
    LocationPicker,
    Emulator,
    CliUtility,
};

struct LaunchModeInputs {
    bool explicit_manager = false;
    bool explicit_settings = false;
    bool explicit_location_picker = false;
    bool has_instance = false;
    bool has_android_dir = false;
    bool has_kernel = false;
    bool headless = false;
    bool benchmark = false;
    bool probe_interop = false;
    bool dump_metrics = false;
    bool cli_command = false;
};

// Pure CLI launch-mode classifier:
// - CLI utilities (--list-instances, --create-instance, --headless, --dump-metrics, etc.) -> CliUtility
// - --settings -> independent Device Settings OS window
// - --manager -> standalone Multi-Device Manager hub
// - --instance / --android-dir / --kernel / --benchmark-frames / --probe-interop -> Emulator
// - Bare qivplayer.exe (no instance/kernel/utility flags) -> Manager (new Phase 6G default hub)
[[nodiscard]] LaunchMode resolve_launch_mode(const LaunchModeInputs& in) noexcept;

struct DeveloperLaunchEligibilityInputs {
    LaunchMode launch_mode = LaunchMode::Manager;
    bool headless = false;
    bool has_userdata_override = false;
    bool has_kernel_override = false;
    bool has_initramfs_override = false;
    bool has_cmdline_override = false;
    bool has_blk_override = false;
    bool has_gms_override = false;
    bool has_explicit_android_dir_override = false;
};

// Returns true ONLY for normal managed Emulator launches with zero raw CLI overrides
// and never for headless mode, utility windows, or CLI commands.
[[nodiscard]] bool is_developer_root_allowed_for_launch(
    const DeveloperLaunchEligibilityInputs& in) noexcept;

struct DefaultBootstrapInputs {
    std::string_view target_id;
    bool default_cfg_exists = false;
    bool default_userdata_exists = false;
    bool instances_empty = false;
    bool force_stock_offline = false;
    bool activating_root_pending = false;
    bool default_has_developer_dir = false;
};

// Returns true only when bootstrapping the "default" instance is safe.
// Never recreates a missing default/userdata.ext4.img during offline recovery,
// pending developer activation, or when a developer workspace already exists.
[[nodiscard]] bool should_bootstrap_default_instance(
    const DefaultBootstrapInputs& in) noexcept;

inline constexpr std::string_view kEnableLocalAdbForRootGuidance =
    "Enable local ADB debug (127.0.0.1) in Developer options before activating Developer root mode.";

// Returns true when local loopback ADB is enabled and bound to a non-zero port
// so Developer root activation can verify the guest runtime without timing out.
[[nodiscard]] bool is_adb_ready_for_root_activation(
    bool adb_enabled,
    uint16_t adb_port) noexcept;

} // namespace qiv::app
