// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Android vendor libEGL_qiv.so: ANativeWindow dequeue/queue + EGL_ANDROID_image_native_buffer
// + EGL_KHR_fence_sync backed by emugen over /dev/qiv_asg.

#include "../gralloc/qiv_gralloc_handle.h"
#include "qiv_asg_client.hpp"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <cutils/native_handle.h>
#include <dlfcn.h>
#include <system/graphics.h>
#include <system/window.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace {

constexpr uintptr_t kDisplayHandle = 0x51495601u;
constexpr uint32_t kDefaultConfigId = 1u;

#ifndef EGL_RECORDABLE_ANDROID
#define EGL_RECORDABLE_ANDROID 0x3142
#endif
#ifndef EGL_FRAMEBUFFER_TARGET_ANDROID
#define EGL_FRAMEBUFFER_TARGET_ANDROID 0x3147
#endif
#ifndef EGL_BUFFER_AGE_EXT
#define EGL_BUFFER_AGE_EXT 0x313D
#endif
#ifndef EGL_SYNC_REUSABLE_KHR
#define EGL_SYNC_REUSABLE_KHR 0x30FA
#endif
#ifndef EGL_SYNC_NATIVE_FENCE_ANDROID
#define EGL_SYNC_NATIVE_FENCE_ANDROID 0x3144
#endif
#ifndef EGL_SYNC_NATIVE_FENCE_FD_ANDROID
#define EGL_SYNC_NATIVE_FENCE_FD_ANDROID 0x3145
#endif
#ifndef EGL_NO_NATIVE_FENCE_FD_ANDROID
#define EGL_NO_NATIVE_FENCE_FD_ANDROID (-1)
#endif

struct QivEglConfigDesc {
    uint32_t id;
    EGLint red;
    EGLint green;
    EGLint blue;
    EGLint alpha;
    EGLint buffer_size;
    EGLint depth;
    EGLint stencil;
    EGLint native_visual_id;
};

// Standard Android EGLConfigs exposed by libEGL_qiv.so.
// Keeps RGBA_8888 D24S8 first (default for SurfaceFlinger / HWUI / Skia / Chromium) while
// also advertising RGBX_8888 (A=0) and RGB_565 so GLSurfaceView ComponentSizeChooser apps
// such as AOSP Gallery2 (setEGLConfigChooser(8, 8, 8, 0, 0, 0)) and legacy ES2 games
// match cleanly instead of failing with IllegalArgumentException: No config chosen.
constexpr QivEglConfigDesc kQivEglConfigs[] = {
    {1u, 8, 8, 8, 8, 32, 24, 8, HAL_PIXEL_FORMAT_RGBA_8888},
    {2u, 8, 8, 8, 8, 32,  0, 0, HAL_PIXEL_FORMAT_RGBA_8888},
    {3u, 8, 8, 8, 0, 24, 24, 8, HAL_PIXEL_FORMAT_RGBX_8888},
    {4u, 8, 8, 8, 0, 24,  0, 0, HAL_PIXEL_FORMAT_RGBX_8888},
    {5u, 5, 6, 5, 0, 16, 24, 8, HAL_PIXEL_FORMAT_RGB_565},
    {6u, 5, 6, 5, 0, 16,  0, 0, HAL_PIXEL_FORMAT_RGB_565},
};

const QivEglConfigDesc& find_config_desc(EGLConfig config) noexcept {
    if (config != nullptr) {
        const uint32_t id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(config));
        for (const auto& cfg : kQivEglConfigs) {
            if (cfg.id == id) {
                return cfg;
            }
        }
    }
    return kQivEglConfigs[0];
}

bool config_matches_attribs(const QivEglConfigDesc& cfg, const EGLint* attrib_list) noexcept {
    if (attrib_list == nullptr) {
        return true;
    }
    for (size_t i = 0u; i < 128u && attrib_list[i] != EGL_NONE; i += 2u) {
        const EGLint attr = attrib_list[i];
        const EGLint val = attrib_list[i + 1u];
        if (val == EGL_DONT_CARE) {
            continue;
        }
        switch (attr) {
            case EGL_CONFIG_ID:
                if (static_cast<EGLint>(cfg.id) != val) { return false; }
                break;
            case EGL_NATIVE_VISUAL_ID:
                if (cfg.native_visual_id != val) { return false; }
                break;
            case EGL_NATIVE_VISUAL_TYPE:
                if (val != 0) { return false; }
                break;
            case EGL_RED_SIZE:
                if (cfg.red < val) { return false; }
                break;
            case EGL_GREEN_SIZE:
                if (cfg.green < val) { return false; }
                break;
            case EGL_BLUE_SIZE:
                if (cfg.blue < val) { return false; }
                break;
            case EGL_ALPHA_SIZE:
                if (cfg.alpha < val) { return false; }
                break;
            case EGL_BUFFER_SIZE:
                if (cfg.buffer_size < val) { return false; }
                break;
            case EGL_DEPTH_SIZE:
                if (cfg.depth < val) { return false; }
                break;
            case EGL_STENCIL_SIZE:
                if (cfg.stencil < val) { return false; }
                break;
            case EGL_SURFACE_TYPE: {
                constexpr EGLint kSupported = EGL_WINDOW_BIT | EGL_PBUFFER_BIT;
                if ((kSupported & val) != val) { return false; }
                break;
            }
            case EGL_RENDERABLE_TYPE:
            case EGL_CONFORMANT: {
                constexpr EGLint kSupported = EGL_OPENGL_ES2_BIT | EGL_OPENGL_ES3_BIT;
                if ((kSupported & val) != val) { return false; }
                break;
            }
            case EGL_COLOR_BUFFER_TYPE:
                if (val != EGL_RGB_BUFFER) { return false; }
                break;
            case EGL_CONFIG_CAVEAT:
            case EGL_TRANSPARENT_TYPE:
                if (val != EGL_NONE) { return false; }
                break;
            case EGL_SAMPLES:
            case EGL_SAMPLE_BUFFERS:
            case EGL_ALPHA_MASK_SIZE:
            case EGL_LUMINANCE_SIZE:
            case EGL_LEVEL:
                if (val > 0) { return false; }
                break;
            case EGL_NATIVE_RENDERABLE:
            case EGL_RECORDABLE_ANDROID:
            case EGL_FRAMEBUFFER_TARGET_ANDROID:
            case EGL_BIND_TO_TEXTURE_RGB:
            case EGL_BIND_TO_TEXTURE_RGBA:
                if (val != EGL_TRUE && val != EGL_FALSE) { return false; }
                break;
            default:
                break;
        }
    }
    return true;
}

thread_local EGLint g_last_egl_error = EGL_SUCCESS;
thread_local EGLContext g_cur_ctx = EGL_NO_CONTEXT;
thread_local EGLSurface g_cur_draw = EGL_NO_SURFACE;
thread_local EGLSurface g_cur_read = EGL_NO_SURFACE;
thread_local EGLenum g_bound_api = EGL_OPENGL_ES_API;

struct AndroidWindowSurface {
    std::mutex mu;
    uint32_t rc_surface = 0u;
    uint32_t bound_cb = 0u;
    uint32_t config_id = kDefaultConfigId;
    uint32_t width = 1280u;
    uint32_t height = 720u;
    ANativeWindow* window = nullptr;
    ANativeWindowBuffer* dequeued_buf = nullptr;
    bool is_pbuffer = false;
    bool api_connected = false;
    bool anw_acquired = false;
};

