// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <Windows.h>
#include <qiv/gfx/compat/renderControl_qiv_types.h>

#include <cstddef>
#include <cstdint>

namespace qiv::gfx {

// Minimal Khronos EGL 1.5 + ANGLE D3D11 + OpenGL ES 3.0 ABI definitions for runtime
// LoadLibraryW loading (zero compile-time link dependency on local ANGLE DLLs).
using QivEglBoolean = unsigned int;
using QivEglInt = int32_t;
using QivEglEnum = unsigned int;
using QivEglAttrib = intptr_t;
using QivEglDisplay = void*;
using QivEglConfig = void*;
using QivEglContext = void*;
using QivEglSurface = void*;
using QivEglClientBuffer = void*;
using QivEglDeviceEXT = void*;

inline constexpr QivEglBoolean kEglFalse = 0u;
inline constexpr QivEglBoolean kEglTrue = 1u;
inline constexpr QivEglInt kEglNone = 0x3038;
inline constexpr QivEglInt kEglAlphaSize = 0x3021;
inline constexpr QivEglInt kEglBlueSize = 0x3022;
inline constexpr QivEglInt kEglGreenSize = 0x3023;
inline constexpr QivEglInt kEglRedSize = 0x3024;
inline constexpr QivEglInt kEglDepthSize = 0x3025;
inline constexpr QivEglInt kEglStencilSize = 0x3026;
inline constexpr QivEglInt kEglConfigId = 0x3028;
inline constexpr QivEglInt kEglSurfaceType = 0x3033;
inline constexpr QivEglInt kEglPbufferBit = 0x0001;
inline constexpr QivEglInt kEglWindowBit = 0x0004;
inline constexpr QivEglInt kEglRenderableType = 0x3040;
inline constexpr QivEglInt kEglOpenglEs2Bit = 0x0004;
inline constexpr QivEglInt kEglOpenglEs3Bit = 0x0040;
inline constexpr QivEglInt kEglContextClientVersion = 0x3098;
inline constexpr QivEglEnum kEglOpenglEsApi = 0x30A0u;

// EGL_EXT_platform_device + EGL_ANGLE_device_creation_d3d11 + EGL_ANGLE_d3d_texture_client_buffer
inline constexpr QivEglEnum kEglPlatformDeviceExt = 0x313Fu;
inline constexpr QivEglInt kEglD3D11DeviceAngle = 0x33A1;
inline constexpr QivEglEnum kEglD3DTextureAngle = 0x33A3u;

inline constexpr GLenum kGlRenderer = 0x1F01u;
inline constexpr GLenum kGlVersion = 0x1F02u;

struct AngleProcs {
    // EGL core + ANGLE extensions
    QivEglInt (*eglGetError)() = nullptr;
    void* (*eglGetProcAddress)(const char* procname) = nullptr;
    QivEglBoolean (*eglBindAPI)(QivEglEnum api) = nullptr;
    QivEglBoolean (*eglInitialize)(QivEglDisplay dpy, QivEglInt* major, QivEglInt* minor) = nullptr;
    QivEglBoolean (*eglTerminate)(QivEglDisplay dpy) = nullptr;
    QivEglBoolean (*eglChooseConfig)(QivEglDisplay dpy, const QivEglInt* attribs, QivEglConfig* configs, QivEglInt config_size, QivEglInt* num_config) = nullptr;
    QivEglBoolean (*eglGetConfigAttrib)(QivEglDisplay dpy, QivEglConfig config, QivEglInt attribute, QivEglInt* value) = nullptr;
    QivEglContext (*eglCreateContext)(QivEglDisplay dpy, QivEglConfig config, QivEglContext share_context, const QivEglInt* attribs) = nullptr;
    QivEglBoolean (*eglDestroyContext)(QivEglDisplay dpy, QivEglContext ctx) = nullptr;
    QivEglSurface (*eglCreatePbufferSurface)(QivEglDisplay dpy, QivEglConfig config, const QivEglInt* attribs) = nullptr;
    QivEglSurface (*eglCreatePbufferFromClientBuffer)(QivEglDisplay dpy, QivEglEnum buftype, QivEglClientBuffer buffer, QivEglConfig config, const QivEglInt* attribs) = nullptr;
    QivEglBoolean (*eglDestroySurface)(QivEglDisplay dpy, QivEglSurface surface) = nullptr;
    QivEglBoolean (*eglMakeCurrent)(QivEglDisplay dpy, QivEglSurface draw, QivEglSurface read, QivEglContext ctx) = nullptr;
    QivEglBoolean (*eglReleaseThread)() = nullptr;
    QivEglDeviceEXT (*eglCreateDeviceANGLE)(QivEglInt device_type, void* native_device, const QivEglAttrib* attribs) = nullptr;
    QivEglBoolean (*eglReleaseDeviceANGLE)(QivEglDeviceEXT device) = nullptr;
    QivEglDisplay (*eglGetPlatformDisplayEXT)(QivEglEnum platform, void* native_display, const QivEglInt* attribs) = nullptr;

