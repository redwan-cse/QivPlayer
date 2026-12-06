// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Android vendor libGLESv2_qiv.so: OpenGL ES 3.0 + OES_EGL_image client library
// backed by emugen gles2_qiv encoder + GLClientState over /dev/qiv_asg.

#include "gl_client_state.hpp"
#include "qiv_asg_client.hpp"

#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#define QIV_GL_API __attribute__((visibility("default")))

extern "C" {
uint32_t qiv_egl_current_context_id(void);
void qiv_egl_register_context_destroy_callback(void (*cb)(uint32_t));
}

namespace {

// Curated extension set matching 100% of functions exported by libGLESv2_qiv.so so
// Skia Ganesh (GrGLInterface::validate) never expects unexported extension entrypoints.
constexpr const char* kCuratedExtensions[] = {
    "GL_OES_EGL_image",
    "GL_OES_EGL_image_external",
    "GL_OES_EGL_image_external_essl3",
    "GL_OES_rgb8_rgba8",
    "GL_OES_depth24",
    "GL_OES_packed_depth_stencil",
    "GL_OES_element_index_uint",
    "GL_OES_standard_derivatives",
    "GL_OES_texture_npot",
    "GL_OES_vertex_array_object",
    "GL_EXT_texture_format_BGRA8888",
    "GL_EXT_color_buffer_half_float",
    "GL_EXT_sRGB",
    "GL_EXT_texture_storage",
    "GL_KHR_texture_compression_astc_ldr",
};

constexpr size_t kCuratedExtensionCount = sizeof(kCuratedExtensions) / sizeof(kCuratedExtensions[0]);

constexpr GLint kCompressedTextureFormats[] = {
    0x9274, // GL_COMPRESSED_RGB8_ETC2
    0x9275, // GL_COMPRESSED_SRGB8_ETC2
    0x9276, // GL_COMPRESSED_RGB8_PUNCHTHROUGH_ALPHA1_ETC2
    0x9277, // GL_COMPRESSED_SRGB8_PUNCHTHROUGH_ALPHA1_ETC2
    0x9278, // GL_COMPRESSED_RGBA8_ETC2_EAC
    0x9279, // GL_COMPRESSED_SRGB8_ALPHA8_ETC2_EAC
    0x93B0, 0x93B1, 0x93B2, 0x93B3, 0x93B4, 0x93B5, 0x93B6,
    0x93B7, 0x93B8, 0x93B9, 0x93BA, 0x93BB, 0x93BC, 0x93BD,
    0x93D0, 0x93D1, 0x93D2, 0x93D3, 0x93D4, 0x93D5, 0x93D6,
    0x93D7, 0x93D8, 0x93D9, 0x93DA, 0x93DB, 0x93DC, 0x93DD,
};
constexpr size_t kCompressedTextureFormatCount =
    sizeof(kCompressedTextureFormats) / sizeof(kCompressedTextureFormats[0]);

struct BufferMeta {
    GLsizeiptr size = 0;
    GLenum usage = GL_STATIC_DRAW;
};

struct MappedBuffer {
    GLenum target = 0;
    GLuint buffer_id = 0;
    GLintptr offset = 0;
    GLsizeiptr length = 0;
    GLbitfield access = 0;
    std::vector<uint8_t> data;
};

struct RenderbufferMeta {
    GLsizei width = 0;
    GLsizei height = 0;
    GLenum internal_format = GL_RGBA8;
};

struct FboAttachmentMeta {
    GLenum type = GL_NONE;
    GLuint name = 0;
    GLint level = 0;
};

struct GlContextState {
    qiv::gfx::GLClientState state;
    std::unordered_map<GLenum, std::string> str_cache;
    std::unordered_map<uint64_t, std::string> str_indexed_cache;
    std::unordered_map<GLenum, GLuint> bound_buffers;
    std::unordered_map<GLuint, BufferMeta> buffer_meta;
    std::unordered_map<GLuint, MappedBuffer> mapped_buffers; // Keyed by buffer_id (not target)
    std::unordered_set<GLuint> known_textures;
    GLuint bound_rbo = 0u;
    std::unordered_map<GLuint, RenderbufferMeta> rbo_meta;
    std::unordered_map<uint64_t, FboAttachmentMeta> fbo_attachments;
    std::unordered_set<GLsync> live_syncs;
    GLuint next_query_id = 1u;
};

std::mutex g_ctx_states_mu;
std::unordered_map<uint32_t, std::shared_ptr<GlContextState>> g_ctx_states;
thread_local GlContextState g_fallback_ctx_state;

void on_egl_context_destroyed(uint32_t ctx_id) {
    std::lock_guard lock(g_ctx_states_mu);
    g_ctx_states.erase(ctx_id);
}

struct GlContextCallbackRegistrar {
    GlContextCallbackRegistrar() {
        qiv_egl_register_context_destroy_callback(&on_egl_context_destroyed);
    }
};
GlContextCallbackRegistrar g_ctx_cb_registrar;

GlContextState& cur_ctx() {
    const uint32_t id = qiv_egl_current_context_id();
    if (id == 0u) {
        return g_fallback_ctx_state;
    }
    std::lock_guard lock(g_ctx_states_mu);
    auto& ptr = g_ctx_states[id];
    if (!ptr) {
        ptr = std::make_shared<GlContextState>();
    }
    return *ptr;
}

uint64_t fbo_attach_key(GLuint fbo, GLenum attachment) noexcept {
    return (static_cast<uint64_t>(fbo) << 32) | static_cast<uint64_t>(attachment);
}

GLuint current_bound_buffer(GlContextState& ctx, GLenum target) noexcept {
    auto it = ctx.bound_buffers.find(target);
    return it != ctx.bound_buffers.end() ? it->second : 0u;
}

GLsizei query_pname_arity(GLenum pname) noexcept {
    switch (pname) {
        case GL_VIEWPORT:
        case GL_SCISSOR_BOX:
        case GL_COLOR_WRITEMASK:
        case GL_COLOR_CLEAR_VALUE:
        case GL_BLEND_COLOR:
            return 4;
        case GL_MAX_VIEWPORT_DIMS:
        case GL_ALIASED_LINE_WIDTH_RANGE:
        case GL_ALIASED_POINT_SIZE_RANGE:
        case GL_DEPTH_RANGE:
            return 2;
        default:
            return 1;
    }
}

size_t index_type_bytes(GLenum type) noexcept {
    switch (type) {
        case GL_UNSIGNED_BYTE: return 1u;
        case GL_UNSIGNED_SHORT: return 2u;
        case GL_UNSIGNED_INT: return 4u;
        default: return 0u;
    }
}

} // namespace

