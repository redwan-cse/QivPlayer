// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gfx/render_thread.hpp"
#include "gfx/vulkan_backend.hpp"
#include "vmm/cpu_affinity.hpp"

#include <qiv/gfx/packet_validator.hpp>
#include <qiv/gfx/pixel_bounds.hpp>
#include <qiv/gfx/ring_io_stream.hpp>
#include <qiv/secure_zero.hpp>

#include "egl_qiv_dec.h"
#include "gles2_qiv_dec.h"
#include "renderControl_qiv_dec.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace qiv::gfx {

namespace {

struct VaoAttribMask {
    uint32_t enabled_mask = 0u;
    std::array<uint32_t, 32> attrib_binding = []() constexpr {
        std::array<uint32_t, 32> init{};
        for (uint32_t i = 0u; i < 32u; ++i) {
            init[i] = i;
        }
        return init;
    }();
    std::array<uint32_t, 32> binding_vbo{};
};

struct RenderThreadState {
    AngleBackend* backend = nullptr;
    qiv::devices::AsgContextChannel* channel = nullptr;
    std::shared_ptr<ProcessResourceGroup> group;
    std::unique_lock<std::recursive_mutex>* angle_lock = nullptr;
    uint32_t bound_context = 0u;
    uint32_t bound_gl_major = 0u;
    uint32_t bound_surface = 0u;
    uint32_t bound_read_surface = 0u;
    uint32_t failed_cb_opens = 0u;
    bool session_killed = false;
    std::unordered_map<uint32_t, uint32_t> ctx_bound_vao;
    std::unordered_map<uint32_t, uint32_t> ctx_bound_array_buffer;
    std::unordered_map<uint64_t, VaoAttribMask> vao_masks;

    uint64_t current_vao_key() const noexcept {
        auto it = ctx_bound_vao.find(bound_context);
        const uint32_t vao = (it != ctx_bound_vao.end()) ? it->second : 0u;
        return (static_cast<uint64_t>(bound_context) << 32) | static_cast<uint64_t>(vao);
    }

    uint32_t current_array_buffer() const noexcept {
        auto it = ctx_bound_array_buffer.find(bound_context);
        return (it != ctx_bound_array_buffer.end()) ? it->second : 0u;
    }

    VaoAttribMask& current_vao() {
        return vao_masks[current_vao_key()];
    }

    bool all_enabled_attribs_have_vbo() const noexcept {
        if (bound_context == 0u) {
            return false;
        }
        auto it = vao_masks.find(current_vao_key());
        if (it == vao_masks.end()) {
            return true;
        }
        const uint32_t enabled = it->second.enabled_mask;
        for (uint32_t i = 0u; i < 32u; ++i) {
            if ((enabled & (1u << i)) == 0u) {
                continue;
            }
            const uint32_t b = it->second.attrib_binding[i];
            if (b >= 32u || it->second.binding_vbo[b] == 0u) {
                return false;
            }
        }
        return true;
    }
};

thread_local RenderThreadState* g_rt = nullptr;

// Temporarily drops angle_mutex_ (and unbinds EGL current context) when waiting on
// vk_copy_cv_, preventing ABBA deadlock against VulkanSyncThread's copy_vulkan_shared_to_color_buffer().
struct ScopedReleaseAngleLockForWait {
    RenderThreadState* rt = nullptr;
    bool unlocked = false;

    explicit ScopedReleaseAngleLockForWait(RenderThreadState* state) noexcept : rt(state) {
        if (rt != nullptr && rt->angle_lock != nullptr && rt->angle_lock->owns_lock()) {
            if (rt->bound_context != 0u) {
                rt->backend->unbind_current_locked();
            }
            rt->angle_lock->unlock();
            unlocked = true;
        }
    }

    ~ScopedReleaseAngleLockForWait() {
        if (unlocked && rt != nullptr && rt->angle_lock != nullptr) {
            rt->angle_lock->lock();
            rt->backend->bind_thread_blob_cache();
            if (rt->bound_context != 0u) {
                rt->backend->rebind_current_locked(
                    rt->bound_context, rt->bound_surface, rt->bound_read_surface);
            }
        }
    }

