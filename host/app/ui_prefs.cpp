// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/ui_prefs.hpp"

#include <Windows.h>

#include <fstream>
#include <sstream>
#include <string>

namespace qiv::app {

std::filesystem::path ui_preferences_path(const std::filesystem::path& instances_root) {
    if (instances_root.filename() == "instances" && instances_root.has_parent_path()) {
        return instances_root.parent_path() / "ui_prefs.json";
    }
    return instances_root / "ui_prefs.json";
}

UiPreferences load_ui_preferences(const std::filesystem::path& instances_root) {
    UiPreferences out{};
    const auto path = ui_preferences_path(instances_root);
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return out;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    const std::string text = ss.str();
    if (text.empty() || text.find('{') == std::string::npos || text.find('}') == std::string::npos) {
        return out;
    }
    const auto key_pos = text.find("\"dark_theme\"");
    if (key_pos == std::string::npos) {
        return out;
    }
    const auto colon = text.find(':', key_pos + 12u);
    if (colon == std::string::npos) {
        return out;
    }
    size_t i = colon + 1u;
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\r' || text[i] == '\n')) {
        ++i;
    }
    if (text.compare(i, 4u, "true") == 0) {
        out.dark_theme = true;
    }
    return out;
}

bool save_ui_preferences(
    const std::filesystem::path& instances_root,
    const UiPreferences& prefs) {
    const auto path = ui_preferences_path(instances_root);
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    const auto tmp = path.parent_path() /
                     (path.filename().string() + "." + std::to_string(GetCurrentProcessId()) + ".tmp");
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return false;
        }
        ofs << "{\n  \"dark_theme\": " << (prefs.dark_theme ? "true" : "false") << "\n}\n";
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
    if (MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == FALSE) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

} // namespace qiv::app