extern "C" {

QIV_GL_API GLenum glGetError(void) {
    auto* enc = qiv_asg_get_gl2_encoder();
    return enc ? enc->glGetError(enc) : GL_INVALID_OPERATION;
}
QIV_GL_API void glViewport(GLint x, GLint y, GLsizei w, GLsizei h) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) { enc->glViewport(enc, x, y, w, h); }
}
QIV_GL_API void glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) { enc->glClearColor(enc, r, g, b, a); }
}
QIV_GL_API void glClear(GLbitfield mask) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) { enc->glClear(enc, mask); }
}
QIV_GL_API void glEnable(GLenum cap) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) { enc->glEnable(enc, cap); }
}
QIV_GL_API void glDisable(GLenum cap) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) { enc->glDisable(enc, cap); }
}
QIV_GL_API void glFlush(void) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) { enc->glFlush(enc); }
}
QIV_GL_API void glFinish(void) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) { enc->glFinish(enc); }
}
QIV_GL_API GLuint glCreateShader(GLenum type) {
    auto* enc = qiv_asg_get_gl2_encoder();
    return enc ? enc->glCreateShader(enc, type) : 0u;
}
QIV_GL_API void glShaderSource(GLuint shader, GLsizei count, const GLchar* const* string, const GLint* length) {
    auto* enc = qiv_asg_get_gl2_encoder();
    if (!enc || count <= 0 || string == nullptr) { return; }
    std::string combined;
    for (GLsizei i = 0; i < count; ++i) {
        if (string[i] == nullptr) { continue; }
        if (length != nullptr && length[i] >= 0) {
            combined.append(string[i], static_cast<size_t>(length[i]));
        } else {
            combined.append(string[i]);
        }
    }
    enc->glShaderString(enc, shader, combined.c_str(), static_cast<GLsizei>(combined.size()));
}
QIV_GL_API void glCompileShader(GLuint s) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glCompileShader(e, s); } }
QIV_GL_API void glGetShaderiv(GLuint s, GLenum p, GLint* out) { if (auto* e = qiv_asg_get_gl2_encoder(); e && out) { e->glGetShaderiv(e, s, p, out); } }
QIV_GL_API void glGetShaderInfoLog(GLuint s, GLsizei n, GLsizei* l, GLchar* buf) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n >= 0) { e->glGetShaderInfoLog(e, s, buf ? n : 0, l, buf); } }
QIV_GL_API void glGetShaderPrecisionFormat(GLenum, GLenum precisiontype, GLint* range, GLint* precision) {
    if (range == nullptr || precision == nullptr) { return; }
    switch (precisiontype) {
        case GL_LOW_FLOAT:
            range[0] = 15; range[1] = 15; *precision = 10; break;
        case GL_MEDIUM_FLOAT:
            range[0] = 15; range[1] = 15; *precision = 10; break;
        case GL_HIGH_FLOAT:
            range[0] = 127; range[1] = 127; *precision = 23; break;
        case GL_LOW_INT:
            range[0] = 8; range[1] = 8; *precision = 0; break;
        case GL_MEDIUM_INT:
            range[0] = 15; range[1] = 15; *precision = 0; break;
        case GL_HIGH_INT:
        default:
            range[0] = 31; range[1] = 30; *precision = 0; break;
    }
}
QIV_GL_API void glDeleteShader(GLuint s) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glDeleteShader(e, s); } }
QIV_GL_API GLuint glCreateProgram(void) { auto* e = qiv_asg_get_gl2_encoder(); return e ? e->glCreateProgram(e) : 0u; }
QIV_GL_API void glAttachShader(GLuint p, GLuint s) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glAttachShader(e, p, s); } }
QIV_GL_API void glDetachShader(GLuint p, GLuint s) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glDetachShader(e, p, s); } }
QIV_GL_API void glLinkProgram(GLuint p) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glLinkProgram(e, p); } }
QIV_GL_API void glGetProgramiv(GLuint p, GLenum n, GLint* out) {
    if (out == nullptr) { return; }
    if (n == GL_PROGRAM_BINARY_LENGTH) {
        *out = 0;
        return;
    }
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glGetProgramiv(e, p, n, out); }
}
QIV_GL_API void glGetProgramInfoLog(GLuint p, GLsizei n, GLsizei* l, GLchar* buf) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n >= 0) { e->glGetProgramInfoLog(e, p, buf ? n : 0, l, buf); } }
QIV_GL_API void glGetProgramBinary(GLuint, GLsizei, GLsizei* length, GLenum*, void*) {
    if (length != nullptr) { *length = 0; }
}
QIV_GL_API void glProgramBinary(GLuint, GLenum, const void*, GLsizei) {}
QIV_GL_API void glProgramParameteri(GLuint, GLenum, GLint) {}
QIV_GL_API void glUseProgram(GLuint p) {
    cur_ctx().state.use_program(p);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUseProgram(e, p); }
}
QIV_GL_API void glDeleteProgram(GLuint p) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glDeleteProgram(e, p); } }
QIV_GL_API GLint glGetUniformLocation(GLuint p, const GLchar* n) { auto* e = qiv_asg_get_gl2_encoder(); return (e && n) ? e->glGetUniformLocation(e, p, n) : -1; }
QIV_GL_API GLint glGetAttribLocation(GLuint p, const GLchar* n) { auto* e = qiv_asg_get_gl2_encoder(); return (e && n) ? e->glGetAttribLocation(e, p, n) : -1; }
QIV_GL_API void glBindAttribLocation(GLuint p, GLuint i, const GLchar* n) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n) { e->glBindAttribLocation(e, p, i, n); } }
QIV_GL_API void glUniform1f(GLint l, GLfloat v0) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUniform1f(e, l, v0); } }
QIV_GL_API void glUniform1i(GLint l, GLint v0) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUniform1i(e, l, v0); } }
QIV_GL_API void glUniform2f(GLint l, GLfloat v0, GLfloat v1) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUniform2f(e, l, v0, v1); } }
QIV_GL_API void glUniform2i(GLint l, GLint v0, GLint v1) {
    const GLint v[2] = {v0, v1};
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUniform2iv(e, l, 1, v); }
}
QIV_GL_API void glUniform3f(GLint l, GLfloat v0, GLfloat v1, GLfloat v2) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUniform3f(e, l, v0, v1, v2); } }
QIV_GL_API void glUniform3i(GLint l, GLint v0, GLint v1, GLint v2) {
    const GLint v[3] = {v0, v1, v2};
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUniform3iv(e, l, 1, v); }
}
QIV_GL_API void glUniform4f(GLint l, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUniform4f(e, l, v0, v1, v2, v3); } }
QIV_GL_API void glUniform4i(GLint l, GLint v0, GLint v1, GLint v2, GLint v3) {
    const GLint v[4] = {v0, v1, v2, v3};
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUniform4iv(e, l, 1, v); }
}
QIV_GL_API void glUniform1fv(GLint l, GLsizei c, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glUniform1fv(e, l, c, v); } }
QIV_GL_API void glUniform2fv(GLint l, GLsizei c, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glUniform2fv(e, l, c, v); } }
QIV_GL_API void glUniform3fv(GLint l, GLsizei c, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glUniform3fv(e, l, c, v); } }
QIV_GL_API void glUniform4fv(GLint l, GLsizei c, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glUniform4fv(e, l, c, v); } }
QIV_GL_API void glUniform1iv(GLint l, GLsizei c, const GLint* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glUniform1iv(e, l, c, v); } }
QIV_GL_API void glUniform2iv(GLint l, GLsizei c, const GLint* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glUniform2iv(e, l, c, v); } }
QIV_GL_API void glUniform3iv(GLint l, GLsizei c, const GLint* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glUniform3iv(e, l, c, v); } }
QIV_GL_API void glUniform4iv(GLint l, GLsizei c, const GLint* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glUniform4iv(e, l, c, v); } }
QIV_GL_API void glUniformMatrix2fv(GLint l, GLsizei c, GLboolean t, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glUniformMatrix2fv(e, l, c, t, v); } }
QIV_GL_API void glUniformMatrix3fv(GLint l, GLsizei c, GLboolean t, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glUniformMatrix3fv(e, l, c, t, v); } }
QIV_GL_API void glUniformMatrix4fv(GLint l, GLsizei c, GLboolean t, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glUniformMatrix4fv(e, l, c, t, v); } }
QIV_GL_API GLuint glGetUniformBlockIndex(GLuint p, const GLchar* n) { auto* e = qiv_asg_get_gl2_encoder(); return (e && n) ? e->glGetUniformBlockIndex(e, p, n) : GL_INVALID_INDEX; }
QIV_GL_API void glUniformBlockBinding(GLuint p, GLuint i, GLuint b) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUniformBlockBinding(e, p, i, b); } }
QIV_GL_API void glBindBufferBase(GLenum t, GLuint i, GLuint b) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBindBufferBase(e, t, i, b); } }
QIV_GL_API void glBindBufferRange(GLenum t, GLuint i, GLuint b, GLintptr o, GLsizeiptr s) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBindBufferRange(e, t, i, b, o, s); } }
QIV_GL_API void glGenBuffers(GLsizei n, GLuint* b) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && b) { e->glGenBuffers(e, n, b); } }
QIV_GL_API void glDeleteBuffers(GLsizei n, const GLuint* b) {
    if (n > 0 && b) {
        auto& ctx = cur_ctx();
        for (GLsizei i = 0; i < n; ++i) {
            ctx.buffer_meta.erase(b[i]);
            ctx.mapped_buffers.erase(b[i]);
        }
    }
    if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && b) { e->glDeleteBuffers(e, n, b); }
}
QIV_GL_API void glBindBuffer(GLenum t, GLuint b) {
    auto& ctx = cur_ctx();
    ctx.bound_buffers[t] = b;
    ctx.state.bind_buffer(t, b);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBindBuffer(e, t, b); }
}
QIV_GL_API void glBufferData(GLenum t, GLsizeiptr s, const void* d, GLenum u) {
    if (s >= 0) {
        auto& ctx = cur_ctx();
        const GLuint id = current_bound_buffer(ctx, t);
        if (id != 0u) {
            ctx.buffer_meta[id] = BufferMeta{s, u};
        }
    }
    if (auto* e = qiv_asg_get_gl2_encoder(); e && s >= 0) { e->glBufferData(e, t, s, d, u); }
}
QIV_GL_API void glBufferSubData(GLenum t, GLintptr o, GLsizeiptr s, const void* d) { if (auto* e = qiv_asg_get_gl2_encoder(); e && o >= 0 && s >= 0) { e->glBufferSubData(e, t, o, s, d); } }
QIV_GL_API void glCopyBufferSubData(GLenum rt, GLenum wt, GLintptr ro, GLintptr wo, GLsizeiptr s) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glCopyBufferSubData(e, rt, wt, ro, wo, s); } }
QIV_GL_API void glGetBufferParameteriv(GLenum target, GLenum pname, GLint* params) {
    if (params == nullptr) { return; }
    auto& ctx = cur_ctx();
    const GLuint id = current_bound_buffer(ctx, target);
    auto it = ctx.buffer_meta.find(id);
    switch (pname) {
        case GL_BUFFER_SIZE:
            *params = (it != ctx.buffer_meta.end()) ? static_cast<GLint>(it->second.size) : 0;
            break;
        case GL_BUFFER_USAGE:
            *params = (it != ctx.buffer_meta.end()) ? static_cast<GLint>(it->second.usage) : GL_STATIC_DRAW;
            break;
        case GL_BUFFER_MAPPED:
            *params = (id != 0u && ctx.mapped_buffers.contains(id)) ? GL_TRUE : GL_FALSE;
            break;
        default:
            *params = 0;
            break;
    }
}
QIV_GL_API void* glMapBufferRange(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access) {
    auto& ctx = cur_ctx();
    const GLuint id = current_bound_buffer(ctx, target);
    if (id == 0u || offset < 0 || length <= 0 || static_cast<uint64_t>(length) > (64ULL << 20)) {
        return nullptr;
    }
    MappedBuffer mb{};
    mb.target = target;
    mb.buffer_id = id;
    mb.offset = offset;
    mb.length = length;
    mb.access = access;
    mb.data.resize(static_cast<size_t>(length));
    auto [it, _] = ctx.mapped_buffers.insert_or_assign(id, std::move(mb));
    return it->second.data.data();
}
QIV_GL_API void glFlushMappedBufferRange(GLenum target, GLintptr offset, GLsizeiptr length) {
    auto& ctx = cur_ctx();
    const GLuint id = current_bound_buffer(ctx, target);
    auto it = ctx.mapped_buffers.find(id);
    if (id == 0u || it == ctx.mapped_buffers.end() || offset < 0 || length <= 0) {
        return;
    }
    const uint64_t uoff = static_cast<uint64_t>(offset);
    const uint64_t ulen = static_cast<uint64_t>(length);
    const uint64_t buf_sz = static_cast<uint64_t>(it->second.data.size());
    if (uoff > buf_sz || ulen > buf_sz - uoff) {
        return;
    }
    if (it->second.offset < 0 ||
        static_cast<uint64_t>(it->second.offset) >
            static_cast<uint64_t>(std::numeric_limits<GLintptr>::max()) - uoff) {
        return;
    }
    const GLintptr dst_off = static_cast<GLintptr>(static_cast<uint64_t>(it->second.offset) + uoff);
    if (auto* e = qiv_asg_get_gl2_encoder()) {
        e->glBufferSubData(e, target, dst_off, length, it->second.data.data() + static_cast<size_t>(uoff));
    }
}
QIV_GL_API GLboolean glUnmapBuffer(GLenum target) {
    auto& ctx = cur_ctx();
    const GLuint id = current_bound_buffer(ctx, target);
    auto it = ctx.mapped_buffers.find(id);
    if (id == 0u || it == ctx.mapped_buffers.end()) {
        return GL_FALSE;
    }
    const bool explicit_flush = (it->second.access & GL_MAP_FLUSH_EXPLICIT_BIT) != 0u;
    const bool write_bit = (it->second.access & GL_MAP_WRITE_BIT) != 0u;
    if (write_bit && !explicit_flush && !it->second.data.empty()) {
        if (auto* e = qiv_asg_get_gl2_encoder()) {
            e->glBufferSubData(e, target, it->second.offset, it->second.length, it->second.data.data());
        }
    }
    ctx.mapped_buffers.erase(it);
    return GL_TRUE;
}