    ScopedReleaseAngleLockForWait(const ScopedReleaseAngleLockForWait&) = delete;
    ScopedReleaseAngleLockForWait& operator=(const ScopedReleaseAngleLockForWait&) = delete;
};

QivEglImageKHR resolve_egl_image_releasing_lock(uint32_t image) noexcept {
    // Compositor/RenderThread consumers never wait on a pending Vulkan copy.
    uint32_t pending_cb = 0u;
    QivEglImageKHR img = g_rt->backend->try_resolve_egl_image(image, pending_cb);
    if (pending_cb != 0u) {
        g_rt->backend->count_dropped_vk_frame_once(pending_cb);
        return nullptr;
    }
    return img;
}

// ---- renderControl_qiv decoder callbacks ----
GLint rt_rcGetRendererVersion() {
    return 0x00030000;
}

uint32_t rt_rcCreateContext(uint32_t config, uint32_t share, uint32_t glVersion) {
    if (share != 0u && !g_rt->group->owned_contexts.contains(share)) {
        return 0u;
    }
    const uint32_t id = g_rt->backend->create_context(
        config, share, glVersion, g_rt->group->principal);
    if (id != 0u) {
        g_rt->group->owned_contexts.insert(id);
    }
    return id;
}

void rt_rcDestroyContext(uint32_t context) {
    if (!g_rt->group->owned_contexts.contains(context)) {
        return;
    }
    if (g_rt->bound_context == context) {
        (void)g_rt->backend->make_current(
            0u, 0u, 0u, g_rt->bound_context, g_rt->bound_surface, &g_rt->bound_read_surface);
        g_rt->bound_gl_major = 0u;
    }
    g_rt->group->owned_contexts.erase(context);
    g_rt->ctx_bound_vao.erase(context);
    g_rt->ctx_bound_array_buffer.erase(context);
    std::erase_if(g_rt->vao_masks, [context](const auto& entry) {
        return static_cast<uint32_t>(entry.first >> 32) == context;
    });
    g_rt->backend->destroy_context(context);
}

uint32_t rt_rcCreateWindowSurface(uint32_t config, uint32_t width, uint32_t height) {
    const uint32_t id = g_rt->backend->create_window_surface(
        config, width, height, g_rt->group->principal);
    if (id != 0u) {
        g_rt->group->owned_surfaces.insert(id);
    }
    return id;
}

void rt_rcDestroyWindowSurface(uint32_t windowSurface) {
    if (!g_rt->group->owned_surfaces.contains(windowSurface)) {
        return;
    }
    if (g_rt->bound_surface == windowSurface || g_rt->bound_read_surface == windowSurface) {
        (void)g_rt->backend->make_current(
            0u, 0u, 0u, g_rt->bound_context, g_rt->bound_surface, &g_rt->bound_read_surface);
        g_rt->bound_gl_major = 0u;
    }
    g_rt->group->owned_surfaces.erase(windowSurface);
    g_rt->backend->destroy_window_surface(windowSurface);
}

constexpr uint32_t kMaxFailedColorBufferOpens = 3u;

void record_failed_cb_open() noexcept {
    if (++g_rt->failed_cb_opens >= kMaxFailedColorBufferOpens) {
        if (!g_rt->session_killed && g_rt->backend != nullptr) {
            g_rt->backend->note_session_token_kill();
        }
        g_rt->session_killed = true;
    }
}

uint32_t rt_rcCreateColorBuffer(uint32_t width, uint32_t height, uint32_t internalFormat) {
    const bool pending_adopt = (internalFormat & AngleBackend::kColorBufferFlagPendingAdopt) != 0u;
    const uint32_t id = g_rt->backend->create_color_buffer(
        width, height, internalFormat, g_rt->group->group_id, g_rt->group->principal, 0u);
    if (id != 0u && !pending_adopt) {
        g_rt->group->held_color_buffers[id] += 1u;
    }
    return id;
}

uint32_t rt_rcCreateColorBufferQiv(
    uint32_t width,
    uint32_t height,
    uint32_t internalFormat,
    uint32_t onBehalfUid,
    void* token,
    uint32_t tokenBytes) {
    if (token == nullptr || tokenBytes != sizeof(ColorBufferToken)) {
        return 0u;
    }
    std::memset(token, 0, tokenBytes);
    ColorBufferToken minted{};
    const bool pending_adopt = (internalFormat & AngleBackend::kColorBufferFlagPendingAdopt) != 0u;
    const uint32_t id = g_rt->backend->create_color_buffer(
        width,
        height,
        internalFormat,
        g_rt->group->group_id,
        g_rt->group->principal,
        onBehalfUid,
        &minted);
    if (id == 0u) {
        qiv::secure_zero(std::span<uint8_t>{minted.bytes});
        return 0u;
    }
    std::memcpy(token, minted.bytes.data(), sizeof(minted.bytes));
    qiv::secure_zero(std::span<uint8_t>{minted.bytes});
    if (!pending_adopt) {
        g_rt->group->held_color_buffers[id] += 1u;
    }
    return id;
}

int32_t rt_rcOpenColorBuffer(uint32_t /*colorBuffer*/) {
    if (g_rt->backend != nullptr) {
        g_rt->backend->note_color_buffer_auth_denial();
    }
    record_failed_cb_open();
    return static_cast<int32_t>(ColorBufferAuthResult::AccessDenied);
}

int32_t rt_rcOpenColorBufferQiv(uint32_t colorBuffer, const void* token, uint32_t tokenBytes) {
    if (token == nullptr || tokenBytes != sizeof(ColorBufferToken)) {
        if (g_rt->backend != nullptr) {
            g_rt->backend->note_color_buffer_auth_denial();
        }
        record_failed_cb_open();
        return static_cast<int32_t>(ColorBufferAuthResult::AccessDenied);
    }
    ColorBufferToken tok{};
    std::memcpy(tok.bytes.data(), token, sizeof(tok.bytes));
    const int32_t rc = g_rt->backend->open_color_buffer(colorBuffer, tok);
    if (rc == 0) {
        g_rt->group->held_color_buffers[colorBuffer] += 1u;
        return 0;
    }
    if (rc == static_cast<int32_t>(ColorBufferAuthResult::AccessDenied)) {
        record_failed_cb_open();
    }
    return rc;
}

void rt_rcCloseColorBuffer(uint32_t colorBuffer) {
    auto it = g_rt->group->held_color_buffers.find(colorBuffer);
    if (it == g_rt->group->held_color_buffers.end() || it->second == 0u) {
        return;
    }
    --it->second;
    if (it->second == 0u) {
        g_rt->group->held_color_buffers.erase(it);
    }
    g_rt->backend->close_color_buffer(colorBuffer);
}

void rt_rcDestroyColorBuffer(uint32_t colorBuffer) {
    if (g_rt->group->held_color_buffers.contains(colorBuffer)) {
        rt_rcCloseColorBuffer(colorBuffer);
        return;
    }
    (void)g_rt->backend->destroy_unadopted_color_buffer(colorBuffer, g_rt->group->group_id);
}

int32_t rt_rcSetWindowColorBuffer(uint32_t windowSurface, uint32_t colorBuffer) {
    if (!g_rt->group->owned_surfaces.contains(windowSurface) ||
        !g_rt->group->held_color_buffers.contains(colorBuffer)) {
        return -1;
    }
    const int32_t rc = g_rt->backend->set_window_color_buffer(
        windowSurface,
        colorBuffer,
        g_rt->bound_context,
        g_rt->bound_surface,
        g_rt->bound_read_surface);
    if (rc != 0 && (g_rt->bound_surface == windowSurface || g_rt->bound_read_surface == windowSurface)) {
        (void)g_rt->backend->make_current(
            0u, 0u, 0u, g_rt->bound_context, g_rt->bound_surface, &g_rt->bound_read_surface);
        g_rt->bound_gl_major = 0u;
    }
    return rc;
}

int32_t rt_rcMakeCurrent(uint32_t context, uint32_t drawSurf, uint32_t readSurf) {
    if (context == 0u && drawSurf == 0u && readSurf == 0u) {
        // Unbind current context and surfaces.
    } else if (context != 0u && drawSurf == 0u && readSurf == 0u) {
        // EGL_KHR_surfaceless_context: bind context with EGL_NO_SURFACE.
        if (!g_rt->group->owned_contexts.contains(context)) {
            return -1;
        }
    } else {
        if (!g_rt->group->owned_contexts.contains(context) ||
            !g_rt->group->owned_surfaces.contains(drawSurf) ||
            !g_rt->group->owned_surfaces.contains(readSurf)) {
            return -1;
        }
    }
    const int32_t rc = g_rt->backend->make_current(
        context, drawSurf, readSurf, g_rt->bound_context, g_rt->bound_surface, &g_rt->bound_read_surface);
    if (rc == 0) {
        g_rt->bound_gl_major = (g_rt->bound_context != 0u)
                                   ? g_rt->backend->context_gl_major(g_rt->bound_context)
                                   : 0u;
    }
    return rc;
}

int32_t rt_rcFlushWindowColorBuffer(uint32_t windowSurface) {
    if (!g_rt->group->owned_surfaces.contains(windowSurface) ||
        g_rt->bound_context == 0u ||
        g_rt->bound_surface != windowSurface) {
        return -1;
    }
    const int32_t rc = g_rt->backend->flush_window_color_buffer(windowSurface, g_rt->bound_context);
    if (rc == 0 && g_rt->channel != nullptr && g_rt->channel->header() != nullptr) {
        std::atomic_ref<uint64_t>(g_rt->channel->header()->frames_presented)
            .fetch_add(1u, std::memory_order_relaxed);
    }
    return rc;
}

int32_t rt_rcUpdateColorBuffer(
    uint32_t colorBuffer,
    uint32_t x,
    uint32_t y,
    uint32_t width,
    uint32_t height,
    uint32_t format,
    uint32_t type,
    const void* pixels,
    uint32_t bytes) {
    if (!g_rt->group->held_color_buffers.contains(colorBuffer)) {
        g_rt->backend->note_color_buffer_unheld_denial();
        return -1;
    }
    ScopedReleaseAngleLockForWait unlock_for_wait(g_rt);
    return g_rt->backend->update_color_buffer(
        colorBuffer, x, y, width, height, format, type, pixels, bytes);
}

int32_t rt_rcReadColorBuffer(
    uint32_t colorBuffer,
    uint32_t x,
    uint32_t y,
    uint32_t width,
    uint32_t height,
    uint32_t format,
    uint32_t type,
    void* pixels,
    uint32_t bytes) {
    if (!g_rt->group->held_color_buffers.contains(colorBuffer)) {
        if (pixels != nullptr && bytes > 0u) {
            std::memset(pixels, 0, bytes);
        }
        g_rt->backend->note_color_buffer_unheld_denial();
        return -1;
    }
    ScopedReleaseAngleLockForWait unlock_for_wait(g_rt);
    const int32_t rc = g_rt->backend->read_color_buffer(
        colorBuffer, x, y, width, height, format, type, pixels, bytes);
    if (rc < 0 && pixels != nullptr && bytes > 0u) {
        std::memset(pixels, 0, bytes);
    }
    return rc;
}

int32_t rt_rcPostColorBuffer(uint32_t colorBuffer) {
    if (!g_rt->group->held_color_buffers.contains(colorBuffer)) {
        g_rt->backend->note_color_buffer_unheld_denial();
        return -1;
    }
    int32_t rc = -1;
    {
        ScopedReleaseAngleLockForWait unlock_for_wait(g_rt);
        rc = g_rt->backend->post_color_buffer(colorBuffer);
    }
    if (rc == 0 && g_rt->channel != nullptr && g_rt->channel->header() != nullptr) {
        std::atomic_ref<uint64_t>(g_rt->channel->header()->frames_presented)
            .fetch_add(1u, std::memory_order_relaxed);
    }
    return rc;
}

uint64_t rt_rcCreateSync() {
    const uint64_t id = g_rt->backend->create_sync();
    if (id != 0ULL) {
        g_rt->group->owned_syncs.insert(id);
    }
    return id;
}

int32_t rt_rcClientWaitSync(uint64_t sync, uint64_t timeoutNs) {
    if (!g_rt->group->owned_syncs.contains(sync)) {
        return -1;
    }
    return g_rt->backend->client_wait_sync(sync, timeoutNs);
}

void rt_rcDestroySync(uint64_t sync) {
    if (!g_rt->group->owned_syncs.contains(sync)) {
        return;
    }
    g_rt->group->owned_syncs.erase(sync);
    g_rt->backend->destroy_sync(sync);
}

// ---- egl_qiv decoder callbacks ----
int32_t rt_eglQivInitialize(int32_t* major, int32_t* minor) {
    return g_rt->backend->egl_initialize(major, minor);
}

int32_t rt_eglQivChooseConfig(int32_t*, uint32_t, uint32_t* configs, uint32_t max_configs) {
    return g_rt->backend->egl_choose_config(configs, max_configs);
}

int32_t rt_eglQivGetConfigAttrib(uint32_t config, int32_t attribute, int32_t* value) {
    return g_rt->backend->egl_get_config_attrib(config, attribute, value);
}

int32_t rt_eglQivTerminate() {
    (void)g_rt->backend->make_current(
        0u, 0u, 0u, g_rt->bound_context, g_rt->bound_surface, &g_rt->bound_read_surface);
    g_rt->bound_gl_major = 0u;
    return 1;
}

uint32_t rt_eglQivCreateImageFromColorBuffer(uint32_t colorBuffer) {
    if (!g_rt->group->held_color_buffers.contains(colorBuffer)) {
        return 0u;
    }
    const uint32_t id = g_rt->backend->create_image_from_color_buffer(
        colorBuffer, g_rt->group->principal);
    if (id != 0u) {
        g_rt->group->owned_images.insert(id);
    }
    return id;
}

uint32_t rt_eglQivCreateImageFromTexture2D(uint32_t context, uint32_t texture, int32_t level) {
    if (!g_rt->group->owned_contexts.contains(context) || texture == 0u) {
        return 0u;
    }
    const uint32_t id = g_rt->backend->create_image_from_texture_2d(
        context, texture, level, g_rt->group->principal);
    if (id != 0u) {
        g_rt->group->owned_images.insert(id);
    }
    return id;
}

int32_t rt_eglQivDestroyImage(uint32_t image) {
    if (!g_rt->group->owned_images.contains(image)) {
        return 0;
    }
    g_rt->group->owned_images.erase(image);
    return g_rt->backend->destroy_image(image);
}

// ---- gles2_qiv decoder callbacks ----
GLenum rt_glGetError() { return g_rt->backend->procs().glGetError(); }
void rt_glViewport(GLint x, GLint y, GLsizei w, GLsizei h) { g_rt->backend->procs().glViewport(x, y, w, h); }
void rt_glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { g_rt->backend->procs().glClearColor(r, g, b, a); }
void rt_glClear(GLbitfield mask) { g_rt->backend->procs().glClear(mask); }
void rt_glEnable(GLenum cap) { g_rt->backend->procs().glEnable(cap); }
void rt_glDisable(GLenum cap) { g_rt->backend->procs().glDisable(cap); }
void rt_glFlush() { g_rt->backend->procs().glFlush(); }
void rt_glFinish() { g_rt->backend->procs().glFinish(); }
GLuint rt_glCreateShader(GLenum type) { return g_rt->backend->procs().glCreateShader(type); }
void rt_glShaderString(GLuint shader, const GLchar* str, GLsizei len) {
    constexpr GLsizei kMaxShaderSourceBytes = 4 * 1024 * 1024;
    if (str == nullptr || len < 0 || len > kMaxShaderSourceBytes) {
        return;
    }
    const GLint gl_len = static_cast<GLint>(len);
    g_rt->backend->procs().glShaderSource(shader, 1, &str, &gl_len);
}
void rt_glCompileShader(GLuint shader) { g_rt->backend->procs().glCompileShader(shader); }
void rt_glGetShaderiv(GLuint shader, GLenum pname, GLint* params) {
    if (params == nullptr) {
        return;
    }
    g_rt->backend->procs().glGetShaderiv(shader, pname, params);
}
void rt_glGetShaderInfoLog(GLuint shader, GLsizei bufSize, GLsizei* length, GLchar* infoLog) {
    if (bufSize < 0) {
        return;
    }
    const GLsizei safe_buf_size = (infoLog != nullptr) ? bufSize : 0;
    g_rt->backend->procs().glGetShaderInfoLog(shader, safe_buf_size, length, infoLog);
}
void rt_glDeleteShader(GLuint shader) { g_rt->backend->procs().glDeleteShader(shader); }
GLuint rt_glCreateProgram() { return g_rt->backend->procs().glCreateProgram(); }
void rt_glAttachShader(GLuint prog, GLuint shader) { g_rt->backend->procs().glAttachShader(prog, shader); }
void rt_glDetachShader(GLuint prog, GLuint shader) { g_rt->backend->procs().glDetachShader(prog, shader); }
void rt_glLinkProgram(GLuint prog) { g_rt->backend->procs().glLinkProgram(prog); }
void rt_glGetProgramiv(GLuint prog, GLenum pname, GLint* params) {
    if (params == nullptr) {
        return;
    }
    GLint scratch[4]{};
    g_rt->backend->procs().glGetProgramiv(prog, pname, scratch);
    *params = scratch[0];
}
void rt_glGetProgramInfoLog(GLuint prog, GLsizei bufSize, GLsizei* length, GLchar* infoLog) {
    if (bufSize < 0) {
        return;
    }
    const GLsizei safe_buf_size = (infoLog != nullptr) ? bufSize : 0;
    g_rt->backend->procs().glGetProgramInfoLog(prog, safe_buf_size, length, infoLog);
}
void rt_glUseProgram(GLuint prog) { g_rt->backend->procs().glUseProgram(prog); }
void rt_glDeleteProgram(GLuint prog) { g_rt->backend->procs().glDeleteProgram(prog); }
GLint rt_glGetUniformLocation(GLuint prog, const GLchar* name) {
    return (name != nullptr) ? g_rt->backend->procs().glGetUniformLocation(prog, name) : -1;
}
GLint rt_glGetAttribLocation(GLuint prog, const GLchar* name) {
    return (name != nullptr) ? g_rt->backend->procs().glGetAttribLocation(prog, name) : -1;
}
void rt_glBindAttribLocation(GLuint prog, GLuint index, const GLchar* name) {
    if (name != nullptr) {
        g_rt->backend->procs().glBindAttribLocation(prog, index, name);
    }
}
void rt_glUniform1f(GLint loc, GLfloat v0) { g_rt->backend->procs().glUniform1f(loc, v0); }
void rt_glUniform1i(GLint loc, GLint v0) { g_rt->backend->procs().glUniform1i(loc, v0); }
void rt_glUniform2f(GLint loc, GLfloat v0, GLfloat v1) { g_rt->backend->procs().glUniform2f(loc, v0, v1); }
void rt_glUniform3f(GLint loc, GLfloat v0, GLfloat v1, GLfloat v2) { g_rt->backend->procs().glUniform3f(loc, v0, v1, v2); }
void rt_glUniform4f(GLint loc, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3) { g_rt->backend->procs().glUniform4f(loc, v0, v1, v2, v3); }
void rt_glUniform1fv(GLint loc, GLsizei count, const GLfloat* val) {
    if (count > 0 && val != nullptr) { g_rt->backend->procs().glUniform1fv(loc, count, val); }
}
void rt_glUniform2fv(GLint loc, GLsizei count, const GLfloat* val) {
    if (count > 0 && val != nullptr) { g_rt->backend->procs().glUniform2fv(loc, count, val); }
}
void rt_glUniform3fv(GLint loc, GLsizei count, const GLfloat* val) {
    if (count > 0 && val != nullptr) { g_rt->backend->procs().glUniform3fv(loc, count, val); }
}
void rt_glUniform4fv(GLint loc, GLsizei count, const GLfloat* val) {
    if (count > 0 && val != nullptr) { g_rt->backend->procs().glUniform4fv(loc, count, val); }
}
void rt_glUniform1iv(GLint loc, GLsizei count, const GLint* val) {
    if (count > 0 && val != nullptr) { g_rt->backend->procs().glUniform1iv(loc, count, val); }
}
void rt_glUniform2iv(GLint loc, GLsizei count, const GLint* val) {
    if (count > 0 && val != nullptr) { g_rt->backend->procs().glUniform2iv(loc, count, val); }
}
void rt_glUniform3iv(GLint loc, GLsizei count, const GLint* val) {
    if (count > 0 && val != nullptr) { g_rt->backend->procs().glUniform3iv(loc, count, val); }
}
void rt_glUniform4iv(GLint loc, GLsizei count, const GLint* val) {
    if (count > 0 && val != nullptr) { g_rt->backend->procs().glUniform4iv(loc, count, val); }
}
void rt_glUniformMatrix2fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat* val) {
    if (count > 0 && val != nullptr) { g_rt->backend->procs().glUniformMatrix2fv(loc, count, transpose, val); }
}
void rt_glUniformMatrix3fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat* val) {
    if (count > 0 && val != nullptr) { g_rt->backend->procs().glUniformMatrix3fv(loc, count, transpose, val); }
}
void rt_glUniformMatrix4fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat* val) {
    if (count > 0 && val != nullptr) { g_rt->backend->procs().glUniformMatrix4fv(loc, count, transpose, val); }
}
GLuint rt_glGetUniformBlockIndex(GLuint prog, const GLchar* name) {
    return (name != nullptr) ? g_rt->backend->procs().glGetUniformBlockIndex(prog, name) : 0xFFFFFFFFu;
}
void rt_glUniformBlockBinding(GLuint prog, GLuint idx, GLuint binding) {
    g_rt->backend->procs().glUniformBlockBinding(prog, idx, binding);
}
void rt_glBindBufferBase(GLenum target, GLuint idx, GLuint buf) {
    g_rt->backend->procs().glBindBufferBase(target, idx, buf);
}
void rt_glBindBufferRange(GLenum target, GLuint idx, GLuint buf, GLintptr off, GLsizeiptr sz) {
    g_rt->backend->procs().glBindBufferRange(target, idx, buf, off, sz);
}
void rt_glGenBuffers(GLsizei n, GLuint* buffers) {
    if (n > 0 && buffers != nullptr) { g_rt->backend->procs().glGenBuffers(n, buffers); }
}
constexpr GLenum kGlArrayBufferTarget = 0x8892u;
void rt_glDeleteBuffers(GLsizei n, const GLuint* buffers) {
    if (n > 0 && buffers != nullptr) {
        if (g_rt->bound_context != 0u) {
            auto ab_it = g_rt->ctx_bound_array_buffer.find(g_rt->bound_context);
            auto vao_it = g_rt->vao_masks.find(g_rt->current_vao_key());
            for (GLsizei i = 0; i < n; ++i) {
                const GLuint id = buffers[i];
                if (id == 0u) {
                    continue;
                }
                if (ab_it != g_rt->ctx_bound_array_buffer.end() && ab_it->second == id) {
                    ab_it->second = 0u;
                }
                if (vao_it != g_rt->vao_masks.end()) {
                    for (uint32_t slot = 0u; slot < 32u; ++slot) {
                        if (vao_it->second.binding_vbo[slot] == id) {
                            vao_it->second.binding_vbo[slot] = 0u;
                        }
                    }
                }
            }
        }
        g_rt->backend->procs().glDeleteBuffers(n, buffers);
    }
}
void rt_glBindBuffer(GLenum target, GLuint buffer) {
    if (target == kGlArrayBufferTarget && g_rt->bound_context != 0u) {
        g_rt->ctx_bound_array_buffer[g_rt->bound_context] = buffer;
    }
    g_rt->backend->procs().glBindBuffer(target, buffer);
}
void rt_glBufferData(GLenum target, GLsizeiptr size, const GLvoid* data, GLenum usage) {
    if (size >= 0) { g_rt->backend->procs().glBufferData(target, size, data, usage); }
}
void rt_glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const GLvoid* data) {
    if (offset >= 0 && size >= 0 && (size == 0 || data != nullptr)) {
        g_rt->backend->procs().glBufferSubData(target, offset, size, data);
    }
}
void rt_glCopyBufferSubData(GLenum rt, GLenum wt, GLintptr ro, GLintptr wo, GLsizeiptr sz) {
    if (ro >= 0 && wo >= 0 && sz >= 0) {
        g_rt->backend->procs().glCopyBufferSubData(rt, wt, ro, wo, sz);
    }
}
void rt_glGenVertexArrays(GLsizei n, GLuint* arrays) {
    if (n > 0 && arrays != nullptr) { g_rt->backend->procs().glGenVertexArrays(n, arrays); }
}
void rt_glDeleteVertexArrays(GLsizei n, const GLuint* arrays) {
    if (n > 0 && arrays != nullptr) {
        if (g_rt->bound_context != 0u) {
            auto& cur_vao_id = g_rt->ctx_bound_vao[g_rt->bound_context];
            for (GLsizei i = 0; i < n; ++i) {
                if (arrays[i] != 0u) {
                    const uint64_t k = (static_cast<uint64_t>(g_rt->bound_context) << 32) |
                                       static_cast<uint64_t>(arrays[i]);
                    g_rt->vao_masks.erase(k);
                    if (cur_vao_id == arrays[i]) {
                        cur_vao_id = 0u;
                    }
                }
            }
        }
        g_rt->backend->procs().glDeleteVertexArrays(n, arrays);
    }
}
void rt_glBindVertexArray(GLuint array) {
    if (g_rt->bound_context != 0u) {
        g_rt->ctx_bound_vao[g_rt->bound_context] = array;
    }
    g_rt->backend->procs().glBindVertexArray(array);
}
void rt_glEnableVertexAttribArray(GLuint index) {
    if (g_rt->bound_context != 0u && index < 32u) {
        g_rt->current_vao().enabled_mask |= (1u << index);
    }
    g_rt->backend->procs().glEnableVertexAttribArray(index);
}
void rt_glDisableVertexAttribArray(GLuint index) {
    if (g_rt->bound_context != 0u && index < 32u) {
        g_rt->current_vao().enabled_mask &= ~(1u << index);
    }
    g_rt->backend->procs().glDisableVertexAttribArray(index);
}
constexpr GLenum kGlArrayBufferBinding = 0x8894u;
constexpr GLenum kGlElementArrayBufferBinding = 0x8895u;
constexpr GLenum kGlPixelPackBufferBinding = 0x88EDu;
constexpr GLenum kGlPixelUnpackBufferBinding = 0x88EFu;
constexpr GLenum kGlPackAlignment = 0x0D05u;
constexpr GLenum kGlPackRowLength = 0x0D02u;
constexpr GLenum kGlPackSkipRows = 0x0D03u;
constexpr GLenum kGlPackSkipPixels = 0x0D04u;
constexpr GLenum kGlUnpackAlignment = 0x0CF5u;
constexpr GLenum kGlUnpackRowLength = 0x0CF2u;
constexpr GLenum kGlUnpackSkipRows = 0x0CF3u;
constexpr GLenum kGlUnpackSkipPixels = 0x0CF4u;
constexpr GLenum kGlUnpackSkipImages = 0x806Du;
constexpr GLenum kGlUnpackImageHeight = 0x806Eu;

bool has_bound_buffer(GLenum binding_pname) noexcept {
    if (g_rt->bound_context == 0u) {
        return false;
    }
    GLint bound = 0;
    g_rt->backend->procs().glGetIntegerv(binding_pname, &bound);
    return bound != 0;
}

bool validate_gl_pixel_transfer_bounds(
    GLsizei width,
    GLsizei height,
    GLenum format,
    GLenum type,
    uint32_t data_bytes,
    bool is_pack) noexcept {
    if (g_rt->bound_context == 0u || width <= 0 || height <= 0 || data_bytes == 0u) {
        return false;
    }
    if (g_rt->bound_gl_major >= 3u) {
        const GLenum pbo_binding = is_pack ? kGlPixelPackBufferBinding : kGlPixelUnpackBufferBinding;
        if (has_bound_buffer(pbo_binding)) {
            return false;
        }
    }
    GLint align = 4;
    GLint row_length = 0;
    GLint skip_rows = 0;
    GLint skip_pixels = 0;
    const auto& p = g_rt->backend->procs();
    p.glGetIntegerv(is_pack ? kGlPackAlignment : kGlUnpackAlignment, &align);
    if (g_rt->bound_gl_major >= 3u) {
        p.glGetIntegerv(is_pack ? kGlPackRowLength : kGlUnpackRowLength, &row_length);
        p.glGetIntegerv(is_pack ? kGlPackSkipRows : kGlUnpackSkipRows, &skip_rows);
        p.glGetIntegerv(is_pack ? kGlPackSkipPixels : kGlUnpackSkipPixels, &skip_pixels);
    }
    const uint64_t required = compute_gl_pixel_transfer_bytes(
        width, height, format, type, align, row_length, skip_pixels, skip_rows);
    return required != 0ULL && required <= static_cast<uint64_t>(data_bytes);
}

bool validate_gl_pixel_transfer_3d_bounds(
    GLsizei width,
    GLsizei height,
    GLsizei depth,
    GLenum format,
    GLenum type,
    uint32_t data_bytes) noexcept {
    if (g_rt->bound_context == 0u || width <= 0 || height <= 0 || depth <= 0 || data_bytes == 0u) {
        return false;
    }
    if (g_rt->bound_gl_major >= 3u && has_bound_buffer(kGlPixelUnpackBufferBinding)) {
        return false;
    }
    GLint align = 4;
    GLint row_length = 0;
    GLint image_height = 0;
    GLint skip_rows = 0;
    GLint skip_pixels = 0;
    GLint skip_images = 0;
    const auto& p = g_rt->backend->procs();
    p.glGetIntegerv(kGlUnpackAlignment, &align);
    if (g_rt->bound_gl_major >= 3u) {
        p.glGetIntegerv(kGlUnpackRowLength, &row_length);
        p.glGetIntegerv(kGlUnpackImageHeight, &image_height);
        p.glGetIntegerv(kGlUnpackSkipRows, &skip_rows);
        p.glGetIntegerv(kGlUnpackSkipPixels, &skip_pixels);
        p.glGetIntegerv(kGlUnpackSkipImages, &skip_images);
    }
    const uint64_t required = compute_gl_pixel_transfer_3d_bytes(
        width, height, depth, format, type, align, row_length, image_height,
        skip_pixels, skip_rows, skip_images);
    return required > 0ULL && required <= static_cast<uint64_t>(data_bytes);
}

