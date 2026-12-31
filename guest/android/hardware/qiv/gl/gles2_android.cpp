// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Android vendor libGLESv2_qiv.so: OpenGL ES 3.0 + OES_EGL_image client library
// backed by emugen gles2_qiv encoder + GLClientState over /dev/qiv_asg.

#include "gl_client_state.hpp"
#include "ibo_shadow_cache.hpp"
#include "qiv_asg_client.hpp"
#include "qiv_egl_config_logic.hpp"
#include "qiv_gpu_identity.hpp"

#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>
#include <sys/system_properties.h>

#include <algorithm>
#include <array>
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
uint32_t qiv_egl_current_context_gles_version(void);
uint32_t qiv_egl_current_share_group_id(void);
void qiv_egl_register_context_destroy_callback(void (*cb)(uint32_t));
void qiv_egl_register_share_group_destroy_callback(void (*cb)(uint32_t));
}

namespace {

// Curated extension set matching 100% of functions exported by libGLESv2_qiv.so so
// Skia Ganesh (GrGLInterface::validate) never expects unexported extension entrypoints.
constexpr const char* kCuratedExtensionsEs30[] = {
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
    "GL_OES_compressed_ETC1_RGB8_texture",
    "GL_KHR_texture_compression_astc_ldr",
};
constexpr size_t kCuratedExtensionEs30Count =
    sizeof(kCuratedExtensionsEs30) / sizeof(kCuratedExtensionsEs30[0]);

constexpr const char* kCuratedExtensionsEs32Extra[] = {
    "GL_KHR_debug",
    "GL_EXT_copy_image",
    "GL_EXT_draw_elements_base_vertex",
    "GL_EXT_texture_buffer",
    "GL_EXT_texture_cube_map_array",
    "GL_EXT_gpu_shader5",
    "GL_EXT_shader_io_blocks",
    "GL_OES_sample_variables",
    "GL_OES_shader_multisample_interpolation",
};
constexpr size_t kCuratedExtensionEs32ExtraCount =
    sizeof(kCuratedExtensionsEs32Extra) / sizeof(kCuratedExtensionsEs32Extra[0]);

bool is_es32_active() noexcept {
    char prop_buf[PROP_VALUE_MAX]{};
    if (__system_property_get("ro.opengles.version", prop_buf) <= 0 ||
        qiv::gfx::qiv_parse_opengles_version_prop(prop_buf) < 0x30002u) {
        return false;
    }
    return qiv_egl_current_context_gles_version() >= 0x30002u;
}

size_t active_extension_count() noexcept {
    return is_es32_active()
               ? (kCuratedExtensionEs30Count + kCuratedExtensionEs32ExtraCount)
               : kCuratedExtensionEs30Count;
}

const char* active_extension_at(size_t idx) noexcept {
    if (idx < kCuratedExtensionEs30Count) {
        return kCuratedExtensionsEs30[idx];
    }
    if (is_es32_active()) {
        const size_t extra = idx - kCuratedExtensionEs30Count;
        if (extra < kCuratedExtensionEs32ExtraCount) {
            return kCuratedExtensionsEs32Extra[extra];
        }
    }
    return nullptr;
}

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
    GLsizei samples = 0;
};

struct FboAttachmentMeta {
    GLenum type = GL_NONE;
    GLuint name = 0;
    GLint level = 0;
};

struct GlShareGroupState {
    std::mutex ibo_mu;
    qiv::gfx::IboShadowCache ibo_shadow;
};

struct GlContextState {
    qiv::gfx::GLClientState state;
    std::unordered_map<GLenum, std::string> str_cache;
    std::unordered_map<uint64_t, std::string> str_indexed_cache;
    std::unordered_map<GLenum, GLuint> bound_buffers;
    std::unordered_map<GLuint, BufferMeta> buffer_meta;
    std::unordered_map<GLuint, MappedBuffer> mapped_buffers; // Keyed by buffer_id (not target)
    std::unordered_set<GLuint> known_buffers;
    std::unordered_set<GLuint> known_textures;
    std::unordered_set<GLuint> known_fbos;
    std::unordered_set<GLuint> known_rbos;
    std::unordered_set<GLuint> known_programs;
    std::unordered_set<GLuint> known_shaders;
    std::unordered_set<GLuint> known_vaos;
    std::unordered_set<GLuint> known_samplers;
    std::unordered_set<GLuint> known_queries;
    std::unordered_set<GLuint> known_tfs;
    std::unordered_set<GLuint> known_pipelines;
    std::unordered_map<GLuint, std::string> shader_sources;
    std::unordered_map<GLuint, std::vector<GLuint>> program_shaders;
    GLuint bound_rbo = 0u;
    std::unordered_map<GLuint, RenderbufferMeta> rbo_meta;
    std::unordered_map<uint64_t, FboAttachmentMeta> fbo_attachments;
    std::unordered_set<GLsync> live_syncs;
    GLuint next_query_id = 1u;
    GLuint next_tf_id = 1u;
    GLDEBUGPROC debug_callback = nullptr;
    const void* debug_user_param = nullptr;
    uint32_t debug_group_depth = 0u;
    std::unordered_map<uint64_t, std::string> object_labels;
    std::unordered_map<uintptr_t, std::string> ptr_labels;
};

std::mutex g_ctx_states_mu;
std::unordered_map<uint32_t, std::shared_ptr<GlContextState>> g_ctx_states;
thread_local GlContextState g_fallback_ctx_state;

std::mutex g_share_groups_mu;
std::unordered_map<uint32_t, std::shared_ptr<GlShareGroupState>> g_share_groups;
GlShareGroupState g_fallback_share_group;

void on_egl_context_destroyed(uint32_t ctx_id) {
    std::lock_guard lock(g_ctx_states_mu);
    g_ctx_states.erase(ctx_id);
}

void on_egl_share_group_destroyed(uint32_t sg_id) {
    std::lock_guard lock(g_share_groups_mu);
    g_share_groups.erase(sg_id);
}

