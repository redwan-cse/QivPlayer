// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "shell/screenshot.hpp"

#include <commdlg.h>
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <vector>

namespace qiv::shell {

namespace {

struct ComInitGuard {
    bool should_uninit = false;
    ComInitGuard() noexcept {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        should_uninit = (hr == S_OK || hr == S_FALSE);
    }
    ~ComInitGuard() {
        if (should_uninit) {
            CoUninitialize();
        }
    }
};

} // namespace

std::expected<std::filesystem::path, std::string> save_rgba_png(
    const std::filesystem::path& output_path,
    uint32_t width,
    uint32_t height,
    std::span<const uint8_t> rgba_pixels) {
    if (output_path.empty() || width == 0u || height == 0u || width > 8192u || height > 8192u) {
        return std::unexpected("save_rgba_png: invalid output path or dimensions");
    }
    const size_t expected_bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
    if (rgba_pixels.size() != expected_bytes) {
        return std::unexpected("save_rgba_png: RGBA buffer size mismatch");
    }

    std::error_code ec;
    if (!output_path.parent_path().empty()) {
        std::filesystem::create_directories(output_path.parent_path(), ec);
    }

    // Swizzle RGBA -> BGRA for WIC GUID_WICPixelFormat32bppBGRA.
    std::vector<uint8_t> bgra(expected_bytes);
    for (size_t i = 0u; i < expected_bytes; i += 4u) {
        bgra[i + 0u] = rgba_pixels[i + 2u];
        bgra[i + 1u] = rgba_pixels[i + 1u];
        bgra[i + 2u] = rgba_pixels[i + 0u];
        bgra[i + 3u] = rgba_pixels[i + 3u];
    }

    ComInitGuard com_guard;
    Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (FAILED(hr) || !factory) {
        return std::unexpected("save_rgba_png: CoCreateInstance(WICImagingFactory) failed");
    }

    Microsoft::WRL::ComPtr<IWICStream> stream;
    hr = factory->CreateStream(&stream);
    if (FAILED(hr) || !stream) {
        return std::unexpected("save_rgba_png: CreateStream failed");
    }
    hr = stream->InitializeFromFilename(output_path.c_str(), GENERIC_WRITE);
    if (FAILED(hr)) {
        return std::unexpected("save_rgba_png: cannot open output PNG: " + output_path.string());
    }

    Microsoft::WRL::ComPtr<IWICBitmapEncoder> encoder;
    hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (FAILED(hr) || !encoder) {
        return std::unexpected("save_rgba_png: CreateEncoder(PNG) failed");
    }
    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) {
        return std::unexpected("save_rgba_png: encoder->Initialize failed");
    }

    Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> frame;
    hr = encoder->CreateNewFrame(&frame, nullptr);
    if (FAILED(hr) || !frame) {
        return std::unexpected("save_rgba_png: CreateNewFrame failed");
    }
    hr = frame->Initialize(nullptr);
    if (FAILED(hr)) {
        return std::unexpected("save_rgba_png: frame->Initialize failed");
    }
    hr = frame->SetSize(width, height);
    if (FAILED(hr)) {
        return std::unexpected("save_rgba_png: frame->SetSize failed");
    }
    WICPixelFormatGUID pix_fmt = GUID_WICPixelFormat32bppBGRA;
    hr = frame->SetPixelFormat(&pix_fmt);
    if (FAILED(hr) || !IsEqualGUID(pix_fmt, GUID_WICPixelFormat32bppBGRA)) {
        return std::unexpected("save_rgba_png: PNG encoder rejected 32bppBGRA pixel format");
    }
    const UINT stride = width * 4u;
    hr = frame->WritePixels(height, stride, static_cast<UINT>(bgra.size()), bgra.data());
    if (FAILED(hr)) {
        return std::unexpected("save_rgba_png: frame->WritePixels failed");
    }
    hr = frame->Commit();
    if (FAILED(hr)) {
        return std::unexpected("save_rgba_png: frame->Commit failed");
    }
    hr = encoder->Commit();
    if (FAILED(hr)) {
        return std::unexpected("save_rgba_png: encoder->Commit failed");
    }
    return output_path;
}