QIV_GL_API void glGenVertexArrays(GLsizei n, GLuint* a) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && a) { e->glGenVertexArrays(e, n, a); } }
QIV_GL_API void glDeleteVertexArrays(GLsizei n, const GLuint* a) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && a) { e->glDeleteVertexArrays(e, n, a); } }
QIV_GL_API void glBindVertexArray(GLuint a) {
    cur_ctx().state.bind_vertex_array(a);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBindVertexArray(e, a); }
}
QIV_GL_API void glEnableVertexAttribArray(GLuint i) {
    cur_ctx().state.enable_vertex_attrib_array(i, true);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glEnableVertexAttribArray(e, i); }
}
QIV_GL_API void glDisableVertexAttribArray(GLuint i) {
    cur_ctx().state.enable_vertex_attrib_array(i, false);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glDisableVertexAttribArray(e, i); }
}
QIV_GL_API void glVertexAttribPointer(GLuint i, GLint s, GLenum t, GLboolean n, GLsizei st, const void* p) {
    auto& st_ref = cur_ctx().state;
    st_ref.vertex_attrib_pointer(i, s, t, n, st, p);
    if (auto* e = qiv_asg_get_gl2_encoder(); e && st_ref.bound_array_buffer() != 0u) {
        e->glVertexAttribPointerOffset(e, i, s, t, n, st, static_cast<GLuint>(reinterpret_cast<uintptr_t>(p)));
    }
}
QIV_GL_API void glVertexAttribIPointer(GLuint i, GLint s, GLenum t, GLsizei st, const void* p) {
    auto& st_ref = cur_ctx().state;
    st_ref.vertex_attrib_ipointer(i, s, t, st, p);
    if (auto* e = qiv_asg_get_gl2_encoder(); e && st_ref.bound_array_buffer() != 0u) {
        e->glVertexAttribIPointerOffset(e, i, s, t, st, static_cast<GLuint>(reinterpret_cast<uintptr_t>(p)));
    }
}
QIV_GL_API void glVertexAttribDivisor(GLuint i, GLuint d) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glVertexAttribDivisor(e, i, d); } }
QIV_GL_API void glVertexAttrib1f(GLuint i, GLfloat x) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glVertexAttrib4f(e, i, x, 0.0f, 0.0f, 1.0f); } }
QIV_GL_API void glVertexAttrib2fv(GLuint i, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && v) { e->glVertexAttrib4f(e, i, v[0], v[1], 0.0f, 1.0f); } }
QIV_GL_API void glVertexAttrib3fv(GLuint i, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && v) { e->glVertexAttrib4f(e, i, v[0], v[1], v[2], 1.0f); } }
QIV_GL_API void glVertexAttrib4f(GLuint i, GLfloat x, GLfloat y, GLfloat z, GLfloat w) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glVertexAttrib4f(e, i, x, y, z, w); } }
QIV_GL_API void glVertexAttrib4fv(GLuint i, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && v) { e->glVertexAttrib4f(e, i, v[0], v[1], v[2], v[3]); } }
QIV_GL_API void glDrawArrays(GLenum mode, GLint first, GLsizei count) {
    auto* enc = qiv_asg_get_gl2_encoder();
    if (!enc) { return; }
    auto& st_ref = cur_ctx().state;
    if (st_ref.has_client_vertex_arrays() && count > 0) {
        GLuint tmp_vbos[qiv::gfx::GLClientState::kMaxVertexAttribs]{};
        const uint32_t saved_vbo = st_ref.bound_array_buffer();
        for (uint32_t idx = 0; idx < qiv::gfx::GLClientState::kMaxVertexAttribs; ++idx) {
            std::vector<uint8_t> staged;
            if (!st_ref.stage_client_array(idx, first, count, staged)) { continue; }
            enc->glGenBuffers(enc, 1, &tmp_vbos[idx]);
            enc->glBindBuffer(enc, GL_ARRAY_BUFFER, tmp_vbos[idx]);
            enc->glBufferData(enc, GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(staged.size()), staged.data(), GL_STREAM_DRAW);
            const auto& attr = st_ref.attrib(idx);
            enc->glVertexAttribPointerOffset(enc, idx, attr.size, attr.type, attr.normalized, 0, 0u);
        }
        enc->glDrawArrays(enc, mode, 0, count);
        enc->glBindBuffer(enc, GL_ARRAY_BUFFER, saved_vbo);
        for (GLuint vbo : tmp_vbos) {
            if (vbo != 0u) { enc->glDeleteBuffers(enc, 1, &vbo); }
        }
        return;
    }
    enc->glDrawArrays(enc, mode, first, count);
}
QIV_GL_API void glDrawElements(GLenum m, GLsizei c, GLenum t, const void* idx) {
    auto* enc = qiv_asg_get_gl2_encoder();
    if (!enc || c <= 0) { return; }
    auto& st_ref = cur_ctx().state;
    const bool client_ibo = (st_ref.bound_element_array_buffer() == 0u && idx != nullptr);
    const bool client_vbo = st_ref.has_client_vertex_arrays();
    if (!client_ibo && !client_vbo) {
        enc->glDrawElementsOffset(enc, m, c, t, static_cast<GLuint>(reinterpret_cast<uintptr_t>(idx)));
        return;
    }
    if (!client_ibo && client_vbo) {
        // Mixing a server-side IBO with client-side vertex pointers has unknown vertex count
        // without reading back the IBO; refuse cleanly instead of staging a truncated 1-vertex buffer.
        return;
    }
    GLuint tmp_ibo = 0u;
    uint32_t max_vertex = 0u;
    if (client_ibo) {
        const size_t elem_sz = index_type_bytes(t);
        if (elem_sz == 0u) { return; }
        for (GLsizei i = 0; i < c; ++i) {
            uint32_t v = 0u;
            if (t == GL_UNSIGNED_BYTE) { v = static_cast<const uint8_t*>(idx)[i]; }
            else if (t == GL_UNSIGNED_SHORT) { v = static_cast<const uint16_t*>(idx)[i]; }
            else if (t == GL_UNSIGNED_INT) { v = static_cast<const uint32_t*>(idx)[i]; }
            if (v > max_vertex) { max_vertex = v; }
        }
        if (client_vbo && max_vertex >= 0x0FFFFFFFu) {
            return;
        }
        enc->glGenBuffers(enc, 1, &tmp_ibo);
        enc->glBindBuffer(enc, GL_ELEMENT_ARRAY_BUFFER, tmp_ibo);
        enc->glBufferData(enc, GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(static_cast<size_t>(c) * elem_sz), idx, GL_STREAM_DRAW);
    }
    GLuint tmp_vbos[qiv::gfx::GLClientState::kMaxVertexAttribs]{};
    const uint32_t saved_vbo = st_ref.bound_array_buffer();
    if (client_vbo) {
        const GLsizei vcount = static_cast<GLsizei>(max_vertex + 1u);
        for (uint32_t a = 0; a < qiv::gfx::GLClientState::kMaxVertexAttribs; ++a) {
            std::vector<uint8_t> staged;
            if (!st_ref.stage_client_array(a, 0, vcount, staged)) { continue; }
            enc->glGenBuffers(enc, 1, &tmp_vbos[a]);
            enc->glBindBuffer(enc, GL_ARRAY_BUFFER, tmp_vbos[a]);
            enc->glBufferData(enc, GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(staged.size()), staged.data(), GL_STREAM_DRAW);
            const auto& attr = st_ref.attrib(a);
            enc->glVertexAttribPointerOffset(enc, a, attr.size, attr.type, attr.normalized, 0, 0u);
        }
    }
    enc->glDrawElementsOffset(
        enc, m, c, t, client_ibo ? 0u : static_cast<GLuint>(reinterpret_cast<uintptr_t>(idx)));
    if (client_vbo) {
        enc->glBindBuffer(enc, GL_ARRAY_BUFFER, saved_vbo);
        for (GLuint vbo : tmp_vbos) {
            if (vbo != 0u) { enc->glDeleteBuffers(enc, 1, &vbo); }
        }
    }
    if (tmp_ibo != 0u) {
        enc->glBindBuffer(enc, GL_ELEMENT_ARRAY_BUFFER, st_ref.bound_element_array_buffer());
        enc->glDeleteBuffers(enc, 1, &tmp_ibo);
    }
}
QIV_GL_API void glDrawArraysInstanced(GLenum m, GLint f, GLsizei c, GLsizei inst) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glDrawArraysInstanced(e, m, f, c, inst); } }
QIV_GL_API void glDrawElementsInstanced(GLenum m, GLsizei c, GLenum t, const void* idx, GLsizei inst) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glDrawElementsInstancedOffset(e, m, c, t, static_cast<GLuint>(reinterpret_cast<uintptr_t>(idx)), inst); } }
QIV_GL_API void glDrawRangeElements(GLenum m, GLuint s, GLuint en, GLsizei c, GLenum t, const void* idx) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glDrawRangeElementsOffset(e, m, s, en, c, t, static_cast<GLuint>(reinterpret_cast<uintptr_t>(idx))); } }