std::mutex g_surfaces_mu;
std::unordered_map<uint32_t, std::shared_ptr<AndroidWindowSurface>> g_surfaces;

struct EglContextMeta {
    EGLint version = 3;
    bool no_config = false;
    uint32_t share_group_id = 0u;
};
std::mutex g_context_versions_mu;
std::unordered_map<uint32_t, EglContextMeta> g_context_versions;
std::unordered_map<uint32_t, uint32_t> g_share_group_refcounts;
std::mutex g_sync_types_mu;
std::unordered_map<uint64_t, EGLenum> g_sync_types;

using ContextDestroyCb = void (*)(uint32_t);
std::atomic<ContextDestroyCb> g_ctx_destroy_cb{nullptr};
std::atomic<ContextDestroyCb> g_share_group_destroy_cb{nullptr};

void destroy_window_surface_resources(
    qiv::guest_gfx::QivAsgConnection* conn,
    AndroidWindowSurface& ws) noexcept {
    std::lock_guard slock(ws.mu);
    if (ws.window != nullptr && ws.dequeued_buf != nullptr) {
        ws.window->cancelBuffer(ws.window, ws.dequeued_buf, -1);
        ws.dequeued_buf = nullptr;
    }
    if (conn != nullptr && ws.rc_surface != 0u) {
        conn->rc().rcDestroyWindowSurface(&conn->rc(), ws.rc_surface);
        ws.rc_surface = 0u;
    }
    if (conn != nullptr && ws.bound_cb != 0u) {
        conn->rc().rcCloseColorBuffer(&conn->rc(), ws.bound_cb);
        ws.bound_cb = 0u;
    }
    if (ws.window != nullptr && ws.api_connected) {
        (void)native_window_api_disconnect(ws.window, NATIVE_WINDOW_API_EGL);
        ws.api_connected = false;
    }
    if (ws.window != nullptr && ws.anw_acquired) {
        ws.window->common.decRef(&ws.window->common);
        ws.anw_acquired = false;
        ws.window = nullptr;
    }
}

std::mutex g_gles_dso_mu;
void* g_gles_dso = nullptr;

void* get_gles_vendor_dso() {
    std::lock_guard lock(g_gles_dso_mu);
    if (g_gles_dso != nullptr) {
        return g_gles_dso;
    }
    g_gles_dso = dlopen("libGLESv2_qiv.so", RTLD_LAZY | RTLD_LOCAL);
    if (g_gles_dso == nullptr) {
        g_gles_dso = dlopen("/vendor/lib64/egl/libGLESv2_qiv.so", RTLD_LAZY | RTLD_LOCAL);
    }
    return g_gles_dso;
}

uint32_t handle_from_ptr(void* p) noexcept {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p));
}

void* ptr_from_handle(uint32_t h) noexcept {
    return reinterpret_cast<void*>(static_cast<uintptr_t>(h));
}

bool unpack_gralloc_from_anwb(const ANativeWindowBuffer* buf, QivGrallocHandle& out) noexcept {
    if (buf == nullptr || buf->handle == nullptr) {
        return false;
    }
    const native_handle_t* raw = buf->handle;
    if (raw->numInts != QIV_GRALLOC_HANDLE_NUM_INTS ||
        (raw->numFds != 0 && raw->numFds != 1)) {
        return false;
    }
    std::memset(&out, 0, sizeof(out));
    out.version = raw->version;
    out.num_fds = raw->numFds;
    out.num_ints = raw->numInts;
    out.shadow_fd = (raw->numFds == 1) ? raw->data[0] : -1;
    std::memcpy(&out.magic, &raw->data[raw->numFds], static_cast<size_t>(raw->numInts) * sizeof(uint32_t));
    return qiv_gralloc_handle_is_valid(&out);
}

bool dequeue_and_attach(qiv::guest_gfx::QivAsgConnection* conn, AndroidWindowSurface& ws) {
    if (conn == nullptr || ws.window == nullptr) {
        return false;
    }
    int fence_fd = -1;
    ANativeWindowBuffer* buf = nullptr;
    if (ws.window->dequeueBuffer(ws.window, &buf, &fence_fd) != 0 || buf == nullptr) {
        return false;
    }
    if (fence_fd >= 0) {
        close(fence_fd);
    }
    QivGrallocHandle qh{};
    if (!unpack_gralloc_from_anwb(buf, qh) ||
        conn->rc().rcOpenColorBufferQiv(&conn->rc(), qh.host_handle, qh.cb_token, QIV_GRALLOC_TOKEN_BYTES) != 0) {
        ws.window->cancelBuffer(ws.window, buf, -1);
        return false;
    }
    const uint32_t host_cb = qh.host_handle;
    if (conn->rc().rcSetWindowColorBuffer(&conn->rc(), ws.rc_surface, host_cb) != 0) {
        conn->rc().rcCloseColorBuffer(&conn->rc(), host_cb);
        ws.window->cancelBuffer(ws.window, buf, -1);
        return false;
    }
    if (ws.bound_cb != 0u) {
        conn->rc().rcCloseColorBuffer(&conn->rc(), ws.bound_cb);
    }
    ws.bound_cb = host_cb;
    ws.dequeued_buf = buf;
    ws.width = static_cast<uint32_t>(buf->width);
    ws.height = static_cast<uint32_t>(buf->height);
    return true;
}

} // namespace

extern "C" {

#define QIV_EGL_API __attribute__((visibility("default")))

QIV_EGL_API uint32_t qiv_egl_current_context_id(void) {
    return (g_cur_ctx != EGL_NO_CONTEXT) ? handle_from_ptr(g_cur_ctx) : 0u;
}

QIV_EGL_API uint32_t qiv_egl_current_share_group_id(void) {
    const uint32_t ctx_id = (g_cur_ctx != EGL_NO_CONTEXT) ? handle_from_ptr(g_cur_ctx) : 0u;
    if (ctx_id == 0u) {
        return 0u;
    }
    std::lock_guard clock(g_context_versions_mu);
    auto it = g_context_versions.find(ctx_id);
    return (it != g_context_versions.end() && it->second.share_group_id != 0u)
               ? it->second.share_group_id
               : ctx_id;
}

QIV_EGL_API void qiv_egl_register_context_destroy_callback(void (*cb)(uint32_t)) {
    g_ctx_destroy_cb.store(cb, std::memory_order_release);
}

QIV_EGL_API void qiv_egl_register_share_group_destroy_callback(void (*cb)(uint32_t)) {
    g_share_group_destroy_cb.store(cb, std::memory_order_release);
}

QIV_EGL_API EGLint eglGetError(void) {
    const EGLint e = g_last_egl_error;
    g_last_egl_error = EGL_SUCCESS;
    return e;
}

QIV_EGL_API EGLDisplay eglGetDisplay(EGLNativeDisplayType) {
    g_last_egl_error = EGL_SUCCESS;
    return reinterpret_cast<EGLDisplay>(kDisplayHandle);
}

QIV_EGL_API EGLDisplay eglGetPlatformDisplay(EGLenum, void*, const EGLAttrib*) {
    g_last_egl_error = EGL_SUCCESS;
    return reinterpret_cast<EGLDisplay>(kDisplayHandle);
}

QIV_EGL_API EGLDisplay eglGetPlatformDisplayEXT(EGLenum, void*, const EGLint*) {
    g_last_egl_error = EGL_SUCCESS;
    return reinterpret_cast<EGLDisplay>(kDisplayHandle);
}

QIV_EGL_API EGLBoolean eglInitialize(EGLDisplay dpy, EGLint* major, EGLint* minor) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle)) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    auto* conn = qiv_asg_thread_connection();
    if (!conn) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    int32_t maj = 1;
    int32_t min = 5;
    if (conn->egl().eglQivInitialize(&conn->egl(), &maj, &min) == 0) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    if (major) { *major = maj; }
    if (minor) { *minor = min; }
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

