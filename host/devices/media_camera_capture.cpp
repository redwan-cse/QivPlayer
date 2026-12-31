// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "devices/media_camera_capture.hpp"
#include "devices/webcam_capture.hpp"

#include <qiv/abi/qiv_camera_abi.h>

#include <Windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propvarutil.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <vector>

namespace qiv::devices {

namespace {

using Microsoft::WRL::ComPtr;

uint8_t clamp_u8(int v) noexcept {
    if (v < 0) {
        return 0u;
    }
    if (v > 255) {
        return 255u;
    }
    return static_cast<uint8_t>(v);
}

uint32_t clamp_even_dim(uint32_t val, uint32_t lo, uint32_t hi) noexcept {
    return std::clamp(val, lo, hi) & ~1u;
}

std::wstring utf8_to_wide_path(std::string_view utf8) {
    if (utf8.empty() || utf8.size() > 1024u) {
        return {};
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring wide(static_cast<size_t>(needed), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()),
            wide.data(), needed) <= 0) {
        return {};
    }
    return wide;
}

struct ScopedComInit {
    bool did_init = false;
    ScopedComInit() noexcept {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        did_init = (hr == S_OK || hr == S_FALSE);
    }
    ~ScopedComInit() {
        if (did_init) {
            CoUninitialize();
        }
    }
};

template <typename Fn>
Fn load_proc(HMODULE mod, const char* name) noexcept {
    void* raw = reinterpret_cast<void*>(GetProcAddress(mod, name));
    return reinterpret_cast<Fn>(raw);
}

struct MfMediaApi {
    using FnMFStartup = HRESULT(STDAPICALLTYPE*)(ULONG, DWORD);
    using FnMFShutdown = HRESULT(STDAPICALLTYPE*)();
    using FnMFCreateAttributes = HRESULT(STDAPICALLTYPE*)(IMFAttributes**, UINT32);
    using FnMFCreateMediaType = HRESULT(STDAPICALLTYPE*)(IMFMediaType**);
    using FnMFCreateSample = HRESULT(STDAPICALLTYPE*)(IMFSample**);
    using FnMFCreateMemoryBuffer = HRESULT(STDAPICALLTYPE*)(DWORD, IMFMediaBuffer**);
    using FnMFCreateSourceReaderFromURL =
        HRESULT(STDAPICALLTYPE*)(LPCWSTR, IMFAttributes*, IMFSourceReader**);
    using FnMFCreateSinkWriterFromURL =
        HRESULT(STDAPICALLTYPE*)(LPCWSTR, IMFByteStream*, IMFAttributes*, IMFSinkWriter**);

    HMODULE mfplat = nullptr;
    HMODULE mfreadwrite = nullptr;
    FnMFStartup pMFStartup = nullptr;
    FnMFShutdown pMFShutdown = nullptr;
    FnMFCreateAttributes pMFCreateAttributes = nullptr;
    FnMFCreateMediaType pMFCreateMediaType = nullptr;
    FnMFCreateSample pMFCreateSample = nullptr;
    FnMFCreateMemoryBuffer pMFCreateMemoryBuffer = nullptr;
    FnMFCreateSourceReaderFromURL pMFCreateSourceReaderFromURL = nullptr;
    FnMFCreateSinkWriterFromURL pMFCreateSinkWriterFromURL = nullptr;

    bool load() noexcept {
        if (pMFStartup != nullptr) {
            return true;
        }
        mfplat = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        mfreadwrite = LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (mfplat == nullptr || mfreadwrite == nullptr) {
            unload();
            return false;
        }
        pMFStartup = load_proc<FnMFStartup>(mfplat, "MFStartup");
        pMFShutdown = load_proc<FnMFShutdown>(mfplat, "MFShutdown");
        pMFCreateAttributes = load_proc<FnMFCreateAttributes>(mfplat, "MFCreateAttributes");
        pMFCreateMediaType = load_proc<FnMFCreateMediaType>(mfplat, "MFCreateMediaType");
        pMFCreateSample = load_proc<FnMFCreateSample>(mfplat, "MFCreateSample");
        pMFCreateMemoryBuffer = load_proc<FnMFCreateMemoryBuffer>(mfplat, "MFCreateMemoryBuffer");
        pMFCreateSourceReaderFromURL =
            load_proc<FnMFCreateSourceReaderFromURL>(mfreadwrite, "MFCreateSourceReaderFromURL");
        pMFCreateSinkWriterFromURL =
            load_proc<FnMFCreateSinkWriterFromURL>(mfreadwrite, "MFCreateSinkWriterFromURL");
        if (pMFStartup == nullptr || pMFShutdown == nullptr || pMFCreateAttributes == nullptr ||
            pMFCreateMediaType == nullptr || pMFCreateSample == nullptr ||
            pMFCreateMemoryBuffer == nullptr || pMFCreateSourceReaderFromURL == nullptr ||
            pMFCreateSinkWriterFromURL == nullptr) {
            unload();
            return false;
        }
        return true;
    }

