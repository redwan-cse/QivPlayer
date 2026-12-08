// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#if __has_include("qiv_gralloc_handle.h")
#include "qiv_gralloc_handle.h"
#else
#include "hardware/qiv/gralloc/qiv_gralloc_handle.h"
#endif
#include "vk_qiv_opcodes.h"
#include "vk_qiv_wire.hpp"

#include <cstdint>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace qiv::vk {

struct QivVkDeviceCaps {
    uint32_t api_version = (1u << 22) | (3u << 12) | 0u; // VK_API_VERSION_1_3
    uint32_t driver_version = 0x00050000u;
    // Until full Vulkan 1.3 command-buffer + YCbCr rendering forwarding is implemented,
    // report the standard software/virtual ICD pair (0x1AE0 / 0xC0DE, crbug.com/1479335)
    // so Chromium/WebView's CheckVulkanCompatibilities rejects partial Vulkan before
    // locking GrContextType::kVulkan and cleanly uses hardware-accelerated GLES 3.0
    // over ANGLE D3D11 with zero command-line flags.
    uint32_t vendor_id = 0x1AE0u;
    uint32_t device_id = 0xC0DEu;
    bool supports_etc2 = true;
    bool supports_astc_ldr = true;
    bool supports_timeline_semaphore = true;
    bool supports_android_native_buffer = true;
};

[[nodiscard]] constexpr QivVkDeviceCaps default_qiv_vk_caps() noexcept {
    return QivVkDeviceCaps{};
}

[[nodiscard]] inline std::optional<uint32_t> resolve_gralloc_host_handle(
    const QivGrallocHandle* handle) noexcept {
    if (!qiv_gralloc_handle_is_valid(handle) || handle->host_handle == 0u) {
        return std::nullopt;
    }
    return handle->host_handle;
}

[[nodiscard]] inline QivVkPacketHeader build_vk_wire_header(
    uint32_t opcode,
    uint32_t packet_len,
    uint64_t sync_id = 0ULL) noexcept {
    QivVkPacketHeader hdr{};
    hdr.opcode = opcode;
    hdr.packet_len = packet_len;
    hdr.sync_id = sync_id;
    return hdr;
}

struct TrackedVkImage {
    uint64_t image_id = 0ULL;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t host_color_buffer = 0u;
    uint32_t vk_format = 0u;
};

// Thread-safe handle tracker for guest Android Vulkan 1.3 ICD (vulkan.qiv.so).
class QivVkResourceTracker {
public:
    static constexpr size_t kMaxTrackedImages = 4096u;

    [[nodiscard]] uint64_t register_image(
        uint32_t width,
        uint32_t height,
        uint32_t host_color_buffer,
        uint32_t vk_format = 37u /* VK_FORMAT_R8G8B8A8_UNORM */) {
        if (width == 0u || height == 0u) {
            return 0ULL;
        }
        std::lock_guard lock(mu_);
        if (images_.size() >= kMaxTrackedImages) {
            return 0ULL;
        }
        const uint64_t id = next_id_++;
        images_.emplace(id, TrackedVkImage{
            .image_id = id,
            .width = width,
            .height = height,
            .host_color_buffer = host_color_buffer,
            .vk_format = vk_format,
        });
        return id;
    }

    [[nodiscard]] std::optional<TrackedVkImage> find_image(uint64_t image_id) const {
        std::lock_guard lock(mu_);
        auto it = images_.find(image_id);
        if (it == images_.end()) {
            return std::nullopt;
        }
        return it->second;
    }

    [[nodiscard]] bool destroy_image(uint64_t image_id) {
        std::lock_guard lock(mu_);
        return images_.erase(image_id) > 0u;
    }

    [[nodiscard]] size_t live_image_count() const noexcept {
        std::lock_guard lock(mu_);
        return images_.size();
    }

    void reset() noexcept {
        std::lock_guard lock(mu_);
        images_.clear();
    }

private:
    mutable std::mutex mu_;
    uint64_t next_id_ = 1ULL;
    std::unordered_map<uint64_t, TrackedVkImage> images_;
};

} // namespace qiv::vk
