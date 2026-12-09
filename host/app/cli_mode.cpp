// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/cli_mode.hpp"

namespace qiv::app {

LaunchMode resolve_launch_mode(const LaunchModeInputs& in) noexcept {
    if (in.cli_command || in.headless || in.dump_metrics) {
        return LaunchMode::CliUtility;
    }
    if (in.explicit_settings) {
        return LaunchMode::Settings;
    }
    if (in.explicit_manager) {
        return LaunchMode::Manager;
    }
    if (in.has_instance || in.has_android_dir || in.has_kernel || in.benchmark || in.probe_interop) {
        return LaunchMode::Emulator;
    }
    return LaunchMode::Manager;
}

} // namespace qiv::app
