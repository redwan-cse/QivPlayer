// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifdef VK_USE_PLATFORM_WIN32_KHR
#error "test_vulkan_dispatch_nonwin32.cpp must compile without VK_USE_PLATFORM_WIN32_KHR"
#endif

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <qiv/gfx/vk_wire_codec.hpp>
#include "vk_qiv_dispatch.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstring>

namespace {

void VKAPI_PTR dummy_vk_void_fn() {}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_gipa(VkInstance, const char* name) {
    if (name == nullptr) {
        return nullptr;
    }
    return &dummy_vk_void_fn;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_gdpa_required_only(VkDevice, const char* name) {
    if (name == nullptr) {
        return nullptr;
    }
    if (std::strcmp(name, "vkCmdBeginRendering") == 0 ||
        std::strcmp(name, "vkCmdBeginRenderingKHR") == 0 ||
        std::strcmp(name, "vkCmdPipelineBarrier2") == 0 ||
        std::strcmp(name, "vkQueueSubmit2") == 0) {
        return nullptr;
    }
    return &dummy_vk_void_fn;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_gdpa_missing_required(VkDevice, const char* name) {
    if (name != nullptr && std::strcmp(name, "vkQueueSubmit") == 0) {
        return nullptr;
    }
    return &dummy_vk_void_fn;
}

} // namespace

TEST_CASE("QivVkDispatchTable compiles without Win32 Vulkan headers and distinguishes required vs optional entries", "[gfx][vk_codec]") {
    qiv::gfx::QivVkDispatchTable tbl{};
    const auto fake_inst = reinterpret_cast<VkInstance>(static_cast<uintptr_t>(0x1000ULL));
    const auto fake_dev = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x2000ULL));

    tbl.vkGetInstanceProcAddr = &mock_gipa;
    REQUIRE(tbl.load_instance(fake_inst));
    REQUIRE((tbl.vkGetDeviceProcAddr != nullptr));

    tbl.vkGetDeviceProcAddr = &mock_gdpa_required_only;
    REQUIRE(tbl.load_device(fake_dev));
    REQUIRE((tbl.vkQueueSubmit != nullptr));
    REQUIRE((tbl.vkCmdBeginRendering == nullptr));
    REQUIRE((tbl.vkQueueSubmit2 == nullptr));

    tbl.vkGetDeviceProcAddr = &mock_gdpa_missing_required;
    REQUIRE_FALSE(tbl.load_device(fake_dev));
}