QIV_EGL_API EGLBoolean eglTerminate(EGLDisplay dpy) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle)) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    auto* conn = qiv_asg_thread_connection();
    std::vector<std::shared_ptr<AndroidWindowSurface>> to_destroy;
    {
        std::lock_guard lock(g_surfaces_mu);
        to_destroy.reserve(g_surfaces.size());
        for (auto& [id, ws] : g_surfaces) {
            to_destroy.push_back(std::move(ws));
        }
        g_surfaces.clear();
    }
    for (auto& ws : to_destroy) {
        if (ws) {
            destroy_window_surface_resources(conn, *ws);
        }
    }
    if (conn != nullptr) {
        (void)conn->egl().eglQivTerminate(&conn->egl());
    }
    g_cur_ctx = EGL_NO_CONTEXT;
    g_cur_draw = EGL_NO_SURFACE;
    g_cur_read = EGL_NO_SURFACE;
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

QIV_EGL_API const char* eglQueryString(EGLDisplay dpy, EGLint name) {
    if (dpy == EGL_NO_DISPLAY) {
        if (name == EGL_EXTENSIONS) {
            g_last_egl_error = EGL_SUCCESS;
            return "EGL_KHR_client_get_all_proc_addresses EGL_KHR_platform_android EGL_EXT_platform_base";
        }
        g_last_egl_error = EGL_BAD_DISPLAY;
        return nullptr;
    }
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle)) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return nullptr;
    }
    switch (name) {
        case EGL_VENDOR:
            g_last_egl_error = EGL_SUCCESS;
            return "QivPlayer";
        case EGL_VERSION:
            g_last_egl_error = EGL_SUCCESS;
            return "1.5 QivPlayer";
        case EGL_CLIENT_APIS:
            g_last_egl_error = EGL_SUCCESS;
            return "OpenGL_ES";
        case EGL_EXTENSIONS:
            g_last_egl_error = EGL_SUCCESS;
            return "EGL_KHR_image_base "
                   "EGL_KHR_gl_texture_2D_image "
                   "EGL_ANDROID_image_native_buffer "
                   "EGL_KHR_fence_sync "
                   "EGL_KHR_wait_sync "
                   "EGL_KHR_create_context "
                   "EGL_KHR_no_config_context "
                   "EGL_KHR_surfaceless_context "
                   "EGL_EXT_buffer_age "
                   "EGL_ANDROID_recordable "
                   "EGL_ANDROID_framebuffer_target "
                   "EGL_ANDROID_presentation_time "
                   "EGL_KHR_swap_buffers_with_damage";
        default:
            g_last_egl_error = EGL_BAD_PARAMETER;
            return nullptr;
    }
}

QIV_EGL_API EGLBoolean eglBindAPI(EGLenum api) {
    if (api != EGL_OPENGL_ES_API) {
        g_last_egl_error = EGL_BAD_PARAMETER;
        return EGL_FALSE;
    }
    g_bound_api = api;
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

QIV_EGL_API EGLenum eglQueryAPI(void) {
    return g_bound_api;
}

QIV_EGL_API EGLBoolean eglChooseConfig(
    EGLDisplay dpy,
    const EGLint* attrib_list,
    EGLConfig* configs,
    EGLint config_size,
    EGLint* num_config) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle) || num_config == nullptr) {
        g_last_egl_error = EGL_BAD_PARAMETER;
        return EGL_FALSE;
    }
    auto* conn = qiv_asg_thread_connection();
    if (!conn) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    // Probe host once so we never advertise configs if host EGL display is not initialized.
    uint32_t host_cfg = 0u;
    if (conn->egl().eglQivChooseConfig(&conn->egl(), nullptr, 0u, &host_cfg, 1u) <= 0) {
        *num_config = 0;
        g_last_egl_error = EGL_NOT_INITIALIZED;
        return EGL_FALSE;
    }
    EGLint matched = 0;
    for (const auto& cfg : kQivEglConfigs) {
        if (!config_matches_attribs(cfg, attrib_list)) {
            continue;
        }
        if (configs != nullptr) {
            if (matched < config_size) {
                configs[matched] = ptr_from_handle(cfg.id);
                ++matched;
            }
        } else {
            ++matched;
        }
    }
    *num_config = matched;
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

QIV_EGL_API EGLBoolean eglGetConfigs(EGLDisplay dpy, EGLConfig* configs, EGLint config_size, EGLint* num_config) {
    return eglChooseConfig(dpy, nullptr, configs, config_size, num_config);
}

