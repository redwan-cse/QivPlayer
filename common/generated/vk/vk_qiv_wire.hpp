// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Auto-generated from Khronos vk.xml by tools/gen_vk_codecs.py — DO NOT HAND-EDIT.
#pragma once

#include "vk_qiv_opcodes.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

struct QivVkPacketHeader {
    uint32_t opcode;
    uint32_t packet_len;
    uint64_t sync_id;
};

static_assert(sizeof(QivVkPacketHeader) == 16u, "QivVkPacketHeader must be 16 bytes");

namespace qiv::gfx {

inline constexpr uint32_t kMaxVkPacketBytes = 16777216u;

[[nodiscard]] inline bool validate_vk_packet_header(
    const uint8_t* buf,
    size_t len,
    QivVkPacketHeader& out) noexcept {
    if (buf == nullptr || len < sizeof(QivVkPacketHeader)) {
        return false;
    }
    std::memcpy(&out, buf, sizeof(out));
    if (!qiv_vk_opcode_is_valid(out.opcode)) {
        return false;
    }
    if (out.packet_len < sizeof(QivVkPacketHeader) ||
        out.packet_len > kMaxVkPacketBytes ||
        out.packet_len > len) {
        return false;
    }
    return true;
}

#ifdef VULKAN_H_
struct QivVkDispatchTable {
    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
    PFN_vkEnumerateInstanceVersion vkEnumerateInstanceVersion = nullptr;
    PFN_vkCreateInstance vkCreateInstance = nullptr;
    PFN_vkDestroyInstance vkDestroyInstance = nullptr;
    PFN_vkEnumeratePhysicalDevices vkEnumeratePhysicalDevices = nullptr;
    PFN_vkGetPhysicalDeviceProperties2 vkGetPhysicalDeviceProperties2 = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties vkGetPhysicalDeviceQueueFamilyProperties = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties vkGetPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties vkEnumerateDeviceExtensionProperties = nullptr;
    PFN_vkCreateDevice vkCreateDevice = nullptr;
    PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr = nullptr;
    PFN_vkDestroyDevice vkDestroyDevice = nullptr;
    PFN_vkGetDeviceQueue vkGetDeviceQueue = nullptr;
    PFN_vkDeviceWaitIdle vkDeviceWaitIdle = nullptr;
    PFN_vkGetMemoryWin32HandlePropertiesKHR vkGetMemoryWin32HandlePropertiesKHR = nullptr;
    PFN_vkCreateImage vkCreateImage = nullptr;
    PFN_vkDestroyImage vkDestroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements vkGetImageMemoryRequirements = nullptr;
    PFN_vkAllocateMemory vkAllocateMemory = nullptr;
    PFN_vkFreeMemory vkFreeMemory = nullptr;
    PFN_vkBindImageMemory vkBindImageMemory = nullptr;
    PFN_vkCreateImageView vkCreateImageView = nullptr;
    PFN_vkDestroyImageView vkDestroyImageView = nullptr;
    PFN_vkCreateRenderPass vkCreateRenderPass = nullptr;
    PFN_vkDestroyRenderPass vkDestroyRenderPass = nullptr;
    PFN_vkCreateFramebuffer vkCreateFramebuffer = nullptr;
    PFN_vkDestroyFramebuffer vkDestroyFramebuffer = nullptr;
    PFN_vkCreateCommandPool vkCreateCommandPool = nullptr;
    PFN_vkDestroyCommandPool vkDestroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers vkAllocateCommandBuffers = nullptr;
    PFN_vkFreeCommandBuffers vkFreeCommandBuffers = nullptr;
    PFN_vkBeginCommandBuffer vkBeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer vkEndCommandBuffer = nullptr;
    PFN_vkCmdPipelineBarrier vkCmdPipelineBarrier = nullptr;
    PFN_vkCmdBeginRenderPass vkCmdBeginRenderPass = nullptr;
    PFN_vkCmdEndRenderPass vkCmdEndRenderPass = nullptr;
    PFN_vkCmdClearAttachments vkCmdClearAttachments = nullptr;
    PFN_vkCreateFence vkCreateFence = nullptr;
    PFN_vkDestroyFence vkDestroyFence = nullptr;
    PFN_vkWaitForFences vkWaitForFences = nullptr;
    PFN_vkResetFences vkResetFences = nullptr;
    PFN_vkQueueSubmit vkQueueSubmit = nullptr;

