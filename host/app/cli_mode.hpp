// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>

namespace qiv::app {

enum class LaunchMode : uint8_t {
    Manager = 0,
    Settings,
    Emulator,
    CliUtility,
};

struct LaunchModeInputs {
    bool explicit_manager = false;
    bool explicit_settings = false;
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

} // namespace qiv::app