struct GlContextCallbackRegistrar {
    GlContextCallbackRegistrar() {
        qiv_egl_register_context_destroy_callback(&on_egl_context_destroyed);
        qiv_egl_register_share_group_destroy_callback(&on_egl_share_group_destroyed);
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

std::shared_ptr<GlShareGroupState> cur_share_group() {
    const uint32_t sg_id = qiv_egl_current_share_group_id();
    if (sg_id == 0u) {
        return std::shared_ptr<GlShareGroupState>(&g_fallback_share_group, [](GlShareGroupState*) {});
    }
    std::lock_guard lock(g_share_groups_mu);
    auto& ptr = g_share_groups[sg_id];
    if (!ptr) {
        ptr = std::make_shared<GlShareGroupState>();
    }
    return ptr;
}

uint64_t fbo_attach_key(GLuint fbo, GLenum attachment) noexcept {
    return (static_cast<uint64_t>(fbo) << 32) | static_cast<uint64_t>(attachment);
}

GLuint current_bound_buffer(GlContextState& ctx, GLenum target) noexcept {
    if (target == GL_ELEMENT_ARRAY_BUFFER) {
        return ctx.state.bound_element_array_buffer();
    }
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
QIV_GL_API void glClearBufferfv(GLenum buffer, GLint drawbuffer, const GLfloat* value) {
    if (auto* enc = qiv_asg_get_gl2_encoder(); enc && value) {
        const GLsizei count = (buffer == GL_COLOR) ? 4 : 1;
        enc->glClearBufferfvBuf(enc, buffer, drawbuffer, count, value);
    }
}
QIV_GL_API void glClearBufferiv(GLenum buffer, GLint drawbuffer, const GLint* value) {
    if (auto* enc = qiv_asg_get_gl2_encoder(); enc && value) {
        const GLsizei count = (buffer == GL_COLOR) ? 4 : 1;
        enc->glClearBufferivBuf(enc, buffer, drawbuffer, count, value);
    }
}
QIV_GL_API void glClearBufferuiv(GLenum buffer, GLint drawbuffer, const GLuint* value) {
    if (auto* enc = qiv_asg_get_gl2_encoder(); enc && value) {
        const GLsizei count = (buffer == GL_COLOR) ? 4 : 1;
        enc->glClearBufferuivBuf(enc, buffer, drawbuffer, count, value);
    }
}
QIV_GL_API void glClearBufferfi(GLenum buffer, GLint drawbuffer, GLfloat depth, GLint stencil) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glClearBufferfi(enc, buffer, drawbuffer, depth, stencil);
    }
}
QIV_GL_API void glSampleCoverage(GLfloat value, GLboolean invert) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) { enc->glSampleCoverage(enc, value, invert); }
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
    const GLuint s = enc ? enc->glCreateShader(enc, type) : 0u;
    if (s != 0u) { cur_ctx().known_shaders.insert(s); }
    return s;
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
    cur_ctx().shader_sources[shader] = combined;
    enc->glShaderString(enc, shader, combined.c_str(), static_cast<GLsizei>(combined.size()));
}
QIV_GL_API void glGetShaderSource(GLuint shader, GLsizei bufSize, GLsizei* length, GLchar* source) {
    auto& ctx = cur_ctx();
    auto it = ctx.shader_sources.find(shader);
    const std::string& src = (it != ctx.shader_sources.end()) ? it->second : std::string();
    const GLsizei copy_len = (bufSize > 0 && source != nullptr)
                                 ? static_cast<GLsizei>(src.size() < static_cast<size_t>(bufSize - 1)
                                                            ? src.size()
                                                            : static_cast<size_t>(bufSize - 1))
                                 : 0;
    if (source != nullptr && bufSize > 0) {
        if (copy_len > 0) { std::memcpy(source, src.data(), static_cast<size_t>(copy_len)); }
        source[copy_len] = '\0';
    }
    if (length != nullptr) { *length = copy_len; }
}
QIV_GL_API void glReleaseShaderCompiler(void) {}
QIV_GL_API void glShaderBinary(GLsizei, const GLuint*, GLenum, const void*, GLsizei) {}
QIV_GL_API GLboolean glIsShader(GLuint s) {
    return (s != 0u && cur_ctx().known_shaders.contains(s)) ? GL_TRUE : GL_FALSE;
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
QIV_GL_API void glDeleteShader(GLuint s) {
    auto& ctx = cur_ctx();
    ctx.known_shaders.erase(s);
    ctx.shader_sources.erase(s);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glDeleteShader(e, s); }
}
QIV_GL_API GLuint glCreateProgram(void) {
    auto* e = qiv_asg_get_gl2_encoder();
    const GLuint p = e ? e->glCreateProgram(e) : 0u;
    if (p != 0u) { cur_ctx().known_programs.insert(p); }
    return p;
}
QIV_GL_API GLboolean glIsProgram(GLuint p) {
    return (p != 0u && cur_ctx().known_programs.contains(p)) ? GL_TRUE : GL_FALSE;
}
QIV_GL_API void glAttachShader(GLuint p, GLuint s) {
    auto& vec = cur_ctx().program_shaders[p];
    bool exists = false;
    for (GLuint cur : vec) { if (cur == s) { exists = true; break; } }
    if (!exists) { vec.push_back(s); }
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glAttachShader(e, p, s); }
}
QIV_GL_API void glDetachShader(GLuint p, GLuint s) {
    auto& ctx = cur_ctx();
    if (auto it = ctx.program_shaders.find(p); it != ctx.program_shaders.end()) {
        auto& vec = it->second;
        for (auto vit = vec.begin(); vit != vec.end(); ++vit) {
            if (*vit == s) { vec.erase(vit); break; }
        }
    }
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glDetachShader(e, p, s); }
}
QIV_GL_API void glGetAttachedShaders(GLuint p, GLsizei maxCount, GLsizei* count, GLuint* shaders) {
    auto& ctx = cur_ctx();
    auto it = ctx.program_shaders.find(p);
    GLsizei n = 0;
    if (it != ctx.program_shaders.end() && maxCount > 0 && shaders != nullptr) {
        const size_t lim = it->second.size() < static_cast<size_t>(maxCount)
                               ? it->second.size()
                               : static_cast<size_t>(maxCount);
        for (size_t i = 0; i < lim; ++i) { shaders[i] = it->second[i]; }
        n = static_cast<GLsizei>(lim);
    }
    if (count != nullptr) { *count = n; }
}
QIV_GL_API void glLinkProgram(GLuint p) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glLinkProgram(e, p); } }
QIV_GL_API void glValidateProgram(GLuint p) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glValidateProgram(e, p); } }
QIV_GL_API void glGetProgramiv(GLuint p, GLenum n, GLint* out) {
    if (out == nullptr) { return; }
    if (n == GL_PROGRAM_BINARY_LENGTH) {
        *out = 0;
        return;
    }
    if (auto* e = qiv_asg_get_gl2_encoder()) {
        if (n == GL_COMPUTE_WORK_GROUP_SIZE) {
            e->glGetProgramivBuf(e, p, n, 3, out);
            return;
        }
        e->glGetProgramiv(e, p, n, out);
    }
}
QIV_GL_API void glGetProgramInfoLog(GLuint p, GLsizei n, GLsizei* l, GLchar* buf) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n >= 0) { e->glGetProgramInfoLog(e, p, buf ? n : 0, l, buf); } }
QIV_GL_API void glGetProgramBinary(GLuint, GLsizei, GLsizei* length, GLenum*, void*) {
    if (length != nullptr) { *length = 0; }
}
QIV_GL_API void glProgramBinary(GLuint, GLenum, const void*, GLsizei) {}
QIV_GL_API void glProgramParameteri(GLuint program, GLenum pname, GLint value) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glProgramParameteri(e, program, pname, value); }
}
QIV_GL_API void glUseProgram(GLuint p) {
    cur_ctx().state.use_program(p);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUseProgram(e, p); }
}
QIV_GL_API void glDeleteProgram(GLuint p) {
    auto& ctx = cur_ctx();
    ctx.known_programs.erase(p);
    ctx.program_shaders.erase(p);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glDeleteProgram(e, p); }
}
QIV_GL_API GLint glGetUniformLocation(GLuint p, const GLchar* n) { auto* e = qiv_asg_get_gl2_encoder(); return (e && n) ? e->glGetUniformLocation(e, p, n) : -1; }
QIV_GL_API GLint glGetAttribLocation(GLuint p, const GLchar* n) { auto* e = qiv_asg_get_gl2_encoder(); return (e && n) ? e->glGetAttribLocation(e, p, n) : -1; }
QIV_GL_API void glBindAttribLocation(GLuint p, GLuint i, const GLchar* n) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n) { e->glBindAttribLocation(e, p, i, n); } }
QIV_GL_API GLint glGetFragDataLocation(GLuint p, const GLchar* n) { auto* e = qiv_asg_get_gl2_encoder(); return (e && n) ? e->glGetFragDataLocation(e, p, n) : -1; }
QIV_GL_API void glGetActiveAttrib(GLuint p, GLuint idx, GLsizei bufSize, GLsizei* len, GLint* size, GLenum* type, GLchar* name) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && bufSize >= 0) {
        e->glGetActiveAttribBuf(e, p, idx, name ? bufSize : 0, len, size, type, name);
    }
}
QIV_GL_API void glGetActiveUniform(GLuint p, GLuint idx, GLsizei bufSize, GLsizei* len, GLint* size, GLenum* type, GLchar* name) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && bufSize >= 0) {
        e->glGetActiveUniformBuf(e, p, idx, name ? bufSize : 0, len, size, type, name);
    }
}
QIV_GL_API void glGetUniformIndices(GLuint program, GLsizei uniformCount, const GLchar* const* uniformNames, GLuint* uniformIndices) {
    if (uniformCount <= 0 || uniformNames == nullptr || uniformIndices == nullptr) { return; }
    for (GLsizei i = 0; i < uniformCount; ++i) { uniformIndices[i] = GL_INVALID_INDEX; }
    GLint active_count = 0;
    glGetProgramiv(program, GL_ACTIVE_UNIFORMS, &active_count);
    if (active_count <= 0) { return; }
    std::unordered_map<std::string, GLuint> name_to_idx;
    name_to_idx.reserve(static_cast<size_t>(active_count));
    char buf[512]{};
    for (GLint u = 0; u < active_count; ++u) {
        GLsizei len = 0;
        GLint sz = 0;
        GLenum tp = 0;
        glGetActiveUniform(program, static_cast<GLuint>(u), static_cast<GLsizei>(sizeof(buf)), &len, &sz, &tp, buf);
        if (len > 0) { name_to_idx.emplace(std::string(buf, static_cast<size_t>(len)), static_cast<GLuint>(u)); }
    }
    for (GLsizei i = 0; i < uniformCount; ++i) {
        if (uniformNames[i] == nullptr) { continue; }
        if (auto it = name_to_idx.find(uniformNames[i]); it != name_to_idx.end()) {
            uniformIndices[i] = it->second;
        }
    }
}
QIV_GL_API void glGetActiveUniformsiv(GLuint p, GLsizei count, const GLuint* indices, GLenum pname, GLint* params) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && count > 0 && indices && params) {
        e->glGetActiveUniformsiv(e, p, count, indices, pname, params);
    }
}
QIV_GL_API void glGetActiveUniformBlockName(GLuint p, GLuint idx, GLsizei bufSize, GLsizei* len, GLchar* name) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && bufSize >= 0) {
        e->glGetActiveUniformBlockNameBuf(e, p, idx, name ? bufSize : 0, len, name);
    }
}
QIV_GL_API void glGetActiveUniformBlockiv(GLuint p, GLuint idx, GLenum pname, GLint* params) {
    auto* e = qiv_asg_get_gl2_encoder();
    if (!e || params == nullptr) { return; }
    GLsizei count = 1;
    if (pname == GL_UNIFORM_BLOCK_ACTIVE_UNIFORM_INDICES) {
        GLint n = 0;
        e->glGetActiveUniformBlockivBuf(e, p, idx, GL_UNIFORM_BLOCK_ACTIVE_UNIFORMS, 1, &n);
        if (n <= 0) { return; }
        count = (n < 1024) ? n : 1024;
    }
    e->glGetActiveUniformBlockivBuf(e, p, idx, pname, count, params);
}
QIV_GL_API void glGetUniformfv(GLuint p, GLint loc, GLfloat* params) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && params) { e->glGetUniformfvBuf(e, p, loc, 1, params); }
}
QIV_GL_API void glGetUniformiv(GLuint p, GLint loc, GLint* params) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && params) { e->glGetUniformivBuf(e, p, loc, 1, params); }
}
QIV_GL_API void glGetUniformuiv(GLuint p, GLint loc, GLuint* params) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && params) { e->glGetUniformuivBuf(e, p, loc, 1, params); }
}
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
QIV_GL_API void glUniformMatrix2x3fv(GLint l, GLsizei c, GLboolean t, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glUniformMatrix2x3fv(e, l, c, t, v); } }
QIV_GL_API void glUniformMatrix3x2fv(GLint l, GLsizei c, GLboolean t, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glUniformMatrix3x2fv(e, l, c, t, v); } }
QIV_GL_API void glUniformMatrix2x4fv(GLint l, GLsizei c, GLboolean t, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glUniformMatrix2x4fv(e, l, c, t, v); } }
QIV_GL_API void glUniformMatrix4x2fv(GLint l, GLsizei c, GLboolean t, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glUniformMatrix4x2fv(e, l, c, t, v); } }
QIV_GL_API void glUniformMatrix3x4fv(GLint l, GLsizei c, GLboolean t, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glUniformMatrix3x4fv(e, l, c, t, v); } }
QIV_GL_API void glUniformMatrix4x3fv(GLint l, GLsizei c, GLboolean t, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glUniformMatrix4x3fv(e, l, c, t, v); } }
QIV_GL_API void glUniform1ui(GLint l, GLuint v0) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUniform1ui(e, l, v0); } }
QIV_GL_API void glUniform2ui(GLint l, GLuint v0, GLuint v1) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUniform2ui(e, l, v0, v1); } }
QIV_GL_API void glUniform3ui(GLint l, GLuint v0, GLuint v1, GLuint v2) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUniform3ui(e, l, v0, v1, v2); } }
QIV_GL_API void glUniform4ui(GLint l, GLuint v0, GLuint v1, GLuint v2, GLuint v3) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUniform4ui(e, l, v0, v1, v2, v3); } }
QIV_GL_API void glUniform1uiv(GLint l, GLsizei c, const GLuint* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glUniform1uiv(e, l, c, v); } }
QIV_GL_API void glUniform2uiv(GLint l, GLsizei c, const GLuint* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glUniform2uiv(e, l, c, v); } }
QIV_GL_API void glUniform3uiv(GLint l, GLsizei c, const GLuint* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glUniform3uiv(e, l, c, v); } }
QIV_GL_API void glUniform4uiv(GLint l, GLsizei c, const GLuint* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glUniform4uiv(e, l, c, v); } }
QIV_GL_API GLuint glGetUniformBlockIndex(GLuint p, const GLchar* n) { auto* e = qiv_asg_get_gl2_encoder(); return (e && n) ? e->glGetUniformBlockIndex(e, p, n) : GL_INVALID_INDEX; }
QIV_GL_API void glUniformBlockBinding(GLuint p, GLuint i, GLuint b) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUniformBlockBinding(e, p, i, b); } }
QIV_GL_API void glBindBufferBase(GLenum t, GLuint i, GLuint b) {
    auto& ctx = cur_ctx();
    if (b != 0u) {
        ctx.known_buffers.insert(b);
    }
    ctx.bound_buffers[t] = b;
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBindBufferBase(e, t, i, b); }
}
QIV_GL_API void glBindBufferRange(GLenum t, GLuint i, GLuint b, GLintptr o, GLsizeiptr s) {
    auto& ctx = cur_ctx();
    if (b != 0u) {
        ctx.known_buffers.insert(b);
    }
    ctx.bound_buffers[t] = b;
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBindBufferRange(e, t, i, b, o, s); }
}
QIV_GL_API void glGenBuffers(GLsizei n, GLuint* b) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && b) {
        e->glGenBuffers(e, n, b);
        auto& ctx = cur_ctx();
        for (GLsizei i = 0; i < n; ++i) { ctx.known_buffers.insert(b[i]); }
    }
}
QIV_GL_API void glDeleteBuffers(GLsizei n, const GLuint* b) {
    if (n > 0 && b) {
        auto& ctx = cur_ctx();
        auto sg = cur_share_group();
        {
            std::lock_guard lock(sg->ibo_mu);
            for (GLsizei i = 0; i < n; ++i) {
                sg->ibo_shadow.on_delete_buffer(b[i]);
            }
        }
        for (GLsizei i = 0; i < n; ++i) {
            ctx.known_buffers.erase(b[i]);
            ctx.buffer_meta.erase(b[i]);
            ctx.mapped_buffers.erase(b[i]);
            ctx.state.delete_buffer(b[i]);
            for (auto& kv : ctx.bound_buffers) {
                if (kv.second == b[i]) {
                    kv.second = 0u;
                }
            }
        }
    }
    if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && b) { e->glDeleteBuffers(e, n, b); }
}
QIV_GL_API GLboolean glIsBuffer(GLuint b) {
    return (b != 0u && cur_ctx().known_buffers.contains(b)) ? GL_TRUE : GL_FALSE;
}
QIV_GL_API void glBindBuffer(GLenum t, GLuint b) {
    auto& ctx = cur_ctx();
    if (b != 0u) {
        ctx.known_buffers.insert(b);
        if (t == GL_ELEMENT_ARRAY_BUFFER) {
            auto sg = cur_share_group();
            std::lock_guard lock(sg->ibo_mu);
            sg->ibo_shadow.mark_ibo(b);
        }
    }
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
            // Shadow uploads on ALL targets (including GL_ARRAY_BUFFER used by ANGLE BufferGL
            // when populating index buffers!) with priority pinning for GL_ELEMENT_ARRAY_BUFFER.
            auto sg = cur_share_group();
            std::lock_guard lock(sg->ibo_mu);
            sg->ibo_shadow.on_buffer_data(
                id, static_cast<size_t>(s), d, /*is_ibo=*/(t == GL_ELEMENT_ARRAY_BUFFER));
        }
    }
    if (auto* e = qiv_asg_get_gl2_encoder(); e && s >= 0) { e->glBufferData(e, t, s, d, u); }
}
QIV_GL_API void glBufferSubData(GLenum t, GLintptr o, GLsizeiptr s, const void* d) {
    if (o >= 0 && s >= 0 && d != nullptr) {
        auto& ctx = cur_ctx();
        const GLuint id = current_bound_buffer(ctx, t);
        if (id != 0u) {
            auto sg = cur_share_group();
            std::lock_guard lock(sg->ibo_mu);
            sg->ibo_shadow.on_buffer_sub_data(id, static_cast<size_t>(o), static_cast<size_t>(s), d);
        }
    }
    if (auto* e = qiv_asg_get_gl2_encoder(); e && o >= 0 && s >= 0) { e->glBufferSubData(e, t, o, s, d); }
}
QIV_GL_API void glCopyBufferSubData(GLenum rt, GLenum wt, GLintptr ro, GLintptr wo, GLsizeiptr s) {
    if (ro >= 0 && wo >= 0 && s > 0) {
        auto& ctx = cur_ctx();
        const GLuint read_id = current_bound_buffer(ctx, rt);
        const GLuint write_id = current_bound_buffer(ctx, wt);
        auto sg = cur_share_group();
        std::lock_guard lock(sg->ibo_mu);
        sg->ibo_shadow.on_copy_buffer_sub_data(
            read_id, write_id, static_cast<size_t>(ro), static_cast<size_t>(wo), static_cast<size_t>(s));
    }
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glCopyBufferSubData(e, rt, wt, ro, wo, s); }
}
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
QIV_GL_API void glGetBufferParameteri64v(GLenum target, GLenum pname, GLint64* params) {
    if (params == nullptr) { return; }
    auto& ctx = cur_ctx();
    const GLuint id = current_bound_buffer(ctx, target);
    auto it = ctx.buffer_meta.find(id);
    if (pname == GL_BUFFER_SIZE) {
        *params = (it != ctx.buffer_meta.end()) ? static_cast<GLint64>(it->second.size) : 0;
        return;
    }
    if (pname == GL_BUFFER_MAP_LENGTH) {
        auto mit = ctx.mapped_buffers.find(id);
        *params = (mit != ctx.mapped_buffers.end()) ? static_cast<GLint64>(mit->second.length) : 0;
        return;
    }
    if (pname == GL_BUFFER_MAP_OFFSET) {
        auto mit = ctx.mapped_buffers.find(id);
        *params = (mit != ctx.mapped_buffers.end()) ? static_cast<GLint64>(mit->second.offset) : 0;
        return;
    }
    GLint v = 0;
    glGetBufferParameteriv(target, pname, &v);
    *params = static_cast<GLint64>(v);
}
QIV_GL_API void glGetBufferPointerv(GLenum target, GLenum pname, void** params) {
    if (params == nullptr) { return; }
    *params = nullptr;
    if (pname != GL_BUFFER_MAP_POINTER) { return; }
    auto& ctx = cur_ctx();
    const GLuint id = current_bound_buffer(ctx, target);
    if (auto mit = ctx.mapped_buffers.find(id); mit != ctx.mapped_buffers.end()) {
        *params = mit->second.data.data();
    }
}
QIV_GL_API void glGetBufferPointervOES(GLenum target, GLenum pname, void** params) {
    glGetBufferPointerv(target, pname, params);
}
QIV_GL_API void* glMapBufferRange(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access) {
    auto& ctx = cur_ctx();
    const GLuint id = current_bound_buffer(ctx, target);
    if (id == 0u || !qiv::gfx::qiv_gles_valid_map_buffer_range(
                        static_cast<int64_t>(offset), static_cast<int64_t>(length))) {
        return nullptr;
    }
    MappedBuffer mb{};
    mb.target = target;
    mb.buffer_id = id;
    mb.offset = offset;
    mb.length = length;
    mb.access = access;
    mb.data.resize(static_cast<size_t>(length));
    if ((access & GL_MAP_READ_BIT) != 0u) {
        auto* e = qiv_asg_get_gl2_encoder();
        if (!e) {
            return nullptr;
        }
        constexpr size_t kChunkBytes = 256u * 1024u;
        size_t done = 0u;
        const size_t total = static_cast<size_t>(length);
        while (done < total) {
            const uint32_t chunk = static_cast<uint32_t>(std::min(kChunkBytes, total - done));
            const GLintptr chunk_off =
                static_cast<GLintptr>(static_cast<uint64_t>(offset) + static_cast<uint64_t>(done));
            if (e->glGetBufferSubDataBuf(
                    e, target, chunk_off, chunk, mb.data.data() + done) == GL_FALSE) {
                return nullptr;
            }
            done += chunk;
        }
    }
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
    {
        auto sg = cur_share_group();
        std::lock_guard lock(sg->ibo_mu);
        sg->ibo_shadow.on_buffer_sub_data(
            id, static_cast<size_t>(dst_off), static_cast<size_t>(ulen),
            it->second.data.data() + static_cast<size_t>(uoff));
    }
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
        if (it->second.offset >= 0 && it->second.length > 0) {
            auto sg = cur_share_group();
            std::lock_guard lock(sg->ibo_mu);
            sg->ibo_shadow.on_buffer_sub_data(
                id, static_cast<size_t>(it->second.offset), static_cast<size_t>(it->second.length),
                it->second.data.data());
        }
        if (auto* e = qiv_asg_get_gl2_encoder()) {
            e->glBufferSubData(e, target, it->second.offset, it->second.length, it->second.data.data());
        }
    }
    ctx.mapped_buffers.erase(it);
    return GL_TRUE;
}
QIV_GL_API void* glMapBufferRangeEXT(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access) {
    return glMapBufferRange(target, offset, length, access);
}
QIV_GL_API void glFlushMappedBufferRangeEXT(GLenum target, GLintptr offset, GLsizeiptr length) {
    glFlushMappedBufferRange(target, offset, length);
}
QIV_GL_API void* glMapBufferOES(GLenum target, GLenum) {
    auto& ctx = cur_ctx();
    const GLuint id = current_bound_buffer(ctx, target);
    auto it = ctx.buffer_meta.find(id);
    if (it == ctx.buffer_meta.end() || it->second.size <= 0) { return nullptr; }
    return glMapBufferRange(target, 0, it->second.size, GL_MAP_WRITE_BIT);
}
QIV_GL_API GLboolean glUnmapBufferOES(GLenum target) {
    return glUnmapBuffer(target);
}

