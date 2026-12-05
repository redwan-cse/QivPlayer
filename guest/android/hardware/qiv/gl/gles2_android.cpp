// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Android vendor libGLESv2_qiv.so: OpenGL ES 3.0 + OES_EGL_image client library
// backed by emugen gles2_qiv encoder + GLClientState over /dev/qiv_asg.

#include "gl_client_state.hpp"
#include "qiv_asg_client.hpp"

#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#define QIV_GL_API __attribute__((visibility("default")))

namespace {

thread_local qiv::gfx::GLClientState g_state;
thread_local std::string g_str_cache;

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
QIV_GL_API void glDeleteShader(GLuint s) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glDeleteShader(e, s); } }
QIV_GL_API GLuint glCreateProgram(void) { auto* e = qiv_asg_get_gl2_encoder(); return e ? e->glCreateProgram(e) : 0u; }
QIV_GL_API void glAttachShader(GLuint p, GLuint s) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glAttachShader(e, p, s); } }
QIV_GL_API void glDetachShader(GLuint p, GLuint s) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glDetachShader(e, p, s); } }
QIV_GL_API void glLinkProgram(GLuint p) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glLinkProgram(e, p); } }
QIV_GL_API void glGetProgramiv(GLuint p, GLenum n, GLint* out) { if (auto* e = qiv_asg_get_gl2_encoder(); e && out) { e->glGetProgramiv(e, p, n, out); } }
QIV_GL_API void glGetProgramInfoLog(GLuint p, GLsizei n, GLsizei* l, GLchar* buf) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n >= 0) { e->glGetProgramInfoLog(e, p, buf ? n : 0, l, buf); } }
QIV_GL_API void glUseProgram(GLuint p) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUseProgram(e, p); } }
QIV_GL_API void glDeleteProgram(GLuint p) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glDeleteProgram(e, p); } }
QIV_GL_API GLint glGetUniformLocation(GLuint p, const GLchar* n) { auto* e = qiv_asg_get_gl2_encoder(); return (e && n) ? e->glGetUniformLocation(e, p, n) : -1; }
QIV_GL_API GLint glGetAttribLocation(GLuint p, const GLchar* n) { auto* e = qiv_asg_get_gl2_encoder(); return (e && n) ? e->glGetAttribLocation(e, p, n) : -1; }
QIV_GL_API void glBindAttribLocation(GLuint p, GLuint i, const GLchar* n) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n) { e->glBindAttribLocation(e, p, i, n); } }
QIV_GL_API void glUniform1f(GLint l, GLfloat v0) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUniform1f(e, l, v0); } }
QIV_GL_API void glUniform1i(GLint l, GLint v0) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUniform1i(e, l, v0); } }
QIV_GL_API void glUniform2f(GLint l, GLfloat v0, GLfloat v1) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUniform2f(e, l, v0, v1); } }
QIV_GL_API void glUniform3f(GLint l, GLfloat v0, GLfloat v1, GLfloat v2) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUniform3f(e, l, v0, v1, v2); } }
QIV_GL_API void glUniform4f(GLint l, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glUniform4f(e, l, v0, v1, v2, v3); } }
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
QIV_GL_API void glDeleteBuffers(GLsizei n, const GLuint* b) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && b) { e->glDeleteBuffers(e, n, b); } }
QIV_GL_API void glBindBuffer(GLenum t, GLuint b) {
    g_state.bind_buffer(t, b);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBindBuffer(e, t, b); }
}
QIV_GL_API void glBufferData(GLenum t, GLsizeiptr s, const void* d, GLenum u) { if (auto* e = qiv_asg_get_gl2_encoder(); e && s >= 0) { e->glBufferData(e, t, s, d, u); } }
QIV_GL_API void glBufferSubData(GLenum t, GLintptr o, GLsizeiptr s, const void* d) { if (auto* e = qiv_asg_get_gl2_encoder(); e && o >= 0 && s >= 0) { e->glBufferSubData(e, t, o, s, d); } }
QIV_GL_API void glCopyBufferSubData(GLenum rt, GLenum wt, GLintptr ro, GLintptr wo, GLsizeiptr s) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glCopyBufferSubData(e, rt, wt, ro, wo, s); } }
QIV_GL_API void glGenVertexArrays(GLsizei n, GLuint* a) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && a) { e->glGenVertexArrays(e, n, a); } }
QIV_GL_API void glDeleteVertexArrays(GLsizei n, const GLuint* a) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && a) { e->glDeleteVertexArrays(e, n, a); } }
QIV_GL_API void glBindVertexArray(GLuint a) {
    g_state.bind_vertex_array(a);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBindVertexArray(e, a); }
}
QIV_GL_API void glEnableVertexAttribArray(GLuint i) {
    g_state.enable_vertex_attrib_array(i, true);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glEnableVertexAttribArray(e, i); }
}
QIV_GL_API void glDisableVertexAttribArray(GLuint i) {
    g_state.enable_vertex_attrib_array(i, false);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glDisableVertexAttribArray(e, i); }
}
QIV_GL_API void glVertexAttribPointer(GLuint i, GLint s, GLenum t, GLboolean n, GLsizei st, const void* p) {
    g_state.vertex_attrib_pointer(i, s, t, n, st, p);
    if (auto* e = qiv_asg_get_gl2_encoder(); e && g_state.bound_array_buffer() != 0u) {
        e->glVertexAttribPointerOffset(e, i, s, t, n, st, static_cast<GLuint>(reinterpret_cast<uintptr_t>(p)));
    }
}
QIV_GL_API void glVertexAttribIPointer(GLuint i, GLint s, GLenum t, GLsizei st, const void* p) {
    if (auto* e = qiv_asg_get_gl2_encoder()) {
        e->glVertexAttribIPointerOffset(e, i, s, t, st, static_cast<GLuint>(reinterpret_cast<uintptr_t>(p)));
    }
}
QIV_GL_API void glVertexAttribDivisor(GLuint i, GLuint d) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glVertexAttribDivisor(e, i, d); } }
QIV_GL_API void glVertexAttrib4f(GLuint i, GLfloat x, GLfloat y, GLfloat z, GLfloat w) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glVertexAttrib4f(e, i, x, y, z, w); } }
QIV_GL_API void glDrawArrays(GLenum mode, GLint first, GLsizei count) {
    auto* enc = qiv_asg_get_gl2_encoder();
    if (!enc) { return; }
    if (g_state.has_client_vertex_arrays() && count > 0) {
        GLuint tmp_vbos[qiv::gfx::GLClientState::kMaxVertexAttribs]{};
        const uint32_t saved_vbo = g_state.bound_array_buffer();
        for (uint32_t idx = 0; idx < qiv::gfx::GLClientState::kMaxVertexAttribs; ++idx) {
            std::vector<uint8_t> staged;
            if (!g_state.stage_client_array(idx, first, count, staged)) { continue; }
            enc->glGenBuffers(enc, 1, &tmp_vbos[idx]);
            enc->glBindBuffer(enc, GL_ARRAY_BUFFER, tmp_vbos[idx]);
            enc->glBufferData(enc, GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(staged.size()), staged.data(), GL_STREAM_DRAW);
            const auto& attr = g_state.vertex_attrib(idx);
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
    if (auto* e = qiv_asg_get_gl2_encoder()) {
        e->glDrawElementsOffset(e, m, c, t, static_cast<GLuint>(reinterpret_cast<uintptr_t>(idx)));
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
    g_state.pixel_storei(p, v);
    if (auto* e = qiv_asg_get_gl2_encoder()) { e->glPixelStorei(e, p, v); }
}
QIV_GL_API void glHint(GLenum t, GLenum m) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glHint(e, t, m); } }
QIV_GL_API GLboolean glIsEnabled(GLenum c) { auto* e = qiv_asg_get_gl2_encoder(); return e ? e->glIsEnabled(e, c) : GL_FALSE; }
QIV_GL_API void glGetIntegerv(GLenum p, GLint* d) { if (auto* e = qiv_asg_get_gl2_encoder(); e && d) { e->glGetIntegervBuf(e, p, query_pname_arity(p), d); } }
QIV_GL_API void glGetFloatv(GLenum p, GLfloat* d) { if (auto* e = qiv_asg_get_gl2_encoder(); e && d) { e->glGetFloatvBuf(e, p, query_pname_arity(p), d); } }
QIV_GL_API void glGetBooleanv(GLenum p, GLboolean* d) { if (auto* e = qiv_asg_get_gl2_encoder(); e && d) { e->glGetBooleanvBuf(e, p, query_pname_arity(p), d); } }
QIV_GL_API const GLubyte* glGetString(GLenum n) {
    auto* e = qiv_asg_get_gl2_encoder();
    if (!e) { return nullptr; }
    char buf[4096]{};
    (void)e->glGetStringBuf(e, n, static_cast<GLsizei>(sizeof(buf)), buf);
    g_str_cache.assign(buf);
    return reinterpret_cast<const GLubyte*>(g_str_cache.c_str());
}
QIV_GL_API const GLubyte* glGetStringi(GLenum n, GLuint i) {
    auto* e = qiv_asg_get_gl2_encoder();
    if (!e) { return nullptr; }
    char buf[512]{};
    (void)e->glGetStringiBuf(e, n, i, static_cast<GLsizei>(sizeof(buf)), buf);
    g_str_cache.assign(buf);
    return reinterpret_cast<const GLubyte*>(g_str_cache.c_str());
}

QIV_GL_API void glGenTextures(GLsizei n, GLuint* t) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && t) { e->glGenTextures(e, n, t); } }
QIV_GL_API void glDeleteTextures(GLsizei n, const GLuint* t) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && t) { e->glDeleteTextures(e, n, t); } }
QIV_GL_API void glBindTexture(GLenum t, GLuint tex) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBindTexture(e, t, tex); } }
QIV_GL_API void glActiveTexture(GLenum t) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glActiveTexture(e, t); } }
QIV_GL_API void glTexImage2D(GLenum t, GLint lv, GLint ifmt, GLsizei w, GLsizei h, GLint b, GLenum fmt, GLenum type, const void* px) {
    if (auto* e = qiv_asg_get_gl2_encoder()) {
        const uint32_t bytes = px ? g_state.compute_pixel_data_bytes(w, h, fmt, type, false) : 0u;
        e->glTexImage2DBuf(e, t, lv, ifmt, w, h, b, fmt, type, px, bytes);
    }
}
QIV_GL_API void glTexSubImage2D(GLenum t, GLint lv, GLint xo, GLint yo, GLsizei w, GLsizei h, GLenum fmt, GLenum type, const void* px) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && px) {
        const uint32_t bytes = g_state.compute_pixel_data_bytes(w, h, fmt, type, false);
        e->glTexSubImage2DBuf(e, t, lv, xo, yo, w, h, fmt, type, px, bytes);
    }
}
QIV_GL_API void glTexStorage2D(GLenum t, GLsizei lv, GLenum fmt, GLsizei w, GLsizei h) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glTexStorage2D(e, t, lv, fmt, w, h); } }
QIV_GL_API void glCompressedTexImage2D(GLenum t, GLint lv, GLenum fmt, GLsizei w, GLsizei h, GLint b, GLsizei sz, const void* d) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glCompressedTexImage2D(e, t, lv, fmt, w, h, b, sz, d); } }
QIV_GL_API void glCompressedTexSubImage2D(GLenum t, GLint lv, GLint xo, GLint yo, GLsizei w, GLsizei h, GLenum fmt, GLsizei sz, const void* d) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glCompressedTexSubImage2D(e, t, lv, xo, yo, w, h, fmt, sz, d); } }
QIV_GL_API void glCopyTexImage2D(GLenum t, GLint lv, GLenum fmt, GLint x, GLint y, GLsizei w, GLsizei h, GLint b) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glCopyTexImage2D(e, t, lv, fmt, x, y, w, h, b); } }
QIV_GL_API void glCopyTexSubImage2D(GLenum t, GLint lv, GLint xo, GLint yo, GLint x, GLint y, GLsizei w, GLsizei h) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glCopyTexSubImage2D(e, t, lv, xo, yo, x, y, w, h); } }
QIV_GL_API void glTexParameteri(GLenum t, GLenum p, GLint v) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glTexParameteri(e, t, p, v); } }
QIV_GL_API void glTexParameterf(GLenum t, GLenum p, GLfloat v) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glTexParameterf(e, t, p, v); } }
QIV_GL_API void glGenerateMipmap(GLenum t) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glGenerateMipmap(e, t); } }
QIV_GL_API void glGenSamplers(GLsizei c, GLuint* s) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && s) { e->glGenSamplers(e, c, s); } }
QIV_GL_API void glDeleteSamplers(GLsizei c, const GLuint* s) { if (auto* e = qiv_asg_get_gl2_encoder(); e && c > 0 && s) { e->glDeleteSamplers(e, c, s); } }
QIV_GL_API void glBindSampler(GLuint u, GLuint s) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBindSampler(e, u, s); } }
QIV_GL_API void glSamplerParameteri(GLuint s, GLenum p, GLint v) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glSamplerParameteri(e, s, p, v); } }
QIV_GL_API void glSamplerParameterf(GLuint s, GLenum p, GLfloat v) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glSamplerParameterf(e, s, p, v); } }