QIV_EGL_API EGLBoolean eglGetConfigAttrib(EGLDisplay dpy, EGLConfig config, EGLint attribute, EGLint* value) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle) || value == nullptr) {
        g_last_egl_error = EGL_BAD_PARAMETER;
        return EGL_FALSE;
    }
    const QivEglConfigDesc& cfg = find_config_desc(config);
    // Handle Android-specific and standard ES 3.0 window/pbuffer attributes directly so
    // SurfaceFlinger / SkiaGLRenderEngine / HWUI / GLSurfaceView see accurate per-config values.
    switch (attribute) {
        case EGL_CONFIG_ID:
            *value = static_cast<EGLint>(cfg.id);
            g_last_egl_error = EGL_SUCCESS;
            return EGL_TRUE;
        case EGL_NATIVE_VISUAL_ID:
            *value = cfg.native_visual_id;
            g_last_egl_error = EGL_SUCCESS;
            return EGL_TRUE;
        case EGL_NATIVE_VISUAL_TYPE:
            *value = 0;
            g_last_egl_error = EGL_SUCCESS;
            return EGL_TRUE;
        case EGL_NATIVE_RENDERABLE:
        case EGL_RECORDABLE_ANDROID:
        case EGL_FRAMEBUFFER_TARGET_ANDROID:
        case EGL_BIND_TO_TEXTURE_RGB:
        case EGL_BIND_TO_TEXTURE_RGBA:
            *value = EGL_TRUE;
            g_last_egl_error = EGL_SUCCESS;
            return EGL_TRUE;
        case EGL_SURFACE_TYPE:
            *value = EGL_WINDOW_BIT | EGL_PBUFFER_BIT;
            g_last_egl_error = EGL_SUCCESS;
            return EGL_TRUE;
        case EGL_RENDERABLE_TYPE:
        case EGL_CONFORMANT:
            *value = EGL_OPENGL_ES2_BIT | EGL_OPENGL_ES3_BIT;
            g_last_egl_error = EGL_SUCCESS;
            return EGL_TRUE;
        case EGL_CONFIG_CAVEAT:
            *value = EGL_NONE;
            g_last_egl_error = EGL_SUCCESS;
            return EGL_TRUE;
        case EGL_COLOR_BUFFER_TYPE:
            *value = EGL_RGB_BUFFER;
            g_last_egl_error = EGL_SUCCESS;
            return EGL_TRUE;
        case EGL_RED_SIZE:
            *value = cfg.red;
            g_last_egl_error = EGL_SUCCESS;
            return EGL_TRUE;
        case EGL_GREEN_SIZE:
            *value = cfg.green;
            g_last_egl_error = EGL_SUCCESS;
            return EGL_TRUE;
        case EGL_BLUE_SIZE:
            *value = cfg.blue;
            g_last_egl_error = EGL_SUCCESS;
            return EGL_TRUE;
        case EGL_ALPHA_SIZE:
            *value = cfg.alpha;
            g_last_egl_error = EGL_SUCCESS;
            return EGL_TRUE;
        case EGL_BUFFER_SIZE:
            *value = cfg.buffer_size;
            g_last_egl_error = EGL_SUCCESS;
            return EGL_TRUE;
        case EGL_DEPTH_SIZE:
            *value = cfg.depth;
            g_last_egl_error = EGL_SUCCESS;
            return EGL_TRUE;
        case EGL_STENCIL_SIZE:
            *value = cfg.stencil;
            g_last_egl_error = EGL_SUCCESS;
            return EGL_TRUE;
        case EGL_ALPHA_MASK_SIZE:
        case EGL_LUMINANCE_SIZE:
        case EGL_LEVEL:
        case EGL_SAMPLES:
        case EGL_SAMPLE_BUFFERS:
        case EGL_TRANSPARENT_RED_VALUE:
        case EGL_TRANSPARENT_GREEN_VALUE:
        case EGL_TRANSPARENT_BLUE_VALUE:
            *value = 0;
            g_last_egl_error = EGL_SUCCESS;
            return EGL_TRUE;
        case EGL_TRANSPARENT_TYPE:
            *value = EGL_NONE;
            g_last_egl_error = EGL_SUCCESS;
            return EGL_TRUE;
        case EGL_MIN_SWAP_INTERVAL:
            *value = 0;
            g_last_egl_error = EGL_SUCCESS;
            return EGL_TRUE;
        case EGL_MAX_SWAP_INTERVAL:
            *value = 1;
            g_last_egl_error = EGL_SUCCESS;
            return EGL_TRUE;
        case EGL_MAX_PBUFFER_WIDTH:
        case EGL_MAX_PBUFFER_HEIGHT:
            *value = 8192;
            g_last_egl_error = EGL_SUCCESS;
            return EGL_TRUE;
        case EGL_MAX_PBUFFER_PIXELS:
            *value = 8192 * 8192;
            g_last_egl_error = EGL_SUCCESS;
            return EGL_TRUE;
        default:
            break;
    }

    auto* conn = qiv_asg_thread_connection();
    if (!conn) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    int32_t val = 0;
    if (conn->egl().eglQivGetConfigAttrib(&conn->egl(), kDefaultConfigId, attribute, &val) == 0) {
        g_last_egl_error = EGL_BAD_ATTRIBUTE;
        return EGL_FALSE;
    }
    *value = val;
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

QIV_EGL_API EGLSurface eglCreateWindowSurface(
    EGLDisplay dpy,
    EGLConfig config,
    EGLNativeWindowType win,
    const EGLint*) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle) || win == nullptr) {
        g_last_egl_error = EGL_BAD_NATIVE_WINDOW;
        return EGL_NO_SURFACE;
    }
    auto* conn = qiv_asg_thread_connection();
    if (!conn) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_NO_SURFACE;
    }
    auto* anw = reinterpret_cast<ANativeWindow*>(win);
    anw->common.incRef(&anw->common);
    bool connected = false;
    if (native_window_api_connect(anw, NATIVE_WINDOW_API_EGL) == 0) {
        connected = true;
    }
    (void)native_window_set_usage(
        anw,
        static_cast<uint64_t>(QIV_GRALLOC_USAGE_GPU_RENDER_TARGET | QIV_GRALLOC_USAGE_GPU_TEXTURE));
    const QivEglConfigDesc& cfg = find_config_desc(config);
    int fmt = 0;
    if (anw->query(anw, NATIVE_WINDOW_FORMAT, &fmt) != 0 || fmt == 0) {
        (void)native_window_set_buffers_format(anw, cfg.native_visual_id);
    }

    int w = 1280;
    int h = 720;
    (void)anw->query(anw, NATIVE_WINDOW_WIDTH, &w);
    (void)anw->query(anw, NATIVE_WINDOW_HEIGHT, &h);
    if (w <= 0) { w = 1280; }
    if (h <= 0) { h = 720; }

    const uint32_t surf = conn->rc().rcCreateWindowSurface(
        &conn->rc(), kDefaultConfigId, static_cast<uint32_t>(w), static_cast<uint32_t>(h));
    if (surf == 0u) {
        if (connected) {
            (void)native_window_api_disconnect(anw, NATIVE_WINDOW_API_EGL);
        }
        anw->common.decRef(&anw->common);
        g_last_egl_error = EGL_BAD_SURFACE;
        return EGL_NO_SURFACE;
    }

    auto ws = std::make_shared<AndroidWindowSurface>();
    ws->rc_surface = surf;
    ws->config_id = cfg.id;
    ws->width = static_cast<uint32_t>(w);
    ws->height = static_cast<uint32_t>(h);
    ws->window = anw;
    ws->api_connected = connected;
    ws->anw_acquired = true;
    if (!dequeue_and_attach(conn, *ws)) {
        destroy_window_surface_resources(conn, *ws);
        g_last_egl_error = EGL_BAD_SURFACE;
        return EGL_NO_SURFACE;
    }
    {
        std::lock_guard lock(g_surfaces_mu);
        g_surfaces.emplace(surf, std::move(ws));
    }
    g_last_egl_error = EGL_SUCCESS;
    return ptr_from_handle(surf);
}

QIV_EGL_API EGLSurface eglCreatePlatformWindowSurface(
    EGLDisplay dpy,
    EGLConfig config,
    void* native_window,
    const EGLAttrib*) {
    return eglCreateWindowSurface(dpy, config, reinterpret_cast<EGLNativeWindowType>(native_window), nullptr);
}

QIV_EGL_API EGLSurface eglCreatePlatformWindowSurfaceEXT(
    EGLDisplay dpy,
    EGLConfig config,
    void* native_window,
    const EGLint* attrib_list) {
    return eglCreateWindowSurface(dpy, config, reinterpret_cast<EGLNativeWindowType>(native_window), attrib_list);
}

QIV_EGL_API EGLSurface eglCreatePixmapSurface(EGLDisplay, EGLConfig, EGLNativePixmapType, const EGLint*) {
    g_last_egl_error = EGL_BAD_MATCH;
    return EGL_NO_SURFACE;
}

QIV_EGL_API EGLSurface eglCreatePlatformPixmapSurface(EGLDisplay, EGLConfig, void*, const EGLAttrib*) {
    g_last_egl_error = EGL_BAD_MATCH;
    return EGL_NO_SURFACE;
}

QIV_EGL_API EGLSurface eglCreatePlatformPixmapSurfaceEXT(EGLDisplay, EGLConfig, void*, const EGLint*) {
    g_last_egl_error = EGL_BAD_MATCH;
    return EGL_NO_SURFACE;
}