    void unload() noexcept {
        pMFStartup = nullptr;
        pMFShutdown = nullptr;
        pMFCreateAttributes = nullptr;
        pMFCreateMediaType = nullptr;
        pMFCreateSample = nullptr;
        pMFCreateMemoryBuffer = nullptr;
        pMFCreateSourceReaderFromURL = nullptr;
        pMFCreateSinkWriterFromURL = nullptr;
        if (mfreadwrite != nullptr) {
            FreeLibrary(mfreadwrite);
            mfreadwrite = nullptr;
        }
        if (mfplat != nullptr) {
            FreeLibrary(mfplat);
            mfplat = nullptr;
        }
    }

    ~MfMediaApi() { unload(); }
};

bool query_regular_file_size(const std::wstring& wide_path, uint64_t& out_bytes) noexcept {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(wide_path.c_str(), GetFileExInfoStandard, &fad) == FALSE) {
        return false;
    }
    if ((fad.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE)) != 0u) {
        return false;
    }
    out_bytes =
        (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | static_cast<uint64_t>(fad.nFileSizeLow);
    return out_bytes > 0ULL;
}

} // namespace

LetterboxRect compute_letterbox_fit_rect(
    uint32_t src_w,
    uint32_t src_h,
    uint32_t dst_w,
    uint32_t dst_h) noexcept {
    LetterboxRect r{0u, 0u, dst_w & ~1u, dst_h & ~1u};
    if (src_w == 0u || src_h == 0u || dst_w < 2u || dst_h < 2u) {
        return LetterboxRect{};
    }
    const uint64_t lhs = static_cast<uint64_t>(src_w) * static_cast<uint64_t>(dst_h);
    const uint64_t rhs = static_cast<uint64_t>(src_h) * static_cast<uint64_t>(dst_w);
    if (lhs < rhs) {
        // Source is narrower than destination: pillarbox horizontally (keep full height).
        uint32_t fit_w = static_cast<uint32_t>(lhs / static_cast<uint64_t>(src_h));
        fit_w = std::clamp(fit_w & ~1u, 2u, dst_w & ~1u);
        r.w = fit_w;
        r.h = dst_h & ~1u;
        r.x0 = ((dst_w - fit_w) / 2u) & ~1u;
        r.y0 = 0u;
    } else if (lhs > rhs) {
        // Source is wider than destination: letterbox vertically (keep full width).
        uint32_t fit_h = static_cast<uint32_t>(rhs / static_cast<uint64_t>(src_w));
        fit_h = std::clamp(fit_h & ~1u, 2u, dst_h & ~1u);
        r.w = dst_w & ~1u;
        r.h = fit_h;
        r.x0 = 0u;
        r.y0 = ((dst_h - fit_h) / 2u) & ~1u;
    }
    return r;
}

