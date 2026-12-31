// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#if __has_include("qiv_gralloc_handle.h")
#include "qiv_gralloc_handle.h"
#else
#include "hardware/qiv/gralloc/qiv_gralloc_handle.h"
#endif
#include <qiv/abi/qiv_asg_abi.h>
#include <qiv/gfx/vk_wire_codec.hpp>
#include "vk_qiv_opcodes.h"
#include "vk_qiv_wire.hpp"

#include <vulkan/vulkan.h>

#ifndef _WIN32
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace qiv::vk {

struct QivVkDeviceCaps {
    uint32_t api_version = qiv::gfx::kVkApiVersion1_2; // D5: capped at Vulkan 1.2 while apps share one VkDevice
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

struct GrallocColorBufferRef {
    uint32_t host_handle = 0u;
    std::array<uint8_t, QIV_GRALLOC_TOKEN_BYTES> token{};
};

[[nodiscard]] inline std::optional<GrallocColorBufferRef> resolve_gralloc_color_buffer(
    const QivGrallocHandle* handle) noexcept {
    if (!qiv_gralloc_handle_is_valid(handle) || handle->host_handle == 0u) {
        return std::nullopt;
    }
    GrallocColorBufferRef ref{};
    ref.host_handle = handle->host_handle;
    std::memcpy(ref.token.data(), handle->cb_token, ref.token.size());
    return ref;
}

[[nodiscard]] inline std::optional<uint32_t> resolve_gralloc_host_handle(
    const QivGrallocHandle* handle) noexcept {
    if (const auto resolved = resolve_gralloc_color_buffer(handle); resolved.has_value()) {
        return resolved->host_handle;
    }
    return std::nullopt;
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

[[nodiscard]] constexpr bool validate_host_caps_handshake(const QivVkHostCapsPayload& caps) noexcept {
    return caps.struct_version == qiv::gfx::kQivVkHostCapsVersion &&
           caps.wire_protocol_version == QIV_VK_WIRE_PROTOCOL_VERSION &&
           caps.opcode_table_hash == QIV_VK_OPCODE_TABLE_HASH;
}

[[nodiscard]] constexpr bool has_usable_host_vulkan(const QivVkHostCapsPayload& caps) noexcept {
    constexpr uint32_t kVkApi11 = (1u << 22) | (1u << 12);
    return validate_host_caps_handshake(caps) &&
           caps.api_version >= kVkApi11;
}

// Guest ANGLE-on-Vulkan (e.g. Chromium's statically linked ANGLE) requires
// VK_ANDROID_external_memory_android_hardware_buffer + VK_EXT_provoking_vertex +
// VK_KHR_image_format_list to expose ES 3.0 and import AHardwareBuffers, yet ANGLE's
// DisplayVkAndroid::initialize() still returns EGL_TRUE when those are absent and then
// fails eglCreateContext(ES 3.0) with EGL_BAD_ATTRIBUTE instead of falling back to system GLES.
// Declining guest ANGLE Vulkan instances cleanly with VK_ERROR_INCOMPATIBLE_DRIVER ensures
// Chromium/WebView stay on QivPlayer's direct zero-copy hardware GLES 3.0 path (libEGL_qiv.so)
// while all native Vulkan 1.3 apps and games receive full hardware Vulkan 1.3.
[[nodiscard]] inline bool is_guest_angle_vulkan_client(
    const VkInstanceCreateInfo* pCreateInfo) noexcept {
    if (pCreateInfo == nullptr || pCreateInfo->pApplicationInfo == nullptr ||
        pCreateInfo->pApplicationInfo->pEngineName == nullptr) {
        return false;
    }
    return std::strcmp(pCreateInfo->pApplicationInfo->pEngineName, "ANGLE") == 0;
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
    exts.push_back({"VK_KHR_external_semaphore", 1u});
    exts.push_back({"VK_KHR_external_semaphore_fd", 1u});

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
    if ((caps.vk12_feature_bits & qiv::gfx::kVk12FeatHostQueryReset) != 0ULL) {
        exts.push_back({"VK_EXT_host_query_reset", 1u});
    }
    if ((caps.vk12_feature_bits & qiv::gfx::kVk12FeatSeparateDepthStencilLayouts) != 0ULL) {
        exts.push_back({"VK_KHR_separate_depth_stencil_layouts", 1u});
    }
    if ((caps.vk12_feature_bits & qiv::gfx::kVk12FeatBufferDeviceAddress) != 0ULL) {
        exts.push_back({"VK_KHR_buffer_device_address", 1u});
    }
    if ((caps.vk13_feature_bits & qiv::gfx::kVk13FeatSubgroupSizeControl) != 0ULL) {
        exts.push_back({"VK_EXT_subgroup_size_control", 2u});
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

// Pure, portable state manager for VK_KHR_external_semaphore_fd (SYNC_FD) fd ownership,
// temporary import lifecycle, and /dev/qiv_asg sync_file export quota mapping.
class QivSyncFdImportHelper {
public:
    using CloseFn = void (*)(int fd) noexcept;

    QivSyncFdImportHelper() noexcept = default;
    explicit QivSyncFdImportHelper(CloseFn close_fn) noexcept
        : close_fn_(close_fn != nullptr ? close_fn : &default_close_fd) {}

    ~QivSyncFdImportHelper() {
        clear();
    }

    QivSyncFdImportHelper(const QivSyncFdImportHelper&) = delete;
    QivSyncFdImportHelper& operator=(const QivSyncFdImportHelper&) = delete;
    QivSyncFdImportHelper(QivSyncFdImportHelper&&) = delete;
    QivSyncFdImportHelper& operator=(QivSyncFdImportHelper&&) = delete;

    void register_semaphore(uint64_t sem_id, bool exportable_sync_fd) {
        if (sem_id == 0ULL) {
            return;
        }
        std::lock_guard lock(mu_);
        auto it = semaphores_.find(sem_id);
        if (it != semaphores_.end()) {
            close_if_valid(it->second.imported_sync_fd);
            it->second = Entry{.exportable_sync_fd = exportable_sync_fd};
            return;
        }
        semaphores_.emplace(sem_id, Entry{.exportable_sync_fd = exportable_sync_fd});
    }

    void destroy_semaphore(uint64_t sem_id) noexcept {
        if (sem_id == 0ULL) {
            return;
        }
        int fd_to_close = -1;
        {
            std::lock_guard lock(mu_);
            if (auto it = semaphores_.find(sem_id); it != semaphores_.end()) {
                fd_to_close = it->second.imported_sync_fd;
                semaphores_.erase(it);
            }
        }
        close_if_valid(fd_to_close);
    }

    [[nodiscard]] bool is_exportable(uint64_t sem_id) const noexcept {
        if (sem_id == 0ULL) {
            return false;
        }
        std::lock_guard lock(mu_);
        const auto it = semaphores_.find(sem_id);
        return (it != semaphores_.end()) && it->second.exportable_sync_fd;
    }

    // Consumes fd on every path (including every error path) when fd >= 0, never calling close(-1).
    [[nodiscard]] VkResult import_sync_fd(
        uint64_t sem_id,
        VkExternalSemaphoreHandleTypeFlagBits handle_type,
        VkSemaphoreImportFlags flags,
        int fd) noexcept {
        if (handle_type != VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT ||
            flags != VK_SEMAPHORE_IMPORT_TEMPORARY_BIT ||
            sem_id == 0ULL) {
            close_if_valid(fd);
            return VK_ERROR_INVALID_EXTERNAL_HANDLE;
        }
        int replaced_fd = -1;
        {
            std::lock_guard lock(mu_);
            auto it = semaphores_.find(sem_id);
            if (it == semaphores_.end()) {
                close_if_valid(fd);
                return VK_ERROR_INVALID_EXTERNAL_HANDLE;
            }
            replaced_fd = it->second.imported_sync_fd;
            it->second.has_temporary_import = true;
            it->second.imported_sync_fd = (fd >= 0) ? fd : -1;
            ++it->second.state_gen;
        }
        close_if_valid(replaced_fd);
        return VK_SUCCESS;
    }

    // If sem_id has an active temporary SYNC_FD import, extracts it (out_fd may be -1 for
    // already-signaled; caller owns out_fd >= 0) and returns true. Otherwise returns false.
    [[nodiscard]] bool consume_for_wait(uint64_t sem_id, int& out_fd) noexcept {
        out_fd = -1;
        if (sem_id == 0ULL) {
            return false;
        }
        std::lock_guard lock(mu_);
        auto it = semaphores_.find(sem_id);
        if (it == semaphores_.end() || !it->second.has_temporary_import) {
            return false;
        }
        out_fd = it->second.imported_sync_fd;
        it->second.imported_sync_fd = -1;
        it->second.has_temporary_import = false;
        ++it->second.state_gen;
        return true;
    }

    void consume_host_signal_on_wait(uint64_t sem_id) noexcept {
        if (sem_id == 0ULL) {
            return;
        }
        std::lock_guard lock(mu_);
        if (auto it = semaphores_.find(sem_id); it != semaphores_.end()) {
            it->second.host_signal_pending = false;
            it->second.last_signal_sync_id = 0ULL;
            ++it->second.state_gen;
        }
    }

    void record_host_signal(uint64_t sem_id, uint64_t sync_id) noexcept {
        if (sem_id == 0ULL) {
            return;
        }
        int stale_fd = -1;
        {
            std::lock_guard lock(mu_);
            if (auto it = semaphores_.find(sem_id); it != semaphores_.end()) {
                stale_fd = it->second.imported_sync_fd;
                it->second.imported_sync_fd = -1;
                it->second.has_temporary_import = false;
                it->second.host_signal_pending = true;
                it->second.last_signal_sync_id = sync_id;
                ++it->second.state_gen;
            }
        }
        close_if_valid(stale_fd);
    }

    [[nodiscard]] static constexpr VkResult map_create_fence_errno(int err) noexcept {
        if (err == ENOSPC || err == EMFILE || err == ENFILE) {
            return VK_ERROR_TOO_MANY_OBJECTS;
        }
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    template <typename CreateFenceFn>
    [[nodiscard]] VkResult export_sync_fd(
        uint64_t sem_id,
        VkExternalSemaphoreHandleTypeFlagBits handle_type,
        CreateFenceFn&& create_fence_fn,
        int& out_fd,
        bool& out_need_host_consume) {
        out_fd = -1;
        out_need_host_consume = false;
        if (handle_type != VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT || sem_id == 0ULL) {
            return VK_ERROR_INVALID_EXTERNAL_HANDLE;
        }

        bool is_temp_signaled = false;
        uint64_t sync_id = 0ULL;
        uint64_t snap_gen = 0ULL;
        {
            std::lock_guard lock(mu_);
            auto it = semaphores_.find(sem_id);
            if (it == semaphores_.end()) {
                return VK_ERROR_INVALID_EXTERNAL_HANDLE;
            }
            snap_gen = it->second.state_gen;
            if (it->second.has_temporary_import) {
                if (it->second.imported_sync_fd >= 0) {
                    out_fd = it->second.imported_sync_fd;
                    it->second.imported_sync_fd = -1;
                    it->second.has_temporary_import = false;
                    ++it->second.state_gen;
                    out_need_host_consume = false;
                    return VK_SUCCESS;
                }
                is_temp_signaled = true;
            } else {
                if (!it->second.exportable_sync_fd) {
                    return VK_ERROR_INVALID_EXTERNAL_HANDLE;
                }
                sync_id = it->second.last_signal_sync_id;
            }
        }

        // Defensively return a pre-signaled sync_file fd when exporting a temporarily-signaled (-1)
        // or already-consumed/never-signaled semaphore (prevents guest hangs/leaks while keeping
        // out_need_host_consume == false).
        const uint32_t fence_flags =
            (is_temp_signaled || sync_id == 0ULL) ? QIV_ASG_SYNC_FLAG_SIGNALED : 0u;
        const uint64_t fence_sync_id = (fence_flags == 0u) ? sync_id : 0ULL;
        int err = 0;
        const int fd = create_fence_fn(fence_sync_id, fence_flags, err);
        if (fd < 0) {
            return map_create_fence_errno(err);
        }

        {
            std::lock_guard lock(mu_);
            auto it = semaphores_.find(sem_id);
            if (it == semaphores_.end()) {
                close_if_valid(fd);
                return VK_ERROR_INVALID_EXTERNAL_HANDLE;
            }
            // Guard unlocked re-lock against concurrent re-signal or temporary import mutations.
            if (it->second.state_gen != snap_gen) {
                out_need_host_consume = false;
            } else if (is_temp_signaled) {
                if (it->second.has_temporary_import && it->second.imported_sync_fd < 0) {
                    it->second.has_temporary_import = false;
                    it->second.imported_sync_fd = -1;
                    ++it->second.state_gen;
                }
                out_need_host_consume = false;
            } else if (!it->second.has_temporary_import &&
                       it->second.last_signal_sync_id == sync_id) {
                out_need_host_consume = it->second.host_signal_pending;
                it->second.host_signal_pending = false;
                it->second.last_signal_sync_id = 0ULL;
                ++it->second.state_gen;
            } else {
                out_need_host_consume = false;
            }
        }
        out_fd = fd;
        return VK_SUCCESS;
    }

    void clear() noexcept {
        std::vector<int> fds_to_close;
        {
            std::lock_guard lock(mu_);
            fds_to_close.reserve(semaphores_.size());
            for (const auto& [_, st] : semaphores_) {
                if (st.imported_sync_fd >= 0) {
                    fds_to_close.push_back(st.imported_sync_fd);
                }
            }
            semaphores_.clear();
        }
        for (int fd : fds_to_close) {
            close_if_valid(fd);
        }
    }

    [[nodiscard]] size_t tracked_count() const noexcept {
        std::lock_guard lock(mu_);
        return semaphores_.size();
    }

private:
    struct Entry {
        bool exportable_sync_fd = false;
        bool has_temporary_import = false;
        int imported_sync_fd = -1;
        uint64_t last_signal_sync_id = 0ULL;
        bool host_signal_pending = false;
        uint64_t state_gen = 0ULL;
    };

    static void default_close_fd(int fd) noexcept {
#ifndef _WIN32
        if (fd >= 0) {
            (void)::close(fd);
        }
#else
        (void)fd;
#endif
    }

    void close_if_valid(int fd) const noexcept {
        if (fd >= 0) {
            close_fn_(fd);
        }
    }

    CloseFn close_fn_ = &default_close_fd;
    mutable std::mutex mu_;
    std::unordered_map<uint64_t, Entry> semaphores_;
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
    std::span<const ShadowRangeState> gpu_ranges = {},
    uint64_t max_coalesce_gap = 0ULL) {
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

    auto overlaps_any_gpu_dirty = [&](uint64_t lo, uint64_t hi) noexcept -> bool {
        if (lo >= hi || gpu_ranges.empty()) {
            return false;
        }
        for (const auto& r : gpu_ranges) {
            if (!r.gpu_dirty || r.size == 0ULL || r.offset >= alloc_size) {
                continue;
            }
            const uint64_t r_end = r.offset + std::min<uint64_t>(r.size, alloc_size - r.offset);
            if (r.offset < hi && r_end > lo) {
                return true;
            }
        }
        return false;
    };

    auto append_span = [&](uint64_t s_off, uint64_t s_len) {
        if (s_len == 0ULL) {
            return;
        }
        if (!spans.empty()) {
            const uint64_t prev_end = spans.back().offset + spans.back().size;
            if (prev_end == s_off) {
                spans.back().size += s_len;
                return;
            }
            if (max_coalesce_gap > 0ULL && s_off > prev_end &&
                (s_off - prev_end) <= max_coalesce_gap &&
                !overlaps_any_gpu_dirty(prev_end, s_off)) {
                spans.back().size = (s_off + s_len) - spans.back().offset;
                return;
            }
        }
        spans.push_back(ShadowSpan{s_off, s_len});
    };

    auto emit_exact_diff = [&](uint64_t d_start, uint64_t d_end) {
        uint64_t pos = d_start;
        while (pos < d_end) {
            const uint64_t block_end = std::min<uint64_t>(d_end, pos + kShadowDiffBlockBytes);
            const size_t block_len = static_cast<size_t>(block_end - pos);
            if (std::memcmp(shadow_base + pos, mirror_base + pos, block_len) != 0) {
                if (max_coalesce_gap > 0ULL && !overlaps_any_gpu_dirty(pos, block_end)) {
                    append_span(pos, block_end - pos);
                } else {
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

inline constexpr uint32_t kMaxTranscodedImageDimension = 8192u;

[[nodiscard]] inline bool is_etc2_eac_format(VkFormat fmt) noexcept {
    return fmt >= VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK && fmt <= VK_FORMAT_EAC_R11G11_SNORM_BLOCK;
}

[[nodiscard]] inline bool is_astc_ldr_format(VkFormat fmt) noexcept {
    return fmt >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && fmt <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK;
}

[[nodiscard]] inline bool is_bc_format(VkFormat fmt) noexcept {
    return fmt >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && fmt <= VK_FORMAT_BC7_SRGB_BLOCK;
}

inline void compute_format_properties(
    const QivVkHostCapsPayload& hc,
    VkFormat format,
    VkFormatFeatureFlags2& out_linear,
    VkFormatFeatureFlags2& out_optimal,
    VkFormatFeatureFlags2& out_buffer) noexcept {
    out_linear = 0ULL;
    out_optimal = 0ULL;
    out_buffer = 0ULL;

    constexpr VkFormatFeatureFlags2 kSampled =
        VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_2_TRANSFER_SRC_BIT |
        VK_FORMAT_FEATURE_2_TRANSFER_DST_BIT;
    constexpr VkFormatFeatureFlags2 kSampledLinear =
        kSampled | VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
        VK_FORMAT_FEATURE_2_BLIT_SRC_BIT;
    constexpr VkFormatFeatureFlags2 kColorUnorm =
        kSampledLinear |
        VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT |
        VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BLEND_BIT |
        VK_FORMAT_FEATURE_2_BLIT_DST_BIT;
    constexpr VkFormatFeatureFlags2 kStorageFlag = VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT;
    constexpr VkFormatFeatureFlags2 kTexelBuf =
        VK_FORMAT_FEATURE_2_UNIFORM_TEXEL_BUFFER_BIT |
        VK_FORMAT_FEATURE_2_STORAGE_TEXEL_BUFFER_BIT |
        VK_FORMAT_FEATURE_2_VERTEX_BUFFER_BIT;
    constexpr VkFormatFeatureFlags2 kDepthOptBase =
        kSampled |
        VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT |
        VK_FORMAT_FEATURE_2_BLIT_SRC_BIT |
        VK_FORMAT_FEATURE_2_BLIT_DST_BIT;

    switch (format) {
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_R16G16B16A16_UNORM:
        case VK_FORMAT_R16G16B16A16_SFLOAT:
            out_optimal = kColorUnorm | kStorageFlag;
            out_linear = kSampledLinear;
            out_buffer = kTexelBuf;
            break;
        case VK_FORMAT_R8G8B8A8_SRGB:
        case VK_FORMAT_B8G8R8A8_SRGB:
            out_optimal = kColorUnorm;
            out_linear = kSampledLinear;
            break;
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
        case VK_FORMAT_R5G6B5_UNORM_PACK16:
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
            out_optimal = kColorUnorm;
            out_linear = kSampledLinear;
            break;
        case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
            out_optimal = kSampledLinear;
            break;
        case VK_FORMAT_R8_UNORM:
        case VK_FORMAT_R8G8_UNORM:
        case VK_FORMAT_R16_UNORM:
        case VK_FORMAT_R16G16_UNORM:
        case VK_FORMAT_R16_SFLOAT:
        case VK_FORMAT_R16G16_SFLOAT:
            out_optimal = kColorUnorm | kStorageFlag;
            out_linear = kSampledLinear;
            out_buffer = kTexelBuf;
            break;
        case VK_FORMAT_R32_SFLOAT:
        case VK_FORMAT_R32G32_SFLOAT:
        case VK_FORMAT_R32G32B32A32_SFLOAT: {
            const bool has_opt_lin =
                (hc.ext_bits & qiv::gfx::kVkExtFmtR32FloatLinearFilter) != 0ULL;
            const bool has_lin_lin =
                (hc.ext_bits & qiv::gfx::kVkExtFmtR32FloatLinearTilingFilter) != 0ULL;
            const bool has_blend =
                (hc.ext_bits & qiv::gfx::kVkExtFmtR32FloatBlend) != 0ULL;
            out_optimal = kSampled |
                          VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT |
                          VK_FORMAT_FEATURE_2_BLIT_SRC_BIT |
                          VK_FORMAT_FEATURE_2_BLIT_DST_BIT |
                          kStorageFlag |
                          (has_opt_lin ? VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT : 0ULL) |
                          (has_blend ? VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BLEND_BIT : 0ULL);
            out_linear = kSampled |
                         VK_FORMAT_FEATURE_2_BLIT_SRC_BIT |
                         (has_lin_lin ? VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT : 0ULL);
            out_buffer = kTexelBuf;
            break;
        }
        case VK_FORMAT_R8_SNORM:
        case VK_FORMAT_R8G8_SNORM:
        case VK_FORMAT_R8G8B8A8_SNORM:
            out_optimal = kSampledLinear | kStorageFlag;
            out_linear = kSampledLinear;
            out_buffer = VK_FORMAT_FEATURE_2_UNIFORM_TEXEL_BUFFER_BIT |
                         VK_FORMAT_FEATURE_2_VERTEX_BUFFER_BIT;
            break;
        case VK_FORMAT_R8_UINT:
        case VK_FORMAT_R8_SINT:
        case VK_FORMAT_R8G8_UINT:
        case VK_FORMAT_R8G8_SINT:
        case VK_FORMAT_R8G8B8A8_UINT:
        case VK_FORMAT_R8G8B8A8_SINT:
        case VK_FORMAT_R16_UINT:
        case VK_FORMAT_R16_SINT:
        case VK_FORMAT_R16G16_UINT:
        case VK_FORMAT_R16G16_SINT:
        case VK_FORMAT_R16G16B16A16_UINT:
        case VK_FORMAT_R16G16B16A16_SINT:
        case VK_FORMAT_R32_UINT:
        case VK_FORMAT_R32_SINT:
        case VK_FORMAT_R32G32_UINT:
        case VK_FORMAT_R32G32_SINT:
        case VK_FORMAT_R32G32B32A32_UINT:
        case VK_FORMAT_R32G32B32A32_SINT:
            out_optimal = kSampled | VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT |
                          kStorageFlag | VK_FORMAT_FEATURE_2_BLIT_SRC_BIT |
                          VK_FORMAT_FEATURE_2_BLIT_DST_BIT;
            out_linear = kSampled;
            out_buffer = kTexelBuf;
            break;
        case VK_FORMAT_R32G32B32_SFLOAT:
        case VK_FORMAT_R32G32B32_UINT:
        case VK_FORMAT_R32G32B32_SINT:
            out_buffer = VK_FORMAT_FEATURE_2_VERTEX_BUFFER_BIT;
            break;
        case VK_FORMAT_D16_UNORM:
            out_optimal = kDepthOptBase |
                          (((hc.ext_bits & qiv::gfx::kVkExtFmtD16UnormLinearFilter) != 0ULL)
                               ? VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT
                               : 0ULL);
            break;
        case VK_FORMAT_D32_SFLOAT:
            out_optimal = kDepthOptBase |
                          (((hc.ext_bits & qiv::gfx::kVkExtFmtD32SfloatLinearFilter) != 0ULL)
                               ? VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT
                               : 0ULL);
            break;
        case VK_FORMAT_X8_D24_UNORM_PACK32:
            if ((hc.ext_bits & qiv::gfx::kVkExtFmtX8D24UnormPack32) != 0ULL) {
                out_optimal = kDepthOptBase;
            }
            break;
        case VK_FORMAT_D24_UNORM_S8_UINT:
            if ((hc.ext_bits & qiv::gfx::kVkExtFmtD24UnormS8Uint) != 0ULL) {
                out_optimal = kDepthOptBase;
            }
            break;
        case VK_FORMAT_S8_UINT:
        case VK_FORMAT_D32_SFLOAT_S8_UINT:
            out_optimal = kDepthOptBase;
            break;
        default:
            if (is_bc_format(format)) {
                if ((hc.feature_bits & qiv::gfx::kVkFeatTextureCompressionBC) != 0ULL) {
                    out_optimal = kSampledLinear;
                }
            } else if (is_etc2_eac_format(format)) {
                if ((hc.feature_bits & qiv::gfx::kVkFeatTextureCompressionETC2) != 0ULL ||
                    (hc.ext_bits &
                     (qiv::gfx::kVkExtNativeETC2 | qiv::gfx::kVkExtTranscodeETC2)) != 0ULL) {
                    out_optimal = kSampledLinear;
                }
            } else if (is_astc_ldr_format(format)) {
                if ((hc.feature_bits & qiv::gfx::kVkFeatTextureCompressionASTC_LDR) != 0ULL ||
                    (hc.ext_bits &
                     (qiv::gfx::kVkExtNativeASTC_LDR | qiv::gfx::kVkExtTranscodeASTC_LDR)) != 0ULL) {
                    out_optimal = kSampledLinear;
                }
            }
            break;
    }
}

[[nodiscard]] inline VkResult compute_image_format_properties(
    const QivVkHostCapsPayload& hc,
    VkFormat format,
    VkImageType type,
    VkImageTiling tiling,
    VkImageUsageFlags usage,
    VkImageFormatProperties* pImageFormatProperties) noexcept {
    if (pImageFormatProperties == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    std::memset(pImageFormatProperties, 0, sizeof(*pImageFormatProperties));
    VkFormatFeatureFlags2 lin2 = 0ULL;
    VkFormatFeatureFlags2 opt2 = 0ULL;
    VkFormatFeatureFlags2 buf2 = 0ULL;
    compute_format_properties(hc, format, lin2, opt2, buf2);
    (void)buf2;

    const VkFormatFeatureFlags2 tiling_feats =
        (tiling == VK_IMAGE_TILING_LINEAR) ? lin2 : opt2;
    if (tiling_feats == 0ULL) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }

    const bool is_transcoded_only =
        (is_etc2_eac_format(format) && (hc.ext_bits & qiv::gfx::kVkExtNativeETC2) == 0ULL) ||
        (is_astc_ldr_format(format) && (hc.ext_bits & qiv::gfx::kVkExtNativeASTC_LDR) == 0ULL);
    if (is_transcoded_only && (type != VK_IMAGE_TYPE_2D || tiling != VK_IMAGE_TILING_OPTIMAL)) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    if ((usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0u &&
        (tiling_feats & VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT) == 0ULL) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    if ((usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0u &&
        (tiling_feats & VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT) == 0ULL) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    if ((usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0u &&
        (tiling_feats & VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT) == 0ULL) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }

    const uint32_t raw_dim2d = std::max(4096u, hc.max_image_dimension_2d);
    const uint32_t dim2d =
        is_transcoded_only ? std::min(kMaxTranscodedImageDimension, raw_dim2d) : raw_dim2d;
    const uint32_t dim3d = std::max(256u, hc.max_image_dimension_3d);
    const uint32_t layers = std::max(256u, hc.max_image_array_layers);

    switch (type) {
        case VK_IMAGE_TYPE_1D:
            pImageFormatProperties->maxExtent = {dim2d, 1u, 1u};
            pImageFormatProperties->maxMipLevels = static_cast<uint32_t>(std::bit_width(dim2d));
            pImageFormatProperties->maxArrayLayers = layers;
            pImageFormatProperties->sampleCounts = VK_SAMPLE_COUNT_1_BIT;
            break;
        case VK_IMAGE_TYPE_2D:
            pImageFormatProperties->maxExtent = {dim2d, dim2d, 1u};
            pImageFormatProperties->maxMipLevels = static_cast<uint32_t>(std::bit_width(dim2d));
            pImageFormatProperties->maxArrayLayers = layers;
            pImageFormatProperties->sampleCounts =
                (tiling == VK_IMAGE_TILING_OPTIMAL &&
                 (usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                           VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) != 0u)
                    ? (VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT)
                    : VK_SAMPLE_COUNT_1_BIT;
            break;
        case VK_IMAGE_TYPE_3D:
            pImageFormatProperties->maxExtent = {dim3d, dim3d, dim3d};
            pImageFormatProperties->maxMipLevels = static_cast<uint32_t>(std::bit_width(dim3d));
            pImageFormatProperties->maxArrayLayers = 1u;
            pImageFormatProperties->sampleCounts = VK_SAMPLE_COUNT_1_BIT;
            break;
        default:
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    pImageFormatProperties->maxResourceSize = 1ULL << 30;
    return VK_SUCCESS;
}

inline void populate_physical_device_limits(
    const QivVkHostCapsPayload& hc,
    VkPhysicalDeviceLimits& l) noexcept {
    l.maxImageDimension1D = 4096u;
    l.maxImageDimension2D = std::max(4096u, hc.max_image_dimension_2d);
    l.maxImageDimension3D = std::max(256u, hc.max_image_dimension_3d);
    l.maxImageDimensionCube = std::max(4096u, hc.max_image_dimension_cube);
    l.maxImageArrayLayers = std::max(256u, hc.max_image_array_layers);
    l.maxTexelBufferElements = 65536u;
    l.maxUniformBufferRange = std::max(16384u, hc.max_uniform_buffer_range);
    l.maxStorageBufferRange = std::max(134217728u, hc.max_storage_buffer_range);
    l.maxPushConstantsSize = std::max(128u, hc.max_push_constants_size);
    l.maxMemoryAllocationCount = std::max(4096u, hc.max_memory_allocation_count);
    l.maxSamplerAllocationCount = std::max(4000u, hc.max_sampler_allocation_count);
    l.bufferImageGranularity = std::max<uint64_t>(1ULL, hc.buffer_image_granularity);
    l.sparseAddressSpaceSize = 0ULL;
    l.maxBoundDescriptorSets = std::max(4u, hc.max_bound_descriptor_sets);
    l.maxPerStageDescriptorSamplers = std::max(16u, hc.max_per_stage_descriptor_samplers);
    l.maxPerStageDescriptorUniformBuffers = std::max(12u, hc.max_per_stage_descriptor_uniform_buffers);
    l.maxPerStageDescriptorStorageBuffers = std::max(4u, hc.max_per_stage_descriptor_storage_buffers);
    l.maxPerStageDescriptorSampledImages = std::max(16u, hc.max_per_stage_descriptor_sampled_images);
    l.maxPerStageDescriptorStorageImages = std::max(4u, hc.max_per_stage_descriptor_storage_images);
    l.maxPerStageDescriptorInputAttachments = 4u;
    l.maxFragmentOutputAttachments = std::max(4u, hc.max_fragment_output_attachments);
    l.maxFragmentCombinedOutputResources = 8u;
    const uint32_t per_stage_desc_max = std::max({
        l.maxPerStageDescriptorSamplers,
        l.maxPerStageDescriptorUniformBuffers,
        l.maxPerStageDescriptorStorageBuffers,
        l.maxPerStageDescriptorSampledImages,
        l.maxPerStageDescriptorStorageImages,
        l.maxPerStageDescriptorInputAttachments,
        hc.max_per_stage_descriptor_inline_uniform_blocks,
        l.maxFragmentCombinedOutputResources,
        128u,
    });
    l.maxPerStageResources = std::max(hc.max_per_stage_resources, per_stage_desc_max);
    l.maxDescriptorSetSamplers = l.maxPerStageDescriptorSamplers;
    l.maxDescriptorSetUniformBuffers = l.maxPerStageDescriptorUniformBuffers;
    l.maxDescriptorSetUniformBuffersDynamic = 8u;
    l.maxDescriptorSetStorageBuffers = l.maxPerStageDescriptorStorageBuffers;
    l.maxDescriptorSetStorageBuffersDynamic = 4u;
    l.maxDescriptorSetSampledImages = l.maxPerStageDescriptorSampledImages;
    l.maxDescriptorSetStorageImages = l.maxPerStageDescriptorStorageImages;
    l.maxDescriptorSetInputAttachments = 4u;
    l.maxVertexInputAttributes = std::max(16u, hc.max_vertex_input_attributes);
    l.maxVertexInputBindings = std::max(16u, hc.max_vertex_input_bindings);
    l.maxVertexInputAttributeOffset = std::max(2047u, hc.max_vertex_input_attribute_offset);
    l.maxVertexInputBindingStride = std::max(2048u, hc.max_vertex_input_binding_stride);
    l.maxVertexOutputComponents = std::max(64u, hc.max_vertex_output_components);
    if ((hc.feature_bits & qiv::gfx::kVkFeatTessellationShader) != 0ULL) {
        l.maxTessellationGenerationLevel = 64u;
        l.maxTessellationPatchSize = 32u;
        l.maxTessellationControlPerVertexInputComponents = 64u;
        l.maxTessellationControlPerVertexOutputComponents = 64u;
        l.maxTessellationControlPerPatchOutputComponents = 120u;
        l.maxTessellationControlTotalOutputComponents = 2048u;
        l.maxTessellationEvaluationInputComponents = 64u;
        l.maxTessellationEvaluationOutputComponents = 64u;
    } else {
        l.maxTessellationGenerationLevel = 0u;
        l.maxTessellationPatchSize = 0u;
        l.maxTessellationControlPerVertexInputComponents = 0u;
        l.maxTessellationControlPerVertexOutputComponents = 0u;
        l.maxTessellationControlPerPatchOutputComponents = 0u;
        l.maxTessellationControlTotalOutputComponents = 0u;
        l.maxTessellationEvaluationInputComponents = 0u;
        l.maxTessellationEvaluationOutputComponents = 0u;
    }
    if ((hc.feature_bits & qiv::gfx::kVkFeatGeometryShader) != 0ULL) {
        l.maxGeometryShaderInvocations = 32u;
        l.maxGeometryInputComponents = 64u;
        l.maxGeometryOutputComponents = 64u;
        l.maxGeometryOutputVertices = 256u;
        l.maxGeometryTotalOutputComponents = 1024u;
    } else {
        l.maxGeometryShaderInvocations = 0u;
        l.maxGeometryInputComponents = 0u;
        l.maxGeometryOutputComponents = 0u;
        l.maxGeometryOutputVertices = 0u;
        l.maxGeometryTotalOutputComponents = 0u;
    }
    l.maxFragmentInputComponents = std::max(64u, hc.max_fragment_input_components);
    l.maxFragmentDualSrcAttachments =
        ((hc.feature_bits & qiv::gfx::kVkFeatDualSrcBlend) != 0ULL) ? 1u : 0u;
    l.maxComputeSharedMemorySize = std::max(16384u, hc.max_compute_shared_memory_size);
    l.maxComputeWorkGroupCount[0] = std::max(65535u, hc.max_compute_work_group_count[0]);
    l.maxComputeWorkGroupCount[1] = std::max(65535u, hc.max_compute_work_group_count[1]);
    l.maxComputeWorkGroupCount[2] = std::max(65535u, hc.max_compute_work_group_count[2]);
    l.maxComputeWorkGroupInvocations = std::max(128u, hc.max_compute_work_group_invocations);
    l.maxComputeWorkGroupSize[0] = std::max(128u, hc.max_compute_work_group_size[0]);
    l.maxComputeWorkGroupSize[1] = std::max(128u, hc.max_compute_work_group_size[1]);
    l.maxComputeWorkGroupSize[2] = std::max(64u, hc.max_compute_work_group_size[2]);
    l.subPixelPrecisionBits = 4u;
    l.subTexelPrecisionBits = 4u;
    l.mipmapPrecisionBits = 4u;
    l.maxDrawIndexedIndexValue =
        (hc.max_draw_indexed_index_value != 0u) ? hc.max_draw_indexed_index_value : ((1u << 24) - 1u);
    l.maxDrawIndirectCount =
        (hc.max_draw_indirect_count != 0u) ? hc.max_draw_indirect_count : 65535u;
    l.maxSamplerLodBias = std::max(2.0f, hc.max_sampler_lod_bias);
    l.maxSamplerAnisotropy = std::max(1.0f, hc.max_sampler_anisotropy);
    l.maxViewports = std::max(1u, hc.max_viewports);
    l.maxViewportDimensions[0] = l.maxImageDimension2D;
    l.maxViewportDimensions[1] = l.maxImageDimension2D;
    const float max_vp =
        static_cast<float>(std::max(l.maxViewportDimensions[0], l.maxViewportDimensions[1]));
    l.viewportBoundsRange[0] = -2.0f * max_vp;
    l.viewportBoundsRange[1] = (2.0f * max_vp) - 1.0f;
    l.minMemoryMapAlignment = 64u;
    l.minTexelBufferOffsetAlignment = std::max<uint64_t>(16ULL, hc.min_texel_buffer_offset_alignment);
    l.minUniformBufferOffsetAlignment = std::max<uint64_t>(16ULL, hc.min_uniform_buffer_offset_alignment);
    l.minStorageBufferOffsetAlignment = std::max<uint64_t>(16ULL, hc.min_storage_buffer_offset_alignment);
    l.minTexelOffset = -8;
    l.maxTexelOffset = 7;
    l.minTexelGatherOffset = -8;
    l.maxTexelGatherOffset = 7;
    if ((hc.feature_bits & qiv::gfx::kVkFeatSampleRateShading) != 0ULL) {
        l.minInterpolationOffset = -0.5f;
        l.maxInterpolationOffset = 0.5f;
        l.subPixelInterpolationOffsetBits = 4u;
    } else {
        l.minInterpolationOffset = 0.0f;
        l.maxInterpolationOffset = 0.0f;
        l.subPixelInterpolationOffsetBits = 0u;
    }
    l.maxFramebufferWidth = std::max(4096u, hc.max_framebuffer_width);
    l.maxFramebufferHeight = std::max(4096u, hc.max_framebuffer_height);
    l.maxFramebufferLayers = 256u;
    l.framebufferColorSampleCounts =
        (hc.supported_sample_counts_color != 0u) ? hc.supported_sample_counts_color
                                                 : (VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT);
    l.framebufferDepthSampleCounts =
        (hc.supported_sample_counts_depth != 0u) ? hc.supported_sample_counts_depth
                                                 : (VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT);
    l.framebufferStencilSampleCounts = l.framebufferDepthSampleCounts;
    l.framebufferNoAttachmentsSampleCounts = l.framebufferColorSampleCounts;
    l.maxColorAttachments = std::max(4u, hc.max_color_attachments);
    l.sampledImageColorSampleCounts = l.framebufferColorSampleCounts;
    l.sampledImageIntegerSampleCounts = VK_SAMPLE_COUNT_1_BIT;
    l.sampledImageDepthSampleCounts = l.framebufferDepthSampleCounts;
    l.sampledImageStencilSampleCounts = l.framebufferDepthSampleCounts;
    l.storageImageSampleCounts =
        ((hc.feature_bits & qiv::gfx::kVkFeatShaderStorageImageMultisample) != 0ULL)
            ? (VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT)
            : VK_SAMPLE_COUNT_1_BIT;
    l.maxSampleMaskWords = 1u;
    l.timestampComputeAndGraphics = VK_TRUE;
    l.timestampPeriod = (hc.timestamp_period > 0.0f) ? hc.timestamp_period : 1.0f;
    l.maxClipDistances = 8u;
    l.maxCullDistances = 8u;
    l.maxCombinedClipAndCullDistances = 8u;
    l.discreteQueuePriorities = 2u;
    l.pointSizeRange[0] = 1.0f;
    l.pointSizeRange[1] = ((hc.feature_bits & qiv::gfx::kVkFeatLargePoints) != 0ULL) ? 64.0f : 1.0f;
    l.lineWidthRange[0] = 1.0f;
    l.lineWidthRange[1] = ((hc.feature_bits & qiv::gfx::kVkFeatWideLines) != 0ULL) ? 8.0f : 1.0f;
    l.pointSizeGranularity = 1.0f;
    l.lineWidthGranularity = 1.0f;
    l.optimalBufferCopyOffsetAlignment = 1ULL;
    l.optimalBufferCopyRowPitchAlignment = 1ULL;
    l.nonCoherentAtomSize = std::max<uint64_t>(1ULL, hc.non_coherent_atom_size);
}

[[nodiscard]] constexpr uint32_t compute_max_inline_uniform_total_size(
    uint32_t max_inline_uniform_block_size,
    uint32_t max_descriptor_set_inline_uniform_blocks) noexcept {
    const uint64_t product =
        static_cast<uint64_t>(max_inline_uniform_block_size) *
        static_cast<uint64_t>(max_descriptor_set_inline_uniform_blocks);
    constexpr uint64_t kMaxU32 = static_cast<uint64_t>(std::numeric_limits<uint32_t>::max());
    return static_cast<uint32_t>((product > kMaxU32) ? kMaxU32 : product);
}

inline void populate_vk12_features(
    const QivVkHostCapsPayload& hc,
    VkPhysicalDeviceVulkan12Features& f) noexcept {
    const VkStructureType saved_type = f.sType;
    void* saved_next = f.pNext;
    std::memset(&f, 0, sizeof(f));
    f.sType = saved_type;
    f.pNext = saved_next;
    auto b12 = [&hc](uint64_t m) noexcept -> VkBool32 {
        return ((hc.vk12_feature_bits & m) != 0ULL) ? VK_TRUE : VK_FALSE;
    };
    f.samplerMirrorClampToEdge = b12(qiv::gfx::kVk12FeatSamplerMirrorClampToEdge);
    f.drawIndirectCount = b12(qiv::gfx::kVk12FeatDrawIndirectCount);
    f.storageBuffer8BitAccess = b12(qiv::gfx::kVk12FeatStorageBuffer8BitAccess);
    f.uniformAndStorageBuffer8BitAccess = b12(qiv::gfx::kVk12FeatUniformAndStorageBuffer8Bit);
    f.storagePushConstant8 = b12(qiv::gfx::kVk12FeatStoragePushConstant8);
    f.shaderFloat16 = b12(qiv::gfx::kVk12FeatShaderFloat16);
    f.shaderInt8 = b12(qiv::gfx::kVk12FeatShaderInt8);
    // VkDescriptorSetLayoutBindingFlagsCreateInfo and mandatory Vulkan 1.2 descriptorIndexing
    // sub-features are unbacked on the wire/decoder (dEQP-VK.info.device_mandatory_features).
    f.descriptorIndexing = VK_FALSE;
    f.runtimeDescriptorArray = VK_FALSE;
    // SamplerReductionModeCreateInfo is unbacked on the wire/decoder.
    f.samplerFilterMinmax = VK_FALSE;
    f.scalarBlockLayout = b12(qiv::gfx::kVk12FeatScalarBlockLayout);
    f.imagelessFramebuffer = b12(qiv::gfx::kVk12FeatImagelessFramebuffer);
    f.uniformBufferStandardLayout = b12(qiv::gfx::kVk12FeatUniformBufferStandardLayout);
    f.shaderSubgroupExtendedTypes = b12(qiv::gfx::kVk12FeatShaderSubgroupExtendedTypes);
    f.separateDepthStencilLayouts = b12(qiv::gfx::kVk12FeatSeparateDepthStencilLayouts);
    f.hostQueryReset = b12(qiv::gfx::kVk12FeatHostQueryReset);
    f.timelineSemaphore = b12(qiv::gfx::kVk12FeatTimelineSemaphore);
    f.vulkanMemoryModel = b12(qiv::gfx::kVk12FeatVulkanMemoryModel);
    f.vulkanMemoryModelDeviceScope = b12(qiv::gfx::kVk12FeatVulkanMemoryModelDeviceScope);
    f.subgroupBroadcastDynamicId = b12(qiv::gfx::kVk12FeatSubgroupBroadcastDynamicId);
    f.bufferDeviceAddress = b12(qiv::gfx::kVk12FeatBufferDeviceAddress);
}

inline void populate_vk13_features(
    const QivVkHostCapsPayload& hc,
    VkPhysicalDeviceVulkan13Features& f) noexcept {
    const VkStructureType saved_type = f.sType;
    void* saved_next = f.pNext;
    std::memset(&f, 0, sizeof(f));
    f.sType = saved_type;
    f.pNext = saved_next;
    auto b13 = [&hc](uint64_t m) noexcept -> VkBool32 {
        return ((hc.vk13_feature_bits & m) != 0ULL) ? VK_TRUE : VK_FALSE;
    };
    f.robustImageAccess = b13(qiv::gfx::kVk13FeatRobustImageAccess);
    f.inlineUniformBlock = b13(qiv::gfx::kVk13FeatInlineUniformBlock);
    // UPDATE_AFTER_BIND inline uniform block remains unbacked.
    f.descriptorBindingInlineUniformBlockUpdateAfterBind = VK_FALSE;
    f.pipelineCreationCacheControl = b13(qiv::gfx::kVk13FeatPipelineCreationCacheControl);
    f.privateData = VK_TRUE;
    f.shaderDemoteToHelperInvocation = b13(qiv::gfx::kVk13FeatShaderDemoteToHelperInvocation);
    f.shaderTerminateInvocation = b13(qiv::gfx::kVk13FeatShaderTerminateInvocation);
    f.subgroupSizeControl = b13(qiv::gfx::kVk13FeatSubgroupSizeControl);
    f.computeFullSubgroups = b13(qiv::gfx::kVk13FeatComputeFullSubgroups);
    f.synchronization2 = b13(qiv::gfx::kVk13FeatSynchronization2);
    // ASTC_HDR (*_SFLOAT_BLOCK) formats are unsupported by compute_format_properties.
    f.textureCompressionASTC_HDR = VK_FALSE;
    f.shaderZeroInitializeWorkgroupMemory = b13(qiv::gfx::kVk13FeatShaderZeroInitializeWorkgroupMem);
    f.dynamicRendering = b13(qiv::gfx::kVk13FeatDynamicRendering);
    f.shaderIntegerDotProduct = b13(qiv::gfx::kVk13FeatShaderIntegerDotProduct);
    f.maintenance4 = b13(qiv::gfx::kVk13FeatMaintenance4);
}

inline void populate_vk13_properties(
    const QivVkHostCapsPayload& hc,
    const VkPhysicalDeviceLimits& limits,
    VkPhysicalDeviceVulkan13Properties& p13) noexcept {
    const VkStructureType saved_type = p13.sType;
    void* saved_next = p13.pNext;
    std::memset(&p13, 0, sizeof(p13));
    p13.sType = saved_type;
    p13.pNext = saved_next;
    const uint32_t subgroup_sz = (hc.subgroup_size != 0u) ? hc.subgroup_size : 32u;
    const uint64_t max_mem_alloc =
        std::max<uint64_t>(hc.device_local_heap_bytes, 1ULL << 30);
    p13.minSubgroupSize = subgroup_sz;
    p13.maxSubgroupSize = subgroup_sz;
    p13.maxComputeWorkgroupSubgroups = 32u;
    p13.requiredSubgroupSizeStages =
        ((hc.vk13_feature_bits & qiv::gfx::kVk13FeatSubgroupSizeControl) != 0ULL)
            ? static_cast<VkShaderStageFlags>(VK_SHADER_STAGE_COMPUTE_BIT)
            : 0u;
    p13.maxInlineUniformBlockSize = std::max(256u, hc.max_inline_uniform_block_size);
    p13.maxPerStageDescriptorInlineUniformBlocks =
        std::max(4u, hc.max_per_stage_descriptor_inline_uniform_blocks);
    p13.maxPerStageDescriptorUpdateAfterBindInlineUniformBlocks =
        p13.maxPerStageDescriptorInlineUniformBlocks;
    p13.maxDescriptorSetInlineUniformBlocks =
        std::max(4u, hc.max_descriptor_set_inline_uniform_blocks);
    p13.maxDescriptorSetUpdateAfterBindInlineUniformBlocks =
        p13.maxDescriptorSetInlineUniformBlocks;
    p13.maxInlineUniformTotalSize = compute_max_inline_uniform_total_size(
        p13.maxInlineUniformBlockSize,
        p13.maxDescriptorSetInlineUniformBlocks);
    p13.storageTexelBufferOffsetAlignmentBytes = limits.minTexelBufferOffsetAlignment;
    p13.uniformTexelBufferOffsetAlignmentBytes = limits.minTexelBufferOffsetAlignment;
    p13.maxBufferSize = max_mem_alloc;
}

inline void fill_driver_properties(
    uint32_t vendor_id,
    uint32_t /*api_version*/,
    VkDriverId& out_driver_id,
    char (&out_name)[VK_MAX_DRIVER_NAME_SIZE],
    char (&out_info)[VK_MAX_DRIVER_INFO_SIZE],
    VkConformanceVersion& out_conformance) noexcept {
    const bool is_qualcomm = (vendor_id == 0x5143u);
    out_driver_id = is_qualcomm ? VK_DRIVER_ID_QUALCOMM_PROPRIETARY : VK_DRIVER_ID_GOOGLE_SWIFTSHADER;
    std::memset(out_name, 0, VK_MAX_DRIVER_NAME_SIZE);
    std::memset(out_info, 0, VK_MAX_DRIVER_INFO_SIZE);
    std::snprintf(
        out_name,
        VK_MAX_DRIVER_NAME_SIZE,
        "%s",
        is_qualcomm ? "Qualcomm Technologies Inc. Adreno Vulkan Driver"
                    : "QivPlayer");
    std::snprintf(out_info, VK_MAX_DRIVER_INFO_SIZE, "%s", "QivPlayer Paravirtual ICD");
    // Unsubmitted Khronos Vulkan CTS drivers MUST report conformanceVersion {0, 0, 0, 0}.
    out_conformance = {0u, 0u, 0u, 0u};
}

} // namespace qiv::vk