QIV_GL_API void glScissor(GLint x, GLint y, GLsizei w, GLsizei h) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glScissor(e, x, y, w, h); } }
QIV_GL_API void glBlendFunc(GLenum s, GLenum d) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBlendFunc(e, s, d); } }
QIV_GL_API void glBlendFuncSeparate(GLenum sr, GLenum dr, GLenum sa, GLenum da) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBlendFuncSeparate(e, sr, dr, sa, da); } }
QIV_GL_API void glBlendEquation(GLenum m) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBlendEquation(e, m); } }
QIV_GL_API void glBlendEquationSeparate(GLenum mr, GLenum ma) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBlendEquationSeparate(e, mr, ma); } }
QIV_GL_API void glBlendColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBlendColor(e, r, g, b, a); } }
QIV_GL_API void glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glColorMask(e, r, g, b, a); } }
QIV_GL_API void glDepthFunc(GLenum f) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glDepthFunc(e, f); } }
QIV_GL_API void glDepthMask(GLboolean f) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glDepthMask(e, f); } }
QIV_GL_API void glDepthRangef(GLfloat n, GLfloat f) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glDepthRangef(e, n, f); } }
QIV_GL_API void glClearDepthf(GLfloat d) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glClearDepthf(e, d); } }
QIV_GL_API void glClearStencil(GLint s) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glClearStencil(e, s); } }
QIV_GL_API void glStencilFunc(GLenum f, GLint r, GLuint m) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glStencilFunc(e, f, r, m); } }
QIV_GL_API void glStencilFuncSeparate(GLenum fc, GLenum f, GLint r, GLuint m) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glStencilFuncSeparate(e, fc, f, r, m); } }
QIV_GL_API void glStencilOp(GLenum s, GLenum z, GLenum p) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glStencilOp(e, s, z, p); } }
QIV_GL_API void glStencilOpSeparate(GLenum fc, GLenum s, GLenum d, GLenum p) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glStencilOpSeparate(e, fc, s, d, p); } }
QIV_GL_API void glStencilMask(GLuint m) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glStencilMask(e, m); } }
QIV_GL_API void glStencilMaskSeparate(GLenum fc, GLuint m) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glStencilMaskSeparate(e, fc, m); } }
QIV_GL_API void glCullFace(GLenum m) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glCullFace(e, m); } }
QIV_GL_API void glFrontFace(GLenum m) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glFrontFace(e, m); } }
QIV_GL_API void glLineWidth(GLfloat w) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glLineWidth(e, w); } }
QIV_GL_API void glPolygonOffset(GLfloat f, GLfloat u) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glPolygonOffset(e, f, u); } }
QIV_GL_API void glPixelStorei(GLenum p, GLint v) {
    cur_ctx().state.pixel_storei(p, v);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glPixelStorei(e, p, v); }
}
QIV_GL_API void glHint(GLenum t, GLenum m) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glHint(e, t, m); } }
QIV_GL_API GLboolean glIsEnabled(GLenum c) { auto* e = qiv_asg_get_gl2_encoder(); return e ? e->glIsEnabled(e, c) : GL_FALSE; }
QIV_GL_API void glGetIntegerv(GLenum p, GLint* d) {
    if (d == nullptr) { return; }
    switch (p) {
        case GL_NUM_EXTENSIONS:
            *d = static_cast<GLint>(kCuratedExtensionCount);
            return;
        case GL_MAJOR_VERSION:
            *d = 3;
            return;
        case GL_MINOR_VERSION:
            *d = 0;
            return;
        case GL_NUM_PROGRAM_BINARY_FORMATS:
        case GL_NUM_SHADER_BINARY_FORMATS:
            *d = 0;
            return;
        case GL_NUM_COMPRESSED_TEXTURE_FORMATS:
            *d = static_cast<GLint>(kCompressedTextureFormatCount);
            return;
        case GL_COMPRESSED_TEXTURE_FORMATS:
            std::memcpy(d, kCompressedTextureFormats, sizeof(kCompressedTextureFormats));
            return;
        default:
            break;
    }
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glGetIntegervBuf(e, p, query_pname_arity(p), d); }
}
QIV_GL_API void glGetFloatv(GLenum p, GLfloat* d) { if (auto* e = qiv_asg_get_gl2_encoder(); e && d) { e->glGetFloatvBuf(e, p, query_pname_arity(p), d); } }
QIV_GL_API void glGetBooleanv(GLenum p, GLboolean* d) { if (auto* e = qiv_asg_get_gl2_encoder(); e && d) { e->glGetBooleanvBuf(e, p, query_pname_arity(p), d); } }
QIV_GL_API const GLubyte* glGetString(GLenum n) {
    std::string& slot = cur_ctx().str_cache[n];
    if (n == GL_EXTENSIONS) {
        if (slot.empty()) {
            for (size_t i = 0; i < kCuratedExtensionCount; ++i) {
                if (i > 0u) { slot.push_back(' '); }
                slot.append(kCuratedExtensions[i]);
            }
        }
        return reinterpret_cast<const GLubyte*>(slot.c_str());
    }
    auto* e = qiv_asg_get_gl2_encoder();
    if (!e) { return nullptr; }
    char buf[4096]{};
    (void)e->glGetStringBuf(e, n, static_cast<GLsizei>(sizeof(buf)), buf);
    if (buf[0] == '\0') {
        if (n == GL_VERSION) { slot = "OpenGL ES 3.0 QivPlayer ANGLE"; }
        else if (n == GL_SHADING_LANGUAGE_VERSION) { slot = "OpenGL ES GLSL ES 3.00"; }
        else if (n == GL_VENDOR) { slot = "QivPlayer"; }
        else if (n == GL_RENDERER) { slot = "QivPlayer ANGLE D3D11"; }
        else { slot.clear(); }
    } else {
        slot.assign(buf);
    }
    return reinterpret_cast<const GLubyte*>(slot.c_str());
}
QIV_GL_API const GLubyte* glGetStringi(GLenum n, GLuint i) {
    if (n == GL_EXTENSIONS) {
        if (i < kCuratedExtensionCount) {
            return reinterpret_cast<const GLubyte*>(kCuratedExtensions[i]);
        }
        return nullptr;
    }
    auto* e = qiv_asg_get_gl2_encoder();
    if (!e) { return nullptr; }
    char buf[512]{};
    (void)e->glGetStringiBuf(e, n, i, static_cast<GLsizei>(sizeof(buf)), buf);
    std::string& slot = cur_ctx().str_indexed_cache[(static_cast<uint64_t>(n) << 32) | i];
    slot.assign(buf);
    return reinterpret_cast<const GLubyte*>(slot.c_str());
}

