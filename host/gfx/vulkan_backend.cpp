// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gfx/shader_disk_cache.hpp"
#include "gfx/vulkan_backend.hpp"

#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "vk_qiv_opcodes.h"
#include "vk_qiv_wire.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

namespace qiv::gfx {

namespace {

HMODULE load_vulkan_dll() noexcept {
    static HMODULE mod = LoadLibraryW(L"vulkan-1.dll");
    return mod;
}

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

class VulkanAsgSession final : public qiv::devices::IAsgContextHandler {
public:
    VulkanAsgSession(
        VulkanBackend& vk_backend,
        std::unique_ptr<qiv::devices::IAsgContextHandler> angle_fallback)
        : vk_backend_(vk_backend), angle_fallback_(std::move(angle_fallback)) {}

    void run(qiv::devices::AsgContextChannel& channel) override {
        const auto* hdr = channel.header();
        const bool explicit_vk =
            (hdr != nullptr) && ((hdr->flags & VulkanBackend::kAsgFlagVulkanStream) != 0u);
        if (!explicit_vk && angle_fallback_) {
            angle_fallback_->run(channel);
            return;
        }

        std::vector<uint8_t> packet_buf;
        auto wait_for_bytes = [&channel](size_t min_bytes) -> bool {
            while (!channel.stop_requested()) {
                if (channel.to_host().readable_bytes() >= min_bytes) {
                    return true;
                }
                // Dekker sleep: 0.0% idle host CPU when Vulkan ASG channel has no packets.
                channel.to_host().set_host_sleeping(true);
                std::atomic_thread_fence(std::memory_order_seq_cst);
                if (channel.to_host().readable_bytes() >= min_bytes || channel.stop_requested()) {
                    channel.to_host().set_host_sleeping(false);
                    return channel.to_host().readable_bytes() >= min_bytes;
                }
                (void)channel.wait_for_wakeup(INFINITE);
                channel.to_host().set_host_sleeping(false);
            }
            return false;
        };

        while (!channel.stop_requested()) {
            if (!wait_for_bytes(sizeof(QivVkPacketHeader))) {
                break;
            }
            uint8_t hdr_bytes[sizeof(QivVkPacketHeader)]{};
            if (channel.to_host().pop(std::as_writable_bytes(std::span(hdr_bytes))) != sizeof(hdr_bytes)) {
                continue;
            }
            QivVkPacketHeader pkt{};
            std::memcpy(&pkt, hdr_bytes, sizeof(pkt));
            if (!qiv_vk_opcode_is_valid(pkt.opcode) ||
                pkt.packet_len < sizeof(QivVkPacketHeader) ||
                pkt.packet_len > kMaxVkPacketBytes) {
                break;
            }
            packet_buf.resize(pkt.packet_len);
            std::memcpy(packet_buf.data(), hdr_bytes, sizeof(hdr_bytes));
            size_t read_so_far = sizeof(hdr_bytes);
            while (read_so_far < pkt.packet_len && !channel.stop_requested()) {
                const size_t avail = static_cast<size_t>(channel.to_host().readable_bytes());
                if (avail == 0u) {
                    if (!wait_for_bytes(1u)) {
                        break;
                    }
                    continue;
                }
                const size_t chunk = std::min<size_t>(pkt.packet_len - read_so_far, avail);
                const size_t got = channel.to_host().pop(
                    std::as_writable_bytes(std::span(packet_buf.data() + read_so_far, chunk)));
                read_so_far += got;
            }
            if (read_so_far < pkt.packet_len) {
                break;
            }
            uint64_t serial = 0ULL;
            (void)vk_backend_.process_vk_wire_packet(packet_buf.data(), packet_buf.size(), serial);
            uint64_t reply[2] = {serial, pkt.sync_id};
            bool unused = false;
            while (!channel.stop_requested() &&
                   !channel.from_host().push(std::as_bytes(std::span(reply)), unused)) {
                (void)channel.wait_for_wakeup(5u);
            }
            if (!channel.stop_requested()) {
                channel.notify_guest();
            }
        }
    }

private:
    VulkanBackend& vk_backend_;
    std::unique_ptr<qiv::devices::IAsgContextHandler> angle_fallback_;
};

} // namespace

struct VulkanBackend::Impl {
    struct SharedColorBuffer {
        uint32_t width = 0u;
        uint32_t height = 0u;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> d3d_texture;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> d3d_srv;
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyed_mutex;
        VkImage vk_image = VK_NULL_HANDLE;
        VkDeviceMemory vk_memory = VK_NULL_HANDLE;
        VkImageView vk_view = VK_NULL_HANDLE;
        VkFramebuffer vk_fb = VK_NULL_HANDLE;
        uint64_t last_submitted_serial = 0ULL;
    };

    QivVkDispatchTable vk{};
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t graphics_queue_family = UINT32_MAX;
    VkRenderPass render_pass = VK_NULL_HANDLE;
    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    VkPipelineCache pipeline_cache = VK_NULL_HANDLE;
    PFN_vkCreatePipelineCache vkCreatePipelineCache = nullptr;
    PFN_vkGetPipelineCacheData vkGetPipelineCacheData = nullptr;
    PFN_vkDestroyPipelineCache vkDestroyPipelineCache = nullptr;
    uint32_t phys_vendor_id = 0u;
    uint32_t phys_device_id = 0u;
    std::array<uint8_t, 16> pipeline_cache_uuid{};
    std::filesystem::path shader_cache_dir;
    size_t shader_cache_max_bytes = 64u * 1024u * 1024u;

    std::unique_ptr<VulkanSyncThread> sync_thread;
    std::mutex lifecycle_mutex;
    std::mutex queue_mutex;
    std::mutex cmd_pool_mutex;
    mutable std::mutex cb_mutex;
    uint32_t next_cb_id = 1u;
    std::unordered_map<uint32_t, SharedColorBuffer> color_buffers;
    std::atomic<bool> shut_down{false};