std::expected<std::filesystem::path, std::string> capture_texture_to_png(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    ID3D11Texture2D* texture,
    IDXGIKeyedMutex* keyed_mutex,
    const std::filesystem::path& output_path) {
    if (device == nullptr || context == nullptr || texture == nullptr) {
        return std::unexpected("No active guest frame available to screenshot");
    }
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (desc.SampleDesc.Count != 1u ||
        (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM &&
         desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
         desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM &&
         desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)) {
        return std::unexpected("capture_texture_to_png: unsupported guest texture format or MSAA");
    }
    const bool src_is_bgra = (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                              desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
    D3D11_TEXTURE2D_DESC staging_desc = desc;
    staging_desc.Usage = D3D11_USAGE_STAGING;
    staging_desc.BindFlags = 0u;
    staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    staging_desc.MiscFlags = 0u;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&staging_desc, nullptr, &staging))) {
        return std::unexpected("capture_texture_to_png: failed creating staging texture");
    }
    if (keyed_mutex != nullptr && keyed_mutex->AcquireSync(0u, 1000u) != S_OK) {
        return std::unexpected("capture_texture_to_png: keyed mutex timeout");
    }
    context->CopyResource(staging.Get(), texture);
    if (keyed_mutex != nullptr) {
        (void)keyed_mutex->ReleaseSync(0u);
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(staging.Get(), 0u, D3D11_MAP_READ, 0u, &mapped))) {
        return std::unexpected("capture_texture_to_png: Map(READ) failed");
    }
    std::vector<uint8_t> rgba(static_cast<size_t>(desc.Width) * static_cast<size_t>(desc.Height) * 4u);
    for (uint32_t y = 0u; y < desc.Height; ++y) {
        const uint8_t* src_row =
            static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
        uint8_t* dst_row = rgba.data() + static_cast<size_t>(y) * desc.Width * 4u;
        if (!src_is_bgra) {
            std::memcpy(dst_row, src_row, static_cast<size_t>(desc.Width) * 4u);
        } else {
            for (uint32_t x = 0u; x < desc.Width; ++x) {
                dst_row[x * 4u + 0u] = src_row[x * 4u + 2u];
                dst_row[x * 4u + 1u] = src_row[x * 4u + 1u];
                dst_row[x * 4u + 2u] = src_row[x * 4u + 0u];
                dst_row[x * 4u + 3u] = src_row[x * 4u + 3u];
            }
        }
    }
    context->Unmap(staging.Get(), 0u);
    return save_rgba_png(output_path, desc.Width, desc.Height, rgba);
}

