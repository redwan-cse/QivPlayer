// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <Windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace qiv::shell {

// Bounded WIC-backed D3D11 SRV cache for Device Manager instance thumbnails (<instance_dir>/thumb.png).
// Hot-reloads automatically when a thumbnail file's size or mtime changes and rejects corrupt/oversized files.
class ThumbnailCache {
public:
    static constexpr size_t kMaxEntries = 64u;
    static constexpr uint64_t kMaxThumbnailFileBytes = 4ULL * 1024ULL * 1024ULL;
    static constexpr uint32_t kMaxDecodedDimension = 1024u;

    struct Entry {
        ID3D11ShaderResourceView* srv = nullptr;
        uint32_t width = 0u;
        uint32_t height = 0u;
    };

    ThumbnailCache() = default;
    ~ThumbnailCache() = default;

    ThumbnailCache(const ThumbnailCache&) = delete;
    ThumbnailCache& operator=(const ThumbnailCache&) = delete;

    [[nodiscard]] std::optional<Entry> get_or_load(
        ID3D11Device* device,
        std::string_view instance_id,
        const std::filesystem::path& png_path);

    void evict(std::string_view instance_id) noexcept;
    void flush_deferred() noexcept;
    void clear() noexcept;
    [[nodiscard]] size_t size() const noexcept { return entries_.size(); }
    [[nodiscard]] size_t deferred_release_count() const noexcept { return deferred_releases_.size(); }

private:
    struct CachedTexture {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        uint32_t width = 0u;
        uint32_t height = 0u;
        std::filesystem::file_time_type last_write_time{};
        uint64_t file_size = 0u;
        uint64_t last_used = 0u;
    };

    uint64_t use_counter_ = 0u;
    std::unordered_map<std::string, CachedTexture> entries_;
    std::vector<CachedTexture> deferred_releases_;
};

} // namespace qiv::shell