    void release_color_buffer_handles(
        SharedColorBuffer& cb,
        std::atomic<uint32_t>& live_handles) noexcept {
        if (device != VK_NULL_HANDLE) {
            if (cb.vk_fb != VK_NULL_HANDLE && vk.vkDestroyFramebuffer != nullptr) {
                vk.vkDestroyFramebuffer(device, cb.vk_fb, nullptr);
                cb.vk_fb = VK_NULL_HANDLE;
                live_handles.fetch_sub(1u, std::memory_order_relaxed);
            }
            if (cb.vk_view != VK_NULL_HANDLE && vk.vkDestroyImageView != nullptr) {
                vk.vkDestroyImageView(device, cb.vk_view, nullptr);
                cb.vk_view = VK_NULL_HANDLE;
                live_handles.fetch_sub(1u, std::memory_order_relaxed);
            }
            if (cb.vk_image != VK_NULL_HANDLE && vk.vkDestroyImage != nullptr) {
                vk.vkDestroyImage(device, cb.vk_image, nullptr);
                cb.vk_image = VK_NULL_HANDLE;
                live_handles.fetch_sub(1u, std::memory_order_relaxed);
            }
            if (cb.vk_memory != VK_NULL_HANDLE && vk.vkFreeMemory != nullptr) {
                vk.vkFreeMemory(device, cb.vk_memory, nullptr);
                cb.vk_memory = VK_NULL_HANDLE;
                live_handles.fetch_sub(1u, std::memory_order_relaxed);
            }
        }
        cb.keyed_mutex.Reset();
        cb.d3d_srv.Reset();
        cb.d3d_texture.Reset();
    }
};

std::optional<GfxBackendChoice> parse_gfx_backend_choice(std::string_view sv) noexcept {
    if (sv == "auto") {
        return GfxBackendChoice::Auto;
    }
    if (sv == "angle") {
        return GfxBackendChoice::Angle;
    }
    if (sv == "vulkan") {
        return GfxBackendChoice::Vulkan;
    }
    if (sv == "software") {
        return GfxBackendChoice::Software;
    }
    return std::nullopt;
}

const char* gfx_backend_choice_name(GfxBackendChoice choice) noexcept {
    switch (choice) {
        case GfxBackendChoice::Auto:     return "auto";
        case GfxBackendChoice::Angle:    return "angle";
        case GfxBackendChoice::Vulkan:   return "vulkan";
        case GfxBackendChoice::Software: return "software";
    }
    return "angle";
}

GfxBackendChoice resolve_gfx_backend(
    GfxBackendChoice requested,
    bool vulkan_interop_ok) noexcept {
    return resolve_gfx_backend_for_hardware(requested, false, vulkan_interop_ok);
}

GfxBackendChoice resolve_gfx_backend_for_hardware(
    GfxBackendChoice requested,
    bool prefer_angle_auto,
    bool vulkan_interop_ok) noexcept {
    switch (requested) {
        case GfxBackendChoice::Angle:
            return GfxBackendChoice::Angle;
        case GfxBackendChoice::Software:
            return GfxBackendChoice::Software;
        case GfxBackendChoice::Auto:
            if (prefer_angle_auto) {
                return GfxBackendChoice::Angle;
            }
            return vulkan_interop_ok ? GfxBackendChoice::Vulkan : GfxBackendChoice::Angle;
        case GfxBackendChoice::Vulkan:
            return vulkan_interop_ok ? GfxBackendChoice::Vulkan : GfxBackendChoice::Angle;
    }
    return GfxBackendChoice::Angle;
}

VulkanBackend::VulkanBackend() : impl_(std::make_unique<Impl>()) {}

VulkanBackend::~VulkanBackend() {
    shutdown();
}

void VulkanBackend::set_asg_device(qiv::devices::QivAsgDevice* asg_device) noexcept {
    asg_device_.store(asg_device, std::memory_order_release);
}

void VulkanBackend::shutdown() noexcept {
    if (!impl_) {
        return;
    }
    {
        std::lock_guard lifecycle_lock(impl_->lifecycle_mutex);
        if (impl_->shut_down.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        // Wait for all submitted GPU work to finish BEFORE stopping VulkanSyncThread so
        // aborted VkFence destruction never violates VUID-vkDestroyFence-fence-01120.
        if (impl_->device != VK_NULL_HANDLE && impl_->vk.vkDeviceWaitIdle != nullptr) {
            std::lock_guard q_lock(impl_->queue_mutex);
            (void)impl_->vk.vkDeviceWaitIdle(impl_->device);
        }
    }

    if (impl_->sync_thread) {
        impl_->sync_thread->stop();
    }

    {
        std::lock_guard lock(impl_->cb_mutex);
        for (auto& [id, cb] : impl_->color_buffers) {
            impl_->release_color_buffer_handles(cb, live_vk_handles_);
        }
        impl_->color_buffers.clear();
    }

    if (impl_->device != VK_NULL_HANDLE) {
        if (impl_->pipeline_cache != VK_NULL_HANDLE) {
            if (!impl_->shader_cache_dir.empty() && impl_->vkGetPipelineCacheData != nullptr) {
                size_t data_size = 0u;
                if (impl_->vkGetPipelineCacheData(impl_->device, impl_->pipeline_cache, &data_size, nullptr) ==
                        VK_SUCCESS &&
                    data_size >= 32u && data_size <= impl_->shader_cache_max_bytes) {
                    std::vector<uint8_t> blob(data_size);
                    if (impl_->vkGetPipelineCacheData(
                            impl_->device, impl_->pipeline_cache, &data_size, blob.data()) == VK_SUCCESS &&
                        data_size >= 32u) {
                        blob.resize(data_size);
                        if (write_file_atomic(impl_->shader_cache_dir / "vk_pipeline_cache.bin", blob)) {
                            pipeline_cache_bytes_.store(blob.size(), std::memory_order_release);
                        }
                    }
                }
            }
            if (impl_->vkDestroyPipelineCache != nullptr) {
                impl_->vkDestroyPipelineCache(impl_->device, impl_->pipeline_cache, nullptr);
            }
            impl_->pipeline_cache = VK_NULL_HANDLE;
        }
        if (impl_->cmd_pool != VK_NULL_HANDLE && impl_->vk.vkDestroyCommandPool != nullptr) {
            impl_->vk.vkDestroyCommandPool(impl_->device, impl_->cmd_pool, nullptr);
            impl_->cmd_pool = VK_NULL_HANDLE;
        }
        if (impl_->render_pass != VK_NULL_HANDLE && impl_->vk.vkDestroyRenderPass != nullptr) {
            impl_->vk.vkDestroyRenderPass(impl_->device, impl_->render_pass, nullptr);
            impl_->render_pass = VK_NULL_HANDLE;
        }
        if (impl_->vk.vkDestroyDevice != nullptr) {
            impl_->vk.vkDestroyDevice(impl_->device, nullptr);
        }
        impl_->device = VK_NULL_HANDLE;
    }

    if (impl_->instance != VK_NULL_HANDLE && impl_->vk.vkDestroyInstance != nullptr) {
        impl_->vk.vkDestroyInstance(impl_->instance, nullptr);
        impl_->instance = VK_NULL_HANDLE;
    }

    transcoder_.reset();
    compute_context_.Reset();
    compute_device_.Reset();
    ui_device_.Reset();
}

std::expected<std::unique_ptr<VulkanBackend>, std::string> VulkanBackend::create(
    ID3D11Device* ui_device,
    LUID adapter_luid,
    FramePresenter* presenter,
    qiv::devices::QivAsgDevice* asg_device,
    const std::filesystem::path& shader_cache_dir,
    uint64_t shader_cache_max_bytes) {
    if (ui_device == nullptr) {
        return std::unexpected("VulkanBackend::create: null ID3D11Device");
    }
    if (adapter_luid.LowPart == 0 && adapter_luid.HighPart == 0) {
        return std::unexpected("VulkanBackend::create: zero DXGI AdapterLuid");
    }

    HMODULE vk_mod = load_vulkan_dll();
    if (vk_mod == nullptr) {
        return std::unexpected("VulkanBackend::create: vulkan-1.dll not found");
    }

    auto backend = std::unique_ptr<VulkanBackend>(new VulkanBackend());
    backend->ui_device_ = ui_device;
    backend->presenter_ = presenter;
    backend->asg_device_.store(asg_device, std::memory_order_release);

    auto& vk = backend->impl_->vk;
    auto* raw_gipa = reinterpret_cast<void*>(GetProcAddress(vk_mod, "vkGetInstanceProcAddr"));
    vk.vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(raw_gipa);
    if (vk.vkGetInstanceProcAddr == nullptr) {
        return std::unexpected("VulkanBackend::create: vkGetInstanceProcAddr missing");
    }

    vk.vkEnumerateInstanceVersion = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
        vk.vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion"));
    vk.vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(
        vk.vkGetInstanceProcAddr(nullptr, "vkCreateInstance"));
    if (vk.vkCreateInstance == nullptr) {
        return std::unexpected("VulkanBackend::create: vkCreateInstance missing");
    }

    uint32_t loader_ver = VK_API_VERSION_1_0;
    if (vk.vkEnumerateInstanceVersion != nullptr) {
        (void)vk.vkEnumerateInstanceVersion(&loader_ver);
    }
    if (loader_ver < VK_API_VERSION_1_1) {
        return std::unexpected("VulkanBackend::create: Vulkan loader < 1.1");
    }

    const uint32_t target_api = std::min(loader_ver, VK_API_VERSION_1_3);
    VkApplicationInfo app_info{};
    app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app_info.pApplicationName = "QivPlayer";
    app_info.applicationVersion = VK_MAKE_VERSION(0, 5, 0);
    app_info.pEngineName = "QivPlayer";
    app_info.engineVersion = VK_MAKE_VERSION(0, 5, 0);
    app_info.apiVersion = target_api;

    VkInstanceCreateInfo inst_ci{};
    inst_ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    inst_ci.pApplicationInfo = &app_info;

    VkResult res = vk.vkCreateInstance(&inst_ci, nullptr, &backend->impl_->instance);
    if (res != VK_SUCCESS || backend->impl_->instance == VK_NULL_HANDLE) {
        return std::unexpected(format_vk_err("vkCreateInstance", res));
    }
    if (!vk.load_instance(backend->impl_->instance)) {
        return std::unexpected("VulkanBackend::create: failed loading Vulkan instance dispatch table");
    }

    uint32_t phys_count = 0u;
    res = vk.vkEnumeratePhysicalDevices(backend->impl_->instance, &phys_count, nullptr);
    if (res != VK_SUCCESS || phys_count == 0u) {
        return std::unexpected("VulkanBackend::create: no Vulkan physical devices");
    }
    std::vector<VkPhysicalDevice> phys_devices(phys_count);
    res = vk.vkEnumeratePhysicalDevices(backend->impl_->instance, &phys_count, phys_devices.data());
    if (res != VK_SUCCESS) {
        return std::unexpected(format_vk_err("vkEnumeratePhysicalDevices", res));
    }

    for (VkPhysicalDevice pd : phys_devices) {
        VkPhysicalDeviceIDProperties id_props{};
        id_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
        VkPhysicalDeviceProperties2 props2{};
        props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props2.pNext = &id_props;
        vk.vkGetPhysicalDeviceProperties2(pd, &props2);
        if (id_props.deviceLUIDValid == VK_TRUE &&
            std::memcmp(id_props.deviceLUID, &adapter_luid, sizeof(LUID)) == 0) {
            backend->impl_->physical_device = pd;
            backend->impl_->phys_vendor_id = props2.properties.vendorID;
            backend->impl_->phys_device_id = props2.properties.deviceID;
            std::memcpy(
                backend->impl_->pipeline_cache_uuid.data(),
                props2.properties.pipelineCacheUUID,
                backend->impl_->pipeline_cache_uuid.size());
            backend->device_name_ = props2.properties.deviceName;
            backend->api_version_ = props2.properties.apiVersion;
            break;
        }
    }
    if (backend->impl_->physical_device == VK_NULL_HANDLE) {
        return std::unexpected("VulkanBackend::create: no Vulkan physical device matches DXGI AdapterLuid");
    }

    uint32_t ext_count = 0u;
    res = vk.vkEnumerateDeviceExtensionProperties(backend->impl_->physical_device, nullptr, &ext_count, nullptr);
    if (res != VK_SUCCESS) {
        return std::unexpected(format_vk_err("vkEnumerateDeviceExtensionProperties", res));
    }
    std::vector<VkExtensionProperties> exts(ext_count);
    (void)vk.vkEnumerateDeviceExtensionProperties(backend->impl_->physical_device, nullptr, &ext_count, exts.data());
    auto has_ext = [&](const char* name) {
        return std::any_of(exts.begin(), exts.end(), [&](const VkExtensionProperties& e) {
            return std::strcmp(e.extensionName, name) == 0;
        });
    };
    if (!has_ext(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME) ||
        !has_ext(VK_KHR_WIN32_KEYED_MUTEX_EXTENSION_NAME)) {
        return std::unexpected(
            "VulkanBackend::create: device lacks VK_KHR_external_memory_win32 or VK_KHR_win32_keyed_mutex");
    }

    uint32_t q_count = 0u;
    vk.vkGetPhysicalDeviceQueueFamilyProperties(backend->impl_->physical_device, &q_count, nullptr);
    std::vector<VkQueueFamilyProperties> q_props(q_count);
    vk.vkGetPhysicalDeviceQueueFamilyProperties(backend->impl_->physical_device, &q_count, q_props.data());
    for (uint32_t i = 0u; i < q_count; ++i) {
        if ((q_props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0u) {
            backend->impl_->graphics_queue_family = i;
            break;
        }
    }
    if (backend->impl_->graphics_queue_family == UINT32_MAX) {
        return std::unexpected("VulkanBackend::create: no graphics queue family");
    }

    const char* enabled_exts[] = {
        VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
        VK_KHR_WIN32_KEYED_MUTEX_EXTENSION_NAME,
    };
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo q_ci{};
    q_ci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    q_ci.queueFamilyIndex = backend->impl_->graphics_queue_family;
    q_ci.queueCount = 1u;
    q_ci.pQueuePriorities = &priority;

    VkDeviceCreateInfo dev_ci{};
    dev_ci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dev_ci.queueCreateInfoCount = 1u;
    dev_ci.pQueueCreateInfos = &q_ci;
    dev_ci.enabledExtensionCount = static_cast<uint32_t>(std::size(enabled_exts));
    dev_ci.ppEnabledExtensionNames = enabled_exts;

    res = vk.vkCreateDevice(backend->impl_->physical_device, &dev_ci, nullptr, &backend->impl_->device);
    if (res != VK_SUCCESS || backend->impl_->device == VK_NULL_HANDLE) {
        return std::unexpected(format_vk_err("vkCreateDevice", res));
    }
    if (!vk.load_device(backend->impl_->device)) {
        return std::unexpected("VulkanBackend::create: failed loading Vulkan device dispatch table");
    }

    backend->impl_->shader_cache_dir = shader_cache_dir;
    const uint64_t clamped_cache_cap =
        (shader_cache_max_bytes > 0ULL)
            ? std::clamp<uint64_t>(shader_cache_max_bytes, 16ULL * 1024ULL * 1024ULL, 512ULL * 1024ULL * 1024ULL)
            : (64ULL * 1024ULL * 1024ULL);
    backend->impl_->shader_cache_max_bytes = static_cast<size_t>(clamped_cache_cap);
    backend->impl_->vkCreatePipelineCache = reinterpret_cast<PFN_vkCreatePipelineCache>(
        vk.vkGetDeviceProcAddr(backend->impl_->device, "vkCreatePipelineCache"));
    backend->impl_->vkGetPipelineCacheData = reinterpret_cast<PFN_vkGetPipelineCacheData>(
        vk.vkGetDeviceProcAddr(backend->impl_->device, "vkGetPipelineCacheData"));
    backend->impl_->vkDestroyPipelineCache = reinterpret_cast<PFN_vkDestroyPipelineCache>(
        vk.vkGetDeviceProcAddr(backend->impl_->device, "vkDestroyPipelineCache"));
    if (backend->impl_->vkCreatePipelineCache != nullptr) {
        std::vector<uint8_t> initial_cache;
        bool valid_initial = false;
        if (!shader_cache_dir.empty()) {
            const auto cache_path = shader_cache_dir / "vk_pipeline_cache.bin";
            auto candidate = read_file_bounded(cache_path, backend->impl_->shader_cache_max_bytes);
            if (validate_vk_pipeline_cache_header(
                    candidate,
                    backend->impl_->phys_vendor_id,
                    backend->impl_->phys_device_id,
                    backend->impl_->pipeline_cache_uuid)) {
                initial_cache = std::move(candidate);
                valid_initial = true;
            }
        }
        VkPipelineCacheCreateInfo pc_ci{};
        pc_ci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
        if (valid_initial && !initial_cache.empty()) {
            pc_ci.initialDataSize = initial_cache.size();
            pc_ci.pInitialData = initial_cache.data();
        }
        VkPipelineCache pc = VK_NULL_HANDLE;
        if (backend->impl_->vkCreatePipelineCache(backend->impl_->device, &pc_ci, nullptr, &pc) == VK_SUCCESS &&
            pc != VK_NULL_HANDLE) {
            backend->impl_->pipeline_cache = pc;
            if (valid_initial) {
                backend->pipeline_cache_loaded_.store(true, std::memory_order_release);
                backend->pipeline_cache_bytes_.store(initial_cache.size(), std::memory_order_release);
            }
        }
    }

    vk.vkGetDeviceQueue(backend->impl_->device, backend->impl_->graphics_queue_family, 0u, &backend->impl_->queue);

    // Reusable render pass strictly transitioning VK_IMAGE_LAYOUT_GENERAL -> COLOR_ATTACHMENT -> GENERAL (Pitfall #7).
    VkAttachmentDescription color_att{};
    color_att.format = VK_FORMAT_R8G8B8A8_UNORM;
    color_att.samples = VK_SAMPLE_COUNT_1_BIT;
    color_att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color_att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color_att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color_att.initialLayout = VK_IMAGE_LAYOUT_GENERAL;
    color_att.finalLayout = VK_IMAGE_LAYOUT_GENERAL;

    VkAttachmentReference color_ref{};
    color_ref.attachment = 0u;
    color_ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1u;
    subpass.pColorAttachments = &color_ref;

    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0u;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.srcAccessMask = 0u;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo rp_ci{};
    rp_ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rp_ci.attachmentCount = 1u;
    rp_ci.pAttachments = &color_att;
    rp_ci.subpassCount = 1u;
    rp_ci.pSubpasses = &subpass;
    rp_ci.dependencyCount = 1u;
    rp_ci.pDependencies = &dep;

    res = vk.vkCreateRenderPass(backend->impl_->device, &rp_ci, nullptr, &backend->impl_->render_pass);
    if (res != VK_SUCCESS) {
        return std::unexpected(format_vk_err("vkCreateRenderPass", res));
    }

    VkCommandPoolCreateInfo pool_ci{};
    pool_ci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool_ci.queueFamilyIndex = backend->impl_->graphics_queue_family;
    pool_ci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    res = vk.vkCreateCommandPool(backend->impl_->device, &pool_ci, nullptr, &backend->impl_->cmd_pool);
    if (res != VK_SUCCESS) {
        return std::unexpected(format_vk_err("vkCreateCommandPool", res));
    }

    // Start dedicated VulkanSyncThread (zero vkQueueWaitIdle).
    VulkanBackend* raw = backend.get();
    backend->impl_->sync_thread = std::make_unique<VulkanSyncThread>(
        /*wait_hook=*/[raw](uint64_t fence_raw, uint64_t timeout_ns) -> int32_t {
            const auto fence = reinterpret_cast<VkFence>(static_cast<uintptr_t>(fence_raw));
            return static_cast<int32_t>(raw->impl_->vk.vkWaitForFences(
                raw->impl_->device, 1u, &fence, VK_TRUE, timeout_ns));
        },
        /*destroy_hook=*/[raw](uint64_t fence_raw) {
            const auto fence = reinterpret_cast<VkFence>(static_cast<uintptr_t>(fence_raw));
            if (fence != VK_NULL_HANDLE && raw->impl_->vk.vkDestroyFence != nullptr) {
                raw->impl_->vk.vkDestroyFence(raw->impl_->device, fence, nullptr);
                raw->live_vk_handles_.fetch_sub(1u, std::memory_order_relaxed);
            }
        },
        /*signal_irq_fn=*/[raw](uint64_t sync_id) {
            if (auto* asg = raw->asg_device_.load(std::memory_order_acquire)) {
                asg->signal_sync_irq(sync_id);
            }
        });

    // Optional dedicated compute D3D11 device on the same adapter for ASTC/ETC2 -> BC1/BC3/BC7.
    Microsoft::WRL::ComPtr<IDXGIDevice> ui_dxgi;
    Microsoft::WRL::ComPtr<IDXGIAdapter> ui_adapter;
    if (SUCCEEDED(ui_device->QueryInterface(IID_PPV_ARGS(&ui_dxgi))) &&
        SUCCEEDED(ui_dxgi->GetAdapter(&ui_adapter))) {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        D3D_FEATURE_LEVEL obtained = D3D_FEATURE_LEVEL_11_0;
        if (SUCCEEDED(D3D11CreateDevice(
                ui_adapter.Get(),
                D3D_DRIVER_TYPE_UNKNOWN,
                nullptr,
                0u,
                levels,
                static_cast<UINT>(std::size(levels)),
                D3D11_SDK_VERSION,
                &backend->compute_device_,
                &obtained,
                &backend->compute_context_)) &&
            backend->compute_device_ != nullptr) {
            if (auto tc = TextureTranscoder::create(backend->compute_device_.Get()); tc.has_value()) {
                backend->transcoder_ = std::move(*tc);
            }
        }
    }

    return backend;
}

qiv::devices::RenderSessionFactory VulkanBackend::create_session_factory(AngleBackend* angle_fallback) {
    qiv::devices::RenderSessionFactory angle_factory =
        (angle_fallback != nullptr) ? angle_fallback->create_session_factory() : nullptr;
    return [this, angle_factory](uint32_t ctx_id) -> std::unique_ptr<qiv::devices::IAsgContextHandler> {
        auto fallback = angle_factory ? angle_factory(ctx_id) : nullptr;
        return std::make_unique<VulkanAsgSession>(*this, std::move(fallback));
    };
}

std::expected<uint32_t, std::string> VulkanBackend::create_shared_color_buffer(
    uint32_t width,
    uint32_t height) {
    if (width == 0u || height == 0u || width > kMaxDimension || height > kMaxDimension) {
        return std::unexpected("VulkanBackend::create_shared_color_buffer: invalid dimensions");
    }
    if (!impl_) {
        return std::unexpected("VulkanBackend::create_shared_color_buffer: backend not initialized");
    }
    std::lock_guard lifecycle_lock(impl_->lifecycle_mutex);
    if (impl_->shut_down.load(std::memory_order_acquire) || impl_->device == VK_NULL_HANDLE || !ui_device_) {
        return std::unexpected("VulkanBackend::create_shared_color_buffer: backend not initialized");
    }

    {
        std::lock_guard lock(impl_->cb_mutex);
        if (impl_->color_buffers.size() >= kMaxSharedColorBuffers) {
            return std::unexpected("VulkanBackend::create_shared_color_buffer: ColorBuffer limit reached");
        }
    }

    Impl::SharedColorBuffer cb{};
    cb.width = width;
    cb.height = height;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1u;
    desc.ArraySize = 1u;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc = {1u, 0u};
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

    HRESULT hr = ui_device_->CreateTexture2D(&desc, nullptr, &cb.d3d_texture);
    if (FAILED(hr) || !cb.d3d_texture) {
        return std::unexpected(format_hr_err("CreateTexture2D(DXGI shared)", hr));
    }
    hr = ui_device_->CreateShaderResourceView(cb.d3d_texture.Get(), nullptr, &cb.d3d_srv);
    if (FAILED(hr) || !cb.d3d_srv) {
        return std::unexpected(format_hr_err("CreateShaderResourceView(DXGI shared)", hr));
    }
    hr = cb.d3d_texture.As(&cb.keyed_mutex);
    if (FAILED(hr) || !cb.keyed_mutex) {
        return std::unexpected(format_hr_err("QueryInterface(IDXGIKeyedMutex)", hr));
    }

    Microsoft::WRL::ComPtr<IDXGIResource1> dxgi_res1;
    hr = cb.d3d_texture.As(&dxgi_res1);
    if (FAILED(hr) || !dxgi_res1) {
        return std::unexpected(format_hr_err("QueryInterface(IDXGIResource1)", hr));
    }
    HANDLE nt_handle = nullptr;
    hr = dxgi_res1->CreateSharedHandle(
        nullptr,
        DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
        nullptr,
        &nt_handle);
    if (FAILED(hr) || nt_handle == nullptr) {
        return std::unexpected(format_hr_err("CreateSharedHandle", hr));
    }

    auto cleanup_on_fail = [&]() {
        if (nt_handle != nullptr) {
            CloseHandle(nt_handle);
            nt_handle = nullptr;
        }
        impl_->release_color_buffer_handles(cb, live_vk_handles_);
    };

    auto& vk = impl_->vk;
    VkMemoryWin32HandlePropertiesKHR handle_props{};
    handle_props.sType = VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR;
    VkResult res = vk.vkGetMemoryWin32HandlePropertiesKHR(
        impl_->device,
        VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT,
        nt_handle,
        &handle_props);
    if (res != VK_SUCCESS || handle_props.memoryTypeBits == 0u) {
        cleanup_on_fail();
        return std::unexpected(format_vk_err("vkGetMemoryWin32HandlePropertiesKHR", res));
    }

    VkExternalMemoryImageCreateInfo ext_img_ci{};
    ext_img_ci.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    ext_img_ci.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;

    VkImageCreateInfo img_ci{};
    img_ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    img_ci.pNext = &ext_img_ci;
    img_ci.imageType = VK_IMAGE_TYPE_2D;
    img_ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    img_ci.extent = {width, height, 1u};
    img_ci.mipLevels = 1u;
    img_ci.arrayLayers = 1u;
    img_ci.samples = VK_SAMPLE_COUNT_1_BIT;
    img_ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    img_ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    img_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    // Vulkan requires UNDEFINED at vkCreateImage; all runtime transitions use VK_IMAGE_LAYOUT_GENERAL.
    img_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    res = vk.vkCreateImage(impl_->device, &img_ci, nullptr, &cb.vk_image);
    if (res != VK_SUCCESS || cb.vk_image == VK_NULL_HANDLE) {
        cleanup_on_fail();
        return std::unexpected(format_vk_err("vkCreateImage", res));
    }
    live_vk_handles_.fetch_add(1u, std::memory_order_relaxed);

    VkMemoryRequirements mem_reqs{};
    vk.vkGetImageMemoryRequirements(impl_->device, cb.vk_image, &mem_reqs);
    VkPhysicalDeviceMemoryProperties phys_mem{};
    vk.vkGetPhysicalDeviceMemoryProperties(impl_->physical_device, &phys_mem);
    const uint32_t valid_bits = mem_reqs.memoryTypeBits & handle_props.memoryTypeBits;
    uint32_t mem_type = UINT32_MAX;
    for (uint32_t i = 0u; i < phys_mem.memoryTypeCount; ++i) {
        if ((valid_bits & (1u << i)) != 0u) {
            mem_type = i;
            break;
        }
    }
    if (mem_type == UINT32_MAX) {
        cleanup_on_fail();
        return std::unexpected("VulkanBackend: no compatible memory type for imported DXGI NT handle");
    }

    VkMemoryDedicatedAllocateInfo dedicated_ai{};
    dedicated_ai.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated_ai.image = cb.vk_image;

    VkImportMemoryWin32HandleInfoKHR import_info{};
    import_info.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR;
    import_info.pNext = &dedicated_ai;
    import_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
    import_info.handle = nt_handle;

    VkMemoryAllocateInfo mem_ai{};
    mem_ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mem_ai.pNext = &import_info;
    mem_ai.allocationSize = mem_reqs.size;
    mem_ai.memoryTypeIndex = mem_type;

    res = vk.vkAllocateMemory(impl_->device, &mem_ai, nullptr, &cb.vk_memory);
    CloseHandle(nt_handle);
    nt_handle = nullptr;
    if (res != VK_SUCCESS || cb.vk_memory == VK_NULL_HANDLE) {
        cleanup_on_fail();
        return std::unexpected(format_vk_err("vkAllocateMemory(import NT handle)", res));
    }
    live_vk_handles_.fetch_add(1u, std::memory_order_relaxed);

    res = vk.vkBindImageMemory(impl_->device, cb.vk_image, cb.vk_memory, 0u);
    if (res != VK_SUCCESS) {
        cleanup_on_fail();
        return std::unexpected(format_vk_err("vkBindImageMemory", res));
    }

    VkImageViewCreateInfo view_ci{};
    view_ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view_ci.image = cb.vk_image;
    view_ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    view_ci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    res = vk.vkCreateImageView(impl_->device, &view_ci, nullptr, &cb.vk_view);
    if (res != VK_SUCCESS || cb.vk_view == VK_NULL_HANDLE) {
        cleanup_on_fail();
        return std::unexpected(format_vk_err("vkCreateImageView", res));
    }
    live_vk_handles_.fetch_add(1u, std::memory_order_relaxed);

    VkFramebufferCreateInfo fb_ci{};
    fb_ci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fb_ci.renderPass = impl_->render_pass;
    fb_ci.attachmentCount = 1u;
    fb_ci.pAttachments = &cb.vk_view;
    fb_ci.width = width;
    fb_ci.height = height;
    fb_ci.layers = 1u;
    res = vk.vkCreateFramebuffer(impl_->device, &fb_ci, nullptr, &cb.vk_fb);
    if (res != VK_SUCCESS || cb.vk_fb == VK_NULL_HANDLE) {
        cleanup_on_fail();
        return std::unexpected(format_vk_err("vkCreateFramebuffer", res));
    }
    live_vk_handles_.fetch_add(1u, std::memory_order_relaxed);

    std::lock_guard lock(impl_->cb_mutex);
    const uint32_t id = impl_->next_cb_id++;
    impl_->color_buffers.emplace(id, std::move(cb));
    return id;
}

void VulkanBackend::destroy_shared_color_buffer(uint32_t color_buffer_id) noexcept {
    if (!impl_) {
        return;
    }
    Impl::SharedColorBuffer cb{};
    {
        std::lock_guard lock(impl_->cb_mutex);
        auto it = impl_->color_buffers.find(color_buffer_id);
        if (it == impl_->color_buffers.end()) {
            return;
        }
        cb = std::move(it->second);
        impl_->color_buffers.erase(it);
    }
    if (cb.last_submitted_serial != 0ULL && impl_->sync_thread) {
        (void)impl_->sync_thread->wait_for_serial(cb.last_submitted_serial, 2000u);
    }
    impl_->release_color_buffer_handles(cb, live_vk_handles_);
}

std::expected<uint64_t, std::string> VulkanBackend::submit_split_clear_and_present(
    uint32_t color_buffer_id,
    const float top_rgba[4],
    const float bottom_rgba[4],
    uint64_t sync_id) {
    if (!impl_) {
        return std::unexpected("VulkanBackend::submit_split_clear_and_present: backend not initialized");
    }
    std::lock_guard lifecycle_lock(impl_->lifecycle_mutex);
    if (impl_->shut_down.load(std::memory_order_acquire) || impl_->device == VK_NULL_HANDLE || !impl_->sync_thread) {
        return std::unexpected("VulkanBackend::submit_split_clear_and_present: backend not initialized");
    }
    if (top_rgba == nullptr || bottom_rgba == nullptr) {
        return std::unexpected("VulkanBackend::submit_split_clear_and_present: null clear colors");
    }

    VkImage vk_image = VK_NULL_HANDLE;
    VkDeviceMemory vk_memory = VK_NULL_HANDLE;
    VkFramebuffer vk_fb = VK_NULL_HANDLE;
    uint32_t width = 0u;
    uint32_t height = 0u;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> d3d_tex;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> d3d_srv;
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyed_mutex;

    const uint64_t serial = next_serial_.fetch_add(1ULL, std::memory_order_relaxed);
    {
        std::lock_guard lock(impl_->cb_mutex);
        auto it = impl_->color_buffers.find(color_buffer_id);
        if (it == impl_->color_buffers.end()) {
            return std::unexpected("VulkanBackend::submit_split_clear_and_present: unknown ColorBuffer");
        }
        auto& cb = it->second;
        vk_image = cb.vk_image;
        vk_memory = cb.vk_memory;
        vk_fb = cb.vk_fb;
        width = cb.width;
        height = cb.height;
        d3d_tex = cb.d3d_texture;
        d3d_srv = cb.d3d_srv;
        keyed_mutex = cb.keyed_mutex;
        cb.last_submitted_serial = serial;
    }

    auto& vk = impl_->vk;
    auto free_cmd_buf = [this](VkCommandBuffer buf) {
        if (buf == VK_NULL_HANDLE) {
            return;
        }
        std::lock_guard pool_lock(impl_->cmd_pool_mutex);
        if (impl_->device != VK_NULL_HANDLE && impl_->cmd_pool != VK_NULL_HANDLE &&
            impl_->vk.vkFreeCommandBuffers != nullptr) {
            impl_->vk.vkFreeCommandBuffers(impl_->device, impl_->cmd_pool, 1u, &buf);
        }
        live_vk_handles_.fetch_sub(1u, std::memory_order_relaxed);
    };

    VkCommandBuffer cmd_buf = VK_NULL_HANDLE;
    VkResult res = VK_SUCCESS;
    {
        // Hold cmd_pool_mutex across allocate + record + end so VulkanSyncThread's
        // vkFreeCommandBuffers never violates VkCommandPool external synchronization.
        std::lock_guard pool_lock(impl_->cmd_pool_mutex);
        VkCommandBufferAllocateInfo cb_ai{};
        cb_ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cb_ai.commandPool = impl_->cmd_pool;
        cb_ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cb_ai.commandBufferCount = 1u;
        res = vk.vkAllocateCommandBuffers(impl_->device, &cb_ai, &cmd_buf);
        if (res != VK_SUCCESS || cmd_buf == VK_NULL_HANDLE) {
            return std::unexpected(format_vk_err("vkAllocateCommandBuffers", res));
        }
        live_vk_handles_.fetch_add(1u, std::memory_order_relaxed);

        VkCommandBufferBeginInfo begin_info{};
        begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        res = vk.vkBeginCommandBuffer(cmd_buf, &begin_info);
        if (res != VK_SUCCESS) {
            vk.vkFreeCommandBuffers(impl_->device, impl_->cmd_pool, 1u, &cmd_buf);
            live_vk_handles_.fetch_sub(1u, std::memory_order_relaxed);
            return std::unexpected(format_vk_err("vkBeginCommandBuffer", res));
        }

        // External acquire strictly from VK_IMAGE_LAYOUT_GENERAL (Pitfall #7).
        VkImageMemoryBarrier acquire_barrier{};
        acquire_barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        acquire_barrier.srcAccessMask = 0u;
        acquire_barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        acquire_barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        acquire_barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        acquire_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        acquire_barrier.dstQueueFamilyIndex = impl_->graphics_queue_family;
        acquire_barrier.image = vk_image;
        acquire_barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        vk.vkCmdPipelineBarrier(
            cmd_buf,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            0u,
            0u, nullptr,
            0u, nullptr,
            1u, &acquire_barrier);

        VkRenderPassBeginInfo rp_begin{};
        rp_begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rp_begin.renderPass = impl_->render_pass;
        rp_begin.framebuffer = vk_fb;
        rp_begin.renderArea = {{0, 0}, {width, height}};
        vk.vkCmdBeginRenderPass(cmd_buf, &rp_begin, VK_SUBPASS_CONTENTS_INLINE);

        const uint32_t top_h = height / 2u;
        const uint32_t bot_h = height - top_h;

        VkClearAttachment top_att{};
        top_att.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        top_att.colorAttachment = 0u;
        std::memcpy(top_att.clearValue.color.float32, top_rgba, 4u * sizeof(float));
        VkClearRect top_rect{{{0, 0}, {width, top_h}}, 0u, 1u};
        vk.vkCmdClearAttachments(cmd_buf, 1u, &top_att, 1u, &top_rect);

        VkClearAttachment bot_att{};
        bot_att.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bot_att.colorAttachment = 0u;
        std::memcpy(bot_att.clearValue.color.float32, bottom_rgba, 4u * sizeof(float));
        VkClearRect bot_rect{{{0, static_cast<int32_t>(top_h)}, {width, bot_h}}, 0u, 1u};
        vk.vkCmdClearAttachments(cmd_buf, 1u, &bot_att, 1u, &bot_rect);

        vk.vkCmdEndRenderPass(cmd_buf);

        // External release back to D3D11 in VK_IMAGE_LAYOUT_GENERAL.
        VkImageMemoryBarrier release_barrier{};
        release_barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        release_barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        release_barrier.dstAccessMask = 0u;
        release_barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        release_barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        release_barrier.srcQueueFamilyIndex = impl_->graphics_queue_family;
        release_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        release_barrier.image = vk_image;
        release_barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        vk.vkCmdPipelineBarrier(
            cmd_buf,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            0u,
            0u, nullptr,
            0u, nullptr,
            1u, &release_barrier);

        res = vk.vkEndCommandBuffer(cmd_buf);
        if (res != VK_SUCCESS) {
            vk.vkFreeCommandBuffers(impl_->device, impl_->cmd_pool, 1u, &cmd_buf);
            live_vk_handles_.fetch_sub(1u, std::memory_order_relaxed);
            return std::unexpected(format_vk_err("vkEndCommandBuffer", res));
        }
    }

    VkFenceCreateInfo fence_ci{};
    fence_ci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    res = vk.vkCreateFence(impl_->device, &fence_ci, nullptr, &fence);
    if (res != VK_SUCCESS || fence == VK_NULL_HANDLE) {
        free_cmd_buf(cmd_buf);
        return std::unexpected(format_vk_err("vkCreateFence", res));
    }
    live_vk_handles_.fetch_add(1u, std::memory_order_relaxed);

    const uint64_t acquire_key = 0ULL;
    const uint32_t acquire_timeout_ms = 1000u;
    const uint64_t release_key = 0ULL;
    VkWin32KeyedMutexAcquireReleaseInfoKHR km_info{};
    km_info.sType = VK_STRUCTURE_TYPE_WIN32_KEYED_MUTEX_ACQUIRE_RELEASE_INFO_KHR;
    km_info.acquireCount = 1u;
    km_info.pAcquireSyncs = &vk_memory;
    km_info.pAcquireKeys = &acquire_key;
    km_info.pAcquireTimeouts = &acquire_timeout_ms;
    km_info.releaseCount = 1u;
    km_info.pReleaseSyncs = &vk_memory;
    km_info.pReleaseKeys = &release_key;

    VkSubmitInfo submit_info{};
    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit_info.pNext = &km_info;
    submit_info.commandBufferCount = 1u;
    submit_info.pCommandBuffers = &cmd_buf;

    {
        std::lock_guard q_lock(impl_->queue_mutex);
        res = vk.vkQueueSubmit(impl_->queue, 1u, &submit_info, fence);
    }
    if (res != VK_SUCCESS) {
        vk.vkDestroyFence(impl_->device, fence, nullptr);
        live_vk_handles_.fetch_sub(1u, std::memory_order_relaxed);
        free_cmd_buf(cmd_buf);
        return std::unexpected(format_vk_err("vkQueueSubmit", res));
    }

    const uint64_t fence_raw = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fence));
    auto abort_free_cmd = [this, cmd_buf]() {
        std::lock_guard pool_lock(impl_->cmd_pool_mutex);
        if (impl_->device != VK_NULL_HANDLE && impl_->cmd_pool != VK_NULL_HANDLE &&
            impl_->vk.vkFreeCommandBuffers != nullptr) {
            impl_->vk.vkFreeCommandBuffers(impl_->device, impl_->cmd_pool, 1u, &cmd_buf);
        }
        live_vk_handles_.fetch_sub(1u, std::memory_order_relaxed);
    };
    const bool enqueued = impl_->sync_thread->enqueue_fence_raw(
        fence_raw,
        sync_id,
        serial,
        [this, cmd_buf, d3d_tex, d3d_srv, keyed_mutex, width, height]() {
            {
                std::lock_guard pool_lock(impl_->cmd_pool_mutex);
                if (impl_->device != VK_NULL_HANDLE && impl_->cmd_pool != VK_NULL_HANDLE &&
                    impl_->vk.vkFreeCommandBuffers != nullptr) {
                    impl_->vk.vkFreeCommandBuffers(impl_->device, impl_->cmd_pool, 1u, &cmd_buf);
                }
                live_vk_handles_.fetch_sub(1u, std::memory_order_relaxed);
            }
            if (presenter_ != nullptr) {
                PublishedFrame frame{};
                frame.srv = d3d_srv;
                frame.texture = d3d_tex;
                frame.keyed_mutex = keyed_mutex;
                frame.width = width;
                frame.height = height;
                frame.frame_seq = frame_seq_.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
                frame.y_inverted = false;
                presenter_->publish(std::move(frame));
            }
        },
        /*destroy_fence_on_done=*/true,
        std::move(abort_free_cmd));

    if (!enqueued) {
        // Fallback cleanup if SyncThread was stopping concurrently.
        (void)vk.vkWaitForFences(impl_->device, 1u, &fence, VK_TRUE, 1000ULL * 1000ULL * 1000ULL);
        vk.vkDestroyFence(impl_->device, fence, nullptr);
        live_vk_handles_.fetch_sub(1u, std::memory_order_relaxed);
        free_cmd_buf(cmd_buf);
        return std::unexpected("VulkanBackend: SyncThread rejected fence (shutting down)");
    }

    return serial;
}

bool VulkanBackend::process_vk_wire_packet(
    const uint8_t* data,
    size_t len,
    uint64_t& out_serial) {
    QivVkPacketHeader hdr{};
    if (!validate_vk_packet_header(data, len, hdr)) {
        return false;
    }
    out_serial = next_serial_.fetch_add(1ULL, std::memory_order_relaxed);
    if (hdr.sync_id != 0ULL) {
        if (auto* asg = asg_device_.load(std::memory_order_acquire)) {
            asg->signal_sync_irq(hdr.sync_id);
        }
    }
    return true;
}

bool VulkanBackend::wait_for_completed_serial(uint64_t serial, uint32_t timeout_ms) const noexcept {
    return impl_ && impl_->sync_thread && impl_->sync_thread->wait_for_serial(serial, timeout_ms);
}

uint64_t VulkanBackend::completed_serial() const noexcept {
    return (impl_ && impl_->sync_thread) ? impl_->sync_thread->completed_serial() : 0ULL;
}

size_t VulkanBackend::active_color_buffer_count() const noexcept {
    if (!impl_) {
        return 0u;
    }
    std::lock_guard lock(impl_->cb_mutex);
    return impl_->color_buffers.size();
}

std::string VulkanBackend::renderer_label() const {
    const uint32_t major = VK_API_VERSION_MAJOR(api_version_);
    const uint32_t minor = VK_API_VERSION_MINOR(api_version_);
    char buf[256];
    std::snprintf(
        buf,
        sizeof(buf),
        "Native Vulkan %u.%u (%s)",
        major,
        minor,
        device_name_.empty() ? "Unknown GPU" : device_name_.c_str());
    return std::string(buf);
}

} // namespace qiv::gfx
