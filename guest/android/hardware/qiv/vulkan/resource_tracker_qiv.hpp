// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#if __has_include("qiv_gralloc_handle.h")
#include "qiv_gralloc_handle.h"
#else
#include "hardware/qiv/gralloc/qiv_gralloc_handle.h"
#endif
#include <qiv/gfx/vk_wire_codec.hpp>
#include "vk_qiv_opcodes.h"
#include "vk_qiv_wire.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace qiv::vk {

struct QivVkDeviceCaps {
    uint32_t api_version = (1u << 22) | (3u << 12) | 0u; // VK_API_VERSION_1_3
    uint32_t driver_version = 0x00050000u;
    // Report the standard virtual ICD pair (0x1AE0 / 0xC0DE) when no hardware GPU identity override
    // is configured.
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

struct QivVkExtensionDesc {
    const char* name = "";
    uint32_t spec_version = 1u;
};

[[nodiscard]] constexpr bool has_usable_host_vulkan(const QivVkHostCapsPayload& caps) noexcept {
    constexpr uint32_t kVkApi11 = (1u << 22) | (1u << 12);
    return caps.struct_version == qiv::gfx::kQivVkHostCapsVersion &&
           caps.api_version >= kVkApi11;
}

// Builds the strict subset of Vulkan device extensions backed by both vulkan.qiv.so and
// the queried host VulkanBackend capabilities. Android's libvulkan loader exposes
// VK_KHR_swapchain on top of VK_ANDROID_native_buffer, and AHB/YCbCr are explicitly omitted
// until full interop + conversion support is wired.
[[nodiscard]] inline std::vector<QivVkExtensionDesc> build_honest_device_extensions(
    const QivVkHostCapsPayload& caps) {
    std::vector<QivVkExtensionDesc> exts;
    exts.reserve(24u);

    exts.push_back({"VK_ANDROID_native_buffer", 11u});
    exts.push_back({"VK_KHR_driver_properties", 1u});
    exts.push_back({"VK_EXT_private_data", 1u});

    const uint64_t ext = caps.ext_bits;
    if ((ext & qiv::gfx::kVkExtTimelineSemaphore) != 0ULL) {
        exts.push_back({"VK_KHR_timeline_semaphore", 2u});
    }
    if ((ext & qiv::gfx::kVkExtSynchronization2) != 0ULL) {
        exts.push_back({"VK_KHR_synchronization2", 1u});
    }
    if ((ext & qiv::gfx::kVkExtDynamicRendering) != 0ULL) {
        exts.push_back({"VK_KHR_dynamic_rendering", 1u});
    }
    if ((ext & qiv::gfx::kVkExtCreateRenderpass2) != 0ULL) {
        exts.push_back({"VK_KHR_create_renderpass2", 1u});
        exts.push_back({"VK_KHR_depth_stencil_resolve", 1u});
    }
    if ((ext & qiv::gfx::kVkExtCopyCommands2) != 0ULL) {
        exts.push_back({"VK_KHR_copy_commands2", 1u});
    }
    if ((ext & qiv::gfx::kVkExtDescriptorUpdateTemplate) != 0ULL) {
        exts.push_back({"VK_KHR_descriptor_update_template", 1u});
    }
    if ((ext & qiv::gfx::kVkExtBindMemory2) != 0ULL) {
        exts.push_back({"VK_KHR_bind_memory2", 1u});
    }
    if ((ext & qiv::gfx::kVkExtGetMemoryRequirements2) != 0ULL) {
        exts.push_back({"VK_KHR_get_memory_requirements2", 1u});
    }
    if ((ext & qiv::gfx::kVkExtDedicatedAllocation) != 0ULL) {
        exts.push_back({"VK_KHR_dedicated_allocation", 3u});
    }
    if ((ext & qiv::gfx::kVkExtImagelessFramebuffer) != 0ULL) {
        exts.push_back({"VK_KHR_imageless_framebuffer", 1u});
    }
    if ((ext & qiv::gfx::kVkExtMaintenance1) != 0ULL) {
        exts.push_back({"VK_KHR_maintenance1", 2u});
    }
    if ((ext & qiv::gfx::kVkExtMaintenance2) != 0ULL) {
        exts.push_back({"VK_KHR_maintenance2", 1u});
    }
    if ((ext & qiv::gfx::kVkExtMaintenance3) != 0ULL) {
        exts.push_back({"VK_KHR_maintenance3", 1u});
    }
    if ((ext & qiv::gfx::kVkExtMaintenance4) != 0ULL) {
        exts.push_back({"VK_KHR_maintenance4", 2u});
    }
    if ((ext & qiv::gfx::kVkExtShaderFloat16Int8) != 0ULL) {
        exts.push_back({"VK_KHR_shader_float16_int8", 1u});
    }
    if ((ext & qiv::gfx::kVkExtInlineUniformBlock) != 0ULL) {
        exts.push_back({"VK_EXT_inline_uniform_block", 1u});
    }
    if ((ext & qiv::gfx::kVkExtExtendedDynamicState) != 0ULL) {
        exts.push_back({"VK_EXT_extended_dynamic_state", 1u});
    }
    if ((ext & qiv::gfx::kVkExtExtendedDynamicState2) != 0ULL) {
        exts.push_back({"VK_EXT_extended_dynamic_state2", 1u});
    }
    if ((ext & qiv::gfx::kVkExtDrawIndirectCount) != 0ULL) {
        exts.push_back({"VK_KHR_draw_indirect_count", 1u});
    }
    if ((caps.vk12_feature_bits & qiv::gfx::kVk12FeatSeparateDepthStencilLayouts) != 0ULL) {
        exts.push_back({"VK_KHR_separate_depth_stencil_layouts", 1u});
    }
    if ((caps.vk12_feature_bits & qiv::gfx::kVk12FeatHostQueryReset) != 0ULL) {
        exts.push_back({"VK_EXT_host_query_reset", 1u});
    }

    return exts;
}

// Thread-safe guest-local store backing VK_EXT_private_data / Vulkan 1.3 privateData
// with zero host wire round-trips.
class GuestPrivateDataStore {
public:
    [[nodiscard]] uint64_t create_slot() {
        std::lock_guard lock(mu_);
        const uint64_t id = next_slot_id_++;
        live_slots_.insert(id);
        return id;
    }