size_t required_gl_get_scratch_count(GLenum pname, size_t requested) noexcept {
    size_t min_count = std::max<size_t>(requested, 64u);
    if (g_rt->bound_context == 0u) {
        return min_count;
    }
    GLenum count_pname = 0u;
    switch (pname) {
        case 0x86A3u: // GL_COMPRESSED_TEXTURE_FORMATS
            count_pname = 0x86A2u; // GL_NUM_COMPRESSED_TEXTURE_FORMATS
            break;
        case 0x8DF8u: // GL_SHADER_BINARY_FORMATS
            count_pname = 0x8DF9u; // GL_NUM_SHADER_BINARY_FORMATS
            break;
        case 0x87FFu: // GL_PROGRAM_BINARY_FORMATS
            count_pname = 0x87FEu; // GL_NUM_PROGRAM_BINARY_FORMATS
            break;
        default:
            return min_count;
    }
    GLint num = 0;
    g_rt->backend->procs().glGetIntegerv(count_pname, &num);
    if (num > 0) {
        const size_t clamped = std::min<size_t>(static_cast<size_t>(num), 4096u);
        min_count = std::max(min_count, clamped);
    }
    return min_count;
}

void rt_glVertexAttribPointerOffset(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, GLuint offset) {
    if (!has_bound_buffer(kGlArrayBufferBinding)) {
        if (g_rt->bound_context != 0u && index < 32u) {
            auto& vao = g_rt->current_vao();
            vao.attrib_binding[index] = index;
            vao.binding_vbo[index] = 0u;
        }
        return;
    }
    if (g_rt->bound_context != 0u && index < 32u) {
        auto& vao = g_rt->current_vao();
        vao.attrib_binding[index] = index;
        vao.binding_vbo[index] = g_rt->current_array_buffer();
    }
    g_rt->backend->procs().glVertexAttribPointer(
        index, size, type, normalized, stride, reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)));
}
void rt_glVertexAttribIPointerOffset(GLuint index, GLint size, GLenum type, GLsizei stride, GLuint offset) {
    if (!has_bound_buffer(kGlArrayBufferBinding)) {
        if (g_rt->bound_context != 0u && index < 32u) {
            auto& vao = g_rt->current_vao();
            vao.attrib_binding[index] = index;
            vao.binding_vbo[index] = 0u;
        }
        return;
    }
    if (g_rt->bound_context != 0u && index < 32u) {
        auto& vao = g_rt->current_vao();
        vao.attrib_binding[index] = index;
        vao.binding_vbo[index] = g_rt->current_array_buffer();
    }
    g_rt->backend->procs().glVertexAttribIPointer(
        index, size, type, stride, reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)));
}
void rt_glVertexAttribDivisor(GLuint index, GLuint divisor) { g_rt->backend->procs().glVertexAttribDivisor(index, divisor); }
void rt_glVertexAttrib4f(GLuint index, GLfloat x, GLfloat y, GLfloat z, GLfloat w) {
    g_rt->backend->procs().glVertexAttrib4f(index, x, y, z, w);
}
void rt_glDrawArrays(GLenum mode, GLint first, GLsizei count) {
    if (count <= 0 || !g_rt->all_enabled_attribs_have_vbo()) {
        return;
    }
    g_rt->backend->procs().glDrawArrays(mode, first, count);
}
void rt_glDrawElementsOffset(GLenum mode, GLsizei count, GLenum type, GLuint offset) {
    if (count <= 0 || !has_bound_buffer(kGlElementArrayBufferBinding) ||
        !g_rt->all_enabled_attribs_have_vbo()) {
        return;
    }
    g_rt->backend->procs().glDrawElements(
        mode, count, type, reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)));
}
void rt_glDrawArraysInstanced(GLenum mode, GLint first, GLsizei count, GLsizei inst) {
    if (count <= 0 || inst <= 0 || !g_rt->all_enabled_attribs_have_vbo()) {
        return;
    }
    g_rt->backend->procs().glDrawArraysInstanced(mode, first, count, inst);
}
void rt_glDrawElementsInstancedOffset(GLenum mode, GLsizei count, GLenum type, GLuint offset, GLsizei inst) {
    if (count <= 0 || inst <= 0 || !has_bound_buffer(kGlElementArrayBufferBinding) ||
        !g_rt->all_enabled_attribs_have_vbo()) {
        return;
    }
    g_rt->backend->procs().glDrawElementsInstanced(
        mode, count, type, reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)), inst);
}
void rt_glDrawRangeElementsOffset(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, GLuint offset) {
    if (count <= 0 || !has_bound_buffer(kGlElementArrayBufferBinding) ||
        !g_rt->all_enabled_attribs_have_vbo()) {
        return;
    }
    g_rt->backend->procs().glDrawRangeElements(
        mode, start, end, count, type, reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)));
}

void rt_glScissor(GLint x, GLint y, GLsizei w, GLsizei h) { g_rt->backend->procs().glScissor(x, y, w, h); }
void rt_glBlendFunc(GLenum s, GLenum d) { g_rt->backend->procs().glBlendFunc(s, d); }
void rt_glBlendFuncSeparate(GLenum sr, GLenum dr, GLenum sa, GLenum da) { g_rt->backend->procs().glBlendFuncSeparate(sr, dr, sa, da); }
void rt_glBlendEquation(GLenum m) { g_rt->backend->procs().glBlendEquation(m); }
void rt_glBlendEquationSeparate(GLenum mr, GLenum ma) { g_rt->backend->procs().glBlendEquationSeparate(mr, ma); }
void rt_glBlendColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { g_rt->backend->procs().glBlendColor(r, g, b, a); }
void rt_glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) { g_rt->backend->procs().glColorMask(r, g, b, a); }
void rt_glDepthFunc(GLenum f) { g_rt->backend->procs().glDepthFunc(f); }
void rt_glDepthMask(GLboolean f) { g_rt->backend->procs().glDepthMask(f); }
void rt_glDepthRangef(GLfloat n, GLfloat f) { g_rt->backend->procs().glDepthRangef(n, f); }
void rt_glClearDepthf(GLfloat d) { g_rt->backend->procs().glClearDepthf(d); }
void rt_glClearStencil(GLint s) { g_rt->backend->procs().glClearStencil(s); }
void rt_glStencilFunc(GLenum f, GLint r, GLuint m) { g_rt->backend->procs().glStencilFunc(f, r, m); }
void rt_glStencilFuncSeparate(GLenum face, GLenum f, GLint r, GLuint m) { g_rt->backend->procs().glStencilFuncSeparate(face, f, r, m); }
void rt_glStencilOp(GLenum s, GLenum z, GLenum p) { g_rt->backend->procs().glStencilOp(s, z, p); }
void rt_glStencilOpSeparate(GLenum face, GLenum s, GLenum d, GLenum p) { g_rt->backend->procs().glStencilOpSeparate(face, s, d, p); }
void rt_glStencilMask(GLuint m) { g_rt->backend->procs().glStencilMask(m); }
void rt_glStencilMaskSeparate(GLenum face, GLuint m) { g_rt->backend->procs().glStencilMaskSeparate(face, m); }
void rt_glCullFace(GLenum m) { g_rt->backend->procs().glCullFace(m); }
void rt_glFrontFace(GLenum m) { g_rt->backend->procs().glFrontFace(m); }
void rt_glLineWidth(GLfloat w) { g_rt->backend->procs().glLineWidth(w); }
void rt_glPolygonOffset(GLfloat f, GLfloat u) { g_rt->backend->procs().glPolygonOffset(f, u); }
void rt_glPixelStorei(GLenum p, GLint v) { g_rt->backend->procs().glPixelStorei(p, v); }
void rt_glHint(GLenum t, GLenum m) { g_rt->backend->procs().glHint(t, m); }
GLboolean rt_glIsEnabled(GLenum c) { return g_rt->backend->procs().glIsEnabled(c); }

void rt_glGetIntegervBuf(GLenum pname, GLsizei count, GLint* data) {
    if (count <= 0 || data == nullptr || g_rt->bound_context == 0u) {
        return;
    }
    const size_t n = static_cast<size_t>(count);
    std::vector<GLint> scratch(required_gl_get_scratch_count(pname, n), 0);
    g_rt->backend->procs().glGetIntegerv(pname, scratch.data());
    std::memcpy(data, scratch.data(), n * sizeof(GLint));
}

void rt_glGetFloatvBuf(GLenum pname, GLsizei count, GLfloat* data) {
    if (count <= 0 || data == nullptr || g_rt->bound_context == 0u) {
        return;
    }
    const size_t n = static_cast<size_t>(count);
    std::vector<GLfloat> scratch(required_gl_get_scratch_count(pname, n), 0.0f);
    g_rt->backend->procs().glGetFloatv(pname, scratch.data());
    std::memcpy(data, scratch.data(), n * sizeof(GLfloat));
}

void rt_glGetBooleanvBuf(GLenum pname, GLsizei count, GLboolean* data) {
    if (count <= 0 || data == nullptr || g_rt->bound_context == 0u) {
        return;
    }
    const size_t n = static_cast<size_t>(count);
    std::vector<GLboolean> scratch(required_gl_get_scratch_count(pname, n), 0u);
    g_rt->backend->procs().glGetBooleanv(pname, scratch.data());
    std::memcpy(data, scratch.data(), n * sizeof(GLboolean));
}

GLsizei copy_gl_string_reply(const GLubyte* raw, GLsizei buf_size, GLchar* out_str) noexcept {
    if (raw == nullptr) {
        if (out_str != nullptr && buf_size > 0) {
            out_str[0] = '\0';
        }
        return 0;
    }
    const char* s = reinterpret_cast<const char*>(raw);
    const size_t len = std::strlen(s);
    if (out_str != nullptr && buf_size > 0) {
        const size_t copy_n = std::min(len, static_cast<size_t>(buf_size) - 1u);
        std::memcpy(out_str, s, copy_n);
        out_str[copy_n] = '\0';
    }
    return static_cast<GLsizei>(std::min<size_t>(len, static_cast<size_t>(INT32_MAX)));
}

GLsizei rt_glGetStringBuf(GLenum name, GLsizei bufSize, GLchar* outStr) {
    return copy_gl_string_reply(g_rt->backend->procs().glGetString(name), bufSize, outStr);
}

GLsizei rt_glGetStringiBuf(GLenum name, GLuint index, GLsizei bufSize, GLchar* outStr) {
    return copy_gl_string_reply(g_rt->backend->procs().glGetStringi(name, index), bufSize, outStr);
}

void rt_glGenTextures(GLsizei n, GLuint* t) {
    if (n > 0 && t != nullptr) { g_rt->backend->procs().glGenTextures(n, t); }
}
void rt_glDeleteTextures(GLsizei n, const GLuint* t) {
    if (n > 0 && t != nullptr) { g_rt->backend->procs().glDeleteTextures(n, t); }
}
void rt_glBindTexture(GLenum target, GLuint tex) { g_rt->backend->procs().glBindTexture(target, tex); }
void rt_glActiveTexture(GLenum tex) { g_rt->backend->procs().glActiveTexture(tex); }
void rt_glTexImage2DBuf(
    GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height,
    GLint border, GLenum format, GLenum type, const GLvoid* pixels, uint32_t dataBytes) {
    if (g_rt->bound_context == 0u || width < 0 || height < 0) {
        return;
    }
    if (dataBytes > 0u) {
        if (pixels == nullptr ||
            !validate_gl_pixel_transfer_bounds(width, height, format, type, dataBytes, /*is_pack=*/false)) {
            return;
        }
    }
    g_rt->backend->procs().glTexImage2D(
        target, level, internalformat, width, height, border, format, type,
        (dataBytes > 0u ? pixels : nullptr));
}
void rt_glTexSubImage2DBuf(
    GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height,
    GLenum format, GLenum type, const GLvoid* pixels, uint32_t dataBytes) {
    if (dataBytes == 0u || pixels == nullptr ||
        !validate_gl_pixel_transfer_bounds(width, height, format, type, dataBytes, /*is_pack=*/false)) {
        return;
    }
    g_rt->backend->procs().glTexSubImage2D(
        target, level, xoffset, yoffset, width, height, format, type, pixels);
}
void rt_glTexStorage2D(GLenum t, GLsizei lv, GLenum fmt, GLsizei w, GLsizei h) {
    const GLenum mapped_fmt = g_rt->backend->map_compressed_gl_format(fmt);
    g_rt->backend->procs().glTexStorage2D(t, lv, mapped_fmt, w, h);
}
void rt_glCompressedTexImage2D(
    GLenum t, GLint lv, GLenum fmt, GLsizei w, GLsizei h, GLint b, GLsizei sz, const GLvoid* data) {
    if (g_rt->bound_context == 0u || w <= 0 || h <= 0 || sz < 0 || data == nullptr ||
        (g_rt->bound_gl_major >= 3u && has_bound_buffer(kGlPixelUnpackBufferBinding))) {
        return;
    }
    if (is_transcodable_compressed_gl_format(fmt)) {
        auto plan = validate_compressed_upload(
            fmt, static_cast<uint32_t>(w), static_cast<uint32_t>(h), static_cast<uint32_t>(sz));
        if (!plan) {
            return;
        }
        uint32_t bc_gl_fmt = 0u;
        std::vector<uint8_t> bc_bytes;
        if (g_rt->backend->transcode_compressed_upload(
                fmt,
                static_cast<uint32_t>(w),
                static_cast<uint32_t>(h),
                data,
                static_cast<uint32_t>(sz),
                bc_gl_fmt,
                bc_bytes)) {
            g_rt->backend->procs().glCompressedTexImage2D(
                t, lv, bc_gl_fmt, w, h, b, static_cast<GLsizei>(bc_bytes.size()), bc_bytes.data());
            return;
        }
    }
    g_rt->backend->procs().glCompressedTexImage2D(t, lv, fmt, w, h, b, sz, data);
}
void rt_glCompressedTexSubImage2D(
    GLenum t, GLint lv, GLint xo, GLint yo, GLsizei w, GLsizei h, GLenum fmt, GLsizei sz, const GLvoid* data) {
    if (g_rt->bound_context == 0u || xo < 0 || yo < 0 || w <= 0 || h <= 0 || sz < 0 || data == nullptr ||
        (g_rt->bound_gl_major >= 3u && has_bound_buffer(kGlPixelUnpackBufferBinding))) {
        return;
    }
    if (is_transcodable_compressed_gl_format(fmt)) {
        auto plan = validate_compressed_upload(
            fmt, static_cast<uint32_t>(w), static_cast<uint32_t>(h), static_cast<uint32_t>(sz));
        if (!plan) {
            return;
        }
        uint32_t bc_gl_fmt = 0u;
        std::vector<uint8_t> bc_bytes;
        if (g_rt->backend->transcode_compressed_upload(
                fmt,
                static_cast<uint32_t>(w),
                static_cast<uint32_t>(h),
                data,
                static_cast<uint32_t>(sz),
                bc_gl_fmt,
                bc_bytes)) {
            g_rt->backend->procs().glCompressedTexSubImage2D(
                t, lv, xo, yo, w, h, bc_gl_fmt, static_cast<GLsizei>(bc_bytes.size()), bc_bytes.data());
            return;
        }
    }
    g_rt->backend->procs().glCompressedTexSubImage2D(t, lv, xo, yo, w, h, fmt, sz, data);
}
void rt_glCopyTexImage2D(GLenum t, GLint lv, GLenum fmt, GLint x, GLint y, GLsizei w, GLsizei h, GLint b) {
    g_rt->backend->procs().glCopyTexImage2D(t, lv, fmt, x, y, w, h, b);
}
void rt_glCopyTexSubImage2D(GLenum t, GLint lv, GLint xo, GLint yo, GLint x, GLint y, GLsizei w, GLsizei h) {
    g_rt->backend->procs().glCopyTexSubImage2D(t, lv, xo, yo, x, y, w, h);
}
void rt_glTexParameteri(GLenum t, GLenum p, GLint v) { g_rt->backend->procs().glTexParameteri(t, p, v); }
void rt_glTexParameterf(GLenum t, GLenum p, GLfloat v) { g_rt->backend->procs().glTexParameterf(t, p, v); }
void rt_glGenerateMipmap(GLenum t) { g_rt->backend->procs().glGenerateMipmap(t); }
void rt_glGenSamplers(GLsizei c, GLuint* s) {
    if (c > 0 && s != nullptr) { g_rt->backend->procs().glGenSamplers(c, s); }
}
void rt_glDeleteSamplers(GLsizei c, const GLuint* s) {
    if (c > 0 && s != nullptr) { g_rt->backend->procs().glDeleteSamplers(c, s); }
}
void rt_glBindSampler(GLuint u, GLuint s) { g_rt->backend->procs().glBindSampler(u, s); }
void rt_glSamplerParameteri(GLuint s, GLenum p, GLint v) { g_rt->backend->procs().glSamplerParameteri(s, p, v); }
void rt_glSamplerParameterf(GLuint s, GLenum p, GLfloat v) { g_rt->backend->procs().glSamplerParameterf(s, p, v); }

