// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "shell/thumbnail_cache.hpp"

#include <objbase.h>
#include <wincodec.h>

#include <vector>

namespace qiv::shell {

namespace {

struct ThumbComGuard {
    bool should_uninit = false;
    ThumbComGuard() noexcept {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        should_uninit = (hr == S_OK || hr == S_FALSE);
    }
    ~ThumbComGuard() {
        if (should_uninit) {
            CoUninitialize();
        }
    }
};

struct DecodedRgba {
    uint32_t width = 0u;
    uint32_t height = 0u;
    std::vector<uint8_t> pixels;
};

std::optional<DecodedRgba> decode_png_to_rgba(const std::filesystem::path& png_path) {
    ThumbComGuard com_guard;
    Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(
            CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) ||
        !factory) {
        return std::nullopt;
    }

    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromFilename(
            png_path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder)) ||
        !decoder) {
        return std::nullopt;
    }

    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0u, &frame)) || !frame) {
        return std::nullopt;
    }

    UINT w = 0u;
    UINT h = 0u;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0u || h == 0u ||
        w > ThumbnailCache::kMaxDecodedDimension || h > ThumbnailCache::kMaxDecodedDimension) {
        return std::nullopt;
    }

    Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
    if (FAILED(factory->CreateFormatConverter(&conv)) || !conv) {
        return std::nullopt;
    }
    if (FAILED(conv->Initialize(
            frame.Get(),
            GUID_WICPixelFormat32bppRGBA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeCustom))) {
        return std::nullopt;
    }

    DecodedRgba out{};
    out.width = w;
    out.height = h;
    const UINT stride = w * 4u;
    out.pixels.resize(static_cast<size_t>(stride) * static_cast<size_t>(h));
    if (FAILED(conv->CopyPixels(
            nullptr, stride, static_cast<UINT>(out.pixels.size()), out.pixels.data()))) {
        return std::nullopt;
    }
    return out;
}

} // namespace

std::optional<ThumbnailCache::Entry> ThumbnailCache::get_or_load(
    ID3D11Device* device,
    std::string_view instance_id,
    const std::filesystem::path& png_path) {
    if (device == nullptr || instance_id.empty() || png_path.empty()) {
        return std::nullopt;
    }

    std::error_code ec;
    if (!std::filesystem::is_regular_file(png_path, ec) || ec) {
        evict(instance_id);
        return std::nullopt;
    }
    const uint64_t fsize = std::filesystem::file_size(png_path, ec);
    if (ec || fsize == 0u || fsize > kMaxThumbnailFileBytes) {
        evict(instance_id);
        return std::nullopt;
    }
    const auto mtime = std::filesystem::last_write_time(png_path, ec);
    if (ec) {
        evict(instance_id);
        return std::nullopt;
    }

    const std::string key(instance_id);
    if (const auto it = entries_.find(key); it != entries_.end()) {
        if (it->second.file_size == fsize && it->second.last_write_time == mtime &&
            it->second.srv != nullptr) {
            return Entry{it->second.srv.Get(), it->second.width, it->second.height};
        }
    }

    auto decoded = decode_png_to_rgba(png_path);
    if (!decoded.has_value()) {
        entries_.erase(key);
        return std::nullopt;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = decoded->width;
    td.Height = decoded->height;
    td.MipLevels = 1u;
    td.ArraySize = 1u;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1u;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = decoded->pixels.data();
    init.SysMemPitch = decoded->width * 4u;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    if (FAILED(device->CreateTexture2D(&td, &init, &tex)) || !tex) {
        return std::nullopt;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = td.Format;
    srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvd.Texture2D.MipLevels = 1u;

    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    if (FAILED(device->CreateShaderResourceView(tex.Get(), &srvd, &srv)) || !srv) {
        return std::nullopt;
    }

    if (entries_.size() >= kMaxEntries && !entries_.contains(key)) {
        entries_.erase(entries_.begin());
    }

    CachedTexture item{};
    item.texture = std::move(tex);
    item.srv = std::move(srv);
    item.width = decoded->width;
    item.height = decoded->height;
    item.last_write_time = mtime;
    item.file_size = fsize;

    Entry result{item.srv.Get(), item.width, item.height};
    entries_.insert_or_assign(key, std::move(item));
    return result;
}

void ThumbnailCache::evict(std::string_view instance_id) noexcept {
    if (instance_id.empty()) {
        return;
    }
    const auto it = entries_.find(std::string(instance_id));
    if (it != entries_.end()) {
        entries_.erase(it);
    }
}

void ThumbnailCache::clear() noexcept {
    entries_.clear();
}

} // namespace qiv::shell
