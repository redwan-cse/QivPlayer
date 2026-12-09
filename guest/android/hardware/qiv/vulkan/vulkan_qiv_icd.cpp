// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Android Vendor Vulkan 1.3 HAL ICD (/vendor/lib64/hw/vulkan.qiv.so).
// Implements hwvulkan_module_t / vk_icdGetInstanceProcAddr, VK_ANDROID_native_buffer,
// VK_KHR_timeline_semaphore, and ASTC/ETC2 compressed texture advertising routed to
// host VulkanBackend + TextureTranscoder over /dev/qiv_asg.

#include "resource_tracker_qiv.hpp"
#include "../gl/qiv_gpu_identity.hpp"

#include <hardware/hardware.h>
#include <hardware/hwvulkan.h>
#include <log/log.h>
#include <sys/system_properties.h>
#include <vulkan/vk_android_native_buffer.h>
#include <vulkan/vk_icd.h>
#include <vulkan/vulkan.h>

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <new>
#include <vector>

#include "qiv_asg_client.hpp"

#define QIV_VK_EXPORT __attribute__((visibility("default")))

namespace {

struct QivVkPhysicalDeviceObj;

struct QivVkPhysicalDeviceObj {
    hwvulkan_dispatch_t dispatch;
    struct QivVkInstanceObj* instance;
};

struct QivVkInstanceObj {
    hwvulkan_dispatch_t dispatch;
    uint32_t api_version;
    QivVkPhysicalDeviceObj phys;
};

struct QivVkQueueObj {
    hwvulkan_dispatch_t dispatch;
    uint32_t family_index;
    uint32_t queue_index;
};

struct QivVkCmdBufferObj;

struct QivVkDeviceObj {
    hwvulkan_dispatch_t dispatch;
    QivVkPhysicalDeviceObj* phys;
    QivVkQueueObj queue;
    qiv::vk::QivVkResourceTracker tracker;
    std::atomic<uint64_t> next_sync_id{1ULL};
    std::mutex cmd_buf_mutex;
    std::vector<QivVkCmdBufferObj*> live_cmd_buffers;
};

struct QivVkCmdBufferObj {
    hwvulkan_dispatch_t dispatch;
    QivVkDeviceObj* device;
};

// Android libvulkan loader provides VK_KHR_surface / VK_KHR_android_surface / VK_KHR_swapchain itself.
constexpr VkExtensionProperties kInstanceExtensions[] = {
    {VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME, 2u},
    {VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME, 1u},
    {VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME, 1u},
    {VK_KHR_EXTERNAL_FENCE_CAPABILITIES_EXTENSION_NAME, 1u},
    {VK_KHR_DEVICE_GROUP_CREATION_EXTENSION_NAME, 1u},
};

// Advertise strictly extensions backed by real vulkan.qiv.so entrypoints (never fake Vulkan 1.2/1.3 features).
constexpr VkExtensionProperties kDeviceExtensions[] = {
    {VK_ANDROID_NATIVE_BUFFER_EXTENSION_NAME, VK_ANDROID_NATIVE_BUFFER_SPEC_VERSION},
    {VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME, 3u},
    {VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME, 1u},
    {VK_KHR_BIND_MEMORY_2_EXTENSION_NAME, 1u},
    {VK_KHR_MAINTENANCE_1_EXTENSION_NAME, 2u},
};

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkEnumerateInstanceVersion(uint32_t* pApiVersion) {
    if (pApiVersion == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    *pApiVersion = qiv::vk::default_qiv_vk_caps().api_version;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkEnumerateInstanceExtensionProperties(
    const char* /*pLayerName*/,
    uint32_t* pPropertyCount,
    VkExtensionProperties* pProperties) {
    if (pPropertyCount == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    constexpr uint32_t kCount = sizeof(kInstanceExtensions) / sizeof(kInstanceExtensions[0]);
    if (pProperties == nullptr) {
        *pPropertyCount = kCount;
        return VK_SUCCESS;
    }
    const uint32_t copy_n = (*pPropertyCount < kCount) ? *pPropertyCount : kCount;
    std::memcpy(pProperties, kInstanceExtensions, copy_n * sizeof(VkExtensionProperties));
    *pPropertyCount = copy_n;
    return (copy_n < kCount) ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateInstance(
    const VkInstanceCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkInstance* pInstance) {
    if (pInstance == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    auto* obj = new (std::nothrow) QivVkInstanceObj{};
    if (obj == nullptr) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    obj->dispatch.magic = HWVULKAN_DISPATCH_MAGIC;
    obj->api_version = (pCreateInfo != nullptr && pCreateInfo->pApplicationInfo != nullptr &&
                        pCreateInfo->pApplicationInfo->apiVersion != 0u)
                           ? pCreateInfo->pApplicationInfo->apiVersion
                           : qiv::vk::default_qiv_vk_caps().api_version;
    obj->phys.dispatch.magic = HWVULKAN_DISPATCH_MAGIC;
    obj->phys.instance = obj;
    *pInstance = reinterpret_cast<VkInstance>(obj);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyInstance(
    VkInstance instance,
    const VkAllocationCallbacks* /*pAllocator*/) {
    delete reinterpret_cast<QivVkInstanceObj*>(instance);
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkEnumeratePhysicalDevices(
    VkInstance instance,
    uint32_t* pPhysicalDeviceCount,
    VkPhysicalDevice* pPhysicalDevices) {
    auto* inst = reinterpret_cast<QivVkInstanceObj*>(instance);
    if (inst == nullptr || pPhysicalDeviceCount == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (pPhysicalDevices == nullptr) {
        *pPhysicalDeviceCount = 1u;
        return VK_SUCCESS;
    }
    if (*pPhysicalDeviceCount == 0u) {
        return VK_INCOMPLETE;
    }
    pPhysicalDevices[0] = reinterpret_cast<VkPhysicalDevice>(&inst->phys);
    *pPhysicalDeviceCount = 1u;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkEnumeratePhysicalDeviceGroups(
    VkInstance instance,
    uint32_t* pPhysicalDeviceGroupCount,
    VkPhysicalDeviceGroupProperties* pPhysicalDeviceGroupProperties) {
    auto* inst = reinterpret_cast<QivVkInstanceObj*>(instance);
    if (inst == nullptr || pPhysicalDeviceGroupCount == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (pPhysicalDeviceGroupProperties == nullptr) {
        *pPhysicalDeviceGroupCount = 1u;
        return VK_SUCCESS;
    }
    if (*pPhysicalDeviceGroupCount == 0u) {
        return VK_INCOMPLETE;
    }
    pPhysicalDeviceGroupProperties[0].physicalDeviceCount = 1u;
    pPhysicalDeviceGroupProperties[0].physicalDevices[0] = reinterpret_cast<VkPhysicalDevice>(&inst->phys);
    pPhysicalDeviceGroupProperties[0].subsetAllocation = VK_FALSE;
    *pPhysicalDeviceGroupCount = 1u;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceProperties(
    VkPhysicalDevice /*physicalDevice*/,
    VkPhysicalDeviceProperties* pProperties) {
    if (pProperties == nullptr) {
        return;
    }
    std::memset(pProperties, 0, sizeof(*pProperties));
    const auto caps = qiv::vk::default_qiv_vk_caps();
    pProperties->apiVersion = caps.api_version;
    pProperties->driverVersion = caps.driver_version;
    pProperties->vendorID = caps.vendor_id;
    pProperties->deviceID = caps.device_id;
    pProperties->deviceType = VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU;
    std::strncpy(pProperties->deviceName, "QivPlayer Virtual Vulkan 1.3 GPU", VK_MAX_PHYSICAL_DEVICE_NAME_SIZE - 1u);

    auto read_gpu_prop = [](const char* vendor_prop, const char* boot_prop) -> std::string {
        char buf[PROP_VALUE_MAX]{};
        if (__system_property_get(vendor_prop, buf) > 0 && buf[0] != '\0') {
            return qiv::gfx::decode_qiv_boot_gpu_string(buf);
        }
        if (__system_property_get(boot_prop, buf) > 0 && buf[0] != '\0') {
            return qiv::gfx::decode_qiv_boot_gpu_string(buf);
        }
        return {};
    };
    const std::string gpu_vendor = read_gpu_prop("ro.vendor.qiv_gpu_vendor", "ro.boot.qiv_gpu_vendor");
    const std::string gpu_renderer = read_gpu_prop("ro.vendor.qiv_gpu_renderer", "ro.boot.qiv_gpu_renderer");
    if (const auto tier = qiv::gfx::lookup_adreno_tier_metadata(gpu_renderer); tier.has_value()) {
        pProperties->vendorID = tier->vulkan_vendor_id;
        pProperties->deviceID = tier->vulkan_device_id;
        pProperties->driverVersion = tier->vulkan_driver_version;
        std::memset(pProperties->deviceName, 0, sizeof(pProperties->deviceName));
        std::strncpy(pProperties->deviceName, tier->gl_renderer, VK_MAX_PHYSICAL_DEVICE_NAME_SIZE - 1u);
    } else {
        if (!gpu_renderer.empty()) {
            std::memset(pProperties->deviceName, 0, sizeof(pProperties->deviceName));
            std::strncpy(pProperties->deviceName, gpu_renderer.c_str(), VK_MAX_PHYSICAL_DEVICE_NAME_SIZE - 1u);
        }
        if (!gpu_vendor.empty() || !gpu_renderer.empty()) {
            pProperties->vendorID = qiv::gfx::infer_vulkan_vendor_id(gpu_vendor, gpu_renderer, caps.vendor_id);
        }
    }
    pProperties->limits.maxImageDimension2D = 8192u;
    pProperties->limits.maxImageDimension3D = 2048u;
    pProperties->limits.maxImageDimensionCube = 8192u;
    pProperties->limits.maxUniformBufferRange = 65536u;
    pProperties->limits.maxStorageBufferRange = 134217728u;
    pProperties->limits.maxBoundDescriptorSets = 8u;
    pProperties->limits.maxColorAttachments = 8u;
    pProperties->limits.maxFramebufferWidth = 8192u;
    pProperties->limits.maxFramebufferHeight = 8192u;
    pProperties->limits.maxFramebufferLayers = 256u;
    pProperties->limits.framebufferColorSampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
    pProperties->limits.framebufferDepthSampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
    pProperties->limits.maxComputeWorkGroupInvocations = 1024u;
    pProperties->limits.maxComputeWorkGroupSize[0] = 1024u;
    pProperties->limits.maxComputeWorkGroupSize[1] = 1024u;
    pProperties->limits.maxComputeWorkGroupSize[2] = 64u;
    pProperties->limits.timestampPeriod = 1.0f;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceProperties2(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceProperties2* pProperties) {
    if (pProperties == nullptr) {
        return;
    }
    qiv_vkGetPhysicalDeviceProperties(physicalDevice, &pProperties->properties);
    for (auto* next = static_cast<VkBaseOutStructure*>(pProperties->pNext);
         next != nullptr;
         next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES) {
            auto* dp = reinterpret_cast<VkPhysicalDeviceDriverProperties*>(next);
            const bool is_qualcomm = (pProperties->properties.vendorID == 0x5143u);
            dp->driverID = is_qualcomm
                               ? VK_DRIVER_ID_QUALCOMM_PROPRIETARY
                               : VK_DRIVER_ID_GOOGLE_SWIFTSHADER;
            std::memset(dp->driverName, 0, sizeof(dp->driverName));
            std::memset(dp->driverInfo, 0, sizeof(dp->driverInfo));
            std::strncpy(dp->driverName,
                         is_qualcomm ? "Qualcomm Technologies Inc. Adreno Vulkan Driver"
                                     : "QivPlayer Virtual Vulkan Driver",
                         VK_MAX_DRIVER_NAME_SIZE - 1u);
            std::strncpy(dp->driverInfo, "QivPlayer Paravirtual ICD", VK_MAX_DRIVER_INFO_SIZE - 1u);
            dp->conformanceVersion = {1u, 3u, 0u, 0u};
        }
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceFeatures(
    VkPhysicalDevice /*physicalDevice*/,
    VkPhysicalDeviceFeatures* pFeatures) {
    if (pFeatures == nullptr) {
        return;
    }
    std::memset(pFeatures, 0, sizeof(*pFeatures));
    const auto caps = qiv::vk::default_qiv_vk_caps();
    pFeatures->textureCompressionETC2 = caps.supports_etc2 ? VK_TRUE : VK_FALSE;
    pFeatures->textureCompressionASTC_LDR = caps.supports_astc_ldr ? VK_TRUE : VK_FALSE;
    pFeatures->textureCompressionBC = VK_TRUE;
    pFeatures->independentBlend = VK_TRUE;
    pFeatures->samplerAnisotropy = VK_TRUE;
    pFeatures->fragmentStoresAndAtomics = VK_TRUE;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceFeatures2(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceFeatures2* pFeatures) {
    if (pFeatures == nullptr) {
        return;
    }
    qiv_vkGetPhysicalDeviceFeatures(physicalDevice, &pFeatures->features);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceQueueFamilyProperties(
    VkPhysicalDevice /*physicalDevice*/,
    uint32_t* pQueueFamilyPropertyCount,
    VkQueueFamilyProperties* pQueueFamilyProperties) {
    if (pQueueFamilyPropertyCount == nullptr) {
        return;
    }
    if (pQueueFamilyProperties == nullptr) {
        *pQueueFamilyPropertyCount = 1u;
        return;
    }
    if (*pQueueFamilyPropertyCount >= 1u) {
        pQueueFamilyProperties[0].queueFlags =
            VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
        pQueueFamilyProperties[0].queueCount = 1u;
        pQueueFamilyProperties[0].timestampValidBits = 64u;
        pQueueFamilyProperties[0].minImageTransferGranularity = {1u, 1u, 1u};
        *pQueueFamilyPropertyCount = 1u;
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceMemoryProperties(
    VkPhysicalDevice /*physicalDevice*/,
    VkPhysicalDeviceMemoryProperties* pMemoryProperties) {
    if (pMemoryProperties == nullptr) {
        return;
    }
    std::memset(pMemoryProperties, 0, sizeof(*pMemoryProperties));
    pMemoryProperties->memoryHeapCount = 1u;
    pMemoryProperties->memoryHeaps[0].size = 2ULL * 1024ULL * 1024ULL * 1024ULL;
    pMemoryProperties->memoryHeaps[0].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
    pMemoryProperties->memoryTypeCount = 2u;
    pMemoryProperties->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    pMemoryProperties->memoryTypes[0].heapIndex = 0u;
    pMemoryProperties->memoryTypes[1].propertyFlags =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    pMemoryProperties->memoryTypes[1].heapIndex = 0u;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkEnumerateDeviceExtensionProperties(
    VkPhysicalDevice /*physicalDevice*/,
    const char* /*pLayerName*/,
    uint32_t* pPropertyCount,
    VkExtensionProperties* pProperties) {
    if (pPropertyCount == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    constexpr uint32_t kCount = sizeof(kDeviceExtensions) / sizeof(kDeviceExtensions[0]);
    if (pProperties == nullptr) {
        *pPropertyCount = kCount;
        return VK_SUCCESS;
    }
    const uint32_t copy_n = (*pPropertyCount < kCount) ? *pPropertyCount : kCount;
    std::memcpy(pProperties, kDeviceExtensions, copy_n * sizeof(VkExtensionProperties));
    *pPropertyCount = copy_n;
    return (copy_n < kCount) ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceFormatProperties(
    VkPhysicalDevice /*physicalDevice*/,
    VkFormat format,
    VkFormatProperties* pFormatProperties) {
    if (pFormatProperties == nullptr) {
        return;
    }
    std::memset(pFormatProperties, 0, sizeof(*pFormatProperties));
    const VkFormatFeatureFlags sampled =
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
        VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
        VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if (format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_R8G8B8A8_SRGB ||
        format == VK_FORMAT_B8G8R8A8_UNORM) {
        pFormatProperties->optimalTilingFeatures =
            sampled | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
            VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
        pFormatProperties->linearTilingFeatures = sampled;
    } else if ((format >= VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK && format <= VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK) ||
               (format >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && format <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK)) {
        // Advertise strictly the ETC2/ASTC formats transcoded by host TextureTranscoder (BC1/BC3/BC7).
        pFormatProperties->optimalTilingFeatures = sampled;
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceFormatProperties2(
    VkPhysicalDevice physicalDevice,
    VkFormat format,
    VkFormatProperties2* pFormatProperties) {
    if (pFormatProperties != nullptr) {
        qiv_vkGetPhysicalDeviceFormatProperties(physicalDevice, format, &pFormatProperties->formatProperties);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkGetPhysicalDeviceImageFormatProperties(
    VkPhysicalDevice /*physicalDevice*/,
    VkFormat /*format*/,
    VkImageType /*type*/,
    VkImageTiling /*tiling*/,
    VkImageUsageFlags /*usage*/,
    VkImageCreateFlags /*flags*/,
    VkImageFormatProperties* pImageFormatProperties) {
    if (pImageFormatProperties == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    std::memset(pImageFormatProperties, 0, sizeof(*pImageFormatProperties));
    pImageFormatProperties->maxExtent = {8192u, 8192u, 1u};
    pImageFormatProperties->maxMipLevels = 14u;
    pImageFormatProperties->maxArrayLayers = 256u;
    pImageFormatProperties->sampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
    pImageFormatProperties->maxResourceSize = 1ULL << 30;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkGetPhysicalDeviceImageFormatProperties2(
    VkPhysicalDevice physicalDevice,
    const VkPhysicalDeviceImageFormatInfo2* pImageFormatInfo,
    VkImageFormatProperties2* pImageFormatProperties) {
    if (pImageFormatInfo == nullptr || pImageFormatProperties == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return qiv_vkGetPhysicalDeviceImageFormatProperties(
        physicalDevice, pImageFormatInfo->format, pImageFormatInfo->type, pImageFormatInfo->tiling,
        pImageFormatInfo->usage, pImageFormatInfo->flags, &pImageFormatProperties->imageFormatProperties);
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceQueueFamilyProperties2(
    VkPhysicalDevice physicalDevice,
    uint32_t* pQueueFamilyPropertyCount,
    VkQueueFamilyProperties2* pQueueFamilyProperties) {
    if (pQueueFamilyPropertyCount == nullptr) {
        return;
    }
    if (pQueueFamilyProperties == nullptr) {
        *pQueueFamilyPropertyCount = 1u;
        return;
    }
    if (*pQueueFamilyPropertyCount >= 1u) {
        uint32_t one = 1u;
        qiv_vkGetPhysicalDeviceQueueFamilyProperties(
            physicalDevice, &one, &pQueueFamilyProperties[0].queueFamilyProperties);
        *pQueueFamilyPropertyCount = 1u;
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceMemoryProperties2(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceMemoryProperties2* pMemoryProperties) {
    if (pMemoryProperties != nullptr) {
        qiv_vkGetPhysicalDeviceMemoryProperties(physicalDevice, &pMemoryProperties->memoryProperties);
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceSparseImageFormatProperties(
    VkPhysicalDevice /*physicalDevice*/,
    VkFormat /*format*/,
    VkImageType /*type*/,
    VkSampleCountFlagBits /*samples*/,
    VkImageUsageFlags /*usage*/,
    VkImageTiling /*tiling*/,
    uint32_t* pPropertyCount,
    VkSparseImageFormatProperties* /*pProperties*/) {
    if (pPropertyCount != nullptr) {
        *pPropertyCount = 0u;
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceSparseImageFormatProperties2(
    VkPhysicalDevice /*physicalDevice*/,
    const VkPhysicalDeviceSparseImageFormatInfo2* /*pFormatInfo*/,
    uint32_t* pPropertyCount,
    VkSparseImageFormatProperties2* /*pProperties*/) {
    if (pPropertyCount != nullptr) {
        *pPropertyCount = 0u;
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceExternalBufferProperties(
    VkPhysicalDevice /*physicalDevice*/,
    const VkPhysicalDeviceExternalBufferInfo* /*pExternalBufferInfo*/,
    VkExternalBufferProperties* pExternalBufferProperties) {
    if (pExternalBufferProperties != nullptr) {
        pExternalBufferProperties->externalMemoryProperties = {};
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceExternalSemaphoreProperties(
    VkPhysicalDevice /*physicalDevice*/,
    const VkPhysicalDeviceExternalSemaphoreInfo* /*pExternalSemaphoreInfo*/,
    VkExternalSemaphoreProperties* pExternalSemaphoreProperties) {
    if (pExternalSemaphoreProperties != nullptr) {
        pExternalSemaphoreProperties->exportFromImportedHandleTypes = 0u;
        pExternalSemaphoreProperties->compatibleHandleTypes = 0u;
        pExternalSemaphoreProperties->externalSemaphoreFeatures = 0u;
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetPhysicalDeviceExternalFenceProperties(
    VkPhysicalDevice /*physicalDevice*/,
    const VkPhysicalDeviceExternalFenceInfo* /*pExternalFenceInfo*/,
    VkExternalFenceProperties* pExternalFenceProperties) {
    if (pExternalFenceProperties != nullptr) {
        pExternalFenceProperties->exportFromImportedHandleTypes = 0u;
        pExternalFenceProperties->compatibleHandleTypes = 0u;
        pExternalFenceProperties->externalFenceFeatures = 0u;
    }
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateDevice(
    VkPhysicalDevice physicalDevice,
    const VkDeviceCreateInfo* /*pCreateInfo*/,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkDevice* pDevice) {
    if (physicalDevice == VK_NULL_HANDLE || pDevice == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    auto* dev = new (std::nothrow) QivVkDeviceObj{};
    if (dev == nullptr) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    dev->dispatch.magic = HWVULKAN_DISPATCH_MAGIC;
    dev->phys = reinterpret_cast<QivVkPhysicalDeviceObj*>(physicalDevice);
    dev->queue.dispatch.magic = HWVULKAN_DISPATCH_MAGIC;
    dev->queue.family_index = 0u;
    dev->queue.queue_index = 0u;
    *pDevice = reinterpret_cast<VkDevice>(dev);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyDevice(
    VkDevice device,
    const VkAllocationCallbacks* /*pAllocator*/) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev != nullptr) {
        {
            std::lock_guard lock(dev->cmd_buf_mutex);
            for (QivVkCmdBufferObj* cb : dev->live_cmd_buffers) {
                delete cb;
            }
            dev->live_cmd_buffers.clear();
        }
        dev->tracker.reset();
        delete dev;
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetDeviceQueue(
    VkDevice device,
    uint32_t /*queueFamilyIndex*/,
    uint32_t /*queueIndex*/,
    VkQueue* pQueue) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev != nullptr && pQueue != nullptr) {
        *pQueue = reinterpret_cast<VkQueue>(&dev->queue);
    }
}

VKAPI_ATTR void VKAPI_CALL qiv_vkGetDeviceQueue2(
    VkDevice device,
    const VkDeviceQueueInfo2* /*pQueueInfo*/,
    VkQueue* pQueue) {
    qiv_vkGetDeviceQueue(device, 0u, 0u, pQueue);
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkAllocateCommandBuffers(
    VkDevice device,
    const VkCommandBufferAllocateInfo* pAllocateInfo,
    VkCommandBuffer* pCommandBuffers) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pAllocateInfo == nullptr || pCommandBuffers == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    std::vector<QivVkCmdBufferObj*> allocated;
    allocated.reserve(pAllocateInfo->commandBufferCount);
    for (uint32_t i = 0u; i < pAllocateInfo->commandBufferCount; ++i) {
        auto* cb = new (std::nothrow) QivVkCmdBufferObj{};
        if (cb == nullptr) {
            for (QivVkCmdBufferObj* partial : allocated) {
                delete partial;
            }
            for (uint32_t j = 0u; j < i; ++j) {
                pCommandBuffers[j] = VK_NULL_HANDLE;
            }
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        cb->dispatch.magic = HWVULKAN_DISPATCH_MAGIC;
        cb->device = dev;
        allocated.push_back(cb);
        pCommandBuffers[i] = reinterpret_cast<VkCommandBuffer>(cb);
    }
    std::lock_guard lock(dev->cmd_buf_mutex);
    dev->live_cmd_buffers.insert(dev->live_cmd_buffers.end(), allocated.begin(), allocated.end());
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkFreeCommandBuffers(
    VkDevice device,
    VkCommandPool /*commandPool*/,
    uint32_t commandBufferCount,
    const VkCommandBuffer* pCommandBuffers) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (pCommandBuffers == nullptr) {
        return;
    }
    for (uint32_t i = 0u; i < commandBufferCount; ++i) {
        auto* cb = reinterpret_cast<QivVkCmdBufferObj*>(pCommandBuffers[i]);
        if (cb == nullptr) {
            continue;
        }
        if (dev != nullptr) {
            std::lock_guard lock(dev->cmd_buf_mutex);
            auto it = std::find(dev->live_cmd_buffers.begin(), dev->live_cmd_buffers.end(), cb);
            if (it != dev->live_cmd_buffers.end()) {
                dev->live_cmd_buffers.erase(it);
            }
        }
        delete cb;
    }
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkBindImageMemory2(
    VkDevice /*device*/,
    uint32_t /*bindInfoCount*/,
    const VkBindImageMemoryInfo* /*pBindInfos*/) {
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkCreateImage(
    VkDevice device,
    const VkImageCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* /*pAllocator*/,
    VkImage* pImage) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev == nullptr || pCreateInfo == nullptr || pImage == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    uint32_t host_cb = 0u;
    for (const auto* next = static_cast<const VkBaseInStructure*>(pCreateInfo->pNext);
         next != nullptr;
         next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_NATIVE_BUFFER_ANDROID) {
            const auto* nb = reinterpret_cast<const VkNativeBufferANDROID*>(next);
            const auto* gh = reinterpret_cast<const QivGrallocHandle*>(nb->handle);
            if (auto resolved = qiv::vk::resolve_gralloc_host_handle(gh); resolved.has_value()) {
                host_cb = *resolved;
            }
        }
    }
    const uint64_t id = dev->tracker.register_image(
        pCreateInfo->extent.width,
        pCreateInfo->extent.height,
        host_cb,
        static_cast<uint32_t>(pCreateInfo->format));
    if (id == 0ULL) {
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    *pImage = reinterpret_cast<VkImage>(static_cast<uintptr_t>(id));
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL qiv_vkDestroyImage(
    VkDevice device,
    VkImage image,
    const VkAllocationCallbacks* /*pAllocator*/) {
    auto* dev = reinterpret_cast<QivVkDeviceObj*>(device);
    if (dev != nullptr && image != VK_NULL_HANDLE) {
        (void)dev->tracker.destroy_image(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(image)));
    }
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkGetSwapchainGrallocUsage2ANDROID(
    VkDevice /*device*/,
    VkFormat /*format*/,
    VkImageUsageFlags /*imageUsage*/,
    VkSwapchainImageUsageFlagsANDROID /*swapchainImageUsage*/,
    uint64_t* grallocConsumerUsage,
    uint64_t* grallocProducerUsage) {
    if (grallocConsumerUsage != nullptr) {
        *grallocConsumerUsage = QIV_GRALLOC_USAGE_GPU_TEXTURE;
    }
    if (grallocProducerUsage != nullptr) {
        *grallocProducerUsage = QIV_GRALLOC_USAGE_GPU_RENDER_TARGET;
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkGetSwapchainGrallocUsageANDROID(
    VkDevice /*device*/,
    VkFormat /*format*/,
    VkImageUsageFlags /*imageUsage*/,
    int* grallocUsage) {
    if (grallocUsage != nullptr) {
        *grallocUsage = static_cast<int>(QIV_GRALLOC_USAGE_GPU_RENDER_TARGET);
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkAcquireImageANDROID(
    VkDevice /*device*/,
    VkImage /*image*/,
    int nativeFenceFd,
    VkSemaphore /*semaphore*/,
    VkFence /*fence*/) {
    if (nativeFenceFd >= 0) {
        close(nativeFenceFd);
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkQueueSignalReleaseImageANDROID(
    VkQueue /*queue*/,
    uint32_t /*waitSemaphoreCount*/,
    const VkSemaphore* /*pWaitSemaphores*/,
    VkImage /*image*/,
    int* pNativeFenceFd) {
    if (pNativeFenceFd != nullptr) {
        *pNativeFenceFd = -1;
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkDeviceWaitIdle(VkDevice /*device*/) {
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL qiv_vkQueueSubmit(
    VkQueue /*queue*/,
    uint32_t /*submitCount*/,
    const VkSubmitInfo* /*pSubmits*/,
    VkFence /*fence*/) {
    (void)qiv::vk::build_vk_wire_header(QIV_VK_OP_vkQueueSubmit, sizeof(QivVkPacketHeader), 0ULL);
    return VK_SUCCESS;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL qiv_vkGetDeviceProcAddr(VkDevice /*device*/, const char* pName) {
    if (pName == nullptr) {
        return nullptr;
    }
#define QIV_VK_RET(fn) if (std::strcmp(pName, #fn) == 0) return reinterpret_cast<PFN_vkVoidFunction>(qiv_##fn)
#define QIV_VK_ALIAS(ext_name, fn) if (std::strcmp(pName, #ext_name) == 0) return reinterpret_cast<PFN_vkVoidFunction>(qiv_##fn)
    QIV_VK_RET(vkGetDeviceProcAddr);
    QIV_VK_RET(vkDestroyDevice);
    QIV_VK_RET(vkGetDeviceQueue);
    QIV_VK_RET(vkGetDeviceQueue2);
    QIV_VK_RET(vkAllocateCommandBuffers);
    QIV_VK_RET(vkFreeCommandBuffers);
    QIV_VK_RET(vkBindImageMemory2);
    QIV_VK_ALIAS(vkBindImageMemory2KHR, vkBindImageMemory2);
    QIV_VK_RET(vkCreateImage);
    QIV_VK_RET(vkDestroyImage);
    QIV_VK_RET(vkDeviceWaitIdle);
    QIV_VK_RET(vkQueueSubmit);
    QIV_VK_RET(vkGetSwapchainGrallocUsageANDROID);
    QIV_VK_RET(vkGetSwapchainGrallocUsage2ANDROID);
    QIV_VK_RET(vkAcquireImageANDROID);
    QIV_VK_RET(vkQueueSignalReleaseImageANDROID);
#undef QIV_VK_ALIAS
#undef QIV_VK_RET
    return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL qiv_vkGetInstanceProcAddr(VkInstance /*instance*/, const char* pName) {
    if (pName == nullptr) {
        return nullptr;
    }
#define QIV_VK_RET(fn) if (std::strcmp(pName, #fn) == 0) return reinterpret_cast<PFN_vkVoidFunction>(qiv_##fn)
#define QIV_VK_ALIAS(ext_name, fn) if (std::strcmp(pName, #ext_name) == 0) return reinterpret_cast<PFN_vkVoidFunction>(qiv_##fn)
    QIV_VK_RET(vkGetInstanceProcAddr);
    QIV_VK_RET(vkEnumerateInstanceVersion);
    QIV_VK_RET(vkEnumerateInstanceExtensionProperties);
    QIV_VK_RET(vkCreateInstance);
    QIV_VK_RET(vkDestroyInstance);
    QIV_VK_RET(vkEnumeratePhysicalDevices);
    QIV_VK_RET(vkEnumeratePhysicalDeviceGroups);
    QIV_VK_ALIAS(vkEnumeratePhysicalDeviceGroupsKHR, vkEnumeratePhysicalDeviceGroups);
    QIV_VK_RET(vkGetPhysicalDeviceProperties);
    QIV_VK_RET(vkGetPhysicalDeviceProperties2);
    QIV_VK_ALIAS(vkGetPhysicalDeviceProperties2KHR, vkGetPhysicalDeviceProperties2);
    QIV_VK_RET(vkGetPhysicalDeviceFeatures);
    QIV_VK_RET(vkGetPhysicalDeviceFeatures2);
    QIV_VK_ALIAS(vkGetPhysicalDeviceFeatures2KHR, vkGetPhysicalDeviceFeatures2);
    QIV_VK_RET(vkGetPhysicalDeviceQueueFamilyProperties);
    QIV_VK_RET(vkGetPhysicalDeviceQueueFamilyProperties2);
    QIV_VK_ALIAS(vkGetPhysicalDeviceQueueFamilyProperties2KHR, vkGetPhysicalDeviceQueueFamilyProperties2);
    QIV_VK_RET(vkGetPhysicalDeviceMemoryProperties);
    QIV_VK_RET(vkGetPhysicalDeviceMemoryProperties2);
    QIV_VK_ALIAS(vkGetPhysicalDeviceMemoryProperties2KHR, vkGetPhysicalDeviceMemoryProperties2);
    QIV_VK_RET(vkEnumerateDeviceExtensionProperties);
    QIV_VK_RET(vkGetPhysicalDeviceFormatProperties);
    QIV_VK_RET(vkGetPhysicalDeviceFormatProperties2);
    QIV_VK_ALIAS(vkGetPhysicalDeviceFormatProperties2KHR, vkGetPhysicalDeviceFormatProperties2);
    QIV_VK_RET(vkGetPhysicalDeviceImageFormatProperties);
    QIV_VK_RET(vkGetPhysicalDeviceImageFormatProperties2);
    QIV_VK_ALIAS(vkGetPhysicalDeviceImageFormatProperties2KHR, vkGetPhysicalDeviceImageFormatProperties2);
    QIV_VK_RET(vkGetPhysicalDeviceSparseImageFormatProperties);
    QIV_VK_RET(vkGetPhysicalDeviceSparseImageFormatProperties2);
    QIV_VK_ALIAS(vkGetPhysicalDeviceSparseImageFormatProperties2KHR, vkGetPhysicalDeviceSparseImageFormatProperties2);
    QIV_VK_RET(vkGetPhysicalDeviceExternalBufferProperties);
    QIV_VK_ALIAS(vkGetPhysicalDeviceExternalBufferPropertiesKHR, vkGetPhysicalDeviceExternalBufferProperties);
    QIV_VK_RET(vkGetPhysicalDeviceExternalSemaphoreProperties);
    QIV_VK_ALIAS(vkGetPhysicalDeviceExternalSemaphorePropertiesKHR, vkGetPhysicalDeviceExternalSemaphoreProperties);
    QIV_VK_RET(vkGetPhysicalDeviceExternalFenceProperties);
    QIV_VK_ALIAS(vkGetPhysicalDeviceExternalFencePropertiesKHR, vkGetPhysicalDeviceExternalFenceProperties);
    QIV_VK_RET(vkCreateDevice);
#undef QIV_VK_ALIAS
#undef QIV_VK_RET
    return qiv_vkGetDeviceProcAddr(VK_NULL_HANDLE, pName);
}

int qiv_hwvulkan_close(hw_device_t* device) {
    delete reinterpret_cast<hwvulkan_device_t*>(device);
    return 0;
}

int qiv_hwvulkan_open(
    const hw_module_t* module,
    const char* id,
    hw_device_t** device) {
    if (id == nullptr || std::strcmp(id, HWVULKAN_DEVICE_0) != 0 || device == nullptr) {
        return -EINVAL;
    }
    auto* hal_dev = new (std::nothrow) hwvulkan_device_t{};
    if (hal_dev == nullptr) {
        return -ENOMEM;
    }
    hal_dev->common.tag = HARDWARE_DEVICE_TAG;
    hal_dev->common.version = HWVULKAN_DEVICE_API_VERSION_0_1;
    hal_dev->common.module = const_cast<hw_module_t*>(module);
    hal_dev->common.close = qiv_hwvulkan_close;
    hal_dev->EnumerateInstanceExtensionProperties = qiv_vkEnumerateInstanceExtensionProperties;
    hal_dev->CreateInstance = qiv_vkCreateInstance;
    hal_dev->GetInstanceProcAddr = qiv_vkGetInstanceProcAddr;
    *device = &hal_dev->common;
    return 0;
}

hw_module_methods_t g_qiv_vk_module_methods = {
    .open = qiv_hwvulkan_open,
};

} // namespace

extern "C" {

QIV_VK_EXPORT hwvulkan_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = HWVULKAN_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = HWVULKAN_HARDWARE_MODULE_ID,
        .name = "QivPlayer Paravirtual Vulkan 1.3 ICD",
        .author = "QivPlayer",
        .methods = &g_qiv_vk_module_methods,
        .dso = nullptr,
        .reserved = {},
    },
};

QIV_VK_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(
    VkInstance instance,
    const char* pName) {
    return qiv_vkGetInstanceProcAddr(instance, pName);
}

QIV_VK_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(
    uint32_t* pSupportedVersion) {
    if (pSupportedVersion == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (*pSupportedVersion > 5u) {
        *pSupportedVersion = 5u;
    }
    return VK_SUCCESS;
}

} // extern "C"
