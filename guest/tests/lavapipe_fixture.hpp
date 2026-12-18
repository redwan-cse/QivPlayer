// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Shared Mesa Lavapipe + VK_LAYER_KHRONOS_validation fixture for Linux Vulkan tests
// and the Phase 7A.5 S2.9 validation oracle fuzzer.
#pragma once

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

#include "gfx/vulkan_resource_table.hpp"
#include "gfx/vulkan_sync_thread.hpp"
#include "vk_qiv_opcodes.h"

#include <dlfcn.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

namespace qiv::test {

class LavapipeFixture {
public:
    void* libvk = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT dbg_messenger = VK_NULL_HANDLE;
    PFN_vkDestroyDebugUtilsMessengerEXT destroy_dbg = nullptr;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties phys_props{};
    VkPhysicalDeviceVulkan11Features en11{};
    VkPhysicalDeviceVulkan12Features en12{};
    VkPhysicalDeviceVulkan13Features en13{};
    uint32_t gfx_qf = UINT32_MAX;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    VkCommandPool transient_pool = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties mem_props{};
    uint32_t dev_local_idx = UINT32_MAX;
    uint32_t host_coh_idx = UINT32_MAX;
    uint32_t dev_local_mask = 0u;
    uint32_t host_coh_mask = 0u;

    qiv::gfx::QivVkDispatchTable vk{};
    std::mutex queue_mu;
    std::mutex transient_mu;
    std::atomic<uint32_t> live_handles{0u};
    std::atomic<uint64_t> next_serial{1ULL};
    std::atomic<uint64_t> submissions{0ULL};
    std::shared_ptr<qiv::gfx::VulkanSessionRegistry> reg;
    std::unique_ptr<qiv::gfx::VulkanSyncThread> sync_thread;
    qiv::gfx::VulkanHostServices svc{};

    explicit LavapipeFixture(
        PFN_vkDebugUtilsMessengerCallbackEXT debug_cb,
        void* debug_user_data = nullptr,
        const char* app_name = "QivPlayerLavapipe") {
        auto require = [](bool cond, const char* expr, int line) {
            if (!cond) {
                std::fprintf(stderr, "[LavapipeFixture] CHECK FAILED at line %d: %s\n", line, expr);
                std::abort();
            }
        };
#define QIV_LVP_CHECK(c) require((c), #c, __LINE__)

        libvk = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        QIV_LVP_CHECK(libvk != nullptr);
        auto get_inst_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
            dlsym(libvk, "vkGetInstanceProcAddr"));
        QIV_LVP_CHECK(get_inst_proc != nullptr);

        auto enum_layers = reinterpret_cast<PFN_vkEnumerateInstanceLayerProperties>(
            get_inst_proc(VK_NULL_HANDLE, "vkEnumerateInstanceLayerProperties"));
        auto create_inst = reinterpret_cast<PFN_vkCreateInstance>(
            get_inst_proc(VK_NULL_HANDLE, "vkCreateInstance"));
        QIV_LVP_CHECK(enum_layers != nullptr && create_inst != nullptr);

        uint32_t layer_count = 0u;
        QIV_LVP_CHECK(enum_layers(&layer_count, nullptr) == VK_SUCCESS);
        std::vector<VkLayerProperties> layers(layer_count);
        QIV_LVP_CHECK(enum_layers(&layer_count, layers.data()) == VK_SUCCESS);
        bool has_khronos_validation = false;
        for (const auto& l : layers) {
            if (std::strcmp(l.layerName, "VK_LAYER_KHRONOS_validation") == 0) {
                has_khronos_validation = true;
                break;
            }
        }
        QIV_LVP_CHECK(has_khronos_validation);

        VkApplicationInfo app_info{};
        app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app_info.pApplicationName = app_name;
        app_info.apiVersion = VK_API_VERSION_1_3;

        const char* enabled_layers[] = {"VK_LAYER_KHRONOS_validation"};
        const char* enabled_exts[] = {VK_EXT_DEBUG_UTILS_EXTENSION_NAME};
        VkInstanceCreateInfo inst_ci{};
        inst_ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        inst_ci.pApplicationInfo = &app_info;
        inst_ci.enabledLayerCount = 1u;
        inst_ci.ppEnabledLayerNames = enabled_layers;
        inst_ci.enabledExtensionCount = 1u;
        inst_ci.ppEnabledExtensionNames = enabled_exts;

