// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "GLES3/gl3.h"
#include "qiv_asg_client.hpp"

#include <cstdint>
#include <cstring>
#include <string>

#define QIV_GL_API __attribute__((visibility("default")))

extern "C" {

QIV_GL_API GLenum glGetError(void) {
    auto* enc = qiv_asg_get_gl2_encoder();
    return enc ? enc->glGetError(enc) : 0x0502u;
}

QIV_GL_API void glViewport(GLint x, GLint y, GLsizei width, GLsizei height) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glViewport(enc, x, y, width, height);
    }
}

QIV_GL_API void glClearColor(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glClearColor(enc, red, green, blue, alpha);
    }
}

QIV_GL_API void glClear(GLbitfield mask) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glClear(enc, mask);
    }
}

QIV_GL_API void glEnable(GLenum cap) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glEnable(enc, cap);
    }
}

QIV_GL_API void glDisable(GLenum cap) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glDisable(enc, cap);
    }
}

QIV_GL_API void glFlush(void) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glFlush(enc);
    }
}

QIV_GL_API void glFinish(void) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glFinish(enc);
    }
}

QIV_GL_API GLuint glCreateShader(GLenum type) {
    auto* enc = qiv_asg_get_gl2_encoder();
    return enc ? enc->glCreateShader(enc, type) : 0u;
}

QIV_GL_API void glShaderSource(
    GLuint shader,
    GLsizei count,
    const GLchar* const* string,
    const GLint* length) {
    auto* enc = qiv_asg_get_gl2_encoder();
    if (!enc || count <= 0 || string == nullptr) {
        return;
    }
    std::string combined;
    for (GLsizei i = 0; i < count; ++i) {
        if (string[i] == nullptr) {
            continue;
        }
        if (length != nullptr && length[i] >= 0) {
            combined.append(string[i], static_cast<size_t>(length[i]));
        } else {
            combined.append(string[i]);
        }
    }
    enc->glShaderString(enc, shader, combined.c_str(), static_cast<GLsizei>(combined.size()));
}

QIV_GL_API void glCompileShader(GLuint shader) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glCompileShader(enc, shader);
    }
}

QIV_GL_API void glGetShaderiv(GLuint shader, GLenum pname, GLint* params) {
    if (params == nullptr) {
        return;
    }
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glGetShaderiv(enc, shader, pname, params);
    }
}

QIV_GL_API void glGetShaderInfoLog(GLuint shader, GLsizei bufSize, GLsizei* length, GLchar* infoLog) {
    if (bufSize < 0) {
        return;
    }
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glGetShaderInfoLog(enc, shader, infoLog != nullptr ? bufSize : 0, length, infoLog);
    }
}

QIV_GL_API void glDeleteShader(GLuint shader) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glDeleteShader(enc, shader);
    }
}

QIV_GL_API GLuint glCreateProgram(void) {
    auto* enc = qiv_asg_get_gl2_encoder();
    return enc ? enc->glCreateProgram(enc) : 0u;
}

QIV_GL_API void glAttachShader(GLuint program, GLuint shader) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glAttachShader(enc, program, shader);
    }
}

QIV_GL_API void glLinkProgram(GLuint program) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glLinkProgram(enc, program);
    }
}

QIV_GL_API void glGetProgramiv(GLuint program, GLenum pname, GLint* params) {
    if (params == nullptr) {
        return;
    }
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glGetProgramiv(enc, program, pname, params);
    }
}

QIV_GL_API void glGetProgramInfoLog(GLuint program, GLsizei bufSize, GLsizei* length, GLchar* infoLog) {
    if (bufSize < 0) {
        return;
    }
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glGetProgramInfoLog(enc, program, infoLog != nullptr ? bufSize : 0, length, infoLog);
    }
}

QIV_GL_API void glUseProgram(GLuint program) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glUseProgram(enc, program);
    }
}

QIV_GL_API void glDeleteProgram(GLuint program) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glDeleteProgram(enc, program);
    }
}