    // GLES 3.0 functions wired to emugen gles2_qiv decoder
    const GLubyte* (*glGetString)(GLenum name) = nullptr;
    GLenum (*glGetError)() = nullptr;
    void (*glViewport)(GLint x, GLint y, GLsizei width, GLsizei height) = nullptr;
    void (*glClearColor)(GLfloat r, GLfloat g, GLfloat b, GLfloat a) = nullptr;
    void (*glClear)(GLbitfield mask) = nullptr;
    void (*glEnable)(GLenum cap) = nullptr;
    void (*glDisable)(GLenum cap) = nullptr;
    void (*glFlush)() = nullptr;
    void (*glFinish)() = nullptr;
    GLuint (*glCreateShader)(GLenum type) = nullptr;
    void (*glShaderSource)(GLuint shader, GLsizei count, const GLchar* const* string, const GLint* length) = nullptr;
    void (*glCompileShader)(GLuint shader) = nullptr;
    void (*glGetShaderiv)(GLuint shader, GLenum pname, GLint* params) = nullptr;
    void (*glGetShaderInfoLog)(GLuint shader, GLsizei bufSize, GLsizei* length, GLchar* infoLog) = nullptr;
    void (*glDeleteShader)(GLuint shader) = nullptr;
    GLuint (*glCreateProgram)() = nullptr;
    void (*glAttachShader)(GLuint program, GLuint shader) = nullptr;
    void (*glLinkProgram)(GLuint program) = nullptr;
    void (*glGetProgramiv)(GLuint program, GLenum pname, GLint* params) = nullptr;
    void (*glGetProgramInfoLog)(GLuint program, GLsizei bufSize, GLsizei* length, GLchar* infoLog) = nullptr;
    void (*glUseProgram)(GLuint program) = nullptr;
    void (*glDeleteProgram)(GLuint program) = nullptr;
    GLint (*glGetUniformLocation)(GLuint program, const GLchar* name) = nullptr;
    GLint (*glGetAttribLocation)(GLuint program, const GLchar* name) = nullptr;
    void (*glUniform1f)(GLint location, GLfloat v0) = nullptr;
    void (*glUniform1i)(GLint location, GLint v0) = nullptr;
    void (*glUniform2f)(GLint location, GLfloat v0, GLfloat v1) = nullptr;
    void (*glUniform3f)(GLint location, GLfloat v0, GLfloat v1, GLfloat v2) = nullptr;
    void (*glUniform4f)(GLint location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3) = nullptr;
    void (*glUniformMatrix4fv)(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value) = nullptr;
    void (*glGenBuffers)(GLsizei n, GLuint* buffers) = nullptr;
    void (*glDeleteBuffers)(GLsizei n, const GLuint* buffers) = nullptr;
    void (*glBindBuffer)(GLenum target, GLuint buffer) = nullptr;
    void (*glBufferData)(GLenum target, GLsizeiptr size, const GLvoid* data, GLenum usage) = nullptr;
    void (*glBufferSubData)(GLenum target, GLintptr offset, GLsizeiptr size, const GLvoid* data) = nullptr;
    void (*glGenVertexArrays)(GLsizei n, GLuint* arrays) = nullptr;
    void (*glDeleteVertexArrays)(GLsizei n, const GLuint* arrays) = nullptr;
    void (*glBindVertexArray)(GLuint array) = nullptr;
    void (*glEnableVertexAttribArray)(GLuint index) = nullptr;
    void (*glDisableVertexAttribArray)(GLuint index) = nullptr;
    void (*glVertexAttribPointer)(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void* pointer) = nullptr;
    void (*glDrawArrays)(GLenum mode, GLint first, GLsizei count) = nullptr;
    void (*glDrawElements)(GLenum mode, GLsizei count, GLenum type, const void* indices) = nullptr;

    [[nodiscard]] bool load(HMODULE egl_mod, HMODULE gles_mod) noexcept;
};

} // namespace qiv::gfx