void rt_glGenFramebuffers(GLsizei n, GLuint* f) {
    if (n > 0 && f != nullptr) { g_rt->backend->procs().glGenFramebuffers(n, f); }
}
void rt_glDeleteFramebuffers(GLsizei n, const GLuint* f) {
    if (n > 0 && f != nullptr) { g_rt->backend->procs().glDeleteFramebuffers(n, f); }
}
void rt_glBindFramebuffer(GLenum t, GLuint f) { g_rt->backend->procs().glBindFramebuffer(t, f); }
void rt_glFramebufferTexture2D(GLenum t, GLenum a, GLenum tt, GLuint tex, GLint lv) {
    g_rt->backend->procs().glFramebufferTexture2D(t, a, tt, tex, lv);
}
void rt_glFramebufferRenderbuffer(GLenum t, GLenum a, GLenum rt, GLuint rb) {
    g_rt->backend->procs().glFramebufferRenderbuffer(t, a, rt, rb);
}
GLenum rt_glCheckFramebufferStatus(GLenum t) { return g_rt->backend->procs().glCheckFramebufferStatus(t); }
void rt_glBlitFramebuffer(
    GLint sx0, GLint sy0, GLint sx1, GLint sy1,
    GLint dx0, GLint dy0, GLint dx1, GLint dy1,
    GLbitfield mask, GLenum filter) {
    g_rt->backend->procs().glBlitFramebuffer(sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, mask, filter);
}
void rt_glReadBuffer(GLenum src) { g_rt->backend->procs().glReadBuffer(src); }
void rt_glDrawBuffers(GLsizei n, const GLenum* bufs) {
    if (n > 0 && bufs != nullptr) { g_rt->backend->procs().glDrawBuffers(n, bufs); }
}
void rt_glInvalidateFramebuffer(GLenum t, GLsizei n, const GLenum* a) {
    if (n > 0 && a != nullptr) { g_rt->backend->procs().glInvalidateFramebuffer(t, n, a); }
}
void rt_glGenRenderbuffers(GLsizei n, GLuint* r) {
    if (n > 0 && r != nullptr) { g_rt->backend->procs().glGenRenderbuffers(n, r); }
}
void rt_glDeleteRenderbuffers(GLsizei n, const GLuint* r) {
    if (n > 0 && r != nullptr) { g_rt->backend->procs().glDeleteRenderbuffers(n, r); }
}
void rt_glBindRenderbuffer(GLenum t, GLuint r) { g_rt->backend->procs().glBindRenderbuffer(t, r); }
void rt_glRenderbufferStorage(GLenum t, GLenum fmt, GLsizei w, GLsizei h) {
    g_rt->backend->procs().glRenderbufferStorage(t, fmt, w, h);
}
void rt_glRenderbufferStorageMultisample(GLenum t, GLsizei s, GLenum fmt, GLsizei w, GLsizei h) {
    g_rt->backend->procs().glRenderbufferStorageMultisample(t, s, fmt, w, h);
}
void rt_glReadPixelsBuf(
    GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, GLvoid* pixels, uint32_t dataBytes) {
    if (pixels == nullptr ||
        !validate_gl_pixel_transfer_bounds(w, h, fmt, type, dataBytes, /*is_pack=*/true)) {
        return;
    }
    g_rt->backend->procs().glReadPixels(x, y, w, h, fmt, type, pixels);
    g_rt->backend->note_sw_lock_readback();
}
void rt_glEGLImageTargetTexture2DOES(GLenum target, uint32_t image) {
    if (!g_rt->group->owned_images.contains(image)) {
        return;
    }
    QivEglImageKHR img = resolve_egl_image_releasing_lock(image);
    if (img != nullptr) {
        g_rt->backend->procs().glEGLImageTargetTexture2DOES(target, img);
    }
}
void rt_glEGLImageTargetRenderbufferStorageOES(GLenum target, uint32_t image) {
    if (!g_rt->group->owned_images.contains(image)) {
        return;
    }
    QivEglImageKHR img = resolve_egl_image_releasing_lock(image);
    if (img != nullptr) {
        g_rt->backend->procs().glEGLImageTargetRenderbufferStorageOES(target, img);
    }
}

void rt_glClearBufferfvBuf(GLenum buffer, GLint drawbuffer, GLsizei count, const GLfloat* value) {
    if (g_rt->bound_context == 0u || count <= 0 || value == nullptr) { return; }
    GLfloat tmp[4]{0.0f, 0.0f, 0.0f, 0.0f};
    const size_t n = std::min<size_t>(static_cast<size_t>(count), 4u);
    std::memcpy(tmp, value, n * sizeof(GLfloat));
    g_rt->backend->procs().glClearBufferfv(buffer, drawbuffer, tmp);
}
void rt_glClearBufferivBuf(GLenum buffer, GLint drawbuffer, GLsizei count, const GLint* value) {
    if (g_rt->bound_context == 0u || count <= 0 || value == nullptr) { return; }
    GLint tmp[4]{0, 0, 0, 0};
    const size_t n = std::min<size_t>(static_cast<size_t>(count), 4u);
    std::memcpy(tmp, value, n * sizeof(GLint));
    g_rt->backend->procs().glClearBufferiv(buffer, drawbuffer, tmp);
}
void rt_glClearBufferuivBuf(GLenum buffer, GLint drawbuffer, GLsizei count, const GLuint* value) {
    if (g_rt->bound_context == 0u || count <= 0 || value == nullptr) { return; }
    GLuint tmp[4]{0u, 0u, 0u, 0u};
    const size_t n = std::min<size_t>(static_cast<size_t>(count), 4u);
    std::memcpy(tmp, value, n * sizeof(GLuint));
    g_rt->backend->procs().glClearBufferuiv(buffer, drawbuffer, tmp);
}
void rt_glClearBufferfi(GLenum buffer, GLint drawbuffer, GLfloat depth, GLint stencil) {
    if (g_rt->bound_context == 0u) { return; }
    g_rt->backend->procs().glClearBufferfi(buffer, drawbuffer, depth, stencil);
}

void rt_glUniform1ui(GLint loc, GLuint v0) { g_rt->backend->procs().glUniform1ui(loc, v0); }
void rt_glUniform2ui(GLint loc, GLuint v0, GLuint v1) { g_rt->backend->procs().glUniform2ui(loc, v0, v1); }
void rt_glUniform3ui(GLint loc, GLuint v0, GLuint v1, GLuint v2) { g_rt->backend->procs().glUniform3ui(loc, v0, v1, v2); }
void rt_glUniform4ui(GLint loc, GLuint v0, GLuint v1, GLuint v2, GLuint v3) { g_rt->backend->procs().glUniform4ui(loc, v0, v1, v2, v3); }
void rt_glUniform1uiv(GLint loc, GLsizei count, const GLuint* val) {
    if (count > 0 && val != nullptr) { g_rt->backend->procs().glUniform1uiv(loc, count, val); }
}
void rt_glUniform2uiv(GLint loc, GLsizei count, const GLuint* val) {
    if (count > 0 && val != nullptr) { g_rt->backend->procs().glUniform2uiv(loc, count, val); }
}
void rt_glUniform3uiv(GLint loc, GLsizei count, const GLuint* val) {
    if (count > 0 && val != nullptr) { g_rt->backend->procs().glUniform3uiv(loc, count, val); }
}
void rt_glUniform4uiv(GLint loc, GLsizei count, const GLuint* val) {
    if (count > 0 && val != nullptr) { g_rt->backend->procs().glUniform4uiv(loc, count, val); }
}
void rt_glUniformMatrix2x3fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat* val) {
    if (count > 0 && val != nullptr) { g_rt->backend->procs().glUniformMatrix2x3fv(loc, count, transpose, val); }
}
void rt_glUniformMatrix3x2fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat* val) {
    if (count > 0 && val != nullptr) { g_rt->backend->procs().glUniformMatrix3x2fv(loc, count, transpose, val); }
}
void rt_glUniformMatrix2x4fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat* val) {
    if (count > 0 && val != nullptr) { g_rt->backend->procs().glUniformMatrix2x4fv(loc, count, transpose, val); }
}
void rt_glUniformMatrix4x2fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat* val) {
    if (count > 0 && val != nullptr) { g_rt->backend->procs().glUniformMatrix4x2fv(loc, count, transpose, val); }
}
void rt_glUniformMatrix3x4fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat* val) {
    if (count > 0 && val != nullptr) { g_rt->backend->procs().glUniformMatrix3x4fv(loc, count, transpose, val); }
}
void rt_glUniformMatrix4x3fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat* val) {
    if (count > 0 && val != nullptr) { g_rt->backend->procs().glUniformMatrix4x3fv(loc, count, transpose, val); }
}

void rt_glTexStorage3D(GLenum t, GLsizei lv, GLenum fmt, GLsizei w, GLsizei h, GLsizei d) {
    g_rt->backend->procs().glTexStorage3D(t, lv, fmt, w, h, d);
}
void rt_glTexImage3DBuf(
    GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLsizei depth,
    GLint border, GLenum format, GLenum type, const GLvoid* pixels, uint32_t dataBytes) {
    if (g_rt->bound_context == 0u || width < 0 || height < 0 || depth < 0) {
        return;
    }
    if (dataBytes > 0u) {
        if (pixels == nullptr ||
            !validate_gl_pixel_transfer_3d_bounds(width, height, depth, format, type, dataBytes)) {
            return;
        }
    }
    g_rt->backend->procs().glTexImage3D(
        target, level, internalformat, width, height, depth, border, format, type,
        (dataBytes > 0u ? pixels : nullptr));
}
void rt_glTexSubImage3DBuf(
    GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint zoffset,
    GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLenum type,
    const GLvoid* pixels, uint32_t dataBytes) {
    if (dataBytes == 0u || pixels == nullptr ||
        !validate_gl_pixel_transfer_3d_bounds(width, height, depth, format, type, dataBytes)) {
        return;
    }
    g_rt->backend->procs().glTexSubImage3D(
        target, level, xoffset, yoffset, zoffset, width, height, depth, format, type, pixels);
}
void rt_glCompressedTexImage3D(
    GLenum t, GLint lv, GLenum fmt, GLsizei w, GLsizei h, GLsizei d, GLint b, GLsizei sz, const GLvoid* data) {
    if (g_rt->bound_context == 0u || w <= 0 || h <= 0 || d <= 0 || sz < 0 || data == nullptr ||
        (g_rt->bound_gl_major >= 3u && has_bound_buffer(kGlPixelUnpackBufferBinding))) {
        return;
    }
    g_rt->backend->procs().glCompressedTexImage3D(t, lv, fmt, w, h, d, b, sz, data);
}
void rt_glCompressedTexSubImage3D(
    GLenum t, GLint lv, GLint xo, GLint yo, GLint zo, GLsizei w, GLsizei h, GLsizei d,
    GLenum fmt, GLsizei sz, const GLvoid* data) {
    if (g_rt->bound_context == 0u || xo < 0 || yo < 0 || zo < 0 ||
        w <= 0 || h <= 0 || d <= 0 || sz < 0 || data == nullptr ||
        (g_rt->bound_gl_major >= 3u && has_bound_buffer(kGlPixelUnpackBufferBinding))) {
        return;
    }
    g_rt->backend->procs().glCompressedTexSubImage3D(t, lv, xo, yo, zo, w, h, d, fmt, sz, data);
}
void rt_glCopyTexSubImage3D(
    GLenum t, GLint lv, GLint xo, GLint yo, GLint zo, GLint x, GLint y, GLsizei w, GLsizei h) {
    g_rt->backend->procs().glCopyTexSubImage3D(t, lv, xo, yo, zo, x, y, w, h);
}
void rt_glFramebufferTextureLayer(GLenum t, GLenum a, GLuint tex, GLint lv, GLint layer) {
    g_rt->backend->procs().glFramebufferTextureLayer(t, a, tex, lv, layer);
}

void rt_glTexImage2DOffset(
    GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height,
    GLint border, GLenum format, GLenum type, GLuint offset) {
    if (g_rt->bound_gl_major < 3u || !has_bound_buffer(kGlPixelUnpackBufferBinding)) {
        return;
    }
    g_rt->backend->procs().glTexImage2D(
        target, level, internalformat, width, height, border, format, type,
        reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)));
}
void rt_glTexSubImage2DOffset(
    GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height,
    GLenum format, GLenum type, GLuint offset) {
    if (g_rt->bound_gl_major < 3u || !has_bound_buffer(kGlPixelUnpackBufferBinding)) {
        return;
    }
    g_rt->backend->procs().glTexSubImage2D(
        target, level, xoffset, yoffset, width, height, format, type,
        reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)));
}
void rt_glTexImage3DOffset(
    GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLsizei depth,
    GLint border, GLenum format, GLenum type, GLuint offset) {
    if (g_rt->bound_gl_major < 3u || !has_bound_buffer(kGlPixelUnpackBufferBinding)) {
        return;
    }
    g_rt->backend->procs().glTexImage3D(
        target, level, internalformat, width, height, depth, border, format, type,
        reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)));
}
void rt_glTexSubImage3DOffset(
    GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint zoffset,
    GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLenum type, GLuint offset) {
    if (g_rt->bound_gl_major < 3u || !has_bound_buffer(kGlPixelUnpackBufferBinding)) {
        return;
    }
    g_rt->backend->procs().glTexSubImage3D(
        target, level, xoffset, yoffset, zoffset, width, height, depth, format, type,
        reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)));
}
void rt_glCompressedTexImage2DOffset(
    GLenum t, GLint lv, GLenum fmt, GLsizei w, GLsizei h, GLint b, GLsizei sz, GLuint offset) {
    if (g_rt->bound_gl_major < 3u || sz < 0 || !has_bound_buffer(kGlPixelUnpackBufferBinding)) {
        return;
    }
    g_rt->backend->procs().glCompressedTexImage2D(
        t, lv, fmt, w, h, b, sz, reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)));
}
void rt_glCompressedTexSubImage2DOffset(
    GLenum t, GLint lv, GLint xo, GLint yo, GLsizei w, GLsizei h, GLenum fmt, GLsizei sz, GLuint offset) {
    if (g_rt->bound_gl_major < 3u || sz < 0 || !has_bound_buffer(kGlPixelUnpackBufferBinding)) {
        return;
    }
    g_rt->backend->procs().glCompressedTexSubImage2D(
        t, lv, xo, yo, w, h, fmt, sz, reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)));
}
void rt_glReadPixelsOffset(
    GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, GLuint offset) {
    if (g_rt->bound_gl_major < 3u || !has_bound_buffer(kGlPixelPackBufferBinding)) {
        return;
    }
    g_rt->backend->procs().glReadPixels(
        x, y, w, h, fmt, type, reinterpret_cast<void*>(static_cast<uintptr_t>(offset)));
}