void convert_bgra32_to_nv12_letterbox(
    const uint8_t* bgra,
    uint32_t bgra_stride,
    uint32_t src_w,
    uint32_t src_h,
    uint8_t* dst_y,
    uint8_t* dst_uv,
    uint32_t dst_w,
    uint32_t dst_h,
    uint32_t dst_stride,
    uint8_t border_luma,
    bool flip_vertical) noexcept {
    if (bgra == nullptr || dst_y == nullptr || dst_uv == nullptr ||
        src_w == 0u || src_h == 0u || dst_w < 2u || dst_h < 2u ||
        bgra_stride < static_cast<uint64_t>(src_w) * 4u || dst_stride < dst_w) {
        return;
    }

    // Fill full NV12 canvas with crisp neutral border (Y = border_luma, U = 128, V = 128).
    for (uint32_t dy = 0u; dy < dst_h; ++dy) {
        std::memset(dst_y + static_cast<size_t>(dy) * dst_stride, border_luma, dst_w);
    }
    const uint32_t uv_h = dst_h / 2u;
    for (uint32_t cy = 0u; cy < uv_h; ++cy) {
        std::memset(dst_uv + static_cast<size_t>(cy) * dst_stride, 128u, dst_w);
    }

    const LetterboxRect fit = compute_letterbox_fit_rect(src_w, src_h, dst_w, dst_h);
    if (fit.w < 2u || fit.h < 2u || fit.x0 + fit.w > dst_w || fit.y0 + fit.h > dst_h) {
        return;
    }

    auto map_row = [src_h, flip_vertical](uint32_t y) noexcept -> uint32_t {
        return flip_vertical ? ((src_h - 1u) - y) : y;
    };

    // Straight BGRA alpha compositing over neutral border_luma so transparent-background QR PNGs
    // (RGBA 0,0,0,0 light modules + 0,0,0,255 dark modules) stay high-contrast instead of solid black.
    auto composite_over_luma = [border_luma](uint8_t c, uint8_t a) noexcept -> int {
        if (a == 255u) {
            return static_cast<int>(c);
        }
        if (a == 0u) {
            return static_cast<int>(border_luma);
        }
        return (static_cast<int>(c) * static_cast<int>(a) +
                static_cast<int>(border_luma) * (255 - static_cast<int>(a)) + 127) / 255;
    };

    for (uint32_t ly = 0u; ly < fit.h; ++ly) {
        const uint32_t sy =
            map_row(static_cast<uint32_t>((static_cast<uint64_t>(ly) * src_h) / fit.h));
        const uint8_t* src_row = bgra + static_cast<size_t>(sy) * bgra_stride;
        uint8_t* y_row = dst_y + static_cast<size_t>(fit.y0 + ly) * dst_stride + fit.x0;
        for (uint32_t lx = 0u; lx < fit.w; ++lx) {
            const uint32_t sx = static_cast<uint32_t>((static_cast<uint64_t>(lx) * src_w) / fit.w);
            const size_t px = static_cast<size_t>(sx) * 4u;
            const uint8_t a = src_row[px + 3u];
            const int b = composite_over_luma(src_row[px + 0u], a);
            const int g = composite_over_luma(src_row[px + 1u], a);
            const int r = composite_over_luma(src_row[px + 2u], a);
            y_row[lx] = clamp_u8((77 * r + 150 * g + 29 * b + 128) >> 8);
        }
    }

    const uint32_t fit_uv_h = fit.h / 2u;
    const uint32_t fit_uv_w = fit.w / 2u;
    const uint32_t dst_uv_y0 = fit.y0 / 2u;
    for (uint32_t cy = 0u; cy < fit_uv_h; ++cy) {
        const uint32_t sy0 =
            map_row(static_cast<uint32_t>((static_cast<uint64_t>(cy * 2u) * src_h) / fit.h));
        const uint32_t sy1 = map_row(std::min(
            src_h - 1u,
            static_cast<uint32_t>((static_cast<uint64_t>(cy * 2u + 1u) * src_h) / fit.h)));
        const uint8_t* r0 = bgra + static_cast<size_t>(sy0) * bgra_stride;
        const uint8_t* r1 = bgra + static_cast<size_t>(sy1) * bgra_stride;
        uint8_t* uv_row = dst_uv + static_cast<size_t>(dst_uv_y0 + cy) * dst_stride + fit.x0;
        for (uint32_t cx = 0u; cx < fit_uv_w; ++cx) {
            const uint32_t sx0 =
                static_cast<uint32_t>((static_cast<uint64_t>(cx * 2u) * src_w) / fit.w);
            const uint32_t sx1 = std::min(
                src_w - 1u,
                static_cast<uint32_t>((static_cast<uint64_t>(cx * 2u + 1u) * src_w) / fit.w));
            const size_t p00 = static_cast<size_t>(sx0) * 4u;
            const size_t p01 = static_cast<size_t>(sx1) * 4u;
            const uint8_t a00 = r0[p00 + 3u];
            const uint8_t a01 = r0[p01 + 3u];
            const uint8_t a10 = r1[p00 + 3u];
            const uint8_t a11 = r1[p01 + 3u];
            const int b = (composite_over_luma(r0[p00 + 0u], a00) +
                           composite_over_luma(r0[p01 + 0u], a01) +
                           composite_over_luma(r1[p00 + 0u], a10) +
                           composite_over_luma(r1[p01 + 0u], a11) + 2) >> 2;
            const int g = (composite_over_luma(r0[p00 + 1u], a00) +
                           composite_over_luma(r0[p01 + 1u], a01) +
                           composite_over_luma(r1[p00 + 1u], a10) +
                           composite_over_luma(r1[p01 + 1u], a11) + 2) >> 2;
            const int r = (composite_over_luma(r0[p00 + 2u], a00) +
                           composite_over_luma(r0[p01 + 2u], a01) +
                           composite_over_luma(r1[p00 + 2u], a10) +
                           composite_over_luma(r1[p01 + 2u], a11) + 2) >> 2;
            const int u = ((-43 * r - 85 * g + 128 * b + 128) >> 8) + 128;
            const int v = ((128 * r - 107 * g - 21 * b + 128) >> 8) + 128;
            uv_row[static_cast<size_t>(cx) * 2u + 0u] = clamp_u8(u);
            uv_row[static_cast<size_t>(cx) * 2u + 1u] = clamp_u8(v);
        }
    }
}