QIV_EGL_API EGLSurface eglCreatePbufferSurface(EGLDisplay dpy, EGLConfig config, const EGLint* attrib_list) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle)) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_NO_SURFACE;
    }
    auto* conn = qiv_asg_thread_connection();
    if (!conn) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_NO_SURFACE;
    }
    uint32_t w = 1u;
    uint32_t h = 1u;
    if (attrib_list != nullptr) {
        for (size_t i = 0; attrib_list[i] != EGL_NONE; i += 2u) {
            if (attrib_list[i] == EGL_WIDTH && attrib_list[i + 1] > 0) { w = static_cast<uint32_t>(attrib_list[i + 1]); }
            if (attrib_list[i] == EGL_HEIGHT && attrib_list[i + 1] > 0) { h = static_cast<uint32_t>(attrib_list[i + 1]); }
        }
    }
    const QivEglConfigDesc& cfg = find_config_desc(config);
    const uint32_t cb = conn->rc().rcCreateColorBuffer(&conn->rc(), w, h, 0x1908u);
    const uint32_t surf = conn->rc().rcCreateWindowSurface(&conn->rc(), kDefaultConfigId, w, h);
    if (cb == 0u || surf == 0u || conn->rc().rcSetWindowColorBuffer(&conn->rc(), surf, cb) != 0) {
        if (surf != 0u) { conn->rc().rcDestroyWindowSurface(&conn->rc(), surf); }
        if (cb != 0u) { conn->rc().rcDestroyColorBuffer(&conn->rc(), cb); }
        g_last_egl_error = EGL_BAD_SURFACE;
        return EGL_NO_SURFACE;
    }
    auto ws = std::make_shared<AndroidWindowSurface>();
    ws->rc_surface = surf;
    ws->bound_cb = cb;
    ws->config_id = cfg.id;
    ws->width = w;
    ws->height = h;
    ws->is_pbuffer = true;
    {
        std::lock_guard lock(g_surfaces_mu);
        g_surfaces.emplace(surf, std::move(ws));
    }
    g_last_egl_error = EGL_SUCCESS;
    return ptr_from_handle(surf);
}

QIV_EGL_API EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface surface) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle) || surface == EGL_NO_SURFACE) {
        g_last_egl_error = EGL_BAD_SURFACE;
        return EGL_FALSE;
    }
    auto* conn = qiv_asg_thread_connection();
    if (!conn) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    const uint32_t surf = handle_from_ptr(surface);
    std::shared_ptr<AndroidWindowSurface> ws;
    {
        std::lock_guard lock(g_surfaces_mu);
        auto it = g_surfaces.find(surf);
        if (it != g_surfaces.end()) {
            ws = std::move(it->second);
            g_surfaces.erase(it);
        }
    }
    if (ws) {
        destroy_window_surface_resources(conn, *ws);
    } else {
        conn->rc().rcDestroyWindowSurface(&conn->rc(), surf);
    }
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

QIV_EGL_API EGLBoolean eglQuerySurface(EGLDisplay dpy, EGLSurface surface, EGLint attribute, EGLint* value) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle) || surface == EGL_NO_SURFACE || value == nullptr) {
        g_last_egl_error = EGL_BAD_PARAMETER;
        return EGL_FALSE;
    }
    const uint32_t surf = handle_from_ptr(surface);
    std::shared_ptr<AndroidWindowSurface> ws;
    {
        std::lock_guard lock(g_surfaces_mu);
        auto it = g_surfaces.find(surf);
        if (it == g_surfaces.end() || !it->second) {
            g_last_egl_error = EGL_BAD_SURFACE;
            return EGL_FALSE;
        }
        ws = it->second;
    }
    uint32_t w = 1280u;
    uint32_t h = 720u;
    uint32_t cfg_id = kDefaultConfigId;
    {
        std::lock_guard slock(ws->mu);
        w = ws->width;
        h = ws->height;
        cfg_id = ws->config_id;
    }
    switch (attribute) {
        case EGL_WIDTH: *value = static_cast<EGLint>(w); break;
        case EGL_HEIGHT: *value = static_cast<EGLint>(h); break;
        case EGL_CONFIG_ID: *value = static_cast<EGLint>(cfg_id); break;
        case EGL_RENDER_BUFFER: *value = EGL_BACK_BUFFER; break;
        case EGL_SWAP_BEHAVIOR: *value = EGL_BUFFER_DESTROYED; break;
        case EGL_LARGEST_PBUFFER: *value = EGL_FALSE; break;
        case EGL_TEXTURE_FORMAT:
        case EGL_TEXTURE_TARGET: *value = EGL_NO_TEXTURE; break;
        case EGL_MIPMAP_TEXTURE: *value = EGL_FALSE; break;
        case EGL_MIPMAP_LEVEL: *value = 0; break;
        case EGL_HORIZONTAL_RESOLUTION:
        case EGL_VERTICAL_RESOLUTION:
        case EGL_PIXEL_ASPECT_RATIO: *value = EGL_UNKNOWN; break;
        case EGL_GL_COLORSPACE: *value = EGL_GL_COLORSPACE_LINEAR; break;
        case EGL_BUFFER_AGE_EXT: *value = 0; break;
        default:
            *value = 0;
            break;
    }
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

QIV_EGL_API EGLBoolean eglSurfaceAttrib(EGLDisplay dpy, EGLSurface surface, EGLint, EGLint) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle) || surface == EGL_NO_SURFACE) {
        g_last_egl_error = EGL_BAD_SURFACE;
        return EGL_FALSE;
    }
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

QIV_EGL_API EGLContext eglCreateContext(
    EGLDisplay dpy,
    EGLConfig config,
    EGLContext share_context,
    const EGLint* attrib_list) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle)) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_NO_CONTEXT;
    }
    auto* conn = qiv_asg_thread_connection();
    if (!conn) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_NO_CONTEXT;
    }
    uint32_t gl_ver = 3u;
    if (attrib_list != nullptr) {
        for (size_t i = 0; attrib_list[i] != EGL_NONE; i += 2u) {
            if (attrib_list[i] == EGL_CONTEXT_CLIENT_VERSION && attrib_list[i + 1] > 0) {
                gl_ver = static_cast<uint32_t>(attrib_list[i + 1]);
            }
        }
    }
    const bool is_no_config = (config == nullptr);
    const uint32_t ctx = conn->rc().rcCreateContext(
        &conn->rc(), kDefaultConfigId, handle_from_ptr(share_context), gl_ver);
    if (ctx == 0u) {
        g_last_egl_error = EGL_BAD_CONTEXT;
        return EGL_NO_CONTEXT;
    }
    {
        std::lock_guard clock(g_context_versions_mu);
        uint32_t sg_id = ctx;
        const uint32_t share_id = handle_from_ptr(share_context);
        if (share_id != 0u) {
            if (auto sit = g_context_versions.find(share_id);
                sit != g_context_versions.end() && sit->second.share_group_id != 0u) {
                sg_id = sit->second.share_group_id;
            }
        }
        g_context_versions[ctx] = EglContextMeta{static_cast<EGLint>((gl_ver >= 3u) ? 3 : 2), is_no_config, sg_id};
        g_share_group_refcounts[sg_id] += 1u;
    }
    g_last_egl_error = EGL_SUCCESS;
    return ptr_from_handle(ctx);
}