void rt_glSampleCoverage(GLfloat val, GLboolean inv) { g_rt->backend->procs().glSampleCoverage(val, inv); }
void rt_glValidateProgram(GLuint prog) { g_rt->backend->procs().glValidateProgram(prog); }
GLint rt_glGetFragDataLocation(GLuint prog, const GLchar* name) {
    return (name != nullptr) ? g_rt->backend->procs().glGetFragDataLocation(prog, name) : -1;
}
void rt_glGetIntegeri_vBuf(GLenum target, GLuint index, GLsizei count, GLint* data) {
    if (count <= 0 || data == nullptr || g_rt->bound_context == 0u) { return; }
    GLint scratch[16]{};
    g_rt->backend->procs().glGetIntegeri_v(target, index, scratch);
    std::memcpy(data, scratch, std::min<size_t>(static_cast<size_t>(count), 16u) * sizeof(GLint));
}
void rt_glGetInteger64vBuf(GLenum pname, GLsizei count, GLint64* data) {
    if (count <= 0 || data == nullptr || g_rt->bound_context == 0u) { return; }
    const size_t n = static_cast<size_t>(count);
    std::vector<GLint64> scratch(std::max<size_t>(n, 16u), 0);
    g_rt->backend->procs().glGetInteger64v(pname, scratch.data());
    std::memcpy(data, scratch.data(), n * sizeof(GLint64));
}
void rt_glGetInteger64i_vBuf(GLenum target, GLuint index, GLsizei count, GLint64* data) {
    if (count <= 0 || data == nullptr || g_rt->bound_context == 0u) { return; }
    GLint64 scratch[16]{};
    g_rt->backend->procs().glGetInteger64i_v(target, index, scratch);
    std::memcpy(data, scratch, std::min<size_t>(static_cast<size_t>(count), 16u) * sizeof(GLint64));
}
void rt_glGetActiveAttribBuf(
    GLuint program, GLuint index, GLsizei bufSize, GLsizei* length, GLint* size, GLenum* type, GLchar* name) {
    if (bufSize < 0 || g_rt->bound_context == 0u) { return; }
    GLsizei tmp_len = 0;
    GLint tmp_sz = 0;
    GLenum tmp_type = 0u;
    const GLsizei safe_sz = (name != nullptr) ? bufSize : 0;
    g_rt->backend->procs().glGetActiveAttrib(
        program, index, safe_sz, &tmp_len, &tmp_sz, &tmp_type, name);
    if (length != nullptr) { *length = tmp_len; }
    if (size != nullptr) { *size = tmp_sz; }
    if (type != nullptr) { *type = tmp_type; }
}
void rt_glGetActiveUniformBuf(
    GLuint program, GLuint index, GLsizei bufSize, GLsizei* length, GLint* size, GLenum* type, GLchar* name) {
    if (bufSize < 0 || g_rt->bound_context == 0u) { return; }
    GLsizei tmp_len = 0;
    GLint tmp_sz = 0;
    GLenum tmp_type = 0u;
    const GLsizei safe_sz = (name != nullptr) ? bufSize : 0;
    g_rt->backend->procs().glGetActiveUniform(
        program, index, safe_sz, &tmp_len, &tmp_sz, &tmp_type, name);
    if (length != nullptr) { *length = tmp_len; }
    if (size != nullptr) { *size = tmp_sz; }
    if (type != nullptr) { *type = tmp_type; }
}
void rt_glGetActiveUniformBlockNameBuf(
    GLuint program, GLuint uniformBlockIndex, GLsizei bufSize, GLsizei* length, GLchar* uniformBlockName) {
    if (bufSize < 0 || g_rt->bound_context == 0u) { return; }
    const GLsizei safe_sz = (uniformBlockName != nullptr) ? bufSize : 0;
    g_rt->backend->procs().glGetActiveUniformBlockName(
        program, uniformBlockIndex, safe_sz, length, uniformBlockName);
}
void rt_glGetActiveUniformBlockivBuf(
    GLuint program, GLuint uniformBlockIndex, GLenum pname, GLsizei count, GLint* params) {
    if (count <= 0 || params == nullptr || g_rt->bound_context == 0u) { return; }
    const size_t n = static_cast<size_t>(count);
    std::vector<GLint> scratch(std::max<size_t>(n, 64u), 0);
    g_rt->backend->procs().glGetActiveUniformBlockiv(program, uniformBlockIndex, pname, scratch.data());
    std::memcpy(params, scratch.data(), n * sizeof(GLint));
}
void rt_glGetActiveUniformsiv(
    GLuint program, GLsizei uniformCount, const GLuint* uniformIndices, GLenum pname, GLint* params) {
    if (uniformCount <= 0 || uniformIndices == nullptr || params == nullptr || g_rt->bound_context == 0u) {
        return;
    }
    g_rt->backend->procs().glGetActiveUniformsiv(program, uniformCount, uniformIndices, pname, params);
}
void rt_glGetTexParameterivBuf(GLenum target, GLenum pname, GLsizei count, GLint* params) {
    if (count <= 0 || params == nullptr || g_rt->bound_context == 0u) { return; }
    GLint scratch[16]{};
    g_rt->backend->procs().glGetTexParameteriv(target, pname, scratch);
    std::memcpy(params, scratch, std::min<size_t>(static_cast<size_t>(count), 16u) * sizeof(GLint));
}
void rt_glGetTexParameterfvBuf(GLenum target, GLenum pname, GLsizei count, GLfloat* params) {
    if (count <= 0 || params == nullptr || g_rt->bound_context == 0u) { return; }
    GLfloat scratch[16]{};
    g_rt->backend->procs().glGetTexParameterfv(target, pname, scratch);
    std::memcpy(params, scratch, std::min<size_t>(static_cast<size_t>(count), 16u) * sizeof(GLfloat));
}
void rt_glGetSamplerParameterivBuf(GLuint sampler, GLenum pname, GLsizei count, GLint* params) {
    if (count <= 0 || params == nullptr || g_rt->bound_context == 0u) { return; }
    GLint scratch[16]{};
    g_rt->backend->procs().glGetSamplerParameteriv(sampler, pname, scratch);
    std::memcpy(params, scratch, std::min<size_t>(static_cast<size_t>(count), 16u) * sizeof(GLint));
}
void rt_glGetSamplerParameterfvBuf(GLuint sampler, GLenum pname, GLsizei count, GLfloat* params) {
    if (count <= 0 || params == nullptr || g_rt->bound_context == 0u) { return; }
    GLfloat scratch[16]{};
    g_rt->backend->procs().glGetSamplerParameterfv(sampler, pname, scratch);
    std::memcpy(params, scratch, std::min<size_t>(static_cast<size_t>(count), 16u) * sizeof(GLfloat));
}
void rt_glGetUniformfvBuf(GLuint program, GLint location, GLsizei count, GLfloat* params) {
    if (count <= 0 || params == nullptr || g_rt->bound_context == 0u) { return; }
    GLfloat scratch[16]{};
    g_rt->backend->procs().glGetUniformfv(program, location, scratch);
    std::memcpy(params, scratch, std::min<size_t>(static_cast<size_t>(count), 16u) * sizeof(GLfloat));
}
void rt_glGetUniformivBuf(GLuint program, GLint location, GLsizei count, GLint* params) {
    if (count <= 0 || params == nullptr || g_rt->bound_context == 0u) { return; }
    GLint scratch[16]{};
    g_rt->backend->procs().glGetUniformiv(program, location, scratch);
    std::memcpy(params, scratch, std::min<size_t>(static_cast<size_t>(count), 16u) * sizeof(GLint));
}
void rt_glGetUniformuivBuf(GLuint program, GLint location, GLsizei count, GLuint* params) {
    if (count <= 0 || params == nullptr || g_rt->bound_context == 0u) { return; }
    GLuint scratch[16]{};
    g_rt->backend->procs().glGetUniformuiv(program, location, scratch);
    std::memcpy(params, scratch, std::min<size_t>(static_cast<size_t>(count), 16u) * sizeof(GLuint));
}
void rt_glVertexAttribI4i(GLuint idx, GLint x, GLint y, GLint z, GLint w) {
    g_rt->backend->procs().glVertexAttribI4i(idx, x, y, z, w);
}
void rt_glVertexAttribI4ui(GLuint idx, GLuint x, GLuint y, GLuint z, GLuint w) {
    g_rt->backend->procs().glVertexAttribI4ui(idx, x, y, z, w);
}

// ---- OpenGL ES 3.1 / 3.2 host dispatch (all optional procs null-guarded; fail closed on ES 3.0) ----
constexpr GLenum kGlDrawIndirectBufferBinding = 0x8F43u;
constexpr GLenum kGlDispatchIndirectBufferBinding = 0x90EFu;
constexpr GLbitfield kGlMapReadBit = 0x0001u;
constexpr GLsizei kMaxInfoLogBufBytes = 65536;
constexpr GLsizei kMaxShaderSourceBytes = 4 * 1024 * 1024;
constexpr uint32_t kMaxBufferReadbackBytes = 512u * 1024u;

void rt_glDispatchCompute(GLuint gx, GLuint gy, GLuint gz) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glDispatchCompute != nullptr) {
        p.glDispatchCompute(gx, gy, gz);
    }
}
void rt_glDispatchComputeIndirect(GLintptr indirect) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && indirect >= 0 && p.glDispatchComputeIndirect != nullptr &&
        has_bound_buffer(kGlDispatchIndirectBufferBinding)) {
        p.glDispatchComputeIndirect(indirect);
    }
}
void rt_glMemoryBarrier(GLbitfield barriers) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glMemoryBarrier != nullptr) {
        p.glMemoryBarrier(barriers);
    }
}
void rt_glMemoryBarrierByRegion(GLbitfield barriers) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glMemoryBarrierByRegion != nullptr) {
        p.glMemoryBarrierByRegion(barriers);
    }
}
void rt_glDrawArraysIndirectOffset(GLenum mode, GLuint offset) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || p.glDrawArraysIndirect == nullptr ||
        !has_bound_buffer(kGlDrawIndirectBufferBinding) || !g_rt->all_enabled_attribs_have_vbo()) {
        return;
    }
    p.glDrawArraysIndirect(mode, reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)));
}
void rt_glDrawElementsIndirectOffset(GLenum mode, GLenum type, GLuint offset) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || p.glDrawElementsIndirect == nullptr ||
        !has_bound_buffer(kGlDrawIndirectBufferBinding) ||
        !has_bound_buffer(kGlElementArrayBufferBinding) ||
        !g_rt->all_enabled_attribs_have_vbo()) {
        return;
    }
    p.glDrawElementsIndirect(mode, type, reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)));
}
void rt_glBindVertexBuffer(GLuint bindingindex, GLuint buffer, GLintptr offset, GLsizei stride) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || offset < 0 || stride < 0 || p.glBindVertexBuffer == nullptr) {
        return;
    }
    if (bindingindex < 32u) {
        g_rt->current_vao().binding_vbo[bindingindex] = buffer;
    }
    p.glBindVertexBuffer(bindingindex, buffer, offset, stride);
}
void rt_glVertexAttribFormat(GLuint attribindex, GLint size, GLenum type, GLboolean normalized, GLuint relativeoffset) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glVertexAttribFormat != nullptr) {
        p.glVertexAttribFormat(attribindex, size, type, normalized, relativeoffset);
    }
}
void rt_glVertexAttribIFormat(GLuint attribindex, GLint size, GLenum type, GLuint relativeoffset) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glVertexAttribIFormat != nullptr) {
        p.glVertexAttribIFormat(attribindex, size, type, relativeoffset);
    }
}
void rt_glVertexAttribBinding(GLuint attribindex, GLuint bindingindex) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || p.glVertexAttribBinding == nullptr) {
        return;
    }
    if (attribindex < 32u) {
        g_rt->current_vao().attrib_binding[attribindex] = bindingindex;
    }
    p.glVertexAttribBinding(attribindex, bindingindex);
}
void rt_glVertexBindingDivisor(GLuint bindingindex, GLuint divisor) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glVertexBindingDivisor != nullptr) {
        p.glVertexBindingDivisor(bindingindex, divisor);
    }
}
void rt_glTexStorage2DMultisample(
    GLenum target, GLsizei samples, GLenum internalformat, GLsizei width, GLsizei height, GLboolean fixedsamplelocations) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && samples > 0 && width > 0 && height > 0 &&
        p.glTexStorage2DMultisample != nullptr) {
        p.glTexStorage2DMultisample(target, samples, internalformat, width, height, fixedsamplelocations);
    }
}
void rt_glGetMultisamplefvBuf(GLenum pname, GLuint index, GLsizei count, GLfloat* val) {
    if (count <= 0 || val == nullptr) { return; }
    std::memset(val, 0, static_cast<size_t>(count) * sizeof(GLfloat));
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || p.glGetMultisamplefv == nullptr) { return; }
    GLfloat scratch[16]{};
    p.glGetMultisamplefv(pname, index, scratch);
    std::memcpy(val, scratch, std::min<size_t>(static_cast<size_t>(count), 16u) * sizeof(GLfloat));
}
void rt_glSampleMaski(GLuint maskNumber, GLbitfield mask) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glSampleMaski != nullptr) {
        p.glSampleMaski(maskNumber, mask);
    }
}
void rt_glFramebufferParameteri(GLenum target, GLenum pname, GLint param) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glFramebufferParameteri != nullptr) {
        p.glFramebufferParameteri(target, pname, param);
    }
}
void rt_glGetFramebufferParameterivBuf(GLenum target, GLenum pname, GLsizei count, GLint* params) {
    if (count <= 0 || params == nullptr) { return; }
    std::memset(params, 0, static_cast<size_t>(count) * sizeof(GLint));
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || p.glGetFramebufferParameteriv == nullptr) { return; }
    GLint scratch[16]{};
    p.glGetFramebufferParameteriv(target, pname, scratch);
    std::memcpy(params, scratch, std::min<size_t>(static_cast<size_t>(count), 16u) * sizeof(GLint));
}
void rt_glBindImageTexture(
    GLuint unit, GLuint texture, GLint level, GLboolean layered, GLint layer, GLenum access, GLenum format) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glBindImageTexture != nullptr) {
        p.glBindImageTexture(unit, texture, level, layered, layer, access, format);
    }
}
void rt_glGetTexLevelParameterivBuf(GLenum target, GLint level, GLenum pname, GLsizei count, GLint* params) {
    if (count <= 0 || params == nullptr) { return; }
    std::memset(params, 0, static_cast<size_t>(count) * sizeof(GLint));
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || p.glGetTexLevelParameteriv == nullptr) { return; }
    GLint scratch[16]{};
    p.glGetTexLevelParameteriv(target, level, pname, scratch);
    std::memcpy(params, scratch, std::min<size_t>(static_cast<size_t>(count), 16u) * sizeof(GLint));
}
void rt_glGetTexLevelParameterfvBuf(GLenum target, GLint level, GLenum pname, GLsizei count, GLfloat* params) {
    if (count <= 0 || params == nullptr) { return; }
    std::memset(params, 0, static_cast<size_t>(count) * sizeof(GLfloat));
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || p.glGetTexLevelParameterfv == nullptr) { return; }
    GLfloat scratch[16]{};
    p.glGetTexLevelParameterfv(target, level, pname, scratch);
    std::memcpy(params, scratch, std::min<size_t>(static_cast<size_t>(count), 16u) * sizeof(GLfloat));
}
void rt_glGetProgramInterfaceivBuf(
    GLuint program, GLenum programInterface, GLenum pname, GLsizei count, GLint* params) {
    if (count <= 0 || params == nullptr) { return; }
    std::memset(params, 0, static_cast<size_t>(count) * sizeof(GLint));
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || p.glGetProgramInterfaceiv == nullptr) { return; }
    GLint scratch[16]{};
    p.glGetProgramInterfaceiv(program, programInterface, pname, scratch);
    std::memcpy(params, scratch, std::min<size_t>(static_cast<size_t>(count), 16u) * sizeof(GLint));
}
GLuint rt_glGetProgramResourceIndex(GLuint program, GLenum programInterface, const GLchar* name) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || name == nullptr || p.glGetProgramResourceIndex == nullptr) {
        return 0xFFFFFFFFu;
    }
    return p.glGetProgramResourceIndex(program, programInterface, name);
}
void rt_glGetProgramResourceNameBuf(
    GLuint program, GLenum programInterface, GLuint index, GLsizei bufSize, GLsizei* length, GLchar* name) {
    if (length != nullptr) { *length = 0; }
    if (name != nullptr && bufSize > 0 && static_cast<uint32_t>(bufSize) <= kMaxBufferReadbackBytes) {
        std::memset(name, 0, static_cast<size_t>(bufSize));
    }
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || bufSize < 0 || bufSize > kMaxInfoLogBufBytes ||
        p.glGetProgramResourceName == nullptr) {
        return;
    }
    const GLsizei safe_sz = (name != nullptr) ? bufSize : 0;
    p.glGetProgramResourceName(program, programInterface, index, safe_sz, length, name);
}
void rt_glGetProgramResourceivBuf(
    GLuint program, GLenum programInterface, GLuint index, GLsizei propCount,
    const GLenum* props, GLsizei bufSize, GLsizei* length, GLint* params) {
    if (length != nullptr) { *length = 0; }
    if (params != nullptr && bufSize > 0 &&
        static_cast<uint64_t>(bufSize) * sizeof(GLint) <= kMaxBufferReadbackBytes) {
        std::memset(params, 0, static_cast<size_t>(bufSize) * sizeof(GLint));
    }
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || propCount <= 0 || props == nullptr ||
        bufSize <= 0 || bufSize > kMaxInfoLogBufBytes || params == nullptr ||
        p.glGetProgramResourceiv == nullptr) {
        return;
    }
    p.glGetProgramResourceiv(program, programInterface, index, propCount, props, bufSize, length, params);
}
GLint rt_glGetProgramResourceLocation(GLuint program, GLenum programInterface, const GLchar* name) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || name == nullptr || p.glGetProgramResourceLocation == nullptr) {
        return -1;
    }
    return p.glGetProgramResourceLocation(program, programInterface, name);
}
void rt_glProgramParameteri(GLuint program, GLenum pname, GLint value) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glProgramParameteri != nullptr) {
        p.glProgramParameteri(program, pname, value);
    }
}
GLuint rt_glCreateShaderProgramString(GLenum type, const GLchar* str, GLsizei len) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || str == nullptr || len < 0 ||
        len > kMaxShaderSourceBytes || p.glCreateShaderProgramv == nullptr) {
        return 0u;
    }
    std::string nul_src(str, static_cast<size_t>(len));
    const GLchar* cstr = nul_src.c_str();
    return p.glCreateShaderProgramv(type, 1, &cstr);
}
void rt_glGenProgramPipelines(GLsizei n, GLuint* pipelines) {
    if (n <= 0 || pipelines == nullptr) { return; }
    std::memset(pipelines, 0, static_cast<size_t>(n) * sizeof(GLuint));
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glGenProgramPipelines != nullptr) {
        p.glGenProgramPipelines(n, pipelines);
    }
}
void rt_glDeleteProgramPipelines(GLsizei n, const GLuint* pipelines) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && n > 0 && pipelines != nullptr && p.glDeleteProgramPipelines != nullptr) {
        p.glDeleteProgramPipelines(n, pipelines);
    }
}
void rt_glBindProgramPipeline(GLuint pipeline) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glBindProgramPipeline != nullptr) {
        p.glBindProgramPipeline(pipeline);
    }
}
void rt_glUseProgramStages(GLuint pipeline, GLbitfield stages, GLuint program) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glUseProgramStages != nullptr) {
        p.glUseProgramStages(pipeline, stages, program);
    }
}
void rt_glActiveShaderProgram(GLuint pipeline, GLuint program) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glActiveShaderProgram != nullptr) {
        p.glActiveShaderProgram(pipeline, program);
    }
}
void rt_glValidateProgramPipeline(GLuint pipeline) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glValidateProgramPipeline != nullptr) {
        p.glValidateProgramPipeline(pipeline);
    }
}
void rt_glGetProgramPipelineivBuf(GLuint pipeline, GLenum pname, GLsizei count, GLint* params) {
    if (count <= 0 || params == nullptr) { return; }
    std::memset(params, 0, static_cast<size_t>(count) * sizeof(GLint));
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || p.glGetProgramPipelineiv == nullptr) { return; }
    GLint scratch[16]{};
    p.glGetProgramPipelineiv(pipeline, pname, scratch);
    std::memcpy(params, scratch, std::min<size_t>(static_cast<size_t>(count), 16u) * sizeof(GLint));
}
void rt_glGetProgramPipelineInfoLogBuf(GLuint pipeline, GLsizei bufSize, GLsizei* length, GLchar* infoLog) {
    if (length != nullptr) { *length = 0; }
    if (infoLog != nullptr && bufSize > 0 && static_cast<uint32_t>(bufSize) <= kMaxBufferReadbackBytes) {
        std::memset(infoLog, 0, static_cast<size_t>(bufSize));
    }
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || bufSize < 0 || bufSize > kMaxInfoLogBufBytes ||
        p.glGetProgramPipelineInfoLog == nullptr) {
        return;
    }
    const GLsizei safe_sz = (infoLog != nullptr) ? bufSize : 0;
    p.glGetProgramPipelineInfoLog(pipeline, safe_sz, length, infoLog);
}
void rt_glProgramUniform1iv(GLuint prog, GLint loc, GLsizei count, const GLint* val) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && count > 0 && val != nullptr && p.glProgramUniform1iv != nullptr) {
        p.glProgramUniform1iv(prog, loc, count, val);
    }
}
void rt_glProgramUniform2iv(GLuint prog, GLint loc, GLsizei count, const GLint* val) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && count > 0 && val != nullptr && p.glProgramUniform2iv != nullptr) {
        p.glProgramUniform2iv(prog, loc, count, val);
    }
}
void rt_glProgramUniform3iv(GLuint prog, GLint loc, GLsizei count, const GLint* val) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && count > 0 && val != nullptr && p.glProgramUniform3iv != nullptr) {
        p.glProgramUniform3iv(prog, loc, count, val);
    }
}
void rt_glProgramUniform4iv(GLuint prog, GLint loc, GLsizei count, const GLint* val) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && count > 0 && val != nullptr && p.glProgramUniform4iv != nullptr) {
        p.glProgramUniform4iv(prog, loc, count, val);
    }
}
void rt_glProgramUniform1uiv(GLuint prog, GLint loc, GLsizei count, const GLuint* val) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && count > 0 && val != nullptr && p.glProgramUniform1uiv != nullptr) {
        p.glProgramUniform1uiv(prog, loc, count, val);
    }
}
void rt_glProgramUniform2uiv(GLuint prog, GLint loc, GLsizei count, const GLuint* val) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && count > 0 && val != nullptr && p.glProgramUniform2uiv != nullptr) {
        p.glProgramUniform2uiv(prog, loc, count, val);
    }
}
void rt_glProgramUniform3uiv(GLuint prog, GLint loc, GLsizei count, const GLuint* val) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && count > 0 && val != nullptr && p.glProgramUniform3uiv != nullptr) {
        p.glProgramUniform3uiv(prog, loc, count, val);
    }
}
void rt_glProgramUniform4uiv(GLuint prog, GLint loc, GLsizei count, const GLuint* val) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && count > 0 && val != nullptr && p.glProgramUniform4uiv != nullptr) {
        p.glProgramUniform4uiv(prog, loc, count, val);
    }
}
void rt_glProgramUniform1fv(GLuint prog, GLint loc, GLsizei count, const GLfloat* val) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && count > 0 && val != nullptr && p.glProgramUniform1fv != nullptr) {
        p.glProgramUniform1fv(prog, loc, count, val);
    }
}
void rt_glProgramUniform2fv(GLuint prog, GLint loc, GLsizei count, const GLfloat* val) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && count > 0 && val != nullptr && p.glProgramUniform2fv != nullptr) {
        p.glProgramUniform2fv(prog, loc, count, val);
    }
}
void rt_glProgramUniform3fv(GLuint prog, GLint loc, GLsizei count, const GLfloat* val) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && count > 0 && val != nullptr && p.glProgramUniform3fv != nullptr) {
        p.glProgramUniform3fv(prog, loc, count, val);
    }
}
void rt_glProgramUniform4fv(GLuint prog, GLint loc, GLsizei count, const GLfloat* val) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && count > 0 && val != nullptr && p.glProgramUniform4fv != nullptr) {
        p.glProgramUniform4fv(prog, loc, count, val);
    }
}
void rt_glProgramUniformMatrix2fv(GLuint prog, GLint loc, GLsizei count, GLboolean tr, const GLfloat* val) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && count > 0 && val != nullptr && p.glProgramUniformMatrix2fv != nullptr) {
        p.glProgramUniformMatrix2fv(prog, loc, count, tr, val);
    }
}
void rt_glProgramUniformMatrix3fv(GLuint prog, GLint loc, GLsizei count, GLboolean tr, const GLfloat* val) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && count > 0 && val != nullptr && p.glProgramUniformMatrix3fv != nullptr) {
        p.glProgramUniformMatrix3fv(prog, loc, count, tr, val);
    }
}
void rt_glProgramUniformMatrix4fv(GLuint prog, GLint loc, GLsizei count, GLboolean tr, const GLfloat* val) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && count > 0 && val != nullptr && p.glProgramUniformMatrix4fv != nullptr) {
        p.glProgramUniformMatrix4fv(prog, loc, count, tr, val);
    }
}
void rt_glProgramUniformMatrix2x3fv(GLuint prog, GLint loc, GLsizei count, GLboolean tr, const GLfloat* val) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && count > 0 && val != nullptr && p.glProgramUniformMatrix2x3fv != nullptr) {
        p.glProgramUniformMatrix2x3fv(prog, loc, count, tr, val);
    }
}
void rt_glProgramUniformMatrix3x2fv(GLuint prog, GLint loc, GLsizei count, GLboolean tr, const GLfloat* val) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && count > 0 && val != nullptr && p.glProgramUniformMatrix3x2fv != nullptr) {
        p.glProgramUniformMatrix3x2fv(prog, loc, count, tr, val);
    }
}
void rt_glProgramUniformMatrix2x4fv(GLuint prog, GLint loc, GLsizei count, GLboolean tr, const GLfloat* val) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && count > 0 && val != nullptr && p.glProgramUniformMatrix2x4fv != nullptr) {
        p.glProgramUniformMatrix2x4fv(prog, loc, count, tr, val);
    }
}
void rt_glProgramUniformMatrix4x2fv(GLuint prog, GLint loc, GLsizei count, GLboolean tr, const GLfloat* val) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && count > 0 && val != nullptr && p.glProgramUniformMatrix4x2fv != nullptr) {
        p.glProgramUniformMatrix4x2fv(prog, loc, count, tr, val);
    }
}
void rt_glProgramUniformMatrix3x4fv(GLuint prog, GLint loc, GLsizei count, GLboolean tr, const GLfloat* val) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && count > 0 && val != nullptr && p.glProgramUniformMatrix3x4fv != nullptr) {
        p.glProgramUniformMatrix3x4fv(prog, loc, count, tr, val);
    }
}
void rt_glProgramUniformMatrix4x3fv(GLuint prog, GLint loc, GLsizei count, GLboolean tr, const GLfloat* val) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && count > 0 && val != nullptr && p.glProgramUniformMatrix4x3fv != nullptr) {
        p.glProgramUniformMatrix4x3fv(prog, loc, count, tr, val);
    }
}
void rt_glGetBooleani_vBuf(GLenum target, GLuint index, GLsizei count, GLboolean* data) {
    if (count <= 0 || data == nullptr) { return; }
    std::memset(data, 0, static_cast<size_t>(count) * sizeof(GLboolean));
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || p.glGetBooleani_v == nullptr) { return; }
    GLboolean scratch[16]{};
    p.glGetBooleani_v(target, index, scratch);
    std::memcpy(data, scratch, std::min<size_t>(static_cast<size_t>(count), 16u) * sizeof(GLboolean));
}
void rt_glGetInternalformativBuf(
    GLenum target, GLenum internalformat, GLenum pname, GLsizei count, GLint* params) {
    if (count <= 0 || params == nullptr) { return; }
    const GLsizei safe_count = std::min<GLsizei>(count, 4096);
    std::memset(params, 0, static_cast<size_t>(count) * sizeof(GLint));
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || p.glGetInternalformativ == nullptr) { return; }
    p.glGetInternalformativ(target, internalformat, pname, safe_count, params);
}
GLboolean rt_glGetBufferSubDataBuf(GLenum target, GLintptr offset, uint32_t dataBytes, GLvoid* data) {
    if (data != nullptr && dataBytes > 0u && dataBytes <= kMaxBufferReadbackBytes) {
        std::memset(data, 0, dataBytes);
    }
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || offset < 0 || dataBytes == 0u ||
        dataBytes > kMaxBufferReadbackBytes || data == nullptr ||
        p.glMapBufferRange == nullptr || p.glUnmapBuffer == nullptr) {
        return 0u;
    }
    void* mapped = p.glMapBufferRange(
        target, offset, static_cast<GLsizeiptr>(dataBytes), kGlMapReadBit);
    if (mapped == nullptr) {
        return 0u;
    }
    std::memcpy(data, mapped, dataBytes);
    (void)p.glUnmapBuffer(target);
    return 1u;
}

