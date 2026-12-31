// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "camera_media_test_helpers.hpp"

#include "devices/media_camera_capture.hpp"

#include <Windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <cstring>
#include <string>

namespace qiv::tests {

namespace {

using Microsoft::WRL::ComPtr;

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

struct MfWriterApi {
    using FnMFStartup = HRESULT(STDAPICALLTYPE*)(ULONG, DWORD);
    using FnMFShutdown = HRESULT(STDAPICALLTYPE*)();
    using FnMFCreateMediaType = HRESULT(STDAPICALLTYPE*)(IMFMediaType**);
    using FnMFCreateSample = HRESULT(STDAPICALLTYPE*)(IMFSample**);
    using FnMFCreateMemoryBuffer = HRESULT(STDAPICALLTYPE*)(DWORD, IMFMediaBuffer**);
    using FnMFCreateSinkWriterFromURL =
        HRESULT(STDAPICALLTYPE*)(LPCWSTR, IMFByteStream*, IMFAttributes*, IMFSinkWriter**);

    HMODULE mfplat = nullptr;
    HMODULE mfreadwrite = nullptr;
    FnMFStartup pMFStartup = nullptr;
    FnMFShutdown pMFShutdown = nullptr;
    FnMFCreateMediaType pMFCreateMediaType = nullptr;
    FnMFCreateSample pMFCreateSample = nullptr;
    FnMFCreateMemoryBuffer pMFCreateMemoryBuffer = nullptr;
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
        pMFCreateMediaType = load_proc<FnMFCreateMediaType>(mfplat, "MFCreateMediaType");
        pMFCreateSample = load_proc<FnMFCreateSample>(mfplat, "MFCreateSample");
        pMFCreateMemoryBuffer = load_proc<FnMFCreateMemoryBuffer>(mfplat, "MFCreateMemoryBuffer");
        pMFCreateSinkWriterFromURL =
            load_proc<FnMFCreateSinkWriterFromURL>(mfreadwrite, "MFCreateSinkWriterFromURL");
        if (pMFStartup == nullptr || pMFShutdown == nullptr || pMFCreateMediaType == nullptr ||
            pMFCreateSample == nullptr || pMFCreateMemoryBuffer == nullptr ||
            pMFCreateSinkWriterFromURL == nullptr) {
            unload();
            return false;
        }
        return true;
    }

    void unload() noexcept {
        pMFStartup = nullptr;
        pMFShutdown = nullptr;
        pMFCreateMediaType = nullptr;
        pMFCreateSample = nullptr;
        pMFCreateMemoryBuffer = nullptr;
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

    ~MfWriterApi() { unload(); }
};

} // namespace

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
            width > qiv::devices::kMaxCameraImageDim || height > qiv::devices::kMaxCameraImageDim ||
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
        MfWriterApi mf;
        if (!mf.load() || FAILED(mf.pMFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
            return false;
        }
        struct MfGuard {
            MfWriterApi* api = nullptr;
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

} // namespace qiv::tests