QIV_EGL_API EGLBoolean eglDestroyContext(EGLDisplay dpy, EGLContext ctx) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle) || ctx == EGL_NO_CONTEXT) {
        g_last_egl_error = EGL_BAD_CONTEXT;
        return EGL_FALSE;
    }
    const uint32_t ctx_id = handle_from_ptr(ctx);
    auto* conn = qiv_asg_thread_connection();
    if (g_cur_ctx == ctx) {
        if (conn != nullptr) {
            (void)conn->rc().rcMakeCurrent(&conn->rc(), 0u, 0u, 0u);
        }
        g_cur_ctx = EGL_NO_CONTEXT;
        g_cur_draw = EGL_NO_SURFACE;
        g_cur_read = EGL_NO_SURFACE;
    }
    uint32_t dead_share_group = 0u;
    {
        std::lock_guard clock(g_context_versions_mu);
        if (auto it = g_context_versions.find(ctx_id); it != g_context_versions.end()) {
            const uint32_t sg_id = it->second.share_group_id;
            g_context_versions.erase(it);
            if (sg_id != 0u) {
                if (auto rcit = g_share_group_refcounts.find(sg_id); rcit != g_share_group_refcounts.end()) {
                    if (rcit->second <= 1u) {
                        g_share_group_refcounts.erase(rcit);
                        dead_share_group = sg_id;
                    } else {
                        --rcit->second;
                    }
                }
            }
        }
    }
    if (auto cb = g_ctx_destroy_cb.load(std::memory_order_acquire); cb != nullptr) {
        cb(ctx_id);
    }
    if (dead_share_group != 0u) {
        if (auto scb = g_share_group_destroy_cb.load(std::memory_order_acquire); scb != nullptr) {
            scb(dead_share_group);
        }
    }
    if (conn != nullptr) {
        conn->rc().rcDestroyContext(&conn->rc(), ctx_id);
    }
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

QIV_EGL_API EGLBoolean eglQueryContext(EGLDisplay dpy, EGLContext ctx, EGLint attribute, EGLint* value) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle) || ctx == EGL_NO_CONTEXT || value == nullptr) {
        g_last_egl_error = EGL_BAD_PARAMETER;
        return EGL_FALSE;
    }
    switch (attribute) {
        case EGL_CONFIG_ID: {
            bool no_cfg = false;
            {
                std::lock_guard clock(g_context_versions_mu);
                auto it = g_context_versions.find(handle_from_ptr(ctx));
                if (it != g_context_versions.end()) {
                    no_cfg = it->second.no_config;
                }
            }
            *value = no_cfg ? 0 : static_cast<EGLint>(kDefaultConfigId);
            break;
        }
        case EGL_CONTEXT_CLIENT_TYPE: *value = EGL_OPENGL_ES_API; break;
        case EGL_CONTEXT_CLIENT_VERSION: {
            EGLint ver = 3;
            {
                std::lock_guard clock(g_context_versions_mu);
                auto it = g_context_versions.find(handle_from_ptr(ctx));
                if (it != g_context_versions.end()) {
                    ver = it->second.version;
                }
            }
            *value = ver;
            break;
        }
        case EGL_RENDER_BUFFER: *value = EGL_BACK_BUFFER; break;
        default:
            g_last_egl_error = EGL_BAD_ATTRIBUTE;
            return EGL_FALSE;
    }
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

QIV_EGL_API EGLBoolean eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle)) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    auto* conn = qiv_asg_thread_connection();
    if (!conn) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    if (conn->rc().rcMakeCurrent(
            &conn->rc(), handle_from_ptr(ctx), handle_from_ptr(draw), handle_from_ptr(read)) != 0) {
        g_last_egl_error = EGL_BAD_ACCESS;
        return EGL_FALSE;
    }
    g_cur_ctx = ctx;
    g_cur_draw = draw;
    g_cur_read = read;
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

QIV_EGL_API EGLContext eglGetCurrentContext(void) { return g_cur_ctx; }
QIV_EGL_API EGLDisplay eglGetCurrentDisplay(void) {
    return (g_cur_ctx != EGL_NO_CONTEXT) ? reinterpret_cast<EGLDisplay>(kDisplayHandle) : EGL_NO_DISPLAY;
}
QIV_EGL_API EGLSurface eglGetCurrentSurface(EGLint readdraw) {
    if (readdraw == EGL_DRAW) { return g_cur_draw; }
    if (readdraw == EGL_READ) { return g_cur_read; }
    g_last_egl_error = EGL_BAD_PARAMETER;
    return EGL_NO_SURFACE;
}

QIV_EGL_API EGLBoolean eglWaitGL(void) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glFinish(enc);
    }
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

QIV_EGL_API EGLBoolean eglWaitClient(void) {
    return eglWaitGL();
}

QIV_EGL_API EGLBoolean eglWaitNative(EGLint) {
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

QIV_EGL_API EGLBoolean eglSwapInterval(EGLDisplay dpy, EGLint) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle)) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

QIV_EGL_API EGLBoolean eglReleaseThread(void) {
    if (g_cur_ctx != EGL_NO_CONTEXT) {
        (void)eglMakeCurrent(
            reinterpret_cast<EGLDisplay>(kDisplayHandle),
            EGL_NO_SURFACE,
            EGL_NO_SURFACE,
            EGL_NO_CONTEXT);
    }
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

QIV_EGL_API EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle)) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    auto* conn = qiv_asg_thread_connection();
    if (!conn) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    const uint32_t surf = handle_from_ptr(surface);
    if (conn->host_aborted() || conn->rc().rcFlushWindowColorBuffer(&conn->rc(), surf) != 0 ||
        conn->host_aborted()) {
        g_last_egl_error = conn->host_aborted() ? EGL_CONTEXT_LOST : EGL_BAD_SURFACE;
        return EGL_FALSE;
    }
    std::shared_ptr<AndroidWindowSurface> ws;
    {
        std::lock_guard lock(g_surfaces_mu);
        auto it = g_surfaces.find(surf);
        if (it != g_surfaces.end()) {
            ws = it->second;
        }
    }
    if (ws) {
        std::lock_guard slock(ws->mu);
        if (ws->window != nullptr && ws->dequeued_buf != nullptr) {
            ANativeWindowBuffer* finished = ws->dequeued_buf;
            ws->dequeued_buf = nullptr;
            ws->window->queueBuffer(ws->window, finished, -1);
            if (!dequeue_and_attach(conn, *ws)) {
                if (ws->bound_cb != 0u) {
                    conn->rc().rcCloseColorBuffer(&conn->rc(), ws->bound_cb);
                    ws->bound_cb = 0u;
                }
                g_last_egl_error = EGL_BAD_SURFACE;
                return EGL_FALSE;
            }
        }
    }
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

QIV_EGL_API EGLBoolean eglSwapBuffersWithDamageKHR(
    EGLDisplay dpy, EGLSurface surface, const EGLint*, EGLint) {
    return eglSwapBuffers(dpy, surface);
}