    [[nodiscard]] bool load_instance(VkInstance inst) noexcept {
        if (vkGetInstanceProcAddr == nullptr || inst == VK_NULL_HANDLE) {
            return false;
        }
        bool ok = true;
        vkDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(vkGetInstanceProcAddr(inst, "vkDestroyInstance")); ok &= (vkDestroyInstance != nullptr);
        vkEnumeratePhysicalDevices = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(vkGetInstanceProcAddr(inst, "vkEnumeratePhysicalDevices")); ok &= (vkEnumeratePhysicalDevices != nullptr);
        vkGetPhysicalDeviceProperties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(vkGetInstanceProcAddr(inst, "vkGetPhysicalDeviceProperties2")); ok &= (vkGetPhysicalDeviceProperties2 != nullptr);
        vkGetPhysicalDeviceQueueFamilyProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(vkGetInstanceProcAddr(inst, "vkGetPhysicalDeviceQueueFamilyProperties")); ok &= (vkGetPhysicalDeviceQueueFamilyProperties != nullptr);
        vkGetPhysicalDeviceMemoryProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(vkGetInstanceProcAddr(inst, "vkGetPhysicalDeviceMemoryProperties")); ok &= (vkGetPhysicalDeviceMemoryProperties != nullptr);
        vkEnumerateDeviceExtensionProperties = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(vkGetInstanceProcAddr(inst, "vkEnumerateDeviceExtensionProperties")); ok &= (vkEnumerateDeviceExtensionProperties != nullptr);
        vkCreateDevice = reinterpret_cast<PFN_vkCreateDevice>(vkGetInstanceProcAddr(inst, "vkCreateDevice")); ok &= (vkCreateDevice != nullptr);
        vkGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(vkGetInstanceProcAddr(inst, "vkGetDeviceProcAddr")); ok &= (vkGetDeviceProcAddr != nullptr);
        return ok;
    }

