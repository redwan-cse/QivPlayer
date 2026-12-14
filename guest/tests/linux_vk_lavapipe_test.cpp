// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Real Linux Vulkan 1.3 + Mesa Lavapipe + VK_LAYER_KHRONOS_validation integration & F1 security test.
// Drives QivPlayer's exact production VulkanWireDecoder + VulkanResourceTable + vulkan_cmd_replay +
// SPIRV-Tools validator + QivVkCmdRecorder against a live software Vulkan 1.3 ICD and fails on ANY
// Khronos validation error or leaked handle.

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

#include "gfx/vulkan_cmd_replay.hpp"
#include "gfx/vulkan_resource_table.hpp"
#include "gfx/vulkan_sync_thread.hpp"
#include "gfx/vulkan_wire_decoder.hpp"
#include "hardware/qiv/vulkan/vk_cmd_recorder.hpp"
#include "vk_qiv_opcodes.h"

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace {

[[noreturn]] void check_fail(const char* expr, int line) noexcept {
    std::fprintf(stderr, "[linux_vk_lavapipe_test] CHECK FAILED at line %d: %s\n", line, expr);
    std::abort();
}

#define VK_CHECK(cond)                     \
    do {                                   \
        if (!(cond)) {                     \
            check_fail(#cond, __LINE__);   \
        }                                  \
    } while (0)

std::atomic<uint64_t> g_validation_errors{0ULL};

VKAPI_ATTR VkBool32 VKAPI_CALL debug_utils_cb(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT types,
    const VkDebugUtilsMessengerCallbackDataEXT* data,
    void*) noexcept {
    const char* msg = (data != nullptr && data->pMessage != nullptr) ? data->pMessage : "(null)";
    if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0u &&
        (types & VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT) != 0u) {
        g_validation_errors.fetch_add(1ULL, std::memory_order_acq_rel);
        std::fprintf(stderr, "[Lavapipe][ValidationERROR] %s\n", msg);
    } else if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) != 0u &&
               (types & VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT) != 0u) {
        std::fprintf(stderr, "[Lavapipe][ValidationWARN] %s\n", msg);
    }
    return VK_FALSE;
}

QivVkReplyHeader dispatch_and_open(
    qiv::gfx::VulkanWireDecoder& dec,
    const std::vector<uint8_t>& pkt,
    std::vector<uint8_t>& raw_reply,
    std::optional<qiv::gfx::VkWireReader>& out_reader) {
    raw_reply.clear();
    const bool ok = dec.dispatch_packet(pkt, raw_reply);
    VK_CHECK(ok);
    QivVkReplyHeader rh{};
    out_reader = qiv::gfx::VkWireReader::open_reply(raw_reply, rh);
    VK_CHECK(out_reader.has_value());
    return rh;
}

std::vector<uint32_t> make_compute_double_plus_seven_spirv() {
    // buf.values[gl_GlobalInvocationID.x] = buf.values[gl_GlobalInvocationID.x] * 2u + 7u;
    return {
        0x07230203u, 0x00010000u, 0x000D000Bu, 0x00000022u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000Bu,
        0x00000001u, 0x4C534C47u, 0x6474732Eu, 0x3035342Eu, 0x00000000u, 0x0003000Eu, 0x00000000u, 0x00000001u,
        0x0006000Fu, 0x00000005u, 0x00000004u, 0x6E69616Du, 0x00000000u, 0x0000000Bu, 0x00060010u, 0x00000004u,
        0x00000011u, 0x00000001u, 0x00000001u, 0x00000001u, 0x00030003u, 0x00000002u, 0x000001C2u, 0x000A0004u,
        0x475F4C47u, 0x4C474F4Fu, 0x70635F45u, 0x74735F70u, 0x5F656C79u, 0x656E696Cu, 0x7269645Fu, 0x69746365u,
        0x00006576u, 0x00080004u, 0x475F4C47u, 0x4C474F4Fu, 0x6E695F45u, 0x64756C63u, 0x69645F65u, 0x74636572u,
        0x00657669u, 0x00040005u, 0x00000004u, 0x6E69616Du, 0x00000000u, 0x00030005u, 0x00000008u, 0x00786469u,
        0x00080005u, 0x0000000Bu, 0x475F6C67u, 0x61626F6Cu, 0x766E496Cu, 0x7461636Fu, 0x496E6F69u, 0x00000044u,
        0x00040005u, 0x00000011u, 0x61746144u, 0x00667542u, 0x00050006u, 0x00000011u, 0x00000000u, 0x756C6176u,
        0x00007365u, 0x00030005u, 0x00000013u, 0x00667562u, 0x00040047u, 0x0000000Bu, 0x0000000Bu, 0x0000001Cu,
        0x00040047u, 0x00000010u, 0x00000006u, 0x00000004u, 0x00030047u, 0x00000011u, 0x00000003u, 0x00050048u,
        0x00000011u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00040047u, 0x00000013u, 0x00000021u, 0x00000000u,
        0x00040047u, 0x00000013u, 0x00000022u, 0x00000000u, 0x00040047u, 0x00000021u, 0x0000000Bu, 0x00000019u,
        0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00040015u, 0x00000006u, 0x00000020u,
        0x00000000u, 0x00040020u, 0x00000007u, 0x00000007u, 0x00000006u, 0x00040017u, 0x00000009u, 0x00000006u,
        0x00000003u, 0x00040020u, 0x0000000Au, 0x00000001u, 0x00000009u, 0x0004003Bu, 0x0000000Au, 0x0000000Bu,
        0x00000001u, 0x0004002Bu, 0x00000006u, 0x0000000Cu, 0x00000000u, 0x00040020u, 0x0000000Du, 0x00000001u,
        0x00000006u, 0x0003001Du, 0x00000010u, 0x00000006u, 0x0003001Eu, 0x00000011u, 0x00000010u, 0x00040020u,
        0x00000012u, 0x00000002u, 0x00000011u, 0x0004003Bu, 0x00000012u, 0x00000013u, 0x00000002u, 0x00040015u,
        0x00000014u, 0x00000020u, 0x00000001u, 0x0004002Bu, 0x00000014u, 0x00000015u, 0x00000000u, 0x00040020u,
        0x00000018u, 0x00000002u, 0x00000006u, 0x0004002Bu, 0x00000006u, 0x0000001Bu, 0x00000002u, 0x0004002Bu,
        0x00000006u, 0x0000001Du, 0x00000007u, 0x0004002Bu, 0x00000006u, 0x00000020u, 0x00000001u, 0x0006002Cu,
        0x00000009u, 0x00000021u, 0x00000020u, 0x00000020u, 0x00000020u, 0x00050036u, 0x00000002u, 0x00000004u,
        0x00000000u, 0x00000003u, 0x000200F8u, 0x00000005u, 0x0004003Bu, 0x00000007u, 0x00000008u, 0x00000007u,
        0x00050041u, 0x0000000Du, 0x0000000Eu, 0x0000000Bu, 0x0000000Cu, 0x0004003Du, 0x00000006u, 0x0000000Fu,
        0x0000000Eu, 0x0003003Eu, 0x00000008u, 0x0000000Fu, 0x0004003Du, 0x00000006u, 0x00000016u, 0x00000008u,
        0x0004003Du, 0x00000006u, 0x00000017u, 0x00000008u, 0x00060041u, 0x00000018u, 0x00000019u, 0x00000013u,
        0x00000015u, 0x00000017u, 0x0004003Du, 0x00000006u, 0x0000001Au, 0x00000019u, 0x00050084u, 0x00000006u,
        0x0000001Cu, 0x0000001Au, 0x0000001Bu, 0x00050080u, 0x00000006u, 0x0000001Eu, 0x0000001Cu, 0x0000001Du,
        0x00060041u, 0x00000018u, 0x0000001Fu, 0x00000013u, 0x00000015u, 0x00000016u, 0x0003003Eu, 0x0000001Fu,
        0x0000001Eu, 0x000100FDu, 0x00010038u,
    };
}

} // namespace