void rt_glCopyImageSubData(
    GLuint srcName, GLenum srcTarget, GLint srcLevel, GLint srcX, GLint srcY, GLint srcZ,
    GLuint dstName, GLenum dstTarget, GLint dstLevel, GLint dstX, GLint dstY, GLint dstZ,
    GLsizei srcWidth, GLsizei srcHeight, GLsizei srcDepth) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && srcWidth >= 0 && srcHeight >= 0 && srcDepth >= 0 &&
        p.glCopyImageSubData != nullptr) {
        p.glCopyImageSubData(
            srcName, srcTarget, srcLevel, srcX, srcY, srcZ,
            dstName, dstTarget, dstLevel, dstX, dstY, dstZ,
            srcWidth, srcHeight, srcDepth);
    }
}
void rt_glDrawElementsBaseVertexOffset(
    GLenum mode, GLsizei count, GLenum type, GLuint offset, GLint basevertex) {
    const auto& p = g_rt->backend->procs();
    if (count <= 0 || p.glDrawElementsBaseVertex == nullptr ||
        !has_bound_buffer(kGlElementArrayBufferBinding) ||
        !g_rt->all_enabled_attribs_have_vbo()) {
        return;
    }
    p.glDrawElementsBaseVertex(
        mode, count, type, reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)), basevertex);
}
void rt_glDrawRangeElementsBaseVertexOffset(
    GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, GLuint offset, GLint basevertex) {
    const auto& p = g_rt->backend->procs();
    if (count <= 0 || p.glDrawRangeElementsBaseVertex == nullptr ||
        !has_bound_buffer(kGlElementArrayBufferBinding) ||
        !g_rt->all_enabled_attribs_have_vbo()) {
        return;
    }
    p.glDrawRangeElementsBaseVertex(
        mode, start, end, count, type, reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)), basevertex);
}
void rt_glDrawElementsInstancedBaseVertexOffset(
    GLenum mode, GLsizei count, GLenum type, GLuint offset, GLsizei instancecount, GLint basevertex) {
    const auto& p = g_rt->backend->procs();
    if (count <= 0 || instancecount <= 0 || p.glDrawElementsInstancedBaseVertex == nullptr ||
        !has_bound_buffer(kGlElementArrayBufferBinding) ||
        !g_rt->all_enabled_attribs_have_vbo()) {
        return;
    }
    p.glDrawElementsInstancedBaseVertex(
        mode, count, type, reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)), instancecount, basevertex);
}
void rt_glBlendBarrier() {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glBlendBarrier != nullptr) { p.glBlendBarrier(); }
}
void rt_glEnablei(GLenum target, GLuint index) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glEnablei != nullptr) { p.glEnablei(target, index); }
}
void rt_glDisablei(GLenum target, GLuint index) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glDisablei != nullptr) { p.glDisablei(target, index); }
}
GLboolean rt_glIsEnabledi(GLenum target, GLuint index) {
    const auto& p = g_rt->backend->procs();
    return (g_rt->bound_context != 0u && p.glIsEnabledi != nullptr) ? p.glIsEnabledi(target, index) : 0u;
}
void rt_glBlendEquationi(GLuint buf, GLenum mode) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glBlendEquationi != nullptr) { p.glBlendEquationi(buf, mode); }
}
void rt_glBlendEquationSeparatei(GLuint buf, GLenum modeRGB, GLenum modeAlpha) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glBlendEquationSeparatei != nullptr) {
        p.glBlendEquationSeparatei(buf, modeRGB, modeAlpha);
    }
}
void rt_glBlendFunci(GLuint buf, GLenum src, GLenum dst) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glBlendFunci != nullptr) { p.glBlendFunci(buf, src, dst); }
}
void rt_glBlendFuncSeparatei(GLuint buf, GLenum srcRGB, GLenum dstRGB, GLenum srcAlpha, GLenum dstAlpha) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glBlendFuncSeparatei != nullptr) {
        p.glBlendFuncSeparatei(buf, srcRGB, dstRGB, srcAlpha, dstAlpha);
    }
}
void rt_glColorMaski(GLuint index, GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glColorMaski != nullptr) { p.glColorMaski(index, r, g, b, a); }
}
void rt_glFramebufferTexture(GLenum target, GLenum attachment, GLuint texture, GLint level) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glFramebufferTexture != nullptr) {
        p.glFramebufferTexture(target, attachment, texture, level);
    }
}
void rt_glPatchParameteri(GLenum pname, GLint value) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glPatchParameteri != nullptr) { p.glPatchParameteri(pname, value); }
}
void rt_glPrimitiveBoundingBox(
    GLfloat minX, GLfloat minY, GLfloat minZ, GLfloat minW,
    GLfloat maxX, GLfloat maxY, GLfloat maxZ, GLfloat maxW) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glPrimitiveBoundingBox != nullptr) {
        p.glPrimitiveBoundingBox(minX, minY, minZ, minW, maxX, maxY, maxZ, maxW);
    }
}
void rt_glMinSampleShading(GLfloat value) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glMinSampleShading != nullptr) { p.glMinSampleShading(value); }
}
void rt_glTexBuffer(GLenum target, GLenum internalformat, GLuint buffer) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && p.glTexBuffer != nullptr) {
        p.glTexBuffer(target, internalformat, buffer);
    }
}
void rt_glTexBufferRange(
    GLenum target, GLenum internalformat, GLuint buffer, GLintptr offset, GLsizeiptr size) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && offset >= 0 && size >= 0 && p.glTexBufferRange != nullptr) {
        p.glTexBufferRange(target, internalformat, buffer, offset, size);
    }
}
void rt_glTexStorage3DMultisample(
    GLenum target, GLsizei samples, GLenum internalformat,
    GLsizei width, GLsizei height, GLsizei depth, GLboolean fixedsamplelocations) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context != 0u && samples > 0 && width > 0 && height > 0 && depth > 0 &&
        p.glTexStorage3DMultisample != nullptr) {
        p.glTexStorage3DMultisample(target, samples, internalformat, width, height, depth, fixedsamplelocations);
    }
}
void rt_glTexParameterivBuf(GLenum target, GLenum pname, GLsizei count, const GLint* params) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || count <= 0 || params == nullptr || p.glTexParameteriv == nullptr) { return; }
    GLint tmp[4]{};
    std::memcpy(tmp, params, std::min<size_t>(static_cast<size_t>(count), 4u) * sizeof(GLint));
    p.glTexParameteriv(target, pname, tmp);
}
void rt_glTexParameterfvBuf(GLenum target, GLenum pname, GLsizei count, const GLfloat* params) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || count <= 0 || params == nullptr || p.glTexParameterfv == nullptr) { return; }
    GLfloat tmp[4]{};
    std::memcpy(tmp, params, std::min<size_t>(static_cast<size_t>(count), 4u) * sizeof(GLfloat));
    p.glTexParameterfv(target, pname, tmp);
}
void rt_glTexParameterIivBuf(GLenum target, GLenum pname, GLsizei count, const GLint* params) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || count <= 0 || params == nullptr || p.glTexParameterIiv == nullptr) { return; }
    GLint tmp[4]{};
    std::memcpy(tmp, params, std::min<size_t>(static_cast<size_t>(count), 4u) * sizeof(GLint));
    p.glTexParameterIiv(target, pname, tmp);
}
void rt_glTexParameterIuivBuf(GLenum target, GLenum pname, GLsizei count, const GLuint* params) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || count <= 0 || params == nullptr || p.glTexParameterIuiv == nullptr) { return; }
    GLuint tmp[4]{};
    std::memcpy(tmp, params, std::min<size_t>(static_cast<size_t>(count), 4u) * sizeof(GLuint));
    p.glTexParameterIuiv(target, pname, tmp);
}
void rt_glGetTexParameterIivBuf(GLenum target, GLenum pname, GLsizei count, GLint* params) {
    if (count <= 0 || params == nullptr) { return; }
    std::memset(params, 0, static_cast<size_t>(count) * sizeof(GLint));
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || p.glGetTexParameterIiv == nullptr) { return; }
    GLint scratch[16]{};
    p.glGetTexParameterIiv(target, pname, scratch);
    std::memcpy(params, scratch, std::min<size_t>(static_cast<size_t>(count), 16u) * sizeof(GLint));
}
void rt_glGetTexParameterIuivBuf(GLenum target, GLenum pname, GLsizei count, GLuint* params) {
    if (count <= 0 || params == nullptr) { return; }
    std::memset(params, 0, static_cast<size_t>(count) * sizeof(GLuint));
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || p.glGetTexParameterIuiv == nullptr) { return; }
    GLuint scratch[16]{};
    p.glGetTexParameterIuiv(target, pname, scratch);
    std::memcpy(params, scratch, std::min<size_t>(static_cast<size_t>(count), 16u) * sizeof(GLuint));
}
void rt_glSamplerParameterivBuf(GLuint sampler, GLenum pname, GLsizei count, const GLint* params) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || count <= 0 || params == nullptr || p.glSamplerParameteriv == nullptr) { return; }
    GLint tmp[4]{};
    std::memcpy(tmp, params, std::min<size_t>(static_cast<size_t>(count), 4u) * sizeof(GLint));
    p.glSamplerParameteriv(sampler, pname, tmp);
}
void rt_glSamplerParameterfvBuf(GLuint sampler, GLenum pname, GLsizei count, const GLfloat* params) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || count <= 0 || params == nullptr || p.glSamplerParameterfv == nullptr) { return; }
    GLfloat tmp[4]{};
    std::memcpy(tmp, params, std::min<size_t>(static_cast<size_t>(count), 4u) * sizeof(GLfloat));
    p.glSamplerParameterfv(sampler, pname, tmp);
}
void rt_glSamplerParameterIivBuf(GLuint sampler, GLenum pname, GLsizei count, const GLint* params) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || count <= 0 || params == nullptr || p.glSamplerParameterIiv == nullptr) { return; }
    GLint tmp[4]{};
    std::memcpy(tmp, params, std::min<size_t>(static_cast<size_t>(count), 4u) * sizeof(GLint));
    p.glSamplerParameterIiv(sampler, pname, tmp);
}
void rt_glSamplerParameterIuivBuf(GLuint sampler, GLenum pname, GLsizei count, const GLuint* params) {
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || count <= 0 || params == nullptr || p.glSamplerParameterIuiv == nullptr) { return; }
    GLuint tmp[4]{};
    std::memcpy(tmp, params, std::min<size_t>(static_cast<size_t>(count), 4u) * sizeof(GLuint));
    p.glSamplerParameterIuiv(sampler, pname, tmp);
}
void rt_glGetSamplerParameterIivBuf(GLuint sampler, GLenum pname, GLsizei count, GLint* params) {
    if (count <= 0 || params == nullptr) { return; }
    std::memset(params, 0, static_cast<size_t>(count) * sizeof(GLint));
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || p.glGetSamplerParameterIiv == nullptr) { return; }
    GLint scratch[16]{};
    p.glGetSamplerParameterIiv(sampler, pname, scratch);
    std::memcpy(params, scratch, std::min<size_t>(static_cast<size_t>(count), 16u) * sizeof(GLint));
}
void rt_glGetSamplerParameterIuivBuf(GLuint sampler, GLenum pname, GLsizei count, GLuint* params) {
    if (count <= 0 || params == nullptr) { return; }
    std::memset(params, 0, static_cast<size_t>(count) * sizeof(GLuint));
    const auto& p = g_rt->backend->procs();
    if (g_rt->bound_context == 0u || p.glGetSamplerParameterIuiv == nullptr) { return; }
    GLuint scratch[16]{};
    p.glGetSamplerParameterIuiv(sampler, pname, scratch);
    std::memcpy(params, scratch, std::min<size_t>(static_cast<size_t>(count), 16u) * sizeof(GLuint));
}
GLenum rt_glGetGraphicsResetStatus() {
    const auto& p = g_rt->backend->procs();
    return (g_rt->bound_context != 0u && p.glGetGraphicsResetStatus != nullptr)
               ? p.glGetGraphicsResetStatus()
               : 0u;
}
void rt_glGetProgramivBuf(GLuint prog, GLenum pname, GLsizei count, GLint* params) {
    if (count <= 0 || params == nullptr) { return; }
    std::memset(params, 0, static_cast<size_t>(count) * sizeof(GLint));
    if (g_rt->bound_context == 0u) { return; }
    GLint scratch[16]{};
    g_rt->backend->procs().glGetProgramiv(prog, pname, scratch);
    std::memcpy(params, scratch, std::min<size_t>(static_cast<size_t>(count), 16u) * sizeof(GLint));
}