QIV_EGL_API EGLBoolean eglSetDamageRegionKHR(EGLDisplay, EGLSurface, EGLint*, EGLint) {
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

QIV_EGL_API EGLBoolean eglPresentationTimeANDROID(EGLDisplay, EGLSurface, EGLnsecsANDROID) {
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

QIV_EGL_API EGLImageKHR eglCreateImageKHR(
    EGLDisplay dpy,
    EGLContext ctx,
    EGLenum target,
    EGLClientBuffer buffer,
    const EGLint* attrib_list) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle) || buffer == nullptr) {
        g_last_egl_error = EGL_BAD_PARAMETER;
        return EGL_NO_IMAGE_KHR;
    }
    auto* conn = qiv_asg_thread_connection();
    if (!conn) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_NO_IMAGE_KHR;
    }
    if (target == EGL_GL_TEXTURE_2D_KHR) {
        const uint32_t ctx_id =
            (ctx != EGL_NO_CONTEXT) ? handle_from_ptr(ctx) : handle_from_ptr(g_cur_ctx);
        const uint32_t tex_id = handle_from_ptr(buffer);
        if (ctx_id == 0u || tex_id == 0u) {
            g_last_egl_error = EGL_BAD_PARAMETER;
            return EGL_NO_IMAGE_KHR;
        }
        int32_t level = 0;
        if (attrib_list != nullptr) {
            for (size_t i = 0; attrib_list[i] != EGL_NONE; i += 2u) {
                if (attrib_list[i] == EGL_GL_TEXTURE_LEVEL_KHR) {
                    level = static_cast<int32_t>(attrib_list[i + 1]);
                }
            }
        }
        const uint32_t img = conn->egl().eglQivCreateImageFromTexture2D(&conn->egl(), ctx_id, tex_id, level);
        if (img == 0u) {
            g_last_egl_error = EGL_BAD_ALLOC;
            return EGL_NO_IMAGE_KHR;
        }
        g_last_egl_error = EGL_SUCCESS;
        return ptr_from_handle(img);
    }
    if (target != EGL_NATIVE_BUFFER_ANDROID) {
        g_last_egl_error = EGL_BAD_PARAMETER;
        return EGL_NO_IMAGE_KHR;
    }
    const auto* anwb = reinterpret_cast<const ANativeWindowBuffer*>(buffer);
    QivGrallocHandle qh{};
    if (!unpack_gralloc_from_anwb(anwb, qh) ||
        conn->rc().rcOpenColorBufferQiv(&conn->rc(), qh.host_handle, qh.cb_token, QIV_GRALLOC_TOKEN_BYTES) != 0) {
        g_last_egl_error = EGL_BAD_PARAMETER;
        return EGL_NO_IMAGE_KHR;
    }
    const uint32_t host_cb = qh.host_handle;
    const uint32_t img = conn->egl().eglQivCreateImageFromColorBuffer(&conn->egl(), host_cb);
    conn->rc().rcCloseColorBuffer(&conn->rc(), host_cb);
    if (img == 0u) {
        g_last_egl_error = EGL_BAD_ALLOC;
        return EGL_NO_IMAGE_KHR;
    }
    g_last_egl_error = EGL_SUCCESS;
    return ptr_from_handle(img);
}

QIV_EGL_API EGLImage eglCreateImage(
    EGLDisplay dpy, EGLContext ctx, EGLenum target, EGLClientBuffer buffer, const EGLAttrib* attrib_list) {
    if (attrib_list == nullptr) {
        return eglCreateImageKHR(dpy, ctx, target, buffer, nullptr);
    }
    EGLint int_attribs[32]{};
    size_t out_idx = 0u;
    for (size_t i = 0; attrib_list[i] != EGL_NONE && out_idx + 2u < 32u; i += 2u) {
        int_attribs[out_idx++] = static_cast<EGLint>(attrib_list[i]);
        int_attribs[out_idx++] = static_cast<EGLint>(attrib_list[i + 1]);
    }
    int_attribs[out_idx] = EGL_NONE;
    return eglCreateImageKHR(dpy, ctx, target, buffer, int_attribs);
}

QIV_EGL_API EGLBoolean eglDestroyImageKHR(EGLDisplay dpy, EGLImageKHR image) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle) || image == EGL_NO_IMAGE_KHR) {
        g_last_egl_error = EGL_BAD_PARAMETER;
        return EGL_FALSE;
    }
    auto* conn = qiv_asg_thread_connection();
    if (!conn) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    const int32_t ok = conn->egl().eglQivDestroyImage(&conn->egl(), handle_from_ptr(image));
    g_last_egl_error = ok ? EGL_SUCCESS : EGL_BAD_PARAMETER;
    return ok ? EGL_TRUE : EGL_FALSE;
}

QIV_EGL_API EGLBoolean eglDestroyImage(EGLDisplay dpy, EGLImage image) {
    return eglDestroyImageKHR(dpy, image);
}

QIV_EGL_API EGLSyncKHR eglCreateSyncKHR(EGLDisplay dpy, EGLenum type, const EGLint* attrib_list) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle)) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_NO_SYNC_KHR;
    }
    if (type != EGL_SYNC_FENCE_KHR &&
        type != EGL_SYNC_NATIVE_FENCE_ANDROID &&
        type != EGL_SYNC_REUSABLE_KHR) {
        g_last_egl_error = EGL_BAD_ATTRIBUTE;
        return EGL_NO_SYNC_KHR;
    }
    int native_fence_fd = -1;
    if (type == EGL_SYNC_NATIVE_FENCE_ANDROID && attrib_list != nullptr) {
        for (size_t i = 0u; i < 32u && attrib_list[i] != EGL_NONE; i += 2u) {
            if (attrib_list[i] == EGL_SYNC_NATIVE_FENCE_FD_ANDROID) {
                native_fence_fd = static_cast<int>(attrib_list[i + 1u]);
            }
        }
    }
    auto* conn = qiv_asg_thread_connection();
    if (!conn) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_NO_SYNC_KHR;
    }
    const uint64_t sync = conn->rc().rcCreateSync(&conn->rc());
    if (sync != 0u) {
        if (native_fence_fd >= 0) {
            // Take ownership of incoming Android native fence fd only on successful sync creation.
            close(native_fence_fd);
        }
        std::lock_guard lock(g_sync_types_mu);
        g_sync_types[sync] = type;
    }
    g_last_egl_error = sync ? EGL_SUCCESS : EGL_BAD_ALLOC;
    return reinterpret_cast<EGLSyncKHR>(static_cast<uintptr_t>(sync));
}

QIV_EGL_API EGLSync eglCreateSync(EGLDisplay dpy, EGLenum type, const EGLAttrib* attrib_list) {
    if (attrib_list == nullptr) {
        return eglCreateSyncKHR(dpy, type, nullptr);
    }
    EGLint int_attribs[32]{};
    size_t out_idx = 0u;
    for (size_t i = 0u; attrib_list[i] != EGL_NONE && out_idx + 2u < 32u; i += 2u) {
        int_attribs[out_idx++] = static_cast<EGLint>(attrib_list[i]);
        int_attribs[out_idx++] = static_cast<EGLint>(attrib_list[i + 1u]);
    }
    int_attribs[out_idx] = EGL_NONE;
    return eglCreateSyncKHR(dpy, type, int_attribs);
}

QIV_EGL_API EGLint eglClientWaitSyncKHR(EGLDisplay, EGLSyncKHR sync, EGLint, EGLTimeKHR timeout) {
    auto* conn = qiv_asg_thread_connection();
    if (!conn || sync == EGL_NO_SYNC_KHR) {
        return EGL_FALSE;
    }
    const int32_t r = conn->rc().rcClientWaitSync(
        &conn->rc(), static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sync)), timeout);
    if (r == 1) { return EGL_CONDITION_SATISFIED_KHR; }
    if (r == 0) { return EGL_TIMEOUT_EXPIRED_KHR; }
    return EGL_FALSE;
}

QIV_EGL_API EGLint eglClientWaitSync(EGLDisplay dpy, EGLSync sync, EGLint flags, EGLTime timeout) {
    return eglClientWaitSyncKHR(dpy, sync, flags, timeout);
}

