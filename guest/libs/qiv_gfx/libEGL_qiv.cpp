// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "EGL/egl.h"
#include "qiv_asg_client.hpp"

#include <cstdint>
#include <unordered_map>

namespace {

thread_local EGLint g_last_egl_error = EGL_SUCCESS;

struct GuestSurface {
    uint32_t rc_surface = 0;
    uint32_t rc_cb = 0;
    uint32_t width = 640;
    uint32_t height = 480;
};

thread_local std::unordered_map<uint32_t, GuestSurface> g_surfaces;

constexpr uintptr_t kDisplayHandle = 0x51495601u;

uint32_t handle_from_ptr(void* p) noexcept {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p));
}

void* ptr_from_handle(uint32_t h) noexcept {
    return reinterpret_cast<void*>(static_cast<uintptr_t>(h));
}

} // namespace

extern "C" {

__attribute__((visibility("default"))) EGLint eglGetError(void) {
    const EGLint err = g_last_egl_error;
    g_last_egl_error = EGL_SUCCESS;
    return err;
}

__attribute__((visibility("default"))) EGLDisplay eglGetDisplay(EGLNativeDisplayType) {
    g_last_egl_error = EGL_SUCCESS;
    return reinterpret_cast<EGLDisplay>(kDisplayHandle);
}

__attribute__((visibility("default"))) EGLBoolean eglInitialize(
    EGLDisplay dpy,
    EGLint* major,
    EGLint* minor) {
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
    const int32_t ok = conn->egl().eglQivInitialize(&conn->egl(), &maj, &min);
    if (ok == 0) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    if (major) {
        *major = maj;
    }
    if (minor) {
        *minor = min;
    }
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

__attribute__((visibility("default"))) EGLBoolean eglTerminate(EGLDisplay dpy) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle)) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    auto* conn = qiv_asg_thread_connection();
    if (conn) {
        (void)conn->egl().eglQivTerminate(&conn->egl());
    }
    g_surfaces.clear();
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

__attribute__((visibility("default"))) const char* eglQueryString(EGLDisplay, EGLint name) {
    switch (name) {
        case EGL_VENDOR:
            return "QivPlayer";
        case EGL_VERSION:
            return "1.5 QivPlayer";
        case EGL_EXTENSIONS:
            return "";
        default:
            g_last_egl_error = EGL_BAD_PARAMETER;
            return nullptr;
    }
}

__attribute__((visibility("default"))) EGLBoolean eglBindAPI(EGLenum api) {
    if (api != EGL_OPENGL_ES_API) {
        g_last_egl_error = EGL_BAD_PARAMETER;
        return EGL_FALSE;
    }
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

__attribute__((visibility("default"))) EGLBoolean eglChooseConfig(
    EGLDisplay dpy,
    const EGLint* attrib_list,
    EGLConfig* configs,
    EGLint config_size,
    EGLint* num_config) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle) || num_config == nullptr) {
        g_last_egl_error = (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle)) ? EGL_BAD_DISPLAY : EGL_BAD_PARAMETER;
        return EGL_FALSE;
    }
    if (configs != nullptr && config_size <= 0) {
        *num_config = 0;
        g_last_egl_error = EGL_SUCCESS;
        return EGL_TRUE;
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
        &conn->egl(),
        const_cast<int32_t*>(attrib_list),
        attribs_bytes,
        max_out > 0u ? cfg_ids : nullptr,
        max_out);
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

