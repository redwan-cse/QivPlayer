// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gfx/angle_backend.hpp"
#include "gfx/render_thread.hpp"

#include <d3d11_4.h>
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

namespace qiv::gfx {

static_assert(sizeof(VkImage) == sizeof(uint64_t));
static_assert(sizeof(VkDeviceMemory) == sizeof(uint64_t));

struct AngleBackend::AngleVulkanState {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queue_family_index = 0u;
    VkPhysicalDeviceMemoryProperties mem_props{};
    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd_buf = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;

    PFN_vkGetInstanceProcAddr gipa = nullptr;
    PFN_vkGetDeviceProcAddr gdpa = nullptr;
    PFN_vkGetPhysicalDeviceProperties2 get_phys_props2 = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties get_phys_mem_props = nullptr;
    PFN_vkGetMemoryWin32HandlePropertiesKHR get_win32_handle_props = nullptr;
    PFN_vkCreateImage create_image = nullptr;
    PFN_vkDestroyImage destroy_image = nullptr;
    PFN_vkGetImageMemoryRequirements get_img_mem_reqs = nullptr;
    PFN_vkAllocateMemory alloc_mem = nullptr;
    PFN_vkFreeMemory free_mem = nullptr;
    PFN_vkBindImageMemory bind_img_mem = nullptr;
    PFN_vkCreateCommandPool create_cmd_pool = nullptr;
    PFN_vkDestroyCommandPool destroy_cmd_pool = nullptr;
    PFN_vkAllocateCommandBuffers alloc_cmd_bufs = nullptr;
    PFN_vkResetCommandBuffer reset_cmd_buf = nullptr;
    PFN_vkBeginCommandBuffer begin_cmd_buf = nullptr;
    PFN_vkEndCommandBuffer end_cmd_buf = nullptr;
    PFN_vkCmdPipelineBarrier cmd_barrier = nullptr;
    PFN_vkCmdCopyImage cmd_copy_image = nullptr;
    PFN_vkCreateFence create_fence = nullptr;
    PFN_vkDestroyFence destroy_fence = nullptr;
    PFN_vkResetFences reset_fences = nullptr;
    PFN_vkWaitForFences wait_fences = nullptr;
    PFN_vkQueueSubmit queue_submit = nullptr;
    PFN_vkQueueWaitIdle queue_wait_idle = nullptr;

    std::mutex xfer_mutex;
    bool xfer_in_flight = false;
    std::mutex retire_mutex;
    std::vector<std::pair<VkImage, VkDeviceMemory>> retired;
};

AngleBackend::VkImportedSurface::~VkImportedSurface() noexcept {
    if (owner != nullptr && (vk_image != 0ULL || vk_memory != 0ULL)) {
        owner->vk_retire_image_and_memory(vk_image, vk_memory);
        if (drain_on_destroy.load(std::memory_order_acquire)) {
            owner->vk_drain_retired_images(/*force_wait_idle=*/true);
        } else {
            owner->vk_maybe_drain_retired_images();
        }
    }
}

namespace {

template <typename Fn>
bool load_sym(HMODULE mod, const char* name, Fn& out) noexcept {
    FARPROC sym = GetProcAddress(mod, name);
    if (sym == nullptr) {
        return false;
    }
    const auto raw = reinterpret_cast<uintptr_t>(sym);
    out = reinterpret_cast<Fn>(raw);
    return true;
}

template <typename Fn>
bool load_egl_ext(void* (*get_proc)(const char*), const char* name, Fn& out) noexcept {
    if (get_proc == nullptr) {
        return false;
    }
    void* sym = get_proc(name);
    if (sym == nullptr) {
        return false;
    }
    out = reinterpret_cast<Fn>(sym);
    return true;
}

template <typename Fn>
bool load_gles_sym(HMODULE gles_mod, void* (*get_proc)(const char*), const char* name, Fn& out) noexcept {
    return load_sym(gles_mod, name, out) || load_egl_ext(get_proc, name, out);
}

std::filesystem::path executable_dir() {
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return {};
    }
    return std::filesystem::path(buf).parent_path();
}

void append_validated_dir(
    std::vector<std::filesystem::path>& dirs,
    const std::filesystem::path& candidate) {
    if (candidate.empty()) {
        return;
    }
    std::error_code ec;
    const auto canon = std::filesystem::weakly_canonical(candidate, ec);
    if (ec || !canon.is_absolute() || !std::filesystem::is_directory(canon, ec) || ec) {
        return;
    }
    if (std::ranges::find(dirs, canon) == dirs.end()) {
        dirs.push_back(canon);
    }
}

[[nodiscard]] HMODULE load_angle_dll(const std::filesystem::path& dir, const wchar_t* name) noexcept {
    if (dir.empty() || !dir.is_absolute() || name == nullptr) {
        return nullptr;
    }
    const std::filesystem::path full = dir / name;
    return ::LoadLibraryExW(
        full.c_str(),
        nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
}

std::string format_egl_err(const char* step, QivEglInt err) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s failed (EGL error 0x%04X)", step, static_cast<unsigned>(err));
    return std::string(buf);
}

VkImageCreateInfo make_cb_vk_image_create_info(uint32_t width, uint32_t height, const void* pnext = nullptr) noexcept {
    VkImageCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.pNext = pnext;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {width, height, 1u};
    ci.mipLevels = 1u;
    ci.arrayLayers = 1u;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
               VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    return ci;
}

VkImageLayout gl_layout_to_vk_layout(GLenum layout) noexcept {
    switch (layout) {
        case kGlLayoutGeneralExt:         return VK_IMAGE_LAYOUT_GENERAL;
        case kGlLayoutColorAttachmentExt: return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        case kGlLayoutShaderReadOnlyExt:  return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        case kGlLayoutTransferSrcExt:     return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        case kGlLayoutTransferDstExt:     return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        case 0u:                          return VK_IMAGE_LAYOUT_UNDEFINED;
        default:                          return VK_IMAGE_LAYOUT_GENERAL;
    }
}

bool resolve_vk_uuid_for_luid(LUID target_luid, std::array<uint8_t, 16>& out_uuid) noexcept {
    out_uuid.fill(0u);
    HMODULE vk_mod = ::LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (vk_mod == nullptr) {
        return false;
    }
    struct ModGuard {
        HMODULE m = nullptr;
        ~ModGuard() { if (m != nullptr) { ::FreeLibrary(m); } }
    } mod_guard{vk_mod};

    PFN_vkGetInstanceProcAddr gipa = nullptr;
    if (!load_sym(vk_mod, "vkGetInstanceProcAddr", gipa) || gipa == nullptr) {
        return false;
    }
    auto pfn_create_inst = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    if (pfn_create_inst == nullptr) {
        return false;
    }

    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "QivPlayerAngleProbe";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;

    VkInstance inst = VK_NULL_HANDLE;
    if (pfn_create_inst(&ici, nullptr, &inst) != VK_SUCCESS || inst == VK_NULL_HANDLE) {
        return false;
    }
    auto pfn_destroy_inst = reinterpret_cast<PFN_vkDestroyInstance>(gipa(inst, "vkDestroyInstance"));
    struct InstGuard {
        VkInstance i = VK_NULL_HANDLE;
        PFN_vkDestroyInstance fn = nullptr;
        ~InstGuard() { if (i != VK_NULL_HANDLE && fn != nullptr) { fn(i, nullptr); } }
    } inst_guard{inst, pfn_destroy_inst};

    auto pfn_enum_phys = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(inst, "vkEnumeratePhysicalDevices"));
    auto pfn_get_props2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(gipa(inst, "vkGetPhysicalDeviceProperties2"));
    if (pfn_enum_phys == nullptr || pfn_get_props2 == nullptr) {
        return false;
    }

    uint32_t count = 0u;
    if (pfn_enum_phys(inst, &count, nullptr) != VK_SUCCESS || count == 0u || count > 64u) {
        return false;
    }
    std::vector<VkPhysicalDevice> pds(count);
    if (pfn_enum_phys(inst, &count, pds.data()) != VK_SUCCESS) {
        return false;
    }
    for (VkPhysicalDevice pd : pds) {
        VkPhysicalDeviceIDProperties id_props{};
        id_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
        VkPhysicalDeviceProperties2 props2{};
        props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props2.pNext = &id_props;
        pfn_get_props2(pd, &props2);
        if (props2.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) {
            continue;
        }
        if (id_props.deviceLUIDValid == VK_TRUE &&
            std::memcmp(id_props.deviceLUID, &target_luid, sizeof(LUID)) == 0) {
            std::memcpy(out_uuid.data(), id_props.deviceUUID, out_uuid.size());
            return true;
        }
    }
    return false;
}

uint32_t find_vk_memory_type(
    const VkPhysicalDeviceMemoryProperties& props,
    uint32_t type_bits,
    VkMemoryPropertyFlags preferred_flags) noexcept {
    for (uint32_t i = 0u; i < props.memoryTypeCount; ++i) {
        if ((type_bits & (1u << i)) != 0u &&
            (props.memoryTypes[i].propertyFlags & preferred_flags) == preferred_flags) {
            return i;
        }
    }
    for (uint32_t i = 0u; i < props.memoryTypeCount; ++i) {
        if ((type_bits & (1u << i)) != 0u) {
            return i;
        }
    }
    return UINT32_MAX;
}

constexpr uint32_t kGlRgba = 0x1908u;
constexpr uint32_t kGlBgraExt = 0x80E1u;
constexpr uint32_t kGlUnsignedByte = 0x1401u;
constexpr uint32_t kGlTexture2D = 0x0DE1u;
constexpr uint32_t kGlTextureMagFilter = 0x2800u;
constexpr uint32_t kGlTextureMinFilter = 0x2801u;
constexpr uint32_t kGlTextureWrapS = 0x2802u;
constexpr uint32_t kGlTextureWrapT = 0x2803u;
constexpr int32_t kGlNearest = 0x2600;
constexpr int32_t kGlClampToEdge = 0x812F;
constexpr uint32_t kGlReadFramebuffer = 0x8CA8u;
constexpr uint32_t kGlDrawFramebuffer = 0x8CA9u;
constexpr uint32_t kGlColorAttachment0 = 0x8CE0u;
constexpr uint32_t kGlFramebufferComplete = 0x8CD5u;
constexpr uint32_t kGlColorBufferBit = 0x00004000u;
constexpr uint64_t kMaxSwTransferBytes = 64ULL * 1024ULL * 1024ULL;

[[nodiscard]] bool validate_sw_transfer_bounds(
    uint32_t cb_w,
    uint32_t cb_h,
    uint32_t x,
    uint32_t y,
    uint32_t width,
    uint32_t height,
    uint32_t format,
    uint32_t type,
    const void* pixels,
    uint32_t bytes,
    uint64_t& out_row_bytes,
    bool& out_swap_rb) noexcept {
    if (pixels == nullptr || width == 0u || height == 0u) {
        return false;
    }
    if (static_cast<uint64_t>(x) + static_cast<uint64_t>(width) > static_cast<uint64_t>(cb_w) ||
        static_cast<uint64_t>(y) + static_cast<uint64_t>(height) > static_cast<uint64_t>(cb_h)) {
        return false;
    }
    if (type != kGlUnsignedByte || (format != kGlRgba && format != kGlBgraExt)) {
        return false;
    }
    out_swap_rb = (format == kGlBgraExt);
    out_row_bytes = static_cast<uint64_t>(width) * 4ULL;
    const uint64_t total_bytes = out_row_bytes * static_cast<uint64_t>(height);
    return total_bytes > 0ULL && total_bytes <= kMaxSwTransferBytes && bytes >= total_bytes;
}

std::mutex g_angle_display_ref_mutex;
std::unordered_map<QivEglDisplay, uint32_t> g_angle_display_refs;

// Process-wide refcount for eglInitialize/eglTerminate: ANGLE returns a process-singleton
// EGLDisplay for identical eglGetPlatformDisplay(EGL_PLATFORM_ANGLE_ANGLE, Vulkan) attributes,
// and EGL 1.5 eglTerminate() is NOT reference-counted. Without refcounting, destroying one
// AngleBackend tears down the shared EGLDisplay/VkDevice underneath any live sibling instance.
[[nodiscard]] bool angle_display_acquire(
    QivEglDisplay dpy,
    decltype(AngleProcs::eglInitialize) pfn_init,
    decltype(AngleProcs::eglTerminate) pfn_term,
    QivEglInt* out_major,
    QivEglInt* out_minor) noexcept {
    if (dpy == nullptr || pfn_init == nullptr) {
        return false;
    }
    std::lock_guard lock(g_angle_display_ref_mutex);
    const bool already_held = g_angle_display_refs.find(dpy) != g_angle_display_refs.end();
    if (pfn_init(dpy, out_major, out_minor) == kEglFalse) {
        return false;
    }
    try {
        ++g_angle_display_refs[dpy];
        return true;
    } catch (...) {
        if (!already_held && pfn_term != nullptr) {
            (void)pfn_term(dpy);
        }
        return false;
    }
}

// Returns true iff the last process holder released `dpy` and eglTerminate() was called.
[[nodiscard]] bool angle_display_release(
    QivEglDisplay dpy,
    decltype(AngleProcs::eglTerminate) pfn_term) noexcept {
    if (dpy == nullptr) {
        return false;
    }
    std::lock_guard lock(g_angle_display_ref_mutex);
    if (const auto it = g_angle_display_refs.find(dpy); it != g_angle_display_refs.end()) {
        if (it->second > 1u) {
            --it->second;
            return false;
        }
        g_angle_display_refs.erase(it);
    }
    if (pfn_term != nullptr) {
        (void)pfn_term(dpy);
    }
    return true;
}

std::mutex g_angle_blob_cache_mutex;
std::vector<std::pair<QivEglDisplay, std::weak_ptr<IBlobCacheStore>>> g_angle_blob_caches;
thread_local std::weak_ptr<IBlobCacheStore> t_angle_blob_cache;

std::shared_ptr<IBlobCacheStore> resolve_active_blob_cache() noexcept {
    if (auto tls = t_angle_blob_cache.lock()) {
        return tls;
    }
    std::lock_guard lock(g_angle_blob_cache_mutex);
    for (auto it = g_angle_blob_caches.rbegin(); it != g_angle_blob_caches.rend(); ++it) {
        if (auto live = it->second.lock()) {
            return live;
        }
    }
    return nullptr;
}

void angle_blob_cache_set(
    const void* key,
    QivEglSizeiANDROID key_size,
    const void* value,
    QivEglSizeiANDROID value_size) noexcept {
    if (key == nullptr || value == nullptr || key_size <= 0 || value_size <= 0) {
        return;
    }
    auto cache = resolve_active_blob_cache();
    if (!cache) {
        return;
    }
    (void)cache->put(
        std::span<const uint8_t>(static_cast<const uint8_t*>(key), static_cast<size_t>(key_size)),
        std::span<const uint8_t>(static_cast<const uint8_t*>(value), static_cast<size_t>(value_size)));
}

QivEglSizeiANDROID angle_blob_cache_get(
    const void* key,
    QivEglSizeiANDROID key_size,
    void* value,
    QivEglSizeiANDROID value_size) noexcept {
    if (key == nullptr || key_size <= 0 || value_size < 0) {
        return 0;
    }
    auto cache = resolve_active_blob_cache();
    if (!cache) {
        return 0;
    }
    std::span<uint8_t> out;
    if (value != nullptr && value_size > 0) {
        out = std::span<uint8_t>(static_cast<uint8_t*>(value), static_cast<size_t>(value_size));
    }
    return static_cast<QivEglSizeiANDROID>(cache->get(
        std::span<const uint8_t>(static_cast<const uint8_t*>(key), static_cast<size_t>(key_size)),
        out));
}

} // namespace

bool AngleProcs::load(HMODULE egl_mod, HMODULE gles_mod) noexcept {
    if (egl_mod == nullptr || gles_mod == nullptr) {
        return false;
    }
    bool ok = true;
    ok &= load_sym(egl_mod, "eglGetError", eglGetError);
    ok &= load_sym(egl_mod, "eglGetProcAddress", eglGetProcAddress);
    ok &= load_sym(egl_mod, "eglBindAPI", eglBindAPI);
    ok &= load_sym(egl_mod, "eglInitialize", eglInitialize);
    ok &= load_sym(egl_mod, "eglTerminate", eglTerminate);
    ok &= load_sym(egl_mod, "eglChooseConfig", eglChooseConfig);
    ok &= load_sym(egl_mod, "eglGetConfigAttrib", eglGetConfigAttrib);
    ok &= load_sym(egl_mod, "eglCreateContext", eglCreateContext);
    ok &= load_sym(egl_mod, "eglDestroyContext", eglDestroyContext);
    ok &= load_sym(egl_mod, "eglCreatePbufferSurface", eglCreatePbufferSurface);
    ok &= load_sym(egl_mod, "eglCreatePbufferFromClientBuffer", eglCreatePbufferFromClientBuffer);
    ok &= load_sym(egl_mod, "eglDestroySurface", eglDestroySurface);
    ok &= load_sym(egl_mod, "eglMakeCurrent", eglMakeCurrent);
    ok &= load_sym(egl_mod, "eglGetCurrentContext", eglGetCurrentContext);
    ok &= load_sym(egl_mod, "eglGetCurrentSurface", eglGetCurrentSurface);
    ok &= load_sym(egl_mod, "eglReleaseThread", eglReleaseThread);
    if (!ok) {
        return false;
    }

    ok &= load_egl_ext(eglGetProcAddress, "eglCreateDeviceANGLE", eglCreateDeviceANGLE);
    ok &= load_egl_ext(eglGetProcAddress, "eglReleaseDeviceANGLE", eglReleaseDeviceANGLE);
    ok &= load_egl_ext(eglGetProcAddress, "eglGetPlatformDisplayEXT", eglGetPlatformDisplayEXT);
    ok &= load_egl_ext(eglGetProcAddress, "eglCreateImageKHR", eglCreateImageKHR);
    ok &= load_egl_ext(eglGetProcAddress, "eglDestroyImageKHR", eglDestroyImageKHR);
    // Optional EGL 1.5 + ANGLE Vulkan interop procs (D3D11 works even when absent).
    (void)load_sym(egl_mod, "eglQueryString", eglQueryString);
    if (!load_sym(egl_mod, "eglGetPlatformDisplay", eglGetPlatformDisplay)) {
        (void)load_egl_ext(eglGetProcAddress, "eglGetPlatformDisplay", eglGetPlatformDisplay);
    }
    (void)load_egl_ext(eglGetProcAddress, "eglQueryDisplayAttribEXT", eglQueryDisplayAttribEXT);
    (void)load_egl_ext(eglGetProcAddress, "eglQueryDeviceAttribEXT", eglQueryDeviceAttribEXT);
    (void)load_egl_ext(eglGetProcAddress, "eglLockVulkanQueueANGLE", eglLockVulkanQueueANGLE);
    (void)load_egl_ext(eglGetProcAddress, "eglUnlockVulkanQueueANGLE", eglUnlockVulkanQueueANGLE);
    (void)load_gles_sym(gles_mod, eglGetProcAddress, "glAcquireTexturesANGLE", glAcquireTexturesANGLE);
    (void)load_gles_sym(gles_mod, eglGetProcAddress, "glReleaseTexturesANGLE", glReleaseTexturesANGLE);
    (void)load_gles_sym(gles_mod, eglGetProcAddress, "glMaxShaderCompilerThreadsKHR", glMaxShaderCompilerThreadsKHR);
    // Optional fence sync KHR procs (fallback to flushed synthetic sync when absent).
    (void)load_egl_ext(eglGetProcAddress, "eglCreateSyncKHR", eglCreateSyncKHR);
    (void)load_egl_ext(eglGetProcAddress, "eglClientWaitSyncKHR", eglClientWaitSyncKHR);
    (void)load_egl_ext(eglGetProcAddress, "eglDestroySyncKHR", eglDestroySyncKHR);
    (void)load_egl_ext(eglGetProcAddress, "eglSetBlobCacheFuncsANDROID", eglSetBlobCacheFuncsANDROID);

    auto gles = [&](const char* name, auto& fn) noexcept {
        return load_gles_sym(gles_mod, eglGetProcAddress, name, fn);
    };

    ok &= gles("glGetString", glGetString);
    ok &= gles("glGetStringi", glGetStringi);
    ok &= gles("glGetError", glGetError);
    ok &= gles("glViewport", glViewport);
    ok &= gles("glClearColor", glClearColor);
    ok &= gles("glClear", glClear);
    ok &= gles("glEnable", glEnable);
    ok &= gles("glDisable", glDisable);
    ok &= gles("glFlush", glFlush);
    ok &= gles("glFinish", glFinish);
    ok &= gles("glCreateShader", glCreateShader);
    ok &= gles("glShaderSource", glShaderSource);
    ok &= gles("glCompileShader", glCompileShader);
    ok &= gles("glGetShaderiv", glGetShaderiv);
    ok &= gles("glGetShaderInfoLog", glGetShaderInfoLog);
    ok &= gles("glDeleteShader", glDeleteShader);
    ok &= gles("glCreateProgram", glCreateProgram);
    ok &= gles("glAttachShader", glAttachShader);
    ok &= gles("glDetachShader", glDetachShader);
    ok &= gles("glLinkProgram", glLinkProgram);
    ok &= gles("glGetProgramiv", glGetProgramiv);
    ok &= gles("glGetProgramInfoLog", glGetProgramInfoLog);
    ok &= gles("glUseProgram", glUseProgram);
    ok &= gles("glDeleteProgram", glDeleteProgram);
    ok &= gles("glGetUniformLocation", glGetUniformLocation);
    ok &= gles("glGetAttribLocation", glGetAttribLocation);
    ok &= gles("glBindAttribLocation", glBindAttribLocation);
    ok &= gles("glUniform1f", glUniform1f);
    ok &= gles("glUniform1i", glUniform1i);
    ok &= gles("glUniform2f", glUniform2f);
    ok &= gles("glUniform3f", glUniform3f);
    ok &= gles("glUniform4f", glUniform4f);
    ok &= gles("glUniform1fv", glUniform1fv);
    ok &= gles("glUniform2fv", glUniform2fv);
    ok &= gles("glUniform3fv", glUniform3fv);
    ok &= gles("glUniform4fv", glUniform4fv);
    ok &= gles("glUniform1iv", glUniform1iv);
    ok &= gles("glUniform2iv", glUniform2iv);
    ok &= gles("glUniform3iv", glUniform3iv);
    ok &= gles("glUniform4iv", glUniform4iv);
    ok &= gles("glUniformMatrix2fv", glUniformMatrix2fv);
    ok &= gles("glUniformMatrix3fv", glUniformMatrix3fv);
    ok &= gles("glUniformMatrix4fv", glUniformMatrix4fv);
    ok &= gles("glGetUniformBlockIndex", glGetUniformBlockIndex);
    ok &= gles("glUniformBlockBinding", glUniformBlockBinding);
    ok &= gles("glBindBufferBase", glBindBufferBase);
    ok &= gles("glBindBufferRange", glBindBufferRange);
    ok &= gles("glGenBuffers", glGenBuffers);
    ok &= gles("glDeleteBuffers", glDeleteBuffers);
    ok &= gles("glBindBuffer", glBindBuffer);
    ok &= gles("glBufferData", glBufferData);
    ok &= gles("glBufferSubData", glBufferSubData);
    ok &= gles("glCopyBufferSubData", glCopyBufferSubData);
    ok &= gles("glGenVertexArrays", glGenVertexArrays);
    ok &= gles("glDeleteVertexArrays", glDeleteVertexArrays);
    ok &= gles("glBindVertexArray", glBindVertexArray);
    ok &= gles("glEnableVertexAttribArray", glEnableVertexAttribArray);
    ok &= gles("glDisableVertexAttribArray", glDisableVertexAttribArray);
    ok &= gles("glVertexAttribPointer", glVertexAttribPointer);
    ok &= gles("glVertexAttribIPointer", glVertexAttribIPointer);
    ok &= gles("glVertexAttribDivisor", glVertexAttribDivisor);
    ok &= gles("glVertexAttrib4f", glVertexAttrib4f);
    ok &= gles("glDrawArrays", glDrawArrays);
    ok &= gles("glDrawElements", glDrawElements);
    ok &= gles("glDrawArraysInstanced", glDrawArraysInstanced);
    ok &= gles("glDrawElementsInstanced", glDrawElementsInstanced);
    ok &= gles("glDrawRangeElements", glDrawRangeElements);

    ok &= gles("glScissor", glScissor);
    ok &= gles("glBlendFunc", glBlendFunc);
    ok &= gles("glBlendFuncSeparate", glBlendFuncSeparate);
    ok &= gles("glBlendEquation", glBlendEquation);
    ok &= gles("glBlendEquationSeparate", glBlendEquationSeparate);
    ok &= gles("glBlendColor", glBlendColor);
    ok &= gles("glColorMask", glColorMask);
    ok &= gles("glDepthFunc", glDepthFunc);
    ok &= gles("glDepthMask", glDepthMask);
    ok &= gles("glDepthRangef", glDepthRangef);
    ok &= gles("glClearDepthf", glClearDepthf);
    ok &= gles("glClearStencil", glClearStencil);
    ok &= gles("glStencilFunc", glStencilFunc);
    ok &= gles("glStencilFuncSeparate", glStencilFuncSeparate);
    ok &= gles("glStencilOp", glStencilOp);
    ok &= gles("glStencilOpSeparate", glStencilOpSeparate);
    ok &= gles("glStencilMask", glStencilMask);
    ok &= gles("glStencilMaskSeparate", glStencilMaskSeparate);
    ok &= gles("glCullFace", glCullFace);
    ok &= gles("glFrontFace", glFrontFace);
    ok &= gles("glLineWidth", glLineWidth);
    ok &= gles("glPolygonOffset", glPolygonOffset);
    ok &= gles("glPixelStorei", glPixelStorei);
    ok &= gles("glHint", glHint);
    ok &= gles("glIsEnabled", glIsEnabled);
    ok &= gles("glGetIntegerv", glGetIntegerv);
    ok &= gles("glGetFloatv", glGetFloatv);
    ok &= gles("glGetBooleanv", glGetBooleanv);

    ok &= gles("glGenTextures", glGenTextures);
    ok &= gles("glDeleteTextures", glDeleteTextures);
    ok &= gles("glBindTexture", glBindTexture);
    ok &= gles("glActiveTexture", glActiveTexture);
    ok &= gles("glTexImage2D", glTexImage2D);
    ok &= gles("glTexSubImage2D", glTexSubImage2D);
    ok &= gles("glTexStorage2D", glTexStorage2D);
    ok &= gles("glCompressedTexImage2D", glCompressedTexImage2D);
    ok &= gles("glCompressedTexSubImage2D", glCompressedTexSubImage2D);
    ok &= gles("glCopyTexImage2D", glCopyTexImage2D);
    ok &= gles("glCopyTexSubImage2D", glCopyTexSubImage2D);
    ok &= gles("glTexParameteri", glTexParameteri);
    ok &= gles("glTexParameterf", glTexParameterf);
    ok &= gles("glGenerateMipmap", glGenerateMipmap);
    ok &= gles("glGenSamplers", glGenSamplers);
    ok &= gles("glDeleteSamplers", glDeleteSamplers);
    ok &= gles("glBindSampler", glBindSampler);
    ok &= gles("glSamplerParameteri", glSamplerParameteri);
    ok &= gles("glSamplerParameterf", glSamplerParameterf);

    ok &= gles("glGenFramebuffers", glGenFramebuffers);
    ok &= gles("glDeleteFramebuffers", glDeleteFramebuffers);
    ok &= gles("glBindFramebuffer", glBindFramebuffer);
    ok &= gles("glFramebufferTexture2D", glFramebufferTexture2D);
    ok &= gles("glFramebufferRenderbuffer", glFramebufferRenderbuffer);
    ok &= gles("glCheckFramebufferStatus", glCheckFramebufferStatus);
    ok &= gles("glBlitFramebuffer", glBlitFramebuffer);
    ok &= gles("glReadBuffer", glReadBuffer);
    ok &= gles("glDrawBuffers", glDrawBuffers);
    ok &= gles("glInvalidateFramebuffer", glInvalidateFramebuffer);
    ok &= gles("glGenRenderbuffers", glGenRenderbuffers);
    ok &= gles("glDeleteRenderbuffers", glDeleteRenderbuffers);
    ok &= gles("glBindRenderbuffer", glBindRenderbuffer);
    ok &= gles("glRenderbufferStorage", glRenderbufferStorage);
    ok &= gles("glRenderbufferStorageMultisample", glRenderbufferStorageMultisample);
    ok &= gles("glReadPixels", glReadPixels);
    ok &= gles("glEGLImageTargetTexture2DOES", glEGLImageTargetTexture2DOES);
    ok &= gles("glEGLImageTargetRenderbufferStorageOES", glEGLImageTargetRenderbufferStorageOES);

    ok &= gles("glClearBufferfv", glClearBufferfv);
    ok &= gles("glClearBufferiv", glClearBufferiv);
    ok &= gles("glClearBufferuiv", glClearBufferuiv);
    ok &= gles("glClearBufferfi", glClearBufferfi);
    ok &= gles("glUniform1ui", glUniform1ui);
    ok &= gles("glUniform2ui", glUniform2ui);
    ok &= gles("glUniform3ui", glUniform3ui);
    ok &= gles("glUniform4ui", glUniform4ui);
    ok &= gles("glUniform1uiv", glUniform1uiv);
    ok &= gles("glUniform2uiv", glUniform2uiv);
    ok &= gles("glUniform3uiv", glUniform3uiv);
    ok &= gles("glUniform4uiv", glUniform4uiv);
    ok &= gles("glUniformMatrix2x3fv", glUniformMatrix2x3fv);
    ok &= gles("glUniformMatrix3x2fv", glUniformMatrix3x2fv);
    ok &= gles("glUniformMatrix2x4fv", glUniformMatrix2x4fv);
    ok &= gles("glUniformMatrix4x2fv", glUniformMatrix4x2fv);
    ok &= gles("glUniformMatrix3x4fv", glUniformMatrix3x4fv);
    ok &= gles("glUniformMatrix4x3fv", glUniformMatrix4x3fv);
    ok &= gles("glTexStorage3D", glTexStorage3D);
    ok &= gles("glTexImage3D", glTexImage3D);
    ok &= gles("glTexSubImage3D", glTexSubImage3D);
    ok &= gles("glCompressedTexImage3D", glCompressedTexImage3D);
    ok &= gles("glCompressedTexSubImage3D", glCompressedTexSubImage3D);
    ok &= gles("glCopyTexSubImage3D", glCopyTexSubImage3D);
    ok &= gles("glFramebufferTextureLayer", glFramebufferTextureLayer);
    ok &= gles("glSampleCoverage", glSampleCoverage);
    ok &= gles("glValidateProgram", glValidateProgram);
    ok &= gles("glGetFragDataLocation", glGetFragDataLocation);
    ok &= gles("glGetIntegeri_v", glGetIntegeri_v);
    ok &= gles("glGetInteger64v", glGetInteger64v);
    ok &= gles("glGetInteger64i_v", glGetInteger64i_v);
    ok &= gles("glGetActiveAttrib", glGetActiveAttrib);
    ok &= gles("glGetActiveUniform", glGetActiveUniform);
    ok &= gles("glGetActiveUniformBlockName", glGetActiveUniformBlockName);
    ok &= gles("glGetActiveUniformBlockiv", glGetActiveUniformBlockiv);
    ok &= gles("glGetActiveUniformsiv", glGetActiveUniformsiv);
    ok &= gles("glGetTexParameteriv", glGetTexParameteriv);
    ok &= gles("glGetTexParameterfv", glGetTexParameterfv);
    ok &= gles("glGetSamplerParameteriv", glGetSamplerParameteriv);
    ok &= gles("glGetSamplerParameterfv", glGetSamplerParameterfv);
    ok &= gles("glGetUniformfv", glGetUniformfv);
    ok &= gles("glGetUniformiv", glGetUniformiv);
    ok &= gles("glGetUniformuiv", glGetUniformuiv);
    ok &= gles("glVertexAttribI4i", glVertexAttribI4i);
    ok &= gles("glVertexAttribI4ui", glVertexAttribI4ui);
    ok &= gles("glMapBufferRange", glMapBufferRange);
    ok &= gles("glUnmapBuffer", glUnmapBuffer);
    ok &= gles("glGetInternalformativ", glGetInternalformativ);
    ok &= gles("glTexParameteriv", glTexParameteriv);
    ok &= gles("glTexParameterfv", glTexParameterfv);
    ok &= gles("glSamplerParameteriv", glSamplerParameteriv);
    ok &= gles("glSamplerParameterfv", glSamplerParameterfv);

    // Optional ES 3.1 / ES 3.2 symbols (null-guarded in RenderThread when running on ES 3.0 D3D11).
    (void)gles("glDispatchCompute", glDispatchCompute);
    (void)gles("glDispatchComputeIndirect", glDispatchComputeIndirect);
    (void)gles("glMemoryBarrier", glMemoryBarrier);
    (void)gles("glMemoryBarrierByRegion", glMemoryBarrierByRegion);
    (void)gles("glDrawArraysIndirect", glDrawArraysIndirect);
    (void)gles("glDrawElementsIndirect", glDrawElementsIndirect);
    (void)gles("glBindVertexBuffer", glBindVertexBuffer);
    (void)gles("glVertexAttribFormat", glVertexAttribFormat);
    (void)gles("glVertexAttribIFormat", glVertexAttribIFormat);
    (void)gles("glVertexAttribBinding", glVertexAttribBinding);
    (void)gles("glVertexBindingDivisor", glVertexBindingDivisor);
    (void)gles("glTexStorage2DMultisample", glTexStorage2DMultisample);
    (void)gles("glGetMultisamplefv", glGetMultisamplefv);
    (void)gles("glSampleMaski", glSampleMaski);
    (void)gles("glFramebufferParameteri", glFramebufferParameteri);
    (void)gles("glGetFramebufferParameteriv", glGetFramebufferParameteriv);
    (void)gles("glBindImageTexture", glBindImageTexture);
    (void)gles("glGetTexLevelParameteriv", glGetTexLevelParameteriv);
    (void)gles("glGetTexLevelParameterfv", glGetTexLevelParameterfv);
    (void)gles("glGetProgramInterfaceiv", glGetProgramInterfaceiv);
    (void)gles("glGetProgramResourceIndex", glGetProgramResourceIndex);
    (void)gles("glGetProgramResourceName", glGetProgramResourceName);
    (void)gles("glGetProgramResourceiv", glGetProgramResourceiv);
    (void)gles("glGetProgramResourceLocation", glGetProgramResourceLocation);
    (void)gles("glProgramParameteri", glProgramParameteri);
    (void)gles("glCreateShaderProgramv", glCreateShaderProgramv);
    (void)gles("glGenProgramPipelines", glGenProgramPipelines);
    (void)gles("glDeleteProgramPipelines", glDeleteProgramPipelines);
    (void)gles("glBindProgramPipeline", glBindProgramPipeline);
    (void)gles("glUseProgramStages", glUseProgramStages);
    (void)gles("glActiveShaderProgram", glActiveShaderProgram);
    (void)gles("glValidateProgramPipeline", glValidateProgramPipeline);
    (void)gles("glGetProgramPipelineiv", glGetProgramPipelineiv);
    (void)gles("glGetProgramPipelineInfoLog", glGetProgramPipelineInfoLog);
    (void)gles("glProgramUniform1iv", glProgramUniform1iv);
    (void)gles("glProgramUniform2iv", glProgramUniform2iv);
    (void)gles("glProgramUniform3iv", glProgramUniform3iv);
    (void)gles("glProgramUniform4iv", glProgramUniform4iv);
    (void)gles("glProgramUniform1uiv", glProgramUniform1uiv);
    (void)gles("glProgramUniform2uiv", glProgramUniform2uiv);
    (void)gles("glProgramUniform3uiv", glProgramUniform3uiv);
    (void)gles("glProgramUniform4uiv", glProgramUniform4uiv);
    (void)gles("glProgramUniform1fv", glProgramUniform1fv);
    (void)gles("glProgramUniform2fv", glProgramUniform2fv);
    (void)gles("glProgramUniform3fv", glProgramUniform3fv);
    (void)gles("glProgramUniform4fv", glProgramUniform4fv);
    (void)gles("glProgramUniformMatrix2fv", glProgramUniformMatrix2fv);
    (void)gles("glProgramUniformMatrix3fv", glProgramUniformMatrix3fv);
    (void)gles("glProgramUniformMatrix4fv", glProgramUniformMatrix4fv);
    (void)gles("glProgramUniformMatrix2x3fv", glProgramUniformMatrix2x3fv);
    (void)gles("glProgramUniformMatrix3x2fv", glProgramUniformMatrix3x2fv);
    (void)gles("glProgramUniformMatrix2x4fv", glProgramUniformMatrix2x4fv);
    (void)gles("glProgramUniformMatrix4x2fv", glProgramUniformMatrix4x2fv);
    (void)gles("glProgramUniformMatrix3x4fv", glProgramUniformMatrix3x4fv);
    (void)gles("glProgramUniformMatrix4x3fv", glProgramUniformMatrix4x3fv);
    (void)gles("glGetBooleani_v", glGetBooleani_v);
    (void)gles("glCopyImageSubData", glCopyImageSubData);
    (void)gles("glDrawElementsBaseVertex", glDrawElementsBaseVertex);
    (void)gles("glDrawRangeElementsBaseVertex", glDrawRangeElementsBaseVertex);
    (void)gles("glDrawElementsInstancedBaseVertex", glDrawElementsInstancedBaseVertex);
    (void)gles("glBlendBarrier", glBlendBarrier);
    (void)gles("glEnablei", glEnablei);
    (void)gles("glDisablei", glDisablei);
    (void)gles("glIsEnabledi", glIsEnabledi);
    (void)gles("glBlendEquationi", glBlendEquationi);
    (void)gles("glBlendEquationSeparatei", glBlendEquationSeparatei);
    (void)gles("glBlendFunci", glBlendFunci);
    (void)gles("glBlendFuncSeparatei", glBlendFuncSeparatei);
    (void)gles("glColorMaski", glColorMaski);
    (void)gles("glFramebufferTexture", glFramebufferTexture);
    (void)gles("glPatchParameteri", glPatchParameteri);
    (void)gles("glPrimitiveBoundingBox", glPrimitiveBoundingBox);
    (void)gles("glMinSampleShading", glMinSampleShading);
    (void)gles("glTexBuffer", glTexBuffer);
    (void)gles("glTexBufferRange", glTexBufferRange);
    (void)gles("glTexStorage3DMultisample", glTexStorage3DMultisample);
    (void)gles("glTexParameterIiv", glTexParameterIiv);
    (void)gles("glTexParameterIuiv", glTexParameterIuiv);
    (void)gles("glGetTexParameterIiv", glGetTexParameterIiv);
    (void)gles("glGetTexParameterIuiv", glGetTexParameterIuiv);
    (void)gles("glSamplerParameterIiv", glSamplerParameterIiv);
    (void)gles("glSamplerParameterIuiv", glSamplerParameterIuiv);
    (void)gles("glGetSamplerParameterIiv", glGetSamplerParameterIiv);
    (void)gles("glGetSamplerParameterIuiv", glGetSamplerParameterIuiv);
    (void)gles("glGetGraphicsResetStatus", glGetGraphicsResetStatus);
    return ok;
}

