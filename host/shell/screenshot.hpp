// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>

namespace qiv::shell {

// Encodes an RGBA8 buffer to a standard PNG file via Windows Imaging Component (WIC).
[[nodiscard]] std::expected<std::filesystem::path, std::string> save_rgba_png(
    const std::filesystem::path& output_path,
    uint32_t width,
    uint32_t height,
    std::span<const uint8_t> rgba_pixels);

// Captures a D3D11 guest frame texture on explicit user screenshot request (F12) and writes PNG.
[[nodiscard]] std::expected<std::filesystem::path, std::string> capture_texture_to_png(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    ID3D11Texture2D* texture,
    IDXGIKeyedMutex* keyed_mutex,
    const std::filesystem::path& output_path);

// Downscales an RGBA8 frame to <= (max_w x max_h) preserving aspect ratio via WIC Fant filter
// and writes a PNG atomically via .tmp + MoveFileExW.
[[nodiscard]] std::expected<std::filesystem::path, std::string> save_rgba_thumbnail_png(
    const std::filesystem::path& output_path,
    uint32_t src_width,
    uint32_t src_height,
    std::span<const uint8_t> rgba_pixels,
    uint32_t max_w = 320u,
    uint32_t max_h = 180u);

// Out-of-band shell snapshot capturing a guest D3D11 texture into a compact <=320x180 PNG thumbnail.
[[nodiscard]] std::expected<std::filesystem::path, std::string> capture_texture_to_thumbnail_png(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    ID3D11Texture2D* texture,
    IDXGIKeyedMutex* keyed_mutex,
    const std::filesystem::path& output_path,
    uint32_t max_w = 320u,
    uint32_t max_h = 180u);

// Default user screenshot path under %USERPROFILE%\Pictures\QivPlayer\QivPlayer_<timestamp>.png.
[[nodiscard]] std::filesystem::path default_screenshot_path();

// Native Win32 file-open dialogs for APK installation, custom local Play Store/GApps ZIP, GPX routes,
// and virtual camera QR/image or MP4/video files.
[[nodiscard]] std::optional<std::filesystem::path> pick_apk_file_dialog(HWND owner);
[[nodiscard]] std::optional<std::filesystem::path> pick_gms_archive_dialog(HWND owner);
[[nodiscard]] std::optional<std::filesystem::path> pick_gpx_file_dialog(HWND owner);
[[nodiscard]] std::optional<std::filesystem::path> pick_camera_image_file_dialog(HWND owner);
[[nodiscard]] std::optional<std::filesystem::path> pick_camera_video_file_dialog(HWND owner);
[[nodiscard]] std::optional<std::filesystem::path> save_root_diagnostic_dialog(HWND owner);

} // namespace qiv::shell
