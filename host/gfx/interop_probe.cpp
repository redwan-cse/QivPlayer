// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gfx/interop_probe.hpp"

#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

namespace qiv::gfx {

namespace {

template <typename Fn>
class ScopeExit {
public:
    explicit ScopeExit(Fn fn) noexcept : fn_(std::move(fn)) {}
    ~ScopeExit() {
        if (active_) {
            fn_();
        }
    }
    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;

private:
    Fn fn_;
    bool active_ = true;
};

std::string format_vk_err(const char* step, VkResult res) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s failed (VkResult %d)", step, static_cast<int>(res));
    return std::string(buf);
}

std::string format_hr_err(const char* step, HRESULT hr) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s failed (HRESULT 0x%08X)", step, static_cast<unsigned>(hr));
    return std::string(buf);
}

// Keep vulkan-1.dll loaded once to avoid ICD background-thread unload hazards.
HMODULE load_vulkan_loader() noexcept {
    static HMODULE mod = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return mod;
}

template <typename Fn>
Fn get_inst_proc(PFN_vkGetInstanceProcAddr gipa, VkInstance inst, const char* name) noexcept {
    return reinterpret_cast<Fn>(gipa(inst, name));
}

template <typename Fn>
Fn get_dev_proc(PFN_vkGetDeviceProcAddr gdpa, VkDevice dev, const char* name) noexcept {
    return reinterpret_cast<Fn>(gdpa(dev, name));
}

} // namespace

bool has_required_interop_extensions(
    bool has_external_memory_win32,
    bool has_win32_keyed_mutex,
    std::string& diagnostic) {
    if (!has_external_memory_win32) {
        diagnostic = "Matched Vulkan device lacks VK_KHR_external_memory_win32; falling back to ANGLE D3D11";
        return false;
    }
    if (!has_win32_keyed_mutex) {
        diagnostic = "Matched Vulkan device lacks VK_KHR_win32_keyed_mutex; falling back to ANGLE D3D11";
        return false;
    }
    return true;
}