std::vector<std::filesystem::path> build_angle_search_dirs(const std::filesystem::path& override_dir) {
    std::vector<std::filesystem::path> dirs;
    if (!override_dir.empty()) {
        append_validated_dir(dirs, override_dir);
        return dirs;
    }
    if (const auto exe_dir = executable_dir(); !exe_dir.empty()) {
        append_validated_dir(dirs, exe_dir);
    }
#if defined(QIV_DEV_ANGLE_FALLBACK)
    wchar_t env_buf[1024]{};
    const DWORD env_len = GetEnvironmentVariableW(L"QIV_ANGLE_DIR", env_buf, 1024);
    if (env_len > 0 && env_len < 1024) {
        const std::filesystem::path dev_dir(env_buf, env_buf + env_len);
        if (dev_dir.is_absolute()) {
            append_validated_dir(dirs, dev_dir);
        }
    }
#endif
    return dirs;
}

std::string format_missing_angle_error(const std::vector<std::filesystem::path>& searched_dirs) {
    std::string msg = "AngleBackend::create: unable to load ANGLE libEGL.dll / libGLESv2.dll; searched: ";
    if (searched_dirs.empty()) {
        msg += "(none)";
    } else {
        for (size_t i = 0u; i < searched_dirs.size(); ++i) {
            if (i > 0u) {
                msg += "; ";
            }
            msg += searched_dirs[i].string();
        }
    }
    msg += " (place pinned libEGL.dll, libGLESv2.dll, and d3dcompiler_47.dll beside the executable)";
    return msg;
}

void FramePresenter::publish(PublishedFrame frame) noexcept {
    PublishCallback cb;
    PublishedFrame copy_for_cb;
    {
        std::lock_guard lock(mutex_);
        latest_ = std::move(frame);
        if (on_publish_) {
            cb = on_publish_;
            copy_for_cb = latest_;
        }
    }
    frame_count_.fetch_add(1u, std::memory_order_release);
    if (cb) {
        try {
            cb(copy_for_cb);
        } catch (...) {
            std::fprintf(stderr, "[QivPresenter] publish callback threw an exception\n");
        }
    }
}

void FramePresenter::set_publish_callback(PublishCallback cb) {
    std::lock_guard lock(mutex_);
    on_publish_ = std::move(cb);
}

PublishedFrame FramePresenter::latest() const noexcept {
    std::lock_guard lock(mutex_);
    return latest_;
}

const AngleQuotaLimits::Bucket& AngleResourceQuota::bucket_limit(AngleObjectKind kind) const noexcept {
    switch (kind) {
        case AngleObjectKind::ColorBuffer:   return limits_.color_buffers;
        case AngleObjectKind::WindowSurface: return limits_.window_surfaces;
        case AngleObjectKind::GlContext:     return limits_.gl_contexts;
        case AngleObjectKind::EglImage:      return limits_.egl_images;
    }
    return limits_.color_buffers;
}

const AngleResourceQuota::BucketState& AngleResourceQuota::bucket_state(AngleObjectKind kind) const noexcept {
    return buckets_[static_cast<size_t>(kind)];
}

AngleResourceQuota::BucketState& AngleResourceQuota::bucket_state(AngleObjectKind kind) noexcept {
    return buckets_[static_cast<size_t>(kind)];
}

uint32_t& AngleResourceQuota::usage_field(UidUsage& usage, AngleObjectKind kind) noexcept {
    switch (kind) {
        case AngleObjectKind::ColorBuffer:   return usage.color_buffers;
        case AngleObjectKind::WindowSurface: return usage.window_surfaces;
        case AngleObjectKind::GlContext:     return usage.gl_contexts;
        case AngleObjectKind::EglImage:      return usage.images;
    }
    return usage.color_buffers;
}

uint32_t AngleResourceQuota::usage_field(const UidUsage& usage, AngleObjectKind kind) noexcept {
    switch (kind) {
        case AngleObjectKind::ColorBuffer:   return usage.color_buffers;
        case AngleObjectKind::WindowSurface: return usage.window_surfaces;
        case AngleObjectKind::GlContext:     return usage.gl_contexts;
        case AngleObjectKind::EglImage:      return usage.images;
    }
    return usage.color_buffers;
}

bool AngleResourceQuota::is_pool_full(AngleObjectKind kind, uint32_t charged_uid) const noexcept {
    const auto& lim = bucket_limit(kind);
    const auto& st = bucket_state(kind);
    if (st.system_used + st.app_used >= lim.total) {
        return true;
    }
    const bool is_sys = qiv::devices::GuestPrincipal{charged_uid, 0u}.is_system();
    if (!is_sys) {
        const uint32_t app_cap =
            (lim.total >= lim.reserved_for_system) ? (lim.total - lim.reserved_for_system) : 0u;
        if (st.app_used >= app_cap) {
            return true;
        }
    }
    return false;
}

bool AngleResourceQuota::can_acquire(AngleObjectKind kind, uint32_t charged_uid) const noexcept {
    if (is_pool_full(kind, charged_uid)) {
        return false;
    }
    const bool is_sys = qiv::devices::GuestPrincipal{charged_uid, 0u}.is_system();
    if (!is_sys) {
        const auto& lim = bucket_limit(kind);
        const auto it = per_uid_.find(charged_uid);
        const uint32_t cur = (it != per_uid_.end()) ? usage_field(it->second, kind) : 0u;
        if (cur >= lim.per_app_uid) {
            return false;
        }
    }
    return true;
}

bool AngleResourceQuota::try_acquire(AngleObjectKind kind, uint32_t charged_uid) noexcept {
    if (!can_acquire(kind, charged_uid)) {
        return false;
    }
    UidUsage* usage = nullptr;
    try {
        usage = &per_uid_[charged_uid];
    } catch (...) {
        return false;
    }
    const bool is_sys = qiv::devices::GuestPrincipal{charged_uid, 0u}.is_system();
    auto& st = bucket_state(kind);
    if (is_sys) {
        ++st.system_used;
    } else {
        ++st.app_used;
    }
    ++usage_field(*usage, kind);
    return true;
}

void AngleResourceQuota::release(AngleObjectKind kind, uint32_t charged_uid) noexcept {
    const bool is_sys = qiv::devices::GuestPrincipal{charged_uid, 0u}.is_system();
    auto& st = bucket_state(kind);
    if (is_sys) {
        if (st.system_used > 0u) {
            --st.system_used;
        }
    } else {
        if (st.app_used > 0u) {
            --st.app_used;
        }
    }
    if (auto it = per_uid_.find(charged_uid); it != per_uid_.end()) {
        uint32_t& field = usage_field(it->second, kind);
        if (field > 0u) {
            --field;
        }
        if (it->second.empty()) {
            per_uid_.erase(it);
        }
    }
}

void AngleResourceQuota::clear() noexcept {
    buckets_.fill(BucketState{});
    per_uid_.clear();
}

UidUsage AngleResourceQuota::uid_usage(uint32_t uid) const noexcept {
    const auto it = per_uid_.find(uid);
    return (it != per_uid_.end()) ? it->second : UidUsage{};
}

uint32_t AngleResourceQuota::system_used(AngleObjectKind kind) const noexcept {
    return bucket_state(kind).system_used;
}

uint32_t AngleResourceQuota::app_used(AngleObjectKind kind) const noexcept {
    return bucket_state(kind).app_used;
}

uint32_t AngleResourceQuota::total_used(AngleObjectKind kind) const noexcept {
    const auto& st = bucket_state(kind);
    return st.system_used + st.app_used;
}

AngleBackend::~AngleBackend() {
    {
        std::array<VideoSharedCacheEntry, kMaxCachedVideoSharedHandles> cleared{};
        {
            std::lock_guard cache_lock(video_shared_cache_mutex_);
            for (size_t i = 0u; i < video_shared_cache_.size(); ++i) {
                if (video_shared_cache_[i].vk_surface) {
                    video_shared_cache_[i].vk_surface->drain_on_destroy.store(false, std::memory_order_release);
                }
                cleared[i] = std::move(video_shared_cache_[i]);
                video_shared_cache_[i] = VideoSharedCacheEntry{};
            }
        }
        // Destroy all cached VkImportedSurface wrappers outside video_shared_cache_mutex_
        // before vk_drain_retired_images() and vk_state_.reset().
    }
    {
        std::lock_guard post_lock(post_mutex_);
        for (auto& slot : post_slots_) {
            release_slot(slot);
        }
        post_width_ = 0u;
        post_height_ = 0u;
        post_idx_ = 0u;
    }
    {
        std::lock_guard lock(obj_mutex_);
        shutting_down_ = true;
        if (display_ != nullptr && procs_.eglMakeCurrent != nullptr) {
            if (blit_ctx_ != nullptr && blit_surface_ != nullptr &&
                procs_.eglMakeCurrent(display_, blit_surface_, blit_surface_, blit_ctx_) == kEglTrue) {
                if (blit_src_fbo_ != 0u && procs_.glDeleteFramebuffers != nullptr) {
                    procs_.glDeleteFramebuffers(1, &blit_src_fbo_);
                }
                if (blit_dst_fbo_ != 0u && procs_.glDeleteFramebuffers != nullptr) {
                    procs_.glDeleteFramebuffers(1, &blit_dst_fbo_);
                }
                if (blit_src_tex_ != 0u && procs_.glDeleteTextures != nullptr) {
                    procs_.glDeleteTextures(1, &blit_src_tex_);
                }
                if (blit_dst_tex_ != 0u && procs_.glDeleteTextures != nullptr) {
                    procs_.glDeleteTextures(1, &blit_dst_tex_);
                }
                if (blit_resolve_tex_ != 0u && procs_.glDeleteTextures != nullptr) {
                    procs_.glDeleteTextures(1, &blit_resolve_tex_);
                }
                blit_src_fbo_ = 0u;
                blit_dst_fbo_ = 0u;
                blit_src_tex_ = 0u;
                blit_dst_tex_ = 0u;
                blit_resolve_tex_ = 0u;
                blit_resolve_w_ = 0u;
                blit_resolve_h_ = 0u;
            }
            (void)procs_.eglMakeCurrent(display_, nullptr, nullptr, nullptr);
        }
        if (blit_surface_ != nullptr && procs_.eglDestroySurface != nullptr) {
            (void)procs_.eglDestroySurface(display_, blit_surface_);
            blit_surface_ = nullptr;
        }
        if (blit_ctx_ != nullptr && procs_.eglDestroyContext != nullptr) {
            (void)procs_.eglDestroyContext(display_, blit_ctx_);
            blit_ctx_ = nullptr;
        }
        for (auto& [id, s] : syncs_) {
            if (s.egl_sync != nullptr && procs_.eglDestroySyncKHR != nullptr) {
                (void)procs_.eglDestroySyncKHR(display_, s.egl_sync);
            }
        }
        syncs_.clear();
        for (auto& [id, img] : images_) {
            if (img.owns_egl_image && img.egl_image != nullptr && procs_.eglDestroyImageKHR != nullptr) {
                (void)procs_.eglDestroyImageKHR(display_, img.egl_image);
            }
        }
        images_.clear();
        for (auto& [id, ctx] : contexts_) {
            if (ctx.egl_ctx != nullptr && procs_.eglDestroyContext != nullptr) {
                (void)procs_.eglDestroyContext(display_, ctx.egl_ctx);
            }
        }
        contexts_.clear();
        process_groups_.clear();
        for (auto& [id, surf] : window_surfaces_) {
            release_surface_slots_locked(surf);
        }
        window_surfaces_.clear();
        for (auto& [id, cb] : color_buffers_) {
            release_color_buffer_locked(cb);
        }
        color_buffers_.clear();
        quota_.clear();
        vk_copy_cv_.notify_all();
    }

    // Destroy all Vulkan objects owned on ANGLE's VkDevice BEFORE eglTerminate() destroys the VkDevice!
    if (vk_state_) {
        vk_drain_retired_images(/*force_wait_idle=*/true);
        if (display_ != nullptr && procs_.eglLockVulkanQueueANGLE != nullptr &&
            procs_.eglUnlockVulkanQueueANGLE != nullptr) {
            procs_.eglLockVulkanQueueANGLE(display_);
            if (vk_state_->queue_wait_idle != nullptr && vk_state_->queue != VK_NULL_HANDLE) {
                (void)vk_state_->queue_wait_idle(vk_state_->queue);
            }
            if (vk_state_->fence != VK_NULL_HANDLE && vk_state_->destroy_fence != nullptr) {
                vk_state_->destroy_fence(vk_state_->device, vk_state_->fence, nullptr);
                vk_state_->fence = VK_NULL_HANDLE;
            }
            if (vk_state_->cmd_pool != VK_NULL_HANDLE && vk_state_->destroy_cmd_pool != nullptr) {
                vk_state_->destroy_cmd_pool(vk_state_->device, vk_state_->cmd_pool, nullptr);
                vk_state_->cmd_pool = VK_NULL_HANDLE;
                vk_state_->cmd_buf = VK_NULL_HANDLE;
            }
            procs_.eglUnlockVulkanQueueANGLE(display_);
        }
        vk_state_.reset();
    }

    const QivEglDisplay destroyed_display = display_;
    bool terminated_display = false;
    if (display_ != nullptr) {
        terminated_display = angle_display_release(display_, procs_.eglTerminate);
        display_ = nullptr;
    }
    if (shader_cache_) {
        {
            std::lock_guard lock(g_angle_blob_cache_mutex);
            std::erase_if(g_angle_blob_caches, [&](const auto& entry) {
                return (terminated_display && entry.first == destroyed_display) ||
                       entry.second.expired() ||
                       entry.second.lock() == shader_cache_;
            });
        }
        if (t_angle_blob_cache.lock() == shader_cache_) {
            t_angle_blob_cache.reset();
        }
        shader_cache_.reset();
    }
    if (egl_device_ != nullptr && procs_.eglReleaseDeviceANGLE != nullptr) {
        (void)procs_.eglReleaseDeviceANGLE(egl_device_);
        egl_device_ = nullptr;
    }
    if (procs_.eglReleaseThread != nullptr) {
        (void)procs_.eglReleaseThread();
    }
    if (gles_module_ != nullptr) {
        FreeLibrary(gles_module_);
        gles_module_ = nullptr;
    }
    if (egl_module_ != nullptr) {
        FreeLibrary(egl_module_);
        egl_module_ = nullptr;
    }
}