    [[nodiscard]] bool load_device(VkDevice dev) noexcept {
        if (vkGetDeviceProcAddr == nullptr || dev == VK_NULL_HANDLE) {
            return false;
        }
        bool ok = true;
        vkDestroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(vkGetDeviceProcAddr(dev, "vkDestroyDevice")); ok &= (vkDestroyDevice != nullptr);
        vkGetDeviceQueue = reinterpret_cast<PFN_vkGetDeviceQueue>(vkGetDeviceProcAddr(dev, "vkGetDeviceQueue")); ok &= (vkGetDeviceQueue != nullptr);
        vkDeviceWaitIdle = reinterpret_cast<PFN_vkDeviceWaitIdle>(vkGetDeviceProcAddr(dev, "vkDeviceWaitIdle")); ok &= (vkDeviceWaitIdle != nullptr);
        vkGetMemoryWin32HandlePropertiesKHR = reinterpret_cast<PFN_vkGetMemoryWin32HandlePropertiesKHR>(vkGetDeviceProcAddr(dev, "vkGetMemoryWin32HandlePropertiesKHR")); ok &= (vkGetMemoryWin32HandlePropertiesKHR != nullptr);
        vkCreateImage = reinterpret_cast<PFN_vkCreateImage>(vkGetDeviceProcAddr(dev, "vkCreateImage")); ok &= (vkCreateImage != nullptr);
        vkDestroyImage = reinterpret_cast<PFN_vkDestroyImage>(vkGetDeviceProcAddr(dev, "vkDestroyImage")); ok &= (vkDestroyImage != nullptr);
        vkGetImageMemoryRequirements = reinterpret_cast<PFN_vkGetImageMemoryRequirements>(vkGetDeviceProcAddr(dev, "vkGetImageMemoryRequirements")); ok &= (vkGetImageMemoryRequirements != nullptr);
        vkAllocateMemory = reinterpret_cast<PFN_vkAllocateMemory>(vkGetDeviceProcAddr(dev, "vkAllocateMemory")); ok &= (vkAllocateMemory != nullptr);
        vkFreeMemory = reinterpret_cast<PFN_vkFreeMemory>(vkGetDeviceProcAddr(dev, "vkFreeMemory")); ok &= (vkFreeMemory != nullptr);
        vkBindImageMemory = reinterpret_cast<PFN_vkBindImageMemory>(vkGetDeviceProcAddr(dev, "vkBindImageMemory")); ok &= (vkBindImageMemory != nullptr);
        vkCreateImageView = reinterpret_cast<PFN_vkCreateImageView>(vkGetDeviceProcAddr(dev, "vkCreateImageView")); ok &= (vkCreateImageView != nullptr);
        vkDestroyImageView = reinterpret_cast<PFN_vkDestroyImageView>(vkGetDeviceProcAddr(dev, "vkDestroyImageView")); ok &= (vkDestroyImageView != nullptr);
        vkCreateRenderPass = reinterpret_cast<PFN_vkCreateRenderPass>(vkGetDeviceProcAddr(dev, "vkCreateRenderPass")); ok &= (vkCreateRenderPass != nullptr);
        vkDestroyRenderPass = reinterpret_cast<PFN_vkDestroyRenderPass>(vkGetDeviceProcAddr(dev, "vkDestroyRenderPass")); ok &= (vkDestroyRenderPass != nullptr);
        vkCreateFramebuffer = reinterpret_cast<PFN_vkCreateFramebuffer>(vkGetDeviceProcAddr(dev, "vkCreateFramebuffer")); ok &= (vkCreateFramebuffer != nullptr);
        vkDestroyFramebuffer = reinterpret_cast<PFN_vkDestroyFramebuffer>(vkGetDeviceProcAddr(dev, "vkDestroyFramebuffer")); ok &= (vkDestroyFramebuffer != nullptr);
        vkCreateCommandPool = reinterpret_cast<PFN_vkCreateCommandPool>(vkGetDeviceProcAddr(dev, "vkCreateCommandPool")); ok &= (vkCreateCommandPool != nullptr);
        vkDestroyCommandPool = reinterpret_cast<PFN_vkDestroyCommandPool>(vkGetDeviceProcAddr(dev, "vkDestroyCommandPool")); ok &= (vkDestroyCommandPool != nullptr);
        vkAllocateCommandBuffers = reinterpret_cast<PFN_vkAllocateCommandBuffers>(vkGetDeviceProcAddr(dev, "vkAllocateCommandBuffers")); ok &= (vkAllocateCommandBuffers != nullptr);
        vkFreeCommandBuffers = reinterpret_cast<PFN_vkFreeCommandBuffers>(vkGetDeviceProcAddr(dev, "vkFreeCommandBuffers")); ok &= (vkFreeCommandBuffers != nullptr);
        vkBeginCommandBuffer = reinterpret_cast<PFN_vkBeginCommandBuffer>(vkGetDeviceProcAddr(dev, "vkBeginCommandBuffer")); ok &= (vkBeginCommandBuffer != nullptr);
        vkEndCommandBuffer = reinterpret_cast<PFN_vkEndCommandBuffer>(vkGetDeviceProcAddr(dev, "vkEndCommandBuffer")); ok &= (vkEndCommandBuffer != nullptr);
        vkCmdPipelineBarrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(vkGetDeviceProcAddr(dev, "vkCmdPipelineBarrier")); ok &= (vkCmdPipelineBarrier != nullptr);
        vkCmdBeginRenderPass = reinterpret_cast<PFN_vkCmdBeginRenderPass>(vkGetDeviceProcAddr(dev, "vkCmdBeginRenderPass")); ok &= (vkCmdBeginRenderPass != nullptr);
        vkCmdEndRenderPass = reinterpret_cast<PFN_vkCmdEndRenderPass>(vkGetDeviceProcAddr(dev, "vkCmdEndRenderPass")); ok &= (vkCmdEndRenderPass != nullptr);
        vkCmdClearAttachments = reinterpret_cast<PFN_vkCmdClearAttachments>(vkGetDeviceProcAddr(dev, "vkCmdClearAttachments")); ok &= (vkCmdClearAttachments != nullptr);
        vkCreateFence = reinterpret_cast<PFN_vkCreateFence>(vkGetDeviceProcAddr(dev, "vkCreateFence")); ok &= (vkCreateFence != nullptr);
        vkDestroyFence = reinterpret_cast<PFN_vkDestroyFence>(vkGetDeviceProcAddr(dev, "vkDestroyFence")); ok &= (vkDestroyFence != nullptr);
        vkWaitForFences = reinterpret_cast<PFN_vkWaitForFences>(vkGetDeviceProcAddr(dev, "vkWaitForFences")); ok &= (vkWaitForFences != nullptr);
        vkResetFences = reinterpret_cast<PFN_vkResetFences>(vkGetDeviceProcAddr(dev, "vkResetFences")); ok &= (vkResetFences != nullptr);
        vkQueueSubmit = reinterpret_cast<PFN_vkQueueSubmit>(vkGetDeviceProcAddr(dev, "vkQueueSubmit")); ok &= (vkQueueSubmit != nullptr);
        return ok;
    }
};
#endif // VULKAN_H_

} // namespace qiv::gfx