QIV_EGL_API EGLint eglWaitSyncKHR(EGLDisplay dpy, EGLSyncKHR sync, EGLint flags) {
    const EGLint r = eglClientWaitSyncKHR(dpy, sync, flags, EGL_FOREVER_KHR);
    return (r == EGL_CONDITION_SATISFIED_KHR) ? EGL_TRUE : EGL_FALSE;
}

QIV_EGL_API EGLBoolean eglWaitSync(EGLDisplay dpy, EGLSync sync, EGLint flags) {
    return static_cast<EGLBoolean>(eglWaitSyncKHR(dpy, sync, flags));
}

QIV_EGL_API EGLBoolean eglGetSyncAttribKHR(EGLDisplay, EGLSyncKHR sync, EGLint attribute, EGLint* value) {
    if (sync == EGL_NO_SYNC_KHR || value == nullptr) {
        g_last_egl_error = EGL_BAD_PARAMETER;
        return EGL_FALSE;
    }
    switch (attribute) {
        case EGL_SYNC_TYPE_KHR: {
            EGLenum stored = EGL_SYNC_FENCE_KHR;
            {
                std::lock_guard lock(g_sync_types_mu);
                const auto it = g_sync_types.find(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sync)));
                if (it != g_sync_types.end()) {
                    stored = it->second;
                }
            }
            *value = static_cast<EGLint>(stored);
            break;
        }
        case EGL_SYNC_STATUS_KHR: *value = EGL_SIGNALED_KHR; break;
        case EGL_SYNC_CONDITION_KHR: *value = EGL_SYNC_PRIOR_COMMANDS_COMPLETE_KHR; break;
        default:
            g_last_egl_error = EGL_BAD_ATTRIBUTE;
            return EGL_FALSE;
    }
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

QIV_EGL_API EGLBoolean eglGetSyncAttrib(EGLDisplay dpy, EGLSync sync, EGLint attribute, EGLAttrib* value) {
    if (value == nullptr) {
        g_last_egl_error = EGL_BAD_PARAMETER;
        return EGL_FALSE;
    }
    EGLint v = 0;
    const EGLBoolean ok = eglGetSyncAttribKHR(dpy, sync, attribute, &v);
    if (ok) { *value = static_cast<EGLAttrib>(v); }
    return ok;
}

QIV_EGL_API EGLBoolean eglSignalSyncKHR(EGLDisplay, EGLSyncKHR, EGLenum) {
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

QIV_EGL_API EGLBoolean eglDestroySyncKHR(EGLDisplay, EGLSyncKHR sync) {
    if (sync != EGL_NO_SYNC_KHR) {
        const uint64_t sync_id = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sync));
        {
            std::lock_guard lock(g_sync_types_mu);
            g_sync_types.erase(sync_id);
        }
        if (auto* conn = qiv_asg_thread_connection(); conn != nullptr) {
            conn->rc().rcDestroySync(&conn->rc(), sync_id);
        }
    }
    return EGL_TRUE;
}

QIV_EGL_API EGLBoolean eglDestroySync(EGLDisplay dpy, EGLSync sync) {
    return eglDestroySyncKHR(dpy, sync);
}

QIV_EGL_API EGLint eglDupNativeFenceFDANDROID(EGLDisplay, EGLSyncKHR) {
    return EGL_NO_NATIVE_FENCE_FD_ANDROID;
}

QIV_EGL_API __eglMustCastToProperFunctionPointerType eglGetProcAddress(const char* procname) {
    if (procname == nullptr) {
        return nullptr;
    }
    // Explicit EGL table: NEVER call dlsym(RTLD_DEFAULT, ...) which would resolve back into
    // /system/lib64/libEGL.so and trigger infinite recursion inside Android's EGL loader!
    struct ProcEntry {
        const char* name;
        __eglMustCastToProperFunctionPointerType fn;
    };
#define QIV_PROC(sym) { #sym, reinterpret_cast<__eglMustCastToProperFunctionPointerType>(sym) }
    static const ProcEntry kEglProcs[] = {
        QIV_PROC(eglGetError),
        QIV_PROC(eglGetDisplay),
        QIV_PROC(eglGetPlatformDisplay),
        QIV_PROC(eglGetPlatformDisplayEXT),
        QIV_PROC(eglInitialize),
        QIV_PROC(eglTerminate),
        QIV_PROC(eglQueryString),
        QIV_PROC(eglBindAPI),
        QIV_PROC(eglQueryAPI),
        QIV_PROC(eglChooseConfig),
        QIV_PROC(eglGetConfigs),
        QIV_PROC(eglGetConfigAttrib),
        QIV_PROC(eglCreateWindowSurface),
        QIV_PROC(eglCreatePlatformWindowSurface),
        QIV_PROC(eglCreatePlatformWindowSurfaceEXT),
        QIV_PROC(eglCreatePixmapSurface),
        QIV_PROC(eglCreatePlatformPixmapSurface),
        QIV_PROC(eglCreatePlatformPixmapSurfaceEXT),
        QIV_PROC(eglCreatePbufferSurface),
        QIV_PROC(eglDestroySurface),
        QIV_PROC(eglQuerySurface),
        QIV_PROC(eglSurfaceAttrib),
        QIV_PROC(eglCreateContext),
        QIV_PROC(eglDestroyContext),
        QIV_PROC(eglQueryContext),
        QIV_PROC(eglMakeCurrent),
        QIV_PROC(eglGetCurrentContext),
        QIV_PROC(eglGetCurrentDisplay),
        QIV_PROC(eglGetCurrentSurface),
        QIV_PROC(eglWaitGL),
        QIV_PROC(eglWaitClient),
        QIV_PROC(eglWaitNative),
        QIV_PROC(eglSwapInterval),
        QIV_PROC(eglReleaseThread),
        QIV_PROC(eglSwapBuffers),
        QIV_PROC(eglSwapBuffersWithDamageKHR),
        QIV_PROC(eglSetDamageRegionKHR),
        QIV_PROC(eglPresentationTimeANDROID),
        QIV_PROC(eglCreateImage),
        QIV_PROC(eglDestroyImage),
        QIV_PROC(eglCreateImageKHR),
        QIV_PROC(eglDestroyImageKHR),
        QIV_PROC(eglCreateSync),
        QIV_PROC(eglDestroySync),
        QIV_PROC(eglClientWaitSync),
        QIV_PROC(eglWaitSync),
        QIV_PROC(eglGetSyncAttrib),
        QIV_PROC(eglCreateSyncKHR),
        QIV_PROC(eglDestroySyncKHR),
        QIV_PROC(eglClientWaitSyncKHR),
        QIV_PROC(eglWaitSyncKHR),
        QIV_PROC(eglGetSyncAttribKHR),
        QIV_PROC(eglSignalSyncKHR),
        QIV_PROC(eglDupNativeFenceFDANDROID),
        QIV_PROC(eglGetProcAddress),
    };
#undef QIV_PROC
    if (std::strncmp(procname, "egl", 3u) == 0) {
        for (const auto& entry : kEglProcs) {
            if (std::strcmp(procname, entry.name) == 0) {
                return entry.fn;
            }
        }
        return nullptr;
    }
    if (std::strncmp(procname, "gl", 2u) == 0) {
        if (void* gles = get_gles_vendor_dso()) {
            return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(dlsym(gles, procname));
        }
    }
    return nullptr;
}

} // extern "C"