QIV_GL_API void glGenVertexArrays(GLsizei n, GLuint* a) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && a) {
        e->glGenVertexArrays(e, n, a);
        auto& ctx = cur_ctx();
        for (GLsizei i = 0; i < n; ++i) { ctx.known_vaos.insert(a[i]); }
    }
}
QIV_GL_API void glDeleteVertexArrays(GLsizei n, const GLuint* a) {
    if (n > 0 && a) {
        auto& ctx = cur_ctx();
        for (GLsizei i = 0; i < n; ++i) {
            ctx.known_vaos.erase(a[i]);
            ctx.state.delete_vertex_array(a[i]);
        }
    }
    if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && a) { e->glDeleteVertexArrays(e, n, a); }
}
QIV_GL_API void glBindVertexArray(GLuint a) {
    auto& ctx = cur_ctx();
    if (a != 0u) { ctx.known_vaos.insert(a); }
    ctx.state.bind_vertex_array(a);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBindVertexArray(e, a); }
}
QIV_GL_API GLboolean glIsVertexArray(GLuint a) {
    return (a != 0u && cur_ctx().known_vaos.contains(a)) ? GL_TRUE : GL_FALSE;
}
QIV_GL_API void glGenVertexArraysOES(GLsizei n, GLuint* a) { glGenVertexArrays(n, a); }
QIV_GL_API void glDeleteVertexArraysOES(GLsizei n, const GLuint* a) { glDeleteVertexArrays(n, a); }
QIV_GL_API void glBindVertexArrayOES(GLuint a) { glBindVertexArray(a); }
QIV_GL_API GLboolean glIsVertexArrayOES(GLuint a) { return glIsVertexArray(a); }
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
    if (auto* e = qiv_asg_get_gl2_encoder()) {
        // When ARRAY_BUFFER == 0, still emit offset=0 so the host clears its VBO-bound mask cleanly
        // without dereferencing a guest client pointer; valid client arrays are staged on draw.
        const GLuint off = (st_ref.bound_array_buffer() != 0u)
                               ? static_cast<GLuint>(reinterpret_cast<uintptr_t>(p))
                               : 0u;
        e->glVertexAttribPointerOffset(e, i, s, t, n, st, off);
    }
}
QIV_GL_API void glVertexAttribIPointer(GLuint i, GLint s, GLenum t, GLsizei st, const void* p) {
    auto& st_ref = cur_ctx().state;
    st_ref.vertex_attrib_ipointer(i, s, t, st, p);
    if (auto* e = qiv_asg_get_gl2_encoder()) {
        const GLuint off = (st_ref.bound_array_buffer() != 0u)
                               ? static_cast<GLuint>(reinterpret_cast<uintptr_t>(p))
                               : 0u;
        e->glVertexAttribIPointerOffset(e, i, s, t, st, off);
    }
}
QIV_GL_API void glVertexAttribDivisor(GLuint i, GLuint d) {
    cur_ctx().state.vertex_attrib_divisor(i, d);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glVertexAttribDivisor(e, i, d); }
}
QIV_GL_API void glVertexAttrib1f(GLuint i, GLfloat x) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glVertexAttrib4f(e, i, x, 0.0f, 0.0f, 1.0f); } }
QIV_GL_API void glVertexAttrib1fv(GLuint i, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && v) { e->glVertexAttrib4f(e, i, v[0], 0.0f, 0.0f, 1.0f); } }
QIV_GL_API void glVertexAttrib2f(GLuint i, GLfloat x, GLfloat y) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glVertexAttrib4f(e, i, x, y, 0.0f, 1.0f); } }
QIV_GL_API void glVertexAttrib2fv(GLuint i, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && v) { e->glVertexAttrib4f(e, i, v[0], v[1], 0.0f, 1.0f); } }
QIV_GL_API void glVertexAttrib3f(GLuint i, GLfloat x, GLfloat y, GLfloat z) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glVertexAttrib4f(e, i, x, y, z, 1.0f); } }
QIV_GL_API void glVertexAttrib3fv(GLuint i, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && v) { e->glVertexAttrib4f(e, i, v[0], v[1], v[2], 1.0f); } }
QIV_GL_API void glVertexAttrib4f(GLuint i, GLfloat x, GLfloat y, GLfloat z, GLfloat w) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glVertexAttrib4f(e, i, x, y, z, w); } }
QIV_GL_API void glVertexAttrib4fv(GLuint i, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && v) { e->glVertexAttrib4f(e, i, v[0], v[1], v[2], v[3]); } }
QIV_GL_API void glVertexAttribI4i(GLuint i, GLint x, GLint y, GLint z, GLint w) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glVertexAttribI4i(e, i, x, y, z, w); } }
QIV_GL_API void glVertexAttribI4ui(GLuint i, GLuint x, GLuint y, GLuint z, GLuint w) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glVertexAttribI4ui(e, i, x, y, z, w); } }
QIV_GL_API void glVertexAttribI4iv(GLuint i, const GLint* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && v) { e->glVertexAttribI4i(e, i, v[0], v[1], v[2], v[3]); } }
QIV_GL_API void glVertexAttribI4uiv(GLuint i, const GLuint* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && v) { e->glVertexAttribI4ui(e, i, v[0], v[1], v[2], v[3]); } }
QIV_GL_API void glGetVertexAttribiv(GLuint index, GLenum pname, GLint* params) {
    if (params == nullptr || index >= qiv::gfx::GLClientState::kMaxVertexAttribs) { return; }
    const auto& a = cur_ctx().state.attrib(index);
    switch (pname) {
        case GL_VERTEX_ATTRIB_ARRAY_ENABLED: *params = a.enabled ? GL_TRUE : GL_FALSE; break;
        case GL_VERTEX_ATTRIB_ARRAY_SIZE: *params = a.size; break;
        case GL_VERTEX_ATTRIB_ARRAY_STRIDE: *params = a.stride; break;
        case GL_VERTEX_ATTRIB_ARRAY_TYPE: *params = static_cast<GLint>(a.type); break;
        case GL_VERTEX_ATTRIB_ARRAY_NORMALIZED: *params = a.normalized ? GL_TRUE : GL_FALSE; break;
        case GL_VERTEX_ATTRIB_ARRAY_INTEGER: *params = a.is_integer ? GL_TRUE : GL_FALSE; break;
        case GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING: *params = static_cast<GLint>(a.bound_vbo); break;
        case GL_VERTEX_ATTRIB_ARRAY_DIVISOR: *params = static_cast<GLint>(a.divisor); break;
        case GL_CURRENT_VERTEX_ATTRIB:
            params[0] = 0; params[1] = 0; params[2] = 0; params[3] = 1; break;
        default: *params = 0; break;
    }
}
QIV_GL_API void glGetVertexAttribfv(GLuint index, GLenum pname, GLfloat* params) {
    if (params == nullptr) { return; }
    if (pname == GL_CURRENT_VERTEX_ATTRIB) {
        params[0] = 0.0f; params[1] = 0.0f; params[2] = 0.0f; params[3] = 1.0f;
        return;
    }
    GLint v = 0;
    glGetVertexAttribiv(index, pname, &v);
    *params = static_cast<GLfloat>(v);
}
QIV_GL_API void glGetVertexAttribIiv(GLuint index, GLenum pname, GLint* params) {
    glGetVertexAttribiv(index, pname, params);
}
QIV_GL_API void glGetVertexAttribIuiv(GLuint index, GLenum pname, GLuint* params) {
    if (params == nullptr) { return; }
    if (pname == GL_CURRENT_VERTEX_ATTRIB) {
        params[0] = 0u; params[1] = 0u; params[2] = 0u; params[3] = 1u;
        return;
    }
    GLint v = 0;
    glGetVertexAttribiv(index, pname, &v);
    *params = static_cast<GLuint>(v);
}
QIV_GL_API void glGetVertexAttribPointerv(GLuint index, GLenum pname, void** pointer) {
    if (pointer == nullptr) { return; }
    *pointer = nullptr;
    if (pname == GL_VERTEX_ATTRIB_ARRAY_POINTER && index < qiv::gfx::GLClientState::kMaxVertexAttribs) {
        *pointer = const_cast<void*>(cur_ctx().state.attrib(index).pointer);
    }
}
QIV_GL_API void glDrawArrays(GLenum mode, GLint first, GLsizei count) {
    auto* enc = qiv_asg_get_gl2_encoder();
    if (!enc || first < 0 || count <= 0) { return; }
    auto& st_ref = cur_ctx().state;
    if (st_ref.has_client_vertex_arrays()) {
        const bool keep_first = (first > 0 && st_ref.has_server_per_vertex_arrays());
        GLuint tmp_vbos[qiv::gfx::GLClientState::kMaxVertexAttribs]{};
        const uint32_t saved_vbo = st_ref.bound_array_buffer();
        for (uint32_t idx = 0; idx < qiv::gfx::GLClientState::kMaxVertexAttribs; ++idx) {
            std::vector<uint8_t> staged;
            if (!st_ref.stage_client_array_instanced(idx, first, count, 1, staged, keep_first)) { continue; }
            enc->glGenBuffers(enc, 1, &tmp_vbos[idx]);
            enc->glBindBuffer(enc, GL_ARRAY_BUFFER, tmp_vbos[idx]);
            enc->glBufferData(enc, GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(staged.size()), staged.data(), GL_STREAM_DRAW);
            const auto& attr = st_ref.attrib(idx);
            if (attr.is_integer) {
                enc->glVertexAttribIPointerOffset(enc, idx, attr.size, attr.type, 0, 0u);
            } else {
                enc->glVertexAttribPointerOffset(enc, idx, attr.size, attr.type, attr.normalized, 0, 0u);
            }
        }
        enc->glDrawArrays(enc, mode, keep_first ? first : 0, count);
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
    auto& ctx = cur_ctx();
    auto& st_ref = ctx.state;
    const bool client_ibo = (st_ref.bound_element_array_buffer() == 0u && idx != nullptr);
    const bool client_vbo = st_ref.has_client_vertex_arrays();
    const bool client_per_vertex = st_ref.has_client_per_vertex_arrays();
    if (!client_ibo && !client_vbo) {
        enc->glDrawElementsOffset(enc, m, c, t, static_cast<GLuint>(reinterpret_cast<uintptr_t>(idx)));
        return;
    }
    GLuint tmp_ibo = 0u;
    uint32_t max_vertex = 0u;
    if (!client_ibo && client_per_vertex) {
        auto sg = cur_share_group();
        std::lock_guard lock(sg->ibo_mu);
        if (!sg->ibo_shadow.find_max_vertex(
                st_ref.bound_element_array_buffer(),
                static_cast<size_t>(reinterpret_cast<uintptr_t>(idx)),
                static_cast<uint32_t>(c),
                static_cast<uint32_t>(t),
                max_vertex)) {
            return;
        }
    }
    if (client_ibo) {
        const size_t elem_sz = index_type_bytes(t);
        if (elem_sz == 0u) { return; }
        if (client_per_vertex) {
            for (GLsizei i = 0; i < c; ++i) {
                uint32_t v = 0u;
                if (t == GL_UNSIGNED_BYTE) { v = static_cast<const uint8_t*>(idx)[i]; }
                else if (t == GL_UNSIGNED_SHORT) { v = static_cast<const uint16_t*>(idx)[i]; }
                else if (t == GL_UNSIGNED_INT) { v = static_cast<const uint32_t*>(idx)[i]; }
                if (v > max_vertex) { max_vertex = v; }
            }
            if (max_vertex >= 0x0FFFFFFFu) {
                return;
            }
        }
        enc->glGenBuffers(enc, 1, &tmp_ibo);
        enc->glBindBuffer(enc, GL_ELEMENT_ARRAY_BUFFER, tmp_ibo);
        enc->glBufferData(enc, GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(static_cast<size_t>(c) * elem_sz), idx, GL_STREAM_DRAW);
    }
    GLuint tmp_vbos[qiv::gfx::GLClientState::kMaxVertexAttribs]{};
    const uint32_t saved_vbo = st_ref.bound_array_buffer();
    if (client_vbo) {
        const GLsizei vcount = client_per_vertex ? static_cast<GLsizei>(max_vertex + 1u) : 1;
        for (uint32_t a = 0; a < qiv::gfx::GLClientState::kMaxVertexAttribs; ++a) {
            std::vector<uint8_t> staged;
            if (!st_ref.stage_client_array_instanced(a, 0, vcount, 1, staged)) { continue; }
            enc->glGenBuffers(enc, 1, &tmp_vbos[a]);
            enc->glBindBuffer(enc, GL_ARRAY_BUFFER, tmp_vbos[a]);
            enc->glBufferData(enc, GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(staged.size()), staged.data(), GL_STREAM_DRAW);
            const auto& attr = st_ref.attrib(a);
            if (attr.is_integer) {
                enc->glVertexAttribIPointerOffset(enc, a, attr.size, attr.type, 0, 0u);
            } else {
                enc->glVertexAttribPointerOffset(enc, a, attr.size, attr.type, attr.normalized, 0, 0u);
            }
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
QIV_GL_API void glDrawArraysInstanced(GLenum m, GLint f, GLsizei c, GLsizei inst) {
    auto* enc = qiv_asg_get_gl2_encoder();
    if (!enc || f < 0 || c <= 0 || inst <= 0) { return; }
    auto& st_ref = cur_ctx().state;
    if (st_ref.has_client_vertex_arrays()) {
        const bool keep_first = (f > 0 && st_ref.has_server_per_vertex_arrays());
        GLuint tmp_vbos[qiv::gfx::GLClientState::kMaxVertexAttribs]{};
        const uint32_t saved_vbo = st_ref.bound_array_buffer();
        for (uint32_t idx = 0; idx < qiv::gfx::GLClientState::kMaxVertexAttribs; ++idx) {
            std::vector<uint8_t> staged;
            if (!st_ref.stage_client_array_instanced(idx, f, c, inst, staged, keep_first)) { continue; }
            enc->glGenBuffers(enc, 1, &tmp_vbos[idx]);
            enc->glBindBuffer(enc, GL_ARRAY_BUFFER, tmp_vbos[idx]);
            enc->glBufferData(enc, GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(staged.size()), staged.data(), GL_STREAM_DRAW);
            const auto& attr = st_ref.attrib(idx);
            if (attr.is_integer) {
                enc->glVertexAttribIPointerOffset(enc, idx, attr.size, attr.type, 0, 0u);
            } else {
                enc->glVertexAttribPointerOffset(enc, idx, attr.size, attr.type, attr.normalized, 0, 0u);
            }
        }
        enc->glDrawArraysInstanced(enc, m, keep_first ? f : 0, c, inst);
        enc->glBindBuffer(enc, GL_ARRAY_BUFFER, saved_vbo);
        for (GLuint vbo : tmp_vbos) {
            if (vbo != 0u) { enc->glDeleteBuffers(enc, 1, &vbo); }
        }
        return;
    }
    enc->glDrawArraysInstanced(enc, m, f, c, inst);
}
QIV_GL_API void glDrawElementsInstanced(GLenum m, GLsizei c, GLenum t, const void* idx, GLsizei inst) {
    auto* enc = qiv_asg_get_gl2_encoder();
    if (!enc || c <= 0 || inst <= 0) { return; }
    auto& ctx = cur_ctx();
    auto& st_ref = ctx.state;
    const bool client_ibo = (st_ref.bound_element_array_buffer() == 0u && idx != nullptr);
    const bool client_vbo = st_ref.has_client_vertex_arrays();
    const bool client_per_vertex = st_ref.has_client_per_vertex_arrays();
    if (!client_ibo && !client_vbo) {
        enc->glDrawElementsInstancedOffset(
            enc, m, c, t, static_cast<GLuint>(reinterpret_cast<uintptr_t>(idx)), inst);
        return;
    }
    GLuint tmp_ibo = 0u;
    uint32_t max_vertex = 0u;
    if (!client_ibo && client_per_vertex) {
        auto sg = cur_share_group();
        std::lock_guard lock(sg->ibo_mu);
        if (!sg->ibo_shadow.find_max_vertex(
                st_ref.bound_element_array_buffer(),
                static_cast<size_t>(reinterpret_cast<uintptr_t>(idx)),
                static_cast<uint32_t>(c),
                static_cast<uint32_t>(t),
                max_vertex)) {
            return;
        }
    }
    if (client_ibo) {
        const size_t elem_sz = index_type_bytes(t);
        if (elem_sz == 0u) { return; }
        if (client_per_vertex) {
            for (GLsizei i = 0; i < c; ++i) {
                uint32_t v = 0u;
                if (t == GL_UNSIGNED_BYTE) { v = static_cast<const uint8_t*>(idx)[i]; }
                else if (t == GL_UNSIGNED_SHORT) { v = static_cast<const uint16_t*>(idx)[i]; }
                else if (t == GL_UNSIGNED_INT) { v = static_cast<const uint32_t*>(idx)[i]; }
                if (v > max_vertex) { max_vertex = v; }
            }
            if (max_vertex >= 0x0FFFFFFFu) {
                return;
            }
        }
        enc->glGenBuffers(enc, 1, &tmp_ibo);
        enc->glBindBuffer(enc, GL_ELEMENT_ARRAY_BUFFER, tmp_ibo);
        enc->glBufferData(enc, GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(static_cast<size_t>(c) * elem_sz), idx, GL_STREAM_DRAW);
    }
    GLuint tmp_vbos[qiv::gfx::GLClientState::kMaxVertexAttribs]{};
    const uint32_t saved_vbo = st_ref.bound_array_buffer();
    if (client_vbo) {
        const GLsizei vcount = client_per_vertex ? static_cast<GLsizei>(max_vertex + 1u) : 1;
        for (uint32_t a = 0; a < qiv::gfx::GLClientState::kMaxVertexAttribs; ++a) {
            std::vector<uint8_t> staged;
            if (!st_ref.stage_client_array_instanced(a, 0, vcount, inst, staged)) { continue; }
            enc->glGenBuffers(enc, 1, &tmp_vbos[a]);
            enc->glBindBuffer(enc, GL_ARRAY_BUFFER, tmp_vbos[a]);
            enc->glBufferData(enc, GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(staged.size()), staged.data(), GL_STREAM_DRAW);
            const auto& attr = st_ref.attrib(a);
            if (attr.is_integer) {
                enc->glVertexAttribIPointerOffset(enc, a, attr.size, attr.type, 0, 0u);
            } else {
                enc->glVertexAttribPointerOffset(enc, a, attr.size, attr.type, attr.normalized, 0, 0u);
            }
        }
    }
    enc->glDrawElementsInstancedOffset(
        enc, m, c, t, client_ibo ? 0u : static_cast<GLuint>(reinterpret_cast<uintptr_t>(idx)), inst);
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
QIV_GL_API void glDrawRangeElements(GLenum m, GLuint s, GLuint en, GLsizei c, GLenum t, const void* idx) {
    auto* enc = qiv_asg_get_gl2_encoder();
    if (!enc || c <= 0) { return; }
    auto& st_ref = cur_ctx().state;
    const bool client_ibo = (st_ref.bound_element_array_buffer() == 0u && idx != nullptr);
    const bool client_vbo = st_ref.has_client_vertex_arrays();
    if (!client_ibo && !client_vbo) {
        enc->glDrawRangeElementsOffset(enc, m, s, en, c, t, static_cast<GLuint>(reinterpret_cast<uintptr_t>(idx)));
        return;
    }
    glDrawElements(m, c, t, idx);
}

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
            *d = static_cast<GLint>(active_extension_count());
            return;
        case GL_MAJOR_VERSION:
            *d = 3;
            return;
        case GL_MINOR_VERSION:
            *d = is_es32_active() ? 2 : 0;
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
        case GL_DEBUG_GROUP_STACK_DEPTH:
            *d = static_cast<GLint>(cur_ctx().debug_group_depth);
            return;
        case GL_MAX_DEBUG_GROUP_STACK_DEPTH:
            *d = 64;
            return;
        case GL_MAX_LABEL_LENGTH:
            *d = 256;
            return;
        case GL_MAX_DEBUG_MESSAGE_LENGTH:
            *d = 1024;
            return;
        case GL_MAX_DEBUG_LOGGED_MESSAGES:
            *d = 16;
            return;
        case GL_DEBUG_LOGGED_MESSAGES:
        case GL_DEBUG_NEXT_LOGGED_MESSAGE_LENGTH:
            *d = 0;
            return;
        default:
            break;
    }
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glGetIntegervBuf(e, p, query_pname_arity(p), d); }
}
QIV_GL_API void glGetFloatv(GLenum p, GLfloat* d) { if (auto* e = qiv_asg_get_gl2_encoder(); e && d) { e->glGetFloatvBuf(e, p, query_pname_arity(p), d); } }
QIV_GL_API void glGetBooleanv(GLenum p, GLboolean* d) { if (auto* e = qiv_asg_get_gl2_encoder(); e && d) { e->glGetBooleanvBuf(e, p, query_pname_arity(p), d); } }
QIV_GL_API void glGetIntegeri_v(GLenum target, GLuint index, GLint* data) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && data) { e->glGetIntegeri_vBuf(e, target, index, 1, data); }
}
QIV_GL_API void glGetInteger64v(GLenum pname, GLint64* data) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && data) { e->glGetInteger64vBuf(e, pname, query_pname_arity(pname), data); }
}
QIV_GL_API void glGetInteger64i_v(GLenum target, GLuint index, GLint64* data) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && data) { e->glGetInteger64i_vBuf(e, target, index, 1, data); }
}
QIV_GL_API const GLubyte* glGetString(GLenum n) {
    const bool es32 = is_es32_active();
    std::string& slot = cur_ctx().str_cache[n];
    if (n == GL_EXTENSIONS) {
        slot.clear();
        const size_t ext_count = active_extension_count();
        for (size_t i = 0; i < ext_count; ++i) {
            if (i > 0u) { slot.push_back(' '); }
            if (const char* ext = active_extension_at(i)) {
                slot.append(ext);
            }
        }
        return reinterpret_cast<const GLubyte*>(slot.c_str());
    }
    if (n == GL_VERSION) {
        char prop_buf[PROP_VALUE_MAX]{};
        std::string gpu_renderer;
        if (__system_property_get("ro.vendor.qiv_gpu_renderer", prop_buf) > 0 && prop_buf[0] != '\0') {
            gpu_renderer = qiv::gfx::decode_qiv_boot_gpu_string(prop_buf);
        } else if (__system_property_get("ro.boot.qiv_gpu_renderer", prop_buf) > 0 && prop_buf[0] != '\0') {
            gpu_renderer = qiv::gfx::decode_qiv_boot_gpu_string(prop_buf);
        }
        if (const auto tier = qiv::gfx::lookup_adreno_tier_metadata(gpu_renderer); tier.has_value()) {
            slot = qiv::gfx::format_adreno_gl_version(*tier, es32);
            return reinterpret_cast<const GLubyte*>(slot.c_str());
        }
    }
    if (n == GL_VENDOR || n == GL_RENDERER) {
        char prop_buf[PROP_VALUE_MAX]{};
        const char* vendor_prop = (n == GL_VENDOR) ? "ro.vendor.qiv_gpu_vendor" : "ro.vendor.qiv_gpu_renderer";
        const char* boot_prop = (n == GL_VENDOR) ? "ro.boot.qiv_gpu_vendor" : "ro.boot.qiv_gpu_renderer";
        if (__system_property_get(vendor_prop, prop_buf) > 0 && prop_buf[0] != '\0') {
            slot = qiv::gfx::decode_qiv_boot_gpu_string(prop_buf);
            return reinterpret_cast<const GLubyte*>(slot.c_str());
        }
        if (__system_property_get(boot_prop, prop_buf) > 0 && prop_buf[0] != '\0') {
            slot = qiv::gfx::decode_qiv_boot_gpu_string(prop_buf);
            return reinterpret_cast<const GLubyte*>(slot.c_str());
        }
    }
    auto* e = qiv_asg_get_gl2_encoder();
    if (!e) { return nullptr; }
    char buf[4096]{};
    (void)e->glGetStringBuf(e, n, static_cast<GLsizei>(sizeof(buf)), buf);
    if (buf[0] == '\0') {
        if (n == GL_VERSION) {
            slot = es32 ? "OpenGL ES 3.2 QivPlayer ANGLE" : "OpenGL ES 3.0 QivPlayer ANGLE";
        } else if (n == GL_SHADING_LANGUAGE_VERSION) {
            slot = es32 ? "OpenGL ES GLSL ES 3.20" : "OpenGL ES GLSL ES 3.00";
        } else if (n == GL_VENDOR) {
            slot = "QivPlayer";
        } else if (n == GL_RENDERER) {
            slot = es32 ? "QivPlayer ANGLE Vulkan" : "QivPlayer ANGLE D3D11";
        } else {
            slot.clear();
        }
    } else {
        slot.assign(buf);
    }
    return reinterpret_cast<const GLubyte*>(slot.c_str());
}
QIV_GL_API const GLubyte* glGetStringi(GLenum n, GLuint i) {
    if (n == GL_EXTENSIONS) {
        if (const char* ext = active_extension_at(static_cast<size_t>(i))) {
            return reinterpret_cast<const GLubyte*>(ext);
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
    auto* e = qiv_asg_get_gl2_encoder();
    if (!e) { return; }
    auto& ctx = cur_ctx();
    if (current_bound_buffer(ctx, GL_PIXEL_UNPACK_BUFFER) != 0u) {
        e->glTexImage2DOffset(e, t, lv, ifmt, w, h, b, fmt, type, static_cast<GLuint>(reinterpret_cast<uintptr_t>(px)));
        return;
    }
    const uint32_t bytes = px ? static_cast<uint32_t>(ctx.state.compute_pixel_data_bytes(w, h, fmt, type, false)) : 0u;
    e->glTexImage2DBuf(e, t, lv, ifmt, w, h, b, fmt, type, px, bytes);
}
QIV_GL_API void glTexSubImage2D(GLenum t, GLint lv, GLint xo, GLint yo, GLsizei w, GLsizei h, GLenum fmt, GLenum type, const void* px) {
    auto* e = qiv_asg_get_gl2_encoder();
    if (!e) { return; }
    auto& ctx = cur_ctx();
    if (current_bound_buffer(ctx, GL_PIXEL_UNPACK_BUFFER) != 0u) {
        e->glTexSubImage2DOffset(e, t, lv, xo, yo, w, h, fmt, type, static_cast<GLuint>(reinterpret_cast<uintptr_t>(px)));
        return;
    }
    if (px == nullptr) { return; }
    const uint32_t bytes = static_cast<uint32_t>(ctx.state.compute_pixel_data_bytes(w, h, fmt, type, false));
    e->glTexSubImage2DBuf(e, t, lv, xo, yo, w, h, fmt, type, px, bytes);
}
QIV_GL_API void glTexImage3D(GLenum t, GLint lv, GLint ifmt, GLsizei w, GLsizei h, GLsizei d, GLint b, GLenum fmt, GLenum type, const void* px) {
    auto* e = qiv_asg_get_gl2_encoder();
    if (!e) { return; }
    auto& ctx = cur_ctx();
    if (current_bound_buffer(ctx, GL_PIXEL_UNPACK_BUFFER) != 0u) {
        e->glTexImage3DOffset(e, t, lv, ifmt, w, h, d, b, fmt, type, static_cast<GLuint>(reinterpret_cast<uintptr_t>(px)));
        return;
    }
    const uint32_t bytes = px ? static_cast<uint32_t>(ctx.state.compute_pixel_data_3d_bytes(w, h, d, fmt, type)) : 0u;
    e->glTexImage3DBuf(e, t, lv, ifmt, w, h, d, b, fmt, type, px, bytes);
}
QIV_GL_API void glTexSubImage3D(GLenum t, GLint lv, GLint xo, GLint yo, GLint zo, GLsizei w, GLsizei h, GLsizei d, GLenum fmt, GLenum type, const void* px) {
    auto* e = qiv_asg_get_gl2_encoder();
    if (!e) { return; }
    auto& ctx = cur_ctx();
    if (current_bound_buffer(ctx, GL_PIXEL_UNPACK_BUFFER) != 0u) {
        e->glTexSubImage3DOffset(e, t, lv, xo, yo, zo, w, h, d, fmt, type, static_cast<GLuint>(reinterpret_cast<uintptr_t>(px)));
        return;
    }
    if (px == nullptr) { return; }
    const uint32_t bytes = static_cast<uint32_t>(ctx.state.compute_pixel_data_3d_bytes(w, h, d, fmt, type));
    e->glTexSubImage3DBuf(e, t, lv, xo, yo, zo, w, h, d, fmt, type, px, bytes);
}
QIV_GL_API void glTexStorage2D(GLenum t, GLsizei lv, GLenum fmt, GLsizei w, GLsizei h) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glTexStorage2D(e, t, lv, fmt, w, h); } }
QIV_GL_API void glTexStorage3D(GLenum t, GLsizei lv, GLenum fmt, GLsizei w, GLsizei h, GLsizei d) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glTexStorage3D(e, t, lv, fmt, w, h, d); } }
QIV_GL_API void glTexStorage1DEXT(GLenum t, GLsizei lv, GLenum fmt, GLsizei w) { glTexStorage2D(t, lv, fmt, w, 1); }
QIV_GL_API void glTexStorage2DEXT(GLenum t, GLsizei lv, GLenum fmt, GLsizei w, GLsizei h) { glTexStorage2D(t, lv, fmt, w, h); }
QIV_GL_API void glTexStorage3DEXT(GLenum t, GLsizei lv, GLenum fmt, GLsizei w, GLsizei h, GLsizei d) { glTexStorage3D(t, lv, fmt, w, h, d); }
QIV_GL_API void glCompressedTexImage2D(GLenum t, GLint lv, GLenum fmt, GLsizei w, GLsizei h, GLint b, GLsizei sz, const void* d) {
    auto* e = qiv_asg_get_gl2_encoder();
    if (!e || sz < 0) { return; }
    if (current_bound_buffer(cur_ctx(), GL_PIXEL_UNPACK_BUFFER) != 0u) {
        e->glCompressedTexImage2DOffset(e, t, lv, fmt, w, h, b, sz, static_cast<GLuint>(reinterpret_cast<uintptr_t>(d)));
        return;
    }
    if (d != nullptr) { e->glCompressedTexImage2D(e, t, lv, fmt, w, h, b, sz, d); }
}
QIV_GL_API void glCompressedTexSubImage2D(GLenum t, GLint lv, GLint xo, GLint yo, GLsizei w, GLsizei h, GLenum fmt, GLsizei sz, const void* d) {
    auto* e = qiv_asg_get_gl2_encoder();
    if (!e || sz < 0) { return; }
    if (current_bound_buffer(cur_ctx(), GL_PIXEL_UNPACK_BUFFER) != 0u) {
        e->glCompressedTexSubImage2DOffset(e, t, lv, xo, yo, w, h, fmt, sz, static_cast<GLuint>(reinterpret_cast<uintptr_t>(d)));
        return;
    }
    if (d != nullptr) { e->glCompressedTexSubImage2D(e, t, lv, xo, yo, w, h, fmt, sz, d); }
}
QIV_GL_API void glCompressedTexImage3D(GLenum t, GLint lv, GLenum fmt, GLsizei w, GLsizei h, GLsizei depth, GLint b, GLsizei sz, const void* d) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && d && sz >= 0) { e->glCompressedTexImage3D(e, t, lv, fmt, w, h, depth, b, sz, d); }
}
QIV_GL_API void glCompressedTexSubImage3D(GLenum t, GLint lv, GLint xo, GLint yo, GLint zo, GLsizei w, GLsizei h, GLsizei depth, GLenum fmt, GLsizei sz, const void* d) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && d && sz >= 0) { e->glCompressedTexSubImage3D(e, t, lv, xo, yo, zo, w, h, depth, fmt, sz, d); }
}
QIV_GL_API void glCopyTexImage2D(GLenum t, GLint lv, GLenum fmt, GLint x, GLint y, GLsizei w, GLsizei h, GLint b) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glCopyTexImage2D(e, t, lv, fmt, x, y, w, h, b); } }
QIV_GL_API void glCopyTexSubImage2D(GLenum t, GLint lv, GLint xo, GLint yo, GLint x, GLint y, GLsizei w, GLsizei h) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glCopyTexSubImage2D(e, t, lv, xo, yo, x, y, w, h); } }
QIV_GL_API void glCopyTexSubImage3D(GLenum t, GLint lv, GLint xo, GLint yo, GLint zo, GLint x, GLint y, GLsizei w, GLsizei h) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glCopyTexSubImage3D(e, t, lv, xo, yo, zo, x, y, w, h); } }
QIV_GL_API void glTexParameteri(GLenum t, GLenum p, GLint v) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glTexParameteri(e, t, p, v); } }
QIV_GL_API void glTexParameterf(GLenum t, GLenum p, GLfloat v) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glTexParameterf(e, t, p, v); } }
QIV_GL_API void glTexParameteriv(GLenum t, GLenum p, const GLint* v) {
    if (v == nullptr) { return; }
    if (p == GL_TEXTURE_BORDER_COLOR) {
        if (auto* e = qiv_asg_get_gl2_encoder()) { e->glTexParameterivBuf(e, t, p, 4, v); }
        return;
    }
    glTexParameteri(t, p, v[0]);
}
QIV_GL_API void glTexParameterfv(GLenum t, GLenum p, const GLfloat* v) {
    if (v == nullptr) { return; }
    if (p == GL_TEXTURE_BORDER_COLOR) {
        if (auto* e = qiv_asg_get_gl2_encoder()) { e->glTexParameterfvBuf(e, t, p, 4, v); }
        return;
    }
    glTexParameterf(t, p, v[0]);
}
QIV_GL_API void glGetTexParameteriv(GLenum t, GLenum p, GLint* v) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && v) {
        e->glGetTexParameterivBuf(e, t, p, (p == GL_TEXTURE_BORDER_COLOR) ? 4 : 1, v);
    }
}
QIV_GL_API void glGetTexParameterfv(GLenum t, GLenum p, GLfloat* v) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && v) {
        e->glGetTexParameterfvBuf(e, t, p, (p == GL_TEXTURE_BORDER_COLOR) ? 4 : 1, v);
    }
}
QIV_GL_API void glGenerateMipmap(GLenum t) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glGenerateMipmap(e, t); } }
QIV_GL_API void glGenSamplers(GLsizei c, GLuint* s) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && s) {
        e->glGenSamplers(e, c, s);
        auto& ctx = cur_ctx();
        for (GLsizei i = 0; i < c; ++i) { ctx.known_samplers.insert(s[i]); }
    }
}
QIV_GL_API void glDeleteSamplers(GLsizei c, const GLuint* s) {
    if (c > 0 && s) {
        auto& ctx = cur_ctx();
        for (GLsizei i = 0; i < c; ++i) { ctx.known_samplers.erase(s[i]); }
    }
    if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && s) { e->glDeleteSamplers(e, c, s); }
}
QIV_GL_API GLboolean glIsSampler(GLuint s) {
    return (s != 0u && cur_ctx().known_samplers.contains(s)) ? GL_TRUE : GL_FALSE;
}
QIV_GL_API void glBindSampler(GLuint u, GLuint s) {
    if (s != 0u) { cur_ctx().known_samplers.insert(s); }
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBindSampler(e, u, s); }
}
QIV_GL_API void glSamplerParameteri(GLuint s, GLenum p, GLint v) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glSamplerParameteri(e, s, p, v); } }
QIV_GL_API void glSamplerParameterf(GLuint s, GLenum p, GLfloat v) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glSamplerParameterf(e, s, p, v); } }
QIV_GL_API void glSamplerParameteriv(GLuint s, GLenum p, const GLint* v) {
    if (v == nullptr) { return; }
    if (p == GL_TEXTURE_BORDER_COLOR) {
        if (auto* e = qiv_asg_get_gl2_encoder()) { e->glSamplerParameterivBuf(e, s, p, 4, v); }
        return;
    }
    glSamplerParameteri(s, p, v[0]);
}
QIV_GL_API void glSamplerParameterfv(GLuint s, GLenum p, const GLfloat* v) {
    if (v == nullptr) { return; }
    if (p == GL_TEXTURE_BORDER_COLOR) {
        if (auto* e = qiv_asg_get_gl2_encoder()) { e->glSamplerParameterfvBuf(e, s, p, 4, v); }
        return;
    }
    glSamplerParameterf(s, p, v[0]);
}
QIV_GL_API void glGetSamplerParameteriv(GLuint s, GLenum p, GLint* v) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && v) {
        e->glGetSamplerParameterivBuf(e, s, p, (p == GL_TEXTURE_BORDER_COLOR) ? 4 : 1, v);
    }
}
QIV_GL_API void glGetSamplerParameterfv(GLuint s, GLenum p, GLfloat* v) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && v) {
        e->glGetSamplerParameterfvBuf(e, s, p, (p == GL_TEXTURE_BORDER_COLOR) ? 4 : 1, v);
    }
}