QIV_GL_API void glGenTextures(GLsizei n, GLuint* t) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && t) {
        e->glGenTextures(e, n, t);
        auto& ctx = cur_ctx();
        for (GLsizei i = 0; i < n; ++i) { ctx.known_textures.insert(t[i]); }
    }
}
QIV_GL_API void glDeleteTextures(GLsizei n, const GLuint* t) {
    if (n > 0 && t) {
        auto& ctx = cur_ctx();
        for (GLsizei i = 0; i < n; ++i) { ctx.known_textures.erase(t[i]); }
    }
    if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && t) { e->glDeleteTextures(e, n, t); }
}
QIV_GL_API GLboolean glIsTexture(GLuint texture) {
    return (texture != 0u && cur_ctx().known_textures.contains(texture)) ? GL_TRUE : GL_FALSE;
}
QIV_GL_API void glBindTexture(GLenum t, GLuint tex) {
    auto& ctx = cur_ctx();
    if (tex != 0u) { ctx.known_textures.insert(tex); }
    ctx.state.bind_texture(t, tex);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBindTexture(e, t, tex); }
}
QIV_GL_API void glActiveTexture(GLenum t) {
    cur_ctx().state.active_texture(t);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glActiveTexture(e, t); }
}
QIV_GL_API void glTexImage2D(GLenum t, GLint lv, GLint ifmt, GLsizei w, GLsizei h, GLint b, GLenum fmt, GLenum type, const void* px) {
    if (auto* e = qiv_asg_get_gl2_encoder()) {
        const uint32_t bytes = px ? static_cast<uint32_t>(cur_ctx().state.compute_pixel_data_bytes(w, h, fmt, type, false)) : 0u;
        e->glTexImage2DBuf(e, t, lv, ifmt, w, h, b, fmt, type, px, bytes);
    }
}
QIV_GL_API void glTexSubImage2D(GLenum t, GLint lv, GLint xo, GLint yo, GLsizei w, GLsizei h, GLenum fmt, GLenum type, const void* px) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && px) {
        const uint32_t bytes = static_cast<uint32_t>(cur_ctx().state.compute_pixel_data_bytes(w, h, fmt, type, false));
        e->glTexSubImage2DBuf(e, t, lv, xo, yo, w, h, fmt, type, px, bytes);
    }
}
QIV_GL_API void glTexStorage2D(GLenum t, GLsizei lv, GLenum fmt, GLsizei w, GLsizei h) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glTexStorage2D(e, t, lv, fmt, w, h); } }
QIV_GL_API void glCompressedTexImage2D(GLenum t, GLint lv, GLenum fmt, GLsizei w, GLsizei h, GLint b, GLsizei sz, const void* d) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && d && sz >= 0) { e->glCompressedTexImage2D(e, t, lv, fmt, w, h, b, sz, d); }
}
QIV_GL_API void glCompressedTexSubImage2D(GLenum t, GLint lv, GLint xo, GLint yo, GLsizei w, GLsizei h, GLenum fmt, GLsizei sz, const void* d) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && d && sz >= 0) { e->glCompressedTexSubImage2D(e, t, lv, xo, yo, w, h, fmt, sz, d); }
}
QIV_GL_API void glCopyTexImage2D(GLenum t, GLint lv, GLenum fmt, GLint x, GLint y, GLsizei w, GLsizei h, GLint b) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glCopyTexImage2D(e, t, lv, fmt, x, y, w, h, b); } }
QIV_GL_API void glCopyTexSubImage2D(GLenum t, GLint lv, GLint xo, GLint yo, GLint x, GLint y, GLsizei w, GLsizei h) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glCopyTexSubImage2D(e, t, lv, xo, yo, x, y, w, h); } }
QIV_GL_API void glTexParameteri(GLenum t, GLenum p, GLint v) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glTexParameteri(e, t, p, v); } }
QIV_GL_API void glTexParameterf(GLenum t, GLenum p, GLfloat v) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glTexParameterf(e, t, p, v); } }
QIV_GL_API void glTexParameteriv(GLenum t, GLenum p, const GLint* v) { if (v) { glTexParameteri(t, p, v[0]); } }
QIV_GL_API void glTexParameterfv(GLenum t, GLenum p, const GLfloat* v) { if (v) { glTexParameterf(t, p, v[0]); } }
QIV_GL_API void glGenerateMipmap(GLenum t) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glGenerateMipmap(e, t); } }
QIV_GL_API void glGenSamplers(GLsizei c, GLuint* s) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && s) { e->glGenSamplers(e, c, s); } }
QIV_GL_API void glDeleteSamplers(GLsizei c, const GLuint* s) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && s) { e->glDeleteSamplers(e, c, s); } }
QIV_GL_API void glBindSampler(GLuint u, GLuint s) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBindSampler(e, u, s); } }
QIV_GL_API void glSamplerParameteri(GLuint s, GLenum p, GLint v) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glSamplerParameteri(e, s, p, v); } }
QIV_GL_API void glSamplerParameterf(GLuint s, GLenum p, GLfloat v) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glSamplerParameterf(e, s, p, v); } }
QIV_GL_API void glSamplerParameteriv(GLuint s, GLenum p, const GLint* v) { if (v) { glSamplerParameteri(s, p, v[0]); } }

