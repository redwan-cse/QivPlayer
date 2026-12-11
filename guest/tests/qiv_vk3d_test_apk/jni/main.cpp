// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Pure-Vulkan 1.3 3D + Compute + ASTC/EAC verification APK (QivVk3DTestApk).
// Zero EGL / zero GLES: loads libvulkan.so strictly via dlopen/dlsym so the exact
// same binary runs natively on x86_64 and under Digitalis on arm64-v8a.

#define VK_NO_PROTOTYPES
#ifndef VK_USE_PLATFORM_ANDROID_KHR
#define VK_USE_PLATFORM_ANDROID_KHR
#endif

#include <android/log.h>
#include <android/native_activity.h>
#include <android/native_window.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <vector>

namespace {

constexpr const char* kTag = "QivVk3DTest";
constexpr uint32_t kHotLoopIters = 4096u;
constexpr uint32_t kComputeElemCount = 64u;
constexpr uint32_t kExpectedComputeSum = 4160u; // 2 * (64 * 65 / 2)
constexpr uint32_t kTexSize = 64u;
constexpr uint32_t kReadyFrameThreshold = 3u;

constexpr uint32_t hotloop_mix_ref(uint32_t acc, uint32_t idx) {
    uint32_t a = acc ^ (idx + 0x9E37u);
    uint32_t b = acc + (idx ^ 0x85EBu);
    for (uint32_t r = 0u; r < 6u; ++r) {
        a = (a ^ (b >> 5u)) + ((idx + r) << 2u) + 0x1357u;
        b = (b ^ (a << 3u)) + (a >> 7u) + 0x2468u;
        a = (a + b) ^ (idx >> 1u);
        b = (b - a) ^ (a >> 4u);
    }
    return a ^ b;
}

constexpr uint32_t compute_expected_hotloop_sum() {
    uint32_t acc = 0u;
    for (uint32_t i = 0u; i < kHotLoopIters; ++i) {
        acc = hotloop_mix_ref(acc, i);
    }
    return acc;
}

constexpr uint32_t kExpectedHotLoopSum = compute_expected_hotloop_sum();

// ---------------------------------------------------------------------------
// Pre-validated SPIR-V 1.0 shaders (compiled via glslc --target-env=vulkan1.0 -O
// and validated with spirv-val for both vulkan1.0 and vulkan1.3).
// ---------------------------------------------------------------------------

// Vertex shader (vk3d_quad.vert):
// #version 450
// layout(location = 0) in vec3 in_pos;
// layout(location = 1) in vec2 in_uv;
// layout(location = 0) out vec2 out_uv;
// void main() {
//     gl_Position = vec4(in_pos, 1.0);
//     out_uv = in_uv;
// }
constexpr uint32_t kVertSpirv[] = {
    0x07230203u, 0x00010000u, 0x000D000Bu, 0x00000021u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000Bu,
    0x00000001u, 0x4C534C47u, 0x6474732Eu, 0x3035342Eu, 0x00000000u, 0x0003000Eu, 0x00000000u, 0x00000001u,
    0x0009000Fu, 0x00000000u, 0x00000004u, 0x6E69616Du, 0x00000000u, 0x0000000Du, 0x00000012u, 0x0000001Du,
    0x0000001Fu, 0x00030047u, 0x0000000Bu, 0x00000002u, 0x00050048u, 0x0000000Bu, 0x00000000u, 0x0000000Bu,
    0x00000000u, 0x00050048u, 0x0000000Bu, 0x00000001u, 0x0000000Bu, 0x00000001u, 0x00050048u, 0x0000000Bu,
    0x00000002u, 0x0000000Bu, 0x00000003u, 0x00050048u, 0x0000000Bu, 0x00000003u, 0x0000000Bu, 0x00000004u,
    0x00040047u, 0x00000012u, 0x0000001Eu, 0x00000000u, 0x00040047u, 0x0000001Du, 0x0000001Eu, 0x00000000u,
    0x00040047u, 0x0000001Fu, 0x0000001Eu, 0x00000001u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u,
    0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u, 0x00000006u, 0x00000004u,
    0x00040015u, 0x00000008u, 0x00000020u, 0x00000000u, 0x0004002Bu, 0x00000008u, 0x00000009u, 0x00000001u,
    0x0004001Cu, 0x0000000Au, 0x00000006u, 0x00000009u, 0x0006001Eu, 0x0000000Bu, 0x00000007u, 0x00000006u,
    0x0000000Au, 0x0000000Au, 0x00040020u, 0x0000000Cu, 0x00000003u, 0x0000000Bu, 0x0004003Bu, 0x0000000Cu,
    0x0000000Du, 0x00000003u, 0x00040015u, 0x0000000Eu, 0x00000020u, 0x00000001u, 0x0004002Bu, 0x0000000Eu,
    0x0000000Fu, 0x00000000u, 0x00040017u, 0x00000010u, 0x00000006u, 0x00000003u, 0x00040020u, 0x00000011u,
    0x00000001u, 0x00000010u, 0x0004003Bu, 0x00000011u, 0x00000012u, 0x00000001u, 0x0004002Bu, 0x00000006u,
    0x00000014u, 0x3F800000u, 0x00040020u, 0x00000019u, 0x00000003u, 0x00000007u, 0x00040017u, 0x0000001Bu,
    0x00000006u, 0x00000002u, 0x00040020u, 0x0000001Cu, 0x00000003u, 0x0000001Bu, 0x0004003Bu, 0x0000001Cu,
    0x0000001Du, 0x00000003u, 0x00040020u, 0x0000001Eu, 0x00000001u, 0x0000001Bu, 0x0004003Bu, 0x0000001Eu,
    0x0000001Fu, 0x00000001u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200F8u,
    0x00000005u, 0x0004003Du, 0x00000010u, 0x00000013u, 0x00000012u, 0x00050051u, 0x00000006u, 0x00000015u,
    0x00000013u, 0x00000000u, 0x00050051u, 0x00000006u, 0x00000016u, 0x00000013u, 0x00000001u, 0x00050051u,
    0x00000006u, 0x00000017u, 0x00000013u, 0x00000002u, 0x00070050u, 0x00000007u, 0x00000018u, 0x00000015u,
    0x00000016u, 0x00000017u, 0x00000014u, 0x00050041u, 0x00000019u, 0x0000001Au, 0x0000000Du, 0x0000000Fu,
    0x0003003Eu, 0x0000001Au, 0x00000018u, 0x0004003Du, 0x0000001Bu, 0x00000020u, 0x0000001Fu, 0x0003003Eu,
    0x0000001Du, 0x00000020u, 0x000100FDu, 0x00010038u,
};

// Fragment shader (vk3d_quad.frag):
// #version 450
// layout(set = 0, binding = 0) uniform sampler2D u_tex;
// layout(location = 0) in vec2 in_uv;
// layout(location = 0) out vec4 out_color;
// void main() {
//     vec4 texel = texture(u_tex, in_uv);
//     out_color = vec4(texel.rgb, 1.0);
// }
constexpr uint32_t kFragSpirv[] = {
    0x07230203u, 0x00010000u, 0x000D000Bu, 0x0000001Eu, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000Bu,
    0x00000001u, 0x4C534C47u, 0x6474732Eu, 0x3035342Eu, 0x00000000u, 0x0003000Eu, 0x00000000u, 0x00000001u,
    0x0007000Fu, 0x00000004u, 0x00000004u, 0x6E69616Du, 0x00000000u, 0x00000011u, 0x00000015u, 0x00030010u,
    0x00000004u, 0x00000007u, 0x00040047u, 0x0000000Du, 0x00000021u, 0x00000000u, 0x00040047u, 0x0000000Du,
    0x00000022u, 0x00000000u, 0x00040047u, 0x00000011u, 0x0000001Eu, 0x00000000u, 0x00040047u, 0x00000015u,
    0x0000001Eu, 0x00000000u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00030016u,
    0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u, 0x00000006u, 0x00000004u, 0x00090019u, 0x0000000Au,
    0x00000006u, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u, 0x0003001Bu,
    0x0000000Bu, 0x0000000Au, 0x00040020u, 0x0000000Cu, 0x00000000u, 0x0000000Bu, 0x0004003Bu, 0x0000000Cu,
    0x0000000Du, 0x00000000u, 0x00040017u, 0x0000000Fu, 0x00000006u, 0x00000002u, 0x00040020u, 0x00000010u,
    0x00000001u, 0x0000000Fu, 0x0004003Bu, 0x00000010u, 0x00000011u, 0x00000001u, 0x00040020u, 0x00000014u,
    0x00000003u, 0x00000007u, 0x0004003Bu, 0x00000014u, 0x00000015u, 0x00000003u, 0x0004002Bu, 0x00000006u,
    0x00000019u, 0x3F800000u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200F8u,
    0x00000005u, 0x0004003Du, 0x0000000Bu, 0x0000000Eu, 0x0000000Du, 0x0004003Du, 0x0000000Fu, 0x00000012u,
    0x00000011u, 0x00050057u, 0x00000007u, 0x00000013u, 0x0000000Eu, 0x00000012u, 0x00050051u, 0x00000006u,
    0x0000001Au, 0x00000013u, 0x00000000u, 0x00050051u, 0x00000006u, 0x0000001Bu, 0x00000013u, 0x00000001u,
    0x00050051u, 0x00000006u, 0x0000001Cu, 0x00000013u, 0x00000002u, 0x00070050u, 0x00000007u, 0x0000001Du,
    0x0000001Au, 0x0000001Bu, 0x0000001Cu, 0x00000019u, 0x0003003Eu, 0x00000015u, 0x0000001Du, 0x000100FDu,
    0x00010038u,
};

// Compute shader (vk3d_double.comp):
// #version 450
// layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;
// layout(std430, set = 0, binding = 0) buffer DataBuf {
//     uint data[64];
// } buf;
// void main() {
//     uint idx = gl_GlobalInvocationID.x;
//     if (idx < 64u) {
//         buf.data[idx] = buf.data[idx] * 2u;
//     }
// }
constexpr uint32_t kCompSpirv[] = {
    0x07230203u, 0x00010000u, 0x000D000Bu, 0x00000026u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000Bu,
    0x00000001u, 0x4C534C47u, 0x6474732Eu, 0x3035342Eu, 0x00000000u, 0x0003000Eu, 0x00000000u, 0x00000001u,
    0x0006000Fu, 0x00000005u, 0x00000004u, 0x6E69616Du, 0x00000000u, 0x0000000Bu, 0x00060010u, 0x00000004u,
    0x00000011u, 0x00000040u, 0x00000001u, 0x00000001u, 0x00040047u, 0x0000000Bu, 0x0000000Bu, 0x0000001Cu,
    0x00040047u, 0x00000016u, 0x00000006u, 0x00000004u, 0x00030047u, 0x00000017u, 0x00000003u, 0x00050048u,
    0x00000017u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00040047u, 0x00000019u, 0x00000021u, 0x00000000u,
    0x00040047u, 0x00000019u, 0x00000022u, 0x00000000u, 0x00040047u, 0x00000025u, 0x0000000Bu, 0x00000019u,
    0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00040015u, 0x00000006u, 0x00000020u,
    0x00000000u, 0x00040017u, 0x00000009u, 0x00000006u, 0x00000003u, 0x00040020u, 0x0000000Au, 0x00000001u,
    0x00000009u, 0x0004003Bu, 0x0000000Au, 0x0000000Bu, 0x00000001u, 0x0004002Bu, 0x00000006u, 0x0000000Cu,
    0x00000000u, 0x00040020u, 0x0000000Du, 0x00000001u, 0x00000006u, 0x0004002Bu, 0x00000006u, 0x00000011u,
    0x00000040u, 0x00020014u, 0x00000012u, 0x0004001Cu, 0x00000016u, 0x00000006u, 0x00000011u, 0x0003001Eu,
    0x00000017u, 0x00000016u, 0x00040020u, 0x00000018u, 0x00000002u, 0x00000017u, 0x0004003Bu, 0x00000018u,
    0x00000019u, 0x00000002u, 0x00040015u, 0x0000001Au, 0x00000020u, 0x00000001u, 0x0004002Bu, 0x0000001Au,
    0x0000001Bu, 0x00000000u, 0x00040020u, 0x0000001Eu, 0x00000002u, 0x00000006u, 0x0004002Bu, 0x00000006u,
    0x00000021u, 0x00000002u, 0x0004002Bu, 0x00000006u, 0x00000024u, 0x00000001u, 0x0006002Cu, 0x00000009u,
    0x00000025u, 0x00000011u, 0x00000024u, 0x00000024u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u,
    0x00000003u, 0x000200F8u, 0x00000005u, 0x00050041u, 0x0000000Du, 0x0000000Eu, 0x0000000Bu, 0x0000000Cu,
    0x0004003Du, 0x00000006u, 0x0000000Fu, 0x0000000Eu, 0x000500B0u, 0x00000012u, 0x00000013u, 0x0000000Fu,
    0x00000011u, 0x000300F7u, 0x00000015u, 0x00000000u, 0x000400FAu, 0x00000013u, 0x00000014u, 0x00000015u,
    0x000200F8u, 0x00000014u, 0x00060041u, 0x0000001Eu, 0x0000001Fu, 0x00000019u, 0x0000001Bu, 0x0000000Fu,
    0x0004003Du, 0x00000006u, 0x00000020u, 0x0000001Fu, 0x00050084u, 0x00000006u, 0x00000022u, 0x00000020u,
    0x00000021u, 0x0003003Eu, 0x0000001Fu, 0x00000022u, 0x000200F9u, 0x00000015u, 0x000200F8u, 0x00000015u,
    0x000100FDu, 0x00010038u,
};

struct DynApi {
    int (*log_print)(int, const char*, const char*, ...) = nullptr;
    int32_t (*ANativeWindow_getWidth)(ANativeWindow*) = nullptr;
    int32_t (*ANativeWindow_getHeight)(ANativeWindow*) = nullptr;

    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
    PFN_vkEnumerateInstanceVersion vkEnumerateInstanceVersion = nullptr;
    PFN_vkCreateInstance vkCreateInstance = nullptr;

