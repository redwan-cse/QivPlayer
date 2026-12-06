// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Android vendor libEGL_qiv.so: ANativeWindow dequeue/queue + EGL_ANDROID_image_native_buffer
// + EGL_KHR_fence_sync backed by emugen over /dev/qiv_asg.

#include "../gralloc/qiv_gralloc_handle.h"
#include "qiv_asg_client.hpp"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <cutils/native_handle.h>
#include <system/window.h>
#include <dlfcn.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <unordered_map>

namespace {

constexpr uintptr_t kDisplayHandle = 0x51495601u;

thread_local EGLint g_last_egl_error = EGL_SUCCESS;

struct AndroidWindowSurface {
    uint32_t rc_surface = 0u;
    uint32_t bound_cb = 0u;
    uint32_t width = 1280u;
    uint32_t height = 720u;
    ANativeWindow* window = nullptr;
    ANativeWindowBuffer* dequeued_buf = nullptr;
    bool is_pbuffer = false;
};

thread_local std::unordered_map<uint32_t, AndroidWindowSurface> g_surfaces;

uint32_t handle_from_ptr(void* p) noexcept {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p));
}

void* ptr_from_handle(uint32_t h) noexcept {
    return reinterpret_cast<void*>(static_cast<uintptr_t>(h));
}