    bool destroy_slot(uint64_t slot_id) {
        std::lock_guard lock(mu_);
        if (live_slots_.erase(slot_id) == 0u) {
            return false;
        }
        slot_entries_.erase(slot_id);
        return true;
    }

    [[nodiscard]] bool set_data(
        uint32_t object_type,
        uint64_t object_handle,
        uint64_t slot_id,
        uint64_t data) {
        std::lock_guard lock(mu_);
        if (!live_slots_.contains(slot_id)) {
            return false;
        }
        slot_entries_[slot_id][make_key(object_type, object_handle)] = data;
        return true;
    }

    [[nodiscard]] uint64_t get_data(
        uint32_t object_type,
        uint64_t object_handle,
        uint64_t slot_id) const {
        std::lock_guard lock(mu_);
        if (!live_slots_.contains(slot_id)) {
            return 0ULL;
        }
        const auto slot_it = slot_entries_.find(slot_id);
        if (slot_it == slot_entries_.end()) {
            return 0ULL;
        }
        const auto it = slot_it->second.find(make_key(object_type, object_handle));
        return (it != slot_it->second.end()) ? it->second : 0ULL;
    }

    void clear() noexcept {
        std::lock_guard lock(mu_);
        live_slots_.clear();
        slot_entries_.clear();
    }

private:
    struct ObjectKey {
        uint64_t handle = 0ULL;
        uint32_t type = 0u;

        bool operator==(const ObjectKey&) const noexcept = default;
    };

    struct ObjectKeyHash {
        size_t operator()(const ObjectKey& k) const noexcept {
            const uint64_t mix = k.handle ^ (static_cast<uint64_t>(k.type) * 0x9E3779B97F4A7C15ULL);
            return std::hash<uint64_t>{}(mix);
        }
    };

    [[nodiscard]] static constexpr ObjectKey make_key(uint32_t object_type, uint64_t object_handle) noexcept {
        return ObjectKey{object_handle, object_type};
    }

    mutable std::mutex mu_;
    uint64_t next_slot_id_ = 1ULL;
    std::unordered_set<uint64_t> live_slots_;
    std::unordered_map<uint64_t, std::unordered_map<ObjectKey, uint64_t, ObjectKeyHash>> slot_entries_;
};

constexpr uint64_t kShadowPageBytes = 4096ULL;
constexpr uint64_t kShadowDiffBlockBytes = 64ULL;

struct ShadowSpan {
    uint64_t offset = 0ULL;
    uint64_t size = 0ULL;

