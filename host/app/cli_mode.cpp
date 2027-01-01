// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/cli_mode.hpp"

namespace qiv::app {

qiv::gfx::GfxBackendChoice resolve_renderer_selection(
    const RendererCliSelection& cli,
    std::string_view instance_gfx_backend,
    bool prefer_angle_auto,
    bool vulkan_interop_ok) noexcept {
    qiv::gfx::GfxBackendChoice effective = cli.requested;
    if (!cli.explicit_flag && !instance_gfx_backend.empty()) {
        if (const auto parsed = qiv::gfx::parse_gfx_backend_choice(instance_gfx_backend);
            parsed.has_value()) {
            effective = *parsed;
        }
    }
    return qiv::gfx::resolve_gfx_backend_for_hardware(
        effective, prefer_angle_auto, vulkan_interop_ok);
}

LaunchMode resolve_launch_mode(const LaunchModeInputs& in) noexcept {
    if (in.cli_command || in.headless || in.dump_metrics) {
        return LaunchMode::CliUtility;
    }
    if (in.explicit_settings) {
        return LaunchMode::Settings;
    }
    if (in.explicit_location_picker) {
        return LaunchMode::LocationPicker;
    }
    if (in.explicit_manager) {
        return LaunchMode::Manager;
    }
    if (in.has_instance || in.has_android_dir || in.has_kernel || in.benchmark || in.probe_interop) {
        return LaunchMode::Emulator;
    }
    return LaunchMode::Manager;
}

bool is_developer_root_allowed_for_launch(
    const DeveloperLaunchEligibilityInputs& in) noexcept {
    if (in.launch_mode != LaunchMode::Emulator) {
        return false;
    }
    return !in.headless &&
           !in.has_userdata_override &&
           !in.has_kernel_override &&
           !in.has_initramfs_override &&
           !in.has_cmdline_override &&
           !in.has_blk_override &&
           !in.has_gms_override &&
           !in.has_explicit_android_dir_override;
}

bool should_bootstrap_default_instance(const DefaultBootstrapInputs& in) noexcept {
    if (in.target_id != "default") {
        return false;
    }
    if (in.force_stock_offline || in.activating_root_pending) {
        return false;
    }
    if (in.default_cfg_exists && !in.default_userdata_exists && in.default_has_developer_dir) {
        return false;
    }
    return in.default_cfg_exists || in.instances_empty;
}

bool is_adb_ready_for_root_activation(
    bool adb_enabled,
    uint16_t adb_port) noexcept {
    return adb_enabled && adb_port != 0u;
}

} // namespace qiv::app