std::expected<std::filesystem::path, std::string> save_rgba_thumbnail_png(
    const std::filesystem::path& output_path,
    uint32_t src_width,
    uint32_t src_height,
    std::span<const uint8_t> rgba_pixels,
    uint32_t max_w,
    uint32_t max_h) {
    if (output_path.empty() || src_width == 0u || src_height == 0u ||
        src_width > 8192u || src_height > 8192u || max_w == 0u || max_h == 0u) {
        return std::unexpected("save_rgba_thumbnail_png: invalid path or dimensions");
    }
    const size_t expected_bytes =
        static_cast<size_t>(src_width) * static_cast<size_t>(src_height) * 4u;
    if (rgba_pixels.size() != expected_bytes) {
        return std::unexpected("save_rgba_thumbnail_png: RGBA buffer size mismatch");
    }

    const double sx = static_cast<double>(max_w) / static_cast<double>(src_width);
    const double sy = static_cast<double>(max_h) / static_cast<double>(src_height);
    const double scale = std::min({1.0, sx, sy});
    const uint32_t dst_w = std::max<uint32_t>(
        1u, static_cast<uint32_t>(std::lround(static_cast<double>(src_width) * scale)));
    const uint32_t dst_h = std::max<uint32_t>(
        1u, static_cast<uint32_t>(std::lround(static_cast<double>(src_height) * scale)));

    std::error_code ec;
    if (!output_path.parent_path().empty()) {
        std::filesystem::create_directories(output_path.parent_path(), ec);
    }

    // Swizzle RGBA -> BGRA for WIC bitmap source.
    std::vector<uint8_t> bgra(expected_bytes);
    for (size_t i = 0u; i < expected_bytes; i += 4u) {
        bgra[i + 0u] = rgba_pixels[i + 2u];
        bgra[i + 1u] = rgba_pixels[i + 1u];
        bgra[i + 2u] = rgba_pixels[i + 0u];
        bgra[i + 3u] = rgba_pixels[i + 3u];
    }

    std::filesystem::path tmp_path = output_path;
    tmp_path += L".tmp";

    {
        ComInitGuard com_guard;
        Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
        HRESULT hr = CoCreateInstance(
            CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
        if (FAILED(hr) || !factory) {
            return std::unexpected("save_rgba_thumbnail_png: CoCreateInstance(WICImagingFactory) failed");
        }

        Microsoft::WRL::ComPtr<IWICBitmap> src_bmp;
        hr = factory->CreateBitmapFromMemory(
            src_width,
            src_height,
            GUID_WICPixelFormat32bppBGRA,
            src_width * 4u,
            static_cast<UINT>(bgra.size()),
            bgra.data(),
            &src_bmp);
        if (FAILED(hr) || !src_bmp) {
            return std::unexpected("save_rgba_thumbnail_png: CreateBitmapFromMemory failed");
        }

        Microsoft::WRL::ComPtr<IWICBitmapSource> encode_src = src_bmp;
        if (dst_w != src_width || dst_h != src_height) {
            Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
            hr = factory->CreateBitmapScaler(&scaler);
            if (FAILED(hr) || !scaler) {
                return std::unexpected("save_rgba_thumbnail_png: CreateBitmapScaler failed");
            }
            hr = scaler->Initialize(src_bmp.Get(), dst_w, dst_h, WICBitmapInterpolationModeFant);
            if (FAILED(hr)) {
                return std::unexpected("save_rgba_thumbnail_png: scaler->Initialize failed");
            }
            encode_src = scaler;
        }

        Microsoft::WRL::ComPtr<IWICStream> stream;
        hr = factory->CreateStream(&stream);
        if (FAILED(hr) || !stream) {
            return std::unexpected("save_rgba_thumbnail_png: CreateStream failed");
        }
        hr = stream->InitializeFromFilename(tmp_path.c_str(), GENERIC_WRITE);
        if (FAILED(hr)) {
            return std::unexpected("save_rgba_thumbnail_png: cannot open temp PNG: " + tmp_path.string());
        }

        Microsoft::WRL::ComPtr<IWICBitmapEncoder> encoder;
        Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> frame;
        auto cleanup_tmp_file = [&]() {
            frame.Reset();
            encoder.Reset();
            stream.Reset();
            std::filesystem::remove(tmp_path, ec);
        };

        hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
        if (FAILED(hr) || !encoder) {
            cleanup_tmp_file();
            return std::unexpected("save_rgba_thumbnail_png: CreateEncoder failed");
        }
        hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
        if (FAILED(hr)) {
            cleanup_tmp_file();
            return std::unexpected("save_rgba_thumbnail_png: encoder->Initialize failed");
        }

        hr = encoder->CreateNewFrame(&frame, nullptr);
        if (FAILED(hr) || !frame || FAILED(frame->Initialize(nullptr))) {
            cleanup_tmp_file();
            return std::unexpected("save_rgba_thumbnail_png: CreateNewFrame failed");
        }
        hr = frame->SetSize(dst_w, dst_h);
        WICPixelFormatGUID pix_fmt = GUID_WICPixelFormat32bppBGRA;
        if (SUCCEEDED(hr)) {
            hr = frame->SetPixelFormat(&pix_fmt);
        }
        if (SUCCEEDED(hr)) {
            hr = frame->WriteSource(encode_src.Get(), nullptr);
        }
        if (SUCCEEDED(hr)) {
            hr = frame->Commit();
        }
        if (SUCCEEDED(hr)) {
            hr = encoder->Commit();
        }
        if (FAILED(hr)) {
            cleanup_tmp_file();
            return std::unexpected("save_rgba_thumbnail_png: PNG encode commit failed");
        }
    }

    if (MoveFileExW(
            tmp_path.c_str(),
            output_path.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == FALSE) {
        std::filesystem::remove(tmp_path, ec);
        return std::unexpected("save_rgba_thumbnail_png: atomic rename failed");
    }
    return output_path;
}

std::expected<std::filesystem::path, std::string> capture_texture_to_thumbnail_png(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    ID3D11Texture2D* texture,
    IDXGIKeyedMutex* keyed_mutex,
    const std::filesystem::path& output_path,
    uint32_t max_w,
    uint32_t max_h) {
    if (device == nullptr || context == nullptr || texture == nullptr) {
        return std::unexpected("No active guest frame available for thumbnail");
    }
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (desc.SampleDesc.Count != 1u ||
        (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM &&
         desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
         desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM &&
         desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)) {
        return std::unexpected("capture_texture_to_thumbnail_png: unsupported texture format");
    }
    const bool src_is_bgra = (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                              desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
    D3D11_TEXTURE2D_DESC staging_desc = desc;
    staging_desc.Usage = D3D11_USAGE_STAGING;
    staging_desc.BindFlags = 0u;
    staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    staging_desc.MiscFlags = 0u;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&staging_desc, nullptr, &staging))) {
        return std::unexpected("capture_texture_to_thumbnail_png: staging create failed");
    }
    if (keyed_mutex != nullptr && keyed_mutex->AcquireSync(0u, 250u) != S_OK) {
        return std::unexpected("capture_texture_to_thumbnail_png: keyed mutex timeout");
    }
    context->CopyResource(staging.Get(), texture);
    if (keyed_mutex != nullptr) {
        (void)keyed_mutex->ReleaseSync(0u);
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(staging.Get(), 0u, D3D11_MAP_READ, 0u, &mapped))) {
        return std::unexpected("capture_texture_to_thumbnail_png: Map(READ) failed");
    }
    std::vector<uint8_t> rgba(static_cast<size_t>(desc.Width) * static_cast<size_t>(desc.Height) * 4u);
    for (uint32_t y = 0u; y < desc.Height; ++y) {
        const uint8_t* src_row =
            static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
        uint8_t* dst_row = rgba.data() + static_cast<size_t>(y) * desc.Width * 4u;
        if (!src_is_bgra) {
            std::memcpy(dst_row, src_row, static_cast<size_t>(desc.Width) * 4u);
        } else {
            for (uint32_t x = 0u; x < desc.Width; ++x) {
                dst_row[x * 4u + 0u] = src_row[x * 4u + 2u];
                dst_row[x * 4u + 1u] = src_row[x * 4u + 1u];
                dst_row[x * 4u + 2u] = src_row[x * 4u + 0u];
                dst_row[x * 4u + 3u] = src_row[x * 4u + 3u];
            }
        }
    }
    context->Unmap(staging.Get(), 0u);
    return save_rgba_thumbnail_png(output_path, desc.Width, desc.Height, rgba, max_w, max_h);
}