QIV_GL_API void glGenFramebuffers(GLsizei n, GLuint* f) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && f) { e->glGenFramebuffers(e, n, f); } }
QIV_GL_API void glDeleteFramebuffers(GLsizei n, const GLuint* f) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && f) { e->glDeleteFramebuffers(e, n, f); } }
QIV_GL_API void glBindFramebuffer(GLenum t, GLuint f) {
    cur_ctx().state.bind_framebuffer(t, f);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBindFramebuffer(e, t, f); }
}
QIV_GL_API void glFramebufferTexture2D(GLenum t, GLenum a, GLenum tt, GLuint tex, GLint lv) {
    auto& ctx = cur_ctx();
    const GLuint fbo = (t == GL_READ_FRAMEBUFFER) ? ctx.state.bound_read_fbo() : ctx.state.bound_draw_fbo();
    ctx.fbo_attachments[fbo_attach_key(fbo, a)] = FboAttachmentMeta{
        tex ? static_cast<GLenum>(GL_TEXTURE) : static_cast<GLenum>(GL_NONE), tex, lv};
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glFramebufferTexture2D(e, t, a, tt, tex, lv); }
}
QIV_GL_API void glFramebufferRenderbuffer(GLenum t, GLenum a, GLenum rt, GLuint rb) {
    auto& ctx = cur_ctx();
    const GLuint fbo = (t == GL_READ_FRAMEBUFFER) ? ctx.state.bound_read_fbo() : ctx.state.bound_draw_fbo();
    ctx.fbo_attachments[fbo_attach_key(fbo, a)] = FboAttachmentMeta{
        rb ? static_cast<GLenum>(GL_RENDERBUFFER) : static_cast<GLenum>(GL_NONE), rb, 0};
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glFramebufferRenderbuffer(e, t, a, rt, rb); }
}
QIV_GL_API void glGetFramebufferAttachmentParameteriv(GLenum target, GLenum attachment, GLenum pname, GLint* params) {
    if (params == nullptr) { return; }
    auto& ctx = cur_ctx();
    const GLuint fbo = (target == GL_READ_FRAMEBUFFER) ? ctx.state.bound_read_fbo() : ctx.state.bound_draw_fbo();
    if (fbo == 0u) {
        switch (pname) {
            case GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE: *params = GL_FRAMEBUFFER_DEFAULT; return;
            case GL_FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING: *params = GL_LINEAR; return;
            case GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE: *params = GL_UNSIGNED_NORMALIZED; return;
            case GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE:
            case GL_FRAMEBUFFER_ATTACHMENT_GREEN_SIZE:
            case GL_FRAMEBUFFER_ATTACHMENT_BLUE_SIZE:
            case GL_FRAMEBUFFER_ATTACHMENT_ALPHA_SIZE: *params = 8; return;
            case GL_FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE: *params = 24; return;
            case GL_FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE: *params = 8; return;
            default: *params = 0; return;
        }
    }
    auto it = ctx.fbo_attachments.find(fbo_attach_key(fbo, attachment));
    const FboAttachmentMeta meta = (it != ctx.fbo_attachments.end()) ? it->second : FboAttachmentMeta{};
    switch (pname) {
        case GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE: *params = static_cast<GLint>(meta.type); break;
        case GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME: *params = static_cast<GLint>(meta.name); break;
        case GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL: *params = meta.level; break;
        case GL_FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING: *params = GL_LINEAR; break;
        case GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE: *params = GL_UNSIGNED_NORMALIZED; break;
        case GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE:
        case GL_FRAMEBUFFER_ATTACHMENT_GREEN_SIZE:
        case GL_FRAMEBUFFER_ATTACHMENT_BLUE_SIZE:
        case GL_FRAMEBUFFER_ATTACHMENT_ALPHA_SIZE: *params = 8; break;
        case GL_FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE:
            *params = (attachment == GL_DEPTH_ATTACHMENT || attachment == GL_DEPTH_STENCIL_ATTACHMENT) ? 24 : 0; break;
        case GL_FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE:
            *params = (attachment == GL_STENCIL_ATTACHMENT || attachment == GL_DEPTH_STENCIL_ATTACHMENT) ? 8 : 0; break;
        default: *params = 0; break;
    }
}
QIV_GL_API GLenum glCheckFramebufferStatus(GLenum t) { auto* e = qiv_asg_get_gl2_encoder(); return e ? e->glCheckFramebufferStatus(e, t) : 0u; }
QIV_GL_API void glBlitFramebuffer(GLint sx0, GLint sy0, GLint sx1, GLint sy1, GLint dx0, GLint dy0, GLint dx1, GLint dy1, GLbitfield m, GLenum f) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBlitFramebuffer(e, sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, m, f); } }
QIV_GL_API void glReadBuffer(GLenum s) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glReadBuffer(e, s); } }
QIV_GL_API void glDrawBuffers(GLsizei n, const GLenum* b) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && b) { e->glDrawBuffers(e, n, b); } }
QIV_GL_API void glInvalidateFramebuffer(GLenum t, GLsizei n, const GLenum* a) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && a) { e->glInvalidateFramebuffer(e, t, n, a); } }
QIV_GL_API void glInvalidateSubFramebuffer(GLenum t, GLsizei n, const GLenum* a, GLint, GLint, GLsizei, GLsizei) {
    glInvalidateFramebuffer(t, n, a);
}
QIV_GL_API void glGenRenderbuffers(GLsizei n, GLuint* r) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && r) { e->glGenRenderbuffers(e, n, r); } }
QIV_GL_API void glDeleteRenderbuffers(GLsizei n, const GLuint* r) {
    if (n > 0 && r) {
        auto& ctx = cur_ctx();
        for (GLsizei i = 0; i < n; ++i) { ctx.rbo_meta.erase(r[i]); }
    }
    if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && r) { e->glDeleteRenderbuffers(e, n, r); }
}
QIV_GL_API void glBindRenderbuffer(GLenum t, GLuint r) {
    cur_ctx().bound_rbo = r;
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBindRenderbuffer(e, t, r); }
}
QIV_GL_API void glRenderbufferStorage(GLenum t, GLenum fmt, GLsizei w, GLsizei h) {
    auto& ctx = cur_ctx();
    if (ctx.bound_rbo != 0u) { ctx.rbo_meta[ctx.bound_rbo] = RenderbufferMeta{w, h, fmt}; }
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glRenderbufferStorage(e, t, fmt, w, h); }
}
QIV_GL_API void glRenderbufferStorageMultisample(GLenum t, GLsizei s, GLenum fmt, GLsizei w, GLsizei h) {
    auto& ctx = cur_ctx();
    if (ctx.bound_rbo != 0u) { ctx.rbo_meta[ctx.bound_rbo] = RenderbufferMeta{w, h, fmt}; }
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glRenderbufferStorageMultisample(e, t, s, fmt, w, h); }
}
QIV_GL_API void glGetRenderbufferParameteriv(GLenum, GLenum pname, GLint* params) {
    if (params == nullptr) { return; }
    auto& ctx = cur_ctx();
    auto it = ctx.rbo_meta.find(ctx.bound_rbo);
    const RenderbufferMeta m = (it != ctx.rbo_meta.end()) ? it->second : RenderbufferMeta{};
    switch (pname) {
        case GL_RENDERBUFFER_WIDTH: *params = m.width; break;
        case GL_RENDERBUFFER_HEIGHT: *params = m.height; break;
        case GL_RENDERBUFFER_INTERNAL_FORMAT: *params = static_cast<GLint>(m.internal_format); break;
        case GL_RENDERBUFFER_RED_SIZE:
        case GL_RENDERBUFFER_GREEN_SIZE:
        case GL_RENDERBUFFER_BLUE_SIZE:
        case GL_RENDERBUFFER_ALPHA_SIZE: *params = 8; break;
        case GL_RENDERBUFFER_DEPTH_SIZE:
            *params = (m.internal_format == GL_DEPTH_COMPONENT24 || m.internal_format == GL_DEPTH24_STENCIL8) ? 24 : 0; break;
        case GL_RENDERBUFFER_STENCIL_SIZE:
            *params = (m.internal_format == GL_STENCIL_INDEX8 || m.internal_format == GL_DEPTH24_STENCIL8) ? 8 : 0; break;
        case GL_RENDERBUFFER_SAMPLES: *params = 0; break;
        default: *params = 0; break;
    }
}
QIV_GL_API void glGetInternalformativ(GLenum, GLenum, GLenum pname, GLsizei bufSize, GLint* params) {
    if (params == nullptr || bufSize <= 0) { return; }
    // OpenGL ES 3.0 requires GL_RENDERBUFFER color formats to support >=4x MSAA (forwarded to
    // ANGLE's glRenderbufferStorageMultisample), independent of window EGLConfig EGL_SAMPLES=0.
    // Skia Ganesh aborts validate_backend_texture() if GL_NUM_SAMPLE_COUNTS is 0.
    if (pname == GL_NUM_SAMPLE_COUNTS) {
        params[0] = 1;
    } else if (pname == GL_SAMPLES) {
        params[0] = 4;
    } else {
        params[0] = 0;
    }
}