bool normalize_mf_video_format(
    bool is_nv12,
    uint32_t raw_w,
    uint32_t raw_h,
    uint32_t raw_stride,
    bool has_stride,
    NormalizedVideoFormat& out) noexcept {
    if (raw_w < 2u || raw_h < 2u || raw_w > kMaxCameraImageDim || raw_h > kMaxCameraImageDim) {
        return false;
    }
    const int64_t min_stride =
        is_nv12 ? static_cast<int64_t>(raw_w) : static_cast<int64_t>(raw_w) * 4LL;
    const int64_t max_stride = static_cast<int64_t>(kMaxCameraImageDim) * 16LL;

    int32_t stride = 0;
    if (has_stride && raw_stride != 0u) {
        stride = static_cast<int32_t>(raw_stride);
    } else {
        stride = static_cast<int32_t>(min_stride);
    }

    if (is_nv12 && stride < 0) {
        return false;
    }
    const int64_t abs_stride =
        (stride < 0) ? -static_cast<int64_t>(stride) : static_cast<int64_t>(stride);
    if (abs_stride < min_stride || abs_stride > max_stride) {
        return false;
    }

    out.width = raw_w;
    out.height = raw_h;
    out.stride = stride;
    return true;
}

struct ImageCameraCaptureSession::Impl {
    std::vector<uint8_t> nv12;
    uint32_t width = 0u;
    uint32_t height = 0u;
    bool open = false;
};

ImageCameraCaptureSession::ImageCameraCaptureSession() : impl_(std::make_unique<Impl>()) {}
ImageCameraCaptureSession::~ImageCameraCaptureSession() { close(); }