int main() {
    void* libvk = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    VK_CHECK(libvk != nullptr);
    auto get_inst_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(libvk, "vkGetInstanceProcAddr"));
    VK_CHECK(get_inst_proc != nullptr);

    auto enum_layers = reinterpret_cast<PFN_vkEnumerateInstanceLayerProperties>(
        get_inst_proc(VK_NULL_HANDLE, "vkEnumerateInstanceLayerProperties"));
    auto create_inst = reinterpret_cast<PFN_vkCreateInstance>(
        get_inst_proc(VK_NULL_HANDLE, "vkCreateInstance"));
    VK_CHECK(enum_layers != nullptr && create_inst != nullptr);

    uint32_t layer_count = 0u;
    VK_CHECK(enum_layers(&layer_count, nullptr) == VK_SUCCESS);
    std::vector<VkLayerProperties> layers(layer_count);
    VK_CHECK(enum_layers(&layer_count, layers.data()) == VK_SUCCESS);
    bool has_khronos_validation = false;
    for (const auto& l : layers) {
        if (std::strcmp(l.layerName, "VK_LAYER_KHRONOS_validation") == 0) {
            has_khronos_validation = true;
            break;
        }
    }
    VK_CHECK(has_khronos_validation);

    VkApplicationInfo app_info{};
    app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app_info.pApplicationName = "QivPlayerLinuxLavapipeCI";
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

    VkInstance instance = VK_NULL_HANDLE;
    VK_CHECK(create_inst(&inst_ci, nullptr, &instance) == VK_SUCCESS);

    qiv::gfx::QivVkDispatchTable vk{};
    vk.vkGetInstanceProcAddr = get_inst_proc;
    VK_CHECK(vk.load_instance(instance));

    auto create_dbg = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
        get_inst_proc(instance, "vkCreateDebugUtilsMessengerEXT"));
    auto destroy_dbg = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
        get_inst_proc(instance, "vkDestroyDebugUtilsMessengerEXT"));
    VK_CHECK(create_dbg != nullptr && destroy_dbg != nullptr);

    VkDebugUtilsMessengerCreateInfoEXT dbg_ci{};
    dbg_ci.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    dbg_ci.messageSeverity =
        VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT |
        VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
    dbg_ci.messageType =
        VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
        VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
    dbg_ci.pfnUserCallback = &debug_utils_cb;

    VkDebugUtilsMessengerEXT dbg_messenger = VK_NULL_HANDLE;
    VK_CHECK(create_dbg(instance, &dbg_ci, nullptr, &dbg_messenger) == VK_SUCCESS);

    // Select Lavapipe / Vulkan 1.3 physical device.
    uint32_t pd_count = 0u;
    VK_CHECK(vk.vkEnumeratePhysicalDevices(instance, &pd_count, nullptr) == VK_SUCCESS);
    VK_CHECK(pd_count > 0u);
    std::vector<VkPhysicalDevice> pds(pd_count);
    VK_CHECK(vk.vkEnumeratePhysicalDevices(instance, &pd_count, pds.data()) == VK_SUCCESS);

    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties phys_props{};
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
    VK_CHECK(phys != VK_NULL_HANDLE);

    // Find graphics + compute queue family.
    uint32_t qf_count = 0u;
    vk.vkGetPhysicalDeviceQueueFamilyProperties(phys, &qf_count, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qf_count);
    vk.vkGetPhysicalDeviceQueueFamilyProperties(phys, &qf_count, qfs.data());
    uint32_t gfx_qf = UINT32_MAX;
    for (uint32_t i = 0u; i < qf_count; ++i) {
        if ((qfs[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
            (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
            gfx_qf = i;
            break;
        }
    }
    VK_CHECK(gfx_qf != UINT32_MAX);

    VkPhysicalDeviceVulkan13Features sup13{};
    sup13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    VkPhysicalDeviceVulkan12Features sup12{};
    sup12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    sup12.pNext = &sup13;
    VkPhysicalDeviceFeatures2 sup2{};
    sup2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    sup2.pNext = &sup12;
    vk.vkGetPhysicalDeviceFeatures2(phys, &sup2);
    VK_CHECK(sup13.synchronization2 == VK_TRUE);
    VK_CHECK(sup13.dynamicRendering == VK_TRUE);
    VK_CHECK(sup12.timelineSemaphore == VK_TRUE);

    VkPhysicalDeviceVulkan13Features en13{};
    en13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    en13.synchronization2 = VK_TRUE;
    en13.dynamicRendering = VK_TRUE;
    en13.maintenance4 = sup13.maintenance4;
    en13.pipelineCreationCacheControl = sup13.pipelineCreationCacheControl;

    VkPhysicalDeviceVulkan12Features en12{};
    en12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    en12.pNext = &en13;
    en12.timelineSemaphore = VK_TRUE;
    en12.imagelessFramebuffer = sup12.imagelessFramebuffer;
    en12.hostQueryReset = sup12.hostQueryReset;
    en12.separateDepthStencilLayouts = sup12.separateDepthStencilLayouts;
    en12.subgroupBroadcastDynamicId = sup12.subgroupBroadcastDynamicId;

    const float q_prio = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = gfx_qf;
    qci.queueCount = 1u;
    qci.pQueuePriorities = &q_prio;

    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = &en12;
    dci.queueCreateInfoCount = 1u;
    dci.pQueueCreateInfos = &qci;

    VkDevice device = VK_NULL_HANDLE;
    VK_CHECK(vk.vkCreateDevice(phys, &dci, nullptr, &device) == VK_SUCCESS);
    VK_CHECK(vk.load_device(device));

    VkQueue queue = VK_NULL_HANDLE;
    vk.vkGetDeviceQueue(device, gfx_qf, 0u, &queue);
    VK_CHECK(queue != VK_NULL_HANDLE);

    VkCommandPoolCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = gfx_qf;
    VkCommandPool transient_pool = VK_NULL_HANDLE;
    VK_CHECK(vk.vkCreateCommandPool(device, &cpci, nullptr, &transient_pool) == VK_SUCCESS);

    VkPhysicalDeviceMemoryProperties mem_props{};
    vk.vkGetPhysicalDeviceMemoryProperties(phys, &mem_props);
    uint32_t dev_local_idx = UINT32_MAX;
    uint32_t host_coh_idx = UINT32_MAX;
    uint32_t dev_local_mask = 0u;
    uint32_t host_coh_mask = 0u;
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
    VK_CHECK(dev_local_idx != UINT32_MAX && host_coh_idx != UINT32_MAX);

    std::mutex queue_mu;
    std::mutex transient_mu;
    std::atomic<uint32_t> live_handles{0u};
    std::atomic<uint64_t> next_serial{1ULL};
    std::atomic<uint64_t> submissions{0ULL};
    auto reg = std::make_shared<qiv::gfx::VulkanSessionRegistry>();

    qiv::gfx::VulkanSyncThread sync_thread(
        [&](uint64_t fence_raw, uint64_t timeout_ns) -> int32_t {
            const auto fence = reinterpret_cast<VkFence>(static_cast<uintptr_t>(fence_raw));
            return static_cast<int32_t>(vk.vkWaitForFences(device, 1u, &fence, VK_TRUE, timeout_ns));
        },
        [&](uint64_t fence_raw) {
            const auto fence = reinterpret_cast<VkFence>(static_cast<uintptr_t>(fence_raw));
            vk.vkDestroyFence(device, fence, nullptr);
            live_handles.fetch_sub(1u, std::memory_order_relaxed);
        });

    qiv::gfx::VulkanHostServices svc{};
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
    svc.timeline_semaphore_enabled = true;
    svc.dynamic_rendering_enabled = true;
    svc.imageless_framebuffer_enabled = (en12.imagelessFramebuffer == VK_TRUE);
    svc.sync_thread = &sync_thread;
    svc.queue_mutex = &queue_mu;
    svc.live_vk_handles = &live_handles;
    svc.next_sync_serial = &next_serial;
    svc.vk_submissions_count = &submissions;
    svc.host_caps.struct_version = qiv::gfx::kQivVkHostCapsVersion;
    svc.host_caps.api_version = VK_API_VERSION_1_2;
    svc.host_caps.wire_protocol_version = QIV_VK_WIRE_PROTOCOL_VERSION;
    svc.host_caps.opcode_table_hash = QIV_VK_OPCODE_TABLE_HASH;
    if (en12.separateDepthStencilLayouts == VK_TRUE) {
        svc.host_caps.vk12_feature_bits |= qiv::gfx::kVk12FeatSeparateDepthStencilLayouts;
    }
    if (en12.subgroupBroadcastDynamicId == VK_TRUE) {
        svc.host_caps.vk12_feature_bits |= qiv::gfx::kVk12FeatSubgroupBroadcastDynamicId;
    }
    svc.session_registry = reg;

    // -------------------------------------------------------------------------
    // 1. Handshake version & opcode-table hash checks (positive + fail-closed negative)
    // -------------------------------------------------------------------------
    {
        qiv::gfx::VulkanWireDecoder bad_dec(svc);
        std::vector<uint8_t> rep;
        std::optional<qiv::gfx::VkWireReader> rr;
        qiv::gfx::VkWireWriter w;
        QivVkHandshakeRequest bad_hs{};
        bad_hs.opcode_table_hash ^= 1ULL;
        VK_CHECK(w.write_pod(bad_hs));
        const auto rh = dispatch_and_open(
            bad_dec, w.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, 1ULL), rep, rr);
        VK_CHECK(rh.vk_result == VK_ERROR_INCOMPATIBLE_DRIVER);
        VK_CHECK(bad_dec.session_poisoned());
        bad_dec.destroy_all();
    }

    // -------------------------------------------------------------------------
    // 2. Real Vulkan 1.3 Compute Pipeline + Sync2 + Readback on Lavapipe
    // -------------------------------------------------------------------------
    {
        qiv::gfx::VulkanWireDecoder dec(svc);
        std::vector<uint8_t> rep;
        std::optional<qiv::gfx::VkWireReader> rr;
        uint64_t seq = 1ULL;

        // Valid handshake
        {
            qiv::gfx::VkWireWriter w;
            const QivVkHandshakeRequest hs{};
            VK_CHECK(w.write_pod(hs));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, seq++), rep, rr).vk_result == VK_SUCCESS);
            QivVkHostCapsPayload caps{};
            VK_CHECK(rr->read_pod(caps));
            VK_CHECK(caps.wire_protocol_version == QIV_VK_WIRE_PROTOCOL_VERSION);
            VK_CHECK(caps.opcode_table_hash == QIV_VK_OPCODE_TABLE_HASH);
        }

        auto create_buf = [&](uint64_t bytes, uint32_t usage) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(usage));
            VK_CHECK(w.write_pod<uint64_t>(bytes));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++), rep, rr).vk_result == VK_SUCCESS);
            uint64_t id = 0ULL;
            VK_CHECK(rr->read_pod(id));
            return id;
        };
        auto get_buf_req_size = [&](uint64_t buf_id) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(buf_id));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkGetBufferMemoryRequirements, seq++), rep, rr).vk_result == VK_SUCCESS);
            uint64_t sz = 0ULL;
            VK_CHECK(rr->read_pod(sz));
            return sz;
        };
        auto alloc_mem = [&](uint64_t bytes, uint32_t guest_type) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(bytes));
            VK_CHECK(w.write_pod<uint32_t>(guest_type));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rep, rr).vk_result == VK_SUCCESS);
            uint64_t id = 0ULL;
            VK_CHECK(rr->read_pod(id));
            return id;
        };
        auto bind_buf = [&](uint64_t buf_id, uint64_t mem_id, uint64_t off) {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(buf_id));
            VK_CHECK(w.write_pod<uint64_t>(mem_id));
            VK_CHECK(w.write_pod<uint64_t>(off));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkBindBufferMemory, seq++), rep, rr).vk_result == VK_SUCCESS);
        };

        constexpr uint32_t kElems = 64u;
        constexpr uint64_t kBytes = kElems * sizeof(uint32_t);
        const uint64_t src_buf = create_buf(kBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        const uint64_t src_mem = alloc_mem(std::max<uint64_t>(4096ULL, get_buf_req_size(src_buf)), 1u);
        bind_buf(src_buf, src_mem, 0ULL);

        const uint64_t dst_buf = create_buf(kBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const uint64_t dst_mem = alloc_mem(std::max<uint64_t>(4096ULL, get_buf_req_size(dst_buf)), 1u);
        bind_buf(dst_buf, dst_mem, 0ULL);

        std::array<uint32_t, kElems> input{};
        for (uint32_t i = 0u; i < kElems; ++i) {
            input[i] = 10u + i;
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(src_mem));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_bytes(input.data(), kBytes));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, seq++), rep, rr).vk_result == VK_SUCCESS);
        }

        const auto spv = make_compute_double_plus_seven_spirv();
        uint64_t mod_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_bytes(spv.data(), spv.size() * sizeof(uint32_t)));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, seq++), rep, rr).vk_result == VK_SUCCESS);
            VK_CHECK(rr->read_pod(mod_id));
        }

        uint64_t dsl_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, seq++), rep, rr).vk_result == VK_SUCCESS);
            VK_CHECK(rr->read_pod(dsl_id));
        }
        uint64_t pl_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{dsl_id}));
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WirePushConstantRange>(nullptr, 0u));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, seq++), rep, rr).vk_result == VK_SUCCESS);
            VK_CHECK(rr->read_pod(pl_id));
        }
        uint64_t dp_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(2u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            qiv::gfx::vk_wire::WireDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2u};
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireDescriptorPoolSize>(std::array{ps}));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, seq++), rep, rr).vk_result == VK_SUCCESS);
            VK_CHECK(rr->read_pod(dp_id));
        }
        uint64_t ds_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(dp_id));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{dsl_id}));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkAllocateDescriptorSets, seq++), rep, rr).vk_result == VK_SUCCESS);
            auto ids = rr->read_array<uint64_t>(4u);
            VK_CHECK(ids.has_value() && ids->size() == 1u);
            ds_id = (*ids)[0];
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(ds_id));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            qiv::gfx::vk_wire::WireDescriptorBufferInfo bi{src_buf, 0ULL, kBytes};
            VK_CHECK(w.write_pod(bi));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkUpdateDescriptorSets, seq++), rep, rr).vk_result == VK_SUCCESS);
        }
        // 2b. S2.1: VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT must not poison session
        if (sup13.pipelineCreationCacheControl == VK_TRUE) {
            const uint32_t handles_before = live_handles.load(std::memory_order_acquire);
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint32_t>(2u));
            const std::array<uint32_t, 2> pipe_flags = {
                0u, static_cast<uint32_t>(VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT)};
            for (uint32_t idx = 0u; idx < 2u; ++idx) {
                VK_CHECK(w.write_pod<uint32_t>(pipe_flags[idx]));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
                VK_CHECK(w.write_pod<uint64_t>(mod_id));
                VK_CHECK(w.write_string("main"));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint64_t>(pl_id));
                VK_CHECK(w.write_pod<uint64_t>(0ULL));
                VK_CHECK(w.write_pod<int32_t>(-1));
            }
            const auto rh = dispatch_and_open(
                dec, w.finish_packet(QIV_VK_OP_vkCreateComputePipelines, seq++), rep, rr);
            VK_CHECK(rh.vk_result == VK_SUCCESS || rh.vk_result == VK_PIPELINE_COMPILE_REQUIRED);
            VK_CHECK(!dec.session_poisoned());
            auto ids = rr->read_array<uint64_t>(4u);
            VK_CHECK(ids.has_value() && ids->size() == 2u);
            VK_CHECK((*ids)[0] != 0ULL);
            const uint32_t created_count = ((*ids)[1] != 0ULL) ? 2u : 1u;
            VK_CHECK(live_handles.load(std::memory_order_acquire) == handles_before + created_count);
            for (uint64_t pid : *ids) {
                if (pid != 0ULL) {
                    qiv::gfx::VkWireWriter dw;
                    VK_CHECK(dw.write_pod<uint64_t>(pid));
                    VK_CHECK(dispatch_and_open(
                        dec, dw.finish_packet(QIV_VK_OP_vkDestroyPipeline, seq++), rep, rr).vk_result == VK_SUCCESS);
                }
            }
            VK_CHECK(live_handles.load(std::memory_order_acquire) == handles_before);
        }

        uint64_t pipe_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
            VK_CHECK(w.write_pod<uint64_t>(mod_id));
            VK_CHECK(w.write_string("main"));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint64_t>(pl_id));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<int32_t>(-1));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkCreateComputePipelines, seq++), rep, rr).vk_result == VK_SUCCESS);
            auto ids = rr->read_array<uint64_t>(4u);
            VK_CHECK(ids.has_value() && ids->size() == 1u);
            pipe_id = (*ids)[0];
        }

        uint64_t cpool_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rep, rr).vk_result == VK_SUCCESS);
            VK_CHECK(rr->read_pod(cpool_id));
        }
        uint64_t cb_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(cpool_id));
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rep, rr).vk_result == VK_SUCCESS);
            auto ids = rr->read_array<uint64_t>(4u);
            VK_CHECK(ids.has_value() && ids->size() == 1u);
            cb_id = (*ids)[0];
        }
        uint64_t fence_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkCreateFence, seq++), rep, rr).vk_result == VK_SUCCESS);
            VK_CHECK(rr->read_pod(fence_id));
        }

        // Record compute + sync2 barrier + copyBuffer2 via QivVkCmdRecorder
        qiv::vk::QivVkCmdRecorder rec;
        VK_CHECK(rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
        rec.cmd_bind_pipeline(VK_PIPELINE_BIND_POINT_COMPUTE, reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(pipe_id)));
        const VkDescriptorSet dsh = reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(ds_id));
        rec.cmd_bind_descriptor_sets(
            VK_PIPELINE_BIND_POINT_COMPUTE,
            reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(pl_id)),
            0u, 1u, &dsh, 0u, nullptr);
        rec.cmd_dispatch(kElems, 1u, 1u);

        VkBufferMemoryBarrier2 bmb{};
        bmb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        bmb.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        bmb.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        bmb.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        bmb.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        bmb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bmb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bmb.buffer = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(src_buf));
        bmb.offset = 0ULL;
        bmb.size = kBytes;
        VkDependencyInfo dep{};
        dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dep.bufferMemoryBarrierCount = 1u;
        dep.pBufferMemoryBarriers = &bmb;
        rec.cmd_pipeline_barrier2(&dep);

        VkBufferCopy2 region{};
        region.sType = VK_STRUCTURE_TYPE_BUFFER_COPY_2;
        region.size = kBytes;
        VkCopyBufferInfo2 copy2{};
        copy2.sType = VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2;
        copy2.srcBuffer = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(src_buf));
        copy2.dstBuffer = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(dst_buf));
        copy2.regionCount = 1u;
        copy2.pRegions = &region;
        rec.cmd_copy_buffer2(&copy2);

        VK_CHECK(rec.end());
        const auto blob = rec.build_blob_packet(cb_id, seq++);
        VK_CHECK(!blob.empty());
        VK_CHECK(dispatch_and_open(dec, blob, rep, rr).vk_result == VK_SUCCESS);

        // Submit via vkQueueSubmit2
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(fence_id));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireSemaphoreSubmitInfo>(nullptr, 0u));
            qiv::gfx::vk_wire::WireCommandBufferSubmitInfo cbi{cb_id, 0u, 0u};
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireCommandBufferSubmitInfo>(std::array{cbi}));
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireSemaphoreSubmitInfo>(nullptr, 0u));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkQueueSubmit2, seq++), rep, rr).vk_result == VK_SUCCESS);
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{fence_id}));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(5000ULL * 1000ULL * 1000ULL));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkWaitForFences, seq++), rep, rr).vk_result == VK_SUCCESS);
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(dst_mem));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint64_t>(kBytes));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_QIV_MEMORY_DOWNLOAD, seq++), rep, rr).vk_result == VK_SUCCESS);
            std::span<const uint8_t> dl;
            VK_CHECK(rr->read_bytes(dl));
            VK_CHECK(dl.size() == kBytes);
            std::array<uint32_t, kElems> out_vals{};
            std::memcpy(out_vals.data(), dl.data(), kBytes);
            for (uint32_t i = 0u; i < kElems; ++i) {
                VK_CHECK(out_vals[i] == (input[i] * 2u + 7u));
            }
        }

        // ---------------------------------------------------------------------
        // 3. Real Vulkan 1.3 Dynamic Rendering Clear + Image->Buffer Readback
        // ---------------------------------------------------------------------
        constexpr uint32_t kDim = 16u;
        constexpr uint64_t kImgBytes = kDim * kDim * 4u;
        uint64_t img_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_TYPE_2D));
            VK_CHECK(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
            VK_CHECK(w.write_pod<uint32_t>(kDim));
            VK_CHECK(w.write_pod<uint32_t>(kDim));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(VK_SAMPLE_COUNT_1_BIT));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_TILING_OPTIMAL));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_LAYOUT_UNDEFINED));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkCreateImage, seq++), rep, rr).vk_result == VK_SUCCESS);
            VK_CHECK(rr->read_pod(img_id));
        }
        uint64_t img_mem = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(img_id));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkGetImageMemoryRequirements, seq++), rep, rr).vk_result == VK_SUCCESS);
            uint64_t req_sz = 0ULL;
            VK_CHECK(rr->read_pod(req_sz));
            img_mem = alloc_mem(std::max<uint64_t>(4096ULL, req_sz), 0u);
            qiv::gfx::VkWireWriter bw;
            VK_CHECK(bw.write_pod<uint64_t>(img_id));
            VK_CHECK(bw.write_pod<uint64_t>(img_mem));
            VK_CHECK(bw.write_pod<uint64_t>(0ULL));
            VK_CHECK(dispatch_and_open(dec, bw.finish_packet(QIV_VK_OP_vkBindImageMemory, seq++), rep, rr).vk_result == VK_SUCCESS);
        }
        uint64_t iv_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint64_t>(img_id));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_VIEW_TYPE_2D));
            VK_CHECK(w.write_pod<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_IMAGE_ASPECT_COLOR_BIT));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkCreateImageView, seq++), rep, rr).vk_result == VK_SUCCESS);
            VK_CHECK(rr->read_pod(iv_id));
        }
        const uint64_t rb_buf = create_buf(kImgBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        const uint64_t rb_mem = alloc_mem(std::max<uint64_t>(4096ULL, get_buf_req_size(rb_buf)), 1u);
        bind_buf(rb_buf, rb_mem, 0ULL);

        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{fence_id}));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkResetFences, seq++), rep, rr).vk_result == VK_SUCCESS);
        }

        qiv::vk::QivVkCmdRecorder grec;
        VK_CHECK(grec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
        VkImageMemoryBarrier2 to_att{};
        to_att.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        to_att.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
        to_att.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        to_att.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        to_att.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        to_att.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        to_att.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_att.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_att.image = reinterpret_cast<VkImage>(static_cast<uintptr_t>(img_id));
        to_att.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        VkDependencyInfo gdep1{};
        gdep1.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        gdep1.imageMemoryBarrierCount = 1u;
        gdep1.pImageMemoryBarriers = &to_att;
        grec.cmd_pipeline_barrier2(&gdep1);

        VkRenderingAttachmentInfo color_att{};
        color_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        color_att.imageView = reinterpret_cast<VkImageView>(static_cast<uintptr_t>(iv_id));
        color_att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        color_att.clearValue.color.float32[0] = 0.25f;
        color_att.clearValue.color.float32[1] = 0.50f;
        color_att.clearValue.color.float32[2] = 1.00f;
        color_att.clearValue.color.float32[3] = 1.00f;
        VkRenderingInfo ri{};
        ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        ri.renderArea = {{0, 0}, {kDim, kDim}};
        ri.layerCount = 1u;
        ri.colorAttachmentCount = 1u;
        ri.pColorAttachments = &color_att;
        grec.cmd_begin_rendering(&ri);
        grec.cmd_end_rendering();

        VkImageMemoryBarrier2 to_src = to_att;
        to_src.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        to_src.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        to_src.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        to_src.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        to_src.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        to_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        VkDependencyInfo gdep2{};
        gdep2.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        gdep2.imageMemoryBarrierCount = 1u;
        gdep2.pImageMemoryBarriers = &to_src;
        grec.cmd_pipeline_barrier2(&gdep2);

        VkBufferImageCopy bic{};
        bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        bic.imageExtent = {kDim, kDim, 1u};
        grec.cmd_copy_image_to_buffer(
            reinterpret_cast<VkImage>(static_cast<uintptr_t>(img_id)),
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(rb_buf)),
            1u, &bic);

        VK_CHECK(grec.end());
        const auto gblob = grec.build_blob_packet(cb_id, seq++);
        VK_CHECK(dispatch_and_open(dec, gblob, rep, rr).vk_result == VK_SUCCESS);

        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(fence_id));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireSemaphoreSubmitInfo>(nullptr, 0u));
            qiv::gfx::vk_wire::WireCommandBufferSubmitInfo cbi{cb_id, 0u, 0u};
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireCommandBufferSubmitInfo>(std::array{cbi}));
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireSemaphoreSubmitInfo>(nullptr, 0u));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkQueueSubmit2, seq++), rep, rr).vk_result == VK_SUCCESS);
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{fence_id}));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(5000ULL * 1000ULL * 1000ULL));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkWaitForFences, seq++), rep, rr).vk_result == VK_SUCCESS);
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(rb_mem));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint64_t>(kImgBytes));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_QIV_MEMORY_DOWNLOAD, seq++), rep, rr).vk_result == VK_SUCCESS);
            std::span<const uint8_t> dl;
            VK_CHECK(rr->read_bytes(dl));
            VK_CHECK(dl.size() == kImgBytes);
            for (size_t i = 0u; i < kImgBytes; i += 4u) {
                VK_CHECK(std::abs(static_cast<int>(dl[i + 0u]) - 64) <= 2);
                VK_CHECK(std::abs(static_cast<int>(dl[i + 1u]) - 128) <= 2);
                VK_CHECK(std::abs(static_cast<int>(dl[i + 2u]) - 255) <= 2);
                VK_CHECK(dl[i + 3u] == 255u);
            }
        }

        // Deferred parent destruction test against real Lavapipe + Khronos Validation Layer:
        // Free memory while bound to image, destroy image while bound to view -> 0 validation errors!
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(img_mem));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkFreeMemory, seq++), rep, rr).vk_result == VK_SUCCESS);
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(img_id));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkDestroyImage, seq++), rep, rr).vk_result == VK_SUCCESS);
        }
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(iv_id));
            VK_CHECK(dispatch_and_open(dec, w.finish_packet(QIV_VK_OP_vkDestroyImageView, seq++), rep, rr).vk_result == VK_SUCCESS);
        }

        dec.destroy_all();
    }

    // -------------------------------------------------------------------------
    // 4. F1 Security Negative Probes under Khronos Validation (0 validation errors!)
    // -------------------------------------------------------------------------
    // 4a. Malformed SPIR-V blocked by host SPIRV-Tools before vkCreateShaderModule
    {
        qiv::gfx::VulkanWireDecoder neg(svc);
        std::vector<uint8_t> rep;
        std::optional<qiv::gfx::VkWireReader> rr;
        auto bad_spv = make_compute_double_plus_seven_spirv();
        bad_spv[5] = 0xDEADBEEFu;
        qiv::gfx::VkWireWriter w;
        VK_CHECK(w.write_pod<uint32_t>(0u));
        VK_CHECK(w.write_bytes(bad_spv.data(), bad_spv.size() * sizeof(uint32_t)));
        VK_CHECK(dispatch_and_open(neg, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, 1ULL), rep, rr).vk_result ==
                 VK_ERROR_INITIALIZATION_FAILED);
        VK_CHECK(neg.session_poisoned());
        neg.destroy_all();
    }

    // 3b. S2.2: Cross-session host-visible memory zeroing (session A writes 0x5A & frees, session B reads zeros)
    {
        constexpr uint64_t kZeroBytes = 65536ULL;
        {
            qiv::gfx::VulkanWireDecoder sess_a(svc);
            std::vector<uint8_t> rep;
            std::optional<qiv::gfx::VkWireReader> rr;
            uint64_t seq = 1ULL;
            qiv::gfx::VkWireWriter aw;
            VK_CHECK(aw.write_pod<uint64_t>(kZeroBytes));
            VK_CHECK(aw.write_pod<uint32_t>(1u));
            VK_CHECK(aw.write_pod<uint32_t>(0u));
            VK_CHECK(aw.write_pod<uint64_t>(0ULL));
            VK_CHECK(dispatch_and_open(sess_a, aw.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            uint64_t mem_a = 0ULL;
            VK_CHECK(rr->read_pod(mem_a));
            VK_CHECK(mem_a != 0ULL);

            std::vector<uint8_t> pattern(static_cast<size_t>(kZeroBytes), 0x5Au);
            qiv::gfx::VkWireWriter uw;
            VK_CHECK(uw.write_pod<uint64_t>(mem_a));
            VK_CHECK(uw.write_pod<uint64_t>(0ULL));
            VK_CHECK(uw.write_bytes(pattern));
            VK_CHECK(dispatch_and_open(sess_a, uw.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);

            qiv::gfx::VkWireWriter fw;
            VK_CHECK(fw.write_pod<uint64_t>(mem_a));
            VK_CHECK(dispatch_and_open(sess_a, fw.finish_packet(QIV_VK_OP_vkFreeMemory, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            sess_a.destroy_all();
        }
        {
            qiv::gfx::VulkanWireDecoder sess_b(svc);
            std::vector<uint8_t> rep;
            std::optional<qiv::gfx::VkWireReader> rr;
            uint64_t seq = 1ULL;
            qiv::gfx::VkWireWriter aw;
            VK_CHECK(aw.write_pod<uint64_t>(kZeroBytes));
            VK_CHECK(aw.write_pod<uint32_t>(1u));
            VK_CHECK(aw.write_pod<uint32_t>(0u));
            VK_CHECK(aw.write_pod<uint64_t>(0ULL));
            VK_CHECK(dispatch_and_open(sess_b, aw.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            uint64_t mem_b = 0ULL;
            VK_CHECK(rr->read_pod(mem_b));
            VK_CHECK(mem_b != 0ULL);

            qiv::gfx::VkWireWriter dw;
            VK_CHECK(dw.write_pod<uint64_t>(mem_b));
            VK_CHECK(dw.write_pod<uint64_t>(0ULL));
            VK_CHECK(dw.write_pod<uint64_t>(kZeroBytes));
            VK_CHECK(dispatch_and_open(sess_b, dw.finish_packet(QIV_VK_OP_QIV_MEMORY_DOWNLOAD, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            std::span<const uint8_t> dl;
            VK_CHECK(rr->read_bytes(dl));
            VK_CHECK(dl.size() == kZeroBytes);
            for (uint8_t b : dl) {
                VK_CHECK(b == 0u);
            }
            sess_b.destroy_all();
        }
    }

    // 3c. S2.3: Submit a command buffer referencing a buffer + memory, then immediately destroy
    //     both while the submit is in flight (WITHOUT waiting for the fence first). Under
    //     VK_LAYER_KHRONOS_validation, retiring until last_use_serial completes yields 0 validation
    //     errors and 0 leaked handles.
    {
        qiv::gfx::VulkanWireDecoder s23_dec(svc);
        std::vector<uint8_t> rep;
        std::optional<qiv::gfx::VkWireReader> rr;
        uint64_t seq = 1ULL;

        uint64_t b_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_BUFFER_USAGE_TRANSFER_DST_BIT));
            VK_CHECK(w.write_pod<uint64_t>(4096ULL));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(dispatch_and_open(s23_dec, w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            VK_CHECK(rr->read_pod(b_id));
        }
        uint64_t m_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(b_id));
            VK_CHECK(dispatch_and_open(s23_dec, w.finish_packet(QIV_VK_OP_vkGetBufferMemoryRequirements, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            uint64_t rsz = 0ULL;
            VK_CHECK(rr->read_pod(rsz));

            qiv::gfx::VkWireWriter mw;
            VK_CHECK(mw.write_pod<uint64_t>(std::max<uint64_t>(4096ULL, rsz)));
            VK_CHECK(mw.write_pod<uint32_t>(0u));
            VK_CHECK(mw.write_pod<uint32_t>(0u));
            VK_CHECK(mw.write_pod<uint64_t>(0ULL));
            VK_CHECK(dispatch_and_open(s23_dec, mw.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            VK_CHECK(rr->read_pod(m_id));

            qiv::gfx::VkWireWriter bw;
            VK_CHECK(bw.write_pod<uint64_t>(b_id));
            VK_CHECK(bw.write_pod<uint64_t>(m_id));
            VK_CHECK(bw.write_pod<uint64_t>(0ULL));
            VK_CHECK(dispatch_and_open(s23_dec, bw.finish_packet(QIV_VK_OP_vkBindBufferMemory, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
        }
        uint64_t cp = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(dispatch_and_open(s23_dec, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            VK_CHECK(rr->read_pod(cp));
        }
        uint64_t cb = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(cp));
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(dispatch_and_open(s23_dec, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            auto ids = rr->read_array<uint64_t>(4u);
            VK_CHECK(ids.has_value() && ids->size() == 1u);
            cb = (*ids)[0];
        }
        qiv::vk::QivVkCmdRecorder rec;
        VK_CHECK(rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
        rec.cmd_fill_buffer(reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(b_id)), 0ULL, 4096ULL, 0xCAFEu);
        VK_CHECK(rec.end());
        VK_CHECK(dispatch_and_open(s23_dec, rec.build_blob_packet(cb, seq++), rep, rr).vk_result == VK_SUCCESS);

        // Submit WITHOUT waiting for fence, then immediately destroy buffer + memory!
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{cb}));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_pod<uint8_t>(0u));
            VK_CHECK(dispatch_and_open(s23_dec, w.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
        }
        {
            qiv::gfx::VkWireWriter dw;
            VK_CHECK(dw.write_pod<uint64_t>(b_id));
            VK_CHECK(dispatch_and_open(s23_dec, dw.finish_packet(QIV_VK_OP_vkDestroyBuffer, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
        }
        {
            qiv::gfx::VkWireWriter fw;
            VK_CHECK(fw.write_pod<uint64_t>(m_id));
            VK_CHECK(dispatch_and_open(s23_dec, fw.finish_packet(QIV_VK_OP_vkFreeMemory, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
        }
        const uint64_t sub_serial = s23_dec.resource_table().last_sync_serial();
        VK_CHECK(sub_serial > 0ULL);
        VK_CHECK(sync_thread.wait_for_serial(sub_serial, 5000u));
        // Send a no-op packet to drain retire queue before teardown.
        {
            qiv::gfx::VkWireWriter nw;
            VK_CHECK(nw.write_pod<uint64_t>(0ULL));
            VK_CHECK(dispatch_and_open(s23_dec, nw.finish_packet(QIV_VK_OP_vkDestroyFence, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
        }
        VK_CHECK(s23_dec.resource_table().retire_queue_size() == 0u);
        s23_dec.destroy_all();
    }

    // 4b. Out-of-bounds vkCmdCopyBuffer blocked before host command buffer recording
    {
        qiv::gfx::VulkanWireDecoder neg(svc);
        std::vector<uint8_t> rep;
        std::optional<qiv::gfx::VkWireReader> rr;
        uint64_t seq = 1ULL;

        auto make_bound_buf = [&](uint64_t bytes) -> uint64_t {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT));
            VK_CHECK(w.write_pod<uint64_t>(bytes));
            VK_CHECK(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(dispatch_and_open(neg, w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++), rep, rr).vk_result == VK_SUCCESS);
            uint64_t bid = 0ULL;
            VK_CHECK(rr->read_pod(bid));

            qiv::gfx::VkWireWriter rw;
            VK_CHECK(rw.write_pod<uint64_t>(bid));
            VK_CHECK(dispatch_and_open(neg, rw.finish_packet(QIV_VK_OP_vkGetBufferMemoryRequirements, seq++), rep, rr).vk_result == VK_SUCCESS);
            uint64_t rsz = 0ULL;
            VK_CHECK(rr->read_pod(rsz));

            qiv::gfx::VkWireWriter mw;
            VK_CHECK(mw.write_pod<uint64_t>(std::max<uint64_t>(4096ULL, rsz)));
            VK_CHECK(mw.write_pod<uint32_t>(1u));
            VK_CHECK(mw.write_pod<uint32_t>(0u));
            VK_CHECK(mw.write_pod<uint64_t>(0ULL));
            VK_CHECK(dispatch_and_open(neg, mw.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rep, rr).vk_result == VK_SUCCESS);
            uint64_t mid = 0ULL;
            VK_CHECK(rr->read_pod(mid));

            qiv::gfx::VkWireWriter bw;
            VK_CHECK(bw.write_pod<uint64_t>(bid));
            VK_CHECK(bw.write_pod<uint64_t>(mid));
            VK_CHECK(bw.write_pod<uint64_t>(0ULL));
            VK_CHECK(dispatch_and_open(neg, bw.finish_packet(QIV_VK_OP_vkBindBufferMemory, seq++), rep, rr).vk_result == VK_SUCCESS);
            return bid;
        };

        const uint64_t b1 = make_bound_buf(256ULL);
        const uint64_t b2 = make_bound_buf(256ULL);
        uint64_t cp = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(dispatch_and_open(neg, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rep, rr).vk_result == VK_SUCCESS);
            VK_CHECK(rr->read_pod(cp));
        }
        uint64_t cb = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(cp));
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(dispatch_and_open(neg, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rep, rr).vk_result == VK_SUCCESS);
            auto ids = rr->read_array<uint64_t>(4u);
            VK_CHECK(ids.has_value() && ids->size() == 1u);
            cb = (*ids)[0];
        }

        qiv::vk::QivVkCmdRecorder bad_rec;
        VK_CHECK(bad_rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
        VkBufferCopy oob_cpy{0ULL, 0ULL, 512ULL}; // > 256 B!
        bad_rec.cmd_copy_buffer(
            reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(b1)),
            reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(b2)),
            1u, &oob_cpy);
        VK_CHECK(bad_rec.end());
        const auto bad_blob = bad_rec.build_blob_packet(cb, seq++);
        VK_CHECK(dispatch_and_open(neg, bad_blob, rep, rr).vk_result == VK_ERROR_INITIALIZATION_FAILED);
        VK_CHECK(neg.session_poisoned());
        neg.destroy_all();
    }

    // -------------------------------------------------------------------------
    // 4b. S2.5 Commit 1 Lavapipe Negative Check: invalid draw/dispatch never reach driver
    // -------------------------------------------------------------------------
    {
        auto test_bad_record = [&](auto&& emit_fn) {
            qiv::gfx::VulkanWireDecoder neg(svc);
            uint64_t seq = 1ULL;
            std::vector<uint8_t> rep;
            std::optional<qiv::gfx::VkWireReader> rr;

            uint64_t cp = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(dispatch_and_open(neg, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                VK_CHECK(rr->read_pod(cp));
            }
            uint64_t cb = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint64_t>(cp));
                VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
                VK_CHECK(w.write_pod<uint32_t>(1u));
                VK_CHECK(dispatch_and_open(neg, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                auto ids = rr->read_array<uint64_t>(4u);
                VK_CHECK(ids.has_value() && ids->size() == 1u);
                cb = (*ids)[0];
            }
            qiv::vk::QivVkCmdRecorder bad_rec;
            VK_CHECK(bad_rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
            emit_fn(bad_rec);
            VK_CHECK(bad_rec.end());
            VK_CHECK(dispatch_and_open(neg, bad_rec.build_blob_packet(cb, seq++), rep, rr).vk_result ==
                     VK_ERROR_INITIALIZATION_FAILED);
            VK_CHECK(neg.session_poisoned());
            neg.destroy_all();
        };

        test_bad_record([](qiv::vk::QivVkCmdRecorder& r) { r.cmd_draw(3u, 1u, 0u, 0u); });
        test_bad_record([](qiv::vk::QivVkCmdRecorder& r) { r.cmd_dispatch(1u, 1u, 1u); });
    }

    // -------------------------------------------------------------------------
    // 4c. S2.5 Commit 3 Lavapipe Check: SPIR-V static descriptor-set use & layout compat
    // -------------------------------------------------------------------------
    {
        auto make_set01_compute_spirv = [](bool call_set1_helper) -> std::vector<uint32_t> {
            std::vector<uint32_t> w = {
                0x07230203u, 0x00010000u, 0u, 32u, 0u,
                (2u << 16) | 17u, 1u,
                (3u << 16) | 14u, 0u, 1u,
                (5u << 16) | 15u, 5u, 4u, 0x6E69616Du, 0u,
                (6u << 16) | 16u, 4u, 17u, 1u, 1u, 1u,
                (3u << 16) | 71u, 7u, 2u,
                (5u << 16) | 72u, 7u, 0u, 35u, 0u,
                (4u << 16) | 71u, 9u, 34u, 0u,
                (4u << 16) | 71u, 9u, 33u, 0u,
                (4u << 16) | 71u, 10u, 34u, 1u,
                (4u << 16) | 71u, 10u, 33u, 0u,
                (2u << 16) | 19u, 1u,
                (3u << 16) | 33u, 2u, 1u,
                (4u << 16) | 21u, 5u, 32u, 0u,
                (4u << 16) | 43u, 5u, 6u, 0u,
                (3u << 16) | 30u, 7u, 5u,
                (4u << 16) | 32u, 8u, 2u, 7u,
                (4u << 16) | 32u, 11u, 2u, 5u,
                (4u << 16) | 59u, 8u, 9u, 2u,
                (4u << 16) | 59u, 8u, 10u, 2u,
                (5u << 16) | 54u, 1u, 12u, 0u, 2u,
                (2u << 16) | 248u, 13u,
                (5u << 16) | 65u, 11u, 14u, 10u, 6u,
                (4u << 16) | 61u, 5u, 15u, 14u,
                (1u << 16) | 253u,
                (1u << 16) | 56u,
                (5u << 16) | 54u, 1u, 4u, 0u, 2u,
                (2u << 16) | 248u, 16u,
                (5u << 16) | 65u, 11u, 17u, 9u, 6u,
                (4u << 16) | 61u, 5u, 18u, 17u,
            };
            if (call_set1_helper) {
                w.insert(w.end(), {(4u << 16) | 57u, 1u, 19u, 12u});
            }
            w.insert(w.end(), {(1u << 16) | 253u, (1u << 16) | 56u});
            return w;
        };

        auto run_lavapipe_ds_case = [&](bool call_helper, bool bind_set1, bool expect_ok) {
            qiv::gfx::VulkanWireDecoder ds_dec(svc);
            uint64_t seq = 1ULL;
            std::vector<uint8_t> rep;
            std::optional<qiv::gfx::VkWireReader> rr;

            auto make_ubo = [&]() -> uint64_t {
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT));
                VK_CHECK(w.write_pod<uint64_t>(256ULL));
                VK_CHECK(w.write_pod<uint32_t>(VK_SHARING_MODE_EXCLUSIVE));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkCreateBuffer, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                uint64_t bid = 0ULL;
                VK_CHECK(rr->read_pod(bid));
                qiv::gfx::VkWireWriter rw;
                VK_CHECK(rw.write_pod<uint64_t>(bid));
                VK_CHECK(dispatch_and_open(ds_dec, rw.finish_packet(QIV_VK_OP_vkGetBufferMemoryRequirements, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                uint64_t rsz = 0ULL;
                VK_CHECK(rr->read_pod(rsz));
                qiv::gfx::VkWireWriter mw;
                VK_CHECK(mw.write_pod<uint64_t>(std::max<uint64_t>(4096ULL, rsz)));
                VK_CHECK(mw.write_pod<uint32_t>(1u));
                VK_CHECK(mw.write_pod<uint32_t>(0u));
                VK_CHECK(mw.write_pod<uint64_t>(0ULL));
                VK_CHECK(dispatch_and_open(ds_dec, mw.finish_packet(QIV_VK_OP_vkAllocateMemory, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                uint64_t mid = 0ULL;
                VK_CHECK(rr->read_pod(mid));
                qiv::gfx::VkWireWriter bw;
                VK_CHECK(bw.write_pod<uint64_t>(bid));
                VK_CHECK(bw.write_pod<uint64_t>(mid));
                VK_CHECK(bw.write_pod<uint64_t>(0ULL));
                VK_CHECK(dispatch_and_open(ds_dec, bw.finish_packet(QIV_VK_OP_vkBindBufferMemory, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                return bid;
            };

            const uint64_t ubo0 = make_ubo();
            const uint64_t ubo1 = make_ubo();

            auto make_dsl = [&]() -> uint64_t {
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(1u));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER));
                VK_CHECK(w.write_pod<uint32_t>(1u));
                VK_CHECK(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorSetLayout, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                uint64_t id = 0ULL;
                VK_CHECK(rr->read_pod(id));
                return id;
            };
            const uint64_t dsl0 = make_dsl();
            const uint64_t dsl1 = make_dsl();
            const uint64_t dsl1_equal = make_dsl(); // distinct ID, identical def

            uint64_t pl = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint32_t>(0u));
                const std::array<uint64_t, 2> dsls = {dsl0, dsl1};
                VK_CHECK(w.write_array<uint64_t>(dsls));
                VK_CHECK(w.write_array<qiv::gfx::vk_wire::WirePushConstantRange>(nullptr, 0u));
                VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkCreatePipelineLayout, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                VK_CHECK(rr->read_pod(pl));
            }
            uint64_t dp = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(4u));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                const std::array<qiv::gfx::vk_wire::WireDescriptorPoolSize, 1> ps = {{
                    {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4u},
                }};
                VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireDescriptorPoolSize>(ps));
                VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkCreateDescriptorPool, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                VK_CHECK(rr->read_pod(dp));
            }
            uint64_t set0 = 0ULL;
            uint64_t set1 = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint64_t>(dp));
                const std::array<uint64_t, 2> alloc_dsls = {dsl0, dsl1_equal};
                VK_CHECK(w.write_array<uint64_t>(alloc_dsls));
                VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkAllocateDescriptorSets, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                auto ids = rr->read_array<uint64_t>(4u);
                VK_CHECK(ids.has_value() && ids->size() == 2u);
                set0 = (*ids)[0];
                set1 = (*ids)[1];
            }
            // Write UBOs into set0 and set1 so Lavapipe validation sees valid descriptors.
            {
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint32_t>(2u));
                const std::array<std::pair<uint64_t, uint64_t>, 2> pairs = {{{set0, ubo0}, {set1, ubo1}}};
                for (const auto& [sid, bid] : pairs) {
                    VK_CHECK(w.write_pod<uint64_t>(sid));
                    VK_CHECK(w.write_pod<uint32_t>(0u));
                    VK_CHECK(w.write_pod<uint32_t>(0u));
                    VK_CHECK(w.write_pod<uint32_t>(1u));
                    VK_CHECK(w.write_pod<uint32_t>(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER));
                    VK_CHECK(w.write_pod<uint32_t>(1u)); // buffer payload
                    VK_CHECK(w.write_pod(qiv::gfx::vk_wire::WireDescriptorBufferInfo{bid, 0ULL, 256ULL}));
                }
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkUpdateDescriptorSets, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
            }
            uint64_t sm = 0ULL;
            {
                const auto spv = make_set01_compute_spirv(call_helper);
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_bytes(reinterpret_cast<const uint8_t*>(spv.data()), spv.size() * sizeof(uint32_t)));
                VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkCreateShaderModule, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                VK_CHECK(rr->read_pod(sm));
            }
            uint64_t pipe = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint64_t>(0ULL));
                VK_CHECK(w.write_pod<uint32_t>(1u));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT));
                VK_CHECK(w.write_pod<uint64_t>(sm));
                VK_CHECK(w.write_string("main"));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(w.write_pod<uint64_t>(pl));
                VK_CHECK(w.write_pod<uint64_t>(0ULL));
                VK_CHECK(w.write_pod<int32_t>(-1));
                VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkCreateComputePipelines, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                auto ids = rr->read_array<uint64_t>(4u);
                VK_CHECK(ids.has_value() && ids->size() == 1u);
                pipe = (*ids)[0];
            }
            uint64_t cp = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
                VK_CHECK(w.write_pod<uint32_t>(0u));
                VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                VK_CHECK(rr->read_pod(cp));
            }
            uint64_t cb = 0ULL;
            {
                qiv::gfx::VkWireWriter w;
                VK_CHECK(w.write_pod<uint64_t>(cp));
                VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
                VK_CHECK(w.write_pod<uint32_t>(1u));
                VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                auto ids = rr->read_array<uint64_t>(4u);
                VK_CHECK(ids.has_value() && ids->size() == 1u);
                cb = (*ids)[0];
            }

            qiv::vk::QivVkCmdRecorder rec;
            VK_CHECK(rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
            rec.cmd_bind_pipeline(VK_PIPELINE_BIND_POINT_COMPUTE, reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(pipe)));
            const std::array<VkDescriptorSet, 2> sets = {
                reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(set0)),
                reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(set1)),
            };
            rec.cmd_bind_descriptor_sets(
                VK_PIPELINE_BIND_POINT_COMPUTE,
                reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(pl)),
                0u, bind_set1 ? 2u : 1u, sets.data(), 0u, nullptr);
            rec.cmd_dispatch(1u, 1u, 1u);
            VK_CHECK(rec.end());

            const auto rh = dispatch_and_open(ds_dec, rec.build_blob_packet(cb, seq++), rep, rr);
            if (expect_ok) {
                VK_CHECK(rh.vk_result == VK_SUCCESS);
                qiv::gfx::VkWireWriter sw;
                VK_CHECK(sw.write_pod<uint32_t>(1u));
                VK_CHECK(sw.write_pod<uint64_t>(0ULL));
                VK_CHECK(sw.write_pod<uint64_t>(0ULL));
                VK_CHECK(sw.write_pod<uint64_t>(0ULL));
                VK_CHECK(sw.write_array<uint64_t>(std::array<uint64_t, 1>{cb}));
                VK_CHECK(sw.write_pod<uint64_t>(0ULL));
                VK_CHECK(sw.write_pod<uint8_t>(0u));
                VK_CHECK(dispatch_and_open(ds_dec, sw.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++), rep, rr).vk_result ==
                         VK_SUCCESS);
                VK_CHECK(sync_thread.wait_for_serial(ds_dec.resource_table().last_sync_serial(), 5000u));
            } else {
                VK_CHECK(rh.vk_result == VK_ERROR_INITIALIZATION_FAILED);
                VK_CHECK(ds_dec.session_poisoned());
            }
            ds_dec.destroy_all();
        };

        run_lavapipe_ds_case(false, false, true);  // set 1 unused -> runs cleanly on Lavapipe without set 1 bound
        run_lavapipe_ds_case(true, true, true);    // set 1 used via helper + bound via equal-def distinct dsl -> OK
        run_lavapipe_ds_case(true, false, false);  // set 1 used via helper + omitted -> blocked before Lavapipe
    }

    // -------------------------------------------------------------------------
    // 4d. S2.6 Lavapipe Check: Timeline wait-before-signal parks cleanly and
    //     completes after vkSignalSemaphore with 0 validation errors.
    // -------------------------------------------------------------------------
    {
        qiv::gfx::VulkanWireDecoder sem_dec(svc);
        uint64_t seq = 1ULL;
        std::vector<uint8_t> rep;
        std::optional<qiv::gfx::VkWireReader> rr;

        uint64_t tsem = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(w.write_pod<uint32_t>(VK_SEMAPHORE_TYPE_TIMELINE));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(dispatch_and_open(sem_dec, w.finish_packet(QIV_VK_OP_vkCreateSemaphore, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            VK_CHECK(rr->read_pod(tsem));
        }
        uint64_t cp = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
            VK_CHECK(w.write_pod<uint32_t>(0u));
            VK_CHECK(dispatch_and_open(sem_dec, w.finish_packet(QIV_VK_OP_vkCreateCommandPool, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            VK_CHECK(rr->read_pod(cp));
        }
        uint64_t cb = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(cp));
            VK_CHECK(w.write_pod<uint32_t>(VK_COMMAND_BUFFER_LEVEL_PRIMARY));
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(dispatch_and_open(sem_dec, w.finish_packet(QIV_VK_OP_vkAllocateCommandBuffers, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            auto ids = rr->read_array<uint64_t>(4u);
            VK_CHECK(ids.has_value() && ids->size() == 1u);
            cb = (*ids)[0];
        }
        {
            qiv::vk::QivVkCmdRecorder rec;
            VK_CHECK(rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
            VK_CHECK(rec.end());
            VK_CHECK(dispatch_and_open(sem_dec, rec.build_blob_packet(cb, seq++), rep, rr).vk_result == VK_SUCCESS);
        }

        // Submit waiting on tsem >= 2 (unpromised) and signaling tsem = 3 -> parked!
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(1u));
            VK_CHECK(w.write_pod<uint64_t>(0ULL));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{tsem}));
            VK_CHECK(w.write_array<uint32_t>(std::array<uint32_t, 1>{VK_PIPELINE_STAGE_ALL_COMMANDS_BIT}));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{cb}));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{tsem}));
            VK_CHECK(w.write_pod<uint8_t>(1u));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{2ULL}));
            VK_CHECK(w.write_array<uint64_t>(std::array<uint64_t, 1>{3ULL}));
            VK_CHECK(dispatch_and_open(sem_dec, w.finish_packet(QIV_VK_OP_vkQueueSubmit, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
        }
        VK_CHECK(sem_dec.resource_table().last_sync_serial() == 0ULL);
        VK_CHECK(sem_dec.resource_table().parked_submits().size() == 1u);

        // Signal tsem = 2 -> releases parked submit -> GPU advances tsem to 3.
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(tsem));
            VK_CHECK(w.write_pod<uint64_t>(2ULL));
            VK_CHECK(dispatch_and_open(sem_dec, w.finish_packet(QIV_VK_OP_vkSignalSemaphore, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
        }
        VK_CHECK(sem_dec.resource_table().parked_submits().empty());
        VK_CHECK(sem_dec.resource_table().last_sync_serial() > 0ULL);
        VK_CHECK(sync_thread.wait_for_serial(sem_dec.resource_table().last_sync_serial(), 5000u));

        // Verify counter reached 3 on Lavapipe!
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(tsem));
            VK_CHECK(dispatch_and_open(sem_dec, w.finish_packet(QIV_VK_OP_vkGetSemaphoreCounterValue, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            uint64_t counter_val = 0ULL;
            VK_CHECK(rr->read_pod(counter_val));
            VK_CHECK(counter_val == 3ULL);
        }
        sem_dec.destroy_all();
    }

    // -------------------------------------------------------------------------
    // 4e. S2.8 Separate Depth/Stencil Layouts (vkCreateRenderPass2 pNext) on Lavapipe
    // -------------------------------------------------------------------------
    if (en12.separateDepthStencilLayouts == VK_TRUE && vk.vkCreateRenderPass2 != nullptr) {
        qiv::gfx::VulkanWireDecoder ds_dec(svc);
        std::vector<uint8_t> rep;
        std::optional<qiv::gfx::VkWireReader> rr;
        uint64_t seq = 1ULL;

        {
            qiv::gfx::VkWireWriter w;
            const QivVkHandshakeRequest hs{};
            VK_CHECK(w.write_pod(hs));
            VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
        }

        // Valid vkCreateRenderPass2 with separate depth (DEPTH_ATTACHMENT_OPTIMAL) and
        // stencil (STENCIL_READ_ONLY_OPTIMAL) layouts via VkAttachmentDescriptionStencilLayout
        // and VkAttachmentReferenceStencilLayout.
        uint64_t rp2_id = 0ULL;
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint32_t>(0u));
            const std::array<qiv::gfx::vk_wire::WireAttachmentDescription2, 1> atts = {{
                {0u, static_cast<uint32_t>(VK_FORMAT_D32_SFLOAT_S8_UINT), VK_SAMPLE_COUNT_1_BIT,
                 VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
                 VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                 VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                 1u, VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL},
            }};
            VK_CHECK(w.write_array<qiv::gfx::vk_wire::WireAttachmentDescription2>(atts));
            VK_CHECK(w.write_pod<uint32_t>(1u)); // 1 subpass
            VK_CHECK(w.write_pod<uint32_t>(0u)); // sp_flags
            VK_CHECK(w.write_pod<uint32_t>(VK_PIPELINE_BIND_POINT_GRAPHICS));
            VK_CHECK(w.write_pod<uint32_t>(0u)); // view_mask
            VK_CHECK(w.write_pod<uint64_t>(0ULL)); // inputs
            VK_CHECK(w.write_pod<uint64_t>(0ULL)); // colors
            VK_CHECK(w.write_pod<uint64_t>(0ULL)); // resolves
            VK_CHECK(w.write_pod<uint32_t>(1u));   // has_ds
            const qiv::gfx::vk_wire::WireAttachmentRef2 ds_ref{
                0u,
                static_cast<uint32_t>(VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL),
                0u,
                1u,
                static_cast<uint32_t>(VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL)};
            VK_CHECK(w.write_pod(ds_ref));
            VK_CHECK(w.write_pod<uint32_t>(0u)); // has_ds_resolve
            VK_CHECK(w.write_pod<uint32_t>(0u)); // depth_resolve_mode
            VK_CHECK(w.write_pod<uint32_t>(0u)); // stencil_resolve_mode
            VK_CHECK(w.write_pod(qiv::gfx::vk_wire::WireAttachmentRef2{}));
            VK_CHECK(w.write_pod<uint64_t>(0ULL)); // preserve
            VK_CHECK(w.write_pod<uint64_t>(0ULL)); // deps
            VK_CHECK(w.write_pod<uint64_t>(0ULL)); // correlatedViewMasks
            VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkCreateRenderPass2, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
            VK_CHECK(rr->read_pod(rp2_id));
            VK_CHECK(rp2_id != 0ULL);
        }

        // Destroy cleanly.
        {
            qiv::gfx::VkWireWriter w;
            VK_CHECK(w.write_pod<uint64_t>(rp2_id));
            VK_CHECK(dispatch_and_open(ds_dec, w.finish_packet(QIV_VK_OP_vkDestroyRenderPass, seq++), rep, rr).vk_result ==
                     VK_SUCCESS);
        }
        ds_dec.destroy_all();
    }

    // Teardown real Vulkan device & verify 0 leaked handles and 0 Khronos validation errors.
    sync_thread.stop();
    vk.vkDestroyCommandPool(device, transient_pool, nullptr);
    vk.vkDestroyDevice(device, nullptr);
    destroy_dbg(instance, dbg_messenger, nullptr);
    vk.vkDestroyInstance(instance, nullptr);
    dlclose(libvk);

    const uint64_t val_errs = g_validation_errors.load(std::memory_order_acquire);
    const uint32_t leaked = live_handles.load(std::memory_order_acquire);
    VK_CHECK(val_errs == 0ULL);
    VK_CHECK(leaked == 0u);
    VK_CHECK(reg->global_memory_bytes.load(std::memory_order_acquire) == 0ULL);
    VK_CHECK(reg->global_mapped_bytes.load(std::memory_order_acquire) == 0ULL);
    VK_CHECK(reg->global_handles.load(std::memory_order_acquire) == 0u);

    std::printf(
        "[Linux VkLavapipe Validation] PASSED (device=%s, compute=64/64, graphics=16x16, f1_neg=OK, "
        "validation_errors=%llu, leaked_handles=%u)\n",
        phys_props.deviceName,
        static_cast<unsigned long long>(val_errs),
        leaked);
    return 0;
}
