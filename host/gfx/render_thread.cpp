// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gfx/render_thread.hpp"

#include <qiv/gfx/packet_validator.hpp>
#include <qiv/gfx/ring_io_stream.hpp>

#include "egl_qiv_dec.h"
#include "gles2_qiv_dec.h"
#include "renderControl_qiv_dec.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <unordered_set>
#include <vector>

namespace qiv::gfx {

namespace {

struct RenderThreadState {
    AngleBackend* backend = nullptr;
    qiv::devices::AsgContextChannel* channel = nullptr;
    uint32_t bound_context = 0u;
    uint32_t bound_surface = 0u;
    uint32_t bound_read_surface = 0u;
    std::unordered_set<uint32_t> owned_contexts;
    std::unordered_set<uint32_t> owned_surfaces;
    std::unordered_set<uint32_t> owned_color_buffers;
};

thread_local RenderThreadState* g_rt = nullptr;

// ---- renderControl_qiv decoder callbacks ----
GLint rt_rcGetRendererVersion() {
    return 0x00030000;
}

uint32_t rt_rcCreateContext(uint32_t config, uint32_t share, uint32_t glVersion) {
    if (share != 0u && !g_rt->owned_contexts.contains(share)) {
        return 0u;
    }
    const uint32_t id = g_rt->backend->create_context(config, share, glVersion);
    if (id != 0u) {
        g_rt->owned_contexts.insert(id);
    }
    return id;
}

void rt_rcDestroyContext(uint32_t context) {
    if (!g_rt->owned_contexts.contains(context)) {
        return;
    }
    if (g_rt->bound_context == context) {
        (void)g_rt->backend->make_current(
            0u, 0u, 0u, g_rt->bound_context, g_rt->bound_surface, &g_rt->bound_read_surface);
    }
    g_rt->owned_contexts.erase(context);
    g_rt->backend->destroy_context(context);
}

uint32_t rt_rcCreateWindowSurface(uint32_t config, uint32_t width, uint32_t height) {
    const uint32_t id = g_rt->backend->create_window_surface(config, width, height);
    if (id != 0u) {
        g_rt->owned_surfaces.insert(id);
    }
    return id;
}

void rt_rcDestroyWindowSurface(uint32_t windowSurface) {
    if (!g_rt->owned_surfaces.contains(windowSurface)) {
        return;
    }
    if (g_rt->bound_surface == windowSurface || g_rt->bound_read_surface == windowSurface) {
        (void)g_rt->backend->make_current(
            0u, 0u, 0u, g_rt->bound_context, g_rt->bound_surface, &g_rt->bound_read_surface);
    }
    g_rt->owned_surfaces.erase(windowSurface);
    g_rt->backend->destroy_window_surface(windowSurface);
}

uint32_t rt_rcCreateColorBuffer(uint32_t width, uint32_t height, uint32_t internalFormat) {
    const uint32_t id = g_rt->backend->create_color_buffer(width, height, internalFormat);
    if (id != 0u) {
        g_rt->owned_color_buffers.insert(id);
    }
    return id;
}

void rt_rcDestroyColorBuffer(uint32_t colorBuffer) {
    if (!g_rt->owned_color_buffers.contains(colorBuffer)) {
        return;
    }
    g_rt->owned_color_buffers.erase(colorBuffer);
    g_rt->backend->destroy_color_buffer(colorBuffer);
}

int32_t rt_rcSetWindowColorBuffer(uint32_t windowSurface, uint32_t colorBuffer) {
    if (!g_rt->owned_surfaces.contains(windowSurface) ||
        !g_rt->owned_color_buffers.contains(colorBuffer)) {
        return -1;
    }
    const int32_t rc = g_rt->backend->set_window_color_buffer(
        windowSurface,
        colorBuffer,
        g_rt->bound_context,
        g_rt->bound_surface,
        g_rt->bound_read_surface);
    if (rc != 0 && (g_rt->bound_surface == windowSurface || g_rt->bound_read_surface == windowSurface)) {
        // Re-check if rebind failed; keep state consistent if backend unbound it.
        (void)g_rt->backend->make_current(
            0u, 0u, 0u, g_rt->bound_context, g_rt->bound_surface, &g_rt->bound_read_surface);
    }
    return rc;
}

int32_t rt_rcMakeCurrent(uint32_t context, uint32_t drawSurf, uint32_t readSurf) {
    if (!(context == 0u && drawSurf == 0u && readSurf == 0u)) {
        if (!g_rt->owned_contexts.contains(context) ||
            !g_rt->owned_surfaces.contains(drawSurf) ||
            !g_rt->owned_surfaces.contains(readSurf)) {
            return -1;
        }
    }
    return g_rt->backend->make_current(
        context, drawSurf, readSurf, g_rt->bound_context, g_rt->bound_surface, &g_rt->bound_read_surface);
}

int32_t rt_rcFlushWindowColorBuffer(uint32_t windowSurface) {
    if (!g_rt->owned_surfaces.contains(windowSurface) ||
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
    return 1;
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
    if (str == nullptr || len < 0) {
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
void rt_glLinkProgram(GLuint prog) { g_rt->backend->procs().glLinkProgram(prog); }
void rt_glGetProgramiv(GLuint prog, GLenum pname, GLint* params) {
    if (params == nullptr) {
        return;
    }
    g_rt->backend->procs().glGetProgramiv(prog, pname, params);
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
void rt_glUniform1f(GLint loc, GLfloat v0) { g_rt->backend->procs().glUniform1f(loc, v0); }
void rt_glUniform1i(GLint loc, GLint v0) { g_rt->backend->procs().glUniform1i(loc, v0); }
void rt_glUniform2f(GLint loc, GLfloat v0, GLfloat v1) { g_rt->backend->procs().glUniform2f(loc, v0, v1); }
void rt_glUniform3f(GLint loc, GLfloat v0, GLfloat v1, GLfloat v2) { g_rt->backend->procs().glUniform3f(loc, v0, v1, v2); }
void rt_glUniform4f(GLint loc, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3) { g_rt->backend->procs().glUniform4f(loc, v0, v1, v2, v3); }
void rt_glUniformMatrix4fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat* val) {
    if (count <= 0 || val == nullptr) {
        return;
    }
    g_rt->backend->procs().glUniformMatrix4fv(loc, count, transpose, val);
}
void rt_glGenBuffers(GLsizei n, GLuint* buffers) {
    if (n <= 0 || buffers == nullptr) {
        return;
    }
    g_rt->backend->procs().glGenBuffers(n, buffers);
}
void rt_glDeleteBuffers(GLsizei n, const GLuint* buffers) {
    if (n <= 0 || buffers == nullptr) {
        return;
    }
    g_rt->backend->procs().glDeleteBuffers(n, buffers);
}
void rt_glBindBuffer(GLenum target, GLuint buffer) { g_rt->backend->procs().glBindBuffer(target, buffer); }
void rt_glBufferData(GLenum target, GLsizeiptr size, const GLvoid* data, GLenum usage) {
    if (size < 0) {
        return;
    }
    g_rt->backend->procs().glBufferData(target, size, data, usage);
}
void rt_glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const GLvoid* data) {
    if (offset < 0 || size < 0 || (size > 0 && data == nullptr)) {
        return;
    }
    g_rt->backend->procs().glBufferSubData(target, offset, size, data);
}
void rt_glGenVertexArrays(GLsizei n, GLuint* arrays) {
    if (n <= 0 || arrays == nullptr) {
        return;
    }
    g_rt->backend->procs().glGenVertexArrays(n, arrays);
}
void rt_glDeleteVertexArrays(GLsizei n, const GLuint* arrays) {
    if (n <= 0 || arrays == nullptr) {
        return;
    }
    g_rt->backend->procs().glDeleteVertexArrays(n, arrays);
}
void rt_glBindVertexArray(GLuint array) { g_rt->backend->procs().glBindVertexArray(array); }
void rt_glEnableVertexAttribArray(GLuint index) { g_rt->backend->procs().glEnableVertexAttribArray(index); }
void rt_glDisableVertexAttribArray(GLuint index) { g_rt->backend->procs().glDisableVertexAttribArray(index); }
void rt_glVertexAttribPointerOffset(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, GLuint offset) {
    g_rt->backend->procs().glVertexAttribPointer(
        index, size, type, normalized, stride, reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)));
}
void rt_glDrawArrays(GLenum mode, GLint first, GLsizei count) { g_rt->backend->procs().glDrawArrays(mode, first, count); }
void rt_glDrawElementsOffset(GLenum mode, GLsizei count, GLenum type, GLuint offset) {
    g_rt->backend->procs().glDrawElements(
        mode, count, type, reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)));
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

