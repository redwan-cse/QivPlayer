// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "gfx/vulkan_resource_table.hpp"
#include <qiv/gfx/vk_wire_codec.hpp>

#include <cstdint>
#include <mutex>

namespace qiv::gfx {

// Sanitizes guest swapchain present layouts (VK_IMAGE_LAYOUT_PRESENT_SRC_KHR /
// VK_IMAGE_LAYOUT_SHARED_PRESENT_KHR) to VK_IMAGE_LAYOUT_GENERAL for host images
// because the host VkDevice does not enable VK_KHR_swapchain.
[[nodiscard]] uint32_t sanitize_guest_image_layout(uint32_t guest_layout) noexcept;

// Task 5 wire opcode handlers called by VulkanWireDecoder::Impl.
// Caller holds table_lock (table.mutex()); pool/image waits temporarily release table_lock.
[[nodiscard]] VkResult handle_cmd_buffer_blob(
    VulkanResourceTable& table,
    std::unique_lock<std::mutex>& table_lock,
    VkWireReader& reader);

[[nodiscard]] VkResult handle_queue_submit(
    VulkanResourceTable& table,
    std::unique_lock<std::mutex>& table_lock,
    VkWireReader& reader,
    uint64_t sync_id);

[[nodiscard]] VkResult handle_queue_submit2(
    VulkanResourceTable& table,
    std::unique_lock<std::mutex>& table_lock,
    VkWireReader& reader,
    uint64_t sync_id);

[[nodiscard]] VkResult handle_signal_release_android_image(
    VulkanResourceTable& table,
    std::unique_lock<std::mutex>& table_lock,
    VkWireReader& reader,
    uint64_t sync_id);

[[nodiscard]] VkResult handle_acquire_android_image(
    VulkanResourceTable& table,
    std::unique_lock<std::mutex>& table_lock,
    VkWireReader& reader,
    uint64_t sync_id);

// Drains FIFO-parked queue submissions whose timeline wait conditions are now satisfied.
[[nodiscard]] VkResult drain_parked_submits(
    VulkanResourceTable& table,
    std::unique_lock<std::mutex>& table_lock);

} // namespace qiv::gfx