bool ImageCameraCaptureSession::open(std::string_view utf8_path, uint32_t dst_w, uint32_t dst_h) noexcept {
    close();
    try {
        const std::wstring wide_path = utf8_to_wide_path(utf8_path);
        uint64_t file_bytes = 0ULL;
        if (wide_path.empty() || !query_regular_file_size(wide_path, file_bytes) ||
            file_bytes > kMaxCameraImageBytes) {
            return false;
        }

        const uint32_t out_w = clamp_even_dim(dst_w, 160u, QIV_CAMERA_MAX_WIDTH);
        const uint32_t out_h = clamp_even_dim(dst_h, 120u, QIV_CAMERA_MAX_HEIGHT);
        const size_t nv12_bytes = static_cast<size_t>(out_w) * static_cast<size_t>(out_h) * 3u / 2u;
        if (nv12_bytes > QIV_CAMERA_SLOT_SIZE) {
            return false;
        }

        ScopedComInit com_guard;
        ComPtr<IWICImagingFactory> factory;
        if (FAILED(CoCreateInstance(
                CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) {
            return false;
        }

        ComPtr<IWICBitmapDecoder> decoder;
        if (FAILED(factory->CreateDecoderFromFilename(
                wide_path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder))) {
            return false;
        }

        ComPtr<IWICBitmapFrameDecode> frame;
        if (FAILED(decoder->GetFrame(0u, &frame))) {
            return false;
        }

        UINT src_w = 0u;
        UINT src_h = 0u;
        if (FAILED(frame->GetSize(&src_w, &src_h)) ||
            src_w == 0u || src_h == 0u ||
            src_w > kMaxCameraImageDim || src_h > kMaxCameraImageDim) {
            return false;
        }

        ComPtr<IWICFormatConverter> converter;
        if (FAILED(factory->CreateFormatConverter(&converter)) ||
            FAILED(converter->Initialize(
                frame.Get(), GUID_WICPixelFormat32bppBGRA,
                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
            return false;
        }

        const uint64_t stride64 = static_cast<uint64_t>(src_w) * 4ULL;
        const uint64_t total64 = stride64 * static_cast<uint64_t>(src_h);
        if (stride64 > static_cast<uint64_t>(std::numeric_limits<UINT>::max()) ||
            total64 > (256ULL * 1024ULL * 1024ULL)) {
            return false;
        }
        std::vector<uint8_t> bgra(static_cast<size_t>(total64), 0u);
        if (FAILED(converter->CopyPixels(
                nullptr, static_cast<UINT>(stride64), static_cast<UINT>(total64), bgra.data()))) {
            return false;
        }

        impl_->nv12.assign(nv12_bytes, 0u);
        uint8_t* dst_y = impl_->nv12.data();
        uint8_t* dst_uv = dst_y + static_cast<size_t>(out_w) * static_cast<size_t>(out_h);
        convert_bgra32_to_nv12_letterbox(
            bgra.data(), static_cast<uint32_t>(stride64), src_w, src_h,
            dst_y, dst_uv, out_w, out_h, out_w, 240u, false);
        impl_->width = out_w;
        impl_->height = out_h;
        impl_->open = true;
        return true;
    } catch (...) {
        close();
        return false;
    }
}

void ImageCameraCaptureSession::close() noexcept {
    if (impl_) {
        impl_->nv12.clear();
        impl_->width = 0u;
        impl_->height = 0u;
        impl_->open = false;
    }
}

bool ImageCameraCaptureSession::is_open() const noexcept {
    return impl_ && impl_->open;
}

bool ImageCameraCaptureSession::copy_frame_nv12(
    uint8_t* dst_nv12,
    size_t dst_bytes,
    uint32_t& out_w,
    uint32_t& out_h) const noexcept {
    if (!is_open() || dst_nv12 == nullptr || dst_bytes < impl_->nv12.size()) {
        return false;
    }
    std::memcpy(dst_nv12, impl_->nv12.data(), impl_->nv12.size());
    out_w = impl_->width;
    out_h = impl_->height;
    return true;
}

struct VideoCameraCaptureSession::Impl {
    MfMediaApi mf;
    bool mf_started = false;
    ComPtr<IMFSourceReader> reader;
    uint32_t src_w = 0u;
    uint32_t src_h = 0u;
    int32_t src_stride = 0;
    bool is_nv12 = false;
    uint32_t dst_w = 640u;
    uint32_t dst_h = 480u;
    uint32_t default_frame_ms = 33u;
    int64_t last_ts_hns = -1;
};

VideoCameraCaptureSession::VideoCameraCaptureSession() : impl_(std::make_unique<Impl>()) {}
VideoCameraCaptureSession::~VideoCameraCaptureSession() { close(); }

bool VideoCameraCaptureSession::open(std::string_view utf8_path, uint32_t dst_w, uint32_t dst_h) noexcept {
    close();
    try {
        const std::wstring wide_path = utf8_to_wide_path(utf8_path);
        uint64_t file_bytes = 0ULL;
        if (wide_path.empty() || !query_regular_file_size(wide_path, file_bytes) ||
            file_bytes > kMaxCameraVideoBytes) {
            return false;
        }
        if (!impl_->mf.load()) {
            return false;
        }
        if (FAILED(impl_->mf.pMFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
            return false;
        }
        impl_->mf_started = true;

        ComPtr<IMFAttributes> attrs;
        if (SUCCEEDED(impl_->mf.pMFCreateAttributes(&attrs, 2u))) {
            (void)attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
            (void)attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        }

        if (FAILED(impl_->mf.pMFCreateSourceReaderFromURL(wide_path.c_str(), attrs.Get(), &impl_->reader)) ||
            !impl_->reader) {
            close();
            return false;
        }

        (void)impl_->reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        if (FAILED(impl_->reader->SetStreamSelection(
                static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE))) {
            close();
            return false;
        }

        // Prefer hardware-friendly NV12; fall back cleanly to RGB32.
        bool configured = false;
        for (int attempt = 0; attempt < 2; ++attempt) {
            ComPtr<IMFMediaType> out_type;
            if (FAILED(impl_->mf.pMFCreateMediaType(&out_type))) {
                break;
            }
            (void)out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            (void)out_type->SetGUID(
                MF_MT_SUBTYPE, (attempt == 0) ? MFVideoFormat_NV12 : MFVideoFormat_RGB32);
            if (SUCCEEDED(impl_->reader->SetCurrentMediaType(
                    static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, out_type.Get()))) {
                impl_->is_nv12 = (attempt == 0);
                configured = true;
                break;
            }
        }
        if (!configured) {
            close();
            return false;
        }

        ComPtr<IMFMediaType> actual_type;
        if (FAILED(impl_->reader->GetCurrentMediaType(
                static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &actual_type)) ||
            !actual_type) {
            close();
            return false;
        }

        UINT32 w = 0u, h = 0u;
        if (FAILED(MFGetAttributeSize(actual_type.Get(), MF_MT_FRAME_SIZE, &w, &h))) {
            close();
            return false;
        }
        UINT32 raw_stride = 0u;
        const bool has_stride = SUCCEEDED(actual_type->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw_stride));
        NormalizedVideoFormat norm{};
        if (!normalize_mf_video_format(impl_->is_nv12, w, h, raw_stride, has_stride, norm)) {
            close();
            return false;
        }
        impl_->src_w = norm.width;
        impl_->src_h = norm.height;
        impl_->src_stride = norm.stride;

        UINT32 fps_num = 30u, fps_den = 1u;
        if (SUCCEEDED(MFGetAttributeRatio(actual_type.Get(), MF_MT_FRAME_RATE, &fps_num, &fps_den)) &&
            fps_num > 0u && fps_den > 0u) {
            const double fps = std::clamp(
                static_cast<double>(fps_num) / static_cast<double>(fps_den), 5.0, 60.0);
            impl_->default_frame_ms = std::clamp(static_cast<uint32_t>(std::lround(1000.0 / fps)), 16u, 200u);
        } else {
            impl_->default_frame_ms = 33u;
        }

        impl_->dst_w = clamp_even_dim(dst_w, 160u, QIV_CAMERA_MAX_WIDTH);
        impl_->dst_h = clamp_even_dim(dst_h, 120u, QIV_CAMERA_MAX_HEIGHT);
        impl_->last_ts_hns = -1;
        return true;
    } catch (...) {
        close();
        return false;
    }
}

void VideoCameraCaptureSession::close() noexcept {
    if (!impl_) {
        return;
    }
    impl_->reader.Reset();
    if (impl_->mf_started && impl_->mf.pMFShutdown != nullptr) {
        (void)impl_->mf.pMFShutdown();
        impl_->mf_started = false;
    }
    impl_->src_w = 0u;
    impl_->src_h = 0u;
    impl_->src_stride = 0;
    impl_->is_nv12 = false;
    impl_->last_ts_hns = -1;
}

bool VideoCameraCaptureSession::is_open() const noexcept {
    return impl_ && impl_->reader != nullptr;
}

bool VideoCameraCaptureSession::read_next_frame_nv12(
    uint8_t* dst_nv12,
    size_t dst_bytes,
    uint32_t& out_w,
    uint32_t& out_h,
    uint32_t& out_frame_ms,
    bool& fatal_error) noexcept {
    fatal_error = false;
    if (!is_open() || dst_nv12 == nullptr) {
        fatal_error = true;
        return false;
    }
    const uint32_t dw = impl_->dst_w;
    const uint32_t dh = impl_->dst_h;
    const size_t needed = static_cast<size_t>(dw) * static_cast<size_t>(dh) * 3u / 2u;
    if (dst_bytes < needed) {
        fatal_error = true;
        return false;
    }

    bool rewound_once = false;
    for (int step = 0; step < 8; ++step) {
        DWORD stream_idx = 0u;
        DWORD flags = 0u;
        LONGLONG ts_hns = 0;
        ComPtr<IMFSample> sample;
        const HRESULT hr = impl_->reader->ReadSample(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
            0u, &stream_idx, &flags, &ts_hns, &sample);
        if (FAILED(hr)) {
            fatal_error = true;
            return false;
        }
        if ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) != 0u) {
            ComPtr<IMFMediaType> mt;
            UINT32 w = 0u, h = 0u;
            if (FAILED(impl_->reader->GetCurrentMediaType(
                    static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &mt)) ||
                !mt ||
                FAILED(MFGetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, &w, &h))) {
                fatal_error = true;
                return false;
            }
            GUID subtype{};
            if (SUCCEEDED(mt->GetGUID(MF_MT_SUBTYPE, &subtype))) {
                if (subtype == MFVideoFormat_NV12) {
                    impl_->is_nv12 = true;
                } else if (subtype == MFVideoFormat_RGB32) {
                    impl_->is_nv12 = false;
                } else {
                    fatal_error = true;
                    return false;
                }
            }
            UINT32 raw_stride = 0u;
            const bool has_stride = SUCCEEDED(mt->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw_stride));
            NormalizedVideoFormat norm{};
            if (!normalize_mf_video_format(impl_->is_nv12, w, h, raw_stride, has_stride, norm)) {
                fatal_error = true;
                return false;
            }
            impl_->src_w = norm.width;
            impl_->src_h = norm.height;
            impl_->src_stride = norm.stride;
        }
        if ((flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0u) {
            if (rewound_once) {
                fatal_error = true;
                return false;
            }
            rewound_once = true;
            PROPVARIANT pos{};
            pos.vt = VT_I8;
            pos.hVal.QuadPart = 0;
            if (FAILED(impl_->reader->SetCurrentPosition(GUID_NULL, pos))) {
                fatal_error = true;
                return false;
            }
            impl_->last_ts_hns = -1;
            continue;
        }
        if (!sample) {
            continue;
        }

        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) {
            continue;
        }

        BYTE* data = nullptr;
        DWORD max_len = 0u;
        DWORD cur_len = 0u;
        if (FAILED(buf->Lock(&data, &max_len, &cur_len)) || data == nullptr) {
            continue;
        }

        uint8_t* dst_y = dst_nv12;
        uint8_t* dst_uv = dst_nv12 + static_cast<size_t>(dw) * static_cast<size_t>(dh);
        bool ok = false;
        const bool bottom_up = (impl_->src_stride < 0);
        const uint32_t abs_stride = static_cast<uint32_t>(
            bottom_up ? -static_cast<int64_t>(impl_->src_stride) : static_cast<int64_t>(impl_->src_stride));

        if (impl_->is_nv12) {
            if (bottom_up) {
                (void)buf->Unlock();
                fatal_error = true;
                return false;
            }
            const size_t y_bytes = static_cast<size_t>(abs_stride) * static_cast<size_t>(impl_->src_h);
            const size_t uv_bytes = static_cast<size_t>(abs_stride) * (static_cast<size_t>(impl_->src_h) / 2u);
            if (abs_stride >= impl_->src_w && cur_len >= (y_bytes + uv_bytes)) {
                scale_nv12_to_nv12(
                    data, data + y_bytes, abs_stride, impl_->src_w, impl_->src_h,
                    dst_y, dst_uv, dw, dh, dw);
                ok = true;
            }
        } else {
            const size_t rgb_bytes = static_cast<size_t>(abs_stride) * static_cast<size_t>(impl_->src_h);
            if (abs_stride >= impl_->src_w * 4u && cur_len >= rgb_bytes) {
                convert_bgra32_to_nv12_letterbox(
                    data, abs_stride, impl_->src_w, impl_->src_h,
                    dst_y, dst_uv, dw, dh, dw, 16u, bottom_up);
                ok = true;
            }
        }
        (void)buf->Unlock();

        if (ok) {
            out_w = dw;
            out_h = dh;
            uint32_t pace_ms = impl_->default_frame_ms;
            if (impl_->last_ts_hns >= 0 && ts_hns > impl_->last_ts_hns) {
                const int64_t delta_ms = (ts_hns - impl_->last_ts_hns) / 10000;
                if (delta_ms >= 16 && delta_ms <= 200) {
                    pace_ms = static_cast<uint32_t>(delta_ms);
                }
            }
            impl_->last_ts_hns = ts_hns;
            out_frame_ms = pace_ms;
            return true;
        }
    }
    return false;
}