std::filesystem::path default_screenshot_path() {
    wchar_t up[MAX_PATH]{};
    const DWORD len = GetEnvironmentVariableW(L"USERPROFILE", up, MAX_PATH);
    std::filesystem::path dir = (len > 0u && len < MAX_PATH)
                                    ? (std::filesystem::path(up) / "Pictures" / "QivPlayer")
                                    : std::filesystem::current_path();
    const std::time_t now = std::time(nullptr);
    std::tm tm_now{};
    (void)localtime_s(&tm_now, &now);
    char fname[64]{};
    std::snprintf(
        fname, sizeof(fname), "QivPlayer_%04d%02d%02d_%02d%02d%02d.png",
        tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
        tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
    return dir / fname;
}

std::optional<std::filesystem::path> pick_apk_file_dialog(HWND owner) {
    wchar_t buf[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter =
        L"Android Packages & Split Bundles (*.apk;*.apks;*.xapk;*.apkm)\0*.apk;*.apks;*.xapk;*.apkm\0"
        L"All Files (*.*)\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = L"Select APK or Split Bundle (.apks/.xapk/.apkm) to Install";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) {
        return std::filesystem::path(buf);
    }
    return std::nullopt;
}

std::optional<std::filesystem::path> pick_gms_archive_dialog(HWND owner) {
    wchar_t buf[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"Play Store / GApps Archive (*.zip;*.img)\0*.zip;*.img\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = L"Select Local Android 16 Play Store SDK ZIP or system.img";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) {
        return std::filesystem::path(buf);
    }
    return std::nullopt;
}

std::optional<std::filesystem::path> pick_gpx_file_dialog(HWND owner) {
    wchar_t buf[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"GPX Route Files (*.gpx)\0*.gpx\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = L"Select GPX Route for Virtual Location Playback";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) {
        return std::filesystem::path(buf);
    }
    return std::nullopt;
}

std::optional<std::filesystem::path> pick_camera_image_file_dialog(HWND owner) {
    wchar_t buf[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter =
        L"Image / QR Code Files (*.png;*.jpg;*.jpeg;*.bmp;*.gif)\0*.png;*.jpg;*.jpeg;*.bmp;*.gif\0"
        L"All Files (*.*)\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = L"Select Image / QR Code for Virtual Camera";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) {
        return std::filesystem::path(buf);
    }
    return std::nullopt;
}

std::optional<std::filesystem::path> pick_camera_video_file_dialog(HWND owner) {
    wchar_t buf[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter =
        L"Video Files (*.mp4;*.mov;*.mkv;*.wmv)\0*.mp4;*.mov;*.mkv;*.wmv\0"
        L"All Files (*.*)\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = L"Select Looping Video File for Virtual Camera";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) {
        return std::filesystem::path(buf);
    }
    return std::nullopt;
}

std::optional<std::filesystem::path> save_root_diagnostic_dialog(HWND owner) {
    wchar_t buf[MAX_PATH] = L"qivplayer-root-diagnostic.txt";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"Text Reports (*.txt)\0*.txt\0All Files (*.*)\0*.*\0";
    ofn.lpstrDefExt = L"txt";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = L"Export Sanitized Root Diagnostic Report";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetSaveFileNameW(&ofn)) {
        return std::filesystem::path(buf);
    }
    return std::nullopt;
}

} // namespace qiv::shell
