// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <Windows.h>
#include <d3d11.h>

#include <cstdint>
#include <string>

namespace qiv::gfx {

constexpr uint32_t kMinVulkanApiVersion = (1u << 22) | (1u << 12); // Vulkan 1.1.0

struct InteropProbeResult {
    bool vulkan_available = false;
    bool luid_matched = false;
    bool nt_handle_import_ok = false;
    bool layout_transition_ok = false;
    bool keyed_mutex_roundtrip_ok = false;
    std::string vk_device_name;
    uint32_t vk_api_version = 0;
    std::string diagnostic;
};

[[nodiscard]] bool has_required_interop_extensions(
    bool has_external_memory_win32,
    bool has_win32_keyed_mutex,
    std::string& diagnostic);

[[nodiscard]] InteropProbeResult probe_dxgi_vulkan_interop(
    ID3D11Device* d3d11_device,
    LUID adapter_luid,
    uint32_t width = 256,
    uint32_t height = 256) noexcept;

} // namespace qiv::gfx