void bind_decoders(
    gfxstream::renderControl_qiv_decoder_context_t& rc,
    gfxstream::egl_qiv_decoder_context_t& egl,
    gfxstream::gles2_qiv_decoder_context_t& gl) noexcept {
    rc.rcGetRendererVersion = rt_rcGetRendererVersion;
    rc.rcCreateContext = rt_rcCreateContext;
    rc.rcDestroyContext = rt_rcDestroyContext;
    rc.rcCreateWindowSurface = rt_rcCreateWindowSurface;
    rc.rcDestroyWindowSurface = rt_rcDestroyWindowSurface;
    rc.rcCreateColorBuffer = rt_rcCreateColorBuffer;
    rc.rcDestroyColorBuffer = rt_rcDestroyColorBuffer;
    rc.rcSetWindowColorBuffer = rt_rcSetWindowColorBuffer;
    rc.rcMakeCurrent = rt_rcMakeCurrent;
    rc.rcFlushWindowColorBuffer = rt_rcFlushWindowColorBuffer;
    rc.rcOpenColorBuffer = rt_rcOpenColorBuffer;
    rc.rcCloseColorBuffer = rt_rcCloseColorBuffer;
    rc.rcUpdateColorBuffer = rt_rcUpdateColorBuffer;
    rc.rcReadColorBuffer = rt_rcReadColorBuffer;
    rc.rcPostColorBuffer = rt_rcPostColorBuffer;
    rc.rcCreateSync = rt_rcCreateSync;
    rc.rcClientWaitSync = rt_rcClientWaitSync;
    rc.rcDestroySync = rt_rcDestroySync;
    rc.rcCreateColorBufferQiv = rt_rcCreateColorBufferQiv;
    rc.rcOpenColorBufferQiv = rt_rcOpenColorBufferQiv;

    egl.eglQivInitialize = rt_eglQivInitialize;
    egl.eglQivChooseConfig = rt_eglQivChooseConfig;
    egl.eglQivGetConfigAttrib = rt_eglQivGetConfigAttrib;
    egl.eglQivTerminate = rt_eglQivTerminate;
    egl.eglQivCreateImageFromColorBuffer = rt_eglQivCreateImageFromColorBuffer;
    egl.eglQivCreateImageFromTexture2D = rt_eglQivCreateImageFromTexture2D;
    egl.eglQivDestroyImage = rt_eglQivDestroyImage;

    gl.glGetError = rt_glGetError;
    gl.glViewport = rt_glViewport;
    gl.glClearColor = rt_glClearColor;
    gl.glClear = rt_glClear;
    gl.glEnable = rt_glEnable;
    gl.glDisable = rt_glDisable;
    gl.glFlush = rt_glFlush;
    gl.glFinish = rt_glFinish;
    gl.glCreateShader = rt_glCreateShader;
    gl.glShaderString = rt_glShaderString;
    gl.glCompileShader = rt_glCompileShader;
    gl.glGetShaderiv = rt_glGetShaderiv;
    gl.glGetShaderInfoLog = rt_glGetShaderInfoLog;
    gl.glDeleteShader = rt_glDeleteShader;
    gl.glCreateProgram = rt_glCreateProgram;
    gl.glAttachShader = rt_glAttachShader;
    gl.glDetachShader = rt_glDetachShader;
    gl.glLinkProgram = rt_glLinkProgram;
    gl.glGetProgramiv = rt_glGetProgramiv;
    gl.glGetProgramInfoLog = rt_glGetProgramInfoLog;
    gl.glUseProgram = rt_glUseProgram;
    gl.glDeleteProgram = rt_glDeleteProgram;
    gl.glGetUniformLocation = rt_glGetUniformLocation;
    gl.glGetAttribLocation = rt_glGetAttribLocation;
    gl.glBindAttribLocation = rt_glBindAttribLocation;
    gl.glUniform1f = rt_glUniform1f;
    gl.glUniform1i = rt_glUniform1i;
    gl.glUniform2f = rt_glUniform2f;
    gl.glUniform3f = rt_glUniform3f;
    gl.glUniform4f = rt_glUniform4f;
    gl.glUniform1fv = rt_glUniform1fv;
    gl.glUniform2fv = rt_glUniform2fv;
    gl.glUniform3fv = rt_glUniform3fv;
    gl.glUniform4fv = rt_glUniform4fv;
    gl.glUniform1iv = rt_glUniform1iv;
    gl.glUniform2iv = rt_glUniform2iv;
    gl.glUniform3iv = rt_glUniform3iv;
    gl.glUniform4iv = rt_glUniform4iv;
    gl.glUniformMatrix2fv = rt_glUniformMatrix2fv;
    gl.glUniformMatrix3fv = rt_glUniformMatrix3fv;
    gl.glUniformMatrix4fv = rt_glUniformMatrix4fv;
    gl.glGetUniformBlockIndex = rt_glGetUniformBlockIndex;
    gl.glUniformBlockBinding = rt_glUniformBlockBinding;
    gl.glBindBufferBase = rt_glBindBufferBase;
    gl.glBindBufferRange = rt_glBindBufferRange;
    gl.glGenBuffers = rt_glGenBuffers;
    gl.glDeleteBuffers = rt_glDeleteBuffers;
    gl.glBindBuffer = rt_glBindBuffer;
    gl.glBufferData = rt_glBufferData;
    gl.glBufferSubData = rt_glBufferSubData;
    gl.glCopyBufferSubData = rt_glCopyBufferSubData;
    gl.glGenVertexArrays = rt_glGenVertexArrays;
    gl.glDeleteVertexArrays = rt_glDeleteVertexArrays;
    gl.glBindVertexArray = rt_glBindVertexArray;
    gl.glEnableVertexAttribArray = rt_glEnableVertexAttribArray;
    gl.glDisableVertexAttribArray = rt_glDisableVertexAttribArray;
    gl.glVertexAttribPointerOffset = rt_glVertexAttribPointerOffset;
    gl.glVertexAttribIPointerOffset = rt_glVertexAttribIPointerOffset;
    gl.glVertexAttribDivisor = rt_glVertexAttribDivisor;
    gl.glVertexAttrib4f = rt_glVertexAttrib4f;
    gl.glDrawArrays = rt_glDrawArrays;
    gl.glDrawElementsOffset = rt_glDrawElementsOffset;
    gl.glDrawArraysInstanced = rt_glDrawArraysInstanced;
    gl.glDrawElementsInstancedOffset = rt_glDrawElementsInstancedOffset;
    gl.glDrawRangeElementsOffset = rt_glDrawRangeElementsOffset;

    gl.glScissor = rt_glScissor;
    gl.glBlendFunc = rt_glBlendFunc;
    gl.glBlendFuncSeparate = rt_glBlendFuncSeparate;
    gl.glBlendEquation = rt_glBlendEquation;
    gl.glBlendEquationSeparate = rt_glBlendEquationSeparate;
    gl.glBlendColor = rt_glBlendColor;
    gl.glColorMask = rt_glColorMask;
    gl.glDepthFunc = rt_glDepthFunc;
    gl.glDepthMask = rt_glDepthMask;
    gl.glDepthRangef = rt_glDepthRangef;
    gl.glClearDepthf = rt_glClearDepthf;
    gl.glClearStencil = rt_glClearStencil;
    gl.glStencilFunc = rt_glStencilFunc;
    gl.glStencilFuncSeparate = rt_glStencilFuncSeparate;
    gl.glStencilOp = rt_glStencilOp;
    gl.glStencilOpSeparate = rt_glStencilOpSeparate;
    gl.glStencilMask = rt_glStencilMask;
    gl.glStencilMaskSeparate = rt_glStencilMaskSeparate;
    gl.glCullFace = rt_glCullFace;
    gl.glFrontFace = rt_glFrontFace;
    gl.glLineWidth = rt_glLineWidth;
    gl.glPolygonOffset = rt_glPolygonOffset;
    gl.glPixelStorei = rt_glPixelStorei;
    gl.glHint = rt_glHint;
    gl.glIsEnabled = rt_glIsEnabled;
    gl.glGetIntegervBuf = rt_glGetIntegervBuf;
    gl.glGetFloatvBuf = rt_glGetFloatvBuf;
    gl.glGetBooleanvBuf = rt_glGetBooleanvBuf;
    gl.glGetStringBuf = rt_glGetStringBuf;
    gl.glGetStringiBuf = rt_glGetStringiBuf;

    gl.glGenTextures = rt_glGenTextures;
    gl.glDeleteTextures = rt_glDeleteTextures;
    gl.glBindTexture = rt_glBindTexture;
    gl.glActiveTexture = rt_glActiveTexture;
    gl.glTexImage2DBuf = rt_glTexImage2DBuf;
    gl.glTexSubImage2DBuf = rt_glTexSubImage2DBuf;
    gl.glTexStorage2D = rt_glTexStorage2D;
    gl.glCompressedTexImage2D = rt_glCompressedTexImage2D;
    gl.glCompressedTexSubImage2D = rt_glCompressedTexSubImage2D;
    gl.glCopyTexImage2D = rt_glCopyTexImage2D;
    gl.glCopyTexSubImage2D = rt_glCopyTexSubImage2D;
    gl.glTexParameteri = rt_glTexParameteri;
    gl.glTexParameterf = rt_glTexParameterf;
    gl.glGenerateMipmap = rt_glGenerateMipmap;
    gl.glGenSamplers = rt_glGenSamplers;
    gl.glDeleteSamplers = rt_glDeleteSamplers;
    gl.glBindSampler = rt_glBindSampler;
    gl.glSamplerParameteri = rt_glSamplerParameteri;
    gl.glSamplerParameterf = rt_glSamplerParameterf;

    gl.glGenFramebuffers = rt_glGenFramebuffers;
    gl.glDeleteFramebuffers = rt_glDeleteFramebuffers;
    gl.glBindFramebuffer = rt_glBindFramebuffer;
    gl.glFramebufferTexture2D = rt_glFramebufferTexture2D;
    gl.glFramebufferRenderbuffer = rt_glFramebufferRenderbuffer;
    gl.glCheckFramebufferStatus = rt_glCheckFramebufferStatus;
    gl.glBlitFramebuffer = rt_glBlitFramebuffer;
    gl.glReadBuffer = rt_glReadBuffer;
    gl.glDrawBuffers = rt_glDrawBuffers;
    gl.glInvalidateFramebuffer = rt_glInvalidateFramebuffer;
    gl.glGenRenderbuffers = rt_glGenRenderbuffers;
    gl.glDeleteRenderbuffers = rt_glDeleteRenderbuffers;
    gl.glBindRenderbuffer = rt_glBindRenderbuffer;
    gl.glRenderbufferStorage = rt_glRenderbufferStorage;
    gl.glRenderbufferStorageMultisample = rt_glRenderbufferStorageMultisample;
    gl.glReadPixelsBuf = rt_glReadPixelsBuf;
    gl.glEGLImageTargetTexture2DOES = rt_glEGLImageTargetTexture2DOES;
    gl.glEGLImageTargetRenderbufferStorageOES = rt_glEGLImageTargetRenderbufferStorageOES;

    gl.glClearBufferfvBuf = rt_glClearBufferfvBuf;
    gl.glClearBufferivBuf = rt_glClearBufferivBuf;
    gl.glClearBufferuivBuf = rt_glClearBufferuivBuf;
    gl.glClearBufferfi = rt_glClearBufferfi;
    gl.glUniform1ui = rt_glUniform1ui;
    gl.glUniform2ui = rt_glUniform2ui;
    gl.glUniform3ui = rt_glUniform3ui;
    gl.glUniform4ui = rt_glUniform4ui;
    gl.glUniform1uiv = rt_glUniform1uiv;
    gl.glUniform2uiv = rt_glUniform2uiv;
    gl.glUniform3uiv = rt_glUniform3uiv;
    gl.glUniform4uiv = rt_glUniform4uiv;
    gl.glUniformMatrix2x3fv = rt_glUniformMatrix2x3fv;
    gl.glUniformMatrix3x2fv = rt_glUniformMatrix3x2fv;
    gl.glUniformMatrix2x4fv = rt_glUniformMatrix2x4fv;
    gl.glUniformMatrix4x2fv = rt_glUniformMatrix4x2fv;
    gl.glUniformMatrix3x4fv = rt_glUniformMatrix3x4fv;
    gl.glUniformMatrix4x3fv = rt_glUniformMatrix4x3fv;
    gl.glTexStorage3D = rt_glTexStorage3D;
    gl.glTexImage3DBuf = rt_glTexImage3DBuf;
    gl.glTexSubImage3DBuf = rt_glTexSubImage3DBuf;
    gl.glCompressedTexImage3D = rt_glCompressedTexImage3D;
    gl.glCompressedTexSubImage3D = rt_glCompressedTexSubImage3D;
    gl.glCopyTexSubImage3D = rt_glCopyTexSubImage3D;
    gl.glFramebufferTextureLayer = rt_glFramebufferTextureLayer;
    gl.glTexImage2DOffset = rt_glTexImage2DOffset;
    gl.glTexSubImage2DOffset = rt_glTexSubImage2DOffset;
    gl.glTexImage3DOffset = rt_glTexImage3DOffset;
    gl.glTexSubImage3DOffset = rt_glTexSubImage3DOffset;
    gl.glCompressedTexImage2DOffset = rt_glCompressedTexImage2DOffset;
    gl.glCompressedTexSubImage2DOffset = rt_glCompressedTexSubImage2DOffset;
    gl.glReadPixelsOffset = rt_glReadPixelsOffset;
    gl.glSampleCoverage = rt_glSampleCoverage;
    gl.glValidateProgram = rt_glValidateProgram;
    gl.glGetFragDataLocation = rt_glGetFragDataLocation;
    gl.glGetIntegeri_vBuf = rt_glGetIntegeri_vBuf;
    gl.glGetInteger64vBuf = rt_glGetInteger64vBuf;
    gl.glGetInteger64i_vBuf = rt_glGetInteger64i_vBuf;
    gl.glGetActiveAttribBuf = rt_glGetActiveAttribBuf;
    gl.glGetActiveUniformBuf = rt_glGetActiveUniformBuf;
    gl.glGetActiveUniformBlockNameBuf = rt_glGetActiveUniformBlockNameBuf;
    gl.glGetActiveUniformBlockivBuf = rt_glGetActiveUniformBlockivBuf;
    gl.glGetActiveUniformsiv = rt_glGetActiveUniformsiv;
    gl.glGetTexParameterivBuf = rt_glGetTexParameterivBuf;
    gl.glGetTexParameterfvBuf = rt_glGetTexParameterfvBuf;
    gl.glGetSamplerParameterivBuf = rt_glGetSamplerParameterivBuf;
    gl.glGetSamplerParameterfvBuf = rt_glGetSamplerParameterfvBuf;
    gl.glGetUniformfvBuf = rt_glGetUniformfvBuf;
    gl.glGetUniformivBuf = rt_glGetUniformivBuf;
    gl.glGetUniformuivBuf = rt_glGetUniformuivBuf;
    gl.glVertexAttribI4i = rt_glVertexAttribI4i;
    gl.glVertexAttribI4ui = rt_glVertexAttribI4ui;

    gl.glDispatchCompute = rt_glDispatchCompute;
    gl.glDispatchComputeIndirect = rt_glDispatchComputeIndirect;
    gl.glMemoryBarrier = rt_glMemoryBarrier;
    gl.glMemoryBarrierByRegion = rt_glMemoryBarrierByRegion;
    gl.glDrawArraysIndirectOffset = rt_glDrawArraysIndirectOffset;
    gl.glDrawElementsIndirectOffset = rt_glDrawElementsIndirectOffset;
    gl.glBindVertexBuffer = rt_glBindVertexBuffer;
    gl.glVertexAttribFormat = rt_glVertexAttribFormat;
    gl.glVertexAttribIFormat = rt_glVertexAttribIFormat;
    gl.glVertexAttribBinding = rt_glVertexAttribBinding;
    gl.glVertexBindingDivisor = rt_glVertexBindingDivisor;
    gl.glTexStorage2DMultisample = rt_glTexStorage2DMultisample;
    gl.glGetMultisamplefvBuf = rt_glGetMultisamplefvBuf;
    gl.glSampleMaski = rt_glSampleMaski;
    gl.glFramebufferParameteri = rt_glFramebufferParameteri;
    gl.glGetFramebufferParameterivBuf = rt_glGetFramebufferParameterivBuf;
    gl.glBindImageTexture = rt_glBindImageTexture;
    gl.glGetTexLevelParameterivBuf = rt_glGetTexLevelParameterivBuf;
    gl.glGetTexLevelParameterfvBuf = rt_glGetTexLevelParameterfvBuf;
    gl.glGetProgramInterfaceivBuf = rt_glGetProgramInterfaceivBuf;
    gl.glGetProgramResourceIndex = rt_glGetProgramResourceIndex;
    gl.glGetProgramResourceNameBuf = rt_glGetProgramResourceNameBuf;
    gl.glGetProgramResourceivBuf = rt_glGetProgramResourceivBuf;
    gl.glGetProgramResourceLocation = rt_glGetProgramResourceLocation;
    gl.glProgramParameteri = rt_glProgramParameteri;
    gl.glCreateShaderProgramString = rt_glCreateShaderProgramString;
    gl.glGenProgramPipelines = rt_glGenProgramPipelines;
    gl.glDeleteProgramPipelines = rt_glDeleteProgramPipelines;
    gl.glBindProgramPipeline = rt_glBindProgramPipeline;
    gl.glUseProgramStages = rt_glUseProgramStages;
    gl.glActiveShaderProgram = rt_glActiveShaderProgram;
    gl.glValidateProgramPipeline = rt_glValidateProgramPipeline;
    gl.glGetProgramPipelineivBuf = rt_glGetProgramPipelineivBuf;
    gl.glGetProgramPipelineInfoLogBuf = rt_glGetProgramPipelineInfoLogBuf;
    gl.glProgramUniform1iv = rt_glProgramUniform1iv;
    gl.glProgramUniform2iv = rt_glProgramUniform2iv;
    gl.glProgramUniform3iv = rt_glProgramUniform3iv;
    gl.glProgramUniform4iv = rt_glProgramUniform4iv;
    gl.glProgramUniform1uiv = rt_glProgramUniform1uiv;
    gl.glProgramUniform2uiv = rt_glProgramUniform2uiv;
    gl.glProgramUniform3uiv = rt_glProgramUniform3uiv;
    gl.glProgramUniform4uiv = rt_glProgramUniform4uiv;
    gl.glProgramUniform1fv = rt_glProgramUniform1fv;
    gl.glProgramUniform2fv = rt_glProgramUniform2fv;
    gl.glProgramUniform3fv = rt_glProgramUniform3fv;
    gl.glProgramUniform4fv = rt_glProgramUniform4fv;
    gl.glProgramUniformMatrix2fv = rt_glProgramUniformMatrix2fv;
    gl.glProgramUniformMatrix3fv = rt_glProgramUniformMatrix3fv;
    gl.glProgramUniformMatrix4fv = rt_glProgramUniformMatrix4fv;
    gl.glProgramUniformMatrix2x3fv = rt_glProgramUniformMatrix2x3fv;
    gl.glProgramUniformMatrix3x2fv = rt_glProgramUniformMatrix3x2fv;
    gl.glProgramUniformMatrix2x4fv = rt_glProgramUniformMatrix2x4fv;
    gl.glProgramUniformMatrix4x2fv = rt_glProgramUniformMatrix4x2fv;
    gl.glProgramUniformMatrix3x4fv = rt_glProgramUniformMatrix3x4fv;
    gl.glProgramUniformMatrix4x3fv = rt_glProgramUniformMatrix4x3fv;
    gl.glGetBooleani_vBuf = rt_glGetBooleani_vBuf;
    gl.glGetInternalformativBuf = rt_glGetInternalformativBuf;
    gl.glGetBufferSubDataBuf = rt_glGetBufferSubDataBuf;
    gl.glCopyImageSubData = rt_glCopyImageSubData;
    gl.glDrawElementsBaseVertexOffset = rt_glDrawElementsBaseVertexOffset;
    gl.glDrawRangeElementsBaseVertexOffset = rt_glDrawRangeElementsBaseVertexOffset;
    gl.glDrawElementsInstancedBaseVertexOffset = rt_glDrawElementsInstancedBaseVertexOffset;
    gl.glBlendBarrier = rt_glBlendBarrier;
    gl.glEnablei = rt_glEnablei;
    gl.glDisablei = rt_glDisablei;
    gl.glIsEnabledi = rt_glIsEnabledi;
    gl.glBlendEquationi = rt_glBlendEquationi;
    gl.glBlendEquationSeparatei = rt_glBlendEquationSeparatei;
    gl.glBlendFunci = rt_glBlendFunci;
    gl.glBlendFuncSeparatei = rt_glBlendFuncSeparatei;
    gl.glColorMaski = rt_glColorMaski;
    gl.glFramebufferTexture = rt_glFramebufferTexture;
    gl.glPatchParameteri = rt_glPatchParameteri;
    gl.glPrimitiveBoundingBox = rt_glPrimitiveBoundingBox;
    gl.glMinSampleShading = rt_glMinSampleShading;
    gl.glTexBuffer = rt_glTexBuffer;
    gl.glTexBufferRange = rt_glTexBufferRange;
    gl.glTexStorage3DMultisample = rt_glTexStorage3DMultisample;
    gl.glTexParameterivBuf = rt_glTexParameterivBuf;
    gl.glTexParameterfvBuf = rt_glTexParameterfvBuf;
    gl.glTexParameterIivBuf = rt_glTexParameterIivBuf;
    gl.glTexParameterIuivBuf = rt_glTexParameterIuivBuf;
    gl.glGetTexParameterIivBuf = rt_glGetTexParameterIivBuf;
    gl.glGetTexParameterIuivBuf = rt_glGetTexParameterIuivBuf;
    gl.glSamplerParameterivBuf = rt_glSamplerParameterivBuf;
    gl.glSamplerParameterfvBuf = rt_glSamplerParameterfvBuf;
    gl.glSamplerParameterIivBuf = rt_glSamplerParameterIivBuf;
    gl.glSamplerParameterIuivBuf = rt_glSamplerParameterIuivBuf;
    gl.glGetSamplerParameterIivBuf = rt_glGetSamplerParameterIivBuf;
    gl.glGetSamplerParameterIuivBuf = rt_glGetSamplerParameterIuivBuf;
    gl.glGetGraphicsResetStatus = rt_glGetGraphicsResetStatus;
    gl.glGetProgramivBuf = rt_glGetProgramivBuf;
}

} // namespace