QIV_GL_API void glGenFramebuffers(GLsizei n, GLuint* f) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && f) { e->glGenFramebuffers(e, n, f); } }
QIV_GL_API void glDeleteFramebuffers(GLsizei n, const GLuint* f) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && f) { e->glDeleteFramebuffers(e, n, f); } }
QIV_GL_API void glBindFramebuffer(GLenum t, GLuint f) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBindFramebuffer(e, t, f); } }
QIV_GL_API void glFramebufferTexture2D(GLenum t, GLenum a, GLenum tt, GLuint tex, GLint lv) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glFramebufferTexture2D(e, t, a, tt, tex, lv); } }
QIV_GL_API void glFramebufferRenderbuffer(GLenum t, GLenum a, GLenum rt, GLuint rb) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glFramebufferRenderbuffer(e, t, a, rt, rb); } }
QIV_GL_API GLenum glCheckFramebufferStatus(GLenum t) { auto* e = qiv_asg_get_gl2_encoder(); return e ? e->glCheckFramebufferStatus(e, t) : 0u; }
QIV_GL_API void glBlitFramebuffer(GLint sx0, GLint sy0, GLint sx1, GLint sy1, GLint dx0, GLint dy0, GLint dx1, GLint dy1, GLbitfield m, GLenum f) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBlitFramebuffer(e, sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, m, f); } }
QIV_GL_API void glReadBuffer(GLenum s) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glReadBuffer(e, s); } }
QIV_GL_API void glDrawBuffers(GLsizei n, const GLenum* b) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && b) { e->glDrawBuffers(e, n, b); } }
QIV_GL_API void glInvalidateFramebuffer(GLenum t, GLsizei n, const GLenum* a) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && a) { e->glInvalidateFramebuffer(e, t, n, a); } }
QIV_GL_API void glGenRenderbuffers(GLsizei n, GLuint* r) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && r) { e->glGenRenderbuffers(e, n, r); } }
QIV_GL_API void glDeleteRenderbuffers(GLsizei n, const GLuint* r) { if (auto* e = qiv_asg_get_gl2_encoder(); e && n > 0 && r) { e->glDeleteRenderbuffers(e, n, r); } }
QIV_GL_API void glBindRenderbuffer(GLenum t, GLuint r) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glBindRenderbuffer(e, t, r); } }
QIV_GL_API void glRenderbufferStorage(GLenum t, GLenum fmt, GLsizei w, GLsizei h) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glRenderbufferStorage(e, t, fmt, w, h); } }
QIV_GL_API void glRenderbufferStorageMultisample(GLenum t, GLsizei s, GLenum fmt, GLsizei w, GLsizei h) { if (auto* e = qiv_asg_get_gl2_encoder()) { e->glRenderbufferStorageMultisample(e, t, s, fmt, w, h); } }
QIV_GL_API void glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, void* px) {
    if (auto* e = qiv_asg_get_gl2_encoder(); e && px) {
        const uint32_t bytes = g_state.compute_pixel_data_bytes(w, h, fmt, type, true);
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