QIV_GL_API void glGenFramebuffers(GLsizei n, GLuint* f) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && f) {
        e->glGenFramebuffers(e, n, f);
        auto& ctx = cur_ctx();
        for (GLsizei i = 0; i < n; ++i) { ctx.known_fbos.insert(f[i]); }
    }
}
QIV_GL_API void glDeleteFramebuffers(GLsizei n, const GLuint* f) {
    if (n > 0 && f) {
        auto& ctx = cur_ctx();
        for (GLsizei i = 0; i < n; ++i) { ctx.known_fbos.erase(f[i]); }
    }
    if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && f) { e->glDeleteFramebuffers(e, n, f); }
}
QIV_GL_API GLboolean glIsFramebuffer(GLuint f) {
    return (f != 0u && cur_ctx().known_fbos.contains(f)) ? GL_TRUE : GL_FALSE;
}
QIV_GL_API void glBindFramebuffer(GLenum t, GLuint f) {
    auto& ctx = cur_ctx();
    if (f != 0u) { ctx.known_fbos.insert(f); }
    ctx.state.bind_framebuffer(t, f);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBindFramebuffer(e, t, f); }
}
QIV_GL_API void glFramebufferTexture2D(GLenum t, GLenum a, GLenum tt, GLuint tex, GLint lv) {
    auto& ctx = cur_ctx();
    const GLuint fbo = (t == GL_READ_FRAMEBUFFER) ? ctx.state.bound_read_fbo() : ctx.state.bound_draw_fbo();
    ctx.fbo_attachments[fbo_attach_key(fbo, a)] = FboAttachmentMeta{
        tex ? static_cast<GLenum>(GL_TEXTURE) : static_cast<GLenum>(GL_NONE), tex, lv};
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glFramebufferTexture2D(e, t, a, tt, tex, lv); }
}
QIV_GL_API void glFramebufferTextureLayer(GLenum t, GLenum a, GLuint tex, GLint lv, GLint layer) {
    auto& ctx = cur_ctx();
    const GLuint fbo = (t == GL_READ_FRAMEBUFFER) ? ctx.state.bound_read_fbo() : ctx.state.bound_draw_fbo();
    ctx.fbo_attachments[fbo_attach_key(fbo, a)] = FboAttachmentMeta{
        tex ? static_cast<GLenum>(GL_TEXTURE) : static_cast<GLenum>(GL_NONE), tex, lv};
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glFramebufferTextureLayer(e, t, a, tex, lv, layer); }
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
QIV_GL_API void glDiscardFramebufferEXT(GLenum t, GLsizei n, const GLenum* a) { glInvalidateFramebuffer(t, n, a); }
QIV_GL_API void glInvalidateSubFramebuffer(GLenum, GLsizei, const GLenum*, GLint, GLint, GLsizei, GLsizei) {
    // Advisory ES 3.0 hint: never forward to full-FBO glInvalidateFramebuffer or partial-rect
    // callers lose untouched pixels outside (x, y, width, height).
}
QIV_GL_API void glGenRenderbuffers(GLsizei n, GLuint* r) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && r) {
        e->glGenRenderbuffers(e, n, r);
        auto& ctx = cur_ctx();
        for (GLsizei i = 0; i < n; ++i) { ctx.known_rbos.insert(r[i]); }
    }
}
QIV_GL_API void glDeleteRenderbuffers(GLsizei n, const GLuint* r) {
    if (n > 0 && r) {
        auto& ctx = cur_ctx();
        for (GLsizei i = 0; i < n; ++i) {
            ctx.known_rbos.erase(r[i]);
            ctx.rbo_meta.erase(r[i]);
        }
    }
    if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && r) { e->glDeleteRenderbuffers(e, n, r); }
}
QIV_GL_API GLboolean glIsRenderbuffer(GLuint r) {
    return (r != 0u && cur_ctx().known_rbos.contains(r)) ? GL_TRUE : GL_FALSE;
}
QIV_GL_API void glBindRenderbuffer(GLenum t, GLuint r) {
    auto& ctx = cur_ctx();
    if (r != 0u) { ctx.known_rbos.insert(r); }
    ctx.bound_rbo = r;
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBindRenderbuffer(e, t, r); }
}
QIV_GL_API void glRenderbufferStorage(GLenum t, GLenum fmt, GLsizei w, GLsizei h) {
    auto& ctx = cur_ctx();
    if (ctx.bound_rbo != 0u) { ctx.rbo_meta[ctx.bound_rbo] = RenderbufferMeta{w, h, fmt, 0}; }
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glRenderbufferStorage(e, t, fmt, w, h); }
}
QIV_GL_API void glRenderbufferStorageMultisample(GLenum t, GLsizei s, GLenum fmt, GLsizei w, GLsizei h) {
    auto& ctx = cur_ctx();
    auto* e = qiv_asg_get_gl2_encoder();
    if (ctx.bound_rbo != 0u && s >= 0 && w >= 0 && h >= 0) {
        int32_t actual_samples = 0;
        bool valid_samples = (s == 0);
        if (s > 0 && e != nullptr) {
            GLint num_counts = 0;
            e->glGetInternalformativBuf(e, GL_RENDERBUFFER, fmt, GL_NUM_SAMPLE_COUNTS, 1, &num_counts);
            if (num_counts > 0) {
                const GLsizei query_n = std::min<GLsizei>(num_counts, 16);
                std::array<GLint, 16> supported{};
                e->glGetInternalformativBuf(e, GL_RENDERBUFFER, fmt, GL_SAMPLES, query_n, supported.data());
                valid_samples = qiv::gfx::qiv_gles_resolve_msaa_samples(
                    s, supported.data(), static_cast<size_t>(query_n), actual_samples);
            }
        } else if (s > 0) {
            static constexpr std::array<int32_t, 2> kFallbackSupported = {4, 2};
            valid_samples = qiv::gfx::qiv_gles_resolve_msaa_samples(
                s, kFallbackSupported.data(), kFallbackSupported.size(), actual_samples);
        }
        if (valid_samples) {
            ctx.rbo_meta[ctx.bound_rbo] = RenderbufferMeta{w, h, fmt, actual_samples};
        }
    }
    if (e != nullptr) { e->glRenderbufferStorageMultisample(e, t, s, fmt, w, h); }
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
        case GL_RENDERBUFFER_SAMPLES: *params = m.samples; break;
        default: *params = 0; break;
    }
}
QIV_GL_API void glGetInternalformativ(GLenum target, GLenum internalformat, GLenum pname, GLsizei bufSize, GLint* params) {
    if (params == nullptr || bufSize <= 0) { return; }
    if (auto* e = qiv_asg_get_gl2_encoder()) {
        const GLsizei clamped = std::min<GLsizei>(bufSize, 4096);
        e->glGetInternalformativBuf(e, target, internalformat, pname, clamped, params);
        return;
    }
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
QIV_GL_API void glGetSynciv(GLsync sync, GLenum pname, GLsizei bufSize, GLsizei* length, GLint* values) {
    if (sync == nullptr || bufSize <= 0 || values == nullptr) {
        if (length != nullptr) { *length = 0; }
        return;
    }
    switch (pname) {
        case GL_OBJECT_TYPE: values[0] = GL_SYNC_FENCE; break;
        case GL_SYNC_STATUS: values[0] = GL_SIGNALED; break;
        case GL_SYNC_CONDITION: values[0] = GL_SYNC_GPU_COMMANDS_COMPLETE; break;
        case GL_SYNC_FLAGS: values[0] = 0; break;
        default: values[0] = 0; break;
    }
    if (length != nullptr) { *length = 1; }
}

QIV_GL_API void glGenQueries(GLsizei n, GLuint* ids) {
    if (n <= 0 || ids == nullptr) { return; }
    auto& ctx = cur_ctx();
    for (GLsizei i = 0; i < n; ++i) {
        ids[i] = ctx.next_query_id++;
        ctx.known_queries.insert(ids[i]);
    }
}
QIV_GL_API void glDeleteQueries(GLsizei n, const GLuint* ids) {
    if (n <= 0 || ids == nullptr) { return; }
    auto& ctx = cur_ctx();
    for (GLsizei i = 0; i < n; ++i) { ctx.known_queries.erase(ids[i]); }
}
QIV_GL_API GLboolean glIsQuery(GLuint id) {
    return (id != 0u && cur_ctx().known_queries.contains(id)) ? GL_TRUE : GL_FALSE;
}
QIV_GL_API void glBeginQuery(GLenum, GLuint) {}
QIV_GL_API void glEndQuery(GLenum) {}
QIV_GL_API void glGetQueryiv(GLenum, GLenum pname, GLint* params) {
    if (params != nullptr) { *params = (pname == GL_CURRENT_QUERY) ? 0 : 0; }
}
QIV_GL_API void glGetQueryObjectuiv(GLuint, GLenum pname, GLuint* params) {
    if (params != nullptr) { *params = (pname == GL_QUERY_RESULT_AVAILABLE) ? GL_TRUE : 1u; }
}

QIV_GL_API void glGenTransformFeedbacks(GLsizei n, GLuint* ids) {
    if (n <= 0 || ids == nullptr) { return; }
    auto& ctx = cur_ctx();
    for (GLsizei i = 0; i < n; ++i) {
        ids[i] = ctx.next_tf_id++;
        ctx.known_tfs.insert(ids[i]);
    }
}
QIV_GL_API void glDeleteTransformFeedbacks(GLsizei n, const GLuint* ids) {
    if (n <= 0 || ids == nullptr) { return; }
    auto& ctx = cur_ctx();
    for (GLsizei i = 0; i < n; ++i) { ctx.known_tfs.erase(ids[i]); }
}
QIV_GL_API void glBindTransformFeedback(GLenum, GLuint id) {
    if (id != 0u) { cur_ctx().known_tfs.insert(id); }
}
QIV_GL_API GLboolean glIsTransformFeedback(GLuint id) {
    return (id != 0u && cur_ctx().known_tfs.contains(id)) ? GL_TRUE : GL_FALSE;
}
QIV_GL_API void glBeginTransformFeedback(GLenum) {}
QIV_GL_API void glEndTransformFeedback(void) {}
QIV_GL_API void glPauseTransformFeedback(void) {}
QIV_GL_API void glResumeTransformFeedback(void) {}
QIV_GL_API void glTransformFeedbackVaryings(GLuint, GLsizei, const GLchar* const*, GLenum) {}
QIV_GL_API void glGetTransformFeedbackVarying(
    GLuint, GLuint, GLsizei bufSize, GLsizei* length, GLsizei* size, GLenum* type, GLchar* name) {
    if (length != nullptr) { *length = 0; }
    if (size != nullptr) { *size = 0; }
    if (type != nullptr) { *type = GL_FLOAT; }
    if (name != nullptr && bufSize > 0) { name[0] = '\0'; }
}

QIV_GL_API void glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, void* px) {
    auto* e = qiv_asg_get_gl2_encoder();
    if (!e) { return; }
    auto& ctx = cur_ctx();
    if (current_bound_buffer(ctx, GL_PIXEL_PACK_BUFFER) != 0u) {
        e->glReadPixelsOffset(e, x, y, w, h, fmt, type, static_cast<GLuint>(reinterpret_cast<uintptr_t>(px)));
        return;
    }
    if (px == nullptr) { return; }
    const uint32_t bytes = static_cast<uint32_t>(ctx.state.compute_pixel_data_bytes(w, h, fmt, type, true));
    if (bytes > 0u) {
        e->glReadPixelsBuf(e, x, y, w, h, fmt, type, px, bytes);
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

// ---- OpenGL ES 3.1 Core Entry Points ----
QIV_GL_API void glDispatchCompute(GLuint gx, GLuint gy, GLuint gz) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glDispatchCompute(e, gx, gy, gz); }
}
QIV_GL_API void glDispatchComputeIndirect(GLintptr indirect) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glDispatchComputeIndirect(e, indirect); }
}
QIV_GL_API void glMemoryBarrier(GLbitfield barriers) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glMemoryBarrier(e, barriers); }
}
QIV_GL_API void glMemoryBarrierByRegion(GLbitfield barriers) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glMemoryBarrierByRegion(e, barriers); }
}
QIV_GL_API void glDrawArraysIndirect(GLenum mode, const void* indirect) {
    if (auto* e = qiv_asg_get_gl2_encoder()) {
        e->glDrawArraysIndirectOffset(e, mode, static_cast<GLuint>(reinterpret_cast<uintptr_t>(indirect)));
    }
}
QIV_GL_API void glDrawElementsIndirect(GLenum mode, GLenum type, const void* indirect) {
    if (auto* e = qiv_asg_get_gl2_encoder()) {
        e->glDrawElementsIndirectOffset(e, mode, type, static_cast<GLuint>(reinterpret_cast<uintptr_t>(indirect)));
    }
}
QIV_GL_API void glBindVertexBuffer(GLuint bindingindex, GLuint buffer, GLintptr offset, GLsizei stride) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBindVertexBuffer(e, bindingindex, buffer, offset, stride); }
}
QIV_GL_API void glVertexAttribFormat(
    GLuint attribindex, GLint size, GLenum type, GLboolean normalized, GLuint relativeoffset) {
    if (auto* e = qiv_asg_get_gl2_encoder()) {
        e->glVertexAttribFormat(e, attribindex, size, type, normalized, relativeoffset);
    }
}
QIV_GL_API void glVertexAttribIFormat(GLuint attribindex, GLint size, GLenum type, GLuint relativeoffset) {
    if (auto* e = qiv_asg_get_gl2_encoder()) {
        e->glVertexAttribIFormat(e, attribindex, size, type, relativeoffset);
    }
}
QIV_GL_API void glVertexAttribBinding(GLuint attribindex, GLuint bindingindex) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glVertexAttribBinding(e, attribindex, bindingindex); }
}
QIV_GL_API void glVertexBindingDivisor(GLuint bindingindex, GLuint divisor) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glVertexBindingDivisor(e, bindingindex, divisor); }
}
QIV_GL_API void glTexStorage2DMultisample(
    GLenum target, GLsizei samples, GLenum internalformat, GLsizei width, GLsizei height, GLboolean fixedsamplelocations) {
    if (auto* e = qiv_asg_get_gl2_encoder()) {
        e->glTexStorage2DMultisample(e, target, samples, internalformat, width, height, fixedsamplelocations);
    }
}
QIV_GL_API void glGetMultisamplefv(GLenum pname, GLuint index, GLfloat* val) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && val != nullptr) {
        e->glGetMultisamplefvBuf(e, pname, index, (pname == GL_SAMPLE_POSITION) ? 2 : 1, val);
    }
}
QIV_GL_API void glSampleMaski(GLuint maskNumber, GLbitfield mask) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glSampleMaski(e, maskNumber, mask); }
}
QIV_GL_API void glFramebufferParameteri(GLenum target, GLenum pname, GLint param) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glFramebufferParameteri(e, target, pname, param); }
}
QIV_GL_API void glGetFramebufferParameteriv(GLenum target, GLenum pname, GLint* params) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && params != nullptr) {
        e->glGetFramebufferParameterivBuf(e, target, pname, 1, params);
    }
}
QIV_GL_API void glBindImageTexture(
    GLuint unit, GLuint texture, GLint level, GLboolean layered, GLint layer, GLenum access, GLenum format) {
    if (auto* e = qiv_asg_get_gl2_encoder()) {
        e->glBindImageTexture(e, unit, texture, level, layered, layer, access, format);
    }
}
QIV_GL_API void glGetTexLevelParameteriv(GLenum target, GLint level, GLenum pname, GLint* params) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && params != nullptr) {
        e->glGetTexLevelParameterivBuf(e, target, level, pname, 1, params);
    }
}
QIV_GL_API void glGetTexLevelParameterfv(GLenum target, GLint level, GLenum pname, GLfloat* params) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && params != nullptr) {
        e->glGetTexLevelParameterfvBuf(e, target, level, pname, 1, params);
    }
}
QIV_GL_API void glGetProgramInterfaceiv(GLuint program, GLenum programInterface, GLenum pname, GLint* params) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && params != nullptr) {
        e->glGetProgramInterfaceivBuf(e, program, programInterface, pname, 1, params);
    }
}
QIV_GL_API GLuint glGetProgramResourceIndex(GLuint program, GLenum programInterface, const GLchar* name) {
    auto* e = qiv_asg_get_gl2_encoder();
    return (e && name != nullptr) ? e->glGetProgramResourceIndex(e, program, programInterface, name) : GL_INVALID_INDEX;
}
QIV_GL_API void glGetProgramResourceName(
    GLuint program, GLenum programInterface, GLuint index, GLsizei bufSize, GLsizei* length, GLchar* name) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && bufSize >= 0) {
        e->glGetProgramResourceNameBuf(
            e, program, programInterface, index, (name != nullptr) ? std::min<GLsizei>(bufSize, 65536) : 0, length, name);
    }
}
QIV_GL_API void glGetProgramResourceiv(
    GLuint program, GLenum programInterface, GLuint index, GLsizei propCount,
    const GLenum* props, GLsizei count, GLsizei* length, GLint* params) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && propCount > 0 && props != nullptr && count > 0 && params != nullptr) {
        e->glGetProgramResourceivBuf(
            e, program, programInterface, index, propCount, props, std::min<GLsizei>(count, 65536), length, params);
    }
}
QIV_GL_API GLint glGetProgramResourceLocation(GLuint program, GLenum programInterface, const GLchar* name) {
    auto* e = qiv_asg_get_gl2_encoder();
    return (e && name != nullptr) ? e->glGetProgramResourceLocation(e, program, programInterface, name) : -1;
}
QIV_GL_API GLuint glCreateShaderProgramv(GLenum type, GLsizei count, const GLchar* const* strings) {
    auto* e = qiv_asg_get_gl2_encoder();
    if (!e || count <= 0 || strings == nullptr) { return 0u; }
    std::string combined;
    for (GLsizei i = 0; i < count; ++i) {
        if (strings[i] != nullptr) { combined.append(strings[i]); }
    }
    const GLuint prog = e->glCreateShaderProgramString(e, type, combined.c_str(), static_cast<GLsizei>(combined.size()));
    if (prog != 0u) { cur_ctx().known_programs.insert(prog); }
    return prog;
}
QIV_GL_API void glGenProgramPipelines(GLsizei n, GLuint* pipelines) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && pipelines != nullptr) {
        e->glGenProgramPipelines(e, n, pipelines);
        auto& ctx = cur_ctx();
        for (GLsizei i = 0; i < n; ++i) { ctx.known_pipelines.insert(pipelines[i]); }
    }
}
QIV_GL_API void glDeleteProgramPipelines(GLsizei n, const GLuint* pipelines) {
    if (n > 0 && pipelines != nullptr) {
        auto& ctx = cur_ctx();
        for (GLsizei i = 0; i < n; ++i) { ctx.known_pipelines.erase(pipelines[i]); }
    }
    if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && pipelines != nullptr) {
        e->glDeleteProgramPipelines(e, n, pipelines);
    }
}
QIV_GL_API void glBindProgramPipeline(GLuint pipeline) {
    if (pipeline != 0u) { cur_ctx().known_pipelines.insert(pipeline); }
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBindProgramPipeline(e, pipeline); }
}
QIV_GL_API GLboolean glIsProgramPipeline(GLuint pipeline) {
    return (pipeline != 0u && cur_ctx().known_pipelines.contains(pipeline)) ? GL_TRUE : GL_FALSE;
}
QIV_GL_API void glUseProgramStages(GLuint pipeline, GLbitfield stages, GLuint program) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUseProgramStages(e, pipeline, stages, program); }
}
QIV_GL_API void glActiveShaderProgram(GLuint pipeline, GLuint program) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glActiveShaderProgram(e, pipeline, program); }
}
QIV_GL_API void glValidateProgramPipeline(GLuint pipeline) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glValidateProgramPipeline(e, pipeline); }
}
QIV_GL_API void glGetProgramPipelineiv(GLuint pipeline, GLenum pname, GLint* params) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && params != nullptr) {
        e->glGetProgramPipelineivBuf(e, pipeline, pname, 1, params);
    }
}
QIV_GL_API void glGetProgramPipelineInfoLog(GLuint pipeline, GLsizei bufSize, GLsizei* length, GLchar* infoLog) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && bufSize >= 0) {
        e->glGetProgramPipelineInfoLogBuf(
            e, pipeline, (infoLog != nullptr) ? std::min<GLsizei>(bufSize, 65536) : 0, length, infoLog);
    }
}
QIV_GL_API void glProgramUniform1i(GLuint p, GLint l, GLint v0) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glProgramUniform1iv(e, p, l, 1, &v0); }
}
QIV_GL_API void glProgramUniform2i(GLuint p, GLint l, GLint v0, GLint v1) {
    const GLint v[2] = {v0, v1};
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glProgramUniform2iv(e, p, l, 1, v); }
}
QIV_GL_API void glProgramUniform3i(GLuint p, GLint l, GLint v0, GLint v1, GLint v2) {
    const GLint v[3] = {v0, v1, v2};
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glProgramUniform3iv(e, p, l, 1, v); }
}
QIV_GL_API void glProgramUniform4i(GLuint p, GLint l, GLint v0, GLint v1, GLint v2, GLint v3) {
    const GLint v[4] = {v0, v1, v2, v3};
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glProgramUniform4iv(e, p, l, 1, v); }
}
QIV_GL_API void glProgramUniform1ui(GLuint p, GLint l, GLuint v0) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glProgramUniform1uiv(e, p, l, 1, &v0); }
}
QIV_GL_API void glProgramUniform2ui(GLuint p, GLint l, GLuint v0, GLuint v1) {
    const GLuint v[2] = {v0, v1};
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glProgramUniform2uiv(e, p, l, 1, v); }
}
QIV_GL_API void glProgramUniform3ui(GLuint p, GLint l, GLuint v0, GLuint v1, GLuint v2) {
    const GLuint v[3] = {v0, v1, v2};
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glProgramUniform3uiv(e, p, l, 1, v); }
}
QIV_GL_API void glProgramUniform4ui(GLuint p, GLint l, GLuint v0, GLuint v1, GLuint v2, GLuint v3) {
    const GLuint v[4] = {v0, v1, v2, v3};
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glProgramUniform4uiv(e, p, l, 1, v); }
}
QIV_GL_API void glProgramUniform1f(GLuint p, GLint l, GLfloat v0) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glProgramUniform1fv(e, p, l, 1, &v0); }
}
QIV_GL_API void glProgramUniform2f(GLuint p, GLint l, GLfloat v0, GLfloat v1) {
    const GLfloat v[2] = {v0, v1};
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glProgramUniform2fv(e, p, l, 1, v); }
}
QIV_GL_API void glProgramUniform3f(GLuint p, GLint l, GLfloat v0, GLfloat v1, GLfloat v2) {
    const GLfloat v[3] = {v0, v1, v2};
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glProgramUniform3fv(e, p, l, 1, v); }
}
QIV_GL_API void glProgramUniform4f(GLuint p, GLint l, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3) {
    const GLfloat v[4] = {v0, v1, v2, v3};
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glProgramUniform4fv(e, p, l, 1, v); }
}
QIV_GL_API void glProgramUniform1iv(GLuint p, GLint l, GLsizei c, const GLint* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glProgramUniform1iv(e, p, l, c, v); } }
QIV_GL_API void glProgramUniform2iv(GLuint p, GLint l, GLsizei c, const GLint* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glProgramUniform2iv(e, p, l, c, v); } }
QIV_GL_API void glProgramUniform3iv(GLuint p, GLint l, GLsizei c, const GLint* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glProgramUniform3iv(e, p, l, c, v); } }
QIV_GL_API void glProgramUniform4iv(GLuint p, GLint l, GLsizei c, const GLint* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glProgramUniform4iv(e, p, l, c, v); } }
QIV_GL_API void glProgramUniform1uiv(GLuint p, GLint l, GLsizei c, const GLuint* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glProgramUniform1uiv(e, p, l, c, v); } }
QIV_GL_API void glProgramUniform2uiv(GLuint p, GLint l, GLsizei c, const GLuint* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glProgramUniform2uiv(e, p, l, c, v); } }
QIV_GL_API void glProgramUniform3uiv(GLuint p, GLint l, GLsizei c, const GLuint* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glProgramUniform3uiv(e, p, l, c, v); } }
QIV_GL_API void glProgramUniform4uiv(GLuint p, GLint l, GLsizei c, const GLuint* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glProgramUniform4uiv(e, p, l, c, v); } }
QIV_GL_API void glProgramUniform1fv(GLuint p, GLint l, GLsizei c, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glProgramUniform1fv(e, p, l, c, v); } }
QIV_GL_API void glProgramUniform2fv(GLuint p, GLint l, GLsizei c, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glProgramUniform2fv(e, p, l, c, v); } }
QIV_GL_API void glProgramUniform3fv(GLuint p, GLint l, GLsizei c, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glProgramUniform3fv(e, p, l, c, v); } }
QIV_GL_API void glProgramUniform4fv(GLuint p, GLint l, GLsizei c, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glProgramUniform4fv(e, p, l, c, v); } }
QIV_GL_API void glProgramUniformMatrix2fv(GLuint p, GLint l, GLsizei c, GLboolean t, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glProgramUniformMatrix2fv(e, p, l, c, t, v); } }
QIV_GL_API void glProgramUniformMatrix3fv(GLuint p, GLint l, GLsizei c, GLboolean t, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glProgramUniformMatrix3fv(e, p, l, c, t, v); } }
QIV_GL_API void glProgramUniformMatrix4fv(GLuint p, GLint l, GLsizei c, GLboolean t, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glProgramUniformMatrix4fv(e, p, l, c, t, v); } }
QIV_GL_API void glProgramUniformMatrix2x3fv(GLuint p, GLint l, GLsizei c, GLboolean t, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glProgramUniformMatrix2x3fv(e, p, l, c, t, v); } }
QIV_GL_API void glProgramUniformMatrix3x2fv(GLuint p, GLint l, GLsizei c, GLboolean t, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glProgramUniformMatrix3x2fv(e, p, l, c, t, v); } }
QIV_GL_API void glProgramUniformMatrix2x4fv(GLuint p, GLint l, GLsizei c, GLboolean t, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glProgramUniformMatrix2x4fv(e, p, l, c, t, v); } }
QIV_GL_API void glProgramUniformMatrix4x2fv(GLuint p, GLint l, GLsizei c, GLboolean t, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glProgramUniformMatrix4x2fv(e, p, l, c, t, v); } }
QIV_GL_API void glProgramUniformMatrix3x4fv(GLuint p, GLint l, GLsizei c, GLboolean t, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glProgramUniformMatrix3x4fv(e, p, l, c, t, v); } }
QIV_GL_API void glProgramUniformMatrix4x3fv(GLuint p, GLint l, GLsizei c, GLboolean t, const GLfloat* v) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && v) { e->glProgramUniformMatrix4x3fv(e, p, l, c, t, v); } }
QIV_GL_API void glGetBooleani_v(GLenum target, GLuint index, GLboolean* data) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && data != nullptr) {
        e->glGetBooleani_vBuf(e, target, index, (target == GL_COLOR_WRITEMASK) ? 4 : 1, data);
    }
}