void AngleRenderSession::run(qiv::devices::AsgContextChannel& channel) {
    (void)qiv::vmm::apply_soft_pcore_preference(GetCurrentThread());
    if (QivAsgContextHeader* const hdr = channel.header(); hdr != nullptr) {
        const uint32_t flags = std::atomic_ref<uint32_t>(hdr->flags).load(std::memory_order_acquire);
        if ((flags & VulkanBackend::kAsgFlagVulkanStream) != 0u) {
            constexpr uint32_t kHostErrorEnotsup = 95u; // Linux ENOTSUP
            std::atomic_ref<uint32_t>(hdr->host_error)
                .store(kHostErrorEnotsup, std::memory_order_release);
            std::atomic_ref<uint32_t>(hdr->state)
                .store(QIV_ASG_CTX_STATE_ERROR, std::memory_order_release);
            channel.notify_guest();
            return;
        }
    }

    RenderThreadState state{};
    state.backend = &backend_;
    state.channel = &channel;
    {
        std::lock_guard angle_lock(backend_.angle_mutex());
        state.group = backend_.acquire_process_group_locked(
            channel.owner_pid(), channel.principal());
    }
    g_rt = &state;

    gfxstream::renderControl_qiv_decoder_context_t rc_dec{};
    gfxstream::egl_qiv_decoder_context_t egl_dec{};
    gfxstream::gles2_qiv_decoder_context_t gl_dec{};
    bind_decoders(rc_dec, egl_dec, gl_dec);

    QivHostRingIOStream reply_stream(
        channel.from_host(),
        [&channel]() { channel.notify_guest(); },
        channel.stop_flag_ptr(),
        65536u,
        [&state]() {
            // FOLLOW-UPS.md #21: release angle_mutex_ while waiting on a stalled guest reply ring
            // so a hostile/hung app can never starve sibling ANGLE sessions.
            ScopedReleaseAngleLockForWait release_for_wait(&state);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        },
        2000u);
    ChecksumCalculator checksum{};

    std::vector<uint8_t> staging;
    staging.reserve(256u * 1024u);

    while (!channel.stop_requested()) {
        const uint32_t avail = channel.to_host().readable_bytes();
        if (avail > 0u) {
            const size_t old_sz = staging.size();
            staging.resize(old_sz + avail);
            const size_t got = channel.to_host().pop(
                std::as_writable_bytes(std::span<uint8_t>(staging.data() + old_sz, avail)));
            staging.resize(old_sz + got);
        }

        size_t consumed = 0u;
        bool protocol_error = false;
        {
            // ANGLE's D3D11 Renderer11/StateManager11 shares one immediate context across the
            // EGLDisplay. Bind this session's EGLContext exclusively for the burst and unbind
            // before releasing angle_mutex_ so ANGLE never sees two threads simultaneously current.
            std::unique_lock<std::recursive_mutex> angle_lock(backend_.angle_mutex());
            state.angle_lock = &angle_lock;
            backend_.bind_thread_blob_cache();
            if (state.bound_context != 0u) {
                backend_.rebind_current_locked(
                    state.bound_context, state.bound_surface, state.bound_read_surface);
            }
            uint32_t burst_ops = 0u;
            while (staging.size() - consumed >= 8u && !channel.stop_requested() && burst_ops < 128u) {
                const auto v = validate_emugen_packet(
                    std::span<const uint8_t>(staging.data() + consumed, staging.size() - consumed));
                if (v.status == PacketStatus::Incomplete) {
                    break;
                }
                if (v.status == PacketStatus::Invalid) {
                    protocol_error = true;
                    if (channel.header() != nullptr) {
                        std::atomic_ref<uint32_t>(channel.header()->host_error)
                            .store(1u, std::memory_order_release);
                        std::atomic_ref<uint32_t>(channel.header()->state)
                            .store(QIV_ASG_CTX_STATE_ERROR, std::memory_order_release);
                    }
                    break;
                }

                uint8_t* const pkt = staging.data() + consumed;
                size_t decoded = 0u;
                if (v.opcode >= 10000u && v.opcode < 11000u) {
                    decoded = rc_dec.decode(pkt, v.packet_len, &reply_stream, &checksum);
                } else if (v.opcode >= 11000u && v.opcode < 20000u) {
                    decoded = egl_dec.decode(pkt, v.packet_len, &reply_stream, &checksum);
                } else {
                    decoded = gl_dec.decode(pkt, v.packet_len, &reply_stream, &checksum);
                }
                if (channel.stop_requested()) {
                    break;
                }
                if (reply_stream.timed_out()) {
                    protocol_error = true;
                    if (channel.header() != nullptr) {
                        std::atomic_ref<uint32_t>(channel.header()->host_error)
                            .store(110u, std::memory_order_release); // ETIMEDOUT
                        std::atomic_ref<uint32_t>(channel.header()->state)
                            .store(QIV_ASG_CTX_STATE_ERROR, std::memory_order_release);
                    }
                    channel.notify_guest();
                    break;
                }
                if (state.session_killed) {
                    protocol_error = true;
                    if (channel.header() != nullptr) {
                        std::atomic_ref<uint32_t>(channel.header()->host_error)
                            .store(1u, std::memory_order_release);
                        std::atomic_ref<uint32_t>(channel.header()->state)
                            .store(QIV_ASG_CTX_STATE_ERROR, std::memory_order_release);
                    }
                    channel.notify_guest();
                    break;
                }
                if (decoded != v.packet_len) {
                    protocol_error = true;
                    break;
                }
                consumed += decoded;
                ++burst_ops;
            }
            if (state.bound_context != 0u) {
                backend_.unbind_current_locked();
            }
            state.angle_lock = nullptr;
        }

        if (protocol_error || channel.stop_requested()) {
            staging.clear();
            break;
        }
        if (consumed > 0u) {
            staging.erase(staging.begin(), staging.begin() + static_cast<std::ptrdiff_t>(consumed));
            continue;
        }

        channel.to_host().set_host_sleeping(true);
        if (channel.to_host().readable_bytes() == 0u && !channel.stop_requested()) {
            (void)channel.wait_for_wakeup(INFINITE);
        }
        channel.to_host().set_host_sleeping(false);
    }

    // Unbind this RenderThread and release our reference on the guest process group.
    // When the final ASG slot of a guest process closes (normal exit or SIGKILL),
    // release_process_group_locked() reclaims all leaked syncs, images, contexts, surfaces,
    // and ColorBuffer refcounts without disrupting other live processes.
    {
        std::lock_guard angle_lock(backend_.angle_mutex());
        backend_.bind_thread_blob_cache();
        (void)backend_.make_current(
            0u, 0u, 0u, state.bound_context, state.bound_surface, &state.bound_read_surface);
        state.bound_gl_major = 0u;
        backend_.release_thread();
        backend_.release_process_group_locked(state.group);
        state.group.reset();
    }
    g_rt = nullptr;
}

} // namespace qiv::gfx