bool write_bgra32_png_for_test(
    std::string_view utf8_path,
    std::span<const uint8_t> bgra,
    uint32_t width,
    uint32_t height) noexcept {
    try {
        const std::wstring wide_path = utf8_to_wide_path(utf8_path);
        const uint64_t stride64 = static_cast<uint64_t>(width) * 4ULL;
        const uint64_t bytes64 = stride64 * static_cast<uint64_t>(height);
        if (wide_path.empty() || width == 0u || height == 0u ||
            width > kMaxCameraImageDim || height > kMaxCameraImageDim ||
            bgra.size() < bytes64) {
            return false;
        }

        ScopedComInit com_guard;
        ComPtr<IWICImagingFactory> factory;
        if (FAILED(CoCreateInstance(
                CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) {
            return false;
        }
        ComPtr<IWICStream> stream;
        if (FAILED(factory->CreateStream(&stream)) ||
            FAILED(stream->InitializeFromFilename(wide_path.c_str(), GENERIC_WRITE))) {
            return false;
        }
        ComPtr<IWICBitmapEncoder> encoder;
        if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
            FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))) {
            return false;
        }
        ComPtr<IWICBitmapFrameEncode> frame;
        if (FAILED(encoder->CreateNewFrame(&frame, nullptr)) ||
            FAILED(frame->Initialize(nullptr)) ||
            FAILED(frame->SetSize(width, height))) {
            return false;
        }
        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
        if (FAILED(frame->SetPixelFormat(&fmt)) ||
            FAILED(frame->WritePixels(
                height, static_cast<UINT>(stride64), static_cast<UINT>(bytes64),
                const_cast<BYTE*>(bgra.data()))) ||
            FAILED(frame->Commit()) ||
            FAILED(encoder->Commit())) {
            return false;
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool write_test_h264_mp4_for_test(
    std::string_view utf8_path,
    uint32_t width,
    uint32_t height,
    uint32_t frame_count) noexcept {
    try {
        const std::wstring wide_path = utf8_to_wide_path(utf8_path);
        if (wide_path.empty() || width < 64u || height < 64u ||
            (width & 1u) != 0u || (height & 1u) != 0u ||
            width > 1280u || height > 720u || frame_count == 0u || frame_count > 120u) {
            return false;
        }

        ScopedComInit com_guard;
        MfMediaApi mf;
        if (!mf.load() || FAILED(mf.pMFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
            return false;
        }
        struct MfGuard {
            MfMediaApi* api = nullptr;
            ~MfGuard() {
                if (api && api->pMFShutdown) {
                    (void)api->pMFShutdown();
                }
            }
        } mf_guard{&mf};

        ComPtr<IMFSinkWriter> writer;
        if (FAILED(mf.pMFCreateSinkWriterFromURL(wide_path.c_str(), nullptr, nullptr, &writer)) || !writer) {
            return false;
        }

        ComPtr<IMFMediaType> out_type;
        if (FAILED(mf.pMFCreateMediaType(&out_type))) {
            return false;
        }
        (void)out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        (void)out_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        (void)out_type->SetUINT32(MF_MT_AVG_BITRATE, 800000u);
        (void)out_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        (void)MFSetAttributeSize(out_type.Get(), MF_MT_FRAME_SIZE, width, height);
        (void)MFSetAttributeRatio(out_type.Get(), MF_MT_FRAME_RATE, 30u, 1u);
        (void)MFSetAttributeRatio(out_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1u, 1u);

        DWORD stream_idx = 0u;
        if (FAILED(writer->AddStream(out_type.Get(), &stream_idx))) {
            return false;
        }

        ComPtr<IMFMediaType> in_type;
        if (FAILED(mf.pMFCreateMediaType(&in_type))) {
            return false;
        }
        (void)in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        (void)in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        (void)in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        (void)in_type->SetUINT32(MF_MT_DEFAULT_STRIDE, width);
        (void)MFSetAttributeSize(in_type.Get(), MF_MT_FRAME_SIZE, width, height);
        (void)MFSetAttributeRatio(in_type.Get(), MF_MT_FRAME_RATE, 30u, 1u);
        (void)MFSetAttributeRatio(in_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1u, 1u);

        if (FAILED(writer->SetInputMediaType(stream_idx, in_type.Get(), nullptr)) ||
            FAILED(writer->BeginWriting())) {
            return false;
        }

        const DWORD frame_bytes = static_cast<DWORD>(static_cast<size_t>(width) * height * 3u / 2u);
        constexpr LONGLONG kFrameDurHns = 333333; // 30 fps
        for (uint32_t i = 0u; i < frame_count; ++i) {
            ComPtr<IMFMediaBuffer> buf;
            ComPtr<IMFSample> sample;
            if (FAILED(mf.pMFCreateMemoryBuffer(frame_bytes, &buf)) ||
                FAILED(mf.pMFCreateSample(&sample))) {
                return false;
            }
            BYTE* ptr = nullptr;
            if (FAILED(buf->Lock(&ptr, nullptr, nullptr)) || ptr == nullptr) {
                return false;
            }
            const uint8_t luma = static_cast<uint8_t>(140u + ((i * 8u) % 80u));
            std::memset(ptr, luma, static_cast<size_t>(width) * height);
            uint8_t* uv = ptr + static_cast<size_t>(width) * height;
            const size_t uv_len = static_cast<size_t>(width) * (height / 2u);
            for (size_t k = 0u; k < uv_len; k += 2u) {
                uv[k] = 175u;
                uv[k + 1u] = 75u;
            }
            (void)buf->Unlock();
            (void)buf->SetCurrentLength(frame_bytes);
            (void)sample->AddBuffer(buf.Get());
            (void)sample->SetSampleTime(static_cast<LONGLONG>(i) * kFrameDurHns);
            (void)sample->SetSampleDuration(kFrameDurHns);
            if (FAILED(writer->WriteSample(stream_idx, sample.Get()))) {
                return false;
            }
        }
        return SUCCEEDED(writer->Finalize());
    } catch (...) {
        return false;
    }
}

} // namespace qiv::devices
