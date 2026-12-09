// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <filesystem>

namespace qiv::app {

// Shared user-level UI preferences persisted in <instances_root>/../ui_prefs.json
// so Light/Dark theme stays synchronized across Manager, Settings, and Emulators.
struct UiPreferences {
    bool dark_theme = false;
};

[[nodiscard]] std::filesystem::path ui_preferences_path(const std::filesystem::path& instances_root);
[[nodiscard]] UiPreferences load_ui_preferences(const std::filesystem::path& instances_root);
[[nodiscard]] bool save_ui_preferences(
    const std::filesystem::path& instances_root,
    const UiPreferences& prefs);

} // namespace qiv::app