std::expected<std::unique_ptr<AngleBackend>, std::string> AngleBackend::create(
    ID3D11Device* d3d11_device,
    FramePresenter* presenter,
    const std::filesystem::path& angle_dir_override,
    const std::filesystem::path& shader_cache_dir,
    uint64_t shader_cache_max_bytes,
    AngleVkCopyTestHooks vk_copy_test_hooks,
    std::shared_ptr<IBlobCacheStore> external_blob_cache,
    AngleSubBackend preferred_sub_backend) {
    if (d3d11_device == nullptr) {
        return std::unexpected("AngleBackend::create: null ID3D11Device");
    }

    auto backend = std::unique_ptr<AngleBackend>(new AngleBackend());
    backend->presenter_ = presenter;
    backend->vk_copy_test_hooks_ = std::move(vk_copy_test_hooks);

    if (FAILED(d3d11_device->QueryInterface(IID_PPV_ARGS(&backend->ui_device_)))) {
        return std::unexpected("AngleBackend::create: UI device does not support ID3D11Device1");
    }
    Microsoft::WRL::ComPtr<ID3D11Multithread> ui_multithread;
    if (SUCCEEDED(backend->ui_device_.As(&ui_multithread))) {
        ui_multithread->SetMultithreadProtected(TRUE);
    }
    backend->ui_device_->GetImmediateContext(&backend->ui_context_);

    const auto search_dirs = build_angle_search_dirs(angle_dir_override);
    std::filesystem::path loaded_dir;
    for (const auto& dir : search_dirs) {
        const auto egl_path = dir / L"libEGL.dll";
        const auto gles_path = dir / L"libGLESv2.dll";
        std::error_code ec;
        if (!std::filesystem::is_regular_file(egl_path, ec) || ec ||
            !std::filesystem::is_regular_file(gles_path, ec) || ec) {
            continue;
        }
        HMODULE gles_mod = load_angle_dll(dir, L"libGLESv2.dll");
        if (gles_mod == nullptr) {
            continue;
        }
        HMODULE egl_mod = load_angle_dll(dir, L"libEGL.dll");
        if (egl_mod == nullptr) {
            FreeLibrary(gles_mod);
            continue;
        }
        backend->gles_module_ = gles_mod;
        backend->egl_module_ = egl_mod;
        loaded_dir = dir;
        break;
    }

    if (backend->egl_module_ == nullptr || backend->gles_module_ == nullptr) {
        return std::unexpected(format_missing_angle_error(search_dirs));
    }

    Microsoft::WRL::ComPtr<IDXGIDevice> ui_dxgi;
    Microsoft::WRL::ComPtr<IDXGIAdapter> ui_adapter;
    if (FAILED(d3d11_device->QueryInterface(IID_PPV_ARGS(&ui_dxgi))) ||
        FAILED(ui_dxgi->GetAdapter(&ui_adapter))) {
        return std::unexpected("AngleBackend::create: failed querying IDXGIAdapter from UI device");
    }
    DXGI_ADAPTER_DESC ui_adapter_desc{};
    if (FAILED(ui_adapter->GetDesc(&ui_adapter_desc))) {
        return std::unexpected("AngleBackend::create: failed querying DXGI_ADAPTER_DESC from UI device");
    }
    bool ui_is_software = (ui_adapter_desc.VendorId == 0x1414u);
    Microsoft::WRL::ComPtr<IDXGIAdapter1> ui_adapter1;
    if (SUCCEEDED(ui_adapter.As(&ui_adapter1)) && ui_adapter1) {
        DXGI_ADAPTER_DESC1 desc1{};
        if (SUCCEEDED(ui_adapter1->GetDesc1(&desc1)) &&
            (desc1.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u) {
            ui_is_software = true;
        }
    }

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };

    if (!backend->procs_.load(backend->egl_module_, backend->gles_module_)) {
        return std::unexpected(
            "AngleBackend::create: failed resolving required EGL/ANGLE/GLESv3 symbols from " +
            loaded_dir.string());
    }

    auto init_gl_context_and_blit = [&]() -> std::expected<void, std::string> {
        if ((external_blob_cache != nullptr || !shader_cache_dir.empty()) &&
            backend->procs_.eglSetBlobCacheFuncsANDROID != nullptr) {
            if (external_blob_cache != nullptr) {
                backend->shader_cache_ = external_blob_cache;
            } else {
                const uint64_t cap_bytes =
                    (shader_cache_max_bytes > 0ULL) ? shader_cache_max_bytes : ShaderDiskCache::kDefaultMaxBytes;
                backend->shader_cache_ = std::make_shared<ShaderDiskCache>(shader_cache_dir, cap_bytes);
            }
            {
                std::lock_guard lock(g_angle_blob_cache_mutex);
                std::erase_if(g_angle_blob_caches, [&](const auto& entry) {
                    return entry.first == backend->display_ || entry.second.expired();
                });
                g_angle_blob_caches.emplace_back(backend->display_, backend->shader_cache_);
            }
            backend->bind_thread_blob_cache();
            backend->procs_.eglSetBlobCacheFuncsANDROID(
                backend->display_, &angle_blob_cache_set, &angle_blob_cache_get);
        }
        (void)backend->procs_.eglBindAPI(kEglOpenglEsApi);

        backend->supports_no_config_context_ = false;
        if (backend->procs_.eglQueryString != nullptr) {
            if (const char* egl_exts = backend->procs_.eglQueryString(backend->display_, kEglExtensions)) {
                const std::string padded = std::string(" ") + egl_exts + " ";
                backend->supports_no_config_context_ =
                    padded.find(" EGL_KHR_no_config_context ") != std::string::npos;
            }
        }

        const QivEglInt cfg_attribs[] = {
            kEglSurfaceType, kEglPbufferBit,
            kEglRenderableType, kEglOpenglEs3Bit,
            kEglRedSize, 8,
            kEglGreenSize, 8,
            kEglBlueSize, 8,
            kEglAlphaSize, 8,
            kEglDepthSize, 24,
            kEglNone,
        };
        QivEglInt num_configs = 0;
        if (backend->procs_.eglChooseConfig(
                backend->display_, cfg_attribs, &backend->default_config_, 1, &num_configs) == kEglFalse ||
            num_configs < 1 || backend->default_config_ == nullptr) {
            return std::unexpected(format_egl_err("eglChooseConfig(ES3 RGBA8)", backend->procs_.eglGetError()));
        }

        // Probe real 2x and 4x MSAA EGLConfigs so guest EGLConfig id=7/8 back genuine hardware MSAA surfaces.
        auto choose_msaa_cfg = [&](QivEglInt sample_count) noexcept -> QivEglConfig {
            const QivEglInt msaa_attribs[] = {
                kEglSurfaceType, kEglPbufferBit,
                kEglRenderableType, kEglOpenglEs3Bit,
                kEglRedSize, 8,
                kEglGreenSize, 8,
                kEglBlueSize, 8,
                kEglAlphaSize, 8,
                kEglDepthSize, 24,
                kEglSampleBuffers, 1,
                kEglSamples, sample_count,
                kEglNone,
            };
            QivEglConfig cfg = nullptr;
            QivEglInt n = 0;
            if (backend->procs_.eglChooseConfig(backend->display_, msaa_attribs, &cfg, 1, &n) == kEglTrue &&
                n >= 1 && cfg != nullptr) {
                return cfg;
            }
            return nullptr;
        };
        backend->msaa2_config_ = choose_msaa_cfg(2);
        backend->msaa4_config_ = choose_msaa_cfg(4);

        const QivEglConfig blit_cfg =
            backend->supports_no_config_context_ ? nullptr : backend->default_config_;

        // Probe highest conformant OpenGL ES 3.x minor version backed by this ANGLE display (3.2 -> 3.1 -> 3.0).
        for (const QivEglInt probe_minor : {2, 1, 0}) {
            const QivEglInt ctx_attribs[] = {
                kEglContextMajorVersion, 3,
                kEglContextMinorVersion, probe_minor,
                kEglNone,
            };
            backend->blit_ctx_ = backend->procs_.eglCreateContext(
                backend->display_, blit_cfg, nullptr, ctx_attribs);
            if (backend->blit_ctx_ == nullptr && blit_cfg == nullptr) {
                backend->supports_no_config_context_ = false;
                backend->blit_ctx_ = backend->procs_.eglCreateContext(
                    backend->display_, backend->default_config_, nullptr, ctx_attribs);
            }
            if (backend->blit_ctx_ != nullptr) {
                backend->backed_gles_version_ = 0x30000u | static_cast<uint32_t>(probe_minor);
                break;
            }
        }
        if (backend->blit_ctx_ == nullptr) {
            const QivEglInt fallback_attribs[] = {kEglContextClientVersion, 3, kEglNone};
            backend->blit_ctx_ = backend->procs_.eglCreateContext(
                backend->display_, backend->default_config_, nullptr, fallback_attribs);
            backend->backed_gles_version_ = 0x30000u;
        }
        if (backend->blit_ctx_ == nullptr) {
            return std::unexpected(format_egl_err("eglCreateContext(internal blit ES3)", backend->procs_.eglGetError()));
        }
        const QivEglInt pb_attribs[] = {0x3057, 1, 0x3056, 1, kEglNone};
        backend->blit_surface_ = backend->procs_.eglCreatePbufferSurface(
            backend->display_, backend->default_config_, pb_attribs);
        if (backend->blit_surface_ == nullptr) {
            return std::unexpected(format_egl_err("eglCreatePbufferSurface(internal blit)", backend->procs_.eglGetError()));
        }
        if (backend->procs_.eglMakeCurrent(
                backend->display_, backend->blit_surface_, backend->blit_surface_, backend->blit_ctx_) == kEglFalse) {
            return std::unexpected(format_egl_err("eglMakeCurrent(internal blit)", backend->procs_.eglGetError()));
        }
        constexpr uint32_t kGlExtensions = 0x1F03u;
        if (const auto* r = backend->procs_.glGetString(kGlRenderer)) {
            backend->gl_renderer_ = reinterpret_cast<const char*>(r);
        }
        if (const auto* v = backend->procs_.glGetString(kGlVersion)) {
            backend->gl_version_ = reinterpret_cast<const char*>(v);
        }
        if (const auto* exts = backend->procs_.glGetString(kGlExtensions)) {
            const std::string ext_padded = std::string(" ") + reinterpret_cast<const char*>(exts) + " ";
            const auto has_ext = [&ext_padded](const char* name) {
                return ext_padded.find(std::string(" ") + name + " ") != std::string::npos;
            };
            backend->supports_bc1_ = has_ext("GL_EXT_texture_compression_dxt1");
            backend->supports_bc3_ = has_ext("GL_ANGLE_texture_compression_dxt5") ||
                                     has_ext("GL_EXT_texture_compression_s3tc");
            backend->supports_s3tc_srgb_ = has_ext("GL_EXT_texture_compression_s3tc_srgb");
            backend->supports_bc7_ = has_ext("GL_EXT_texture_compression_bptc");
            if (has_ext("GL_KHR_parallel_shader_compile") &&
                backend->procs_.glMaxShaderCompilerThreadsKHR != nullptr) {
                const uint32_t hw = std::thread::hardware_concurrency();
                const uint32_t compiler_threads = std::clamp(hw / 2u, 2u, 4u);
                backend->procs_.glMaxShaderCompilerThreadsKHR(compiler_threads);
                backend->parallel_shader_compile_active_ = true;
            }
        }
        backend->procs_.glGenFramebuffers(1, &backend->blit_src_fbo_);
        backend->procs_.glGenFramebuffers(1, &backend->blit_dst_fbo_);
        backend->procs_.glGenTextures(1, &backend->blit_src_tex_);
        backend->procs_.glGenTextures(1, &backend->blit_dst_tex_);
        backend->procs_.glGenTextures(1, &backend->blit_resolve_tex_);
        auto configure_blit_tex = [&](GLuint tex) {
            backend->procs_.glBindTexture(kGlTexture2D, tex);
            backend->procs_.glTexParameteri(kGlTexture2D, kGlTextureMinFilter, kGlNearest);
            backend->procs_.glTexParameteri(kGlTexture2D, kGlTextureMagFilter, kGlNearest);
            backend->procs_.glTexParameteri(kGlTexture2D, kGlTextureWrapS, kGlClampToEdge);
            backend->procs_.glTexParameteri(kGlTexture2D, kGlTextureWrapT, kGlClampToEdge);
        };
        configure_blit_tex(backend->blit_src_tex_);
        configure_blit_tex(backend->blit_dst_tex_);
        configure_blit_tex(backend->blit_resolve_tex_);
        backend->blit_resolve_w_ = 0u;
        backend->blit_resolve_h_ = 0u;
        backend->procs_.glBindTexture(kGlTexture2D, 0u);
        (void)backend->procs_.eglMakeCurrent(backend->display_, nullptr, nullptr, nullptr);
        if (backend->procs_.eglReleaseThread != nullptr) {
            (void)backend->procs_.eglReleaseThread();
        }
        if (backend->blit_src_fbo_ == 0u || backend->blit_dst_fbo_ == 0u ||
            backend->blit_src_tex_ == 0u || backend->blit_dst_tex_ == 0u ||
            backend->blit_resolve_tex_ == 0u) {
            return std::unexpected("AngleBackend::create: failed allocating internal Y-flip blit GL objects");
        }
        if (backend->angle_vulkan_active_ && backend->vk_copy_test_hooks_.fail_vk_post_init) {
            return std::unexpected("AngleBackend::create: test-injected ANGLE Vulkan post-init failure");
        }
        return {};
    };

    // Attempt zero-copy ANGLE Vulkan (ES 3.2) when requested/Auto on a hardware GPU.
    std::string vk_diag;
    const bool try_angle_vulkan =
        (preferred_sub_backend != AngleSubBackend::D3D11) && !ui_is_software;
    if (try_angle_vulkan) {
        auto try_init_vk = [&]() -> bool {
            if (backend->procs_.eglGetPlatformDisplay == nullptr ||
                backend->procs_.eglQueryDisplayAttribEXT == nullptr ||
                backend->procs_.eglQueryDeviceAttribEXT == nullptr ||
                backend->procs_.eglLockVulkanQueueANGLE == nullptr ||
                backend->procs_.eglUnlockVulkanQueueANGLE == nullptr ||
                backend->procs_.glAcquireTexturesANGLE == nullptr ||
                backend->procs_.glReleaseTexturesANGLE == nullptr) {
                vk_diag = "ANGLE Vulkan interop EGL/GL extensions unavailable";
                return false;
            }
            std::array<uint8_t, 16> device_uuid{};
            if (!resolve_vk_uuid_for_luid(ui_adapter_desc.AdapterLuid, device_uuid)) {
                vk_diag = "No hardware Vulkan 1.1 device matches DXGI AdapterLuid";
                return false;
            }

            static constexpr const char* kVkEnabledFeatures[] = {
                "warmUpPipelineCacheAtLink",
                "enableParallelCompileAndLink",
                nullptr,
            };
            const QivEglAttrib vk_dpy_attribs[] = {
                kEglPlatformAngleTypeAngle, kEglPlatformAngleTypeVulkanAngle,
                kEglPlatformAngleDeviceTypeAngle, kEglPlatformAngleDeviceTypeHardwareAngle,
                kEglPlatformAngleVulkanDeviceUuidAngle, reinterpret_cast<QivEglAttrib>(device_uuid.data()),
                kEglFeatureOverridesEnabledAngle, reinterpret_cast<QivEglAttrib>(kVkEnabledFeatures),
                kEglNone,
            };
            QivEglDisplay vk_dpy = backend->procs_.eglGetPlatformDisplay(
                kEglPlatformAngleAngle, nullptr, vk_dpy_attribs);
            if (vk_dpy == nullptr) {
                vk_diag = format_egl_err("eglGetPlatformDisplay(ANGLE Vulkan)", backend->procs_.eglGetError());
                return false;
            }
            QivEglInt maj = 0;
            QivEglInt min = 0;
            if (!angle_display_acquire(vk_dpy, backend->procs_.eglInitialize, backend->procs_.eglTerminate, &maj, &min)) {
                vk_diag = format_egl_err("eglInitialize(ANGLE Vulkan)", backend->procs_.eglGetError());
                return false;
            }

            auto cleanup_vk_dpy = [&](std::unique_ptr<AngleVulkanState>& st) noexcept {
                if (st) {
                    if (st->fence != VK_NULL_HANDLE && st->destroy_fence != nullptr) {
                        st->destroy_fence(st->device, st->fence, nullptr);
                    }
                    if (st->cmd_pool != VK_NULL_HANDLE && st->destroy_cmd_pool != nullptr) {
                        st->destroy_cmd_pool(st->device, st->cmd_pool, nullptr);
                    }
                    st.reset();
                }
                (void)angle_display_release(vk_dpy, backend->procs_.eglTerminate);
            };

            std::unique_ptr<AngleVulkanState> st = std::make_unique<AngleVulkanState>();
            QivEglAttrib egl_dev_val = 0;
            if (backend->procs_.eglQueryDisplayAttribEXT(vk_dpy, kEglDeviceExt, &egl_dev_val) == kEglFalse ||
                egl_dev_val == 0) {
                vk_diag = "eglQueryDisplayAttribEXT(EGL_DEVICE_EXT) failed";
                cleanup_vk_dpy(st);
                return false;
            }
            QivEglDeviceEXT vk_egl_dev = reinterpret_cast<QivEglDeviceEXT>(egl_dev_val);

            QivEglAttrib inst_v = 0, phys_v = 0, dev_v = 0, q_v = 0, qf_v = 0, gipa_v = 0, exts_v = 0;
            if (backend->procs_.eglQueryDeviceAttribEXT(vk_egl_dev, kEglVulkanInstanceAngle, &inst_v) == kEglFalse ||
                backend->procs_.eglQueryDeviceAttribEXT(vk_egl_dev, kEglVulkanPhysicalDeviceAngle, &phys_v) == kEglFalse ||
                backend->procs_.eglQueryDeviceAttribEXT(vk_egl_dev, kEglVulkanDeviceAngle, &dev_v) == kEglFalse ||
                backend->procs_.eglQueryDeviceAttribEXT(vk_egl_dev, kEglVulkanQueueAngle, &q_v) == kEglFalse ||
                backend->procs_.eglQueryDeviceAttribEXT(vk_egl_dev, kEglVulkanQueueFamilyIndexAngle, &qf_v) == kEglFalse ||
                backend->procs_.eglQueryDeviceAttribEXT(vk_egl_dev, kEglVulkanGetInstanceProcAddr, &gipa_v) == kEglFalse ||
                backend->procs_.eglQueryDeviceAttribEXT(vk_egl_dev, kEglVulkanDeviceExtensionsAngle, &exts_v) == kEglFalse ||
                inst_v == 0 || phys_v == 0 || dev_v == 0 || q_v == 0 || gipa_v == 0 || exts_v == 0) {
                vk_diag = "EGL_ANGLE_device_vulkan attribute query failed";
                cleanup_vk_dpy(st);
                return false;
            }

            constexpr size_t kMaxAngleVulkanDeviceExts = 4096u;
            bool has_ext_mem_win32 = false;
            bool has_keyed_mutex = false;
            const char* const* dev_exts = reinterpret_cast<const char* const*>(exts_v);
            for (size_t i = 0u; i < kMaxAngleVulkanDeviceExts && dev_exts[i] != nullptr; ++i) {
                if (std::strcmp(dev_exts[i], VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME) == 0) {
                    has_ext_mem_win32 = true;
                } else if (std::strcmp(dev_exts[i], VK_KHR_WIN32_KEYED_MUTEX_EXTENSION_NAME) == 0) {
                    has_keyed_mutex = true;
                }
            }
            if (!has_ext_mem_win32 || !has_keyed_mutex) {
                vk_diag = "ANGLE VkDevice lacks VK_KHR_external_memory_win32 or VK_KHR_win32_keyed_mutex";
                cleanup_vk_dpy(st);
                return false;
            }

            st->instance = reinterpret_cast<VkInstance>(inst_v);
            st->physical_device = reinterpret_cast<VkPhysicalDevice>(phys_v);
            st->device = reinterpret_cast<VkDevice>(dev_v);
            st->queue = reinterpret_cast<VkQueue>(q_v);
            st->queue_family_index = static_cast<uint32_t>(qf_v);
            st->gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(gipa_v);

            auto load_inst = [&](const char* name, auto& fn) noexcept {
                fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(st->gipa(st->instance, name));
                return fn != nullptr;
            };
            if (!load_inst("vkGetDeviceProcAddr", st->gdpa) ||
                !load_inst("vkGetPhysicalDeviceProperties2", st->get_phys_props2) ||
                !load_inst("vkGetPhysicalDeviceMemoryProperties", st->get_phys_mem_props)) {
                vk_diag = "Failed resolving Vulkan instance entry points on ANGLE display";
                cleanup_vk_dpy(st);
                return false;
            }

            // Verify ANGLE picked the EXACT physical device matching DXGI AdapterLuid.
            VkPhysicalDeviceIDProperties actual_id{};
            actual_id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
            VkPhysicalDeviceProperties2 actual_props{};
            actual_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            actual_props.pNext = &actual_id;
            st->get_phys_props2(st->physical_device, &actual_props);
            if (actual_id.deviceLUIDValid != VK_TRUE ||
                std::memcmp(actual_id.deviceLUID, &ui_adapter_desc.AdapterLuid, sizeof(LUID)) != 0) {
                vk_diag = "ANGLE Vulkan physical device LUID mismatch";
                cleanup_vk_dpy(st);
                return false;
            }
            st->get_phys_mem_props(st->physical_device, &st->mem_props);

            auto load_dev = [&](const char* name, auto& fn) noexcept {
                fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(st->gdpa(st->device, name));
                return fn != nullptr;
            };
            const bool dev_ok =
                load_dev("vkGetMemoryWin32HandlePropertiesKHR", st->get_win32_handle_props) &&
                load_dev("vkCreateImage", st->create_image) &&
                load_dev("vkDestroyImage", st->destroy_image) &&
                load_dev("vkGetImageMemoryRequirements", st->get_img_mem_reqs) &&
                load_dev("vkAllocateMemory", st->alloc_mem) &&
                load_dev("vkFreeMemory", st->free_mem) &&
                load_dev("vkBindImageMemory", st->bind_img_mem) &&
                load_dev("vkCreateCommandPool", st->create_cmd_pool) &&
                load_dev("vkDestroyCommandPool", st->destroy_cmd_pool) &&
                load_dev("vkAllocateCommandBuffers", st->alloc_cmd_bufs) &&
                load_dev("vkResetCommandBuffer", st->reset_cmd_buf) &&
                load_dev("vkBeginCommandBuffer", st->begin_cmd_buf) &&
                load_dev("vkEndCommandBuffer", st->end_cmd_buf) &&
                load_dev("vkCmdPipelineBarrier", st->cmd_barrier) &&
                load_dev("vkCmdCopyImage", st->cmd_copy_image) &&
                load_dev("vkCreateFence", st->create_fence) &&
                load_dev("vkDestroyFence", st->destroy_fence) &&
                load_dev("vkResetFences", st->reset_fences) &&
                load_dev("vkWaitForFences", st->wait_fences) &&
                load_dev("vkQueueSubmit", st->queue_submit) &&
                load_dev("vkQueueWaitIdle", st->queue_wait_idle);
            if (!dev_ok) {
                vk_diag = "Failed resolving required Vulkan device procs on ANGLE VkDevice";
                cleanup_vk_dpy(st);
                return false;
            }

            VkCommandPoolCreateInfo pool_ci{};
            pool_ci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
            pool_ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            pool_ci.queueFamilyIndex = st->queue_family_index;
            if (st->create_cmd_pool(st->device, &pool_ci, nullptr, &st->cmd_pool) != VK_SUCCESS) {
                vk_diag = "vkCreateCommandPool on ANGLE VkDevice failed";
                cleanup_vk_dpy(st);
                return false;
            }

            VkCommandBufferAllocateInfo cb_ai{};
            cb_ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            cb_ai.commandPool = st->cmd_pool;
            cb_ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cb_ai.commandBufferCount = 1u;
            if (st->alloc_cmd_bufs(st->device, &cb_ai, &st->cmd_buf) != VK_SUCCESS) {
                vk_diag = "vkAllocateCommandBuffers on ANGLE VkDevice failed";
                cleanup_vk_dpy(st);
                return false;
            }

            VkFenceCreateInfo fence_ci{};
            fence_ci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
            if (st->create_fence(st->device, &fence_ci, nullptr, &st->fence) != VK_SUCCESS) {
                vk_diag = "vkCreateFence on ANGLE VkDevice failed";
                cleanup_vk_dpy(st);
                return false;
            }

            backend->display_ = vk_dpy;
            backend->egl_major_ = maj;
            backend->egl_minor_ = min;
            backend->vk_state_ = std::move(st);
            backend->angle_vulkan_active_ = true;
            return true;
        };

        // Tears down all partial display/Vulkan/GL objects so Auto mode can cleanly fall back to ANGLE D3D11.
        auto reset_display_and_gl_state = [&]() noexcept {
            if (backend->display_ != nullptr && backend->procs_.eglMakeCurrent != nullptr) {
                if (backend->blit_ctx_ != nullptr && backend->blit_surface_ != nullptr &&
                    backend->procs_.eglMakeCurrent(
                        backend->display_, backend->blit_surface_, backend->blit_surface_, backend->blit_ctx_) == kEglTrue) {
                    if (backend->blit_src_fbo_ != 0u && backend->procs_.glDeleteFramebuffers != nullptr) {
                        backend->procs_.glDeleteFramebuffers(1, &backend->blit_src_fbo_);
                    }
                    if (backend->blit_dst_fbo_ != 0u && backend->procs_.glDeleteFramebuffers != nullptr) {
                        backend->procs_.glDeleteFramebuffers(1, &backend->blit_dst_fbo_);
                    }
                    if (backend->blit_src_tex_ != 0u && backend->procs_.glDeleteTextures != nullptr) {
                        backend->procs_.glDeleteTextures(1, &backend->blit_src_tex_);
                    }
                    if (backend->blit_dst_tex_ != 0u && backend->procs_.glDeleteTextures != nullptr) {
                        backend->procs_.glDeleteTextures(1, &backend->blit_dst_tex_);
                    }
                    if (backend->blit_resolve_tex_ != 0u && backend->procs_.glDeleteTextures != nullptr) {
                        backend->procs_.glDeleteTextures(1, &backend->blit_resolve_tex_);
                    }
                    backend->blit_src_fbo_ = 0u;
                    backend->blit_dst_fbo_ = 0u;
                    backend->blit_src_tex_ = 0u;
                    backend->blit_dst_tex_ = 0u;
                    backend->blit_resolve_tex_ = 0u;
                    backend->blit_resolve_w_ = 0u;
                    backend->blit_resolve_h_ = 0u;
                }
                (void)backend->procs_.eglMakeCurrent(backend->display_, nullptr, nullptr, nullptr);
            }
            if (backend->blit_surface_ != nullptr && backend->procs_.eglDestroySurface != nullptr) {
                (void)backend->procs_.eglDestroySurface(backend->display_, backend->blit_surface_);
                backend->blit_surface_ = nullptr;
            }
            if (backend->blit_ctx_ != nullptr && backend->procs_.eglDestroyContext != nullptr) {
                (void)backend->procs_.eglDestroyContext(backend->display_, backend->blit_ctx_);
                backend->blit_ctx_ = nullptr;
            }
            backend->default_config_ = nullptr;
            backend->msaa2_config_ = nullptr;
            backend->msaa4_config_ = nullptr;
            backend->supports_no_config_context_ = false;
            backend->gl_renderer_.clear();
            backend->gl_version_.clear();
            backend->supports_bc1_ = false;
            backend->supports_bc3_ = false;
            backend->supports_s3tc_srgb_ = false;
            backend->supports_bc7_ = false;
            backend->parallel_shader_compile_active_ = false;
            backend->backed_gles_version_ = 0x30000u;

            if (backend->vk_state_) {
                if (backend->display_ != nullptr &&
                    backend->procs_.eglLockVulkanQueueANGLE != nullptr &&
                    backend->procs_.eglUnlockVulkanQueueANGLE != nullptr) {
                    backend->procs_.eglLockVulkanQueueANGLE(backend->display_);
                    if (backend->vk_state_->queue_wait_idle != nullptr &&
                        backend->vk_state_->queue != VK_NULL_HANDLE) {
                        (void)backend->vk_state_->queue_wait_idle(backend->vk_state_->queue);
                    }
                    if (backend->vk_state_->fence != VK_NULL_HANDLE &&
                        backend->vk_state_->destroy_fence != nullptr) {
                        backend->vk_state_->destroy_fence(
                            backend->vk_state_->device, backend->vk_state_->fence, nullptr);
                        backend->vk_state_->fence = VK_NULL_HANDLE;
                    }
                    if (backend->vk_state_->cmd_pool != VK_NULL_HANDLE &&
                        backend->vk_state_->destroy_cmd_pool != nullptr) {
                        backend->vk_state_->destroy_cmd_pool(
                            backend->vk_state_->device, backend->vk_state_->cmd_pool, nullptr);
                        backend->vk_state_->cmd_pool = VK_NULL_HANDLE;
                        backend->vk_state_->cmd_buf = VK_NULL_HANDLE;
                    }
                    backend->procs_.eglUnlockVulkanQueueANGLE(backend->display_);
                }
                backend->vk_state_.reset();
            }

            const QivEglDisplay dead_dpy = backend->display_;
            bool terminated_dead_dpy = false;
            if (backend->display_ != nullptr) {
                terminated_dead_dpy = angle_display_release(backend->display_, backend->procs_.eglTerminate);
                backend->display_ = nullptr;
            }
            if (backend->shader_cache_) {
                {
                    std::lock_guard lock(g_angle_blob_cache_mutex);
                    std::erase_if(g_angle_blob_caches, [&](const auto& entry) {
                        return (terminated_dead_dpy && entry.first == dead_dpy) ||
                               entry.second.expired() ||
                               entry.second.lock() == backend->shader_cache_;
                    });
                }
                if (t_angle_blob_cache.lock() == backend->shader_cache_) {
                    t_angle_blob_cache.reset();
                }
                backend->shader_cache_.reset();
            }
            if (backend->egl_device_ != nullptr && backend->procs_.eglReleaseDeviceANGLE != nullptr) {
                (void)backend->procs_.eglReleaseDeviceANGLE(backend->egl_device_);
                backend->egl_device_ = nullptr;
            }
            backend->egl_major_ = 0;
            backend->egl_minor_ = 0;
            backend->angle_vulkan_active_ = false;
            if (backend->procs_.eglReleaseThread != nullptr) {
                (void)backend->procs_.eglReleaseThread();
            }
        };

        if (try_init_vk()) {
            auto vk_gl_res = init_gl_context_and_blit();
            if (!vk_gl_res.has_value()) {
                vk_diag = vk_gl_res.error();
                reset_display_and_gl_state();
                if (preferred_sub_backend == AngleSubBackend::Vulkan) {
                    return std::unexpected("AngleBackend::create(Vulkan): " + vk_diag);
                }
                std::fprintf(stderr,
                             "[QivAngle] ANGLE Vulkan post-init failed (%s); falling back to ANGLE D3D11 (ES 3.0)\n",
                             vk_diag.c_str());
            }
        } else {
            if (preferred_sub_backend == AngleSubBackend::Vulkan) {
                return std::unexpected("AngleBackend::create(Vulkan): " + vk_diag);
            }
            std::fprintf(stderr,
                         "[QivAngle] ANGLE Vulkan unavailable (%s); falling back to ANGLE D3D11 (ES 3.0)\n",
                         vk_diag.c_str());
        }
    }

    if (!backend->angle_vulkan_active_) {
        D3D_FEATURE_LEVEL obtained_level = D3D_FEATURE_LEVEL_11_0;
        const HRESULT dev_hr = D3D11CreateDevice(
            ui_adapter.Get(),
            D3D_DRIVER_TYPE_UNKNOWN,
            nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels,
            static_cast<UINT>(std::size(levels)),
            D3D11_SDK_VERSION,
            &backend->angle_device_,
            &obtained_level,
            &backend->angle_context_);
        if (FAILED(dev_hr)) {
            char buf[128];
            std::snprintf(buf, sizeof(buf), "AngleBackend::create: D3D11CreateDevice(ANGLE) failed (0x%08X)",
                          static_cast<unsigned>(dev_hr));
            return std::unexpected(std::string(buf));
        }
        Microsoft::WRL::ComPtr<ID3D11Multithread> multithread;
        if (SUCCEEDED(backend->angle_device_.As(&multithread))) {
            multithread->SetMultithreadProtected(TRUE);
        }

        backend->egl_device_ = backend->procs_.eglCreateDeviceANGLE(
            kEglD3D11DeviceAngle,
            static_cast<void*>(backend->angle_device_.Get()),
            nullptr);
        if (backend->egl_device_ == nullptr) {
            return std::unexpected(
                format_egl_err("eglCreateDeviceANGLE(EGL_D3D11_DEVICE_ANGLE)", backend->procs_.eglGetError()));
        }

        backend->display_ = backend->procs_.eglGetPlatformDisplayEXT(
            kEglPlatformDeviceExt,
            backend->egl_device_,
            nullptr);
        if (backend->display_ == nullptr) {
            return std::unexpected(
                format_egl_err("eglGetPlatformDisplayEXT(EGL_PLATFORM_DEVICE_EXT)", backend->procs_.eglGetError()));
        }

        if (!angle_display_acquire(
                backend->display_, backend->procs_.eglInitialize, backend->procs_.eglTerminate,
                &backend->egl_major_, &backend->egl_minor_)) {
            const auto err = format_egl_err("eglInitialize", backend->procs_.eglGetError());
            backend->display_ = nullptr;
            return std::unexpected(err);
        }

        if (auto d3d_gl_res = init_gl_context_and_blit(); !d3d_gl_res.has_value()) {
            return std::unexpected(d3d_gl_res.error());
        }
    }

    // Create a dedicated D3D11 compute device on the same adapter for GPU ASTC/ETC2 -> BC1/BC3/BC7
    // transcoding so compute dispatches never mutate ANGLE's D3D11 StateManager11.
    D3D_FEATURE_LEVEL compute_level = D3D_FEATURE_LEVEL_11_0;
    if (SUCCEEDED(D3D11CreateDevice(
            ui_adapter.Get(),
            D3D_DRIVER_TYPE_UNKNOWN,
            nullptr,
            0u,
            levels,
            static_cast<UINT>(std::size(levels)),
            D3D11_SDK_VERSION,
            &backend->compute_device_,
            &compute_level,
            &backend->compute_context_)) &&
        backend->compute_device_ != nullptr) {
        auto tc = TextureTranscoder::create(backend->compute_device_.Get());
        if (tc.has_value()) {
            backend->transcoder_ = std::move(*tc);
        }
    }

    return backend;
}