QIV_GL_API GLsync glFenceSync(GLenum, GLbitfield) {
    auto* conn = qiv_asg_thread_connection();
    if (!conn) { return nullptr; }
    const uint64_t id = conn->rc().rcCreateSync(&conn->rc());
    auto* sync = reinterpret_cast<GLsync>(static_cast<uintptr_t>(id));
    if (sync != nullptr) { cur_ctx().live_syncs.insert(sync); }
    return sync;
}
QIV_GL_API GLboolean glIsSync(GLsync sync) {
    return (sync != nullptr && cur_ctx().live_syncs.contains(sync)) ? GL_TRUE : GL_FALSE;
}
QIV_GL_API void glDeleteSync(GLsync sync) {
    if (sync == nullptr) { return; }
    cur_ctx().live_syncs.erase(sync);
    if (auto* conn = qiv_asg_thread_connection()) {
        conn->rc().rcDestroySync(&conn->rc(), static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sync)));
    }
}
QIV_GL_API GLenum glClientWaitSync(GLsync sync, GLbitfield, GLuint64 timeout) {
    auto* conn = qiv_asg_thread_connection();
    if (!conn || sync == nullptr) { return GL_WAIT_FAILED; }
    const int32_t r = conn->rc().rcClientWaitSync(
        &conn->rc(), static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sync)), timeout);
    if (r == 1) { return GL_CONDITION_SATISFIED; }
    if (r == 0) { return GL_TIMEOUT_EXPIRED; }
    return GL_WAIT_FAILED;
}
QIV_GL_API void glWaitSync(GLsync sync, GLbitfield, GLuint64) {
    if (auto* conn = qiv_asg_thread_connection(); conn && sync != nullptr) {
        (void)conn->rc().rcClientWaitSync(
            &conn->rc(), static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sync)), 1000000000ULL);
    }
}