        QIV_LVP_CHECK(create_inst(&inst_ci, nullptr, &instance) == VK_SUCCESS);

        vk.vkGetInstanceProcAddr = get_inst_proc;
        QIV_LVP_CHECK(vk.load_instance(instance));

        auto create_dbg = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
            get_inst_proc(instance, "vkCreateDebugUtilsMessengerEXT"));
        destroy_dbg = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
            get_inst_proc(instance, "vkDestroyDebugUtilsMessengerEXT"));
        QIV_LVP_CHECK(create_dbg != nullptr && destroy_dbg != nullptr);

        VkDebugUtilsMessengerCreateInfoEXT dbg_ci{};
        dbg_ci.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
        dbg_ci.messageSeverity =
            VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT |
            VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
        dbg_ci.messageType =
            VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
            VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
        dbg_ci.pfnUserCallback = debug_cb;
        dbg_ci.pUserData = debug_user_data;
        QIV_LVP_CHECK(create_dbg(instance, &dbg_ci, nullptr, &dbg_messenger) == VK_SUCCESS);

        uint32_t pd_count = 0u;
        QIV_LVP_CHECK(vk.vkEnumeratePhysicalDevices(instance, &pd_count, nullptr) == VK_SUCCESS);
        QIV_LVP_CHECK(pd_count > 0u);
        std::vector<VkPhysicalDevice> pds(pd_count);
        QIV_LVP_CHECK(vk.vkEnumeratePhysicalDevices(instance, &pd_count, pds.data()) == VK_SUCCESS);

        for (VkPhysicalDevice candidate : pds) {
            VkPhysicalDeviceProperties props{};
            vk.vkGetPhysicalDeviceProperties(candidate, &props);
            if (props.apiVersion >= VK_API_VERSION_1_3) {
                phys = candidate;
                phys_props = props;
                if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) {
                    break;
                }
            }
        }
        QIV_LVP_CHECK(phys != VK_NULL_HANDLE);

        uint32_t qf_count = 0u;
        vk.vkGetPhysicalDeviceQueueFamilyProperties(phys, &qf_count, nullptr);
        std::vector<VkQueueFamilyProperties> qfs(qf_count);
        vk.vkGetPhysicalDeviceQueueFamilyProperties(phys, &qf_count, qfs.data());
        for (uint32_t i = 0u; i < qf_count; ++i) {
            if ((qfs[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
                (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
                gfx_qf = i;
                break;
            }
        }
        QIV_LVP_CHECK(gfx_qf != UINT32_MAX);

        VkPhysicalDeviceVulkan13Features sup13{};
        sup13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        VkPhysicalDeviceVulkan12Features sup12{};
        sup12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        sup12.pNext = &sup13;
        VkPhysicalDeviceVulkan11Features sup11{};
        sup11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
        sup11.pNext = &sup12;
        VkPhysicalDeviceFeatures2 sup2{};
        sup2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        sup2.pNext = &sup11;
        vk.vkGetPhysicalDeviceFeatures2(phys, &sup2);
        QIV_LVP_CHECK(sup13.synchronization2 == VK_TRUE);
        QIV_LVP_CHECK(sup13.dynamicRendering == VK_TRUE);
        QIV_LVP_CHECK(sup12.timelineSemaphore == VK_TRUE);

        en13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        en13.synchronization2 = VK_TRUE;
        en13.dynamicRendering = VK_TRUE;
        en13.inlineUniformBlock = sup13.inlineUniformBlock;
        en13.maintenance4 = sup13.maintenance4;
        en13.pipelineCreationCacheControl = sup13.pipelineCreationCacheControl;

        en12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        en12.pNext = &en13;
        en12.samplerMirrorClampToEdge = sup12.samplerMirrorClampToEdge;
        en12.drawIndirectCount = sup12.drawIndirectCount;
        en12.descriptorIndexing = sup12.descriptorIndexing;
        en12.runtimeDescriptorArray = sup12.runtimeDescriptorArray;
        en12.scalarBlockLayout = sup12.scalarBlockLayout;
        en12.timelineSemaphore = VK_TRUE;
        en12.imagelessFramebuffer = sup12.imagelessFramebuffer;
        en12.hostQueryReset = sup12.hostQueryReset;
        en12.separateDepthStencilLayouts = sup12.separateDepthStencilLayouts;
        en12.subgroupBroadcastDynamicId = sup12.subgroupBroadcastDynamicId;
        en12.uniformBufferStandardLayout = sup12.uniformBufferStandardLayout;
        en12.shaderSubgroupExtendedTypes = sup12.shaderSubgroupExtendedTypes;

        en11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
        en11.pNext = &en12;
        en11.multiview = sup11.multiview;

        VkPhysicalDeviceFeatures2 en_f2{};
        en_f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        en_f2.pNext = &en11;
        en_f2.features.robustBufferAccess = sup2.features.robustBufferAccess;
        en_f2.features.fullDrawIndexUint32 = sup2.features.fullDrawIndexUint32;
        en_f2.features.imageCubeArray = sup2.features.imageCubeArray;
        en_f2.features.independentBlend = sup2.features.independentBlend;
        en_f2.features.sampleRateShading = sup2.features.sampleRateShading;
        en_f2.features.dualSrcBlend = sup2.features.dualSrcBlend;
        en_f2.features.logicOp = sup2.features.logicOp;
        en_f2.features.multiDrawIndirect = sup2.features.multiDrawIndirect;
        en_f2.features.drawIndirectFirstInstance = sup2.features.drawIndirectFirstInstance;
        en_f2.features.depthClamp = sup2.features.depthClamp;
        en_f2.features.depthBiasClamp = sup2.features.depthBiasClamp;
        en_f2.features.fillModeNonSolid = sup2.features.fillModeNonSolid;
        en_f2.features.depthBounds = sup2.features.depthBounds;
        en_f2.features.largePoints = sup2.features.largePoints;
        en_f2.features.alphaToOne = sup2.features.alphaToOne;
        en_f2.features.multiViewport = sup2.features.multiViewport;
        en_f2.features.samplerAnisotropy = sup2.features.samplerAnisotropy;
        en_f2.features.occlusionQueryPrecise = sup2.features.occlusionQueryPrecise;
        en_f2.features.pipelineStatisticsQuery = sup2.features.pipelineStatisticsQuery;
        en_f2.features.inheritedQueries = sup2.features.inheritedQueries;

        const float q_prio = 1.0f;
        VkDeviceQueueCreateInfo qci{};
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = gfx_qf;
        qci.queueCount = 1u;
        qci.pQueuePriorities = &q_prio;

        VkDeviceCreateInfo dci{};
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.pNext = &en_f2;
        dci.queueCreateInfoCount = 1u;
        dci.pQueueCreateInfos = &qci;

        QIV_LVP_CHECK(vk.vkCreateDevice(phys, &dci, nullptr, &device) == VK_SUCCESS);
        QIV_LVP_CHECK(vk.load_device(device));

        vk.vkGetDeviceQueue(device, gfx_qf, 0u, &queue);
        QIV_LVP_CHECK(queue != VK_NULL_HANDLE);

        VkCommandPoolCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpci.queueFamilyIndex = gfx_qf;
        QIV_LVP_CHECK(vk.vkCreateCommandPool(device, &cpci, nullptr, &transient_pool) == VK_SUCCESS);

        vk.vkGetPhysicalDeviceMemoryProperties(phys, &mem_props);
        for (uint32_t i = 0u; i < mem_props.memoryTypeCount; ++i) {
            const VkMemoryPropertyFlags f = mem_props.memoryTypes[i].propertyFlags;
            if ((f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0u) {
                dev_local_mask |= (1u << i);
                if (dev_local_idx == UINT32_MAX) {
                    dev_local_idx = i;
                }
            }
            if ((f & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
                host_coh_mask |= (1u << i);
                if (host_coh_idx == UINT32_MAX) {
                    host_coh_idx = i;
                }
            }
        }
        if (dev_local_idx == UINT32_MAX) {
            dev_local_idx = host_coh_idx;
            dev_local_mask = host_coh_mask;
        }
        QIV_LVP_CHECK(dev_local_idx != UINT32_MAX && host_coh_idx != UINT32_MAX);

        reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();
        sync_thread = std::make_unique<qiv::gfx::VulkanSyncThread>(
            [this](uint64_t fence_raw, uint64_t timeout_ns) -> int32_t {
                const auto fence = reinterpret_cast<VkFence>(static_cast<uintptr_t>(fence_raw));
                return static_cast<int32_t>(
                    vk.vkWaitForFences(device, 1u, &fence, VK_TRUE, timeout_ns));
            },
            [this](uint64_t fence_raw) {
                const auto fence = reinterpret_cast<VkFence>(static_cast<uintptr_t>(fence_raw));
                vk.vkDestroyFence(device, fence, nullptr);
                live_handles.fetch_sub(1u, std::memory_order_relaxed);
            });

        svc.instance = instance;
        svc.physical_device = phys;
        svc.device = device;
        svc.queue = queue;
        svc.graphics_queue_family = gfx_qf;
        svc.transient_cmd_pool = transient_pool;
        svc.transient_cmd_pool_mutex = &transient_mu;
        svc.vk = &vk;
        svc.memory_properties = mem_props;
        svc.device_local_type_index = dev_local_idx;
        svc.host_coherent_type_index = host_coh_idx;
        svc.device_local_type_mask = dev_local_mask;
        svc.host_coherent_type_mask = host_coh_mask;
        svc.non_coherent_atom_size = std::max<uint64_t>(1ULL, phys_props.limits.nonCoherentAtomSize);
        svc.device_limits = phys_props.limits;
        svc.has_device_limits = true;
        svc.max_buffer_size = 1ULL << 30;
        if (vk.vkGetPhysicalDeviceProperties2 != nullptr) {
            VkPhysicalDeviceDepthStencilResolveProperties dsr_props{};
            dsr_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES;
            VkPhysicalDeviceInlineUniformBlockProperties iub_props{};
            iub_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_PROPERTIES;
            iub_props.pNext = &dsr_props;
            VkPhysicalDeviceMaintenance4Properties m4_props{};
            m4_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES;
            m4_props.pNext = &iub_props;
            VkPhysicalDeviceSubgroupProperties sg_props{};
            sg_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES;
            sg_props.pNext = &m4_props;
            VkPhysicalDeviceProperties2 p2{};
            p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            p2.pNext = &sg_props;
            vk.vkGetPhysicalDeviceProperties2(phys, &p2);
            svc.subgroup_supported_operations = static_cast<uint32_t>(sg_props.supportedOperations);
            if (m4_props.maxBufferSize > 0ULL) {
                svc.max_buffer_size = std::min<uint64_t>(svc.max_buffer_size, m4_props.maxBufferSize);
            }
            svc.host_caps.max_inline_uniform_block_size = iub_props.maxInlineUniformBlockSize;
            svc.host_caps.max_per_stage_descriptor_inline_uniform_blocks =
                iub_props.maxPerStageDescriptorInlineUniformBlocks;
            svc.host_caps.max_descriptor_set_inline_uniform_blocks =
                iub_props.maxDescriptorSetInlineUniformBlocks;
            svc.host_caps.caps_reserved0 = qiv::gfx::encode_ds_resolve_caps(
                static_cast<uint32_t>(dsr_props.supportedDepthResolveModes),
                static_cast<uint32_t>(dsr_props.supportedStencilResolveModes),
                dsr_props.independentResolveNone == VK_TRUE,
                dsr_props.independentResolve == VK_TRUE);
        }
        svc.timeline_semaphore_enabled = true;
        svc.dynamic_rendering_enabled = true;
        svc.imageless_framebuffer_enabled = (en12.imagelessFramebuffer == VK_TRUE);
        svc.inline_uniform_block_enabled = (en13.inlineUniformBlock == VK_TRUE);
        svc.extended_dynamic_state_enabled =
            (phys_props.apiVersion >= VK_API_VERSION_1_3) && (vk.vkCmdSetCullMode != nullptr);
        svc.extended_dynamic_state2_enabled =
            (phys_props.apiVersion >= VK_API_VERSION_1_3) && (vk.vkCmdSetRasterizerDiscardEnable != nullptr);
        auto set_f10 = [&](VkBool32 v, uint64_t bit) {
            if (v == VK_TRUE) {
                svc.host_caps.feature_bits |= bit;
            }
        };
        set_f10(en_f2.features.robustBufferAccess, qiv::gfx::kVkFeatRobustBufferAccess);
        set_f10(en_f2.features.fullDrawIndexUint32, qiv::gfx::kVkFeatFullDrawIndexUint32);
        set_f10(en_f2.features.imageCubeArray, qiv::gfx::kVkFeatImageCubeArray);
        set_f10(en_f2.features.independentBlend, qiv::gfx::kVkFeatIndependentBlend);
        set_f10(en_f2.features.sampleRateShading, qiv::gfx::kVkFeatSampleRateShading);
        set_f10(en_f2.features.dualSrcBlend, qiv::gfx::kVkFeatDualSrcBlend);
        set_f10(en_f2.features.logicOp, qiv::gfx::kVkFeatLogicOp);
        set_f10(en_f2.features.multiDrawIndirect, qiv::gfx::kVkFeatMultiDrawIndirect);
        set_f10(en_f2.features.drawIndirectFirstInstance, qiv::gfx::kVkFeatDrawIndirectFirstInstance);
        set_f10(en_f2.features.depthClamp, qiv::gfx::kVkFeatDepthClamp);
        set_f10(en_f2.features.depthBiasClamp, qiv::gfx::kVkFeatDepthBiasClamp);
        set_f10(en_f2.features.fillModeNonSolid, qiv::gfx::kVkFeatFillModeNonSolid);
        set_f10(en_f2.features.depthBounds, qiv::gfx::kVkFeatDepthBounds);
        set_f10(en_f2.features.largePoints, qiv::gfx::kVkFeatLargePoints);
        set_f10(en_f2.features.alphaToOne, qiv::gfx::kVkFeatAlphaToOne);
        set_f10(en_f2.features.multiViewport, qiv::gfx::kVkFeatMultiViewport);
        set_f10(en_f2.features.samplerAnisotropy, qiv::gfx::kVkFeatSamplerAnisotropy);
        set_f10(en_f2.features.occlusionQueryPrecise, qiv::gfx::kVkFeatOcclusionQueryPrecise);
        set_f10(en_f2.features.pipelineStatisticsQuery, qiv::gfx::kVkFeatPipelineStatisticsQuery);
        set_f10(en_f2.features.inheritedQueries, qiv::gfx::kVkFeatInheritedQueries);
        svc.sync_thread = sync_thread.get();
        svc.queue_mutex = &queue_mu;
        svc.live_vk_handles = &live_handles;
        svc.next_sync_serial = &next_serial;
        svc.vk_submissions_count = &submissions;
        svc.host_caps.struct_version = qiv::gfx::kQivVkHostCapsVersion;
        svc.host_caps.wire_protocol_version = QIV_VK_WIRE_PROTOCOL_VERSION;
        svc.host_caps.opcode_table_hash = QIV_VK_OPCODE_TABLE_HASH;
        if (en11.multiview == VK_TRUE) {
            svc.host_caps.vk11_feature_bits |= qiv::gfx::kVk11FeatMultiview;
        }
        if (en12.samplerMirrorClampToEdge == VK_TRUE) {
            svc.host_caps.vk12_feature_bits |= qiv::gfx::kVk12FeatSamplerMirrorClampToEdge;
        }
        if (en12.drawIndirectCount == VK_TRUE) {
            svc.host_caps.vk12_feature_bits |= qiv::gfx::kVk12FeatDrawIndirectCount;
        }
        if (en12.descriptorIndexing == VK_TRUE) {
            svc.host_caps.vk12_feature_bits |= qiv::gfx::kVk12FeatDescriptorIndexing;
        }
        if (en12.runtimeDescriptorArray == VK_TRUE) {
            svc.host_caps.vk12_feature_bits |= qiv::gfx::kVk12FeatRuntimeDescriptorArray;
        }
        if (en12.scalarBlockLayout == VK_TRUE) {
            svc.host_caps.vk12_feature_bits |= qiv::gfx::kVk12FeatScalarBlockLayout;
        }
        if (en12.imagelessFramebuffer == VK_TRUE) {
            svc.host_caps.vk12_feature_bits |= qiv::gfx::kVk12FeatImagelessFramebuffer;
        }
        if (en12.uniformBufferStandardLayout == VK_TRUE) {
            svc.host_caps.vk12_feature_bits |= qiv::gfx::kVk12FeatUniformBufferStandardLayout;
        }
        if (en12.shaderSubgroupExtendedTypes == VK_TRUE) {
            svc.host_caps.vk12_feature_bits |= qiv::gfx::kVk12FeatShaderSubgroupExtendedTypes;
        }
        if (en12.separateDepthStencilLayouts == VK_TRUE) {
            svc.host_caps.vk12_feature_bits |= qiv::gfx::kVk12FeatSeparateDepthStencilLayouts;
        }
        if (en12.hostQueryReset == VK_TRUE) {
            svc.host_caps.vk12_feature_bits |= qiv::gfx::kVk12FeatHostQueryReset;
        }
        if (en12.timelineSemaphore == VK_TRUE) {
            svc.host_caps.vk12_feature_bits |= qiv::gfx::kVk12FeatTimelineSemaphore;
        }
        if (en12.subgroupBroadcastDynamicId == VK_TRUE) {
            svc.host_caps.vk12_feature_bits |= qiv::gfx::kVk12FeatSubgroupBroadcastDynamicId;
        }
        if (en13.inlineUniformBlock == VK_TRUE) {
            svc.host_caps.vk13_feature_bits |= qiv::gfx::kVk13FeatInlineUniformBlock;
        }
        if (en13.synchronization2 == VK_TRUE) {
            svc.host_caps.vk13_feature_bits |= qiv::gfx::kVk13FeatSynchronization2;
        }
        if (en13.dynamicRendering == VK_TRUE) {
            svc.host_caps.vk13_feature_bits |= qiv::gfx::kVk13FeatDynamicRendering;
        }
        if (en13.pipelineCreationCacheControl == VK_TRUE) {
            svc.host_caps.vk13_feature_bits |= qiv::gfx::kVk13FeatPipelineCreationCacheControl;
        }
        if (en13.maintenance4 == VK_TRUE) {
            svc.host_caps.vk13_feature_bits |= qiv::gfx::kVk13FeatMaintenance4;
        }
        const qiv::gfx::GuestVkBacking backing{
            .v11 = svc.host_caps.vk11_feature_bits,
            .v12 = svc.host_caps.vk12_feature_bits,
            .v13 = svc.host_caps.vk13_feature_bits,
            .buffer_device_address = false,
        };
        svc.host_caps.api_version = qiv::gfx::highest_fully_backed_api(phys_props.apiVersion, backing);
        svc.host_caps.max_push_constants_size = phys_props.limits.maxPushConstantsSize;
        svc.host_caps.max_bound_descriptor_sets = phys_props.limits.maxBoundDescriptorSets;
        svc.host_caps.max_vertex_input_bindings = phys_props.limits.maxVertexInputBindings;
        svc.host_caps.max_image_dimension_2d = phys_props.limits.maxImageDimension2D;
        svc.host_caps.max_framebuffer_width = phys_props.limits.maxFramebufferWidth;
        svc.host_caps.max_framebuffer_height = phys_props.limits.maxFramebufferHeight;
        svc.session_registry = reg;

#undef QIV_LVP_CHECK
    }

    ~LavapipeFixture() {
        if (device != VK_NULL_HANDLE && vk.vkDeviceWaitIdle != nullptr) {
            (void)vk.vkDeviceWaitIdle(device);
        }
        if (sync_thread) {
            sync_thread->stop();
            sync_thread.reset();
        }
        if (device != VK_NULL_HANDLE) {
            if (transient_pool != VK_NULL_HANDLE && vk.vkDestroyCommandPool != nullptr) {
                vk.vkDestroyCommandPool(device, transient_pool, nullptr);
            }
            if (vk.vkDestroyDevice != nullptr) {
                vk.vkDestroyDevice(device, nullptr);
            }
        }
        if (instance != VK_NULL_HANDLE) {
            if (dbg_messenger != VK_NULL_HANDLE && destroy_dbg != nullptr) {
                destroy_dbg(instance, dbg_messenger, nullptr);
            }
            if (vk.vkDestroyInstance != nullptr) {
                vk.vkDestroyInstance(instance, nullptr);
            }
        }
        if (libvk != nullptr) {
            dlclose(libvk);
        }
    }

    LavapipeFixture(const LavapipeFixture&) = delete;
    LavapipeFixture& operator=(const LavapipeFixture&) = delete;
};

} // namespace qiv::test