uint32_t AngleBackend::map_compressed_gl_format(uint32_t gl_internalformat) const noexcept {
    if (!transcoder_ || !is_transcodable_compressed_gl_format(gl_internalformat)) {
        return gl_internalformat;
    }
    auto plan = validate_compressed_upload(gl_internalformat, 4u, 4u, 16u);
    if (!plan) {
        return gl_internalformat;
    }
    switch (plan->dst_bc_format) {
        case BcTargetFormat::Bc1Unorm: return supports_bc1_ ? plan->dst_gl_format : gl_internalformat;
        case BcTargetFormat::Bc1Srgb:
            return (supports_bc1_ && supports_s3tc_srgb_) ? plan->dst_gl_format : gl_internalformat;
        case BcTargetFormat::Bc3Unorm: return supports_bc3_ ? plan->dst_gl_format : gl_internalformat;
        case BcTargetFormat::Bc3Srgb:
            return (supports_bc3_ && supports_s3tc_srgb_) ? plan->dst_gl_format : gl_internalformat;
        case BcTargetFormat::Bc4Unorm:
        case BcTargetFormat::Bc4Snorm:
        case BcTargetFormat::Bc5Unorm:
        case BcTargetFormat::Bc5Snorm: return gl_internalformat;
        case BcTargetFormat::Bc7Unorm:
        case BcTargetFormat::Bc7Srgb: return supports_bc7_ ? plan->dst_gl_format : gl_internalformat;
    }
    return gl_internalformat;
}

bool AngleBackend::transcode_compressed_upload(
    uint32_t gl_internalformat,
    uint32_t width,
    uint32_t height,
    const void* data,
    uint32_t image_size,
    uint32_t& out_bc_gl_format,
    std::vector<uint8_t>& out_bc_bytes) {
    if (!transcoder_ || !compute_context_ || data == nullptr) {
        return false;
    }
    auto plan = validate_compressed_upload(gl_internalformat, width, height, image_size);
    if (!plan) {
        return false;
    }
    const bool target_supported = [&]() noexcept {
        switch (plan->dst_bc_format) {
            case BcTargetFormat::Bc1Unorm: return supports_bc1_;
            case BcTargetFormat::Bc1Srgb:  return supports_bc1_ && supports_s3tc_srgb_;
            case BcTargetFormat::Bc3Unorm: return supports_bc3_;
            case BcTargetFormat::Bc3Srgb:  return supports_bc3_ && supports_s3tc_srgb_;
            case BcTargetFormat::Bc4Unorm:
            case BcTargetFormat::Bc4Snorm:
            case BcTargetFormat::Bc5Unorm:
            case BcTargetFormat::Bc5Snorm: return false;
            case BcTargetFormat::Bc7Unorm:
            case BcTargetFormat::Bc7Srgb:  return supports_bc7_;
        }
        return false;
    }();
    if (!target_supported) {
        return false;
    }
    std::lock_guard lock(transcoder_mutex_);
    auto bytes = transcoder_->transcode_to_bc_bytes(compute_context_.Get(), *plan, data, image_size);
    if (!bytes) {
        return false;
    }
    out_bc_gl_format = plan->dst_gl_format;
    out_bc_bytes = std::move(*bytes);
    return true;
}

void AngleBackend::bind_thread_blob_cache() const noexcept {
    if (shader_cache_) {
        t_angle_blob_cache = shader_cache_;
    } else {
        t_angle_blob_cache.reset();
    }
}

qiv::devices::RenderSessionFactory AngleBackend::create_session_factory() {
    return [this](uint32_t) -> std::unique_ptr<qiv::devices::IAsgContextHandler> {
        return std::make_unique<AngleRenderSession>(*this);
    };
}

size_t AngleBackend::color_buffer_count() const noexcept {
    std::lock_guard lock(obj_mutex_);
    size_t active = 0u;
    for (const auto& [id, cb] : color_buffers_) {
        if (cb.ref_count > 0u) {
            ++active;
        }
    }
    return active;
}

uint64_t AngleBackend::uid_color_buffer_bytes(uint32_t uid) const noexcept {
    std::lock_guard lock(obj_mutex_);
    uint64_t total = 0ULL;
    for (const auto& [id, cb] : color_buffers_) {
        if (cb.ref_count > 0u && cb.charged_uid == uid) {
            total += cb.estimated_bytes;
        }
    }
    return total;
}