QIV_GL_API void glGenQueries(GLsizei n, GLuint* ids) {
    if (n <= 0 || ids == nullptr) { return; }
    auto& ctx = cur_ctx();
    for (GLsizei i = 0; i < n; ++i) { ids[i] = ctx.next_query_id++; }
}
QIV_GL_API void glDeleteQueries(GLsizei, const GLuint*) {}
QIV_GL_API void glBeginQuery(GLenum, GLuint) {}
QIV_GL_API void glEndQuery(GLenum) {}
QIV_GL_API void glGetQueryiv(GLenum, GLenum pname, GLint* params) {
    if (params != nullptr) { *params = (pname == GL_CURRENT_QUERY) ? 0 : 0; }
}
QIV_GL_API void glGetQueryObjectuiv(GLuint, GLenum pname, GLuint* params) {
    if (params != nullptr) { *params = (pname == GL_QUERY_RESULT_AVAILABLE) ? GL_TRUE : 1u; }
}

QIV_GL_API void glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, void* px) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && px) {
        const uint32_t bytes = static_cast<uint32_t>(cur_ctx().state.compute_pixel_data_bytes(w, h, fmt, type, true));
        if (bytes > 0u) {
            e->glReadPixelsBuf(e, x, y, w, h, fmt, type, px, bytes);
        }
    }
}
QIV_GL_API void glEGLImageTargetTexture2DOES(GLenum target, GLeglImageOES image) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && image != nullptr) {
        e->glEGLImageTargetTexture2DOES(e, target, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(image)));
    }
}
QIV_GL_API void glEGLImageTargetRenderbufferStorageOES(GLenum target, GLeglImageOES image) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && image != nullptr) {
        e->glEGLImageTargetRenderbufferStorageOES(e, target, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(image)));
    }
}

} // extern "C"