    egl.eglQivInitialize = rt_eglQivInitialize;
    egl.eglQivChooseConfig = rt_eglQivChooseConfig;
    egl.eglQivGetConfigAttrib = rt_eglQivGetConfigAttrib;
    egl.eglQivTerminate = rt_eglQivTerminate;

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
    gl.glLinkProgram = rt_glLinkProgram;
    gl.glGetProgramiv = rt_glGetProgramiv;
    gl.glGetProgramInfoLog = rt_glGetProgramInfoLog;
    gl.glUseProgram = rt_glUseProgram;
    gl.glDeleteProgram = rt_glDeleteProgram;
    gl.glGetUniformLocation = rt_glGetUniformLocation;
    gl.glGetAttribLocation = rt_glGetAttribLocation;
    gl.glUniform1f = rt_glUniform1f;
    gl.glUniform1i = rt_glUniform1i;
    gl.glUniform2f = rt_glUniform2f;
    gl.glUniform3f = rt_glUniform3f;
    gl.glUniform4f = rt_glUniform4f;
    gl.glUniformMatrix4fv = rt_glUniformMatrix4fv;
    gl.glGenBuffers = rt_glGenBuffers;
    gl.glDeleteBuffers = rt_glDeleteBuffers;
    gl.glBindBuffer = rt_glBindBuffer;
    gl.glBufferData = rt_glBufferData;
    gl.glBufferSubData = rt_glBufferSubData;
    gl.glGenVertexArrays = rt_glGenVertexArrays;
    gl.glDeleteVertexArrays = rt_glDeleteVertexArrays;
    gl.glBindVertexArray = rt_glBindVertexArray;
    gl.glEnableVertexAttribArray = rt_glEnableVertexAttribArray;
    gl.glDisableVertexAttribArray = rt_glDisableVertexAttribArray;
    gl.glVertexAttribPointerOffset = rt_glVertexAttribPointerOffset;
    gl.glDrawArrays = rt_glDrawArrays;
    gl.glDrawElementsOffset = rt_glDrawElementsOffset;
}

} // namespace