std::vector<uint32_t> AngleBackend::color_buffer_ids_for_uid(uint32_t uid) const {
    std::lock_guard lock(obj_mutex_);
    std::vector<uint32_t> ids;
    for (const auto& [id, cb] : color_buffers_) {
        if (cb.ref_count > 0u && cb.charged_uid == uid) {
            ids.push_back(id);
        }
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

void AngleBackend::flush_dormant_color_buffers() noexcept {
    {
        std::lock_guard lock(obj_mutex_);
        reap_dormant_color_buffers_locked(true);
    }
    vk_maybe_drain_retired_images();
}

size_t AngleBackend::sync_count() const noexcept {
    std::lock_guard lock(obj_mutex_);
    return syncs_.size();
}

UidUsage AngleBackend::uid_usage(uint32_t uid) const noexcept {
    std::lock_guard lock(obj_mutex_);
    return quota_.uid_usage(uid);
}

void AngleBackend::set_quota_limits_for_testing(AngleQuotaLimits limits) noexcept {
    std::lock_guard lock(obj_mutex_);
    quota_.set_limits(limits);
}

void AngleBackend::set_token_rng_for_testing(TokenRngFn fn) noexcept {
    std::lock_guard lock(obj_mutex_);
    token_rng_ = (fn != nullptr) ? fn : &mint_color_buffer_token;
}

std::shared_ptr<ProcessResourceGroup> AngleBackend::acquire_process_group_locked(
    uint64_t owner_pid,
    qiv::devices::GuestPrincipal principal) {
    if (owner_pid == 0ULL) {
        auto group = std::make_shared<ProcessResourceGroup>();
        group->group_id = (1ULL << 63) | next_synthetic_group_id_++;
        group->owner_pid = 0ULL;
        group->principal = principal;
        group->active_sessions = 1u;
        return group;
    }
    auto it = process_groups_.find(owner_pid);
    if (it != process_groups_.end() && it->second != nullptr &&
        it->second->principal.uid == principal.uid) {
        it->second->active_sessions += 1u;
        return it->second;
    }
    auto group = std::make_shared<ProcessResourceGroup>();
    group->group_id = owner_pid;
    group->owner_pid = owner_pid;
    group->principal = principal;
    group->active_sessions = 1u;
    process_groups_.insert_or_assign(owner_pid, group);
    return group;
}

void AngleBackend::release_process_group_locked(const std::shared_ptr<ProcessResourceGroup>& group) {
    if (!group) {
        return;
    }
    if (group->active_sessions > 0u) {
        group->active_sessions -= 1u;
    }
    if (group->active_sessions > 0u) {
        return;
    }
    if (group->owner_pid != 0ULL) {
        process_groups_.erase(group->owner_pid);
    }
    for (uint64_t sync_id : group->owned_syncs) {
        destroy_sync(sync_id);
    }
    group->owned_syncs.clear();
    for (uint32_t img_id : group->owned_images) {
        (void)destroy_image(img_id);
    }
    group->owned_images.clear();
    for (uint32_t ctx_id : group->owned_contexts) {
        destroy_context(ctx_id);
    }
    group->owned_contexts.clear();
    for (uint32_t surf_id : group->owned_surfaces) {
        destroy_window_surface(surf_id);
    }
    group->owned_surfaces.clear();
    for (const auto& [cb_id, ref_cnt] : group->held_color_buffers) {
        for (uint32_t i = 0u; i < ref_cnt; ++i) {
            close_color_buffer(cb_id);
        }
    }
    group->held_color_buffers.clear();
}

int32_t AngleBackend::egl_initialize(int32_t* major, int32_t* minor) const noexcept {
    if (major != nullptr) {
        *major = egl_major_;
    }
    if (minor != nullptr) {
        *minor = egl_minor_;
    }
    return 1;
}

int32_t AngleBackend::egl_choose_config(uint32_t* configs, uint32_t max_configs) const noexcept {
    if (default_config_ == nullptr) {
        return 0;
    }
    if (configs != nullptr && max_configs > 0u) {
        configs[0] = 1u;
    }
    return 1;
}

QivEglConfig AngleBackend::resolve_host_egl_config(uint32_t config_id) const noexcept {
    if (config_id == 7u && msaa2_config_ != nullptr) {
        return msaa2_config_;
    }
    if (config_id == 8u && msaa4_config_ != nullptr) {
        return msaa4_config_;
    }
    return default_config_;
}

uint32_t AngleBackend::msaa_samples_for_config(uint32_t config_id) const noexcept {
    if (config_id == 7u && msaa2_config_ != nullptr) {
        return 2u;
    }
    if (config_id == 8u && msaa4_config_ != nullptr) {
        return 4u;
    }
    return 0u;
}

int32_t AngleBackend::egl_get_config_attrib(uint32_t config_id, int32_t attrib, int32_t* value) const noexcept {
    QivEglConfig cfg = (config_id >= 1u && config_id <= 8u) ? resolve_host_egl_config(config_id) : nullptr;
    if (cfg == nullptr || value == nullptr) {
        return 0;
    }
    QivEglInt val = 0;
    if (procs_.eglGetConfigAttrib(display_, cfg, attrib, &val) == kEglFalse) {
        return 0;
    }
    *value = val;
    return 1;
}

bool AngleBackend::allocate_shared_slot(
    BufferSlot& slot,
    uint32_t width,
    uint32_t height,
    bool create_egl_surface,
    uint32_t config_id) {
    release_slot(slot);
    if (width == 0u || height == 0u || width > 8192u || height > 8192u) {
        return false;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc = {1, 0};
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

    if (angle_vulkan_active_) {
        if (!ui_device_ || FAILED(ui_device_->CreateTexture2D(&td, nullptr, &slot.ui_texture))) {
            return false;
        }
        if (FAILED(slot.ui_texture.As(&slot.ui_mutex))) {
            release_slot(slot);
            return false;
        }
        if (FAILED(ui_device_->CreateShaderResourceView(slot.ui_texture.Get(), nullptr, &slot.ui_srv))) {
            release_slot(slot);
            return false;
        }
        Microsoft::WRL::ComPtr<IDXGIResource1> dxgi_res;
        if (FAILED(slot.ui_texture.As(&dxgi_res))) {
            release_slot(slot);
            return false;
        }
        HANDLE nt_handle = nullptr;
        if (FAILED(dxgi_res->CreateSharedHandle(
                nullptr,
                DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                nullptr,
                &nt_handle)) ||
            nt_handle == nullptr) {
            release_slot(slot);
            return false;
        }
        const bool imported = vk_import_d3d11_nt_handle(
            nt_handle, width, height, slot.vk_image, slot.vk_memory);
        CloseHandle(nt_handle);
        if (!imported) {
            release_slot(slot);
            return false;
        }
        slot.vk_layout_initialized = false;
        if (create_egl_surface) {
            const QivEglInt pb_attribs[] = {
                0x3057, static_cast<QivEglInt>(width),
                0x3056, static_cast<QivEglInt>(height),
                kEglNone,
            };
            slot.egl_surface = procs_.eglCreatePbufferSurface(
                display_, resolve_host_egl_config(config_id), pb_attribs);
            if (slot.egl_surface == nullptr) {
                release_slot(slot);
                return false;
            }
        }
        return true;
    }

    if (!angle_device_ || FAILED(angle_device_->CreateTexture2D(&td, nullptr, &slot.angle_texture))) {
        return false;
    }
    if (FAILED(slot.angle_texture.As(&slot.angle_mutex))) {
        release_slot(slot);
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIResource1> dxgi_res;
    if (FAILED(slot.angle_texture.As(&dxgi_res))) {
        release_slot(slot);
        return false;
    }
    HANDLE nt_handle = nullptr;
    if (FAILED(dxgi_res->CreateSharedHandle(
            nullptr,
            DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
            nullptr,
            &nt_handle)) ||
        nt_handle == nullptr) {
        release_slot(slot);
        return false;
    }

    const HRESULT open_hr = ui_device_->OpenSharedResource1(
        nt_handle, IID_PPV_ARGS(&slot.ui_texture));
    CloseHandle(nt_handle);
    if (FAILED(open_hr)) {
        release_slot(slot);
        return false;
    }
    if (FAILED(slot.ui_texture.As(&slot.ui_mutex))) {
        release_slot(slot);
        return false;
    }
    if (FAILED(ui_device_->CreateShaderResourceView(slot.ui_texture.Get(), nullptr, &slot.ui_srv))) {
        release_slot(slot);
        return false;
    }

    if (create_egl_surface) {
        const QivEglInt pbuffer_attribs[] = {kEglNone};
        slot.egl_surface = procs_.eglCreatePbufferFromClientBuffer(
            display_,
            kEglD3DTextureAngle,
            static_cast<QivEglClientBuffer>(slot.angle_texture.Get()),
            default_config_,
            pbuffer_attribs);
        if (slot.egl_surface == nullptr) {
            release_slot(slot);
            return false;
        }
    }
    return true;
}

void AngleBackend::release_slot(BufferSlot& slot) noexcept {
    const bool had_ui_res =
        (slot.ui_srv != nullptr) || (slot.ui_mutex != nullptr) || (slot.ui_texture != nullptr);
    const bool had_angle_res =
        (slot.angle_mutex != nullptr) || (slot.angle_texture != nullptr);
    if (slot.egl_surface != nullptr && procs_.eglDestroySurface != nullptr) {
        (void)procs_.eglDestroySurface(display_, slot.egl_surface);
        slot.egl_surface = nullptr;
    }
    if (slot.vk_image != 0ULL || slot.vk_memory != 0ULL) {
        vk_retire_image_and_memory(slot.vk_image, slot.vk_memory);
        slot.vk_image = 0ULL;
        slot.vk_memory = 0ULL;
    }
    slot.vk_layout_initialized = false;
    if (slot.angle_acquired && slot.angle_mutex) {
        if (angle_context_) {
            angle_context_->Flush();
        }
        (void)slot.angle_mutex->ReleaseSync(0);
        slot.angle_acquired = false;
    }
    slot.ui_srv.Reset();
    slot.ui_mutex.Reset();
    slot.ui_texture.Reset();
    slot.angle_mutex.Reset();
    slot.angle_texture.Reset();
    // Drain deferred D3D11 destruction on both devices so released shared NT-handle /
    // keyed-mutex textures immediately return OS handles even when SwapChain::Present()
    // is idle (headless soak or minimized window).
    if (had_ui_res && ui_context_) {
        ui_context_->Flush();
    }
    if (had_angle_res && angle_context_) {
        angle_context_->Flush();
    }
}

bool AngleBackend::allocate_surface_slots_locked(
    WindowSurfaceObj& surf,
    uint32_t width,
    uint32_t height) {
    if (width == 0 || height == 0 || width > 8192u || height > 8192u) {
        return false;
    }
    release_surface_slots_locked(surf);
    if (angle_vulkan_active_) {
        if (!vk_create_color_buffer_image(width, height, surf.vk_unattached_image, surf.vk_unattached_memory)) {
            return false;
        }
        VkImage raw_img = reinterpret_cast<VkImage>(surf.vk_unattached_image);
        const VkImageCreateInfo ci = make_cb_vk_image_create_info(width, height);
        const auto ci_ptr = reinterpret_cast<uintptr_t>(&ci);
        const QivEglInt img_attribs[] = {
            kEglVulkanImageCreateInfoHiAngle, static_cast<QivEglInt>((ci_ptr >> 32) & 0xFFFFFFFFULL),
            kEglVulkanImageCreateInfoLoAngle, static_cast<QivEglInt>(ci_ptr & 0xFFFFFFFFULL),
            kEglNone,
        };
        surf.vk_unattached_egl_image = procs_.eglCreateImageKHR(
            display_, nullptr, kEglVulkanImageAngle, static_cast<QivEglClientBuffer>(&raw_img), img_attribs);
        if (surf.vk_unattached_egl_image == nullptr) {
            release_surface_slots_locked(surf);
            return false;
        }
    }
    for (size_t i = 0; i < kSwapSlotCount; ++i) {
        if (!allocate_shared_slot(surf.slots[i], width, height, true, surf.config_id)) {
            release_surface_slots_locked(surf);
            return false;
        }
    }
    surf.width = width;
    surf.height = height;
    surf.write_idx = 0u;
    return true;
}

void AngleBackend::release_attached_render_surface_locked(WindowSurfaceObj& surf) noexcept {
    if (surf.attached_egl_image != nullptr && procs_.eglDestroyImageKHR != nullptr) {
        (void)procs_.eglDestroyImageKHR(display_, surf.attached_egl_image);
        surf.attached_egl_image = nullptr;
    }
    if (surf.attached_egl_surface != nullptr && procs_.eglDestroySurface != nullptr) {
        (void)procs_.eglDestroySurface(display_, surf.attached_egl_surface);
        surf.attached_egl_surface = nullptr;
    }
    surf.attached_render_tex.Reset();
    surf.attached_render_w = 0u;
    surf.attached_render_h = 0u;
}

void AngleBackend::release_surface_slots_locked(WindowSurfaceObj& surf) noexcept {
    release_attached_render_surface_locked(surf);
    if (surf.vk_unattached_egl_image != nullptr && procs_.eglDestroyImageKHR != nullptr) {
        (void)procs_.eglDestroyImageKHR(display_, surf.vk_unattached_egl_image);
        surf.vk_unattached_egl_image = nullptr;
    }
    if (surf.vk_unattached_image != 0ULL || surf.vk_unattached_memory != 0ULL) {
        vk_retire_image_and_memory(surf.vk_unattached_image, surf.vk_unattached_memory);
        surf.vk_unattached_image = 0ULL;
        surf.vk_unattached_memory = 0ULL;
    }
    for (auto& slot : surf.slots) {
        release_slot(slot);
    }
    surf.width = 0;
    surf.height = 0;
    surf.write_idx = 0;
}

bool AngleBackend::ensure_color_buffer_egl_image_locked(ColorBufferObj& cb) noexcept {
    if (cb.egl_image != nullptr) {
        return true;
    }
    if (procs_.eglCreateImageKHR == nullptr) {
        return false;
    }
    if (angle_vulkan_active_) {
        if (cb.vk_image == 0ULL) {
            return false;
        }
        VkImage raw_img = reinterpret_cast<VkImage>(cb.vk_image);
        const VkImageCreateInfo ci = make_cb_vk_image_create_info(cb.width, cb.height);
        const auto ci_ptr = reinterpret_cast<uintptr_t>(&ci);
        const QivEglInt img_attribs[] = {
            kEglVulkanImageCreateInfoHiAngle, static_cast<QivEglInt>((ci_ptr >> 32) & 0xFFFFFFFFULL),
            kEglVulkanImageCreateInfoLoAngle, static_cast<QivEglInt>(ci_ptr & 0xFFFFFFFFULL),
            kEglNone,
        };
        cb.egl_image = procs_.eglCreateImageKHR(
            display_, nullptr, kEglVulkanImageAngle, static_cast<QivEglClientBuffer>(&raw_img), img_attribs);
        return cb.egl_image != nullptr;
    }
    if (!cb.angle_texture) {
        return false;
    }
    cb.egl_image = procs_.eglCreateImageKHR(
        display_,
        nullptr,
        kEglD3D11TextureAngle,
        static_cast<QivEglClientBuffer>(cb.angle_texture.Get()),
        nullptr);
    return cb.egl_image != nullptr;
}

void AngleBackend::release_color_buffer_locked(ColorBufferObj& cb) noexcept {
    if (cb.vk_copy_ticket_done < cb.vk_copy_ticket_pending) {
        cb.vk_copy_ticket_done = cb.vk_copy_ticket_pending;
        cb.vk_copy_last_ok = false;
        vk_copy_cv_.notify_all();
    }
    if (cb.egl_image != nullptr && procs_.eglDestroyImageKHR != nullptr) {
        (void)procs_.eglDestroyImageKHR(display_, cb.egl_image);
        cb.egl_image = nullptr;
    }
    if (cb.vk_image != 0ULL || cb.vk_memory != 0ULL) {
        vk_retire_image_and_memory(cb.vk_image, cb.vk_memory);
        cb.vk_image = 0ULL;
        cb.vk_memory = 0ULL;
    }
    cb.angle_texture.Reset();
}

void AngleBackend::erase_color_buffer_locked(
    const std::unordered_map<uint32_t, ColorBufferObj>::iterator& it) noexcept {
    const uint32_t charged_uid = it->second.charged_uid;
    release_color_buffer_locked(it->second);
    color_buffers_.erase(it);
    quota_.release(AngleObjectKind::ColorBuffer, charged_uid);
}

void AngleBackend::close_color_buffer_locked(uint32_t color_buffer) noexcept {
    auto it = color_buffers_.find(color_buffer);
    if (it == color_buffers_.end()) {
        return;
    }
    if (it->second.ref_count > 1u) {
        --it->second.ref_count;
        return;
    }
    if (it->second.pending_adopt) {
        // Unadopted allocator rollback frees immediately without keeping a dormant entry.
        erase_color_buffer_locked(it);
        return;
    }
    if (it->second.ref_count == 1u) {
        // Retain adopted ColorBuffers briefly after last local close so in-flight Android Binder
        // parcels (e.g., TaskSnapshot.writeToParcel / ScreenCaptureResults) can still importBuffer().
        it->second.ref_count = 0u;
        it->second.zero_ref_at = std::chrono::steady_clock::now();
        if (it->second.vk_copy_ticket_done < it->second.vk_copy_ticket_pending) {
            it->second.vk_copy_ticket_done = it->second.vk_copy_ticket_pending;
            it->second.vk_copy_last_ok = false;
            vk_copy_cv_.notify_all();
        }
    }
    reap_dormant_color_buffers_locked(false);
}

void AngleBackend::reap_dormant_color_buffers_locked(bool force_all) noexcept {
    const auto now = std::chrono::steady_clock::now();
    std::vector<std::pair<std::chrono::steady_clock::time_point, uint32_t>> remaining_dormant;
    std::vector<uint32_t> to_erase;
    for (const auto& [id, cb] : color_buffers_) {
        if (cb.ref_count != 0u) {
            continue;
        }
        if (force_all || (now - cb.zero_ref_at) >= kZeroRefGracePeriod) {
            to_erase.push_back(id);
        } else {
            remaining_dormant.emplace_back(cb.zero_ref_at, id);
        }
    }
    if (!force_all && remaining_dormant.size() > kMaxDormantColorBuffers) {
        std::sort(
            remaining_dormant.begin(),
            remaining_dormant.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
        const size_t excess = remaining_dormant.size() - kMaxDormantColorBuffers;
        for (size_t i = 0u; i < excess; ++i) {
            to_erase.push_back(remaining_dormant[i].second);
        }
    }
    for (uint32_t id : to_erase) {
        if (auto it = color_buffers_.find(id); it != color_buffers_.end() && it->second.ref_count == 0u) {
            erase_color_buffer_locked(it);
        }
    }
}

void AngleBackend::reap_dormant_color_buffers_for_uid_locked(uint32_t uid) noexcept {
    std::vector<uint32_t> to_erase;
    for (const auto& [id, cb] : color_buffers_) {
        if (cb.ref_count == 0u && cb.charged_uid == uid) {
            to_erase.push_back(id);
        }
    }
    for (uint32_t id : to_erase) {
        if (auto it = color_buffers_.find(id); it != color_buffers_.end() && it->second.ref_count == 0u) {
            erase_color_buffer_locked(it);
        }
    }
}

void AngleBackend::reap_dormant_color_buffers_for_apps_locked() noexcept {
    std::vector<uint32_t> to_erase;
    for (const auto& [id, cb] : color_buffers_) {
        if (cb.ref_count == 0u && !qiv::devices::GuestPrincipal{cb.charged_uid, 0u}.is_system()) {
            to_erase.push_back(id);
        }
    }
    for (uint32_t id : to_erase) {
        if (auto it = color_buffers_.find(id); it != color_buffers_.end() && it->second.ref_count == 0u) {
            erase_color_buffer_locked(it);
        }
    }
}

QivEglSurface AngleBackend::resolve_surface_egl_locked(const WindowSurfaceObj& surf) const noexcept {
    if (surf.attached_cb != 0u) {
        return surf.attached_egl_surface;
    }
    return surf.slots[surf.write_idx].egl_surface;
}

bool AngleBackend::blit_flip_y_egl_images(
    QivEglImageKHR src_image,
    QivEglImageKHR dst_image,
    uint32_t width,
    uint32_t height) noexcept {
    if (src_image == nullptr || dst_image == nullptr || width == 0u || height == 0u ||
        width > 8192u || height > 8192u || blit_ctx_ == nullptr || blit_surface_ == nullptr ||
        blit_src_fbo_ == 0u || blit_dst_fbo_ == 0u || blit_src_tex_ == 0u || blit_dst_tex_ == 0u) {
        return false;
    }

    std::lock_guard angle_lock(angle_mutex_);
    const QivEglContext prev_ctx = procs_.eglGetCurrentContext();
    const QivEglSurface prev_draw =
        (prev_ctx != nullptr) ? procs_.eglGetCurrentSurface(kEglDraw) : nullptr;
    const QivEglSurface prev_read =
        (prev_ctx != nullptr) ? procs_.eglGetCurrentSurface(kEglRead) : nullptr;

    if (procs_.eglMakeCurrent(display_, blit_surface_, blit_surface_, blit_ctx_) == kEglFalse) {
        return false;
    }

    procs_.glBindTexture(kGlTexture2D, blit_src_tex_);
    procs_.glEGLImageTargetTexture2DOES(kGlTexture2D, src_image);
    procs_.glBindTexture(kGlTexture2D, blit_dst_tex_);
    procs_.glEGLImageTargetTexture2DOES(kGlTexture2D, dst_image);
    procs_.glBindTexture(kGlTexture2D, 0u);

    procs_.glBindFramebuffer(kGlReadFramebuffer, blit_src_fbo_);
    procs_.glFramebufferTexture2D(
        kGlReadFramebuffer, kGlColorAttachment0, kGlTexture2D, blit_src_tex_, 0);
    procs_.glBindFramebuffer(kGlDrawFramebuffer, blit_dst_fbo_);
    procs_.glFramebufferTexture2D(
        kGlDrawFramebuffer, kGlColorAttachment0, kGlTexture2D, blit_dst_tex_, 0);

    bool ok = false;
    if (procs_.glCheckFramebufferStatus(kGlReadFramebuffer) == kGlFramebufferComplete &&
        procs_.glCheckFramebufferStatus(kGlDrawFramebuffer) == kGlFramebufferComplete) {
        const auto w = static_cast<GLint>(width);
        const auto h = static_cast<GLint>(height);
        procs_.glBlitFramebuffer(0, 0, w, h, 0, h, w, 0, kGlColorBufferBit, kGlNearest);
        ok = true;
    }

    // Detach immediately so blit_ctx_ never retains dangling references to recycled EGLImages.
    procs_.glFramebufferTexture2D(kGlReadFramebuffer, kGlColorAttachment0, kGlTexture2D, 0u, 0);
    procs_.glFramebufferTexture2D(kGlDrawFramebuffer, kGlColorAttachment0, kGlTexture2D, 0u, 0);
    procs_.glBindFramebuffer(kGlReadFramebuffer, 0u);
    procs_.glBindFramebuffer(kGlDrawFramebuffer, 0u);
    procs_.glFlush();

    (void)procs_.eglMakeCurrent(display_, prev_draw, prev_read, prev_ctx);
    return ok;
}

bool AngleBackend::blit_surface_to_egl_image(
    QivEglSurface src_surface,
    QivEglImageKHR dst_image,
    uint32_t width,
    uint32_t height,
    bool flip_y,
    bool is_msaa) noexcept {
    if (src_surface == nullptr || dst_image == nullptr || width == 0u || height == 0u ||
        width > 8192u || height > 8192u || blit_ctx_ == nullptr || blit_surface_ == nullptr ||
        blit_dst_fbo_ == 0u || blit_dst_tex_ == 0u) {
        return false;
    }

    std::lock_guard angle_lock(angle_mutex_);
    const QivEglContext prev_ctx = procs_.eglGetCurrentContext();
    const QivEglSurface prev_draw =
        (prev_ctx != nullptr) ? procs_.eglGetCurrentSurface(kEglDraw) : nullptr;
    const QivEglSurface prev_read =
        (prev_ctx != nullptr) ? procs_.eglGetCurrentSurface(kEglRead) : nullptr;

    if (procs_.eglMakeCurrent(display_, blit_surface_, src_surface, blit_ctx_) == kEglFalse) {
        return false;
    }

    procs_.glBindTexture(kGlTexture2D, blit_dst_tex_);
    procs_.glEGLImageTargetTexture2DOES(kGlTexture2D, dst_image);
    procs_.glBindTexture(kGlTexture2D, 0u);

    procs_.glBindFramebuffer(kGlDrawFramebuffer, blit_dst_fbo_);
    procs_.glFramebufferTexture2D(
        kGlDrawFramebuffer, kGlColorAttachment0, kGlTexture2D, blit_dst_tex_, 0);

    bool ok = false;
    const auto w = static_cast<GLint>(width);
    const auto h = static_cast<GLint>(height);
    if (is_msaa && flip_y) {
        // OpenGL ES 3.0 section 4.3.2 forbids flipping coordinates during an MSAA resolve blit:
        // pass 1 resolves default MSAA read surface (0) -> single-sampled blit_resolve_tex_ (no flip),
        // pass 2 performs the Y-flip from blit_src_fbo_ -> blit_dst_fbo_ (dst_image).
        if (blit_src_fbo_ != 0u && blit_resolve_tex_ != 0u) {
            if (blit_resolve_w_ != width || blit_resolve_h_ != height) {
                procs_.glBindTexture(kGlTexture2D, blit_resolve_tex_);
                procs_.glTexImage2D(
                    kGlTexture2D, 0, 0x8058 /*GL_RGBA8*/, w, h, 0,
                    kGlRgba, kGlUnsignedByte, nullptr);
                procs_.glBindTexture(kGlTexture2D, 0u);
                blit_resolve_w_ = width;
                blit_resolve_h_ = height;
            }
            procs_.glBindFramebuffer(kGlReadFramebuffer, 0u);
            procs_.glBindFramebuffer(kGlDrawFramebuffer, blit_src_fbo_);
            procs_.glFramebufferTexture2D(
                kGlDrawFramebuffer, kGlColorAttachment0, kGlTexture2D, blit_resolve_tex_, 0);
            if (procs_.glCheckFramebufferStatus(kGlDrawFramebuffer) == kGlFramebufferComplete) {
                procs_.glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, kGlColorBufferBit, kGlNearest);
                procs_.glBindFramebuffer(kGlReadFramebuffer, blit_src_fbo_);
                procs_.glBindFramebuffer(kGlDrawFramebuffer, blit_dst_fbo_);
                if (procs_.glCheckFramebufferStatus(kGlDrawFramebuffer) == kGlFramebufferComplete) {
                    procs_.glBlitFramebuffer(0, 0, w, h, 0, h, w, 0, kGlColorBufferBit, kGlNearest);
                    ok = true;
                }
            }
            procs_.glBindFramebuffer(kGlReadFramebuffer, blit_src_fbo_);
            procs_.glFramebufferTexture2D(kGlReadFramebuffer, kGlColorAttachment0, kGlTexture2D, 0u, 0);
            procs_.glBindFramebuffer(kGlReadFramebuffer, 0u);
        }
    } else {
        procs_.glBindFramebuffer(kGlReadFramebuffer, 0u);
        if (procs_.glCheckFramebufferStatus(kGlDrawFramebuffer) == kGlFramebufferComplete) {
            procs_.glBlitFramebuffer(
                0, 0, w, h, 0, flip_y ? h : 0, w, flip_y ? 0 : h, kGlColorBufferBit, kGlNearest);
            ok = true;
        }
    }

    procs_.glBindFramebuffer(kGlDrawFramebuffer, blit_dst_fbo_);
    procs_.glFramebufferTexture2D(kGlDrawFramebuffer, kGlColorAttachment0, kGlTexture2D, 0u, 0);
    procs_.glBindFramebuffer(kGlDrawFramebuffer, 0u);
    procs_.glFlush();

    (void)procs_.eglMakeCurrent(display_, prev_draw, prev_read, prev_ctx);
    return ok;
}

bool AngleBackend::vk_create_color_buffer_image(
    uint32_t width,
    uint32_t height,
    uint64_t& out_image,
    uint64_t& out_memory) noexcept {
    out_image = 0ULL;
    out_memory = 0ULL;
    if (!vk_state_ || width == 0u || height == 0u || width > 8192u || height > 8192u) {
        return false;
    }
    const VkImageCreateInfo ci = make_cb_vk_image_create_info(width, height);
    VkImage img = VK_NULL_HANDLE;
    if (vk_state_->create_image(vk_state_->device, &ci, nullptr, &img) != VK_SUCCESS ||
        img == VK_NULL_HANDLE) {
        return false;
    }
    VkMemoryRequirements req{};
    vk_state_->get_img_mem_reqs(vk_state_->device, img, &req);
    const uint32_t mem_type = find_vk_memory_type(
        vk_state_->mem_props, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mem_type == UINT32_MAX) {
        vk_state_->destroy_image(vk_state_->device, img, nullptr);
        return false;
    }
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = mem_type;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (vk_state_->alloc_mem(vk_state_->device, &ai, nullptr, &mem) != VK_SUCCESS ||
        mem == VK_NULL_HANDLE) {
        vk_state_->destroy_image(vk_state_->device, img, nullptr);
        return false;
    }
    if (vk_state_->bind_img_mem(vk_state_->device, img, mem, 0u) != VK_SUCCESS) {
        vk_state_->free_mem(vk_state_->device, mem, nullptr);
        vk_state_->destroy_image(vk_state_->device, img, nullptr);
        return false;
    }
    out_image = reinterpret_cast<uint64_t>(img);
    out_memory = reinterpret_cast<uint64_t>(mem);
    return true;
}

bool AngleBackend::vk_import_d3d11_nt_handle(
    HANDLE nt_handle,
    uint32_t width,
    uint32_t height,
    uint64_t& out_image,
    uint64_t& out_memory) noexcept {
    out_image = 0ULL;
    out_memory = 0ULL;
    if (!vk_state_ || nt_handle == nullptr || nt_handle == INVALID_HANDLE_VALUE ||
        width == 0u || height == 0u || width > 8192u || height > 8192u) {
        return false;
    }
    VkMemoryWin32HandlePropertiesKHR hprops{};
    hprops.sType = VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR;
    if (vk_state_->get_win32_handle_props(
            vk_state_->device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT, nt_handle, &hprops) != VK_SUCCESS ||
        hprops.memoryTypeBits == 0u) {
        return false;
    }
    VkExternalMemoryImageCreateInfo ext_ci{};
    ext_ci.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    ext_ci.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
    const VkImageCreateInfo ci = make_cb_vk_image_create_info(width, height, &ext_ci);
    VkImage img = VK_NULL_HANDLE;
    if (vk_state_->create_image(vk_state_->device, &ci, nullptr, &img) != VK_SUCCESS ||
        img == VK_NULL_HANDLE) {
        return false;
    }
    VkMemoryRequirements req{};
    vk_state_->get_img_mem_reqs(vk_state_->device, img, &req);
    const uint32_t valid_bits = req.memoryTypeBits & hprops.memoryTypeBits;
    const uint32_t mem_type = find_vk_memory_type(
        vk_state_->mem_props, valid_bits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mem_type == UINT32_MAX) {
        vk_state_->destroy_image(vk_state_->device, img, nullptr);
        return false;
    }
    VkMemoryDedicatedAllocateInfo ded_ai{};
    ded_ai.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    ded_ai.image = img;
    VkImportMemoryWin32HandleInfoKHR imp_info{};
    imp_info.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR;
    imp_info.pNext = &ded_ai;
    imp_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
    imp_info.handle = nt_handle;
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.pNext = &imp_info;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = mem_type;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (vk_state_->alloc_mem(vk_state_->device, &ai, nullptr, &mem) != VK_SUCCESS ||
        mem == VK_NULL_HANDLE) {
        vk_state_->destroy_image(vk_state_->device, img, nullptr);
        return false;
    }
    if (vk_state_->bind_img_mem(vk_state_->device, img, mem, 0u) != VK_SUCCESS) {
        vk_state_->free_mem(vk_state_->device, mem, nullptr);
        vk_state_->destroy_image(vk_state_->device, img, nullptr);
        return false;
    }
    out_image = reinterpret_cast<uint64_t>(img);
    out_memory = reinterpret_cast<uint64_t>(mem);
    return true;
}

size_t AngleBackend::pending_retired_vk_images() const noexcept {
    if (!vk_state_) {
        return 0u;
    }
    std::lock_guard lock(vk_state_->retire_mutex);
    return vk_state_->retired.size();
}

bool AngleBackend::vk_xfer_in_flight_for_test() const noexcept {
    if (!vk_state_) {
        return false;
    }
    std::lock_guard xlock(vk_state_->xfer_mutex);
    return vk_state_->xfer_in_flight;
}

void AngleBackend::vk_retire_image_and_memory(uint64_t image, uint64_t memory) noexcept {
    if (!vk_state_ || (image == 0ULL && memory == 0ULL)) {
        return;
    }
    std::lock_guard lock(vk_state_->retire_mutex);
    vk_state_->retired.emplace_back(
        reinterpret_cast<VkImage>(image), reinterpret_cast<VkDeviceMemory>(memory));
}

void AngleBackend::vk_maybe_drain_retired_images() noexcept {
    if (!vk_state_) {
        return;
    }
    bool should_drain = false;
    {
        std::lock_guard lock(vk_state_->retire_mutex);
        should_drain = (vk_state_->retired.size() >= kMaxRetiredVkImages);
    }
    if (should_drain) {
        vk_drain_retired_images(/*force_wait_idle=*/true);
    }
}

void AngleBackend::vk_drain_retired_images(bool /*force_wait_idle*/) noexcept {
    if (!vk_state_) {
        return;
    }
    std::vector<std::pair<VkImage, VkDeviceMemory>> batch;
    {
        std::lock_guard lock(vk_state_->retire_mutex);
        if (vk_state_->retired.empty()) {
            return;
        }
        batch.swap(vk_state_->retired);
    }
    std::lock_guard xlock(vk_state_->xfer_mutex);
    // Always synchronize via vkQueueWaitIdle under eglLockVulkanQueueANGLE before destroying
    // retired Vulkan images/memory so no concurrent ANGLE GL batch can still reference them.
    if (display_ != nullptr && procs_.eglLockVulkanQueueANGLE != nullptr &&
        procs_.eglUnlockVulkanQueueANGLE != nullptr) {
        procs_.eglLockVulkanQueueANGLE(display_);
        if (vk_state_->queue_wait_idle != nullptr) {
            if (vk_state_->queue_wait_idle(vk_state_->queue) == VK_SUCCESS) {
                vk_state_->xfer_in_flight = false;
            }
        }
        for (const auto& [img, mem] : batch) {
            if (img != VK_NULL_HANDLE) {
                vk_state_->destroy_image(vk_state_->device, img, nullptr);
                vk_images_destroyed_count_.fetch_add(1ULL, std::memory_order_relaxed);
            }
            if (mem != VK_NULL_HANDLE) {
                vk_state_->free_mem(vk_state_->device, mem, nullptr);
            }
        }
        procs_.eglUnlockVulkanQueueANGLE(display_);
        return;
    }
    for (const auto& [img, mem] : batch) {
        if (img != VK_NULL_HANDLE) {
            vk_state_->destroy_image(vk_state_->device, img, nullptr);
            vk_images_destroyed_count_.fetch_add(1ULL, std::memory_order_relaxed);
        }
        if (mem != VK_NULL_HANDLE) {
            vk_state_->free_mem(vk_state_->device, mem, nullptr);
        }
    }
}

bool AngleBackend::vk_transfer_color_buffer_and_shared(
    QivEglImageKHR cb_egl_image,
    uint64_t cb_vk_image_u64,
    uint64_t shared_vk_image_u64,
    uint64_t shared_vk_memory_u64,
    uint32_t copy_w,
    uint32_t copy_h,
    bool cb_to_shared,
    bool use_keyed_mutex,
    bool* shared_layout_initialized) noexcept {
    if (!vk_state_ || cb_egl_image == nullptr || cb_vk_image_u64 == 0ULL ||
        shared_vk_image_u64 == 0ULL || copy_w == 0u || copy_h == 0u ||
        blit_ctx_ == nullptr || blit_surface_ == nullptr || blit_src_tex_ == 0u ||
        procs_.glReleaseTexturesANGLE == nullptr || procs_.glAcquireTexturesANGLE == nullptr ||
        procs_.eglLockVulkanQueueANGLE == nullptr || procs_.eglUnlockVulkanQueueANGLE == nullptr) {
        return false;
    }

    std::lock_guard angle_lock(angle_mutex_);
    const QivEglContext prev_ctx = procs_.eglGetCurrentContext();
    const QivEglSurface prev_draw =
        (prev_ctx != nullptr) ? procs_.eglGetCurrentSurface(kEglDraw) : nullptr;
    const QivEglSurface prev_read =
        (prev_ctx != nullptr) ? procs_.eglGetCurrentSurface(kEglRead) : nullptr;

    if (procs_.eglMakeCurrent(display_, blit_surface_, blit_surface_, blit_ctx_) == kEglFalse) {
        return false;
    }

    procs_.glBindTexture(kGlTexture2D, blit_src_tex_);
    procs_.glEGLImageTargetTexture2DOES(kGlTexture2D, cb_egl_image);
    GLenum released_layout = 0u;
    procs_.glReleaseTexturesANGLE(1u, &blit_src_tex_, &released_layout);

    const VkImage cb_img = reinterpret_cast<VkImage>(cb_vk_image_u64);
    const VkImage sh_img = reinterpret_cast<VkImage>(shared_vk_image_u64);
    const VkDeviceMemory sh_mem = reinterpret_cast<VkDeviceMemory>(shared_vk_memory_u64);
    const VkImageLayout old_cb_layout = gl_layout_to_vk_layout(released_layout);

    bool ok = false;
    {
        std::lock_guard xlock(vk_state_->xfer_mutex);
        procs_.eglLockVulkanQueueANGLE(display_);

        VkResult r = VK_SUCCESS;
        if (vk_state_->xfer_in_flight) {
            // A previous submission timed out: wait/check fence before ever resetting fence/cmd_buf.
            if (vk_copy_test_hooks_.force_vk_wait_timeout &&
                vk_copy_test_hooks_.force_vk_wait_timeout()) {
                r = VK_TIMEOUT;
            } else {
                r = vk_state_->wait_fences(
                    vk_state_->device, 1u, &vk_state_->fence, VK_TRUE, 2'000'000'000ULL);
            }
            if (r == VK_SUCCESS) {
                vk_state_->xfer_in_flight = false;
            } else {
                vk_xfer_skipped_in_flight_.fetch_add(1ULL, std::memory_order_relaxed);
            }
        }
        if (r == VK_SUCCESS) {
            r = vk_state_->reset_fences(vk_state_->device, 1u, &vk_state_->fence);
        }
        if (r == VK_SUCCESS) {
            r = vk_state_->reset_cmd_buf(vk_state_->cmd_buf, 0u);
        }
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (r == VK_SUCCESS) {
            r = vk_state_->begin_cmd_buf(vk_state_->cmd_buf, &bi);
        }
        if (r == VK_SUCCESS) {
            const VkImageSubresourceRange sub{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
            VkImageMemoryBarrier pre[2]{};
            pre[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            pre[0].oldLayout = old_cb_layout;
            pre[0].newLayout = cb_to_shared ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
                                            : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            pre[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre[0].image = cb_img;
            pre[0].subresourceRange = sub;
            pre[0].srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            pre[0].dstAccessMask = cb_to_shared ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;

            pre[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            // Newly created/imported Vulkan images start in VK_IMAGE_LAYOUT_UNDEFINED.
            // On first full-surface write into a shared slot (cb_to_shared == true), transition
            // from UNDEFINED; when reading D3D11-written shared textures, keep GENERAL (Pitfall #7).
            const bool first_write_to_shared =
                cb_to_shared && (shared_layout_initialized != nullptr) && !(*shared_layout_initialized);
            pre[1].oldLayout = first_write_to_shared ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL;
            pre[1].newLayout = cb_to_shared ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
                                            : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            pre[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            pre[1].image = sh_img;
            pre[1].subresourceRange = sub;
            pre[1].srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            pre[1].dstAccessMask = cb_to_shared ? VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_TRANSFER_READ_BIT;

            vk_state_->cmd_barrier(
                vk_state_->cmd_buf,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT,
                0u, 0u, nullptr, 0u, nullptr, 2u, pre);

            VkImageCopy region{};
            region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
            region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
            region.extent = {copy_w, copy_h, 1u};
            if (cb_to_shared) {
                vk_state_->cmd_copy_image(
                    vk_state_->cmd_buf,
                    cb_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    sh_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    1u, &region);
            } else {
                vk_state_->cmd_copy_image(
                    vk_state_->cmd_buf,
                    sh_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    cb_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    1u, &region);
            }

            VkImageMemoryBarrier post[2]{};
            post[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            post[0].oldLayout = pre[0].newLayout;
            post[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
            post[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            post[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            post[0].image = cb_img;
            post[0].subresourceRange = sub;
            post[0].srcAccessMask = pre[0].dstAccessMask;
            post[0].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;

            post[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            post[1].oldLayout = pre[1].newLayout;
            post[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
            post[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            post[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            post[1].image = sh_img;
            post[1].subresourceRange = sub;
            post[1].srcAccessMask = pre[1].dstAccessMask;
            post[1].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;

            vk_state_->cmd_barrier(
                vk_state_->cmd_buf,
                VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                0u, 0u, nullptr, 0u, nullptr, 2u, post);

            r = vk_state_->end_cmd_buf(vk_state_->cmd_buf);
        }

        if (r == VK_SUCCESS) {
            VkWin32KeyedMutexAcquireReleaseInfoKHR km_info{};
            const uint64_t zero_key = 0ULL;
            const uint32_t timeout_ms = 1000u;
            VkSubmitInfo si{};
            si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.commandBufferCount = 1u;
            si.pCommandBuffers = &vk_state_->cmd_buf;
            if (use_keyed_mutex && sh_mem != VK_NULL_HANDLE) {
                km_info.sType = VK_STRUCTURE_TYPE_WIN32_KEYED_MUTEX_ACQUIRE_RELEASE_INFO_KHR;
                km_info.acquireCount = 1u;
                km_info.pAcquireSyncs = &sh_mem;
                km_info.pAcquireKeys = &zero_key;
                km_info.pAcquireTimeouts = &timeout_ms;
                km_info.releaseCount = 1u;
                km_info.pReleaseSyncs = &sh_mem;
                km_info.pReleaseKeys = &zero_key;
                si.pNext = &km_info;
            }
            r = vk_state_->queue_submit(vk_state_->queue, 1u, &si, vk_state_->fence);
            if (r == VK_SUCCESS) {
                vk_state_->xfer_in_flight = true;
                if (vk_copy_test_hooks_.force_vk_wait_timeout &&
                    vk_copy_test_hooks_.force_vk_wait_timeout()) {
                    r = VK_TIMEOUT;
                } else {
                    r = vk_state_->wait_fences(
                        vk_state_->device, 1u, &vk_state_->fence, VK_TRUE, 2'000'000'000ULL);
                }
                if (r == VK_SUCCESS) {
                    vk_state_->xfer_in_flight = false;
                    if (shared_layout_initialized != nullptr) {
                        *shared_layout_initialized = true;
                    }
                    ok = true;
                }
            }
        }
        procs_.eglUnlockVulkanQueueANGLE(display_);
    }

    const GLenum reacquire_layout = ok ? kGlLayoutGeneralExt : released_layout;
    procs_.glAcquireTexturesANGLE(1u, &blit_src_tex_, &reacquire_layout);
    procs_.glBindTexture(kGlTexture2D, 0u);
    (void)procs_.eglMakeCurrent(display_, prev_draw, prev_read, prev_ctx);
    return ok;
}

int32_t AngleBackend::publish_color_buffer_vk(
    uint64_t cb_vk_image,
    QivEglImageKHR cb_egl_image,
    uint32_t width,
    uint32_t height) {
    if (cb_vk_image == 0ULL || cb_egl_image == nullptr || width == 0u || height == 0u) {
        return -1;
    }

    PublishedFrame frame{};
    {
        std::lock_guard angle_lock(angle_mutex_);
        std::lock_guard post_lock(post_mutex_);
        if (post_width_ != width || post_height_ != height || post_slots_[0].vk_image == 0ULL) {
            std::array<BufferSlot, kSwapSlotCount> replacement{};
            for (size_t i = 0; i < kSwapSlotCount; ++i) {
                if (!allocate_shared_slot(replacement[i], width, height, false)) {
                    for (auto& s : replacement) {
                        release_slot(s);
                    }
                    return -1;
                }
            }
            for (auto& s : post_slots_) {
                release_slot(s);
            }
            post_slots_ = std::move(replacement);
            post_width_ = width;
            post_height_ = height;
            post_idx_ = 0u;
        }

        auto& slot = post_slots_[post_idx_];
        post_idx_ = (post_idx_ + 1u) % static_cast<uint32_t>(kSwapSlotCount);

        if (!vk_transfer_color_buffer_and_shared(
                cb_egl_image, cb_vk_image, slot.vk_image, slot.vk_memory,
                width, height, /*cb_to_shared=*/true, /*use_keyed_mutex=*/true,
                &slot.vk_layout_initialized)) {
            return -1;
        }

        frame.srv = slot.ui_srv;
        frame.texture = slot.ui_texture;
        frame.keyed_mutex = slot.ui_mutex;
        frame.width = width;
        frame.height = height;
        frame.y_inverted = false;
    }

    vk_maybe_drain_retired_images();
    frame.frame_seq = frame_seq_.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    if (presenter_ != nullptr) {
        presenter_->publish(std::move(frame));
    }
    return 0;
}

int32_t AngleBackend::publish_color_buffer_texture(
    ID3D11Texture2D* src_tex,
    uint32_t width,
    uint32_t height) {
    if (src_tex == nullptr || width == 0u || height == 0u) {
        return -1;
    }

    PublishedFrame frame{};
    {
        std::lock_guard angle_lock(angle_mutex_);
        std::lock_guard post_lock(post_mutex_);
        if (post_width_ != width || post_height_ != height || post_slots_[0].angle_texture == nullptr) {
            std::array<BufferSlot, kSwapSlotCount> replacement{};
            for (size_t i = 0; i < kSwapSlotCount; ++i) {
                if (!allocate_shared_slot(replacement[i], width, height, false)) {
                    for (auto& s : replacement) {
                        release_slot(s);
                    }
                    return -1;
                }
            }
            for (auto& s : post_slots_) {
                release_slot(s);
            }
            post_slots_ = std::move(replacement);
            post_width_ = width;
            post_height_ = height;
            post_idx_ = 0u;
        }

        auto& slot = post_slots_[post_idx_];
        post_idx_ = (post_idx_ + 1u) % static_cast<uint32_t>(kSwapSlotCount);

        if (slot.angle_mutex->AcquireSync(0, 1000) != S_OK) {
            return -1;
        }
        angle_context_->CopyResource(slot.angle_texture.Get(), src_tex);
        angle_context_->Flush();
        (void)slot.angle_mutex->ReleaseSync(0);

        frame.srv = slot.ui_srv;
        frame.texture = slot.ui_texture;
        frame.keyed_mutex = slot.ui_mutex;
        frame.width = width;
        frame.height = height;
        // All ColorBuffers uphold the Android top-down invariant (D3D11 row 0 = top).
        frame.y_inverted = false;
    }

    frame.frame_seq = frame_seq_.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    if (presenter_ != nullptr) {
        presenter_->publish(std::move(frame));
    }
    return 0;
}

uint32_t AngleBackend::alloc_handle_locked() noexcept {
    for (uint32_t tries = 0; tries < 65536u; ++tries) {
        uint32_t h = next_handle_++;
        if (h == 0u) {
            h = next_handle_++;
        }
        if (!color_buffers_.contains(h) &&
            !window_surfaces_.contains(h) &&
            !contexts_.contains(h) &&
            !images_.contains(h)) {
            return h;
        }
    }
    return 0u;
}

void AngleBackend::reap_stale_unadopted_color_buffers_locked() noexcept {
    constexpr auto kUnadoptedTimeout = std::chrono::seconds(15);
    const auto now = std::chrono::steady_clock::now();
    std::vector<uint32_t> stale_ids;
    for (const auto& [id, cb] : color_buffers_) {
        if (cb.pending_adopt && (now - cb.created_at) >= kUnadoptedTimeout) {
            stale_ids.push_back(id);
        }
    }
    for (uint32_t id : stale_ids) {
        close_color_buffer_locked(id);
    }
}

uint32_t AngleBackend::create_color_buffer(
    uint32_t width,
    uint32_t height,
    uint32_t internal_format,
    uint64_t creator_group_id,
    qiv::devices::GuestPrincipal caller,
    uint32_t on_behalf_uid,
    ColorBufferToken* out_token) {
    if (out_token != nullptr) {
        out_token->bytes.fill(0u);
    }
    if (width == 0 || height == 0 || width > 8192u || height > 8192u) {
        return 0u;
    }

    const uint32_t charged_uid = qiv::devices::charge_uid(caller, on_behalf_uid);
    const bool pending_adopt = (internal_format & kColorBufferFlagPendingAdopt) != 0u;
    const uint32_t clean_format = internal_format & ~kColorBufferFlagPendingAdopt;

    TokenRngFn rng_fn = nullptr;
    {
        std::lock_guard lock(obj_mutex_);
        if (shutting_down_) {
            return 0u;
        }
        rng_fn = token_rng_;
    }

    ColorBufferToken minted_token{};
    if (rng_fn == nullptr || !rng_fn(minted_token) || token_is_zero(minted_token)) {
        return 0u;
    }

    {
        std::lock_guard lock(obj_mutex_);
        if (shutting_down_) {
            return 0u;
        }
        reap_dormant_color_buffers_locked(false);
        if (color_buffers_.size() >= kMaxColorBuffers / 2u ||
            !quota_.can_acquire(AngleObjectKind::ColorBuffer, charged_uid)) {
            reap_stale_unadopted_color_buffers_locked();
        }
        bool acquired = quota_.try_acquire(AngleObjectKind::ColorBuffer, charged_uid);
        if (!acquired) {
            reap_dormant_color_buffers_for_uid_locked(charged_uid);
            acquired = quota_.try_acquire(AngleObjectKind::ColorBuffer, charged_uid);
        }
        if (!acquired && quota_.is_pool_full(AngleObjectKind::ColorBuffer, charged_uid)) {
            if (qiv::devices::GuestPrincipal{charged_uid, 0u}.is_system()) {
                reap_dormant_color_buffers_locked(true);
            } else {
                reap_dormant_color_buffers_for_apps_locked();
            }
            acquired = quota_.try_acquire(AngleObjectKind::ColorBuffer, charged_uid);
        }
        if (!acquired) {
            return 0u;
        }
    }

    ColorBufferObj cb{};
    cb.width = width;
    cb.height = height;
    cb.internal_format = clean_format;
    cb.ref_count = 1u;
    cb.pending_adopt = pending_adopt;
    cb.creator_group_id = creator_group_id;
    cb.charged_uid = charged_uid;
    cb.estimated_bytes = static_cast<uint64_t>(width) * static_cast<uint64_t>(height) * 4ULL;
    cb.token = minted_token;
    cb.created_at = std::chrono::steady_clock::now();
    if (angle_vulkan_active_) {
        if (!vk_create_color_buffer_image(width, height, cb.vk_image, cb.vk_memory)) {
            std::lock_guard lock(obj_mutex_);
            quota_.release(AngleObjectKind::ColorBuffer, charged_uid);
            return 0u;
        }
    } else {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = width;
        td.Height = height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc = {1, 0};
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = 0u;
        if (FAILED(angle_device_->CreateTexture2D(&td, nullptr, &cb.angle_texture))) {
            std::lock_guard lock(obj_mutex_);
            quota_.release(AngleObjectKind::ColorBuffer, charged_uid);
            return 0u;
        }
    }

    std::lock_guard lock(obj_mutex_);
    if (shutting_down_ || color_buffers_.size() >= kMaxColorBuffers) {
        release_color_buffer_locked(cb);
        quota_.release(AngleObjectKind::ColorBuffer, charged_uid);
        return 0u;
    }
    const uint32_t handle = alloc_handle_locked();
    if (handle == 0u) {
        release_color_buffer_locked(cb);
        quota_.release(AngleObjectKind::ColorBuffer, charged_uid);
        return 0u;
    }
    color_buffers_.emplace(handle, std::move(cb));
    if (out_token != nullptr) {
        *out_token = minted_token;
    }
    return handle;
}

int32_t AngleBackend::open_color_buffer(uint32_t color_buffer, const ColorBufferToken& token) {
    std::lock_guard lock(obj_mutex_);
    auto it = color_buffers_.find(color_buffer);
    if (it == color_buffers_.end()) {
        return static_cast<int32_t>(ColorBufferAuthResult::NotFound);
    }
    if (token_is_zero(token) || !token_equal(it->second.token, token)) {
        cb_auth_denials_.fetch_add(1ULL, std::memory_order_relaxed);
        return static_cast<int32_t>(ColorBufferAuthResult::AccessDenied);
    }
    if (it->second.pending_adopt) {
        // First client import adopts the allocator's initial ref_count=1 so IAllocator never leaks VRAM.
        it->second.pending_adopt = false;
        return 0;
    }
    if (it->second.ref_count == 0u) {
        const auto now = std::chrono::steady_clock::now();
        if ((now - it->second.zero_ref_at) >= kZeroRefGracePeriod) {
            erase_color_buffer_locked(it);
            return static_cast<int32_t>(ColorBufferAuthResult::NotFound);
        }
        // Resurrect an in-flight Binder-parcelled ColorBuffer during its grace window.
        it->second.ref_count = 1u;
        it->second.zero_ref_at = {};
        return 0;
    }
    if (it->second.ref_count == UINT32_MAX) {
        return -1;
    }
    ++it->second.ref_count;
    return 0;
}

ColorBufferAuthResult AngleBackend::authorize_color_buffer(
    uint32_t color_buffer,
    const ColorBufferToken& token) const noexcept {
    std::lock_guard lock(obj_mutex_);
    auto it = color_buffers_.find(color_buffer);
    if (it == color_buffers_.end()) {
        return ColorBufferAuthResult::NotFound;
    }
    if (token_is_zero(token) || !token_equal(it->second.token, token)) {
        cb_auth_denials_.fetch_add(1ULL, std::memory_order_relaxed);
        return ColorBufferAuthResult::AccessDenied;
    }
    if (it->second.ref_count == 0u) {
        return ColorBufferAuthResult::NotFound;
    }
    return ColorBufferAuthResult::Ok;
}

void AngleBackend::close_color_buffer(uint32_t color_buffer) {
    {
        std::lock_guard lock(obj_mutex_);
        close_color_buffer_locked(color_buffer);
    }
    vk_maybe_drain_retired_images();
}

bool AngleBackend::destroy_unadopted_color_buffer(uint32_t color_buffer, uint64_t creator_group_id) {
    std::lock_guard lock(obj_mutex_);
    auto it = color_buffers_.find(color_buffer);
    if (it == color_buffers_.end() || !it->second.pending_adopt ||
        it->second.creator_group_id != creator_group_id) {
        return false;
    }
    close_color_buffer_locked(color_buffer);
    return true;
}

void AngleBackend::destroy_color_buffer(uint32_t color_buffer) {
    close_color_buffer(color_buffer);
}

int32_t AngleBackend::update_color_buffer(
    uint32_t color_buffer,
    uint32_t x,
    uint32_t y,
    uint32_t width,
    uint32_t height,
    uint32_t format,
    uint32_t type,
    const void* pixels,
    uint32_t bytes) {
    // Consumer path never waits: supersede any pending Vulkan copy ticket as failed so a late
    // copy_vulkan_shared_to_color_buffer sees the ticket already settled and cannot overwrite
    // this newer CPU upload.
    std::lock_guard angle_lock(angle_mutex_);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    QivEglImageKHR cb_egl_image = nullptr;
    uint32_t cb_w = 0u;
    uint32_t cb_h = 0u;
    {
        std::lock_guard lock(obj_mutex_);
        auto it = color_buffers_.find(color_buffer);
        if (it == color_buffers_.end() || it->second.ref_count == 0u || !color_buffer_has_backing(it->second)) {
            return -1;
        }
        if (it->second.vk_copy_ticket_done < it->second.vk_copy_ticket_pending) {
            it->second.vk_copy_ticket_done = it->second.vk_copy_ticket_pending;
            it->second.vk_copy_last_ok = false;
            vk_copy_cv_.notify_all();
        }
        if (angle_vulkan_active_) {
            if (!ensure_color_buffer_egl_image_locked(it->second)) {
                return -1;
            }
            cb_egl_image = it->second.egl_image;
        } else {
            tex = it->second.angle_texture;
        }
        cb_w = it->second.width;
        cb_h = it->second.height;
    }

    uint64_t row_bytes = 0ULL;
    bool swap_rb = false;
    if (!validate_sw_transfer_bounds(
            cb_w, cb_h, x, y, width, height, format, type, pixels, bytes, row_bytes, swap_rb)) {
        return -1;
    }

    const void* upload_ptr = pixels;
    std::vector<uint8_t> swizzled;
    if (swap_rb) {
        const size_t total = static_cast<size_t>(row_bytes * height);
        swizzled.resize(total);
        const auto* src = static_cast<const uint8_t*>(pixels);
        for (size_t i = 0; i < total; i += 4u) {
            swizzled[i + 0u] = src[i + 2u];
            swizzled[i + 1u] = src[i + 1u];
            swizzled[i + 2u] = src[i + 0u];
            swizzled[i + 3u] = src[i + 3u];
        }
        upload_ptr = swizzled.data();
    }

    if (angle_vulkan_active_) {
        const QivEglContext prev_ctx = procs_.eglGetCurrentContext();
        const QivEglSurface prev_draw =
            (prev_ctx != nullptr) ? procs_.eglGetCurrentSurface(kEglDraw) : nullptr;
        const QivEglSurface prev_read =
            (prev_ctx != nullptr) ? procs_.eglGetCurrentSurface(kEglRead) : nullptr;
        if (procs_.eglMakeCurrent(display_, blit_surface_, blit_surface_, blit_ctx_) == kEglFalse) {
            return -1;
        }
        constexpr GLenum kGlUnpackAlignment = 0x0CF5u;
        procs_.glBindTexture(kGlTexture2D, blit_dst_tex_);
        procs_.glEGLImageTargetTexture2DOES(kGlTexture2D, cb_egl_image);
        procs_.glPixelStorei(kGlUnpackAlignment, 1);
        procs_.glTexSubImage2D(
            kGlTexture2D, 0, static_cast<GLint>(x), static_cast<GLint>(y),
            static_cast<GLsizei>(width), static_cast<GLsizei>(height),
            kGlRgba, kGlUnsignedByte, upload_ptr);
        procs_.glPixelStorei(kGlUnpackAlignment, 4);
        procs_.glBindTexture(kGlTexture2D, 0u);
        procs_.glFlush();
        (void)procs_.eglMakeCurrent(display_, prev_draw, prev_read, prev_ctx);
    } else {
        const D3D11_BOX box{x, y, 0u, x + width, y + height, 1u};
        angle_context_->UpdateSubresource(
            tex.Get(), 0u, &box, upload_ptr, static_cast<UINT>(row_bytes), 0u);
        angle_context_->Flush();
    }
    {
        std::lock_guard lock(obj_mutex_);
        if (auto it = color_buffers_.find(color_buffer); it != color_buffers_.end()) {
            it->second.vk_copy_last_ok = true;
        }
    }
    return 0;
}

int32_t AngleBackend::read_color_buffer(
    uint32_t color_buffer,
    uint32_t x,
    uint32_t y,
    uint32_t width,
    uint32_t height,
    uint32_t format,
    uint32_t type,
    void* pixels,
    uint32_t bytes) {
    // Consumer path never waits: read the last complete ColorBuffer contents immediately.
    std::lock_guard angle_lock(angle_mutex_);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    QivEglImageKHR cb_egl_image = nullptr;
    uint32_t cb_w = 0u;
    uint32_t cb_h = 0u;
    {
        std::lock_guard lock(obj_mutex_);
        auto it = color_buffers_.find(color_buffer);
        if (it == color_buffers_.end() || it->second.ref_count == 0u || !color_buffer_has_backing(it->second)) {
            return -1;
        }
        if (angle_vulkan_active_) {
            if (!ensure_color_buffer_egl_image_locked(it->second)) {
                return -1;
            }
            cb_egl_image = it->second.egl_image;
        } else {
            tex = it->second.angle_texture;
        }
        cb_w = it->second.width;
        cb_h = it->second.height;
    }

    uint64_t row_bytes = 0ULL;
    bool swap_rb = false;
    if (!validate_sw_transfer_bounds(
            cb_w, cb_h, x, y, width, height, format, type, pixels, bytes, row_bytes, swap_rb)) {
        return -1;
    }

    if (angle_vulkan_active_) {
        const QivEglContext prev_ctx = procs_.eglGetCurrentContext();
        const QivEglSurface prev_draw =
            (prev_ctx != nullptr) ? procs_.eglGetCurrentSurface(kEglDraw) : nullptr;
        const QivEglSurface prev_read =
            (prev_ctx != nullptr) ? procs_.eglGetCurrentSurface(kEglRead) : nullptr;
        if (procs_.eglMakeCurrent(display_, blit_surface_, blit_surface_, blit_ctx_) == kEglFalse) {
            return -1;
        }
        constexpr GLenum kGlPackAlignment = 0x0D05u;
        procs_.glBindTexture(kGlTexture2D, blit_src_tex_);
        procs_.glEGLImageTargetTexture2DOES(kGlTexture2D, cb_egl_image);
        procs_.glBindFramebuffer(kGlReadFramebuffer, blit_src_fbo_);
        procs_.glFramebufferTexture2D(
            kGlReadFramebuffer, kGlColorAttachment0, kGlTexture2D, blit_src_tex_, 0);
        bool ok = false;
        if (procs_.glCheckFramebufferStatus(kGlReadFramebuffer) == kGlFramebufferComplete) {
            procs_.glPixelStorei(kGlPackAlignment, 1);
            procs_.glReadPixels(
                static_cast<GLint>(x), static_cast<GLint>(y),
                static_cast<GLsizei>(width), static_cast<GLsizei>(height),
                kGlRgba, kGlUnsignedByte, pixels);
            procs_.glPixelStorei(kGlPackAlignment, 4);
            ok = true;
        }
        procs_.glFramebufferTexture2D(kGlReadFramebuffer, kGlColorAttachment0, kGlTexture2D, 0u, 0);
        procs_.glBindFramebuffer(kGlReadFramebuffer, 0u);
        procs_.glBindTexture(kGlTexture2D, 0u);
        (void)procs_.eglMakeCurrent(display_, prev_draw, prev_read, prev_ctx);
        if (!ok) {
            return -1;
        }
        if (swap_rb) {
            auto* dst = static_cast<uint8_t*>(pixels);
            const size_t total = static_cast<size_t>(row_bytes * height);
            for (size_t i = 0; i < total; i += 4u) {
                std::swap(dst[i + 0u], dst[i + 2u]);
            }
        }
        sw_lock_readback_count_.fetch_add(1u, std::memory_order_relaxed);
        return 0;
    }

    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = width;
    sd.Height = height;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc = {1, 0};
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0u;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0u;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    if (FAILED(angle_device_->CreateTexture2D(&sd, nullptr, &staging))) {
        return -1;
    }

    const D3D11_BOX box{x, y, 0u, x + width, y + height, 1u};
    angle_context_->Flush();
    angle_context_->CopySubresourceRegion(staging.Get(), 0u, 0u, 0u, 0u, tex.Get(), 0u, &box);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(angle_context_->Map(staging.Get(), 0u, D3D11_MAP_READ, 0u, &mapped))) {
        return -1;
    }

    auto* dst = static_cast<uint8_t*>(pixels);
    const auto* src_base = static_cast<const uint8_t*>(mapped.pData);
    for (uint32_t row = 0u; row < height; ++row) {
        const uint8_t* src_row = src_base + static_cast<size_t>(row) * mapped.RowPitch;
        uint8_t* dst_row = dst + static_cast<size_t>(row) * static_cast<size_t>(row_bytes);
        if (!swap_rb) {
            std::memcpy(dst_row, src_row, static_cast<size_t>(row_bytes));
        } else {
            for (size_t i = 0; i < static_cast<size_t>(row_bytes); i += 4u) {
                dst_row[i + 0u] = src_row[i + 2u];
                dst_row[i + 1u] = src_row[i + 1u];
                dst_row[i + 2u] = src_row[i + 0u];
                dst_row[i + 3u] = src_row[i + 3u];
            }
        }
    }
    angle_context_->Unmap(staging.Get(), 0u);
    sw_lock_readback_count_.fetch_add(1u, std::memory_order_relaxed);
    return 0;
}

int32_t AngleBackend::post_color_buffer(uint32_t color_buffer) {
    switch (color_buffer_vk_copy_state(color_buffer)) {
        case VkCopyState::Pending:
        case VkCopyState::Failed:
            count_dropped_vk_frame_once(color_buffer);
            return -1;
        case VkCopyState::None:
        case VkCopyState::Ok:
            break;
    }

    std::lock_guard angle_lock(angle_mutex_);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    uint64_t cb_vk_img = 0ULL;
    QivEglImageKHR cb_egl_img = nullptr;
    uint32_t w = 0u;
    uint32_t h = 0u;
    {
        std::lock_guard lock(obj_mutex_);
        auto it = color_buffers_.find(color_buffer);
        if (it == color_buffers_.end() || it->second.ref_count == 0u || !color_buffer_has_backing(it->second)) {
            return -1;
        }
        if (it->second.vk_copy_ticket_done < it->second.vk_copy_ticket_pending ||
            !it->second.vk_copy_last_ok) {
            if (it->second.vk_copy_ticket_pending > it->second.vk_copy_ticket_counted_drop) {
                it->second.vk_copy_ticket_counted_drop = it->second.vk_copy_ticket_pending;
                dropped_vk_frames_count_.fetch_add(1ULL, std::memory_order_acq_rel);
            }
            return -1;
        }
        if (angle_vulkan_active_) {
            if (!ensure_color_buffer_egl_image_locked(it->second)) {
                return -1;
            }
            cb_vk_img = it->second.vk_image;
            cb_egl_img = it->second.egl_image;
        } else {
            tex = it->second.angle_texture;
        }
        w = it->second.width;
        h = it->second.height;
    }
    post_cb_mode_.store(true, std::memory_order_release);
    if (angle_vulkan_active_) {
        return publish_color_buffer_vk(cb_vk_img, cb_egl_img, w, h);
    }
    return publish_color_buffer_texture(tex.Get(), w, h);
}

bool AngleBackend::get_color_buffer_dimensions(
    uint32_t color_buffer,
    uint32_t& out_w,
    uint32_t& out_h) const noexcept {
    std::lock_guard lock(obj_mutex_);
    auto it = color_buffers_.find(color_buffer);
    if (it == color_buffers_.end() || it->second.ref_count == 0u || !color_buffer_has_backing(it->second)) {
        out_w = 0u;
        out_h = 0u;
        return false;
    }
    out_w = it->second.width;
    out_h = it->second.height;
    return true;
}

uint64_t AngleBackend::mark_color_buffer_vk_copy_pending(uint32_t color_buffer) noexcept {
    std::lock_guard lock(obj_mutex_);
    auto it = color_buffers_.find(color_buffer);
    if (it == color_buffers_.end() || it->second.ref_count == 0u || !color_buffer_has_backing(it->second)) {
        return 0ULL;
    }
    ++it->second.vk_copy_ticket_pending;
    return it->second.vk_copy_ticket_pending;
}

void AngleBackend::complete_color_buffer_vk_copy(
    uint32_t color_buffer,
    uint64_t ticket,
    bool copy_ok) noexcept {
    if (ticket == 0ULL) {
        return;
    }
    std::lock_guard lock(obj_mutex_);
    auto it = color_buffers_.find(color_buffer);
    if (it == color_buffers_.end()) {
        return;
    }
    const uint64_t clamped = std::min(ticket, it->second.vk_copy_ticket_pending);
    if (clamped > it->second.vk_copy_ticket_done) {
        it->second.vk_copy_ticket_done = clamped;
        it->second.vk_copy_last_ok = copy_ok;
        if (!copy_ok && clamped > it->second.vk_copy_ticket_counted_drop) {
            it->second.vk_copy_ticket_counted_drop = clamped;
            dropped_vk_frames_count_.fetch_add(1ULL, std::memory_order_acq_rel);
        }
        vk_copy_cv_.notify_all();
    }
}

VkCopyState AngleBackend::color_buffer_vk_copy_state(uint32_t color_buffer) const noexcept {
    std::lock_guard lock(obj_mutex_);
    const auto it = color_buffers_.find(color_buffer);
    if (it == color_buffers_.end()) {
        return VkCopyState::Failed;
    }
    const ColorBufferObj& cb = it->second;
    if (cb.vk_copy_ticket_pending == 0ULL) {
        return VkCopyState::None;
    }
    if (cb.vk_copy_ticket_done < cb.vk_copy_ticket_pending) {
        return VkCopyState::Pending;
    }
    return cb.vk_copy_last_ok ? VkCopyState::Ok : VkCopyState::Failed;
}

void AngleBackend::count_dropped_vk_frame_once(uint32_t color_buffer) const noexcept {
    std::lock_guard lock(obj_mutex_);
    const auto it = color_buffers_.find(color_buffer);
    if (it == color_buffers_.end()) {
        return;
    }
    if (it->second.vk_copy_ticket_pending > it->second.vk_copy_ticket_counted_drop) {
        it->second.vk_copy_ticket_counted_drop = it->second.vk_copy_ticket_pending;
        dropped_vk_frames_count_.fetch_add(1ULL, std::memory_order_acq_rel);
    }
}

bool AngleBackend::consume_color_buffer_vk_copy_ok(uint32_t color_buffer) const noexcept {
    std::lock_guard lock(obj_mutex_);
    auto it = color_buffers_.find(color_buffer);
    return (it != color_buffers_.end()) && it->second.vk_copy_last_ok;
}

VkCopyAcquireStatus AngleBackend::classify_keyed_mutex_acquire(
    HRESULT acquire_hr,
    HRESULT device_removed_reason) noexcept {
    if (device_removed_reason != S_OK) {
        return VkCopyAcquireStatus::DeviceRemoved;
    }
    if (acquire_hr == S_OK) {
        return VkCopyAcquireStatus::Ok;
    }
    if (acquire_hr == static_cast<HRESULT>(WAIT_TIMEOUT)) {
        return VkCopyAcquireStatus::Timeout;
    }
    if (acquire_hr == static_cast<HRESULT>(WAIT_ABANDONED)) {
        return VkCopyAcquireStatus::Abandoned;
    }
    if (acquire_hr == DXGI_ERROR_DEVICE_REMOVED || acquire_hr == DXGI_ERROR_DEVICE_RESET) {
        return VkCopyAcquireStatus::DeviceRemoved;
    }
    return VkCopyAcquireStatus::Invalid;
}

bool AngleBackend::wait_color_buffer_vk_copy_impl(
    uint32_t color_buffer,
    uint32_t timeout_ms) const noexcept {
    std::unique_lock lock(obj_mutex_);
    if (shutting_down_) {
        return false;
    }
    auto it = color_buffers_.find(color_buffer);
    if (it == color_buffers_.end()) {
        return false;
    }
    const uint64_t target_ticket = it->second.vk_copy_ticket_pending;
    if (it->second.vk_copy_ticket_done >= target_ticket) {
        return true;
    }
    return vk_copy_cv_.wait_for(
        lock,
        std::chrono::milliseconds(timeout_ms),
        [this, color_buffer, target_ticket]() {
            if (shutting_down_) {
                return true;
            }
            auto cur = color_buffers_.find(color_buffer);
            if (cur == color_buffers_.end()) {
                return true;
            }
            return cur->second.vk_copy_ticket_done >= target_ticket;
        });
}

bool AngleBackend::wait_color_buffer_vk_copy(
    uint32_t color_buffer,
    uint32_t timeout_ms) noexcept {
    return wait_color_buffer_vk_copy_impl(color_buffer, timeout_ms);
}

bool AngleBackend::copy_vulkan_shared_to_color_buffer(
    uint32_t color_buffer,
    ID3D11Texture2D* shared_tex,
    IDXGIKeyedMutex* keyed_mutex,
    uint64_t ticket) noexcept {
    struct CopyCompletionGuard {
        AngleBackend* self;
        uint32_t cb;
        uint64_t t;
        bool ok = false;
        bool skip_complete = false;
        ~CopyCompletionGuard() noexcept {
            if (!skip_complete) {
                self->complete_color_buffer_vk_copy(cb, t, ok);
            }
        }
    } guard{this, color_buffer, ticket, false, false};

    if (vk_copy_test_hooks_.before_copy) {
        vk_copy_test_hooks_.before_copy(color_buffer, ticket);
    }

    if (shared_tex == nullptr ||
        (angle_vulkan_active_ ? (!ui_device_ || ui_device_->GetDeviceRemovedReason() != S_OK)
                              : (!angle_device_ || !angle_context_ || angle_device_->GetDeviceRemovedReason() != S_OK))) {
        return false;
    }

    D3D11_TEXTURE2D_DESC src_desc{};
    shared_tex->GetDesc(&src_desc);
    Microsoft::WRL::ComPtr<ID3D11Device> src_device;
    shared_tex->GetDevice(&src_device);

    if (angle_vulkan_active_) {
        if ((src_desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE) == 0u ||
            src_desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM ||
            src_desc.MipLevels != 1u || src_desc.ArraySize != 1u || src_desc.SampleDesc.Count != 1u) {
            return false;
        }
        if (vk_copy_test_hooks_.override_acquire) {
            if (const auto injected = vk_copy_test_hooks_.override_acquire(color_buffer, ticket);
                injected.has_value() && *injected != VkCopyAcquireStatus::Ok) {
                if (*injected == VkCopyAcquireStatus::Abandoned) {
                    vk_copy_abandoned_count_.fetch_add(1ULL, std::memory_order_acq_rel);
                } else if (*injected == VkCopyAcquireStatus::DeviceRemoved) {
                    vk_copy_device_removed_count_.fetch_add(1ULL, std::memory_order_acq_rel);
                }
                return false;
            }
        }
        Microsoft::WRL::ComPtr<IDXGIResource1> dxgi_res1;
        HANDLE nt_handle = nullptr;
        if (FAILED(shared_tex->QueryInterface(IID_PPV_ARGS(&dxgi_res1))) ||
            FAILED(dxgi_res1->CreateSharedHandle(
                nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &nt_handle)) ||
            nt_handle == nullptr) {
            return false;
        }
        uint64_t src_vk_img = 0ULL;
        uint64_t src_vk_mem = 0ULL;
        const bool imported = vk_import_d3d11_nt_handle(
            nt_handle, src_desc.Width, src_desc.Height, src_vk_img, src_vk_mem);
        CloseHandle(nt_handle);
        if (!imported) {
            return false;
        }
        struct TempVkGuard {
            AngleBackend* self = nullptr;
            uint64_t img = 0ULL;
            uint64_t mem = 0ULL;
            ~TempVkGuard() noexcept {
                if (self != nullptr && (img != 0ULL || mem != 0ULL)) {
                    self->vk_retire_image_and_memory(img, mem);
                    self->vk_maybe_drain_retired_images();
                }
            }
        } temp_guard{this, src_vk_img, src_vk_mem};

        std::lock_guard angle_lock(angle_mutex_);
        uint64_t dst_vk_img = 0ULL;
        QivEglImageKHR dst_egl_img = nullptr;
        uint32_t dst_w = 0u;
        uint32_t dst_h = 0u;
        {
            std::lock_guard lock(obj_mutex_);
            auto it = color_buffers_.find(color_buffer);
            if (it == color_buffers_.end() || it->second.ref_count == 0u || !color_buffer_has_backing(it->second)) {
                return false;
            }
            if (ticket != 0ULL &&
                (it->second.vk_copy_ticket_done >= ticket || ticket > it->second.vk_copy_ticket_pending)) {
                guard.skip_complete = true;
                return false;
            }
            if (src_desc.Width != it->second.width || src_desc.Height != it->second.height ||
                !ensure_color_buffer_egl_image_locked(it->second)) {
                return false;
            }
            dst_vk_img = it->second.vk_image;
            dst_egl_img = it->second.egl_image;
            dst_w = it->second.width;
            dst_h = it->second.height;
        }
        const bool use_km = (src_desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) != 0u;
        if (!vk_transfer_color_buffer_and_shared(
                dst_egl_img, dst_vk_img, src_vk_img, src_vk_mem,
                dst_w, dst_h, /*cb_to_shared=*/false, use_km)) {
            return false;
        }
        guard.ok = true;
        return true;
    }

    Microsoft::WRL::ComPtr<ID3D11Texture2D> src_on_angle_dev;
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> angle_keyed_mutex;
    if (src_device.Get() == angle_device_.Get()) {
        src_on_angle_dev = shared_tex;
        if (keyed_mutex != nullptr) {
            angle_keyed_mutex = keyed_mutex;
        } else {
            (void)src_on_angle_dev.As(&angle_keyed_mutex);
        }
    } else {
        if ((src_desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE) == 0u) {
            return false;
        }
        Microsoft::WRL::ComPtr<ID3D11Device1> angle_dev1;
        Microsoft::WRL::ComPtr<IDXGIResource1> dxgi_res1;
        if (FAILED(angle_device_.As(&angle_dev1)) ||
            FAILED(shared_tex->QueryInterface(IID_PPV_ARGS(&dxgi_res1)))) {
            return false;
        }
        HANDLE nt_handle = nullptr;
        if (FAILED(dxgi_res1->CreateSharedHandle(
                nullptr,
                DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                nullptr,
                &nt_handle)) ||
            nt_handle == nullptr) {
            return false;
        }
        const HRESULT open_hr = angle_dev1->OpenSharedResource1(
            nt_handle, IID_PPV_ARGS(&src_on_angle_dev));
        CloseHandle(nt_handle);
        if (FAILED(open_hr) || !src_on_angle_dev) {
            return false;
        }
        (void)src_on_angle_dev.As(&angle_keyed_mutex);
    }

    if ((src_desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) != 0u && !angle_keyed_mutex) {
        return false;
    }

    // Lock order: angle_mutex_ -> obj_mutex_ (consistent with AngleRenderSession and window surface ops).
    std::lock_guard angle_lock(angle_mutex_);

    Microsoft::WRL::ComPtr<ID3D11Texture2D> dst_tex;
    uint32_t dst_w = 0u;
    uint32_t dst_h = 0u;
    {
        std::lock_guard lock(obj_mutex_);
        auto it = color_buffers_.find(color_buffer);
        if (it == color_buffers_.end() || it->second.ref_count == 0u || !it->second.angle_texture) {
            return false;
        }
        // Before touching the destination texture, verify this ticket is still pending.
        // A ticket already settled by timeout or superseded by update_color_buffer must do nothing.
        if (ticket != 0ULL &&
            (it->second.vk_copy_ticket_done >= ticket || ticket > it->second.vk_copy_ticket_pending)) {
            guard.skip_complete = true;
            return false;
        }
        dst_tex = it->second.angle_texture;
        dst_w = it->second.width;
        dst_h = it->second.height;
    }

    D3D11_TEXTURE2D_DESC dst_desc{};
    dst_tex->GetDesc(&dst_desc);
    if (src_desc.Width != dst_w || src_desc.Height != dst_h ||
        src_desc.Format != dst_desc.Format ||
        src_desc.MipLevels != dst_desc.MipLevels ||
        src_desc.ArraySize != dst_desc.ArraySize ||
        src_desc.SampleDesc.Count != dst_desc.SampleDesc.Count) {
        return false;
    }

    if (vk_copy_test_hooks_.override_acquire) {
        if (const auto injected = vk_copy_test_hooks_.override_acquire(color_buffer, ticket);
            injected.has_value() && *injected != VkCopyAcquireStatus::Ok) {
            if (*injected == VkCopyAcquireStatus::Abandoned) {
                vk_copy_abandoned_count_.fetch_add(1ULL, std::memory_order_acq_rel);
            } else if (*injected == VkCopyAcquireStatus::DeviceRemoved) {
                vk_copy_device_removed_count_.fetch_add(1ULL, std::memory_order_acq_rel);
            }
            return false;
        }
    }

    if (angle_keyed_mutex) {
        const HRESULT acq_hr = angle_keyed_mutex->AcquireSync(0u, 1000u);
        const HRESULT rem_hr = angle_device_->GetDeviceRemovedReason();
        const VkCopyAcquireStatus status = classify_keyed_mutex_acquire(acq_hr, rem_hr);
        if (status != VkCopyAcquireStatus::Ok) {
            if (status == VkCopyAcquireStatus::Abandoned) {
                vk_copy_abandoned_count_.fetch_add(1ULL, std::memory_order_acq_rel);
                (void)angle_keyed_mutex->ReleaseSync(0u);
            } else if (status == VkCopyAcquireStatus::DeviceRemoved) {
                vk_copy_device_removed_count_.fetch_add(1ULL, std::memory_order_acq_rel);
            }
            return false;
        }
    }

    angle_context_->CopyResource(dst_tex.Get(), src_on_angle_dev.Get());
    angle_context_->Flush();

    bool release_ok = true;
    if (angle_keyed_mutex) {
        release_ok = (angle_keyed_mutex->ReleaseSync(0u) == S_OK);
    }
    if (!release_ok || angle_device_->GetDeviceRemovedReason() != S_OK) {
        if (angle_device_->GetDeviceRemovedReason() != S_OK) {
            vk_copy_device_removed_count_.fetch_add(1ULL, std::memory_order_acq_rel);
        }
        return false;
    }

    guard.ok = true;
    return true;
}

bool AngleBackend::get_adapter_luid(LUID& out_luid) const noexcept {
    out_luid = LUID{};
    ID3D11Device* dev = angle_device_ ? angle_device_.Get()
                                      : static_cast<ID3D11Device*>(ui_device_.Get());
    if (dev == nullptr) {
        return false;
    }
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_dev;
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&dxgi_dev))) || !dxgi_dev) {
        return false;
    }
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgi_dev->GetAdapter(&adapter)) || !adapter) {
        return false;
    }
    DXGI_ADAPTER_DESC desc{};
    if (FAILED(adapter->GetDesc(&desc))) {
        return false;
    }
    out_luid = desc.AdapterLuid;
    return true;
}

void AngleBackend::evict_video_shared_handle(HANDLE shared_nt_handle) noexcept {
    if (shared_nt_handle == nullptr || shared_nt_handle == INVALID_HANDLE_VALUE) {
        return;
    }
    std::vector<std::shared_ptr<VkImportedSurface>> evicted;
    {
        std::lock_guard cache_lock(video_shared_cache_mutex_);
        for (auto& entry : video_shared_cache_) {
            if (entry.handle == shared_nt_handle) {
                if (entry.vk_surface) {
                    entry.vk_surface->drain_on_destroy.store(true, std::memory_order_release);
                    evicted.push_back(std::move(entry.vk_surface));
                }
                entry = VideoSharedCacheEntry{};
            }
        }
    }
    // Release cache references outside video_shared_cache_mutex_: if no copy is in flight,
    // ~VkImportedSurface() retires and drains immediately; if a copy holds a strong ref,
    // it keeps VkImage/VkDeviceMemory alive until transfer finishes and then drains.
    evicted.clear();
}

size_t AngleBackend::cached_video_shared_handle_count() const noexcept {
    std::lock_guard cache_lock(video_shared_cache_mutex_);
    size_t count = 0u;
    for (const auto& entry : video_shared_cache_) {
        if (entry.handle != nullptr && entry.texture) {
            ++count;
        }
    }
    return count;
}

bool AngleBackend::resolve_video_shared_surface_locked(
    HANDLE shared_nt_handle,
    Microsoft::WRL::ComPtr<ID3D11Texture2D>& out_tex,
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex>& out_km,
    uint32_t& out_w,
    uint32_t& out_h,
    std::shared_ptr<VkImportedSurface>* out_vk_surface) noexcept {
    out_tex.Reset();
    out_km.Reset();
    out_w = 0u;
    out_h = 0u;
    if (out_vk_surface != nullptr) { out_vk_surface->reset(); }

    {
        std::lock_guard cache_lock(video_shared_cache_mutex_);
        for (auto& entry : video_shared_cache_) {
            if (entry.handle == shared_nt_handle && entry.texture &&
                (!angle_vulkan_active_ || (entry.vk_surface && entry.vk_surface->vk_image != 0ULL))) {
                entry.last_use = ++video_shared_cache_tick_;
                out_tex = entry.texture;
                out_km = entry.keyed_mutex;
                out_w = entry.width;
                out_h = entry.height;
                if (out_vk_surface != nullptr) { *out_vk_surface = entry.vk_surface; }
                return true;
            }
        }
    }

    Microsoft::WRL::ComPtr<ID3D11Device1> open_dev1;
    if (angle_vulkan_active_) {
        open_dev1 = ui_device_;
    } else {
        (void)angle_device_.As(&open_dev1);
    }
    if (!open_dev1) {
        return false;
    }
    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    if (FAILED(open_dev1->OpenSharedResource1(shared_nt_handle, IID_PPV_ARGS(&tex))) || !tex) {
        return false;
    }
    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM || desc.Width == 0u || desc.Height == 0u) {
        return false;
    }
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> km;
    (void)tex.As(&km);
    if ((desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) != 0u && !km) {
        return false;
    }
    std::shared_ptr<VkImportedSurface> vk_surf;
    if (angle_vulkan_active_) {
        uint64_t vk_img = 0ULL;
        uint64_t vk_mem = 0ULL;
        if (!vk_import_d3d11_nt_handle(shared_nt_handle, desc.Width, desc.Height, vk_img, vk_mem)) {
            return false;
        }
        try {
            vk_surf = std::make_shared<VkImportedSurface>(this, vk_img, vk_mem);
        } catch (...) {
            vk_retire_image_and_memory(vk_img, vk_mem);
            vk_maybe_drain_retired_images();
            return false;
        }
    }

    std::shared_ptr<VkImportedSurface> evicted_vk_surf;
    {
        std::lock_guard cache_lock(video_shared_cache_mutex_);
        size_t victim = 0u;
        uint64_t oldest = UINT64_MAX;
        for (size_t i = 0u; i < video_shared_cache_.size(); ++i) {
            if (video_shared_cache_[i].handle == nullptr || !video_shared_cache_[i].texture) {
                victim = i;
                break;
            }
            if (video_shared_cache_[i].last_use < oldest) {
                oldest = video_shared_cache_[i].last_use;
                victim = i;
            }
        }
        evicted_vk_surf = std::move(video_shared_cache_[victim].vk_surface);
        video_shared_cache_[victim] = VideoSharedCacheEntry{
            shared_nt_handle,
            tex,
            km,
            vk_surf,
            desc.Width,
            desc.Height,
            ++video_shared_cache_tick_,
        };
    }
    // Destroy LRU-evicted VkImportedSurface outside video_shared_cache_mutex_.
    evicted_vk_surf.reset();

    out_tex = std::move(tex);
    out_km = std::move(km);
    out_w = desc.Width;
    out_h = desc.Height;
    if (out_vk_surface != nullptr) { *out_vk_surface = std::move(vk_surf); }
    return true;
}

ColorBufferAuthResult AngleBackend::copy_video_shared_to_color_buffer(
    uint32_t color_buffer,
    const ColorBufferToken& token,
    HANDLE shared_nt_handle,
    uint32_t src_w,
    uint32_t src_h) noexcept {
    const ColorBufferAuthResult pre_auth = authorize_color_buffer(color_buffer, token);
    if (pre_auth != ColorBufferAuthResult::Ok) {
        return pre_auth;
    }
    if (shared_nt_handle == nullptr || shared_nt_handle == INVALID_HANDLE_VALUE ||
        src_w == 0u || src_h == 0u ||
        (angle_vulkan_active_ ? (!ui_device_ || ui_device_->GetDeviceRemovedReason() != S_OK)
                              : (!angle_device_ || !angle_context_ || angle_device_->GetDeviceRemovedReason() != S_OK))) {
        return ColorBufferAuthResult::NotFound;
    }

    Microsoft::WRL::ComPtr<ID3D11Texture2D> src_tex;
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> km;
    uint32_t tex_w = 0u;
    uint32_t tex_h = 0u;
    std::shared_ptr<VkImportedSurface> src_vk_surf;
    if (!resolve_video_shared_surface_locked(
            shared_nt_handle, src_tex, km, tex_w, tex_h, &src_vk_surf)) {
        return ColorBufferAuthResult::NotFound;
    }
    if (vk_copy_test_hooks_.before_video_copy_transfer &&
        !vk_copy_test_hooks_.before_video_copy_transfer()) {
        return ColorBufferAuthResult::NotFound;
    }

    std::lock_guard angle_lock(angle_mutex_);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> dst_tex;
    uint64_t dst_vk_img = 0ULL;
    QivEglImageKHR dst_egl_img = nullptr;
    uint32_t cb_w = 0u;
    uint32_t cb_h = 0u;
    {
        std::lock_guard lock(obj_mutex_);
        auto it = color_buffers_.find(color_buffer);
        if (it == color_buffers_.end() || it->second.ref_count == 0u || !color_buffer_has_backing(it->second)) {
            return ColorBufferAuthResult::NotFound;
        }
        if (!token_equal(it->second.token, token)) {
            note_color_buffer_auth_denial();
            return ColorBufferAuthResult::AccessDenied;
        }
        if (it->second.vk_copy_ticket_done < it->second.vk_copy_ticket_pending) {
            it->second.vk_copy_ticket_done = it->second.vk_copy_ticket_pending;
            it->second.vk_copy_last_ok = false;
            vk_copy_cv_.notify_all();
        }
        if (angle_vulkan_active_) {
            if (!ensure_color_buffer_egl_image_locked(it->second)) {
                return ColorBufferAuthResult::NotFound;
            }
            dst_vk_img = it->second.vk_image;
            dst_egl_img = it->second.egl_image;
        } else {
            dst_tex = it->second.angle_texture;
        }
        cb_w = it->second.width;
        cb_h = it->second.height;
    }

    const uint32_t copy_w = std::min({src_w, tex_w, cb_w});
    const uint32_t copy_h = std::min({src_h, tex_h, cb_h});
    if (copy_w == 0u || copy_h == 0u) {
        return ColorBufferAuthResult::NotFound;
    }

    if (angle_vulkan_active_) {
        if (!src_vk_surf || src_vk_surf->vk_image == 0ULL) {
            return ColorBufferAuthResult::NotFound;
        }
        if (!vk_transfer_color_buffer_and_shared(
                dst_egl_img, dst_vk_img, src_vk_surf->vk_image, src_vk_surf->vk_memory,
                copy_w, copy_h, /*cb_to_shared=*/false, /*use_keyed_mutex=*/(km != nullptr))) {
            return ColorBufferAuthResult::NotFound;
        }
        {
            std::lock_guard lock(obj_mutex_);
            if (auto it = color_buffers_.find(color_buffer); it != color_buffers_.end()) {
                it->second.vk_copy_last_ok = true;
            }
        }
        return ColorBufferAuthResult::Ok;
    }

    if (km) {
        const HRESULT acq_hr = km->AcquireSync(0u, 1000u);
        const VkCopyAcquireStatus st =
            classify_keyed_mutex_acquire(acq_hr, angle_device_->GetDeviceRemovedReason());
        if (st != VkCopyAcquireStatus::Ok) {
            if (st == VkCopyAcquireStatus::Abandoned) {
                (void)km->ReleaseSync(0u);
            }
            return ColorBufferAuthResult::NotFound;
        }
    }

    const D3D11_BOX box{0u, 0u, 0u, copy_w, copy_h, 1u};
    angle_context_->CopySubresourceRegion(dst_tex.Get(), 0u, 0u, 0u, 0u, src_tex.Get(), 0u, &box);
    angle_context_->Flush();

    bool release_ok = true;
    if (km) {
        release_ok = (km->ReleaseSync(0u) == S_OK);
    }
    if (!release_ok || angle_device_->GetDeviceRemovedReason() != S_OK) {
        return ColorBufferAuthResult::NotFound;
    }
    {
        std::lock_guard lock(obj_mutex_);
        if (auto it = color_buffers_.find(color_buffer); it != color_buffers_.end()) {
            it->second.vk_copy_last_ok = true;
        }
    }
    return ColorBufferAuthResult::Ok;
}

ColorBufferAuthResult AngleBackend::copy_color_buffer_to_video_shared(
    uint32_t color_buffer,
    const ColorBufferToken& token,
    HANDLE dst_shared_nt_handle,
    uint32_t& out_w,
    uint32_t& out_h) noexcept {
    out_w = 0u;
    out_h = 0u;
    const ColorBufferAuthResult pre_auth = authorize_color_buffer(color_buffer, token);
    if (pre_auth != ColorBufferAuthResult::Ok) {
        return pre_auth;
    }
    if (dst_shared_nt_handle == nullptr || dst_shared_nt_handle == INVALID_HANDLE_VALUE ||
        (angle_vulkan_active_ ? (!ui_device_ || ui_device_->GetDeviceRemovedReason() != S_OK)
                              : (!angle_device_ || !angle_context_ || angle_device_->GetDeviceRemovedReason() != S_OK))) {
        return ColorBufferAuthResult::NotFound;
    }

    Microsoft::WRL::ComPtr<ID3D11Texture2D> dst_tex;
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> km;
    uint32_t tex_w = 0u;
    uint32_t tex_h = 0u;
    std::shared_ptr<VkImportedSurface> dst_vk_surf;
    if (!resolve_video_shared_surface_locked(
            dst_shared_nt_handle, dst_tex, km, tex_w, tex_h, &dst_vk_surf)) {
        return ColorBufferAuthResult::NotFound;
    }

    std::lock_guard angle_lock(angle_mutex_);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> src_tex;
    uint64_t src_vk_img = 0ULL;
    QivEglImageKHR src_egl_img = nullptr;
    uint32_t cb_w = 0u;
    uint32_t cb_h = 0u;
    {
        std::lock_guard lock(obj_mutex_);
        auto it = color_buffers_.find(color_buffer);
        if (it == color_buffers_.end() || it->second.ref_count == 0u || !color_buffer_has_backing(it->second)) {
            return ColorBufferAuthResult::NotFound;
        }
        if (!token_equal(it->second.token, token)) {
            note_color_buffer_auth_denial();
            return ColorBufferAuthResult::AccessDenied;
        }
        if (angle_vulkan_active_) {
            if (!ensure_color_buffer_egl_image_locked(it->second)) {
                return ColorBufferAuthResult::NotFound;
            }
            src_vk_img = it->second.vk_image;
            src_egl_img = it->second.egl_image;
        } else {
            src_tex = it->second.angle_texture;
        }
        cb_w = it->second.width;
        cb_h = it->second.height;
    }

    const uint32_t copy_w = std::min(cb_w, tex_w);
    const uint32_t copy_h = std::min(cb_h, tex_h);
    if (copy_w == 0u || copy_h == 0u) {
        return ColorBufferAuthResult::NotFound;
    }

    if (angle_vulkan_active_) {
        if (!dst_vk_surf || dst_vk_surf->vk_image == 0ULL) {
            return ColorBufferAuthResult::NotFound;
        }
        if (!vk_transfer_color_buffer_and_shared(
                src_egl_img, src_vk_img, dst_vk_surf->vk_image, dst_vk_surf->vk_memory,
                copy_w, copy_h, /*cb_to_shared=*/true, /*use_keyed_mutex=*/(km != nullptr),
                &dst_vk_surf->vk_layout_initialized)) {
            return ColorBufferAuthResult::NotFound;
        }
        out_w = copy_w;
        out_h = copy_h;
        return ColorBufferAuthResult::Ok;
    }

    if (km) {
        const HRESULT acq_hr = km->AcquireSync(0u, 1000u);
        const VkCopyAcquireStatus st =
            classify_keyed_mutex_acquire(acq_hr, angle_device_->GetDeviceRemovedReason());
        if (st != VkCopyAcquireStatus::Ok) {
            if (st == VkCopyAcquireStatus::Abandoned) {
                (void)km->ReleaseSync(0u);
            }
            return ColorBufferAuthResult::NotFound;
        }
    }

    const D3D11_BOX box{0u, 0u, 0u, copy_w, copy_h, 1u};
    angle_context_->Flush();
    angle_context_->CopySubresourceRegion(dst_tex.Get(), 0u, 0u, 0u, 0u, src_tex.Get(), 0u, &box);
    angle_context_->Flush();

    bool release_ok = true;
    if (km) {
        release_ok = (km->ReleaseSync(0u) == S_OK);
    }
    if (!release_ok || angle_device_->GetDeviceRemovedReason() != S_OK) {
        return ColorBufferAuthResult::NotFound;
    }
    out_w = copy_w;
    out_h = copy_h;
    return ColorBufferAuthResult::Ok;
}

uint32_t AngleBackend::create_image_from_color_buffer(
    uint32_t color_buffer,
    qiv::devices::GuestPrincipal caller) {
    std::lock_guard lock(obj_mutex_);
    if (shutting_down_ || images_.size() >= kMaxImages || procs_.eglCreateImageKHR == nullptr) {
        return 0u;
    }
    auto cbit = color_buffers_.find(color_buffer);
    if (cbit == color_buffers_.end() || cbit->second.ref_count == 0u || !color_buffer_has_backing(cbit->second)) {
        return 0u;
    }
    if (cbit->second.ref_count == UINT32_MAX) {
        return 0u;
    }
    if (!quota_.try_acquire(AngleObjectKind::EglImage, caller.uid)) {
        return 0u;
    }
    if (!ensure_color_buffer_egl_image_locked(cbit->second)) {
        quota_.release(AngleObjectKind::EglImage, caller.uid);
        return 0u;
    }
    const uint32_t handle = alloc_handle_locked();
    if (handle == 0u) {
        quota_.release(AngleObjectKind::EglImage, caller.uid);
        return 0u;
    }
    ++cbit->second.ref_count;
    images_.emplace(handle, ImageObj{color_buffer, cbit->second.egl_image, false, caller.uid});
    return handle;
}

uint32_t AngleBackend::create_image_from_texture_2d(
    uint32_t context_id,
    uint32_t texture_id,
    int32_t level,
    qiv::devices::GuestPrincipal caller) {
    if (context_id == 0u || texture_id == 0u || level < 0 || level > 16 ||
        procs_.eglCreateImageKHR == nullptr) {
        return 0u;
    }
    QivEglContext egl_ctx = nullptr;
    {
        std::lock_guard lock(obj_mutex_);
        if (shutting_down_ || images_.size() >= kMaxImages) {
            return 0u;
        }
        auto cit = contexts_.find(context_id);
        if (cit == contexts_.end() || cit->second.egl_ctx == nullptr) {
            return 0u;
        }
        if (!quota_.try_acquire(AngleObjectKind::EglImage, caller.uid)) {
            return 0u;
        }
        egl_ctx = cit->second.egl_ctx;
    }

    const QivEglInt attribs[] = {
        kEglGlTextureLevelKhr, level,
        kEglImagePreservedKhr, static_cast<QivEglInt>(kEglTrue),
        kEglNone,
    };
    QivEglImageKHR egl_img = procs_.eglCreateImageKHR(
        display_,
        egl_ctx,
        kEglGlTexture2DKhr,
        reinterpret_cast<QivEglClientBuffer>(static_cast<uintptr_t>(texture_id)),
        attribs);
    if (egl_img == nullptr) {
        std::lock_guard lock(obj_mutex_);
        quota_.release(AngleObjectKind::EglImage, caller.uid);
        return 0u;
    }

    std::lock_guard lock(obj_mutex_);
    if (shutting_down_ || images_.size() >= kMaxImages) {
        quota_.release(AngleObjectKind::EglImage, caller.uid);
        if (procs_.eglDestroyImageKHR != nullptr) {
            (void)procs_.eglDestroyImageKHR(display_, egl_img);
        }
        return 0u;
    }
    const uint32_t handle = alloc_handle_locked();
    if (handle == 0u) {
        quota_.release(AngleObjectKind::EglImage, caller.uid);
        if (procs_.eglDestroyImageKHR != nullptr) {
            (void)procs_.eglDestroyImageKHR(display_, egl_img);
        }
        return 0u;
    }
    images_.emplace(handle, ImageObj{0u, egl_img, true, caller.uid});
    return handle;
}

int32_t AngleBackend::destroy_image(uint32_t image_id) {
    QivEglImageKHR owned_img = nullptr;
    {
        std::lock_guard lock(obj_mutex_);
        auto it = images_.find(image_id);
        if (it == images_.end()) {
            return 0;
        }
        const uint32_t cb_id = it->second.color_buffer_id;
        const uint32_t charged_uid = it->second.charged_uid;
        if (it->second.owns_egl_image) {
            owned_img = it->second.egl_image;
        }
        images_.erase(it);
        quota_.release(AngleObjectKind::EglImage, charged_uid);
        if (cb_id != 0u) {
            close_color_buffer_locked(cb_id);
        }
    }
    if (owned_img != nullptr && procs_.eglDestroyImageKHR != nullptr) {
        (void)procs_.eglDestroyImageKHR(display_, owned_img);
    }
    return 1;
}

QivEglImageKHR AngleBackend::try_resolve_egl_image(
    uint32_t image_id,
    uint32_t& out_pending_color_buffer) const noexcept {
    out_pending_color_buffer = 0u;
    std::lock_guard lock(obj_mutex_);
    auto it = images_.find(image_id);
    if (it == images_.end()) {
        return nullptr;
    }
    if (it->second.color_buffer_id != 0u) {
        auto cbit = color_buffers_.find(it->second.color_buffer_id);
        if (cbit != color_buffers_.end()) {
            if (cbit->second.vk_copy_ticket_done < cbit->second.vk_copy_ticket_pending) {
                out_pending_color_buffer = it->second.color_buffer_id;
                return nullptr;
            }
            if (!cbit->second.vk_copy_last_ok) {
                out_pending_color_buffer = 0u;
                return nullptr;
            }
        }
    }
    return it->second.egl_image;
}

QivEglImageKHR AngleBackend::resolve_egl_image(uint32_t image_id) const {
    uint32_t pending_cb = 0u;
    QivEglImageKHR img = try_resolve_egl_image(image_id, pending_cb);
    if (pending_cb != 0u) {
        count_dropped_vk_frame_once(pending_cb);
        return nullptr;
    }
    return img;
}

uint64_t AngleBackend::create_sync() {
    QivEglSyncKHR egl_sync = nullptr;
    if (procs_.eglCreateSyncKHR != nullptr &&
        procs_.eglGetCurrentContext != nullptr &&
        procs_.eglGetCurrentContext() != nullptr) {
        egl_sync = procs_.eglCreateSyncKHR(display_, kEglSyncFenceKhr, nullptr);
        if (egl_sync != nullptr) {
            procs_.glFlush();
        }
    }
    if (egl_sync == nullptr && angle_context_) {
        angle_context_->Flush();
    }

    std::lock_guard lock(obj_mutex_);
    if (syncs_.size() >= kMaxSyncs) {
        if (egl_sync != nullptr && procs_.eglDestroySyncKHR != nullptr) {
            (void)procs_.eglDestroySyncKHR(display_, egl_sync);
        }
        return 0ULL;
    }
    uint64_t id = next_sync_handle_++;
    if (id == 0ULL) {
        id = next_sync_handle_++;
    }
    syncs_.emplace(id, SyncObj{egl_sync});
    return id;
}

int32_t AngleBackend::client_wait_sync(uint64_t sync_id, uint64_t timeout_ns) {
    QivEglSyncKHR egl_sync = nullptr;
    {
        std::lock_guard lock(obj_mutex_);
        auto it = syncs_.find(sync_id);
        if (it == syncs_.end()) {
            return -1;
        }
        egl_sync = it->second.egl_sync;
    }
    if (egl_sync == nullptr || procs_.eglClientWaitSyncKHR == nullptr) {
        return 1; // Already flushed synthetic fence
    }
    const uint64_t clamped_timeout_ns = std::min<uint64_t>(timeout_ns, 50'000'000ULL);
    const QivEglInt res = procs_.eglClientWaitSyncKHR(
        display_, egl_sync, kEglSyncFlushCommandsBitKhr, clamped_timeout_ns);
    if (res == kEglConditionSatisfiedKhr) {
        return 1;
    }
    if (res == kEglTimeoutExpiredKhr) {
        return 0;
    }
    return -1;
}

void AngleBackend::destroy_sync(uint64_t sync_id) {
    QivEglSyncKHR egl_sync = nullptr;
    {
        std::lock_guard lock(obj_mutex_);
        auto it = syncs_.find(sync_id);
        if (it == syncs_.end()) {
            return;
        }
        egl_sync = it->second.egl_sync;
        syncs_.erase(it);
    }
    if (egl_sync != nullptr && procs_.eglDestroySyncKHR != nullptr) {
        (void)procs_.eglDestroySyncKHR(display_, egl_sync);
    }
}

uint32_t AngleBackend::create_window_surface(
    uint32_t config_id,
    uint32_t width,
    uint32_t height,
    qiv::devices::GuestPrincipal caller) {
    if (config_id == 0u || width == 0u || height == 0u || width > 8192u || height > 8192u) {
        return 0u;
    }
    std::lock_guard lock(obj_mutex_);
    if (shutting_down_ || window_surfaces_.size() >= kMaxWindowSurfaces) {
        return 0u;
    }
    if (!quota_.try_acquire(AngleObjectKind::WindowSurface, caller.uid)) {
        return 0u;
    }
    WindowSurfaceObj surf{};
    surf.config_id = config_id;
    surf.msaa_samples = msaa_samples_for_config(config_id);
    surf.charged_uid = caller.uid;
    if (!allocate_surface_slots_locked(surf, width, height)) {
        quota_.release(AngleObjectKind::WindowSurface, caller.uid);
        return 0u;
    }
    const uint32_t handle = alloc_handle_locked();
    if (handle == 0u) {
        release_surface_slots_locked(surf);
        quota_.release(AngleObjectKind::WindowSurface, caller.uid);
        return 0u;
    }
    window_surfaces_.emplace(handle, std::move(surf));
    return handle;
}

void AngleBackend::destroy_window_surface(uint32_t surface_id) {
    {
        std::lock_guard lock(obj_mutex_);
        auto it = window_surfaces_.find(surface_id);
        if (it == window_surfaces_.end()) {
            return;
        }
        const uint32_t old_cb = it->second.attached_cb;
        const uint32_t charged_uid = it->second.charged_uid;
        it->second.attached_cb = 0u;
        release_surface_slots_locked(it->second);
        window_surfaces_.erase(it);
        quota_.release(AngleObjectKind::WindowSurface, charged_uid);
        if (old_cb != 0u) {
            close_color_buffer_locked(old_cb);
        }
    }
    if (angle_vulkan_active_) {
        vk_drain_retired_images(/*force_wait_idle=*/true);
    }
}

int32_t AngleBackend::set_window_color_buffer(
    uint32_t surface_id,
    uint32_t color_buffer,
    uint32_t bound_ctx,
    uint32_t bound_draw_surf,
    uint32_t bound_read_surf) {
    std::lock_guard angle_lock(angle_mutex_);
    const bool is_bound = (bound_ctx != 0u) &&
                          (bound_draw_surf == surface_id || bound_read_surf == surface_id);

    uint32_t old_cb = 0u;
    uint32_t target_w = 0u;
    uint32_t target_h = 0u;
    uint32_t surf_config_id = 1u;
    uint32_t surf_msaa_samples = 0u;
    bool need_new_render_surface = false;
    {
        std::lock_guard lock(obj_mutex_);
        auto sit = window_surfaces_.find(surface_id);
        auto cbit = color_buffers_.find(color_buffer);
        if (sit == window_surfaces_.end() || cbit == color_buffers_.end() || cbit->second.ref_count == 0u) {
            return -1;
        }
        target_w = cbit->second.width;
        target_h = cbit->second.height;
        surf_config_id = sit->second.config_id;
        surf_msaa_samples = sit->second.msaa_samples;
        need_new_render_surface =
            (sit->second.attached_egl_surface == nullptr) ||
            (!angle_vulkan_active_ && surf_msaa_samples == 0u && sit->second.attached_egl_image == nullptr) ||
            (sit->second.attached_render_w != target_w) ||
            (sit->second.attached_render_h != target_h);
    }

    // Allocate the per-surface ANGLE render target outside obj_mutex_ before mutating surf,
    // so allocation failures never disturb existing bindings or ColorBuffer refcounts.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> new_render_tex;
    QivEglSurface new_egl_surface = nullptr;
    QivEglImageKHR new_egl_image = nullptr;
    auto cleanup_new = [&]() noexcept {
        if (new_egl_image != nullptr && procs_.eglDestroyImageKHR != nullptr) {
            (void)procs_.eglDestroyImageKHR(display_, new_egl_image);
            new_egl_image = nullptr;
        }
        if (new_egl_surface != nullptr && procs_.eglDestroySurface != nullptr) {
            (void)procs_.eglDestroySurface(display_, new_egl_surface);
            new_egl_surface = nullptr;
        }
        new_render_tex.Reset();
    };
    if (need_new_render_surface) {
        if (target_w == 0u || target_h == 0u || target_w > 8192u || target_h > 8192u) {
            return -1;
        }
        if (angle_vulkan_active_ || surf_msaa_samples > 0u) {
            const QivEglInt pb_attribs[] = {
                0x3057, static_cast<QivEglInt>(target_w),
                0x3056, static_cast<QivEglInt>(target_h),
                kEglNone,
            };
            new_egl_surface = procs_.eglCreatePbufferSurface(
                display_, resolve_host_egl_config(surf_config_id), pb_attribs);
            if (new_egl_surface == nullptr) {
                return -1;
            }
        } else {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = target_w;
            td.Height = target_h;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc = {1, 0};
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            td.MiscFlags = 0u;
            if (FAILED(angle_device_->CreateTexture2D(&td, nullptr, &new_render_tex))) {
                return -1;
            }
            const QivEglInt pbuffer_attribs[] = {kEglNone};
            new_egl_surface = procs_.eglCreatePbufferFromClientBuffer(
                display_,
                kEglD3DTextureAngle,
                static_cast<QivEglClientBuffer>(new_render_tex.Get()),
                default_config_,
                pbuffer_attribs);
            if (new_egl_surface == nullptr) {
                cleanup_new();
                return -1;
            }
            new_egl_image = procs_.eglCreateImageKHR(
                display_,
                nullptr,
                kEglD3D11TextureAngle,
                static_cast<QivEglClientBuffer>(new_render_tex.Get()),
                nullptr);
            if (new_egl_image == nullptr) {
                cleanup_new();
                return -1;
            }
        }
    }

    Microsoft::WRL::ComPtr<ID3D11Texture2D> old_render_tex;
    QivEglSurface old_egl_surface = nullptr;
    QivEglImageKHR old_egl_image = nullptr;
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> old_slot_mutex;
    QivEglContext egl_ctx = nullptr;
    QivEglSurface egl_draw = nullptr;
    QivEglSurface egl_read = nullptr;
    bool needs_rebind = false;
    {
        std::lock_guard lock(obj_mutex_);
        auto sit = window_surfaces_.find(surface_id);
        auto cbit = color_buffers_.find(color_buffer);
        if (sit == window_surfaces_.end() || cbit == color_buffers_.end() ||
            cbit->second.width != target_w || cbit->second.height != target_h) {
            cleanup_new();
            return -1;
        }
        // Validate bound context/surfaces BEFORE mutating attached_cb or ref_count so
        // an error return cannot leak old_cb's reference count.
        auto cit = contexts_.end();
        auto dit = window_surfaces_.end();
        auto rit = window_surfaces_.end();
        if (is_bound) {
            cit = contexts_.find(bound_ctx);
            dit = window_surfaces_.find(bound_draw_surf);
            rit = window_surfaces_.find(bound_read_surf != 0u ? bound_read_surf : bound_draw_surf);
            if (cit == contexts_.end() || dit == window_surfaces_.end() || rit == window_surfaces_.end()) {
                cleanup_new();
                return -1;
            }
        }
        const uint32_t prev_attached_cb = sit->second.attached_cb;
        if (prev_attached_cb != color_buffer) {
            if (cbit->second.ref_count == UINT32_MAX) {
                cleanup_new();
                return -1;
            }
            old_cb = prev_attached_cb;
            ++cbit->second.ref_count;
            sit->second.attached_cb = color_buffer;
        }
        sit->second.width = cbit->second.width;
        sit->second.height = cbit->second.height;

        if (need_new_render_surface) {
            old_render_tex = std::move(sit->second.attached_render_tex);
            old_egl_surface = sit->second.attached_egl_surface;
            old_egl_image = sit->second.attached_egl_image;
            sit->second.attached_render_tex = std::move(new_render_tex);
            sit->second.attached_egl_surface = new_egl_surface;
            sit->second.attached_egl_image = new_egl_image;
            sit->second.attached_render_w = target_w;
            sit->second.attached_render_h = target_h;
            new_egl_surface = nullptr;
            new_egl_image = nullptr;
            needs_rebind = true;
        }

        // If transitioning from internal triple-buffered slots -> attached ColorBuffer, capture
        // any acquired internal slot mutex to release right after rebinding ANGLE.
        if (prev_attached_cb == 0u) {
            needs_rebind = true;
            auto& slot = sit->second.slots[sit->second.write_idx];
            if (slot.angle_acquired && slot.angle_mutex) {
                old_slot_mutex = slot.angle_mutex;
                slot.angle_acquired = false;
            }
        }

        if (is_bound && needs_rebind) {
            egl_ctx = cit->second.egl_ctx;
            egl_draw = resolve_surface_egl_locked(dit->second);
            egl_read = resolve_surface_egl_locked(rit->second);
        }
    }

    int32_t rc = 0;
    if (is_bound && needs_rebind) {
        if (egl_draw == nullptr || egl_read == nullptr ||
            procs_.eglMakeCurrent(display_, egl_draw, egl_read, egl_ctx) == kEglFalse) {
            rc = -1;
        }
    }
    if (old_egl_image != nullptr && procs_.eglDestroyImageKHR != nullptr) {
        (void)procs_.eglDestroyImageKHR(display_, old_egl_image);
    }
    if (old_egl_surface != nullptr && procs_.eglDestroySurface != nullptr) {
        (void)procs_.eglDestroySurface(display_, old_egl_surface);
    }
    old_render_tex.Reset();
    if (old_slot_mutex) {
        if (angle_context_) { angle_context_->Flush(); }
        (void)old_slot_mutex->ReleaseSync(0);
    }
    if (old_cb != 0u) {
        std::lock_guard lock(obj_mutex_);
        close_color_buffer_locked(old_cb);
    }
    return rc;
}

uint32_t AngleBackend::create_context(
    uint32_t config_id,
    uint32_t share_ctx_id,
    uint32_t gl_version,
    qiv::devices::GuestPrincipal caller) {
    if (config_id == 0u) {
        return 0u;
    }
    std::lock_guard lock(obj_mutex_);
    if (shutting_down_ || contexts_.size() >= kMaxContexts) {
        return 0u;
    }
    QivEglContext share_ctx = nullptr;
    if (share_ctx_id != 0u) {
        auto it = contexts_.find(share_ctx_id);
        if (it == contexts_.end()) {
            return 0u;
        }
        share_ctx = it->second.egl_ctx;
    }
    if (!quota_.try_acquire(AngleObjectKind::GlContext, caller.uid)) {
        return 0u;
    }
    QivEglInt major = 2;
    QivEglInt minor = 0;
    if (gl_version >= 0x10000u) {
        major = static_cast<QivEglInt>((gl_version >> 16) & 0xFFFFu);
        minor = static_cast<QivEglInt>(gl_version & 0xFFFFu);
    } else if (gl_version >= 3u) {
        major = 3;
        minor = 0;
    }
    if (major < 2 || major > 3 || minor < 0 || minor > 2) {
        quota_.release(AngleObjectKind::GlContext, caller.uid);
        return 0u;
    }
    const uint32_t packed_req = (static_cast<uint32_t>(major) << 16) | static_cast<uint32_t>(minor);
    if (packed_req > backed_gles_version_) {
        if (allow_post_fallback_es3_downgrade_.load(std::memory_order_acquire) &&
            major == 3 && backed_gles_version_ >= 0x30000u) {
            // Already-booted guest (ro.opengles.version=196610) recovered into an ANGLE D3D11
            // fallback worker after repeated crashes: clamp ES 3.x minor to the backed version
            // so SurfaceFlinger/SystemUI can recreate contexts cleanly instead of black-screening.
            minor = static_cast<QivEglInt>(backed_gles_version_ & 0xFFFFu);
        } else {
            quota_.release(AngleObjectKind::GlContext, caller.uid);
            return 0u;
        }
    }
    if (major == 3 && backed_gles_version_ >= 0x30002u) {
        // Backwards-compatible ES 3.x upgrade per EGL_KHR_create_context so standard Android ES 3
        // callers receive ES 3.2 when ANGLE Vulkan backs 3.2.
        minor = 2;
    }
    const QivEglConfig matched_cfg = resolve_host_egl_config(config_id);
    const QivEglConfig ctx_cfg = supports_no_config_context_ ? nullptr : matched_cfg;
    QivEglContext ctx = nullptr;
    if (major >= 3) {
        const QivEglInt attribs[] = {
            kEglContextMajorVersion, major,
            kEglContextMinorVersion, minor,
            kEglNone,
        };
        ctx = procs_.eglCreateContext(display_, ctx_cfg, share_ctx, attribs);
        if (ctx == nullptr && ctx_cfg == nullptr) {
            ctx = procs_.eglCreateContext(display_, matched_cfg, share_ctx, attribs);
        }
    } else {
        const QivEglInt attribs[] = {kEglContextClientVersion, 2, kEglNone};
        ctx = procs_.eglCreateContext(display_, ctx_cfg, share_ctx, attribs);
        if (ctx == nullptr && ctx_cfg == nullptr) {
            ctx = procs_.eglCreateContext(display_, matched_cfg, share_ctx, attribs);
        }
    }
    if (ctx == nullptr) {
        quota_.release(AngleObjectKind::GlContext, caller.uid);
        return 0u;
    }
    const uint32_t handle = alloc_handle_locked();
    if (handle == 0u) {
        (void)procs_.eglDestroyContext(display_, ctx);
        quota_.release(AngleObjectKind::GlContext, caller.uid);
        return 0u;
    }
    contexts_.emplace(handle, ContextObj{ctx, static_cast<uint32_t>(major), caller.uid});
    return handle;
}

void AngleBackend::destroy_context(uint32_t context_id) {
    std::lock_guard lock(obj_mutex_);
    auto it = contexts_.find(context_id);
    if (it == contexts_.end()) {
        return;
    }
    const uint32_t charged_uid = it->second.charged_uid;
    if (it->second.egl_ctx != nullptr) {
        (void)procs_.eglDestroyContext(display_, it->second.egl_ctx);
    }
    contexts_.erase(it);
    quota_.release(AngleObjectKind::GlContext, charged_uid);
}

uint32_t AngleBackend::context_gl_major(uint32_t context_id) const noexcept {
    std::lock_guard lock(obj_mutex_);
    auto it = contexts_.find(context_id);
    return (it != contexts_.end()) ? it->second.gl_major : 0u;
}

int32_t AngleBackend::make_current(
    uint32_t context_id,
    uint32_t draw_surface_id,
    uint32_t read_surface_id,
    uint32_t& out_bound_ctx,
    uint32_t& out_bound_surf,
    uint32_t* out_bound_read_surf) {
    auto release_surf_mutex = [this](uint32_t surf_id) {
        if (surf_id == 0u) {
            return;
        }
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> km;
        {
            std::lock_guard lock(obj_mutex_);
            auto sit = window_surfaces_.find(surf_id);
            if (sit != window_surfaces_.end() && sit->second.attached_cb == 0u) {
                auto& slot = sit->second.slots[sit->second.write_idx];
                if (slot.angle_acquired && slot.angle_mutex) {
                    km = slot.angle_mutex;
                    slot.angle_acquired = false;
                }
            }
        }
        if (km) {
            if (angle_context_) { angle_context_->Flush(); }
            (void)km->ReleaseSync(0);
        }
    };

    const uint32_t prev_draw_surf = out_bound_surf;
    const uint32_t prev_read_surf = (out_bound_read_surf != nullptr) ? *out_bound_read_surf : 0u;

    if (context_id == 0u && draw_surface_id == 0u && read_surface_id == 0u) {
        (void)procs_.eglMakeCurrent(display_, nullptr, nullptr, nullptr);
        release_surf_mutex(prev_draw_surf);
        if (prev_read_surf != 0u && prev_read_surf != prev_draw_surf) {
            release_surf_mutex(prev_read_surf);
        }
        out_bound_ctx = 0u;
        out_bound_surf = 0u;
        if (out_bound_read_surf != nullptr) {
            *out_bound_read_surf = 0u;
        }
        return 0;
    }

    if (context_id == 0u || (draw_surface_id == 0u) != (read_surface_id == 0u)) {
        return -1;
    }

    if (draw_surface_id == 0u && read_surface_id == 0u) {
        // EGL_KHR_surfaceless_context: bind context with EGL_NO_SURFACE for both draw & read.
        QivEglContext egl_ctx = nullptr;
        {
            std::lock_guard lock(obj_mutex_);
            auto cit = contexts_.find(context_id);
            if (cit == contexts_.end()) {
                return -1;
            }
            egl_ctx = cit->second.egl_ctx;
        }
        if (egl_ctx == nullptr || procs_.eglMakeCurrent(display_, nullptr, nullptr, egl_ctx) == kEglFalse) {
            return -1;
        }
        if (prev_draw_surf != 0u) {
            release_surf_mutex(prev_draw_surf);
        }
        if (prev_read_surf != 0u && prev_read_surf != prev_draw_surf) {
            release_surf_mutex(prev_read_surf);
        }
        out_bound_ctx = context_id;
        out_bound_surf = 0u;
        if (out_bound_read_surf != nullptr) {
            *out_bound_read_surf = 0u;
        }
        return 0;
    }

    if (read_surface_id != draw_surface_id && out_bound_read_surf == nullptr) {
        return -1;
    }

    QivEglContext egl_ctx = nullptr;
    QivEglSurface egl_draw = nullptr;
    QivEglSurface egl_read = nullptr;
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> draw_mutex;
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> read_mutex;
    bool need_draw_acquire = false;
    bool need_read_acquire = false;
    {
        std::lock_guard lock(obj_mutex_);
        auto cit = contexts_.find(context_id);
        auto dit = window_surfaces_.find(draw_surface_id);
        auto rit = window_surfaces_.find(read_surface_id);
        if (cit == contexts_.end() || dit == window_surfaces_.end() || rit == window_surfaces_.end()) {
            return -1;
        }
        egl_ctx = cit->second.egl_ctx;
        egl_draw = resolve_surface_egl_locked(dit->second);
        egl_read = resolve_surface_egl_locked(rit->second);
        if (egl_draw == nullptr || egl_read == nullptr) {
            return -1;
        }
        if (!angle_vulkan_active_ && dit->second.attached_cb == 0u) {
            auto& dslot = dit->second.slots[dit->second.write_idx];
            if (!dslot.angle_acquired && dslot.angle_mutex) {
                draw_mutex = dslot.angle_mutex;
                need_draw_acquire = true;
            }
        }
        if (!angle_vulkan_active_ && read_surface_id != draw_surface_id && rit->second.attached_cb == 0u) {
            auto& rslot = rit->second.slots[rit->second.write_idx];
            if (!rslot.angle_acquired && rslot.angle_mutex) {
                read_mutex = rslot.angle_mutex;
                need_read_acquire = true;
            }
        }
    }

    if (need_draw_acquire && draw_mutex) {
        if (draw_mutex->AcquireSync(0, 1000) != S_OK) {
            return -1;
        }
    }
    if (need_read_acquire && read_mutex) {
        if (read_mutex->AcquireSync(0, 1000) != S_OK) {
            if (need_draw_acquire && draw_mutex) {
                (void)draw_mutex->ReleaseSync(0);
            }
            return -1;
        }
    }

    if (procs_.eglMakeCurrent(display_, egl_draw, egl_read, egl_ctx) == kEglFalse) {
        if (need_read_acquire && read_mutex) {
            (void)read_mutex->ReleaseSync(0);
        }
        if (need_draw_acquire && draw_mutex) {
            (void)draw_mutex->ReleaseSync(0);
        }
        return -1;
    }

    bool configure_psc = false;
    {
        std::lock_guard lock(obj_mutex_);
        if (parallel_shader_compile_active_ && procs_.glMaxShaderCompilerThreadsKHR != nullptr) {
            if (auto cit = contexts_.find(context_id);
                cit != contexts_.end() && !cit->second.compiler_threads_configured) {
                cit->second.compiler_threads_configured = true;
                configure_psc = true;
            }
        }
        if (need_draw_acquire) {
            if (auto dit = window_surfaces_.find(draw_surface_id);
                dit != window_surfaces_.end() && dit->second.attached_cb == 0u) {
                dit->second.slots[dit->second.write_idx].angle_acquired = true;
            }
        }
        if (need_read_acquire) {
            if (auto rit = window_surfaces_.find(read_surface_id);
                rit != window_surfaces_.end() && rit->second.attached_cb == 0u) {
                rit->second.slots[rit->second.write_idx].angle_acquired = true;
            }
        }
    }
    if (configure_psc) {
        const uint32_t hw = std::thread::hardware_concurrency();
        procs_.glMaxShaderCompilerThreadsKHR(std::clamp(hw / 2u, 2u, 4u));
    }

    if (prev_draw_surf != 0u && prev_draw_surf != draw_surface_id && prev_draw_surf != read_surface_id) {
        release_surf_mutex(prev_draw_surf);
    }
    if (prev_read_surf != 0u && prev_read_surf != prev_draw_surf &&
        prev_read_surf != draw_surface_id && prev_read_surf != read_surface_id) {
        release_surf_mutex(prev_read_surf);
    }

    out_bound_ctx = context_id;
    out_bound_surf = draw_surface_id;
    if (out_bound_read_surf != nullptr) {
        *out_bound_read_surf = read_surface_id;
    }
    return 0;
}

int32_t AngleBackend::flush_window_color_buffer(
    uint32_t surface_id,
    uint32_t current_context_id) {
    if (current_context_id == 0u) {
        return -1;
    }

    std::lock_guard angle_lock(angle_mutex_);

    // Fast path for surfaces attached to an explicit ColorBufferObj (Phase 3 gles_triangle
    // & Phase 4 Android BufferQueue): GPU Y-flip blit from ANGLE's bottom-up EGLSurface
    // render target into the ColorBuffer's top-down VRAM texture (zero CPU readbacks).
    Microsoft::WRL::ComPtr<ID3D11Texture2D> attached_tex;
    uint64_t attached_vk_img = 0ULL;
    QivEglSurface attached_src_surface = nullptr;
    QivEglImageKHR src_render_image = nullptr;
    QivEglImageKHR dst_cb_image = nullptr;
    uint32_t attached_w = 0u;
    uint32_t attached_h = 0u;
    uint32_t attached_msaa_samples = 0u;
    uint32_t unattached_msaa_samples = 0u;
    bool has_attached_cb = false;

    PublishedFrame frame{};
    QivEglContext egl_ctx = nullptr;
    QivEglSurface finished_surface = nullptr;
    QivEglSurface next_surface = nullptr;
    uint64_t finished_slot_vk_img = 0ULL;
    uint64_t finished_slot_vk_mem = 0ULL;
    uint64_t unattached_vk_img = 0ULL;
    QivEglImageKHR unattached_egl_img = nullptr;
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> finished_angle_mutex;
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> next_angle_mutex;
    bool finished_was_acquired = false;
    bool next_needs_acquire = false;
    uint32_t finished_idx = 0u;
    uint32_t next_idx = 0u;

    {
        std::lock_guard lock(obj_mutex_);
        auto sit = window_surfaces_.find(surface_id);
        auto cit = contexts_.find(current_context_id);
        if (sit == window_surfaces_.end() || cit == contexts_.end()) {
            return -1;
        }
        auto& surf = sit->second;
        if (surf.attached_cb != 0u) {
            auto cbit = color_buffers_.find(surf.attached_cb);
            if (cbit == color_buffers_.end() || !color_buffer_has_backing(cbit->second) ||
                (!angle_vulkan_active_ && surf.msaa_samples == 0u && surf.attached_egl_image == nullptr) ||
                ((angle_vulkan_active_ || surf.msaa_samples > 0u) && surf.attached_egl_surface == nullptr) ||
                surf.attached_render_w != cbit->second.width ||
                surf.attached_render_h != cbit->second.height ||
                !ensure_color_buffer_egl_image_locked(cbit->second)) {
                return -1;
            }
            has_attached_cb = true;
            attached_tex = cbit->second.angle_texture;
            attached_vk_img = cbit->second.vk_image;
            attached_src_surface = surf.attached_egl_surface;
            src_render_image = surf.attached_egl_image;
            dst_cb_image = cbit->second.egl_image;
            attached_w = cbit->second.width;
            attached_h = cbit->second.height;
            attached_msaa_samples = surf.msaa_samples;
        } else {
            unattached_msaa_samples = surf.msaa_samples;
            finished_idx = surf.write_idx;
            next_idx = (finished_idx + 1u) % static_cast<uint32_t>(kSwapSlotCount);

            auto& finished_slot = surf.slots[finished_idx];
            auto& next_slot = surf.slots[next_idx];

            frame.srv = finished_slot.ui_srv;
            frame.texture = finished_slot.ui_texture;
            frame.keyed_mutex = finished_slot.ui_mutex;
            frame.width = surf.width;
            frame.height = surf.height;
            frame.y_inverted = true;

            finished_surface = finished_slot.egl_surface;
            finished_slot_vk_img = finished_slot.vk_image;
            finished_slot_vk_mem = finished_slot.vk_memory;
            unattached_vk_img = surf.vk_unattached_image;
            unattached_egl_img = surf.vk_unattached_egl_image;

            finished_angle_mutex = finished_slot.angle_mutex;
            finished_was_acquired = finished_slot.angle_acquired;
            next_surface = next_slot.egl_surface;
            next_angle_mutex = next_slot.angle_mutex;
            next_needs_acquire = !angle_vulkan_active_ && !next_slot.angle_acquired;
            egl_ctx = cit->second.egl_ctx;
        }
    }

    if (has_attached_cb) {
        procs_.glFlush();
        if (angle_vulkan_active_ || src_render_image == nullptr) {
            if (!blit_surface_to_egl_image(
                    attached_src_surface, dst_cb_image, attached_w, attached_h,
                    /*flip_y=*/true, /*is_msaa=*/(attached_msaa_samples > 0u))) {
                return -1;
            }
            if (!angle_vulkan_active_ && angle_context_) {
                angle_context_->Flush();
            }
        } else {
            if (!blit_flip_y_egl_images(src_render_image, dst_cb_image, attached_w, attached_h)) {
                return -1;
            }
            if (angle_context_) {
                angle_context_->Flush();
            }
        }
        {
            std::lock_guard lock(obj_mutex_);
            if (auto sit = window_surfaces_.find(surface_id); sit != window_surfaces_.end()) {
                if (auto cbit = color_buffers_.find(sit->second.attached_cb); cbit != color_buffers_.end()) {
                    cbit->second.vk_copy_last_ok = true;
                }
            }
        }
        if (!post_cb_mode_.load(std::memory_order_acquire)) {
            if (angle_vulkan_active_) {
                return publish_color_buffer_vk(attached_vk_img, dst_cb_image, attached_w, attached_h);
            }
            return publish_color_buffer_texture(attached_tex.Get(), attached_w, attached_h);
        }
        return 0;
    }

    if (egl_ctx == nullptr || next_surface == nullptr) {
        return -1;
    }

    procs_.glFlush();
    if (angle_vulkan_active_) {
        bool slot_layout_init = false;
        {
            std::lock_guard lock(obj_mutex_);
            if (auto sit = window_surfaces_.find(surface_id); sit != window_surfaces_.end()) {
                slot_layout_init = sit->second.slots[finished_idx].vk_layout_initialized;
            }
        }
        if (!blit_surface_to_egl_image(
                finished_surface, unattached_egl_img, frame.width, frame.height,
                /*flip_y=*/false, /*is_msaa=*/(unattached_msaa_samples > 0u)) ||
            !vk_transfer_color_buffer_and_shared(
                unattached_egl_img, unattached_vk_img, finished_slot_vk_img, finished_slot_vk_mem,
                frame.width, frame.height, /*cb_to_shared=*/true, /*use_keyed_mutex=*/true,
                &slot_layout_init)) {
            return -1;
        }
        if (procs_.eglMakeCurrent(display_, next_surface, next_surface, egl_ctx) == kEglFalse) {
            return -1;
        }
        {
            std::lock_guard lock(obj_mutex_);
            auto sit = window_surfaces_.find(surface_id);
            if (sit == window_surfaces_.end()) {
                return -1;
            }
            sit->second.slots[finished_idx].vk_layout_initialized = slot_layout_init;
            sit->second.write_idx = next_idx;
        }
        frame.frame_seq = frame_seq_.fetch_add(1u, std::memory_order_acq_rel) + 1u;
        if (presenter_ != nullptr) {
            presenter_->publish(std::move(frame));
        }
        return 0;
    }
    if (next_needs_acquire && next_angle_mutex) {
        if (next_angle_mutex->AcquireSync(0, 1000) != S_OK) {
            return -1;
        }
    }

    if (procs_.eglMakeCurrent(display_, next_surface, next_surface, egl_ctx) == kEglFalse) {
        if (next_needs_acquire && next_angle_mutex) {
            (void)next_angle_mutex->ReleaseSync(0);
        }
        return -1;
    }
    if (angle_context_) {
        angle_context_->Flush();
    }

    if (finished_was_acquired && finished_angle_mutex) {
        (void)finished_angle_mutex->ReleaseSync(0);
    }

    {
        std::lock_guard lock(obj_mutex_);
        auto sit = window_surfaces_.find(surface_id);
        if (sit == window_surfaces_.end()) {
            return -1;
        }
        sit->second.slots[finished_idx].angle_acquired = false;
        sit->second.slots[next_idx].angle_acquired = true;
        sit->second.write_idx = next_idx;
    }

    frame.frame_seq = frame_seq_.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    if (presenter_ != nullptr) {
        presenter_->publish(std::move(frame));
    }
    return 0;
}

void AngleBackend::rebind_current_locked(
    uint32_t context_id,
    uint32_t draw_surface_id,
    uint32_t read_surface_id) noexcept {
    if (display_ == nullptr || procs_.eglMakeCurrent == nullptr || context_id == 0u) {
        return;
    }
    const bool surfaceless = (draw_surface_id == 0u && read_surface_id == 0u);
    QivEglContext egl_ctx = nullptr;
    QivEglSurface egl_draw = nullptr;
    QivEglSurface egl_read = nullptr;
    {
        std::lock_guard lock(obj_mutex_);
        auto cit = contexts_.find(context_id);
        if (cit == contexts_.end()) {
            return;
        }
        egl_ctx = cit->second.egl_ctx;
        if (!surfaceless) {
            auto dit = window_surfaces_.find(draw_surface_id);
            auto rit = window_surfaces_.find(read_surface_id != 0u ? read_surface_id : draw_surface_id);
            if (dit == window_surfaces_.end() || rit == window_surfaces_.end()) {
                return;
            }
            egl_draw = resolve_surface_egl_locked(dit->second);
            egl_read = resolve_surface_egl_locked(rit->second);
            if (egl_draw == nullptr || egl_read == nullptr) {
                return;
            }
        }
    }
    if (egl_ctx != nullptr) {
        (void)procs_.eglMakeCurrent(display_, egl_draw, egl_read, egl_ctx);
    }
}

void AngleBackend::unbind_current_locked() noexcept {
    if (display_ != nullptr && procs_.eglMakeCurrent != nullptr) {
        (void)procs_.eglMakeCurrent(display_, nullptr, nullptr, nullptr);
    }
}

void AngleBackend::release_thread() noexcept {
    if (display_ != nullptr && procs_.eglMakeCurrent != nullptr) {
        (void)procs_.eglMakeCurrent(display_, nullptr, nullptr, nullptr);
    }
    if (procs_.eglReleaseThread != nullptr) {
        (void)procs_.eglReleaseThread();
    }
}

} // namespace qiv::gfx