uint32_t gralloc_host_handle_from_anwb(const ANativeWindowBuffer* buf) noexcept {
    if (buf == nullptr || buf->handle == nullptr) {
        return 0u;
    }
    const native_handle_t* raw = buf->handle;
    if (raw->numInts != QIV_GRALLOC_HANDLE_NUM_INTS ||
        (raw->numFds != 0 && raw->numFds != 1)) {
        return 0u;
    }
    QivGrallocHandle qh{};
    qh.version = raw->version;
    qh.num_fds = raw->numFds;
    qh.num_ints = raw->numInts;
    qh.shadow_fd = (raw->numFds == 1) ? raw->data[0] : -1;
    std::memcpy(&qh.magic, &raw->data[raw->numFds], static_cast<size_t>(raw->numInts) * sizeof(uint32_t));
    return qiv_gralloc_handle_is_valid(&qh) ? qh.host_handle : 0u;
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
    const uint32_t host_cb = gralloc_host_handle_from_anwb(buf);
    if (host_cb == 0u || conn->rc().rcOpenColorBuffer(&conn->rc(), host_cb) != 0) {
        ws.window->cancelBuffer(ws.window, buf, -1);
        return false;
    }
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

QIV_EGL_API EGLint eglGetError(void) {
    const EGLint e = g_last_egl_error;
    g_last_egl_error = EGL_SUCCESS;
    return e;
}

QIV_EGL_API EGLDisplay eglGetDisplay(EGLNativeDisplayType) {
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
    int32_t maj = 0;
    int32_t min = 0;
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
    if (auto* conn = qiv_asg_thread_connection()) {
        (void)conn->egl().eglQivTerminate(&conn->egl());
    }
    g_surfaces.clear();
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

QIV_EGL_API const char* eglQueryString(EGLDisplay, EGLint name) {
    switch (name) {
        case EGL_VENDOR:
            return "QivPlayer";
        case EGL_VERSION:
            return "1.5 QivPlayer";
        case EGL_EXTENSIONS:
            return "EGL_KHR_image_base EGL_ANDROID_image_native_buffer EGL_KHR_fence_sync EGL_KHR_gl_texture_2D_image";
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
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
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
    uint32_t attribs_bytes = 0u;
    if (attrib_list != nullptr) {
        uint32_t count = 0u;
        while (count < 64u && attrib_list[count] != EGL_NONE) {
            count += 2u;
        }
        attribs_bytes = (count + 1u) * static_cast<uint32_t>(sizeof(int32_t));
    }
    uint32_t cfg_ids[8]{};
    const uint32_t max_out = (configs != nullptr && config_size > 0)
                                 ? static_cast<uint32_t>(config_size < 8 ? config_size : 8)
                                 : 0u;
    const int32_t found = conn->egl().eglQivChooseConfig(
        &conn->egl(), const_cast<int32_t*>(attrib_list), attribs_bytes,
        max_out > 0u ? cfg_ids : nullptr, max_out);
    if (found <= 0) {
        *num_config = 0;
        g_last_egl_error = EGL_BAD_CONFIG;
        return EGL_FALSE;
    }
    if (configs != nullptr) {
        const uint32_t n = static_cast<uint32_t>(found) < max_out ? static_cast<uint32_t>(found) : max_out;
        for (uint32_t i = 0; i < n; ++i) {
            configs[i] = ptr_from_handle(cfg_ids[i]);
        }
        *num_config = static_cast<EGLint>(n);
    } else {
        *num_config = found;
    }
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
    auto* conn = qiv_asg_thread_connection();
    if (!conn) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    int32_t val = 0;
    if (conn->egl().eglQivGetConfigAttrib(&conn->egl(), handle_from_ptr(config), attribute, &val) == 0) {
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
    int w = 1280;
    int h = 720;
    (void)anw->query(anw, NATIVE_WINDOW_WIDTH, &w);
    (void)anw->query(anw, NATIVE_WINDOW_HEIGHT, &h);
    if (w <= 0) { w = 1280; }
    if (h <= 0) { h = 720; }

    const uint32_t surf = conn->rc().rcCreateWindowSurface(
        &conn->rc(), handle_from_ptr(config), static_cast<uint32_t>(w), static_cast<uint32_t>(h));
    if (surf == 0u) {
        g_last_egl_error = EGL_BAD_SURFACE;
        return EGL_NO_SURFACE;
    }

    AndroidWindowSurface ws{};
    ws.rc_surface = surf;
    ws.width = static_cast<uint32_t>(w);
    ws.height = static_cast<uint32_t>(h);
    ws.window = anw;
    if (!dequeue_and_attach(conn, ws)) {
        conn->rc().rcDestroyWindowSurface(&conn->rc(), surf);
        g_last_egl_error = EGL_BAD_SURFACE;
        return EGL_NO_SURFACE;
    }
    g_surfaces.emplace(surf, ws);
    g_last_egl_error = EGL_SUCCESS;
    return ptr_from_handle(surf);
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
    const uint32_t cb = conn->rc().rcCreateColorBuffer(&conn->rc(), w, h, 0x1908u);
    const uint32_t surf = conn->rc().rcCreateWindowSurface(&conn->rc(), handle_from_ptr(config), w, h);
    if (cb == 0u || surf == 0u || conn->rc().rcSetWindowColorBuffer(&conn->rc(), surf, cb) != 0) {
        if (surf != 0u) { conn->rc().rcDestroyWindowSurface(&conn->rc(), surf); }
        if (cb != 0u) { conn->rc().rcDestroyColorBuffer(&conn->rc(), cb); }
        g_last_egl_error = EGL_BAD_SURFACE;
        return EGL_NO_SURFACE;
    }
    AndroidWindowSurface ws{};
    ws.rc_surface = surf;
    ws.bound_cb = cb;
    ws.width = w;
    ws.height = h;
    ws.is_pbuffer = true;
    g_surfaces.emplace(surf, ws);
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
    auto it = g_surfaces.find(surf);
    if (it != g_surfaces.end()) {
        if (it->second.window != nullptr && it->second.dequeued_buf != nullptr) {
            it->second.window->cancelBuffer(it->second.window, it->second.dequeued_buf, -1);
        }
        conn->rc().rcDestroyWindowSurface(&conn->rc(), surf);
        if (it->second.bound_cb != 0u) {
            conn->rc().rcCloseColorBuffer(&conn->rc(), it->second.bound_cb);
        }
        g_surfaces.erase(it);
    } else {
        conn->rc().rcDestroyWindowSurface(&conn->rc(), surf);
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
    const uint32_t ctx = conn->rc().rcCreateContext(
        &conn->rc(), handle_from_ptr(config), handle_from_ptr(share_context), gl_ver);
    if (ctx == 0u) {
        g_last_egl_error = EGL_BAD_CONTEXT;
        return EGL_NO_CONTEXT;
    }
    g_last_egl_error = EGL_SUCCESS;
    return ptr_from_handle(ctx);
}

QIV_EGL_API EGLBoolean eglDestroyContext(EGLDisplay dpy, EGLContext ctx) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle) || ctx == EGL_NO_CONTEXT) {
        g_last_egl_error = EGL_BAD_CONTEXT;
        return EGL_FALSE;
    }
    if (auto* conn = qiv_asg_thread_connection()) {
        conn->rc().rcDestroyContext(&conn->rc(), handle_from_ptr(ctx));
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
    if (conn->rc().rcFlushWindowColorBuffer(&conn->rc(), surf) != 0) {
        g_last_egl_error = EGL_BAD_SURFACE;
        return EGL_FALSE;
    }
    auto it = g_surfaces.find(surf);
    if (it != g_surfaces.end() && it->second.window != nullptr && it->second.dequeued_buf != nullptr) {
        ANativeWindowBuffer* finished = it->second.dequeued_buf;
        it->second.dequeued_buf = nullptr;
        it->second.window->queueBuffer(it->second.window, finished, -1);
        (void)dequeue_and_attach(conn, it->second);
    }
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

QIV_EGL_API EGLImageKHR eglCreateImageKHR(
    EGLDisplay dpy,
    EGLContext,
    EGLenum target,
    EGLClientBuffer buffer,
    const EGLint*) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle) ||
        target != EGL_NATIVE_BUFFER_ANDROID || buffer == nullptr) {
        g_last_egl_error = EGL_BAD_PARAMETER;
        return EGL_NO_IMAGE_KHR;
    }
    auto* conn = qiv_asg_thread_connection();
    if (!conn) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_NO_IMAGE_KHR;
    }
    const auto* anwb = reinterpret_cast<const ANativeWindowBuffer*>(buffer);
    const uint32_t host_cb = gralloc_host_handle_from_anwb(anwb);
    if (host_cb == 0u || conn->rc().rcOpenColorBuffer(&conn->rc(), host_cb) != 0) {
        g_last_egl_error = EGL_BAD_PARAMETER;
        return EGL_NO_IMAGE_KHR;
    }
    const uint32_t img = conn->egl().eglQivCreateImageFromColorBuffer(&conn->egl(), host_cb);
    conn->rc().rcCloseColorBuffer(&conn->rc(), host_cb);
    if (img == 0u) {
        g_last_egl_error = EGL_BAD_ALLOC;
        return EGL_NO_IMAGE_KHR;
    }
    g_last_egl_error = EGL_SUCCESS;
    return ptr_from_handle(img);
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

QIV_EGL_API EGLSyncKHR eglCreateSyncKHR(EGLDisplay dpy, EGLenum, const EGLint*) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle)) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_NO_SYNC_KHR;
    }
    auto* conn = qiv_asg_thread_connection();
    if (!conn) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_NO_SYNC_KHR;
    }
    const uint64_t sync = conn->rc().rcCreateSync(&conn->rc());
    g_last_egl_error = sync ? EGL_SUCCESS : EGL_BAD_ALLOC;
    return reinterpret_cast<EGLSyncKHR>(static_cast<uintptr_t>(sync));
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

QIV_EGL_API EGLBoolean eglDestroySyncKHR(EGLDisplay, EGLSyncKHR sync) {
    if (auto* conn = qiv_asg_thread_connection(); conn && sync != EGL_NO_SYNC_KHR) {
        conn->rc().rcDestroySync(&conn->rc(), static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sync)));
    }
    return EGL_TRUE;
}

QIV_EGL_API __eglMustCastToProperFunctionPointerType eglGetProcAddress(const char* procname) {
    if (procname == nullptr) {
        return nullptr;
    }
    if (std::strcmp(procname, "eglCreateImageKHR") == 0) {
        return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(eglCreateImageKHR);
    }
    if (std::strcmp(procname, "eglDestroyImageKHR") == 0) {
        return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(eglDestroyImageKHR);
    }
    if (std::strcmp(procname, "eglCreateSyncKHR") == 0) {
        return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(eglCreateSyncKHR);
    }
    if (std::strcmp(procname, "eglClientWaitSyncKHR") == 0) {
        return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(eglClientWaitSyncKHR);
    }
    if (std::strcmp(procname, "eglDestroySyncKHR") == 0) {
        return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(eglDestroySyncKHR);
    }
    return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(dlsym(RTLD_DEFAULT, procname));
}

} // extern "C"