    // Instance functions
    PFN_vkDestroyInstance vkDestroyInstance = nullptr;
    PFN_vkEnumeratePhysicalDevices vkEnumeratePhysicalDevices = nullptr;
    PFN_vkGetPhysicalDeviceProperties vkGetPhysicalDeviceProperties = nullptr;
    PFN_vkGetPhysicalDeviceFeatures vkGetPhysicalDeviceFeatures = nullptr;
    PFN_vkGetPhysicalDeviceFeatures2 vkGetPhysicalDeviceFeatures2 = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties vkGetPhysicalDeviceFormatProperties = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties vkGetPhysicalDeviceQueueFamilyProperties = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties vkGetPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkCreateDevice vkCreateDevice = nullptr;
    PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr = nullptr;
    PFN_vkCreateAndroidSurfaceKHR vkCreateAndroidSurfaceKHR = nullptr;
    PFN_vkDestroySurfaceKHR vkDestroySurfaceKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR vkGetPhysicalDeviceSurfaceSupportKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR vkGetPhysicalDeviceSurfaceCapabilitiesKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR vkGetPhysicalDeviceSurfaceFormatsKHR = nullptr;

    // Device functions
    PFN_vkDestroyDevice vkDestroyDevice = nullptr;
    PFN_vkGetDeviceQueue vkGetDeviceQueue = nullptr;
    PFN_vkDeviceWaitIdle vkDeviceWaitIdle = nullptr;
    PFN_vkQueueWaitIdle vkQueueWaitIdle = nullptr;
    PFN_vkQueueSubmit vkQueueSubmit = nullptr;
    PFN_vkCreateSwapchainKHR vkCreateSwapchainKHR = nullptr;
    PFN_vkDestroySwapchainKHR vkDestroySwapchainKHR = nullptr;
    PFN_vkGetSwapchainImagesKHR vkGetSwapchainImagesKHR = nullptr;
    PFN_vkAcquireNextImageKHR vkAcquireNextImageKHR = nullptr;
    PFN_vkQueuePresentKHR vkQueuePresentKHR = nullptr;
    PFN_vkCreateBuffer vkCreateBuffer = nullptr;
    PFN_vkDestroyBuffer vkDestroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements vkGetBufferMemoryRequirements = nullptr;
    PFN_vkBindBufferMemory vkBindBufferMemory = nullptr;
    PFN_vkCreateImage vkCreateImage = nullptr;
    PFN_vkDestroyImage vkDestroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements vkGetImageMemoryRequirements = nullptr;
    PFN_vkBindImageMemory vkBindImageMemory = nullptr;
    PFN_vkCreateImageView vkCreateImageView = nullptr;
    PFN_vkDestroyImageView vkDestroyImageView = nullptr;
    PFN_vkCreateSampler vkCreateSampler = nullptr;
    PFN_vkDestroySampler vkDestroySampler = nullptr;
    PFN_vkAllocateMemory vkAllocateMemory = nullptr;
    PFN_vkFreeMemory vkFreeMemory = nullptr;
    PFN_vkMapMemory vkMapMemory = nullptr;
    PFN_vkUnmapMemory vkUnmapMemory = nullptr;
    PFN_vkInvalidateMappedMemoryRanges vkInvalidateMappedMemoryRanges = nullptr;
    PFN_vkCreateShaderModule vkCreateShaderModule = nullptr;
    PFN_vkDestroyShaderModule vkDestroyShaderModule = nullptr;
    PFN_vkCreateDescriptorSetLayout vkCreateDescriptorSetLayout = nullptr;
    PFN_vkDestroyDescriptorSetLayout vkDestroyDescriptorSetLayout = nullptr;
    PFN_vkCreatePipelineLayout vkCreatePipelineLayout = nullptr;
    PFN_vkDestroyPipelineLayout vkDestroyPipelineLayout = nullptr;
    PFN_vkCreateDescriptorPool vkCreateDescriptorPool = nullptr;
    PFN_vkDestroyDescriptorPool vkDestroyDescriptorPool = nullptr;
    PFN_vkAllocateDescriptorSets vkAllocateDescriptorSets = nullptr;
    PFN_vkUpdateDescriptorSets vkUpdateDescriptorSets = nullptr;
    PFN_vkCreateRenderPass vkCreateRenderPass = nullptr;
    PFN_vkDestroyRenderPass vkDestroyRenderPass = nullptr;
    PFN_vkCreateFramebuffer vkCreateFramebuffer = nullptr;
    PFN_vkDestroyFramebuffer vkDestroyFramebuffer = nullptr;
    PFN_vkCreateGraphicsPipelines vkCreateGraphicsPipelines = nullptr;
    PFN_vkCreateComputePipelines vkCreateComputePipelines = nullptr;
    PFN_vkDestroyPipeline vkDestroyPipeline = nullptr;
    PFN_vkCreateCommandPool vkCreateCommandPool = nullptr;
    PFN_vkDestroyCommandPool vkDestroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers vkAllocateCommandBuffers = nullptr;
    PFN_vkFreeCommandBuffers vkFreeCommandBuffers = nullptr;
    PFN_vkBeginCommandBuffer vkBeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer vkEndCommandBuffer = nullptr;
    PFN_vkResetCommandBuffer vkResetCommandBuffer = nullptr;
    PFN_vkCreateFence vkCreateFence = nullptr;
    PFN_vkDestroyFence vkDestroyFence = nullptr;
    PFN_vkWaitForFences vkWaitForFences = nullptr;
    PFN_vkResetFences vkResetFences = nullptr;
    PFN_vkCreateSemaphore vkCreateSemaphore = nullptr;
    PFN_vkDestroySemaphore vkDestroySemaphore = nullptr;
    PFN_vkCmdBindPipeline vkCmdBindPipeline = nullptr;
    PFN_vkCmdBindDescriptorSets vkCmdBindDescriptorSets = nullptr;
    PFN_vkCmdBindVertexBuffers vkCmdBindVertexBuffers = nullptr;
    PFN_vkCmdSetViewport vkCmdSetViewport = nullptr;
    PFN_vkCmdSetScissor vkCmdSetScissor = nullptr;
    PFN_vkCmdDraw vkCmdDraw = nullptr;
    PFN_vkCmdDispatch vkCmdDispatch = nullptr;
    PFN_vkCmdCopyBufferToImage vkCmdCopyBufferToImage = nullptr;
    PFN_vkCmdPipelineBarrier vkCmdPipelineBarrier = nullptr;
    PFN_vkCmdBeginRenderPass vkCmdBeginRenderPass = nullptr;
    PFN_vkCmdEndRenderPass vkCmdEndRenderPass = nullptr;
    // Vulkan 1.3 optional
    PFN_vkCmdPipelineBarrier2 vkCmdPipelineBarrier2 = nullptr;
    PFN_vkCmdBeginRendering vkCmdBeginRendering = nullptr;
    PFN_vkCmdEndRendering vkCmdEndRendering = nullptr;

    template <typename T>
    static bool load_sym(void* lib, const char* sym, T& out) {
        void* p = dlsym(lib, sym);
        if (!p) {
            return false;
        }
        out = reinterpret_cast<T>(p);
        return true;
    }

    template <typename T>
    bool load_inst(VkInstance inst, const char* sym, T& out, bool required = true) {
        PFN_vkVoidFunction fn = vkGetInstanceProcAddr(inst, sym);
        out = reinterpret_cast<T>(fn);
        return (!required) || (out != nullptr);
    }

    template <typename T>
    bool load_dev(VkDevice dev, const char* sym, T& out, bool required = true) {
        PFN_vkVoidFunction fn = vkGetDeviceProcAddr(dev, sym);
        out = reinterpret_cast<T>(fn);
        return (!required) || (out != nullptr);
    }

    bool init_global() {
        void* h_log = dlopen("liblog.so", RTLD_NOW);
        void* h_vk = dlopen("libvulkan.so", RTLD_NOW);
        void* h_and = dlopen("libandroid.so", RTLD_NOW);
        if (!h_log || !h_vk) {
            return false;
        }
        bool ok = true;
        ok &= load_sym(h_log, "__android_log_print", log_print);
        ok &= load_sym(h_vk, "vkGetInstanceProcAddr", vkGetInstanceProcAddr);
        if (h_and) {
            (void)load_sym(h_and, "ANativeWindow_getWidth", ANativeWindow_getWidth);
            (void)load_sym(h_and, "ANativeWindow_getHeight", ANativeWindow_getHeight);
        }
        if (!ok) {
            return false;
        }
        (void)load_inst(VK_NULL_HANDLE, "vkEnumerateInstanceVersion", vkEnumerateInstanceVersion, false);
        ok &= load_inst(VK_NULL_HANDLE, "vkCreateInstance", vkCreateInstance, true);
        return ok;
    }