QIV_GL_API GLint glGetUniformLocation(GLuint program, const GLchar* name) {
    auto* enc = qiv_asg_get_gl2_encoder();
    return (enc && name) ? enc->glGetUniformLocation(enc, program, name) : -1;
}

QIV_GL_API GLint glGetAttribLocation(GLuint program, const GLchar* name) {
    auto* enc = qiv_asg_get_gl2_encoder();
    return (enc && name) ? enc->glGetAttribLocation(enc, program, name) : -1;
}

QIV_GL_API void glUniform1f(GLint location, GLfloat v0) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glUniform1f(enc, location, v0);
    }
}

QIV_GL_API void glUniform1i(GLint location, GLint v0) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glUniform1i(enc, location, v0);
    }
}

QIV_GL_API void glUniform2f(GLint location, GLfloat v0, GLfloat v1) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glUniform2f(enc, location, v0, v1);
    }
}

QIV_GL_API void glUniform3f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glUniform3f(enc, location, v0, v1, v2);
    }
}

QIV_GL_API void glUniform4f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glUniform4f(enc, location, v0, v1, v2, v3);
    }
}

QIV_GL_API void glUniformMatrix4fv(
    GLint location,
    GLsizei count,
    GLboolean transpose,
    const GLfloat* value) {
    if (count <= 0 || value == nullptr) {
        return;
    }
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glUniformMatrix4fv(enc, location, count, transpose, value);
    }
}

QIV_GL_API void glGenBuffers(GLsizei n, GLuint* buffers) {
    if (n <= 0 || buffers == nullptr) {
        return;
    }
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glGenBuffers(enc, n, buffers);
    }
}

QIV_GL_API void glDeleteBuffers(GLsizei n, const GLuint* buffers) {
    if (n <= 0 || buffers == nullptr) {
        return;
    }
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glDeleteBuffers(enc, n, buffers);
    }
}

QIV_GL_API void glBindBuffer(GLenum target, GLuint buffer) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glBindBuffer(enc, target, buffer);
    }
}

QIV_GL_API void glBufferData(GLenum target, GLsizeiptr size, const GLvoid* data, GLenum usage) {
    if (size < 0) {
        return;
    }
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glBufferData(enc, target, size, data, usage);
    }
}

QIV_GL_API void glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const GLvoid* data) {
    if (offset < 0 || size < 0 || (size > 0 && data == nullptr)) {
        return;
    }
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glBufferSubData(enc, target, offset, size, data);
    }
}

QIV_GL_API void glGenVertexArrays(GLsizei n, GLuint* arrays) {
    if (n <= 0 || arrays == nullptr) {
        return;
    }
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glGenVertexArrays(enc, n, arrays);
    }
}

QIV_GL_API void glDeleteVertexArrays(GLsizei n, const GLuint* arrays) {
    if (n <= 0 || arrays == nullptr) {
        return;
    }
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glDeleteVertexArrays(enc, n, arrays);
    }
}

QIV_GL_API void glBindVertexArray(GLuint array) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glBindVertexArray(enc, array);
    }
}

QIV_GL_API void glEnableVertexAttribArray(GLuint index) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glEnableVertexAttribArray(enc, index);
    }
}

QIV_GL_API void glDisableVertexAttribArray(GLuint index) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glDisableVertexAttribArray(enc, index);
    }
}

QIV_GL_API void glVertexAttribPointer(
    GLuint index,
    GLint size,
    GLenum type,
    GLboolean normalized,
    GLsizei stride,
    const void* pointer) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glVertexAttribPointerOffset(
            enc, index, size, type, normalized, stride, static_cast<GLuint>(reinterpret_cast<uintptr_t>(pointer)));
    }
}

QIV_GL_API void glDrawArrays(GLenum mode, GLint first, GLsizei count) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glDrawArrays(enc, mode, first, count);
    }
}

QIV_GL_API void glDrawElements(GLenum mode, GLsizei count, GLenum type, const void* indices) {
    if (auto* enc = qiv_asg_get_gl2_encoder()) {
        enc->glDrawElementsOffset(
            enc, mode, count, type, static_cast<GLuint>(reinterpret_cast<uintptr_t>(indices)));
    }
}

} // extern "C"