__attribute__((visibility("default"))) EGLBoolean eglGetConfigAttrib(
    EGLDisplay dpy,
    EGLConfig config,
    EGLint attribute,
    EGLint* value) {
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

__attribute__((visibility("default"))) EGLSurface eglCreateWindowSurface(
    EGLDisplay dpy,
    EGLConfig config,
    EGLNativeWindowType win,
    const EGLint* attrib_list) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle)) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_NO_SURFACE;
    }
    auto* conn = qiv_asg_thread_connection();
    if (!conn) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_NO_SURFACE;
    }

    uint32_t width = 640u;
    uint32_t height = 480u;
    // Allow standalone guest binaries to pass packed (width<<16)|height via win or EGL_WIDTH/EGL_HEIGHT attribs.
    if (win != 0u) {
        const uint32_t w = static_cast<uint32_t>((win >> 16) & 0xFFFFu);
        const uint32_t h = static_cast<uint32_t>(win & 0xFFFFu);
        if (w > 0u && h > 0u) {
            width = w;
            height = h;
        }
    }
    if (attrib_list != nullptr) {
        for (size_t i = 0; attrib_list[i] != EGL_NONE; i += 2u) {
            if (attrib_list[i] == EGL_WIDTH && attrib_list[i + 1] > 0) {
                width = static_cast<uint32_t>(attrib_list[i + 1]);
            } else if (attrib_list[i] == EGL_HEIGHT && attrib_list[i + 1] > 0) {
                height = static_cast<uint32_t>(attrib_list[i + 1]);
            }
        }
    }

    const uint32_t cb = conn->rc().rcCreateColorBuffer(&conn->rc(), width, height, 0x1908u);
    if (cb == 0u) {
        g_last_egl_error = EGL_BAD_SURFACE;
        return EGL_NO_SURFACE;
    }
    const uint32_t surf = conn->rc().rcCreateWindowSurface(&conn->rc(), handle_from_ptr(config), width, height);
    if (surf == 0u) {
        conn->rc().rcDestroyColorBuffer(&conn->rc(), cb);
        g_last_egl_error = EGL_BAD_SURFACE;
        return EGL_NO_SURFACE;
    }
    if (conn->rc().rcSetWindowColorBuffer(&conn->rc(), surf, cb) != 0) {
        conn->rc().rcDestroyWindowSurface(&conn->rc(), surf);
        conn->rc().rcDestroyColorBuffer(&conn->rc(), cb);
        g_last_egl_error = EGL_BAD_SURFACE;
        return EGL_NO_SURFACE;
    }

    g_surfaces.emplace(surf, GuestSurface{surf, cb, width, height});
    g_last_egl_error = EGL_SUCCESS;
    return ptr_from_handle(surf);
}

__attribute__((visibility("default"))) EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface surface) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle)) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    if (surface == EGL_NO_SURFACE) {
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
        conn->rc().rcDestroyWindowSurface(&conn->rc(), it->second.rc_surface);
        conn->rc().rcDestroyColorBuffer(&conn->rc(), it->second.rc_cb);
        g_surfaces.erase(it);
    } else {
        conn->rc().rcDestroyWindowSurface(&conn->rc(), surf);
    }
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

__attribute__((visibility("default"))) EGLContext eglCreateContext(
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

__attribute__((visibility("default"))) EGLBoolean eglDestroyContext(EGLDisplay dpy, EGLContext ctx) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle)) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    if (ctx == EGL_NO_CONTEXT) {
        g_last_egl_error = EGL_BAD_CONTEXT;
        return EGL_FALSE;
    }
    auto* conn = qiv_asg_thread_connection();
    if (!conn) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    conn->rc().rcDestroyContext(&conn->rc(), handle_from_ptr(ctx));
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

__attribute__((visibility("default"))) EGLBoolean eglMakeCurrent(
    EGLDisplay dpy,
    EGLSurface draw,
    EGLSurface read,
    EGLContext ctx) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle)) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    auto* conn = qiv_asg_thread_connection();
    if (!conn) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    const int32_t rc = conn->rc().rcMakeCurrent(
        &conn->rc(), handle_from_ptr(ctx), handle_from_ptr(draw), handle_from_ptr(read));
    if (rc != 0) {
        g_last_egl_error = EGL_BAD_ACCESS;
        return EGL_FALSE;
    }
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

__attribute__((visibility("default"))) EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface) {
    if (dpy != reinterpret_cast<EGLDisplay>(kDisplayHandle)) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    auto* conn = qiv_asg_thread_connection();
    if (!conn) {
        g_last_egl_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    const int32_t rc = conn->rc().rcFlushWindowColorBuffer(&conn->rc(), handle_from_ptr(surface));
    if (rc != 0) {
        g_last_egl_error = EGL_BAD_SURFACE;
        return EGL_FALSE;
    }
    g_last_egl_error = EGL_SUCCESS;
    return EGL_TRUE;
}

} // extern "C"