// ---- OpenGL ES 3.2 Core Entry Points (+ KHR/EXT aliases for advertised extensions) ----
QIV_GL_API void glCopyImageSubData(
    GLuint srcName, GLenum srcTarget, GLint srcLevel, GLint srcX, GLint srcY, GLint srcZ,
    GLuint dstName, GLenum dstTarget, GLint dstLevel, GLint dstX, GLint dstY, GLint dstZ,
    GLsizei srcWidth, GLsizei srcHeight, GLsizei srcDepth) {
    if (auto* e = qiv_asg_get_gl2_encoder()) {
        e->glCopyImageSubData(
            e, srcName, srcTarget, srcLevel, srcX, srcY, srcZ,
            dstName, dstTarget, dstLevel, dstX, dstY, dstZ,
            srcWidth, srcHeight, srcDepth);
    }
}
QIV_GL_API void glCopyImageSubDataEXT(
    GLuint srcName, GLenum srcTarget, GLint srcLevel, GLint srcX, GLint srcY, GLint srcZ,
    GLuint dstName, GLenum dstTarget, GLint dstLevel, GLint dstX, GLint dstY, GLint dstZ,
    GLsizei srcWidth, GLsizei srcHeight, GLsizei srcDepth) {
    glCopyImageSubData(
        srcName, srcTarget, srcLevel, srcX, srcY, srcZ,
        dstName, dstTarget, dstLevel, dstX, dstY, dstZ,
        srcWidth, srcHeight, srcDepth);
}
QIV_GL_API void glDrawElementsBaseVertex(
    GLenum mode, GLsizei count, GLenum type, const void* indices, GLint basevertex) {
    auto* e = qiv_asg_get_gl2_encoder();
    if (!e || count <= 0) { return; }
    auto& st_ref = cur_ctx().state;
    if (st_ref.bound_element_array_buffer() != 0u) {
        e->glDrawElementsBaseVertexOffset(
            e, mode, count, type, static_cast<GLuint>(reinterpret_cast<uintptr_t>(indices)), basevertex);
        return;
    }
    const size_t elem_sz = index_type_bytes(type);
    if (indices == nullptr || elem_sz == 0u) { return; }
    GLuint tmp_ibo = 0u;
    e->glGenBuffers(e, 1, &tmp_ibo);
    e->glBindBuffer(e, GL_ELEMENT_ARRAY_BUFFER, tmp_ibo);
    e->glBufferData(e, GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(static_cast<size_t>(count) * elem_sz), indices, GL_STREAM_DRAW);
    e->glDrawElementsBaseVertexOffset(e, mode, count, type, 0u, basevertex);
    e->glBindBuffer(e, GL_ELEMENT_ARRAY_BUFFER, 0u);
    e->glDeleteBuffers(e, 1, &tmp_ibo);
}
QIV_GL_API void glDrawElementsBaseVertexEXT(
    GLenum mode, GLsizei count, GLenum type, const void* indices, GLint basevertex) {
    glDrawElementsBaseVertex(mode, count, type, indices, basevertex);
}
QIV_GL_API void glDrawRangeElementsBaseVertex(
    GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const void* indices, GLint basevertex) {
    auto* e = qiv_asg_get_gl2_encoder();
    if (!e || count <= 0) { return; }
    auto& st_ref = cur_ctx().state;
    if (st_ref.bound_element_array_buffer() != 0u) {
        e->glDrawRangeElementsBaseVertexOffset(
            e, mode, start, end, count, type, static_cast<GLuint>(reinterpret_cast<uintptr_t>(indices)), basevertex);
        return;
    }
    glDrawElementsBaseVertex(mode, count, type, indices, basevertex);
}
QIV_GL_API void glDrawRangeElementsBaseVertexEXT(
    GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const void* indices, GLint basevertex) {
    glDrawRangeElementsBaseVertex(mode, start, end, count, type, indices, basevertex);
}
QIV_GL_API void glDrawElementsInstancedBaseVertex(
    GLenum mode, GLsizei count, GLenum type, const void* indices, GLsizei instancecount, GLint basevertex) {
    auto* e = qiv_asg_get_gl2_encoder();
    if (!e || count <= 0 || instancecount <= 0) { return; }
    auto& st_ref = cur_ctx().state;
    if (st_ref.bound_element_array_buffer() != 0u) {
        e->glDrawElementsInstancedBaseVertexOffset(
            e, mode, count, type, static_cast<GLuint>(reinterpret_cast<uintptr_t>(indices)), instancecount, basevertex);
        return;
    }
    const size_t elem_sz = index_type_bytes(type);
    if (indices == nullptr || elem_sz == 0u) { return; }
    GLuint tmp_ibo = 0u;
    e->glGenBuffers(e, 1, &tmp_ibo);
    e->glBindBuffer(e, GL_ELEMENT_ARRAY_BUFFER, tmp_ibo);
    e->glBufferData(e, GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(static_cast<size_t>(count) * elem_sz), indices, GL_STREAM_DRAW);
    e->glDrawElementsInstancedBaseVertexOffset(e, mode, count, type, 0u, instancecount, basevertex);
    e->glBindBuffer(e, GL_ELEMENT_ARRAY_BUFFER, 0u);
    e->glDeleteBuffers(e, 1, &tmp_ibo);
}
QIV_GL_API void glDrawElementsInstancedBaseVertexEXT(
    GLenum mode, GLsizei count, GLenum type, const void* indices, GLsizei instancecount, GLint basevertex) {
    glDrawElementsInstancedBaseVertex(mode, count, type, indices, instancecount, basevertex);
}
QIV_GL_API void glBlendBarrier(void) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBlendBarrier(e); }
}
QIV_GL_API void glEnablei(GLenum target, GLuint index) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glEnablei(e, target, index); }
}
QIV_GL_API void glDisablei(GLenum target, GLuint index) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glDisablei(e, target, index); }
}
QIV_GL_API GLboolean glIsEnabledi(GLenum target, GLuint index) {
    auto* e = qiv_asg_get_gl2_encoder();
    return e ? e->glIsEnabledi(e, target, index) : GL_FALSE;
}
QIV_GL_API void glBlendEquationi(GLuint buf, GLenum mode) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBlendEquationi(e, buf, mode); }
}
QIV_GL_API void glBlendEquationSeparatei(GLuint buf, GLenum modeRGB, GLenum modeAlpha) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBlendEquationSeparatei(e, buf, modeRGB, modeAlpha); }
}
QIV_GL_API void glBlendFunci(GLuint buf, GLenum src, GLenum dst) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBlendFunci(e, buf, src, dst); }
}
QIV_GL_API void glBlendFuncSeparatei(GLuint buf, GLenum srcRGB, GLenum dstRGB, GLenum srcAlpha, GLenum dstAlpha) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBlendFuncSeparatei(e, buf, srcRGB, dstRGB, srcAlpha, dstAlpha); }
}
QIV_GL_API void glColorMaski(GLuint index, GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glColorMaski(e, index, r, g, b, a); }
}
QIV_GL_API void glFramebufferTexture(GLenum target, GLenum attachment, GLuint texture, GLint level) {
    auto& ctx = cur_ctx();
    const GLuint fbo = (target == GL_READ_FRAMEBUFFER) ? ctx.state.bound_read_fbo() : ctx.state.bound_draw_fbo();
    ctx.fbo_attachments[fbo_attach_key(fbo, attachment)] = FboAttachmentMeta{
        texture ? static_cast<GLenum>(GL_TEXTURE) : static_cast<GLenum>(GL_NONE), texture, level};
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glFramebufferTexture(e, target, attachment, texture, level); }
}
QIV_GL_API void glPatchParameteri(GLenum pname, GLint value) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glPatchParameteri(e, pname, value); }
}
QIV_GL_API void glPrimitiveBoundingBox(
    GLfloat minX, GLfloat minY, GLfloat minZ, GLfloat minW,
    GLfloat maxX, GLfloat maxY, GLfloat maxZ, GLfloat maxW) {
    if (auto* e = qiv_asg_get_gl2_encoder()) {
        e->glPrimitiveBoundingBox(e, minX, minY, minZ, minW, maxX, maxY, maxZ, maxW);
    }
}
QIV_GL_API void glMinSampleShading(GLfloat value) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glMinSampleShading(e, value); }
}
QIV_GL_API void glTexBuffer(GLenum target, GLenum internalformat, GLuint buffer) {
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glTexBuffer(e, target, internalformat, buffer); }
}
QIV_GL_API void glTexBufferEXT(GLenum target, GLenum internalformat, GLuint buffer) {
    glTexBuffer(target, internalformat, buffer);
}
QIV_GL_API void glTexBufferRange(
    GLenum target, GLenum internalformat, GLuint buffer, GLintptr offset, GLsizeiptr size) {
    if (auto* e = qiv_asg_get_gl2_encoder()) {
        e->glTexBufferRange(e, target, internalformat, buffer, offset, size);
    }
}
QIV_GL_API void glTexBufferRangeEXT(
    GLenum target, GLenum internalformat, GLuint buffer, GLintptr offset, GLsizeiptr size) {
    glTexBufferRange(target, internalformat, buffer, offset, size);
}
QIV_GL_API void glTexStorage3DMultisample(
    GLenum target, GLsizei samples, GLenum internalformat,
    GLsizei width, GLsizei height, GLsizei depth, GLboolean fixedsamplelocations) {
    if (auto* e = qiv_asg_get_gl2_encoder()) {
        e->glTexStorage3DMultisample(e, target, samples, internalformat, width, height, depth, fixedsamplelocations);
    }
}
QIV_GL_API void glTexParameterIiv(GLenum target, GLenum pname, const GLint* params) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && params != nullptr) {
        e->glTexParameterIivBuf(e, target, pname, (pname == GL_TEXTURE_BORDER_COLOR) ? 4 : 1, params);
    }
}
QIV_GL_API void glTexParameterIuiv(GLenum target, GLenum pname, const GLuint* params) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && params != nullptr) {
        e->glTexParameterIuivBuf(e, target, pname, (pname == GL_TEXTURE_BORDER_COLOR) ? 4 : 1, params);
    }
}
QIV_GL_API void glGetTexParameterIiv(GLenum target, GLenum pname, GLint* params) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && params != nullptr) {
        e->glGetTexParameterIivBuf(e, target, pname, (pname == GL_TEXTURE_BORDER_COLOR) ? 4 : 1, params);
    }
}
QIV_GL_API void glGetTexParameterIuiv(GLenum target, GLenum pname, GLuint* params) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && params != nullptr) {
        e->glGetTexParameterIuivBuf(e, target, pname, (pname == GL_TEXTURE_BORDER_COLOR) ? 4 : 1, params);
    }
}
QIV_GL_API void glSamplerParameterIiv(GLuint sampler, GLenum pname, const GLint* param) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && param != nullptr) {
        e->glSamplerParameterIivBuf(e, sampler, pname, (pname == GL_TEXTURE_BORDER_COLOR) ? 4 : 1, param);
    }
}
QIV_GL_API void glSamplerParameterIuiv(GLuint sampler, GLenum pname, const GLuint* param) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && param != nullptr) {
        e->glSamplerParameterIuivBuf(e, sampler, pname, (pname == GL_TEXTURE_BORDER_COLOR) ? 4 : 1, param);
    }
}
QIV_GL_API void glGetSamplerParameterIiv(GLuint sampler, GLenum pname, GLint* params) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && params != nullptr) {
        e->glGetSamplerParameterIivBuf(e, sampler, pname, (pname == GL_TEXTURE_BORDER_COLOR) ? 4 : 1, params);
    }
}
QIV_GL_API void glGetSamplerParameterIuiv(GLuint sampler, GLenum pname, GLuint* params) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && params != nullptr) {
        e->glGetSamplerParameterIuivBuf(e, sampler, pname, (pname == GL_TEXTURE_BORDER_COLOR) ? 4 : 1, params);
    }
}
QIV_GL_API GLenum glGetGraphicsResetStatus(void) {
    auto* e = qiv_asg_get_gl2_encoder();
    return e ? e->glGetGraphicsResetStatus(e) : GL_NO_ERROR;
}
QIV_GL_API void glReadnPixels(
    GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, GLsizei bufSize, void* data) {
    auto* e = qiv_asg_get_gl2_encoder();
    if (!e || bufSize < 0) { return; }
    auto& ctx = cur_ctx();
    if (current_bound_buffer(ctx, GL_PIXEL_PACK_BUFFER) != 0u) {
        e->glReadPixelsOffset(e, x, y, width, height, format, type, static_cast<GLuint>(reinterpret_cast<uintptr_t>(data)));
        return;
    }
    if (data == nullptr) { return; }
    const size_t bytes = ctx.state.compute_pixel_data_bytes(width, height, format, type, true);
    if (bytes > 0u && bytes <= static_cast<size_t>(bufSize)) {
        e->glReadPixelsBuf(e, x, y, width, height, format, type, data, static_cast<uint32_t>(bytes));
    }
}
QIV_GL_API void glGetnUniformfv(GLuint program, GLint location, GLsizei bufSize, GLfloat* params) {
    if (params == nullptr || bufSize < static_cast<GLsizei>(sizeof(GLfloat))) { return; }
    const GLsizei count = std::min<GLsizei>(bufSize / static_cast<GLsizei>(sizeof(GLfloat)), 16);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glGetUniformfvBuf(e, program, location, count, params); }
}
QIV_GL_API void glGetnUniformiv(GLuint program, GLint location, GLsizei bufSize, GLint* params) {
    if (params == nullptr || bufSize < static_cast<GLsizei>(sizeof(GLint))) { return; }
    const GLsizei count = std::min<GLsizei>(bufSize / static_cast<GLsizei>(sizeof(GLint)), 16);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glGetUniformivBuf(e, program, location, count, params); }
}
QIV_GL_API void glGetnUniformuiv(GLuint program, GLint location, GLsizei bufSize, GLuint* params) {
    if (params == nullptr || bufSize < static_cast<GLsizei>(sizeof(GLuint))) { return; }
    const GLsizei count = std::min<GLsizei>(bufSize / static_cast<GLsizei>(sizeof(GLuint)), 16);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glGetUniformuivBuf(e, program, location, count, params); }
}

