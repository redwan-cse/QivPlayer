// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Android Vendor Vulkan 1.3 HAL ICD (/vendor/lib64/hw/vulkan.qiv.so).
// Implements hwvulkan_module_t / vk_icdGetInstanceProcAddr, VK_ANDROID_native_buffer,
// VK_KHR_timeline_semaphore, and ASTC/ETC2 compressed texture advertising routed to
// host VulkanBackend + TextureTranscoder over /dev/qiv_asg.

#include "resource_tracker_qiv.hpp"

#include <hardware/hardware.h>
#include <hardware/hwvulkan.h>
#include <log/log.h>
#include <vulkan/vk_android_native_buffer.h>
#include <vulkan/vk_icd.h>
#include <vulkan/vulkan.h>

#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <new>

#include "qiv_asg_client.hpp"

#define QIV_VK_EXPORT __attribute__((visibility("default")))

namespace {

struct QivVkInstanceObj {
    VK_LOADER_DATA loader_data;
    uint32_t api_version;
};

struct QivVkPhysicalDeviceObj {
    VK_LOADER_DATA loader_data;
    QivVkInstanceObj* instance;
};

struct QivVkQueueObj {
    VK_LOADER_DATA loader_data;
    uint32_t family_index;
    uint32_t queue_index;
};

struct QivVkDeviceObj {
    VK_LOADER_DATA loader_data;
    QivVkPhysicalDeviceObj* phys;
    QivVkQueueObj queue;
    qiv::vk::QivVkResourceTracker tracker;
    std::atomic<uint64_t> next_sync_id{1ULL};
};

struct QivVkCmdBufferObj {
    VK_LOADER_DATA loader_data;
    QivVkDeviceObj* device;
};

constexpr VkExtensionProperties kInstanceExtensions[] = {
    {VK_KHR_SURFACE_EXTENSION_NAME, 25u},
    {VK_KHR_ANDROID_SURFACE_EXTENSION_NAME, 6u},
    {VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME, 2u},
    {VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME, 1u},
    {VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME, 1u},
    {VK_KHR_EXTERNAL_FENCE_CAPABILITIES_EXTENSION_NAME, 1u},
};

constexpr VkExtensionProperties kDeviceExtensions[] = {
    {VK_ANDROID_NATIVE_BUFFER_EXTENSION_NAME, VK_ANDROID_NATIVE_BUFFER_SPEC_VERSION},
    {VK_KHR_SWAPCHAIN_EXTENSION_NAME, 70u},
    {VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME, 2u},
    {VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, 1u},
    {VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME, 1u},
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
    set_loader_magic_value(obj);
    obj->api_version = (pCreateInfo != nullptr && pCreateInfo->pApplicationInfo != nullptr &&
                        pCreateInfo->pApplicationInfo->apiVersion != 0u)
                           ? pCreateInfo->pApplicationInfo->apiVersion
                           : qiv::vk::default_qiv_vk_caps().api_version;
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
    if (instance == VK_NULL_HANDLE || pPhysicalDeviceCount == nullptr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (pPhysicalDevices == nullptr) {
        *pPhysicalDeviceCount = 1u;
        return VK_SUCCESS;
    }
    if (*pPhysicalDeviceCount == 0u) {
        return VK_INCOMPLETE;
    }
    static QivVkPhysicalDeviceObj s_phys{};
    set_loader_magic_value(&s_phys);
    s_phys.instance = reinterpret_cast<QivVkInstanceObj*>(instance);
    pPhysicalDevices[0] = reinterpret_cast<VkPhysicalDevice>(&s_phys);
    *pPhysicalDeviceCount = 1u;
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
    pProperties->deviceType = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    std::strncpy(pProperties->deviceName, "QivPlayer Virtual Vulkan 1.3 GPU", VK_MAX_PHYSICAL_DEVICE_NAME_SIZE - 1u);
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
    for (auto* next = static_cast<VkBaseOutStructure*>(pFeatures->pNext);
         next != nullptr;
         next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES) {
            reinterpret_cast<VkPhysicalDeviceTimelineSemaphoreFeatures*>(next)->timelineSemaphore = VK_TRUE;
        } else if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
            reinterpret_cast<VkPhysicalDeviceVulkan12Features*>(next)->timelineSemaphore = VK_TRUE;
        } else if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES) {
            auto* f13 = reinterpret_cast<VkPhysicalDeviceVulkan13Features*>(next);
            f13->synchronization2 = VK_TRUE;
            f13->dynamicRendering = VK_TRUE;
        }
    }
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
    } else if ((format >= VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK && format <= VK_FORMAT_EAC_R11G11_SNORM_BLOCK) ||
               (format >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && format <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK)) {
        // Advertise ASTC/ETC2 hardware sampling routed to host TextureTranscoder (BC1/BC3/BC7).
        pFormatProperties->optimalTilingFeatures = sampled;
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
    set_loader_magic_value(dev);
    dev->phys = reinterpret_cast<QivVkPhysicalDeviceObj*>(physicalDevice);
    set_loader_magic_value(&dev->queue);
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
    QIV_VK_RET(vkGetDeviceProcAddr);
    QIV_VK_RET(vkDestroyDevice);
    QIV_VK_RET(vkGetDeviceQueue);
    QIV_VK_RET(vkCreateImage);
    QIV_VK_RET(vkDestroyImage);
    QIV_VK_RET(vkDeviceWaitIdle);
    QIV_VK_RET(vkQueueSubmit);
    QIV_VK_RET(vkGetSwapchainGrallocUsageANDROID);
    QIV_VK_RET(vkGetSwapchainGrallocUsage2ANDROID);
    QIV_VK_RET(vkAcquireImageANDROID);
    QIV_VK_RET(vkQueueSignalReleaseImageANDROID);
#undef QIV_VK_RET
    return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL qiv_vkGetInstanceProcAddr(VkInstance /*instance*/, const char* pName) {
    if (pName == nullptr) {
        return nullptr;
    }
#define QIV_VK_RET(fn) if (std::strcmp(pName, #fn) == 0) return reinterpret_cast<PFN_vkVoidFunction>(qiv_##fn)
    QIV_VK_RET(vkGetInstanceProcAddr);
    QIV_VK_RET(vkEnumerateInstanceVersion);
    QIV_VK_RET(vkEnumerateInstanceExtensionProperties);
    QIV_VK_RET(vkCreateInstance);
    QIV_VK_RET(vkDestroyInstance);
    QIV_VK_RET(vkEnumeratePhysicalDevices);
    QIV_VK_RET(vkGetPhysicalDeviceProperties);
    QIV_VK_RET(vkGetPhysicalDeviceProperties2);
    QIV_VK_RET(vkGetPhysicalDeviceFeatures);
    QIV_VK_RET(vkGetPhysicalDeviceFeatures2);
    QIV_VK_RET(vkGetPhysicalDeviceQueueFamilyProperties);
    QIV_VK_RET(vkGetPhysicalDeviceMemoryProperties);
    QIV_VK_RET(vkEnumerateDeviceExtensionProperties);
    QIV_VK_RET(vkGetPhysicalDeviceFormatProperties);
    QIV_VK_RET(vkCreateDevice);
#undef QIV_VK_RET
    return qiv_vkGetDeviceProcAddr(VK_NULL_HANDLE, pName);
}

int qiv_hwvulkan_close(hw_device_t* /*device*/) {
    return 0;
}

int qiv_hwvulkan_open(
    const hw_module_t* module,
    const char* id,
    hw_device_t** device) {
    if (id == nullptr || std::strcmp(id, HWVULKAN_DEVICE_0) != 0 || device == nullptr) {
        return -EINVAL;
    }
    static hwvulkan_device_t s_hal_dev{};
    s_hal_dev.common.tag = HARDWARE_DEVICE_TAG;
    s_hal_dev.common.version = HWVULKAN_DEVICE_API_VERSION_0_1;
    s_hal_dev.common.module = const_cast<hw_module_t*>(module);
    s_hal_dev.common.close = qiv_hwvulkan_close;
    s_hal_dev.EnumerateInstanceExtensionProperties = qiv_vkEnumerateInstanceExtensionProperties;
    s_hal_dev.CreateInstance = qiv_vkCreateInstance;
    s_hal_dev.GetInstanceProcAddr = qiv_vkGetInstanceProcAddr;
    *device = &s_hal_dev.common;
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