void AngleRenderSession::run(qiv::devices::AsgContextChannel& channel) {
    RenderThreadState state{};
    state.backend = &backend_;
    state.channel = &channel;
    g_rt = &state;

    gfxstream::renderControl_qiv_decoder_context_t rc_dec{};
    gfxstream::egl_qiv_decoder_context_t egl_dec{};
    gfxstream::gles2_qiv_decoder_context_t gl_dec{};
    bind_decoders(rc_dec, egl_dec, gl_dec);

    QivHostRingIOStream reply_stream(
        channel.from_host(),
        [&channel]() { channel.notify_guest(); },
        channel.stop_flag_ptr());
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
        while (staging.size() - consumed >= 8u && !channel.stop_requested()) {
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
            if (decoded != v.packet_len) {
                protocol_error = true;
                break;
            }
            consumed += decoded;
        }

        if (protocol_error || channel.stop_requested()) {
            staging.clear();
            break;
        }
        if (consumed > 0u) {
            staging.erase(staging.begin(), staging.begin() + static_cast<std::ptrdiff_t>(consumed));
            continue;
        }

        // Dekker sleep protocol: publish host_sleeping=1 + seq_cst fence before blocking
        // indefinitely until guest doorbell or stop_event wakes us (zero idle timer wakeups).
        channel.to_host().set_host_sleeping(true);
        if (channel.to_host().readable_bytes() == 0u && !channel.stop_requested()) {
            (void)channel.wait_for_wakeup(INFINITE);
        }
        channel.to_host().set_host_sleeping(false);
    }

    // Reclaim any ANGLE objects leaked by an abruptly killed guest process (Review Focus #1).
    (void)backend_.make_current(
        0u, 0u, 0u, state.bound_context, state.bound_surface, &state.bound_read_surface);
    backend_.release_thread();
    for (uint32_t ctx_id : state.owned_contexts) {
        backend_.destroy_context(ctx_id);
    }
    for (uint32_t surf_id : state.owned_surfaces) {
        backend_.destroy_window_surface(surf_id);
    }
    for (uint32_t cb_id : state.owned_color_buffers) {
        backend_.destroy_color_buffer(cb_id);
    }
    g_rt = nullptr;
}

} // namespace qiv::gfx