// Client-side GL_KHR_debug / ES 3.2 debug group & object label helpers.
QIV_GL_API void glDebugMessageControl(GLenum, GLenum, GLenum, GLsizei, const GLuint*, GLboolean) {}
QIV_GL_API void glDebugMessageInsert(GLenum, GLenum, GLuint, GLenum, GLsizei, const GLchar*) {}
QIV_GL_API void glDebugMessageCallback(GLDEBUGPROC callback, const void* userParam) {
    auto& ctx = cur_ctx();
    ctx.debug_callback = callback;
    ctx.debug_user_param = userParam;
}
QIV_GL_API GLuint glGetDebugMessageLog(
    GLuint, GLsizei, GLenum*, GLenum*, GLuint*, GLenum*, GLsizei*, GLchar*) {
    return 0u;
}
QIV_GL_API void glPushDebugGroup(GLenum, GLuint, GLsizei, const GLchar*) {
    auto& ctx = cur_ctx();
    if (ctx.debug_group_depth < 64u) { ++ctx.debug_group_depth; }
}
QIV_GL_API void glPopDebugGroup(void) {
    auto& ctx = cur_ctx();
    if (ctx.debug_group_depth > 0u) { --ctx.debug_group_depth; }
}
QIV_GL_API void glObjectLabel(GLenum identifier, GLuint name, GLsizei length, const GLchar* label) {
    const uint64_t key = (static_cast<uint64_t>(identifier) << 32) | static_cast<uint64_t>(name);
    auto& ctx = cur_ctx();
    if (label == nullptr) {
        ctx.object_labels.erase(key);
        return;
    }
    const size_t n = (length < 0) ? std::strlen(label) : static_cast<size_t>(length);
    ctx.object_labels[key] = std::string(label, std::min<size_t>(n, 255u));
}
QIV_GL_API void glGetObjectLabel(
    GLenum identifier, GLuint name, GLsizei bufSize, GLsizei* length, GLchar* label) {
    const uint64_t key = (static_cast<uint64_t>(identifier) << 32) | static_cast<uint64_t>(name);
    auto& ctx = cur_ctx();
    auto it = ctx.object_labels.find(key);
    const std::string& s = (it != ctx.object_labels.end()) ? it->second : std::string();
    const GLsizei copy_n = (bufSize > 0 && label != nullptr)
                               ? static_cast<GLsizei>(std::min<size_t>(s.size(), static_cast<size_t>(bufSize - 1)))
                               : 0;
    if (label != nullptr && bufSize > 0) {
        if (copy_n > 0) { std::memcpy(label, s.data(), static_cast<size_t>(copy_n)); }
        label[copy_n] = '\0';
    }
    if (length != nullptr) { *length = (label != nullptr) ? copy_n : static_cast<GLsizei>(s.size()); }
}
QIV_GL_API void glObjectPtrLabel(const void* ptr, GLsizei length, const GLchar* label) {
    const uintptr_t key = reinterpret_cast<uintptr_t>(ptr);
    auto& ctx = cur_ctx();
    if (label == nullptr) {
        ctx.ptr_labels.erase(key);
        return;
    }
    const size_t n = (length < 0) ? std::strlen(label) : static_cast<size_t>(length);
    ctx.ptr_labels[key] = std::string(label, std::min<size_t>(n, 255u));
}
QIV_GL_API void glGetObjectPtrLabel(const void* ptr, GLsizei bufSize, GLsizei* length, GLchar* label) {
    const uintptr_t key = reinterpret_cast<uintptr_t>(ptr);
    auto& ctx = cur_ctx();
    auto it = ctx.ptr_labels.find(key);
    const std::string& s = (it != ctx.ptr_labels.end()) ? it->second : std::string();
    const GLsizei copy_n = (bufSize > 0 && label != nullptr)
                               ? static_cast<GLsizei>(std::min<size_t>(s.size(), static_cast<size_t>(bufSize - 1)))
                               : 0;
    if (label != nullptr && bufSize > 0) {
        if (copy_n > 0) { std::memcpy(label, s.data(), static_cast<size_t>(copy_n)); }
        label[copy_n] = '\0';
    }
    if (length != nullptr) { *length = (label != nullptr) ? copy_n : static_cast<GLsizei>(s.size()); }
}
QIV_GL_API void glGetPointerv(GLenum pname, void** params) {
    if (params == nullptr) { return; }
    auto& ctx = cur_ctx();
    if (pname == GL_DEBUG_CALLBACK_FUNCTION) {
        *params = reinterpret_cast<void*>(ctx.debug_callback);
    } else if (pname == GL_DEBUG_CALLBACK_USER_PARAM) {
        *params = const_cast<void*>(ctx.debug_user_param);
    } else {
        *params = nullptr;
    }
}
QIV_GL_API void glDebugMessageControlKHR(GLenum s, GLenum t, GLenum sv, GLsizei c, const GLuint* ids, GLboolean en) {
    glDebugMessageControl(s, t, sv, c, ids, en);
}
QIV_GL_API void glDebugMessageInsertKHR(GLenum s, GLenum t, GLuint id, GLenum sv, GLsizei l, const GLchar* b) {
    glDebugMessageInsert(s, t, id, sv, l, b);
}
QIV_GL_API void glDebugMessageCallbackKHR(GLDEBUGPROC cb, const void* up) { glDebugMessageCallback(cb, up); }
QIV_GL_API GLuint glGetDebugMessageLogKHR(GLuint c, GLsizei bs, GLenum* s, GLenum* t, GLuint* i, GLenum* sv, GLsizei* l, GLchar* m) {
    return glGetDebugMessageLog(c, bs, s, t, i, sv, l, m);
}
QIV_GL_API void glPushDebugGroupKHR(GLenum s, GLuint id, GLsizei l, const GLchar* m) { glPushDebugGroup(s, id, l, m); }
QIV_GL_API void glPopDebugGroupKHR(void) { glPopDebugGroup(); }
QIV_GL_API void glObjectLabelKHR(GLenum id, GLuint n, GLsizei l, const GLchar* lb) { glObjectLabel(id, n, l, lb); }
QIV_GL_API void glGetObjectLabelKHR(GLenum id, GLuint n, GLsizei bs, GLsizei* l, GLchar* lb) { glGetObjectLabel(id, n, bs, l, lb); }
QIV_GL_API void glObjectPtrLabelKHR(const void* p, GLsizei l, const GLchar* lb) { glObjectPtrLabel(p, l, lb); }
QIV_GL_API void glGetObjectPtrLabelKHR(const void* p, GLsizei bs, GLsizei* l, GLchar* lb) { glGetObjectPtrLabel(p, bs, l, lb); }
QIV_GL_API void glGetPointervKHR(GLenum p, void** out) { glGetPointerv(p, out); }

} // extern "C"