    bool init_instance(VkInstance inst) {
        bool ok = true;
        ok &= load_inst(inst, "vkDestroyInstance", vkDestroyInstance);
        ok &= load_inst(inst, "vkEnumeratePhysicalDevices", vkEnumeratePhysicalDevices);
        ok &= load_inst(inst, "vkGetPhysicalDeviceProperties", vkGetPhysicalDeviceProperties);
        ok &= load_inst(inst, "vkGetPhysicalDeviceFeatures", vkGetPhysicalDeviceFeatures);
        (void)load_inst(inst, "vkGetPhysicalDeviceFeatures2", vkGetPhysicalDeviceFeatures2, false);
        ok &= load_inst(inst, "vkGetPhysicalDeviceFormatProperties", vkGetPhysicalDeviceFormatProperties);
        ok &= load_inst(inst, "vkGetPhysicalDeviceQueueFamilyProperties", vkGetPhysicalDeviceQueueFamilyProperties);
        ok &= load_inst(inst, "vkGetPhysicalDeviceMemoryProperties", vkGetPhysicalDeviceMemoryProperties);
        ok &= load_inst(inst, "vkCreateDevice", vkCreateDevice);
        ok &= load_inst(inst, "vkGetDeviceProcAddr", vkGetDeviceProcAddr);
        ok &= load_inst(inst, "vkCreateAndroidSurfaceKHR", vkCreateAndroidSurfaceKHR);
        ok &= load_inst(inst, "vkDestroySurfaceKHR", vkDestroySurfaceKHR);
        ok &= load_inst(inst, "vkGetPhysicalDeviceSurfaceSupportKHR", vkGetPhysicalDeviceSurfaceSupportKHR);
        ok &= load_inst(inst, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR", vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
        ok &= load_inst(inst, "vkGetPhysicalDeviceSurfaceFormatsKHR", vkGetPhysicalDeviceSurfaceFormatsKHR);
        return ok;
    }

    bool init_device(VkDevice dev) {
        bool ok = true;
        ok &= load_dev(dev, "vkDestroyDevice", vkDestroyDevice);
        ok &= load_dev(dev, "vkGetDeviceQueue", vkGetDeviceQueue);
        ok &= load_dev(dev, "vkDeviceWaitIdle", vkDeviceWaitIdle);
        ok &= load_dev(dev, "vkQueueWaitIdle", vkQueueWaitIdle);
        ok &= load_dev(dev, "vkQueueSubmit", vkQueueSubmit);
        ok &= load_dev(dev, "vkCreateSwapchainKHR", vkCreateSwapchainKHR);
        ok &= load_dev(dev, "vkDestroySwapchainKHR", vkDestroySwapchainKHR);
        ok &= load_dev(dev, "vkGetSwapchainImagesKHR", vkGetSwapchainImagesKHR);
        ok &= load_dev(dev, "vkAcquireNextImageKHR", vkAcquireNextImageKHR);
        ok &= load_dev(dev, "vkQueuePresentKHR", vkQueuePresentKHR);
        ok &= load_dev(dev, "vkCreateBuffer", vkCreateBuffer);
        ok &= load_dev(dev, "vkDestroyBuffer", vkDestroyBuffer);
        ok &= load_dev(dev, "vkGetBufferMemoryRequirements", vkGetBufferMemoryRequirements);
        ok &= load_dev(dev, "vkBindBufferMemory", vkBindBufferMemory);
        ok &= load_dev(dev, "vkCreateImage", vkCreateImage);
        ok &= load_dev(dev, "vkDestroyImage", vkDestroyImage);
        ok &= load_dev(dev, "vkGetImageMemoryRequirements", vkGetImageMemoryRequirements);
        ok &= load_dev(dev, "vkBindImageMemory", vkBindImageMemory);
        ok &= load_dev(dev, "vkCreateImageView", vkCreateImageView);
        ok &= load_dev(dev, "vkDestroyImageView", vkDestroyImageView);
        ok &= load_dev(dev, "vkCreateSampler", vkCreateSampler);
        ok &= load_dev(dev, "vkDestroySampler", vkDestroySampler);
        ok &= load_dev(dev, "vkAllocateMemory", vkAllocateMemory);
        ok &= load_dev(dev, "vkFreeMemory", vkFreeMemory);
        ok &= load_dev(dev, "vkMapMemory", vkMapMemory);
        ok &= load_dev(dev, "vkUnmapMemory", vkUnmapMemory);
        ok &= load_dev(dev, "vkInvalidateMappedMemoryRanges", vkInvalidateMappedMemoryRanges);
        ok &= load_dev(dev, "vkCreateShaderModule", vkCreateShaderModule);
        ok &= load_dev(dev, "vkDestroyShaderModule", vkDestroyShaderModule);
        ok &= load_dev(dev, "vkCreateDescriptorSetLayout", vkCreateDescriptorSetLayout);
        ok &= load_dev(dev, "vkDestroyDescriptorSetLayout", vkDestroyDescriptorSetLayout);
        ok &= load_dev(dev, "vkCreatePipelineLayout", vkCreatePipelineLayout);
        ok &= load_dev(dev, "vkDestroyPipelineLayout", vkDestroyPipelineLayout);
        ok &= load_dev(dev, "vkCreateDescriptorPool", vkCreateDescriptorPool);
        ok &= load_dev(dev, "vkDestroyDescriptorPool", vkDestroyDescriptorPool);
        ok &= load_dev(dev, "vkAllocateDescriptorSets", vkAllocateDescriptorSets);
        ok &= load_dev(dev, "vkUpdateDescriptorSets", vkUpdateDescriptorSets);
        ok &= load_dev(dev, "vkCreateRenderPass", vkCreateRenderPass);
        ok &= load_dev(dev, "vkDestroyRenderPass", vkDestroyRenderPass);
        ok &= load_dev(dev, "vkCreateFramebuffer", vkCreateFramebuffer);
        ok &= load_dev(dev, "vkDestroyFramebuffer", vkDestroyFramebuffer);
        ok &= load_dev(dev, "vkCreateGraphicsPipelines", vkCreateGraphicsPipelines);
        ok &= load_dev(dev, "vkCreateComputePipelines", vkCreateComputePipelines);
        ok &= load_dev(dev, "vkDestroyPipeline", vkDestroyPipeline);
        ok &= load_dev(dev, "vkCreateCommandPool", vkCreateCommandPool);
        ok &= load_dev(dev, "vkDestroyCommandPool", vkDestroyCommandPool);
        ok &= load_dev(dev, "vkAllocateCommandBuffers", vkAllocateCommandBuffers);
        ok &= load_dev(dev, "vkFreeCommandBuffers", vkFreeCommandBuffers);
        ok &= load_dev(dev, "vkBeginCommandBuffer", vkBeginCommandBuffer);
        ok &= load_dev(dev, "vkEndCommandBuffer", vkEndCommandBuffer);
        ok &= load_dev(dev, "vkResetCommandBuffer", vkResetCommandBuffer);
        ok &= load_dev(dev, "vkCreateFence", vkCreateFence);
        ok &= load_dev(dev, "vkDestroyFence", vkDestroyFence);
        ok &= load_dev(dev, "vkWaitForFences", vkWaitForFences);
        ok &= load_dev(dev, "vkResetFences", vkResetFences);
        ok &= load_dev(dev, "vkCreateSemaphore", vkCreateSemaphore);
        ok &= load_dev(dev, "vkDestroySemaphore", vkDestroySemaphore);
        ok &= load_dev(dev, "vkCmdBindPipeline", vkCmdBindPipeline);
        ok &= load_dev(dev, "vkCmdBindDescriptorSets", vkCmdBindDescriptorSets);
        ok &= load_dev(dev, "vkCmdBindVertexBuffers", vkCmdBindVertexBuffers);
        ok &= load_dev(dev, "vkCmdSetViewport", vkCmdSetViewport);
        ok &= load_dev(dev, "vkCmdSetScissor", vkCmdSetScissor);
        ok &= load_dev(dev, "vkCmdDraw", vkCmdDraw);
        ok &= load_dev(dev, "vkCmdDispatch", vkCmdDispatch);
        ok &= load_dev(dev, "vkCmdCopyBufferToImage", vkCmdCopyBufferToImage);
        ok &= load_dev(dev, "vkCmdPipelineBarrier", vkCmdPipelineBarrier);
        ok &= load_dev(dev, "vkCmdBeginRenderPass", vkCmdBeginRenderPass);
        ok &= load_dev(dev, "vkCmdEndRenderPass", vkCmdEndRenderPass);

        (void)load_dev(dev, "vkCmdPipelineBarrier2", vkCmdPipelineBarrier2, false);
        if (vkCmdPipelineBarrier2 == nullptr) {
            (void)load_dev(dev, "vkCmdPipelineBarrier2KHR", vkCmdPipelineBarrier2, false);
        }
        (void)load_dev(dev, "vkCmdBeginRendering", vkCmdBeginRendering, false);
        if (vkCmdBeginRendering == nullptr) {
            (void)load_dev(dev, "vkCmdBeginRenderingKHR", vkCmdBeginRendering, false);
        }
        (void)load_dev(dev, "vkCmdEndRendering", vkCmdEndRendering, false);
        if (vkCmdEndRendering == nullptr) {
            (void)load_dev(dev, "vkCmdEndRenderingKHR", vkCmdEndRendering, false);
        }
        return ok;
    }
};

DynApi g_api{};

void log_msg(int prio, const char* fmt, ...) {
    if (!g_api.log_print) {
        return;
    }
    char buf[512]{};
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    g_api.log_print(prio, kTag, "%s", buf);
}

// Non-inlineable straight-line hot integer kernel (> 30 ARM64 ALU instructions so it exceeds
// Berberis's kDefaultGearUpMinInsns = 20 threshold) executed 4096 times so Berberis
// deterministically crosses kGearSwitchThreshold = 1000, compiles a real Gear-2
// kHeavyOptimized region, records it in qiv_pcache v2, and warm-promotes it on relaunch.
__attribute__((noinline)) uint32_t hotloop_step(uint32_t acc, uint32_t idx) {
    uint32_t a = acc ^ (idx + 0x9E37u);
    uint32_t b = acc + (idx ^ 0x85EBu);
    asm volatile("" : "+r"(a), "+r"(b));
#pragma clang loop unroll(full)
    for (uint32_t r = 0u; r < 6u; ++r) {
        a = (a ^ (b >> 5u)) + ((idx + r) << 2u) + 0x1357u;
        b = (b ^ (a << 3u)) + (a >> 7u) + 0x2468u;
        a = (a + b) ^ (idx >> 1u);
        b = (b - a) ^ (a >> 4u);
        asm volatile("" : "+r"(a), "+r"(b));
    }
    uint32_t v = a ^ b;
    asm volatile("" : "+r"(v));
    return v;
}

__attribute__((noinline)) uint32_t run_deterministic_hotloop() {
    volatile uint32_t count = kHotLoopIters;
    uint32_t acc = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        acc = hotloop_step(acc, i);
        asm volatile("" : "+r"(acc));
    }
    return acc;
}

std::array<uint8_t, 16> make_astc_void_extent_block(uint8_t r8, uint8_t g8, uint8_t b8, uint8_t a8) {
    std::array<uint8_t, 16> blk{};
    // Canonical 2D LDR void-extent header: bits [8:0] = 0x1FC, bit 9 = 0, bits [11:10] = 0b11.
    blk[0] = 0xFCu;
    blk[1] = 0xFDu;
    for (size_t i = 2u; i < 8u; ++i) {
        blk[i] = 0xFFu;
    }
    blk[8] = r8;
    blk[9] = r8;
    blk[10] = g8;
    blk[11] = g8;
    blk[12] = b8;
    blk[13] = b8;
    blk[14] = a8;
    blk[15] = a8;
    return blk;
}

uint32_t find_memory_type(
    const VkPhysicalDeviceMemoryProperties& mem_props,
    uint32_t type_filter,
    VkMemoryPropertyFlags required_flags) {
    for (uint32_t i = 0u; i < mem_props.memoryTypeCount; ++i) {
        if (((type_filter & (1u << i)) != 0u) &&
            ((mem_props.memoryTypes[i].propertyFlags & required_flags) == required_flags)) {
            return i;
        }
    }
    return UINT32_MAX;
}

struct Vertex3D {
    float x;
    float y;
    float z;
    float u;
    float v;
};

// Near quad (z = 0.25): left half samples cyan (u < 0.5), right half samples magenta (u >= 0.5).
// Far quad (z = 0.75): flipped UVs; completely rejected when depth testing (LESS) works properly.
constexpr Vertex3D kQuadVertices[12] = {
    // Near quad (z = 0.25)
    {-1.0f, -1.0f, 0.25f, 0.0f, 0.0f},
    { 1.0f, -1.0f, 0.25f, 1.0f, 0.0f},
    { 1.0f,  1.0f, 0.25f, 1.0f, 1.0f},
    {-1.0f, -1.0f, 0.25f, 0.0f, 0.0f},
    { 1.0f,  1.0f, 0.25f, 1.0f, 1.0f},
    {-1.0f,  1.0f, 0.25f, 0.0f, 1.0f},
    // Far quad (z = 0.75, inverted UV -> must be rejected by depth buffer)
    {-1.0f, -1.0f, 0.75f, 1.0f, 0.0f},
    { 1.0f, -1.0f, 0.75f, 0.0f, 0.0f},
    { 1.0f,  1.0f, 0.75f, 0.0f, 1.0f},
    {-1.0f, -1.0f, 0.75f, 1.0f, 0.0f},
    { 1.0f,  1.0f, 0.75f, 0.0f, 1.0f},
    {-1.0f,  1.0f, 0.75f, 1.0f, 1.0f},
};

struct AppState {
    ANativeWindow* window = nullptr;
    std::atomic<bool> running{false};
    std::thread render_thread;
};

void emit_image_barrier(
    VkCommandBuffer cmd,
    bool use_sync2,
    VkImage image,
    VkImageAspectFlags aspect,
    VkImageLayout old_layout,
    VkImageLayout new_layout,
    VkPipelineStageFlags2 src_stage2,
    VkAccessFlags2 src_access2,
    VkPipelineStageFlags2 dst_stage2,
    VkAccessFlags2 dst_access2,
    VkPipelineStageFlags src_stage1,
    VkAccessFlags src_access1,
    VkPipelineStageFlags dst_stage1,
    VkAccessFlags dst_access1) {
    if (use_sync2 && g_api.vkCmdPipelineBarrier2 != nullptr) {
        VkImageMemoryBarrier2 b2{};
        b2.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        b2.srcStageMask = src_stage2;
        b2.srcAccessMask = src_access2;
        b2.dstStageMask = dst_stage2;
        b2.dstAccessMask = dst_access2;
        b2.oldLayout = old_layout;
        b2.newLayout = new_layout;
        b2.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b2.image = image;
        b2.subresourceRange = {aspect, 0u, 1u, 0u, 1u};

        VkDependencyInfo dep{};
        dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dep.imageMemoryBarrierCount = 1u;
        dep.pImageMemoryBarriers = &b2;
        g_api.vkCmdPipelineBarrier2(cmd, &dep);
    } else {
        VkImageMemoryBarrier b1{};
        b1.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b1.srcAccessMask = src_access1;
        b1.dstAccessMask = dst_access1;
        b1.oldLayout = old_layout;
        b1.newLayout = new_layout;
        b1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b1.image = image;
        b1.subresourceRange = {aspect, 0u, 1u, 0u, 1u};
        g_api.vkCmdPipelineBarrier(
            cmd, src_stage1, dst_stage1, 0u, 0u, nullptr, 0u, nullptr, 1u, &b1);
    }
}

bool create_shader_module(VkDevice dev, const uint32_t* words, size_t byte_size, VkShaderModule& out) {
    VkShaderModuleCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = byte_size;
    ci.pCode = words;
    const VkResult res = g_api.vkCreateShaderModule(dev, &ci, nullptr, &out);
    if (res != VK_SUCCESS) {
        log_msg(ANDROID_LOG_ERROR, "vkCreateShaderModule failed: %d", static_cast<int>(res));
        return false;
    }
    return true;
}

bool create_buffer_with_memory(
    VkDevice dev,
    const VkPhysicalDeviceMemoryProperties& mem_props,
    VkDeviceSize size,
    VkBufferUsageFlags usage,
    VkMemoryPropertyFlags mem_flags,
    VkBuffer& out_buf,
    VkDeviceMemory& out_mem) {
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult res = g_api.vkCreateBuffer(dev, &bci, nullptr, &out_buf);
    if (res != VK_SUCCESS) {
        log_msg(ANDROID_LOG_ERROR, "vkCreateBuffer failed: %d", static_cast<int>(res));
        return false;
    }
    VkMemoryRequirements req{};
    g_api.vkGetBufferMemoryRequirements(dev, out_buf, &req);
    const uint32_t mem_type = find_memory_type(mem_props, req.memoryTypeBits, mem_flags);
    if (mem_type == UINT32_MAX) {
        log_msg(ANDROID_LOG_ERROR, "find_memory_type failed for buffer (bits=0x%x flags=0x%x)",
                req.memoryTypeBits, mem_flags);
        g_api.vkDestroyBuffer(dev, out_buf, nullptr);
        out_buf = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mem_type;
    res = g_api.vkAllocateMemory(dev, &mai, nullptr, &out_mem);
    if (res != VK_SUCCESS) {
        log_msg(ANDROID_LOG_ERROR, "vkAllocateMemory failed for buffer: %d", static_cast<int>(res));
        g_api.vkDestroyBuffer(dev, out_buf, nullptr);
        out_buf = VK_NULL_HANDLE;
        return false;
    }
    res = g_api.vkBindBufferMemory(dev, out_buf, out_mem, 0u);
    if (res != VK_SUCCESS) {
        log_msg(ANDROID_LOG_ERROR, "vkBindBufferMemory failed: %d", static_cast<int>(res));
        g_api.vkFreeMemory(dev, out_mem, nullptr);
        g_api.vkDestroyBuffer(dev, out_buf, nullptr);
        out_mem = VK_NULL_HANDLE;
        out_buf = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

bool run_compute_selftest(
    VkDevice dev,
    VkQueue queue,
    VkCommandPool cmd_pool,
    const VkPhysicalDeviceMemoryProperties& mem_props,
    bool use_sync2) {
    constexpr VkDeviceSize kBufBytes = kComputeElemCount * sizeof(uint32_t);
    VkBuffer ssbo = VK_NULL_HANDLE;
    VkDeviceMemory ssbo_mem = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkShaderModule cs_mod = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    VkDescriptorSet dset = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool ok = false;

    do {
        if (!create_buffer_with_memory(
                dev,
                mem_props,
                kBufBytes,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                ssbo,
                ssbo_mem)) {
            break;
        }
        void* mapped = nullptr;
        VkResult res = g_api.vkMapMemory(dev, ssbo_mem, 0u, VK_WHOLE_SIZE, 0u, &mapped);
        if (res != VK_SUCCESS || mapped == nullptr) {
            log_msg(ANDROID_LOG_ERROR, "compute vkMapMemory (write) failed: %d", static_cast<int>(res));
            break;
        }
        auto* words = static_cast<uint32_t*>(mapped);
        for (uint32_t i = 0u; i < kComputeElemCount; ++i) {
            words[i] = i + 1u;
        }
        g_api.vkUnmapMemory(dev, ssbo_mem);

        VkDescriptorSetLayoutBinding bind{};
        bind.binding = 0u;
        bind.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bind.descriptorCount = 1u;
        bind.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

        VkDescriptorSetLayoutCreateInfo dsl_ci{};
        dsl_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dsl_ci.bindingCount = 1u;
        dsl_ci.pBindings = &bind;
        res = g_api.vkCreateDescriptorSetLayout(dev, &dsl_ci, nullptr, &dsl);
        if (res != VK_SUCCESS) {
            log_msg(ANDROID_LOG_ERROR, "compute vkCreateDescriptorSetLayout failed: %d", static_cast<int>(res));
            break;
        }

        VkPipelineLayoutCreateInfo pl_ci{};
        pl_ci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pl_ci.setLayoutCount = 1u;
        pl_ci.pSetLayouts = &dsl;
        res = g_api.vkCreatePipelineLayout(dev, &pl_ci, nullptr, &pl);
        if (res != VK_SUCCESS) {
            log_msg(ANDROID_LOG_ERROR, "compute vkCreatePipelineLayout failed: %d", static_cast<int>(res));
            break;
        }

        if (!create_shader_module(dev, kCompSpirv, sizeof(kCompSpirv), cs_mod)) {
            break;
        }

        VkComputePipelineCreateInfo cp_ci{};
        cp_ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cp_ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cp_ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cp_ci.stage.module = cs_mod;
        cp_ci.stage.pName = "main";
        cp_ci.layout = pl;
        cp_ci.basePipelineHandle = VK_NULL_HANDLE;
        cp_ci.basePipelineIndex = -1;
        res = g_api.vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1u, &cp_ci, nullptr, &pipe);
        if (res != VK_SUCCESS) {
            log_msg(ANDROID_LOG_ERROR, "vkCreateComputePipelines failed: %d", static_cast<int>(res));
            break;
        }

        VkDescriptorPoolSize psz{};
        psz.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        psz.descriptorCount = 1u;
        VkDescriptorPoolCreateInfo dp_ci{};
        dp_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dp_ci.maxSets = 1u;
        dp_ci.poolSizeCount = 1u;
        dp_ci.pPoolSizes = &psz;
        res = g_api.vkCreateDescriptorPool(dev, &dp_ci, nullptr, &dpool);
        if (res != VK_SUCCESS) {
            log_msg(ANDROID_LOG_ERROR, "compute vkCreateDescriptorPool failed: %d", static_cast<int>(res));
            break;
        }

        VkDescriptorSetAllocateInfo ds_ai{};
        ds_ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ds_ai.descriptorPool = dpool;
        ds_ai.descriptorSetCount = 1u;
        ds_ai.pSetLayouts = &dsl;
        res = g_api.vkAllocateDescriptorSets(dev, &ds_ai, &dset);
        if (res != VK_SUCCESS) {
            log_msg(ANDROID_LOG_ERROR, "compute vkAllocateDescriptorSets failed: %d", static_cast<int>(res));
            break;
        }

        VkDescriptorBufferInfo dbi{};
        dbi.buffer = ssbo;
        dbi.offset = 0u;
        dbi.range = kBufBytes;
        VkWriteDescriptorSet wds{};
        wds.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wds.dstSet = dset;
        wds.dstBinding = 0u;
        wds.descriptorCount = 1u;
        wds.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        wds.pBufferInfo = &dbi;
        g_api.vkUpdateDescriptorSets(dev, 1u, &wds, 0u, nullptr);

        VkCommandBufferAllocateInfo cb_ai{};
        cb_ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cb_ai.commandPool = cmd_pool;
        cb_ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cb_ai.commandBufferCount = 1u;
        res = g_api.vkAllocateCommandBuffers(dev, &cb_ai, &cmd);
        if (res != VK_SUCCESS) {
            log_msg(ANDROID_LOG_ERROR, "compute vkAllocateCommandBuffers failed: %d", static_cast<int>(res));
            break;
        }

        VkFenceCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        res = g_api.vkCreateFence(dev, &fci, nullptr, &fence);
        if (res != VK_SUCCESS) {
            log_msg(ANDROID_LOG_ERROR, "compute vkCreateFence failed: %d", static_cast<int>(res));
            break;
        }

        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        res = g_api.vkBeginCommandBuffer(cmd, &bi);
        if (res != VK_SUCCESS) {
            log_msg(ANDROID_LOG_ERROR, "compute vkBeginCommandBuffer failed: %d", static_cast<int>(res));
            break;
        }

        g_api.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        g_api.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0u, 1u, &dset, 0u, nullptr);
        g_api.vkCmdDispatch(cmd, 1u, 1u, 1u);

        if (use_sync2 && g_api.vkCmdPipelineBarrier2 != nullptr) {
            VkMemoryBarrier2 mb2{};
            mb2.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
            mb2.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            mb2.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
            mb2.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
            mb2.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
            VkDependencyInfo dep{};
            dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            dep.memoryBarrierCount = 1u;
            dep.pMemoryBarriers = &mb2;
            g_api.vkCmdPipelineBarrier2(cmd, &dep);
        } else {
            VkMemoryBarrier mb1{};
            mb1.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
            mb1.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            mb1.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            g_api.vkCmdPipelineBarrier(
                cmd,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_PIPELINE_STAGE_HOST_BIT,
                0u,
                1u,
                &mb1,
                0u,
                nullptr,
                0u,
                nullptr);
        }

        res = g_api.vkEndCommandBuffer(cmd);
        if (res != VK_SUCCESS) {
            log_msg(ANDROID_LOG_ERROR, "compute vkEndCommandBuffer failed: %d", static_cast<int>(res));
            break;
        }

        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1u;
        si.pCommandBuffers = &cmd;
        res = g_api.vkQueueSubmit(queue, 1u, &si, fence);
        if (res != VK_SUCCESS) {
            log_msg(ANDROID_LOG_ERROR, "compute vkQueueSubmit failed: %d", static_cast<int>(res));
            break;
        }

        res = g_api.vkWaitForFences(dev, 1u, &fence, VK_TRUE, 5000000000ULL);
        if (res != VK_SUCCESS) {
            log_msg(ANDROID_LOG_ERROR, "compute vkWaitForFences failed: %d", static_cast<int>(res));
            break;
        }
        (void)g_api.vkQueueWaitIdle(queue);

        mapped = nullptr;
        res = g_api.vkMapMemory(dev, ssbo_mem, 0u, VK_WHOLE_SIZE, 0u, &mapped);
        if (res != VK_SUCCESS || mapped == nullptr) {
            log_msg(ANDROID_LOG_ERROR, "compute vkMapMemory (read) failed: %d", static_cast<int>(res));
            break;
        }
        VkMappedMemoryRange inv{};
        inv.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        inv.memory = ssbo_mem;
        inv.offset = 0u;
        inv.size = VK_WHOLE_SIZE;
        (void)g_api.vkInvalidateMappedMemoryRanges(dev, 1u, &inv);

        const auto* out_words = static_cast<const uint32_t*>(mapped);
        uint32_t sum = 0u;
        bool elem_ok = true;
        for (uint32_t i = 0u; i < kComputeElemCount; ++i) {
            const uint32_t expected = 2u * (i + 1u);
            if (out_words[i] != expected) {
                log_msg(ANDROID_LOG_ERROR, "compute mismatch at [%u]: got=%u expected=%u",
                        i, out_words[i], expected);
                elem_ok = false;
                break;
            }
            sum += out_words[i];
        }
        g_api.vkUnmapMemory(dev, ssbo_mem);

        if (elem_ok && sum == kExpectedComputeSum) {
            log_msg(ANDROID_LOG_INFO, "QIV_VK3D_COMPUTE_OK sum=%u", sum);
            ok = true;
        } else {
            log_msg(ANDROID_LOG_ERROR, "QIV_VK3D_COMPUTE_FAIL sum=%u expected=%u",
                    sum, kExpectedComputeSum);
        }
    } while (false);

    if (fence != VK_NULL_HANDLE) g_api.vkDestroyFence(dev, fence, nullptr);
    if (cmd != VK_NULL_HANDLE) g_api.vkFreeCommandBuffers(dev, cmd_pool, 1u, &cmd);
    if (dpool != VK_NULL_HANDLE) g_api.vkDestroyDescriptorPool(dev, dpool, nullptr);
    if (pipe != VK_NULL_HANDLE) g_api.vkDestroyPipeline(dev, pipe, nullptr);
    if (cs_mod != VK_NULL_HANDLE) g_api.vkDestroyShaderModule(dev, cs_mod, nullptr);
    if (pl != VK_NULL_HANDLE) g_api.vkDestroyPipelineLayout(dev, pl, nullptr);
    if (dsl != VK_NULL_HANDLE) g_api.vkDestroyDescriptorSetLayout(dev, dsl, nullptr);
    if (ssbo != VK_NULL_HANDLE) g_api.vkDestroyBuffer(dev, ssbo, nullptr);
    if (ssbo_mem != VK_NULL_HANDLE) g_api.vkFreeMemory(dev, ssbo_mem, nullptr);
    return ok;
}

bool upload_split_texture(
    VkDevice dev,
    VkQueue queue,
    VkCommandPool cmd_pool,
    const VkPhysicalDeviceMemoryProperties& mem_props,
    bool use_astc,
    bool use_sync2,
    VkImage& out_img,
    VkDeviceMemory& out_mem,
    VkImageView& out_view,
    VkSampler& out_sampler) {
    const VkFormat tex_fmt = use_astc ? VK_FORMAT_ASTC_4x4_UNORM_BLOCK : VK_FORMAT_R8G8B8A8_UNORM;
    std::vector<uint8_t> tex_bytes;
    if (use_astc) {
        constexpr uint32_t kBlocksX = kTexSize / 4u;
        constexpr uint32_t kBlocksY = kTexSize / 4u;
        tex_bytes.resize(static_cast<size_t>(kBlocksX) * kBlocksY * 16u);
        const auto cyan_blk = make_astc_void_extent_block(0u, 255u, 255u, 255u);
        const auto magenta_blk = make_astc_void_extent_block(255u, 0u, 255u, 255u);
        for (uint32_t by = 0u; by < kBlocksY; ++by) {
            for (uint32_t bx = 0u; bx < kBlocksX; ++bx) {
                const auto& src = (bx < (kBlocksX / 2u)) ? cyan_blk : magenta_blk;
                std::memcpy(
                    tex_bytes.data() + static_cast<size_t>(by * kBlocksX + bx) * 16u,
                    src.data(),
                    16u);
            }
        }
    } else {
        tex_bytes.resize(static_cast<size_t>(kTexSize) * kTexSize * 4u);
        for (uint32_t y = 0u; y < kTexSize; ++y) {
            for (uint32_t x = 0u; x < kTexSize; ++x) {
                uint8_t* p = tex_bytes.data() + static_cast<size_t>(y * kTexSize + x) * 4u;
                if (x < (kTexSize / 2u)) {
                    p[0] = 0u; p[1] = 255u; p[2] = 255u; p[3] = 255u;
                } else {
                    p[0] = 255u; p[1] = 0u; p[2] = 255u; p[3] = 255u;
                }
            }
        }
    }

    VkBuffer stg_buf = VK_NULL_HANDLE;
    VkDeviceMemory stg_mem = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool ok = false;

    do {
        if (!create_buffer_with_memory(
                dev,
                mem_props,
                tex_bytes.size(),
                VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                stg_buf,
                stg_mem)) {
            break;
        }
        void* mapped = nullptr;
        VkResult res = g_api.vkMapMemory(dev, stg_mem, 0u, VK_WHOLE_SIZE, 0u, &mapped);
        if (res != VK_SUCCESS || mapped == nullptr) {
            log_msg(ANDROID_LOG_ERROR, "texture staging vkMapMemory failed: %d", static_cast<int>(res));
            break;
        }
        std::memcpy(mapped, tex_bytes.data(), tex_bytes.size());
        g_api.vkUnmapMemory(dev, stg_mem);

        VkImageCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = tex_fmt;
        ici.extent = {kTexSize, kTexSize, 1u};
        ici.mipLevels = 1u;
        ici.arrayLayers = 1u;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        res = g_api.vkCreateImage(dev, &ici, nullptr, &out_img);
        if (res != VK_SUCCESS) {
            log_msg(ANDROID_LOG_ERROR, "texture vkCreateImage(fmt=%d) failed: %d",
                    static_cast<int>(tex_fmt), static_cast<int>(res));
            break;
        }

        VkMemoryRequirements ireq{};
        g_api.vkGetImageMemoryRequirements(dev, out_img, &ireq);
        uint32_t mem_type = find_memory_type(mem_props, ireq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mem_type == UINT32_MAX) {
            mem_type = find_memory_type(mem_props, ireq.memoryTypeBits, 0u);
        }
        if (mem_type == UINT32_MAX) {
            log_msg(ANDROID_LOG_ERROR, "texture find_memory_type failed");
            break;
        }
        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = ireq.size;
        mai.memoryTypeIndex = mem_type;
        res = g_api.vkAllocateMemory(dev, &mai, nullptr, &out_mem);
        if (res != VK_SUCCESS) {
            log_msg(ANDROID_LOG_ERROR, "texture vkAllocateMemory failed: %d", static_cast<int>(res));
            break;
        }
        res = g_api.vkBindImageMemory(dev, out_img, out_mem, 0u);
        if (res != VK_SUCCESS) {
            log_msg(ANDROID_LOG_ERROR, "texture vkBindImageMemory failed: %d", static_cast<int>(res));
            break;
        }

        VkCommandBufferAllocateInfo cb_ai{};
        cb_ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cb_ai.commandPool = cmd_pool;
        cb_ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cb_ai.commandBufferCount = 1u;
        res = g_api.vkAllocateCommandBuffers(dev, &cb_ai, &cmd);
        if (res != VK_SUCCESS) {
            break;
        }
        VkFenceCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        res = g_api.vkCreateFence(dev, &fci, nullptr, &fence);
        if (res != VK_SUCCESS) {
            break;
        }

        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (g_api.vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) {
            break;
        }

        emit_image_barrier(
            cmd, use_sync2, out_img, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0u,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0u,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

        VkBufferImageCopy region{};
        region.bufferOffset = 0u;
        region.bufferRowLength = 0u;
        region.bufferImageHeight = 0u;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        region.imageOffset = {0, 0, 0};
        region.imageExtent = {kTexSize, kTexSize, 1u};
        g_api.vkCmdCopyBufferToImage(
            cmd, stg_buf, out_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &region);

        emit_image_barrier(
            cmd, use_sync2, out_img, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);

        if (g_api.vkEndCommandBuffer(cmd) != VK_SUCCESS) {
            break;
        }

        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1u;
        si.pCommandBuffers = &cmd;
        res = g_api.vkQueueSubmit(queue, 1u, &si, fence);
        if (res != VK_SUCCESS) {
            log_msg(ANDROID_LOG_ERROR, "texture upload vkQueueSubmit failed: %d", static_cast<int>(res));
            break;
        }
        res = g_api.vkWaitForFences(dev, 1u, &fence, VK_TRUE, 5000000000ULL);
        if (res != VK_SUCCESS) {
            log_msg(ANDROID_LOG_ERROR, "texture upload vkWaitForFences failed: %d", static_cast<int>(res));
            break;
        }

        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = out_img;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = tex_fmt;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        res = g_api.vkCreateImageView(dev, &ivci, nullptr, &out_view);
        if (res != VK_SUCCESS) {
            log_msg(ANDROID_LOG_ERROR, "texture vkCreateImageView failed: %d", static_cast<int>(res));
            break;
        }

        VkSamplerCreateInfo sci{};
        sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        sci.magFilter = VK_FILTER_NEAREST;
        sci.minFilter = VK_FILTER_NEAREST;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.anisotropyEnable = VK_FALSE;
        sci.maxAnisotropy = 1.0f;
        sci.maxLod = 1.0f;
        res = g_api.vkCreateSampler(dev, &sci, nullptr, &out_sampler);
        if (res != VK_SUCCESS) {
            log_msg(ANDROID_LOG_ERROR, "texture vkCreateSampler failed: %d", static_cast<int>(res));
            break;
        }
        ok = true;
    } while (false);

    if (fence != VK_NULL_HANDLE) g_api.vkDestroyFence(dev, fence, nullptr);
    if (cmd != VK_NULL_HANDLE) g_api.vkFreeCommandBuffers(dev, cmd_pool, 1u, &cmd);
    if (stg_buf != VK_NULL_HANDLE) g_api.vkDestroyBuffer(dev, stg_buf, nullptr);
    if (stg_mem != VK_NULL_HANDLE) g_api.vkFreeMemory(dev, stg_mem, nullptr);
    return ok;
}

void render_loop(AppState* st) {
    // 1. Run deterministic hot loop to cross Berberis Gear-2 threshold (> 1000) and record/promote PCs.
    const uint32_t hot_sum = run_deterministic_hotloop();
    if (hot_sum == kExpectedHotLoopSum) {
        log_msg(ANDROID_LOG_INFO, "QIV_VK3D_HOTLOOP_OK sum=%u", hot_sum);
    } else {
        log_msg(ANDROID_LOG_ERROR, "QIV_VK3D_HOTLOOP_FAIL sum=%u expected=%u",
                hot_sum, kExpectedHotLoopSum);
    }

    // 2. Create VkInstance (pure Vulkan, zero EGL/GLES).
    uint32_t inst_ver = VK_API_VERSION_1_0;
    if (g_api.vkEnumerateInstanceVersion != nullptr) {
        (void)g_api.vkEnumerateInstanceVersion(&inst_ver);
    }
    const uint32_t req_api_ver =
        (inst_ver >= VK_API_VERSION_1_3) ? VK_API_VERSION_1_3 : inst_ver;

    VkApplicationInfo app_info{};
    app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app_info.pApplicationName = "QivVk3DTestApk";
    app_info.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    app_info.pEngineName = "QivVk3D";
    app_info.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    app_info.apiVersion = req_api_ver;

    const char* inst_exts[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_KHR_ANDROID_SURFACE_EXTENSION_NAME,
    };

    VkInstanceCreateInfo inst_ci{};
    inst_ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    inst_ci.pApplicationInfo = &app_info;
    inst_ci.enabledExtensionCount = 2u;
    inst_ci.ppEnabledExtensionNames = inst_exts;

    VkInstance inst = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkImage depth_img = VK_NULL_HANDLE;
    VkDeviceMemory depth_mem = VK_NULL_HANDLE;
    VkImageView depth_view = VK_NULL_HANDLE;
    VkImage tex_img = VK_NULL_HANDLE;
    VkDeviceMemory tex_mem = VK_NULL_HANDLE;
    VkImageView tex_view = VK_NULL_HANDLE;
    VkSampler tex_sampler = VK_NULL_HANDLE;
    VkBuffer vbo = VK_NULL_HANDLE;
    VkDeviceMemory vbo_mem = VK_NULL_HANDLE;
    VkDescriptorSetLayout gfx_dsl = VK_NULL_HANDLE;
    VkPipelineLayout gfx_pl = VK_NULL_HANDLE;
    VkDescriptorPool gfx_dpool = VK_NULL_HANDLE;
    VkDescriptorSet gfx_dset = VK_NULL_HANDLE;
    VkShaderModule vs_mod = VK_NULL_HANDLE;
    VkShaderModule fs_mod = VK_NULL_HANDLE;
    VkRenderPass render_pass = VK_NULL_HANDLE;
    VkPipeline gfx_pipe = VK_NULL_HANDLE;
    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    std::vector<VkImage> sc_images;
    std::vector<VkImageView> sc_views;
    std::vector<VkFramebuffer> framebuffers;
    std::vector<VkSemaphore> render_done_sems;
    VkCommandBuffer frame_cmd = VK_NULL_HANDLE;
    VkSemaphore img_avail_sem = VK_NULL_HANDLE;
    VkFence in_flight_fence = VK_NULL_HANDLE;

    do {
        VkResult res = g_api.vkCreateInstance(&inst_ci, nullptr, &inst);
        if (res != VK_SUCCESS || inst == VK_NULL_HANDLE) {
            log_msg(ANDROID_LOG_ERROR, "vkCreateInstance failed: %d", static_cast<int>(res));
            break;
        }
        if (!g_api.init_instance(inst)) {
            log_msg(ANDROID_LOG_ERROR, "Failed to resolve Vulkan instance entrypoints");
            break;
        }

        VkAndroidSurfaceCreateInfoKHR surf_ci{};
        surf_ci.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
        surf_ci.window = st->window;
        res = g_api.vkCreateAndroidSurfaceKHR(inst, &surf_ci, nullptr, &surface);
        if (res != VK_SUCCESS || surface == VK_NULL_HANDLE) {
            log_msg(ANDROID_LOG_ERROR, "vkCreateAndroidSurfaceKHR failed: %d", static_cast<int>(res));
            break;
        }

        uint32_t pd_count = 0u;
        res = g_api.vkEnumeratePhysicalDevices(inst, &pd_count, nullptr);
        if (res != VK_SUCCESS || pd_count == 0u) {
            log_msg(ANDROID_LOG_ERROR, "vkEnumeratePhysicalDevices failed: %d count=%u",
                    static_cast<int>(res), pd_count);
            break;
        }
        std::vector<VkPhysicalDevice> pds(pd_count);
        res = g_api.vkEnumeratePhysicalDevices(inst, &pd_count, pds.data());
        if (res != VK_SUCCESS || pds.empty()) {
            break;
        }
        VkPhysicalDevice pd = pds[0];

        VkPhysicalDeviceProperties pd_props{};
        VkPhysicalDeviceFeatures pd_feats{};
        VkPhysicalDeviceMemoryProperties mem_props{};
        g_api.vkGetPhysicalDeviceProperties(pd, &pd_props);
        g_api.vkGetPhysicalDeviceFeatures(pd, &pd_feats);
        g_api.vkGetPhysicalDeviceMemoryProperties(pd, &mem_props);

        const uint32_t api_maj = VK_API_VERSION_MAJOR(pd_props.apiVersion);
        const uint32_t api_min = VK_API_VERSION_MINOR(pd_props.apiVersion);
        bool has_dyn_render = false;
        bool has_sync2 = false;
        if (pd_props.apiVersion >= VK_API_VERSION_1_3 && g_api.vkGetPhysicalDeviceFeatures2 != nullptr) {
            VkPhysicalDeviceVulkan13Features vk13{};
            vk13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
            VkPhysicalDeviceFeatures2 f2{};
            f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            f2.pNext = &vk13;
            g_api.vkGetPhysicalDeviceFeatures2(pd, &f2);
            has_dyn_render = (vk13.dynamicRendering == VK_TRUE);
            has_sync2 = (vk13.synchronization2 == VK_TRUE);
        }

        const bool has_etc2 = (pd_feats.textureCompressionETC2 == VK_TRUE);
        const bool has_astc = (pd_feats.textureCompressionASTC_LDR == VK_TRUE);
        log_msg(
            ANDROID_LOG_INFO,
            "QIV_VK3D_CAPS api=%u.%u dyn_render=%u sync2=%u etc2=%u astc=%u",
            api_maj,
            api_min,
            has_dyn_render ? 1u : 0u,
            has_sync2 ? 1u : 0u,
            has_etc2 ? 1u : 0u,
            has_astc ? 1u : 0u);

        uint32_t qf_count = 0u;
        g_api.vkGetPhysicalDeviceQueueFamilyProperties(pd, &qf_count, nullptr);
        std::vector<VkQueueFamilyProperties> qfs(qf_count);
        g_api.vkGetPhysicalDeviceQueueFamilyProperties(pd, &qf_count, qfs.data());
        uint32_t queue_family = UINT32_MAX;
        for (uint32_t i = 0u; i < qf_count; ++i) {
            VkBool32 present_ok = VK_FALSE;
            (void)g_api.vkGetPhysicalDeviceSurfaceSupportKHR(pd, i, surface, &present_ok);
            const VkQueueFlags want = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
            if (((qfs[i].queueFlags & want) == want) && present_ok == VK_TRUE) {
                queue_family = i;
                break;
            }
        }
        if (queue_family == UINT32_MAX) {
            queue_family = 0u;
        }

        const float queue_prio = 1.0f;
        VkDeviceQueueCreateInfo qci{};
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = queue_family;
        qci.queueCount = 1u;
        qci.pQueuePriorities = &queue_prio;

        const char* dev_exts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
        VkPhysicalDeviceFeatures enable_vk10{};
        enable_vk10.textureCompressionASTC_LDR = has_astc ? VK_TRUE : VK_FALSE;
        enable_vk10.textureCompressionETC2 = has_etc2 ? VK_TRUE : VK_FALSE;

        VkPhysicalDeviceVulkan13Features enable_vk13{};
        enable_vk13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        enable_vk13.dynamicRendering = has_dyn_render ? VK_TRUE : VK_FALSE;
        enable_vk13.synchronization2 = has_sync2 ? VK_TRUE : VK_FALSE;

        VkDeviceCreateInfo dci{};
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.pNext = (pd_props.apiVersion >= VK_API_VERSION_1_3) ? &enable_vk13 : nullptr;
        dci.queueCreateInfoCount = 1u;
        dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = 1u;
        dci.ppEnabledExtensionNames = dev_exts;
        dci.pEnabledFeatures = &enable_vk10;

        res = g_api.vkCreateDevice(pd, &dci, nullptr, &dev);
        if (res != VK_SUCCESS || dev == VK_NULL_HANDLE) {
            log_msg(ANDROID_LOG_ERROR, "vkCreateDevice failed: %d", static_cast<int>(res));
            break;
        }
        if (!g_api.init_device(dev)) {
            log_msg(ANDROID_LOG_ERROR, "Failed to resolve Vulkan device entrypoints");
            break;
        }

        const bool use_dyn_render =
            (pd_props.apiVersion >= VK_API_VERSION_1_3) && has_dyn_render &&
            (g_api.vkCmdBeginRendering != nullptr) && (g_api.vkCmdEndRendering != nullptr);
        const bool use_sync2 =
            (pd_props.apiVersion >= VK_API_VERSION_1_3) && has_sync2 &&
            (g_api.vkCmdPipelineBarrier2 != nullptr);

        VkQueue queue = VK_NULL_HANDLE;
        g_api.vkGetDeviceQueue(dev, queue_family, 0u, &queue);

        VkCommandPoolCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpci.queueFamilyIndex = queue_family;
        res = g_api.vkCreateCommandPool(dev, &cpci, nullptr, &cmd_pool);
        if (res != VK_SUCCESS) {
            log_msg(ANDROID_LOG_ERROR, "vkCreateCommandPool failed: %d", static_cast<int>(res));
            break;
        }

        // 3. Run Vulkan Compute SSBO doubling self-test & readback verification.
        if (!run_compute_selftest(dev, queue, cmd_pool, mem_props, use_sync2)) {
            break;
        }

        // 4. Upload ASTC 4x4 UNORM cyan/magenta split texture via vkCmdCopyBufferToImage.
        if (!upload_split_texture(
                dev, queue, cmd_pool, mem_props, has_astc, use_sync2,
                tex_img, tex_mem, tex_view, tex_sampler)) {
            break;
        }

        // 5. Create 3D vertex buffer (near + far depth-tested quads).
        if (!create_buffer_with_memory(
                dev,
                mem_props,
                sizeof(kQuadVertices),
                VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                vbo,
                vbo_mem)) {
            break;
        }
        {
            void* mapped = nullptr;
            res = g_api.vkMapMemory(dev, vbo_mem, 0u, VK_WHOLE_SIZE, 0u, &mapped);
            if (res != VK_SUCCESS || mapped == nullptr) {
                log_msg(ANDROID_LOG_ERROR, "vbo vkMapMemory failed: %d", static_cast<int>(res));
                break;
            }
            std::memcpy(mapped, kQuadVertices, sizeof(kQuadVertices));
            g_api.vkUnmapMemory(dev, vbo_mem);
        }

        // 6. Query surface capabilities/formats & create VkSwapchainKHR.
        VkSurfaceCapabilitiesKHR surf_caps{};
        res = g_api.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surface, &surf_caps);
        if (res != VK_SUCCESS) {
            log_msg(ANDROID_LOG_ERROR, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR failed: %d", static_cast<int>(res));
            break;
        }
        uint32_t fmt_count = 0u;
        res = g_api.vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surface, &fmt_count, nullptr);
        if (res != VK_SUCCESS || fmt_count == 0u) {
            log_msg(ANDROID_LOG_ERROR, "vkGetPhysicalDeviceSurfaceFormatsKHR failed: %d count=%u",
                    static_cast<int>(res), fmt_count);
            break;
        }
        std::vector<VkSurfaceFormatKHR> surf_fmts(fmt_count);
        res = g_api.vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surface, &fmt_count, surf_fmts.data());
        if (res != VK_SUCCESS) {
            break;
        }
        VkSurfaceFormatKHR chosen_fmt = surf_fmts[0];
        for (const auto& sf : surf_fmts) {
            if (sf.format == VK_FORMAT_R8G8B8A8_UNORM) {
                chosen_fmt = sf;
                break;
            }
        }

        VkExtent2D extent = surf_caps.currentExtent;
        if (extent.width == UINT32_MAX || extent.width == 0u || extent.height == 0u) {
            uint32_t w = 1280u;
            uint32_t h = 720u;
            if (g_api.ANativeWindow_getWidth != nullptr && g_api.ANativeWindow_getHeight != nullptr) {
                const int32_t nw = g_api.ANativeWindow_getWidth(st->window);
                const int32_t nh = g_api.ANativeWindow_getHeight(st->window);
                if (nw > 0 && nh > 0) {
                    w = static_cast<uint32_t>(nw);
                    h = static_cast<uint32_t>(nh);
                }
            }
            extent.width = std::clamp(w, surf_caps.minImageExtent.width, surf_caps.maxImageExtent.width);
            extent.height = std::clamp(h, surf_caps.minImageExtent.height, surf_caps.maxImageExtent.height);
        }

        uint32_t img_count = std::max(surf_caps.minImageCount, 2u);
        if (surf_caps.maxImageCount > 0u && img_count > surf_caps.maxImageCount) {
            img_count = surf_caps.maxImageCount;
        }

        VkCompositeAlphaFlagBitsKHR comp_alpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
        const VkCompositeAlphaFlagBitsKHR alpha_prefs[] = {
            VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
            VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
            VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
            VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
        };
        for (VkCompositeAlphaFlagBitsKHR cand : alpha_prefs) {
            if ((surf_caps.supportedCompositeAlpha & cand) != 0u) {
                comp_alpha = cand;
                break;
            }
        }

        const VkSurfaceTransformFlagBitsKHR pre_transform =
            ((surf_caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) != 0u)
                ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
                : surf_caps.currentTransform;

        VkSwapchainCreateInfoKHR sw_ci{};
        sw_ci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        sw_ci.surface = surface;
        sw_ci.minImageCount = img_count;
        sw_ci.imageFormat = chosen_fmt.format;
        sw_ci.imageColorSpace = chosen_fmt.colorSpace;
        sw_ci.imageExtent = extent;
        sw_ci.imageArrayLayers = 1u;
        sw_ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        sw_ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        sw_ci.preTransform = pre_transform;
        sw_ci.compositeAlpha = comp_alpha;
        sw_ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        sw_ci.clipped = VK_TRUE;
        res = g_api.vkCreateSwapchainKHR(dev, &sw_ci, nullptr, &swapchain);
        if (res != VK_SUCCESS || swapchain == VK_NULL_HANDLE) {
            log_msg(ANDROID_LOG_ERROR, "vkCreateSwapchainKHR failed: %d", static_cast<int>(res));
            break;
        }

        uint32_t sc_img_count = 0u;
        res = g_api.vkGetSwapchainImagesKHR(dev, swapchain, &sc_img_count, nullptr);
        if (res != VK_SUCCESS || sc_img_count == 0u) {
            log_msg(ANDROID_LOG_ERROR, "vkGetSwapchainImagesKHR failed: %d count=%u",
                    static_cast<int>(res), sc_img_count);
            break;
        }
        sc_images.resize(sc_img_count);
        res = g_api.vkGetSwapchainImagesKHR(dev, swapchain, &sc_img_count, sc_images.data());
        if (res != VK_SUCCESS) {
            break;
        }

        sc_views.resize(sc_img_count, VK_NULL_HANDLE);
        bool views_ok = true;
        for (uint32_t i = 0u; i < sc_img_count; ++i) {
            VkImageViewCreateInfo ivci{};
            ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            ivci.image = sc_images[i];
            ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            ivci.format = chosen_fmt.format;
            ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
            res = g_api.vkCreateImageView(dev, &ivci, nullptr, &sc_views[i]);
            if (res != VK_SUCCESS) {
                log_msg(ANDROID_LOG_ERROR, "swapchain vkCreateImageView[%u] failed: %d",
                        i, static_cast<int>(res));
                views_ok = false;
                break;
            }
        }
        if (!views_ok) {
            break;
        }

        // 7. Create depth buffer (D32_SFLOAT preferred, D16_UNORM fallback — never D24).
        VkFormat depth_fmt = VK_FORMAT_D32_SFLOAT;
        {
            VkFormatProperties d32_fp{};
            g_api.vkGetPhysicalDeviceFormatProperties(pd, VK_FORMAT_D32_SFLOAT, &d32_fp);
            if ((d32_fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) == 0u) {
                depth_fmt = VK_FORMAT_D16_UNORM;
            }
        }
        {
            VkImageCreateInfo dici{};
            dici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            dici.imageType = VK_IMAGE_TYPE_2D;
            dici.format = depth_fmt;
            dici.extent = {extent.width, extent.height, 1u};
            dici.mipLevels = 1u;
            dici.arrayLayers = 1u;
            dici.samples = VK_SAMPLE_COUNT_1_BIT;
            dici.tiling = VK_IMAGE_TILING_OPTIMAL;
            dici.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
            dici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            dici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            res = g_api.vkCreateImage(dev, &dici, nullptr, &depth_img);
            if (res != VK_SUCCESS) {
                log_msg(ANDROID_LOG_ERROR, "depth vkCreateImage failed: %d", static_cast<int>(res));
                break;
            }
            VkMemoryRequirements dreq{};
            g_api.vkGetImageMemoryRequirements(dev, depth_img, &dreq);
            uint32_t dmem_type =
                find_memory_type(mem_props, dreq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (dmem_type == UINT32_MAX) {
                dmem_type = find_memory_type(mem_props, dreq.memoryTypeBits, 0u);
            }
            if (dmem_type == UINT32_MAX) {
                break;
            }
            VkMemoryAllocateInfo dmai{};
            dmai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            dmai.allocationSize = dreq.size;
            dmai.memoryTypeIndex = dmem_type;
            res = g_api.vkAllocateMemory(dev, &dmai, nullptr, &depth_mem);
            if (res != VK_SUCCESS) {
                log_msg(ANDROID_LOG_ERROR, "depth vkAllocateMemory failed: %d", static_cast<int>(res));
                break;
            }
            res = g_api.vkBindImageMemory(dev, depth_img, depth_mem, 0u);
            if (res != VK_SUCCESS) {
                log_msg(ANDROID_LOG_ERROR, "depth vkBindImageMemory failed: %d", static_cast<int>(res));
                break;
            }
            VkImageViewCreateInfo divci{};
            divci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            divci.image = depth_img;
            divci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            divci.format = depth_fmt;
            divci.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 1u, 0u, 1u};
            res = g_api.vkCreateImageView(dev, &divci, nullptr, &depth_view);
            if (res != VK_SUCCESS) {
                log_msg(ANDROID_LOG_ERROR, "depth vkCreateImageView failed: %d", static_cast<int>(res));
                break;
            }
        }

        // 8. Descriptors, shaders, and graphics pipeline (Dynamic Rendering or RenderPass fallback).
        {
            VkDescriptorSetLayoutBinding sbind{};
            sbind.binding = 0u;
            sbind.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            sbind.descriptorCount = 1u;
            sbind.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
            VkDescriptorSetLayoutCreateInfo dsl_ci{};
            dsl_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            dsl_ci.bindingCount = 1u;
            dsl_ci.pBindings = &sbind;
            res = g_api.vkCreateDescriptorSetLayout(dev, &dsl_ci, nullptr, &gfx_dsl);
            if (res != VK_SUCCESS) {
                break;
            }
            VkPipelineLayoutCreateInfo pl_ci{};
            pl_ci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            pl_ci.setLayoutCount = 1u;
            pl_ci.pSetLayouts = &gfx_dsl;
            res = g_api.vkCreatePipelineLayout(dev, &pl_ci, nullptr, &gfx_pl);
            if (res != VK_SUCCESS) {
                break;
            }
            VkDescriptorPoolSize psz{};
            psz.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            psz.descriptorCount = 1u;
            VkDescriptorPoolCreateInfo dp_ci{};
            dp_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
            dp_ci.maxSets = 1u;
            dp_ci.poolSizeCount = 1u;
            dp_ci.pPoolSizes = &psz;
            res = g_api.vkCreateDescriptorPool(dev, &dp_ci, nullptr, &gfx_dpool);
            if (res != VK_SUCCESS) {
                break;
            }
            VkDescriptorSetAllocateInfo ds_ai{};
            ds_ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            ds_ai.descriptorPool = gfx_dpool;
            ds_ai.descriptorSetCount = 1u;
            ds_ai.pSetLayouts = &gfx_dsl;
            res = g_api.vkAllocateDescriptorSets(dev, &ds_ai, &gfx_dset);
            if (res != VK_SUCCESS) {
                break;
            }
            VkDescriptorImageInfo dii{};
            dii.sampler = tex_sampler;
            dii.imageView = tex_view;
            dii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            VkWriteDescriptorSet wds{};
            wds.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wds.dstSet = gfx_dset;
            wds.dstBinding = 0u;
            wds.descriptorCount = 1u;
            wds.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            wds.pImageInfo = &dii;
            g_api.vkUpdateDescriptorSets(dev, 1u, &wds, 0u, nullptr);
        }

        if (!create_shader_module(dev, kVertSpirv, sizeof(kVertSpirv), vs_mod) ||
            !create_shader_module(dev, kFragSpirv, sizeof(kFragSpirv), fs_mod)) {
            break;
        }

        if (!use_dyn_render) {
            VkAttachmentDescription atts[2]{};
            atts[0].format = chosen_fmt.format;
            atts[0].samples = VK_SAMPLE_COUNT_1_BIT;
            atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            atts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            atts[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            atts[0].finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

            atts[1].format = depth_fmt;
            atts[1].samples = VK_SAMPLE_COUNT_1_BIT;
            atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            atts[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            atts[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            atts[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            atts[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            atts[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

            VkAttachmentReference color_ref{0u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
            VkAttachmentReference depth_ref{1u, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};

            VkSubpassDescription subpass{};
            subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
            subpass.colorAttachmentCount = 1u;
            subpass.pColorAttachments = &color_ref;
            subpass.pDepthStencilAttachment = &depth_ref;

            VkSubpassDependency dep{};
            dep.srcSubpass = VK_SUBPASS_EXTERNAL;
            dep.dstSubpass = 0u;
            dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                               VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
            dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                               VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
            dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

            VkRenderPassCreateInfo rpci{};
            rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
            rpci.attachmentCount = 2u;
            rpci.pAttachments = atts;
            rpci.subpassCount = 1u;
            rpci.pSubpasses = &subpass;
            rpci.dependencyCount = 1u;
            rpci.pDependencies = &dep;
            res = g_api.vkCreateRenderPass(dev, &rpci, nullptr, &render_pass);
            if (res != VK_SUCCESS) {
                log_msg(ANDROID_LOG_ERROR, "vkCreateRenderPass failed: %d", static_cast<int>(res));
                break;
            }

            framebuffers.resize(sc_img_count, VK_NULL_HANDLE);
            bool fb_ok = true;
            for (uint32_t i = 0u; i < sc_img_count; ++i) {
                VkImageView fb_atts[2] = {sc_views[i], depth_view};
                VkFramebufferCreateInfo fbci{};
                fbci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
                fbci.renderPass = render_pass;
                fbci.attachmentCount = 2u;
                fbci.pAttachments = fb_atts;
                fbci.width = extent.width;
                fbci.height = extent.height;
                fbci.layers = 1u;
                res = g_api.vkCreateFramebuffer(dev, &fbci, nullptr, &framebuffers[i]);
                if (res != VK_SUCCESS) {
                    log_msg(ANDROID_LOG_ERROR, "vkCreateFramebuffer[%u] failed: %d",
                            i, static_cast<int>(res));
                    fb_ok = false;
                    break;
                }
            }
            if (!fb_ok) {
                break;
            }
        }

        {
            VkPipelineShaderStageCreateInfo stages[2]{};
            stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            stages[0].module = vs_mod;
            stages[0].pName = "main";
            stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = fs_mod;
            stages[1].pName = "main";

            VkVertexInputBindingDescription vbind{};
            vbind.binding = 0u;
            vbind.stride = sizeof(Vertex3D);
            vbind.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

            VkVertexInputAttributeDescription vattrs[2]{};
            vattrs[0].location = 0u;
            vattrs[0].binding = 0u;
            vattrs[0].format = VK_FORMAT_R32G32B32_SFLOAT;
            vattrs[0].offset = 0u;
            vattrs[1].location = 1u;
            vattrs[1].binding = 0u;
            vattrs[1].format = VK_FORMAT_R32G32_SFLOAT;
            vattrs[1].offset = 3u * sizeof(float);

            VkPipelineVertexInputStateCreateInfo vi{};
            vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
            vi.vertexBindingDescriptionCount = 1u;
            vi.pVertexBindingDescriptions = &vbind;
            vi.vertexAttributeDescriptionCount = 2u;
            vi.pVertexAttributeDescriptions = vattrs;

            VkPipelineInputAssemblyStateCreateInfo ia{};
            ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
            ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

            VkPipelineViewportStateCreateInfo vp{};
            vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
            vp.viewportCount = 1u;
            vp.scissorCount = 1u;

            VkPipelineRasterizationStateCreateInfo rs{};
            rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            rs.polygonMode = VK_POLYGON_MODE_FILL;
            rs.cullMode = VK_CULL_MODE_NONE;
            rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            rs.lineWidth = 1.0f;

            VkPipelineMultisampleStateCreateInfo ms{};
            ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
            ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

            VkPipelineDepthStencilStateCreateInfo ds{};
            ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
            ds.depthTestEnable = VK_TRUE;
            ds.depthWriteEnable = VK_TRUE;
            ds.depthCompareOp = VK_COMPARE_OP_LESS;

            VkPipelineColorBlendAttachmentState cba{};
            cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                 VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
            VkPipelineColorBlendStateCreateInfo cb{};
            cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
            cb.attachmentCount = 1u;
            cb.pAttachments = &cba;

            const VkDynamicState dyn_states[2] = {
                VK_DYNAMIC_STATE_VIEWPORT,
                VK_DYNAMIC_STATE_SCISSOR,
            };
            VkPipelineDynamicStateCreateInfo dyn{};
            dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
            dyn.dynamicStateCount = 2u;
            dyn.pDynamicStates = dyn_states;

            VkPipelineRenderingCreateInfo prci{};
            prci.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
            prci.colorAttachmentCount = 1u;
            prci.pColorAttachmentFormats = &chosen_fmt.format;
            prci.depthAttachmentFormat = depth_fmt;
            prci.stencilAttachmentFormat = VK_FORMAT_UNDEFINED;

            VkGraphicsPipelineCreateInfo gpci{};
            gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
            gpci.pNext = use_dyn_render ? &prci : nullptr;
            gpci.stageCount = 2u;
            gpci.pStages = stages;
            gpci.pVertexInputState = &vi;
            gpci.pInputAssemblyState = &ia;
            gpci.pViewportState = &vp;
            gpci.pRasterizationState = &rs;
            gpci.pMultisampleState = &ms;
            gpci.pDepthStencilState = &ds;
            gpci.pColorBlendState = &cb;
            gpci.pDynamicState = &dyn;
            gpci.layout = gfx_pl;
            gpci.renderPass = use_dyn_render ? VK_NULL_HANDLE : render_pass;
            gpci.subpass = 0u;
            gpci.basePipelineHandle = VK_NULL_HANDLE;
            gpci.basePipelineIndex = -1;

            res = g_api.vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1u, &gpci, nullptr, &gfx_pipe);
            if (res != VK_SUCCESS || gfx_pipe == VK_NULL_HANDLE) {
                log_msg(ANDROID_LOG_ERROR, "vkCreateGraphicsPipelines(dyn=%u) failed: %d",
                        use_dyn_render ? 1u : 0u, static_cast<int>(res));
                break;
            }
        }

        // 9. Per-frame sync objects and command buffer.
        {
            VkCommandBufferAllocateInfo cb_ai{};
            cb_ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            cb_ai.commandPool = cmd_pool;
            cb_ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cb_ai.commandBufferCount = 1u;
            if (g_api.vkAllocateCommandBuffers(dev, &cb_ai, &frame_cmd) != VK_SUCCESS) {
                break;
            }
            VkSemaphoreCreateInfo sci{};
            sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            if (g_api.vkCreateSemaphore(dev, &sci, nullptr, &img_avail_sem) != VK_SUCCESS) {
                break;
            }
            render_done_sems.resize(sc_img_count, VK_NULL_HANDLE);
            bool sems_ok = true;
            for (uint32_t i = 0u; i < sc_img_count; ++i) {
                if (g_api.vkCreateSemaphore(dev, &sci, nullptr, &render_done_sems[i]) != VK_SUCCESS) {
                    sems_ok = false;
                    break;
                }
            }
            if (!sems_ok) {
                break;
            }
            VkFenceCreateInfo fci{};
            fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
            fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
            if (g_api.vkCreateFence(dev, &fci, nullptr, &in_flight_fence) != VK_SUCCESS) {
                break;
            }
        }

        // 10. Render & present loop while native window is active.
#if defined(__aarch64__)
        constexpr const char* kArchStr = "arm64-v8a";
#elif defined(__x86_64__)
        constexpr const char* kArchStr = "x86_64";
#else
        constexpr const char* kArchStr = "unknown";
#endif
        uint32_t presented_frames = 0u;
        bool ready_logged = false;

        while (st->running.load(std::memory_order_acquire)) {
            res = g_api.vkWaitForFences(dev, 1u, &in_flight_fence, VK_TRUE, 2000000000ULL);
            if (res != VK_SUCCESS) {
                usleep(16000);
                continue;
            }
            uint32_t img_idx = 0u;
            res = g_api.vkAcquireNextImageKHR(
                dev, swapchain, 2000000000ULL, img_avail_sem, VK_NULL_HANDLE, &img_idx);
            if (res == VK_TIMEOUT || res == VK_NOT_READY) {
                usleep(16000);
                continue;
            }
            if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) {
                log_msg(ANDROID_LOG_ERROR, "vkAcquireNextImageKHR failed: %d", static_cast<int>(res));
                break;
            }
            if (img_idx >= sc_images.size()) {
                break;
            }

            if (g_api.vkResetFences(dev, 1u, &in_flight_fence) != VK_SUCCESS) {
                break;
            }
            if (g_api.vkResetCommandBuffer(frame_cmd, 0u) != VK_SUCCESS) {
                break;
            }

            VkCommandBufferBeginInfo bi{};
            bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            if (g_api.vkBeginCommandBuffer(frame_cmd, &bi) != VK_SUCCESS) {
                break;
            }

            VkViewport viewport{};
            viewport.x = 0.0f;
            viewport.y = 0.0f;
            viewport.width = static_cast<float>(extent.width);
            viewport.height = static_cast<float>(extent.height);
            viewport.minDepth = 0.0f;
            viewport.maxDepth = 1.0f;
            VkRect2D scissor{{0, 0}, extent};
            const VkDeviceSize vbo_offset = 0u;

            if (use_dyn_render) {
                emit_image_barrier(
                    frame_cmd, use_sync2, sc_images[img_idx], VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0u,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0u,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);

                emit_image_barrier(
                    frame_cmd, use_sync2, depth_img, VK_IMAGE_ASPECT_DEPTH_BIT,
                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0u,
                    VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0u,
                    VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);

                VkRenderingAttachmentInfo color_att{};
                color_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
                color_att.imageView = sc_views[img_idx];
                color_att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                color_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                color_att.clearValue.color.float32[0] = 0.0f;
                color_att.clearValue.color.float32[1] = 0.0f;
                color_att.clearValue.color.float32[2] = 0.0f;
                color_att.clearValue.color.float32[3] = 1.0f;

                VkRenderingAttachmentInfo depth_att{};
                depth_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
                depth_att.imageView = depth_view;
                depth_att.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                depth_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                depth_att.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                depth_att.clearValue.depthStencil = {1.0f, 0u};

                VkRenderingInfo rinfo{};
                rinfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
                rinfo.renderArea = {{0, 0}, extent};
                rinfo.layerCount = 1u;
                rinfo.colorAttachmentCount = 1u;
                rinfo.pColorAttachments = &color_att;
                rinfo.pDepthAttachment = &depth_att;

                g_api.vkCmdBeginRendering(frame_cmd, &rinfo);
                g_api.vkCmdSetViewport(frame_cmd, 0u, 1u, &viewport);
                g_api.vkCmdSetScissor(frame_cmd, 0u, 1u, &scissor);
                g_api.vkCmdBindPipeline(frame_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gfx_pipe);
                g_api.vkCmdBindDescriptorSets(
                    frame_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gfx_pl, 0u, 1u, &gfx_dset, 0u, nullptr);
                g_api.vkCmdBindVertexBuffers(frame_cmd, 0u, 1u, &vbo, &vbo_offset);
                g_api.vkCmdDraw(frame_cmd, 12u, 1u, 0u, 0u);
                g_api.vkCmdEndRendering(frame_cmd);

                emit_image_barrier(
                    frame_cmd, use_sync2, sc_images[img_idx], VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, 0u,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0u);
            } else {
                VkClearValue clears[2]{};
                clears[0].color.float32[0] = 0.0f;
                clears[0].color.float32[1] = 0.0f;
                clears[0].color.float32[2] = 0.0f;
                clears[0].color.float32[3] = 1.0f;
                clears[1].depthStencil = {1.0f, 0u};

                VkRenderPassBeginInfo rpbi{};
                rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
                rpbi.renderPass = render_pass;
                rpbi.framebuffer = framebuffers[img_idx];
                rpbi.renderArea = {{0, 0}, extent};
                rpbi.clearValueCount = 2u;
                rpbi.pClearValues = clears;

                g_api.vkCmdBeginRenderPass(frame_cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
                g_api.vkCmdSetViewport(frame_cmd, 0u, 1u, &viewport);
                g_api.vkCmdSetScissor(frame_cmd, 0u, 1u, &scissor);
                g_api.vkCmdBindPipeline(frame_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gfx_pipe);
                g_api.vkCmdBindDescriptorSets(
                    frame_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gfx_pl, 0u, 1u, &gfx_dset, 0u, nullptr);
                g_api.vkCmdBindVertexBuffers(frame_cmd, 0u, 1u, &vbo, &vbo_offset);
                g_api.vkCmdDraw(frame_cmd, 12u, 1u, 0u, 0u);
                g_api.vkCmdEndRenderPass(frame_cmd);
            }

            if (g_api.vkEndCommandBuffer(frame_cmd) != VK_SUCCESS) {
                log_msg(ANDROID_LOG_ERROR, "frame vkEndCommandBuffer failed");
                break;
            }

            const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            VkSemaphore done_sem = render_done_sems[img_idx];
            VkSubmitInfo si{};
            si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.waitSemaphoreCount = 1u;
            si.pWaitSemaphores = &img_avail_sem;
            si.pWaitDstStageMask = &wait_stage;
            si.commandBufferCount = 1u;
            si.pCommandBuffers = &frame_cmd;
            si.signalSemaphoreCount = 1u;
            si.pSignalSemaphores = &done_sem;
            res = g_api.vkQueueSubmit(queue, 1u, &si, in_flight_fence);
            if (res != VK_SUCCESS) {
                log_msg(ANDROID_LOG_ERROR, "frame vkQueueSubmit failed: %d", static_cast<int>(res));
                break;
            }

            VkPresentInfoKHR pi{};
            pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
            pi.waitSemaphoreCount = 1u;
            pi.pWaitSemaphores = &done_sem;
            pi.swapchainCount = 1u;
            pi.pSwapchains = &swapchain;
            pi.pImageIndices = &img_idx;
            res = g_api.vkQueuePresentKHR(queue, &pi);
            if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) {
                log_msg(ANDROID_LOG_ERROR, "vkQueuePresentKHR failed: %d", static_cast<int>(res));
                break;
            }

            ++presented_frames;
            if (!ready_logged && presented_frames >= kReadyFrameThreshold) {
                log_msg(ANDROID_LOG_INFO, "QIV_VK3D_READY arch=%s frames=%u", kArchStr, presented_frames);
                ready_logged = true;
            }
            usleep(16000);
        }
    } while (false);

    if (dev != VK_NULL_HANDLE) {
        if (g_api.vkDeviceWaitIdle != nullptr) {
            (void)g_api.vkDeviceWaitIdle(dev);
        }
        if (in_flight_fence != VK_NULL_HANDLE) g_api.vkDestroyFence(dev, in_flight_fence, nullptr);
        if (img_avail_sem != VK_NULL_HANDLE) g_api.vkDestroySemaphore(dev, img_avail_sem, nullptr);
        for (VkSemaphore s : render_done_sems) {
            if (s != VK_NULL_HANDLE) g_api.vkDestroySemaphore(dev, s, nullptr);
        }
        if (frame_cmd != VK_NULL_HANDLE && cmd_pool != VK_NULL_HANDLE) {
            g_api.vkFreeCommandBuffers(dev, cmd_pool, 1u, &frame_cmd);
        }
        if (cmd_pool != VK_NULL_HANDLE) g_api.vkDestroyCommandPool(dev, cmd_pool, nullptr);
        for (VkFramebuffer fb : framebuffers) {
            if (fb != VK_NULL_HANDLE) g_api.vkDestroyFramebuffer(dev, fb, nullptr);
        }
        if (gfx_pipe != VK_NULL_HANDLE) g_api.vkDestroyPipeline(dev, gfx_pipe, nullptr);
        if (render_pass != VK_NULL_HANDLE) g_api.vkDestroyRenderPass(dev, render_pass, nullptr);
        if (fs_mod != VK_NULL_HANDLE) g_api.vkDestroyShaderModule(dev, fs_mod, nullptr);
        if (vs_mod != VK_NULL_HANDLE) g_api.vkDestroyShaderModule(dev, vs_mod, nullptr);
        if (gfx_dpool != VK_NULL_HANDLE) g_api.vkDestroyDescriptorPool(dev, gfx_dpool, nullptr);
        if (gfx_pl != VK_NULL_HANDLE) g_api.vkDestroyPipelineLayout(dev, gfx_pl, nullptr);
        if (gfx_dsl != VK_NULL_HANDLE) g_api.vkDestroyDescriptorSetLayout(dev, gfx_dsl, nullptr);
        if (vbo != VK_NULL_HANDLE) g_api.vkDestroyBuffer(dev, vbo, nullptr);
        if (vbo_mem != VK_NULL_HANDLE) g_api.vkFreeMemory(dev, vbo_mem, nullptr);
        if (tex_sampler != VK_NULL_HANDLE) g_api.vkDestroySampler(dev, tex_sampler, nullptr);
        if (tex_view != VK_NULL_HANDLE) g_api.vkDestroyImageView(dev, tex_view, nullptr);
        if (tex_img != VK_NULL_HANDLE) g_api.vkDestroyImage(dev, tex_img, nullptr);
        if (tex_mem != VK_NULL_HANDLE) g_api.vkFreeMemory(dev, tex_mem, nullptr);
        if (depth_view != VK_NULL_HANDLE) g_api.vkDestroyImageView(dev, depth_view, nullptr);
        if (depth_img != VK_NULL_HANDLE) g_api.vkDestroyImage(dev, depth_img, nullptr);
        if (depth_mem != VK_NULL_HANDLE) g_api.vkFreeMemory(dev, depth_mem, nullptr);
        for (VkImageView v : sc_views) {
            if (v != VK_NULL_HANDLE) g_api.vkDestroyImageView(dev, v, nullptr);
        }
        if (swapchain != VK_NULL_HANDLE) g_api.vkDestroySwapchainKHR(dev, swapchain, nullptr);
        g_api.vkDestroyDevice(dev, nullptr);
    }
    if (surface != VK_NULL_HANDLE && inst != VK_NULL_HANDLE) {
        g_api.vkDestroySurfaceKHR(inst, surface, nullptr);
    }
    if (inst != VK_NULL_HANDLE && g_api.vkDestroyInstance != nullptr) {
        g_api.vkDestroyInstance(inst, nullptr);
    }
}

void on_window_destroyed(ANativeActivity* activity, ANativeWindow* /*window*/) {
    auto* st = static_cast<AppState*>(activity->instance);
    if (st == nullptr) {
        return;
    }
    st->running.store(false, std::memory_order_release);
    if (st->render_thread.joinable()) {
        st->render_thread.join();
    }
    st->window = nullptr;
}

void on_window_created(ANativeActivity* activity, ANativeWindow* window) {
    auto* st = static_cast<AppState*>(activity->instance);
    if (st == nullptr) {
        return;
    }
    on_window_destroyed(activity, nullptr);
    st->window = window;
    st->running.store(true, std::memory_order_release);
    st->render_thread = std::thread(render_loop, st);
}

void on_destroy(ANativeActivity* activity) {
    auto* st = static_cast<AppState*>(activity->instance);
    if (st != nullptr) {
        on_window_destroyed(activity, nullptr);
        delete st;
        activity->instance = nullptr;
    }
}

} // namespace

extern "C" void ANativeActivity_onCreate(
    ANativeActivity* activity,
    void* /*savedState*/,
    size_t /*savedStateSize*/) {
    if (!g_api.init_global()) {
        return;
    }
    auto* st = new AppState{};
    activity->instance = st;
    activity->callbacks->onNativeWindowCreated = on_window_created;
    activity->callbacks->onNativeWindowDestroyed = on_window_destroyed;
    activity->callbacks->onDestroy = on_destroy;
}