    bool operator==(const ShadowSpan&) const noexcept = default;
};

struct ShadowRangeState {
    uint64_t offset = 0ULL;
    uint64_t size = 0ULL;
    bool gpu_dirty = false;
};

[[nodiscard]] inline std::vector<ShadowSpan> collect_shadow_dirty_spans(
    const uint8_t* shadow_base,
    const uint8_t* mirror_base,
    uint64_t alloc_size,
    std::span<const uint8_t> page_synced,
    uint64_t offset,
    uint64_t size,
    bool force_full,
    std::span<const ShadowRangeState> gpu_ranges = {}) {
    std::vector<ShadowSpan> spans;
    if (shadow_base == nullptr || alloc_size == 0ULL || offset >= alloc_size || size == 0ULL) {
        return spans;
    }
    const uint64_t clamped_size = std::min<uint64_t>(size, alloc_size - offset);
    const uint64_t clamped_end = offset + clamped_size;
    if (force_full || mirror_base == nullptr || page_synced.empty()) {
        spans.push_back(ShadowSpan{offset, clamped_size});
        return spans;
    }

    auto append_span = [&spans](uint64_t s_off, uint64_t s_len) {
        if (s_len == 0ULL) {
            return;
        }
        if (!spans.empty() && (spans.back().offset + spans.back().size) == s_off) {
            spans.back().size += s_len;
        } else {
            spans.push_back(ShadowSpan{s_off, s_len});
        }
    };

    auto emit_exact_diff = [&](uint64_t d_start, uint64_t d_end) {
        uint64_t pos = d_start;
        while (pos < d_end) {
            const uint64_t block_end = std::min<uint64_t>(d_end, pos + kShadowDiffBlockBytes);
            const size_t block_len = static_cast<size_t>(block_end - pos);
            if (std::memcmp(shadow_base + pos, mirror_base + pos, block_len) != 0) {
                uint64_t i = pos;
                while (i < block_end) {
                    while (i < block_end && shadow_base[i] == mirror_base[i]) {
                        ++i;
                    }
                    if (i >= block_end) {
                        break;
                    }
                    const uint64_t run_start = i;
                    while (i < block_end && shadow_base[i] != mirror_base[i]) {
                        ++i;
                    }
                    append_span(run_start, i - run_start);
                }
            }
            pos = block_end;
        }
    };

    const uint64_t first_page = offset / kShadowPageBytes;
    const uint64_t last_page = (clamped_end - 1ULL) / kShadowPageBytes;
    for (uint64_t p = first_page; p <= last_page && p < page_synced.size(); ++p) {
        const uint64_t p_start = std::max<uint64_t>(offset, p * kShadowPageBytes);
        const uint64_t p_end = std::min<uint64_t>(clamped_end, (p + 1ULL) * kShadowPageBytes);
        if (p_start >= p_end) {
            continue;
        }
        if (page_synced[static_cast<size_t>(p)] != 0u) {
            emit_exact_diff(p_start, p_end);
            continue;
        }

        // First-time unsynced page: upload untouched ranges once, but never clobber
        // in-flight gpu_dirty ranges unless the CPU explicitly modified bytes inside them.
        uint64_t cur = p_start;
        while (cur < p_end) {
            bool found_gpu = false;
            uint64_t next_g_lo = p_end;
            uint64_t next_g_hi = p_end;
            for (const auto& r : gpu_ranges) {
                if (!r.gpu_dirty || r.size == 0ULL) {
                    continue;
                }
                const uint64_t r_end =
                    (r.offset <= alloc_size) ? std::min<uint64_t>(alloc_size, r.offset + std::min<uint64_t>(r.size, alloc_size - r.offset))
                                             : alloc_size;
                if (r_end <= cur || r.offset >= p_end) {
                    continue;
                }
                if (!found_gpu || r.offset < next_g_lo || (r.offset == next_g_lo && r_end > next_g_hi)) {
                    found_gpu = true;
                    next_g_lo = r.offset;
                    next_g_hi = r_end;
                }
            }
            if (!found_gpu) {
                append_span(cur, p_end - cur);
                break;
            }
            if (next_g_lo > cur) {
                append_span(cur, next_g_lo - cur);
            }
            const uint64_t overlap_lo = std::max<uint64_t>(cur, next_g_lo);
            const uint64_t overlap_hi = std::min<uint64_t>(p_end, next_g_hi);
            emit_exact_diff(overlap_lo, overlap_hi);
            cur = overlap_hi;
        }
    }
    return spans;
}

inline void apply_shadow_download_bytes(
    uint8_t* shadow_base,
    uint8_t* mirror_base,
    uint64_t offset,
    const uint8_t* src,
    size_t len,
    bool overwrite_cpu_dirty) noexcept {
    if (len == 0u || src == nullptr || shadow_base == nullptr) {
        return;
    }
    if (overwrite_cpu_dirty || mirror_base == nullptr) {
        std::memcpy(shadow_base + offset, src, len);
        if (mirror_base != nullptr) {
            std::memcpy(mirror_base + offset, src, len);
        }
        return;
    }
    if (std::memcmp(shadow_base + offset, mirror_base + offset, len) == 0) {
        std::memcpy(shadow_base + offset, src, len);
        std::memcpy(mirror_base + offset, src, len);
        return;
    }
    for (size_t i = 0u; i < len; ++i) {
        uint8_t* s = shadow_base + offset + i;
        uint8_t* m = mirror_base + offset + i;
        if (*s == *m) {
            *s = src[i];
        }
        *m = src[i];
    }
}

} // namespace qiv::vk