InteropProbeResult probe_dxgi_vulkan_interop(
    ID3D11Device* d3d11_device,
    LUID adapter_luid,
    uint32_t width,
    uint32_t height) noexcept {
    InteropProbeResult result{};

    try {
        if (d3d11_device == nullptr) {
            result.diagnostic = "Null ID3D11Device supplied; falling back to ANGLE D3D11";
            return result;
        }
        if (adapter_luid.LowPart == 0 && adapter_luid.HighPart == 0) {
            result.diagnostic = "Zero DXGI AdapterLuid supplied; falling back to ANGLE D3D11";
            return result;
        }
        if (width == 0 || height == 0) {
            result.diagnostic = "Zero texture dimensions supplied";
            return result;
        }

        HMODULE vk_mod = load_vulkan_loader();
        if (vk_mod == nullptr) {
            result.diagnostic = "vulkan-1.dll not found; falling back to ANGLE D3D11";
            return result;
        }

        auto* raw_gipa = reinterpret_cast<void*>(GetProcAddress(vk_mod, "vkGetInstanceProcAddr"));
        auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(raw_gipa);
        if (gipa == nullptr) {
            result.diagnostic = "vkGetInstanceProcAddr missing in vulkan-1.dll";
            return result;
        }

        auto pfn_create_instance = get_inst_proc<PFN_vkCreateInstance>(gipa, nullptr, "vkCreateInstance");
        auto pfn_enum_inst_ver = get_inst_proc<PFN_vkEnumerateInstanceVersion>(
            gipa, nullptr, "vkEnumerateInstanceVersion");
        if (pfn_create_instance == nullptr) {
            result.diagnostic = "vkCreateInstance missing in vulkan-1.dll";
            return result;
        }

        uint32_t loader_version = VK_API_VERSION_1_0;
        if (pfn_enum_inst_ver != nullptr) {
            pfn_enum_inst_ver(&loader_version);
        }
        if (loader_version < VK_API_VERSION_1_1) {
            result.diagnostic = "Vulkan loader is older than 1.1; external memory interop requires Vulkan 1.1+";
            return result;
        }

        VkApplicationInfo app_info{};
        app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app_info.pApplicationName = "QivPlayerInteropProbe";
        app_info.applicationVersion = VK_MAKE_VERSION(0, 1, 0);
        app_info.pEngineName = "QivPlayer";
        app_info.engineVersion = VK_MAKE_VERSION(0, 1, 0);
        app_info.apiVersion = VK_API_VERSION_1_1;

        VkInstanceCreateInfo inst_ci{};
        inst_ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        inst_ci.pApplicationInfo = &app_info;

        VkInstance instance = VK_NULL_HANDLE;
        VkResult vk_res = pfn_create_instance(&inst_ci, nullptr, &instance);
        if (vk_res != VK_SUCCESS || instance == VK_NULL_HANDLE) {
            result.diagnostic = format_vk_err("vkCreateInstance", vk_res);
            return result;
        }

        auto pfn_destroy_instance = get_inst_proc<PFN_vkDestroyInstance>(gipa, instance, "vkDestroyInstance");
        ScopeExit destroy_instance_guard([&]() {
            if (instance != VK_NULL_HANDLE && pfn_destroy_instance != nullptr) {
                pfn_destroy_instance(instance, nullptr);
            }
        });

        result.vulkan_available = true;

        auto pfn_enum_phys = get_inst_proc<PFN_vkEnumeratePhysicalDevices>(gipa, instance, "vkEnumeratePhysicalDevices");
        auto pfn_get_props2 = get_inst_proc<PFN_vkGetPhysicalDeviceProperties2>(gipa, instance, "vkGetPhysicalDeviceProperties2");
        auto pfn_enum_dev_exts = get_inst_proc<PFN_vkEnumerateDeviceExtensionProperties>(gipa, instance, "vkEnumerateDeviceExtensionProperties");
        auto pfn_get_q_props = get_inst_proc<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(gipa, instance, "vkGetPhysicalDeviceQueueFamilyProperties");
        auto pfn_get_mem_props = get_inst_proc<PFN_vkGetPhysicalDeviceMemoryProperties>(gipa, instance, "vkGetPhysicalDeviceMemoryProperties");
        auto pfn_create_device = get_inst_proc<PFN_vkCreateDevice>(gipa, instance, "vkCreateDevice");
        auto pfn_get_dev_proc_addr = get_inst_proc<PFN_vkGetDeviceProcAddr>(gipa, instance, "vkGetDeviceProcAddr");

        if (!pfn_enum_phys || !pfn_get_props2 || !pfn_enum_dev_exts ||
            !pfn_get_q_props || !pfn_get_mem_props || !pfn_create_device || !pfn_get_dev_proc_addr) {
            result.diagnostic = "Required Vulkan 1.1 instance entry points unavailable";
            return result;
        }

        uint32_t phys_count = 0;
        vk_res = pfn_enum_phys(instance, &phys_count, nullptr);
        if (vk_res != VK_SUCCESS || phys_count == 0) {
            result.diagnostic = "No Vulkan physical devices enumerated";
            return result;
        }
        std::vector<VkPhysicalDevice> phys_devices(phys_count);
        vk_res = pfn_enum_phys(instance, &phys_count, phys_devices.data());
        if (vk_res != VK_SUCCESS) {
            result.diagnostic = format_vk_err("vkEnumeratePhysicalDevices", vk_res);
            return result;
        }

        VkPhysicalDevice matched_phys = VK_NULL_HANDLE;
        for (VkPhysicalDevice pd : phys_devices) {
            VkPhysicalDeviceIDProperties id_props{};
            id_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;

            VkPhysicalDeviceProperties2 props2{};
            props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            props2.pNext = &id_props;

            pfn_get_props2(pd, &props2);

            if (id_props.deviceLUIDValid == VK_TRUE &&
                std::memcmp(id_props.deviceLUID, &adapter_luid, sizeof(LUID)) == 0) {
                matched_phys = pd;
                result.vk_device_name = props2.properties.deviceName;
                result.vk_api_version = props2.properties.apiVersion;
                break;
            }
        }

        if (matched_phys == VK_NULL_HANDLE) {
            result.diagnostic = "No Vulkan physical device matched DXGI AdapterLuid; falling back to ANGLE D3D11";
            return result;
        }
        result.luid_matched = true;

        // Inspect supported device extensions.
        uint32_t ext_count = 0;
        vk_res = pfn_enum_dev_exts(matched_phys, nullptr, &ext_count, nullptr);
        if (vk_res != VK_SUCCESS) {
            result.diagnostic = format_vk_err("vkEnumerateDeviceExtensionProperties", vk_res);
            return result;
        }
        std::vector<VkExtensionProperties> exts(ext_count);
        pfn_enum_dev_exts(matched_phys, nullptr, &ext_count, exts.data());

        auto has_ext = [&](const char* name) {
            for (const auto& e : exts) {
                if (std::strcmp(e.extensionName, name) == 0) {
                    return true;
                }
            }
            return false;
        };

        const bool has_ext_mem = has_ext(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
        const bool has_win32_keyed_mutex = has_ext(VK_KHR_WIN32_KEYED_MUTEX_EXTENSION_NAME);
        if (!has_required_interop_extensions(has_ext_mem, has_win32_keyed_mutex, result.diagnostic)) {
            return result;
        }

        // Locate a graphics-capable queue family.
        uint32_t q_count = 0;
        pfn_get_q_props(matched_phys, &q_count, nullptr);
        std::vector<VkQueueFamilyProperties> q_props(q_count);
        pfn_get_q_props(matched_phys, &q_count, q_props.data());

        uint32_t graphics_q_family = UINT32_MAX;
        for (uint32_t i = 0; i < q_count; ++i) {
            if ((q_props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0) {
                graphics_q_family = i;
                break;
            }
        }
        if (graphics_q_family == UINT32_MAX) {
            result.diagnostic = "Matched Vulkan device has no graphics queue family";
            return result;
        }

        // Create logical Vulkan device with Win32 external memory and keyed mutex.
        const char* enabled_exts[] = {
            VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
            VK_KHR_WIN32_KEYED_MUTEX_EXTENSION_NAME,
        };

        const float queue_priority = 1.0f;
        VkDeviceQueueCreateInfo q_ci{};
        q_ci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        q_ci.queueFamilyIndex = graphics_q_family;
        q_ci.queueCount = 1;
        q_ci.pQueuePriorities = &queue_priority;

        VkDeviceCreateInfo dev_ci{};
        dev_ci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dev_ci.queueCreateInfoCount = 1;
        dev_ci.pQueueCreateInfos = &q_ci;
        dev_ci.enabledExtensionCount = static_cast<uint32_t>(std::size(enabled_exts));
        dev_ci.ppEnabledExtensionNames = enabled_exts;

        VkDevice device = VK_NULL_HANDLE;
        vk_res = pfn_create_device(matched_phys, &dev_ci, nullptr, &device);
        if (vk_res != VK_SUCCESS || device == VK_NULL_HANDLE) {
            result.diagnostic = format_vk_err("vkCreateDevice", vk_res);
            return result;
        }

        auto pfn_destroy_device = get_dev_proc<PFN_vkDestroyDevice>(pfn_get_dev_proc_addr, device, "vkDestroyDevice");
        ScopeExit destroy_device_guard([&]() {
            if (device != VK_NULL_HANDLE && pfn_destroy_device != nullptr) {
                pfn_destroy_device(device, nullptr);
            }
        });

        auto pfn_get_win32_props = get_dev_proc<PFN_vkGetMemoryWin32HandlePropertiesKHR>(
            pfn_get_dev_proc_addr, device, "vkGetMemoryWin32HandlePropertiesKHR");
        auto pfn_create_image = get_dev_proc<PFN_vkCreateImage>(pfn_get_dev_proc_addr, device, "vkCreateImage");
        auto pfn_destroy_image = get_dev_proc<PFN_vkDestroyImage>(pfn_get_dev_proc_addr, device, "vkDestroyImage");
        auto pfn_get_img_mem_reqs = get_dev_proc<PFN_vkGetImageMemoryRequirements>(pfn_get_dev_proc_addr, device, "vkGetImageMemoryRequirements");
        auto pfn_alloc_mem = get_dev_proc<PFN_vkAllocateMemory>(pfn_get_dev_proc_addr, device, "vkAllocateMemory");
        auto pfn_free_mem = get_dev_proc<PFN_vkFreeMemory>(pfn_get_dev_proc_addr, device, "vkFreeMemory");
        auto pfn_bind_img_mem = get_dev_proc<PFN_vkBindImageMemory>(pfn_get_dev_proc_addr, device, "vkBindImageMemory");
        auto pfn_get_queue = get_dev_proc<PFN_vkGetDeviceQueue>(pfn_get_dev_proc_addr, device, "vkGetDeviceQueue");
        auto pfn_create_cmd_pool = get_dev_proc<PFN_vkCreateCommandPool>(pfn_get_dev_proc_addr, device, "vkCreateCommandPool");
        auto pfn_destroy_cmd_pool = get_dev_proc<PFN_vkDestroyCommandPool>(pfn_get_dev_proc_addr, device, "vkDestroyCommandPool");
        auto pfn_alloc_cmd_bufs = get_dev_proc<PFN_vkAllocateCommandBuffers>(pfn_get_dev_proc_addr, device, "vkAllocateCommandBuffers");
        auto pfn_begin_cmd = get_dev_proc<PFN_vkBeginCommandBuffer>(pfn_get_dev_proc_addr, device, "vkBeginCommandBuffer");
        auto pfn_end_cmd = get_dev_proc<PFN_vkEndCommandBuffer>(pfn_get_dev_proc_addr, device, "vkEndCommandBuffer");
        auto pfn_cmd_barrier = get_dev_proc<PFN_vkCmdPipelineBarrier>(pfn_get_dev_proc_addr, device, "vkCmdPipelineBarrier");
        auto pfn_create_fence = get_dev_proc<PFN_vkCreateFence>(pfn_get_dev_proc_addr, device, "vkCreateFence");
        auto pfn_destroy_fence = get_dev_proc<PFN_vkDestroyFence>(pfn_get_dev_proc_addr, device, "vkDestroyFence");
        auto pfn_queue_submit = get_dev_proc<PFN_vkQueueSubmit>(pfn_get_dev_proc_addr, device, "vkQueueSubmit");
        auto pfn_wait_fences = get_dev_proc<PFN_vkWaitForFences>(pfn_get_dev_proc_addr, device, "vkWaitForFences");
        auto pfn_device_wait_idle = get_dev_proc<PFN_vkDeviceWaitIdle>(pfn_get_dev_proc_addr, device, "vkDeviceWaitIdle");

        if (!pfn_get_win32_props || !pfn_create_image || !pfn_destroy_image ||
            !pfn_get_img_mem_reqs || !pfn_alloc_mem || !pfn_free_mem || !pfn_bind_img_mem ||
            !pfn_get_queue || !pfn_create_cmd_pool || !pfn_destroy_cmd_pool ||
            !pfn_alloc_cmd_bufs || !pfn_begin_cmd || !pfn_end_cmd || !pfn_cmd_barrier ||
            !pfn_create_fence || !pfn_destroy_fence || !pfn_queue_submit || !pfn_wait_fences ||
            !pfn_device_wait_idle) {
            result.diagnostic = "Required Vulkan device entry points unavailable";
            return result;
        }

        // Create shared D3D11 texture backed by an NT handle + IDXGIKeyedMutex.
        D3D11_TEXTURE2D_DESC tex_desc{};
        tex_desc.Width = width;
        tex_desc.Height = height;
        tex_desc.MipLevels = 1;
        tex_desc.ArraySize = 1;
        tex_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        tex_desc.SampleDesc = {1, 0};
        tex_desc.Usage = D3D11_USAGE_DEFAULT;
        tex_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        tex_desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

        Microsoft::WRL::ComPtr<ID3D11Texture2D> shared_tex;
        HRESULT hr = d3d11_device->CreateTexture2D(&tex_desc, nullptr, &shared_tex);
        if (FAILED(hr)) {
            result.diagnostic = format_hr_err("ID3D11Device::CreateTexture2D(SHARED_NTHANDLE)", hr);
            return result;
        }

        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> tex_rtv;
        hr = d3d11_device->CreateRenderTargetView(shared_tex.Get(), nullptr, &tex_rtv);
        if (FAILED(hr)) {
            result.diagnostic = format_hr_err("ID3D11Device::CreateRenderTargetView(shared)", hr);
            return result;
        }

        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyed_mutex;
        hr = shared_tex.As(&keyed_mutex);
        if (FAILED(hr)) {
            result.diagnostic = format_hr_err("QueryInterface(IDXGIKeyedMutex)", hr);
            return result;
        }

        Microsoft::WRL::ComPtr<IDXGIResource1> dxgi_res1;
        hr = shared_tex.As(&dxgi_res1);
        if (FAILED(hr)) {
            result.diagnostic = format_hr_err("QueryInterface(IDXGIResource1)", hr);
            return result;
        }

        HANDLE nt_handle = nullptr;
        hr = dxgi_res1->CreateSharedHandle(
            nullptr,
            DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
            nullptr,
            &nt_handle);
        if (FAILED(hr) || nt_handle == nullptr) {
            result.diagnostic = format_hr_err("IDXGIResource1::CreateSharedHandle", hr);
            return result;
        }
        ScopeExit close_nt_handle([&]() {
            if (nt_handle != nullptr) {
                CloseHandle(nt_handle);
            }
        });

        VkMemoryWin32HandlePropertiesKHR handle_props{};
        handle_props.sType = VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR;
        vk_res = pfn_get_win32_props(
            device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT, nt_handle, &handle_props);
        if (vk_res != VK_SUCCESS || handle_props.memoryTypeBits == 0) {
            result.diagnostic = format_vk_err("vkGetMemoryWin32HandlePropertiesKHR", vk_res);
            return result;
        }

        VkExternalMemoryImageCreateInfo ext_img_ci{};
        ext_img_ci.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        ext_img_ci.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;

        VkImageCreateInfo img_ci{};
        img_ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        img_ci.pNext = &ext_img_ci;
        img_ci.imageType = VK_IMAGE_TYPE_2D;
        img_ci.format = VK_FORMAT_R8G8B8A8_UNORM;
        img_ci.extent = {width, height, 1};
        img_ci.mipLevels = 1;
        img_ci.arrayLayers = 1;
        img_ci.samples = VK_SAMPLE_COUNT_1_BIT;
        img_ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        img_ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        img_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        // Vulkan spec requires initialLayout = UNDEFINED (or PREINITIALIZED) at vkCreateImage;
        // all post-import barriers MUST use oldLayout = VK_IMAGE_LAYOUT_GENERAL (Pitfall #7).
        img_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VkImage vk_image = VK_NULL_HANDLE;
        vk_res = pfn_create_image(device, &img_ci, nullptr, &vk_image);
        if (vk_res != VK_SUCCESS || vk_image == VK_NULL_HANDLE) {
            result.diagnostic = format_vk_err("vkCreateImage(external)", vk_res);
            return result;
        }
        ScopeExit destroy_image_guard([&]() {
            if (vk_image != VK_NULL_HANDLE) {
                pfn_destroy_image(device, vk_image, nullptr);
            }
        });

        VkMemoryRequirements mem_reqs{};
        pfn_get_img_mem_reqs(device, vk_image, &mem_reqs);

        VkPhysicalDeviceMemoryProperties phys_mem_props{};
        pfn_get_mem_props(matched_phys, &phys_mem_props);

        const uint32_t valid_type_bits = mem_reqs.memoryTypeBits & handle_props.memoryTypeBits;
        uint32_t chosen_mem_type = UINT32_MAX;
        for (uint32_t i = 0; i < phys_mem_props.memoryTypeCount; ++i) {
            if ((valid_type_bits & (1u << i)) != 0) {
                chosen_mem_type = i;
                break;
            }
        }
        if (chosen_mem_type == UINT32_MAX) {
            result.diagnostic = "No compatible Vulkan memory type for imported D3D11 NT handle";
            return result;
        }

        VkMemoryDedicatedAllocateInfo dedicated_ai{};
        dedicated_ai.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedicated_ai.image = vk_image;

        VkImportMemoryWin32HandleInfoKHR import_info{};
        import_info.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR;
        import_info.pNext = &dedicated_ai;
        import_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
        import_info.handle = nt_handle;

        VkMemoryAllocateInfo mem_ai{};
        mem_ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mem_ai.pNext = &import_info;
        mem_ai.allocationSize = mem_reqs.size;
        mem_ai.memoryTypeIndex = chosen_mem_type;

        VkDeviceMemory vk_memory = VK_NULL_HANDLE;
        vk_res = pfn_alloc_mem(device, &mem_ai, nullptr, &vk_memory);
        if (vk_res != VK_SUCCESS || vk_memory == VK_NULL_HANDLE) {
            result.diagnostic = format_vk_err("vkAllocateMemory(import D3D11 NT handle)", vk_res);
            return result;
        }
        ScopeExit free_mem_guard([&]() {
            if (vk_memory != VK_NULL_HANDLE) {
                pfn_free_mem(device, vk_memory, nullptr);
            }
        });

        vk_res = pfn_bind_img_mem(device, vk_image, vk_memory, 0);
        if (vk_res != VK_SUCCESS) {
            result.diagnostic = format_vk_err("vkBindImageMemory", vk_res);
            return result;
        }
        result.nt_handle_import_ok = true;

        // D3D11 clears the shared surface while holding key 0, then hands off key 1.
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3d11_ctx;
        d3d11_device->GetImmediateContext(&d3d11_ctx);
        if (!d3d11_ctx) {
            result.diagnostic = "ID3D11Device::GetImmediateContext returned null";
            return result;
        }

        hr = keyed_mutex->AcquireSync(0, 1000);
        if (hr != S_OK) {
            result.diagnostic = format_hr_err("IDXGIKeyedMutex::AcquireSync(0)", hr);
            return result;
        }
        const float test_color[4] = {0.25f, 0.50f, 0.75f, 1.0f};
        d3d11_ctx->ClearRenderTargetView(tex_rtv.Get(), test_color);
        d3d11_ctx->Flush();
        hr = keyed_mutex->ReleaseSync(1);
        if (FAILED(hr)) {
            result.diagnostic = format_hr_err("IDXGIKeyedMutex::ReleaseSync(1)", hr);
            return result;
        }

        // Submit a Vulkan command buffer executing an external-acquire and external-release
        // barrier strictly from VK_IMAGE_LAYOUT_GENERAL (Pitfall #7), synchronized via VkFence.
        VkQueue queue = VK_NULL_HANDLE;
        pfn_get_queue(device, graphics_q_family, 0, &queue);

        VkCommandPoolCreateInfo pool_ci{};
        pool_ci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pool_ci.queueFamilyIndex = graphics_q_family;
        pool_ci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;

        VkCommandPool cmd_pool = VK_NULL_HANDLE;
        vk_res = pfn_create_cmd_pool(device, &pool_ci, nullptr, &cmd_pool);
        if (vk_res != VK_SUCCESS) {
            result.diagnostic = format_vk_err("vkCreateCommandPool", vk_res);
            return result;
        }
        ScopeExit destroy_pool_guard([&]() {
            if (cmd_pool != VK_NULL_HANDLE) {
                pfn_destroy_cmd_pool(device, cmd_pool, nullptr);
            }
        });

        VkCommandBufferAllocateInfo cb_ai{};
        cb_ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cb_ai.commandPool = cmd_pool;
        cb_ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cb_ai.commandBufferCount = 1;

        VkCommandBuffer cmd_buf = VK_NULL_HANDLE;
        vk_res = pfn_alloc_cmd_bufs(device, &cb_ai, &cmd_buf);
        if (vk_res != VK_SUCCESS) {
            result.diagnostic = format_vk_err("vkAllocateCommandBuffers", vk_res);
            return result;
        }

        VkCommandBufferBeginInfo begin_info{};
        begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vk_res = pfn_begin_cmd(cmd_buf, &begin_info);
        if (vk_res != VK_SUCCESS) {
            result.diagnostic = format_vk_err("vkBeginCommandBuffer", vk_res);
            return result;
        }

        VkImageMemoryBarrier acquire_barrier{};
        acquire_barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        acquire_barrier.srcAccessMask = 0;
        acquire_barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
        acquire_barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        acquire_barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        acquire_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        acquire_barrier.dstQueueFamilyIndex = graphics_q_family;
        acquire_barrier.image = vk_image;
        acquire_barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

        pfn_cmd_barrier(
            cmd_buf,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            0,
            0, nullptr,
            0, nullptr,
            1, &acquire_barrier);

        VkImageMemoryBarrier release_barrier{};
        release_barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        release_barrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
        release_barrier.dstAccessMask = 0;
        release_barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        release_barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        release_barrier.srcQueueFamilyIndex = graphics_q_family;
        release_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        release_barrier.image = vk_image;
        release_barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

        pfn_cmd_barrier(
            cmd_buf,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            0,
            0, nullptr,
            0, nullptr,
            1, &release_barrier);

        vk_res = pfn_end_cmd(cmd_buf);
        if (vk_res != VK_SUCCESS) {
            result.diagnostic = format_vk_err("vkEndCommandBuffer", vk_res);
            return result;
        }

        VkFenceCreateInfo fence_ci{};
        fence_ci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        VkFence fence = VK_NULL_HANDLE;
        vk_res = pfn_create_fence(device, &fence_ci, nullptr, &fence);
        if (vk_res != VK_SUCCESS) {
            result.diagnostic = format_vk_err("vkCreateFence", vk_res);
            return result;
        }
        ScopeExit destroy_fence_guard([&]() {
            if (fence != VK_NULL_HANDLE) {
                pfn_destroy_fence(device, fence, nullptr);
            }
        });

        const uint64_t acquire_key = 1;
        const uint32_t acquire_timeout_ms = 1000;
        const uint64_t release_key = 2;

        VkWin32KeyedMutexAcquireReleaseInfoKHR km_info{};
        km_info.sType = VK_STRUCTURE_TYPE_WIN32_KEYED_MUTEX_ACQUIRE_RELEASE_INFO_KHR;
        km_info.acquireCount = 1;
        km_info.pAcquireSyncs = &vk_memory;
        km_info.pAcquireKeys = &acquire_key;
        km_info.pAcquireTimeouts = &acquire_timeout_ms;
        km_info.releaseCount = 1;
        km_info.pReleaseSyncs = &vk_memory;
        km_info.pReleaseKeys = &release_key;

        VkSubmitInfo submit_info{};
        submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit_info.pNext = &km_info;
        submit_info.commandBufferCount = 1;
        submit_info.pCommandBuffers = &cmd_buf;

        vk_res = pfn_queue_submit(queue, 1, &submit_info, fence);
        if (vk_res != VK_SUCCESS) {
            result.diagnostic = format_vk_err("vkQueueSubmit(interop barrier)", vk_res);
            return result;
        }

        constexpr uint64_t kFenceTimeoutNs = 2'000'000'000ULL;
        vk_res = pfn_wait_fences(device, 1, &fence, VK_TRUE, kFenceTimeoutNs);
        if (vk_res != VK_SUCCESS) {
            // Drain queue before ScopeExit destroys in-flight fence/pool/memory/image.
            pfn_device_wait_idle(device);
            result.diagnostic = format_vk_err("vkWaitForFences(interop barrier)", vk_res);
            return result;
        }
        result.layout_transition_ok = true;

        // Re-acquire key 2 on D3D11 side to confirm full hardware keyed-mutex round-trip.
        hr = keyed_mutex->AcquireSync(release_key, 1000);
        if (hr != S_OK) {
            result.diagnostic = format_hr_err("IDXGIKeyedMutex::AcquireSync(reacquire)", hr);
            return result;
        }
        hr = keyed_mutex->ReleaseSync(0);
        if (FAILED(hr)) {
            result.diagnostic = format_hr_err("IDXGIKeyedMutex::ReleaseSync(0)", hr);
            return result;
        }

        result.keyed_mutex_roundtrip_ok = true;
        result.diagnostic = "OK (VK_KHR_external_memory_win32 + VK_KHR_win32_keyed_mutex + GENERAL barrier)";
        return result;
    } catch (...) {
        result.diagnostic = "Unhandled exception during DXGI-Vulkan interop probe";
        return result;
    }
}

} // namespace qiv::gfx
