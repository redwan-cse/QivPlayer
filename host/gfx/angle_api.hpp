// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <Windows.h>
#include <qiv/gfx/compat/renderControl_qiv_types.h>

#include <cstddef>
#include <cstdint>

namespace qiv::gfx {

// Minimal Khronos EGL 1.5 + ANGLE D3D11 + OpenGL ES 3.0 ABI definitions for runtime
// LoadLibraryExW loading (zero compile-time link dependency on local ANGLE DLLs).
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
using QivEglImageKHR = void*;
using QivEglSyncKHR = void*;
using QivEglTimeKHR = uint64_t;
using QivEglSizeiANDROID = ptrdiff_t;
using QivEglSetBlobFuncANDROID = void (*)(
    const void* key,
    QivEglSizeiANDROID key_size,
    const void* value,
    QivEglSizeiANDROID value_size);
using QivEglGetBlobFuncANDROID = QivEglSizeiANDROID (*)(
    const void* key,
    QivEglSizeiANDROID key_size,
    void* value,
    QivEglSizeiANDROID value_size);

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
inline constexpr QivEglInt kEglSamples = 0x3031;
inline constexpr QivEglInt kEglSampleBuffers = 0x3032;
inline constexpr QivEglInt kEglSurfaceType = 0x3033;
inline constexpr QivEglInt kEglExtensions = 0x3055;
inline constexpr QivEglInt kEglPbufferBit = 0x0001;
inline constexpr QivEglInt kEglWindowBit = 0x0004;
inline constexpr QivEglInt kEglRenderableType = 0x3040;
inline constexpr QivEglInt kEglOpenglEs2Bit = 0x0004;
inline constexpr QivEglInt kEglOpenglEs3Bit = 0x0040;
inline constexpr QivEglInt kEglContextClientVersion = 0x3098;
inline constexpr QivEglInt kEglContextMajorVersion = 0x3098;
inline constexpr QivEglInt kEglContextMinorVersion = 0x30FB;
inline constexpr QivEglInt kEglDraw = 0x3059;
inline constexpr QivEglInt kEglRead = 0x305A;
inline constexpr QivEglEnum kEglOpenglEsApi = 0x30A0u;

// EGL_EXT_platform_device + EGL_ANGLE_device_creation_d3d11 +
// EGL_ANGLE_d3d_texture_client_buffer + EGL_ANGLE_image_d3d11_texture + EGL_KHR_fence_sync +
// EGL_ANGLE_platform_angle_vulkan + EGL_ANGLE_device_vulkan + EGL_ANGLE_vulkan_image
inline constexpr QivEglEnum kEglPlatformDeviceExt = 0x313Fu;
inline constexpr QivEglEnum kEglPlatformAngleAngle = 0x3202u;
inline constexpr QivEglInt kEglPlatformAngleTypeAngle = 0x3203;
inline constexpr QivEglInt kEglPlatformAngleDeviceTypeAngle = 0x3209;
inline constexpr QivEglInt kEglPlatformAngleDeviceTypeHardwareAngle = 0x320A;
inline constexpr QivEglInt kEglPlatformAngleTypeVulkanAngle = 0x3450;
inline constexpr QivEglInt kEglPlatformAngleVulkanDeviceUuidAngle = 0x34F0;
inline constexpr QivEglInt kEglFeatureOverridesEnabledAngle = 0x3466;
inline constexpr QivEglInt kEglDeviceExt = 0x322C;
inline constexpr QivEglInt kEglD3D11DeviceAngle = 0x33A1;
inline constexpr QivEglEnum kEglD3DTextureAngle = 0x33A3u;
inline constexpr QivEglEnum kEglD3D11TextureAngle = 0x3484u;
inline constexpr QivEglInt kEglVulkanInstanceAngle = 0x34A9;
inline constexpr QivEglInt kEglVulkanPhysicalDeviceAngle = 0x34AB;
inline constexpr QivEglInt kEglVulkanDeviceAngle = 0x34AC;
inline constexpr QivEglInt kEglVulkanDeviceExtensionsAngle = 0x34AD;
inline constexpr QivEglInt kEglVulkanQueueAngle = 0x34AF;
inline constexpr QivEglInt kEglVulkanQueueFamilyIndexAngle = 0x34D0;
inline constexpr QivEglInt kEglVulkanGetInstanceProcAddr = 0x34D1;
inline constexpr QivEglEnum kEglVulkanImageAngle = 0x34D3u;
inline constexpr QivEglInt kEglVulkanImageCreateInfoHiAngle = 0x34D4;
inline constexpr QivEglInt kEglVulkanImageCreateInfoLoAngle = 0x34D5;
inline constexpr QivEglEnum kEglGlTexture2DKhr = 0x30B1u;
inline constexpr QivEglInt kEglGlTextureLevelKhr = 0x30BC;
inline constexpr QivEglInt kEglImagePreservedKhr = 0x30D2;
inline constexpr QivEglEnum kEglSyncFenceKhr = 0x30F9u;
inline constexpr QivEglInt kEglSyncFlushCommandsBitKhr = 0x0001;
inline constexpr QivEglInt kEglTimeoutExpiredKhr = 0x30F5;
inline constexpr QivEglInt kEglConditionSatisfiedKhr = 0x30F6;

inline constexpr GLenum kGlLayoutGeneralExt = 0x958Du;
inline constexpr GLenum kGlLayoutColorAttachmentExt = 0x958Eu;
inline constexpr GLenum kGlLayoutShaderReadOnlyExt = 0x9591u;
inline constexpr GLenum kGlLayoutTransferSrcExt = 0x9592u;
inline constexpr GLenum kGlLayoutTransferDstExt = 0x9593u;

inline constexpr GLenum kGlRenderer = 0x1F01u;
inline constexpr GLenum kGlVersion = 0x1F02u;

struct AngleProcs {
    // EGL core + ANGLE / KHR extensions
    QivEglInt (*eglGetError)() = nullptr;
    const char* (*eglQueryString)(QivEglDisplay dpy, QivEglInt name) = nullptr;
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
    QivEglContext (*eglGetCurrentContext)() = nullptr;
    QivEglSurface (*eglGetCurrentSurface)(QivEglInt readdraw) = nullptr;
    QivEglBoolean (*eglReleaseThread)() = nullptr;
    QivEglDeviceEXT (*eglCreateDeviceANGLE)(QivEglInt device_type, void* native_device, const QivEglAttrib* attribs) = nullptr;
    QivEglBoolean (*eglReleaseDeviceANGLE)(QivEglDeviceEXT device) = nullptr;
    QivEglDisplay (*eglGetPlatformDisplayEXT)(QivEglEnum platform, void* native_display, const QivEglInt* attribs) = nullptr;
    QivEglDisplay (*eglGetPlatformDisplay)(QivEglEnum platform, void* native_display, const QivEglAttrib* attribs) = nullptr;
    QivEglBoolean (*eglQueryDisplayAttribEXT)(QivEglDisplay dpy, QivEglInt attribute, QivEglAttrib* value) = nullptr;
    QivEglBoolean (*eglQueryDeviceAttribEXT)(QivEglDeviceEXT device, QivEglInt attribute, QivEglAttrib* value) = nullptr;
    void (*eglLockVulkanQueueANGLE)(QivEglDisplay dpy) = nullptr;
    void (*eglUnlockVulkanQueueANGLE)(QivEglDisplay dpy) = nullptr;
    QivEglImageKHR (*eglCreateImageKHR)(QivEglDisplay dpy, QivEglContext ctx, QivEglEnum target, QivEglClientBuffer buffer, const QivEglInt* attribs) = nullptr;
    QivEglBoolean (*eglDestroyImageKHR)(QivEglDisplay dpy, QivEglImageKHR image) = nullptr;
    QivEglSyncKHR (*eglCreateSyncKHR)(QivEglDisplay dpy, QivEglEnum type, const QivEglInt* attribs) = nullptr;
    QivEglInt (*eglClientWaitSyncKHR)(QivEglDisplay dpy, QivEglSyncKHR sync, QivEglInt flags, QivEglTimeKHR timeout) = nullptr;
    QivEglBoolean (*eglDestroySyncKHR)(QivEglDisplay dpy, QivEglSyncKHR sync) = nullptr;
    void (*eglSetBlobCacheFuncsANDROID)(QivEglDisplay dpy, QivEglSetBlobFuncANDROID set, QivEglGetBlobFuncANDROID get) = nullptr;
    void (*glAcquireTexturesANGLE)(GLuint numTextures, const GLuint* textures, const GLenum* layouts) = nullptr;
    void (*glReleaseTexturesANGLE)(GLuint numTextures, const GLuint* textures, GLenum* layouts) = nullptr;
    void (*glMaxShaderCompilerThreadsKHR)(GLuint count) = nullptr;

    // GLES 3.0 + OES_EGL_image functions wired to emugen gles2_qiv decoder
    const GLubyte* (*glGetString)(GLenum name) = nullptr;
    const GLubyte* (*glGetStringi)(GLenum name, GLuint index) = nullptr;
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
    void (*glDetachShader)(GLuint program, GLuint shader) = nullptr;
    void (*glLinkProgram)(GLuint program) = nullptr;
    void (*glGetProgramiv)(GLuint program, GLenum pname, GLint* params) = nullptr;
    void (*glGetProgramInfoLog)(GLuint program, GLsizei bufSize, GLsizei* length, GLchar* infoLog) = nullptr;
    void (*glUseProgram)(GLuint program) = nullptr;
    void (*glDeleteProgram)(GLuint program) = nullptr;
    GLint (*glGetUniformLocation)(GLuint program, const GLchar* name) = nullptr;
    GLint (*glGetAttribLocation)(GLuint program, const GLchar* name) = nullptr;
    void (*glBindAttribLocation)(GLuint program, GLuint index, const GLchar* name) = nullptr;
    void (*glUniform1f)(GLint location, GLfloat v0) = nullptr;
    void (*glUniform1i)(GLint location, GLint v0) = nullptr;
    void (*glUniform2f)(GLint location, GLfloat v0, GLfloat v1) = nullptr;
    void (*glUniform3f)(GLint location, GLfloat v0, GLfloat v1, GLfloat v2) = nullptr;
    void (*glUniform4f)(GLint location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3) = nullptr;
    void (*glUniform1fv)(GLint location, GLsizei count, const GLfloat* value) = nullptr;
    void (*glUniform2fv)(GLint location, GLsizei count, const GLfloat* value) = nullptr;
    void (*glUniform3fv)(GLint location, GLsizei count, const GLfloat* value) = nullptr;
    void (*glUniform4fv)(GLint location, GLsizei count, const GLfloat* value) = nullptr;
    void (*glUniform1iv)(GLint location, GLsizei count, const GLint* value) = nullptr;
    void (*glUniform2iv)(GLint location, GLsizei count, const GLint* value) = nullptr;
    void (*glUniform3iv)(GLint location, GLsizei count, const GLint* value) = nullptr;
    void (*glUniform4iv)(GLint location, GLsizei count, const GLint* value) = nullptr;
    void (*glUniformMatrix2fv)(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value) = nullptr;
    void (*glUniformMatrix3fv)(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value) = nullptr;
    void (*glUniformMatrix4fv)(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value) = nullptr;
    GLuint (*glGetUniformBlockIndex)(GLuint program, const GLchar* uniformBlockName) = nullptr;
    void (*glUniformBlockBinding)(GLuint program, GLuint uniformBlockIndex, GLuint uniformBlockBinding) = nullptr;
    void (*glBindBufferBase)(GLenum target, GLuint index, GLuint buffer) = nullptr;
    void (*glBindBufferRange)(GLenum target, GLuint index, GLuint buffer, GLintptr offset, GLsizeiptr size) = nullptr;
    void (*glGenBuffers)(GLsizei n, GLuint* buffers) = nullptr;
    void (*glDeleteBuffers)(GLsizei n, const GLuint* buffers) = nullptr;
    void (*glBindBuffer)(GLenum target, GLuint buffer) = nullptr;
    void (*glBufferData)(GLenum target, GLsizeiptr size, const GLvoid* data, GLenum usage) = nullptr;
    void (*glBufferSubData)(GLenum target, GLintptr offset, GLsizeiptr size, const GLvoid* data) = nullptr;
    void (*glCopyBufferSubData)(GLenum readTarget, GLenum writeTarget, GLintptr readOffset, GLintptr writeOffset, GLsizeiptr size) = nullptr;
    void (*glGenVertexArrays)(GLsizei n, GLuint* arrays) = nullptr;
    void (*glDeleteVertexArrays)(GLsizei n, const GLuint* arrays) = nullptr;
    void (*glBindVertexArray)(GLuint array) = nullptr;
    void (*glEnableVertexAttribArray)(GLuint index) = nullptr;
    void (*glDisableVertexAttribArray)(GLuint index) = nullptr;
    void (*glVertexAttribPointer)(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void* pointer) = nullptr;
    void (*glVertexAttribIPointer)(GLuint index, GLint size, GLenum type, GLsizei stride, const void* pointer) = nullptr;
    void (*glVertexAttribDivisor)(GLuint index, GLuint divisor) = nullptr;
    void (*glVertexAttrib4f)(GLuint index, GLfloat x, GLfloat y, GLfloat z, GLfloat w) = nullptr;
    void (*glDrawArrays)(GLenum mode, GLint first, GLsizei count) = nullptr;
    void (*glDrawElements)(GLenum mode, GLsizei count, GLenum type, const void* indices) = nullptr;
    void (*glDrawArraysInstanced)(GLenum mode, GLint first, GLsizei count, GLsizei instancecount) = nullptr;
    void (*glDrawElementsInstanced)(GLenum mode, GLsizei count, GLenum type, const void* indices, GLsizei instancecount) = nullptr;
    void (*glDrawRangeElements)(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const void* indices) = nullptr;

    // Rasterizer, blend, depth, stencil, state queries
    void (*glScissor)(GLint x, GLint y, GLsizei width, GLsizei height) = nullptr;
    void (*glBlendFunc)(GLenum sfactor, GLenum dfactor) = nullptr;
    void (*glBlendFuncSeparate)(GLenum sfactorRGB, GLenum dfactorRGB, GLenum sfactorAlpha, GLenum dfactorAlpha) = nullptr;
    void (*glBlendEquation)(GLenum mode) = nullptr;
    void (*glBlendEquationSeparate)(GLenum modeRGB, GLenum modeAlpha) = nullptr;
    void (*glBlendColor)(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha) = nullptr;
    void (*glColorMask)(GLboolean red, GLboolean green, GLboolean blue, GLboolean alpha) = nullptr;
    void (*glDepthFunc)(GLenum func) = nullptr;
    void (*glDepthMask)(GLboolean flag) = nullptr;
    void (*glDepthRangef)(GLfloat n, GLfloat f) = nullptr;
    void (*glClearDepthf)(GLfloat d) = nullptr;
    void (*glClearStencil)(GLint s) = nullptr;
    void (*glStencilFunc)(GLenum func, GLint ref, GLuint mask) = nullptr;
    void (*glStencilFuncSeparate)(GLenum face, GLenum func, GLint ref, GLuint mask) = nullptr;
    void (*glStencilOp)(GLenum fail, GLenum zfail, GLenum zpass) = nullptr;
    void (*glStencilOpSeparate)(GLenum face, GLenum sfail, GLenum dpfail, GLenum dppass) = nullptr;
    void (*glStencilMask)(GLuint mask) = nullptr;
    void (*glStencilMaskSeparate)(GLenum face, GLuint mask) = nullptr;
    void (*glCullFace)(GLenum mode) = nullptr;
    void (*glFrontFace)(GLenum mode) = nullptr;
    void (*glLineWidth)(GLfloat width) = nullptr;
    void (*glPolygonOffset)(GLfloat factor, GLfloat units) = nullptr;
    void (*glPixelStorei)(GLenum pname, GLint param) = nullptr;
    void (*glHint)(GLenum target, GLenum mode) = nullptr;
    GLboolean (*glIsEnabled)(GLenum cap) = nullptr;
    void (*glGetIntegerv)(GLenum pname, GLint* data) = nullptr;
    void (*glGetFloatv)(GLenum pname, GLfloat* data) = nullptr;
    void (*glGetBooleanv)(GLenum pname, GLboolean* data) = nullptr;

    // Textures & Samplers
    void (*glGenTextures)(GLsizei n, GLuint* textures) = nullptr;
    void (*glDeleteTextures)(GLsizei n, const GLuint* textures) = nullptr;
    void (*glBindTexture)(GLenum target, GLuint texture) = nullptr;
    void (*glActiveTexture)(GLenum texture) = nullptr;
    void (*glTexImage2D)(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLint border, GLenum format, GLenum type, const GLvoid* pixels) = nullptr;
    void (*glTexSubImage2D)(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLenum type, const GLvoid* pixels) = nullptr;
    void (*glTexStorage2D)(GLenum target, GLsizei levels, GLenum internalformat, GLsizei width, GLsizei height) = nullptr;
    void (*glCompressedTexImage2D)(GLenum target, GLint level, GLenum internalformat, GLsizei width, GLsizei height, GLint border, GLsizei imageSize, const GLvoid* data) = nullptr;
    void (*glCompressedTexSubImage2D)(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLsizei imageSize, const GLvoid* data) = nullptr;
    void (*glCopyTexImage2D)(GLenum target, GLint level, GLenum internalformat, GLint x, GLint y, GLsizei width, GLsizei height, GLint border) = nullptr;
    void (*glCopyTexSubImage2D)(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint x, GLint y, GLsizei width, GLsizei height) = nullptr;
    void (*glTexParameteri)(GLenum target, GLenum pname, GLint param) = nullptr;
    void (*glTexParameterf)(GLenum target, GLenum pname, GLfloat param) = nullptr;
    void (*glGenerateMipmap)(GLenum target) = nullptr;
    void (*glGenSamplers)(GLsizei count, GLuint* samplers) = nullptr;
    void (*glDeleteSamplers)(GLsizei count, const GLuint* samplers) = nullptr;
    void (*glBindSampler)(GLuint unit, GLuint sampler) = nullptr;
    void (*glSamplerParameteri)(GLuint sampler, GLenum pname, GLint param) = nullptr;
    void (*glSamplerParameterf)(GLuint sampler, GLenum pname, GLfloat param) = nullptr;

    // Framebuffers, Renderbuffers, ReadPixels, OES_EGL_image
    void (*glGenFramebuffers)(GLsizei n, GLuint* framebuffers) = nullptr;
    void (*glDeleteFramebuffers)(GLsizei n, const GLuint* framebuffers) = nullptr;
    void (*glBindFramebuffer)(GLenum target, GLuint framebuffer) = nullptr;
    void (*glFramebufferTexture2D)(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level) = nullptr;
    void (*glFramebufferRenderbuffer)(GLenum target, GLenum attachment, GLenum renderbuffertarget, GLuint renderbuffer) = nullptr;
    GLenum (*glCheckFramebufferStatus)(GLenum target) = nullptr;
    void (*glBlitFramebuffer)(GLint srcX0, GLint srcY0, GLint srcX1, GLint srcY1, GLint dstX0, GLint dstY0, GLint dstX1, GLint dstY1, GLbitfield mask, GLenum filter) = nullptr;
    void (*glReadBuffer)(GLenum src) = nullptr;
    void (*glDrawBuffers)(GLsizei n, const GLenum* bufs) = nullptr;
    void (*glInvalidateFramebuffer)(GLenum target, GLsizei numAttachments, const GLenum* attachments) = nullptr;
    void (*glGenRenderbuffers)(GLsizei n, GLuint* renderbuffers) = nullptr;
    void (*glDeleteRenderbuffers)(GLsizei n, const GLuint* renderbuffers) = nullptr;
    void (*glBindRenderbuffer)(GLenum target, GLuint renderbuffer) = nullptr;
    void (*glRenderbufferStorage)(GLenum target, GLenum internalformat, GLsizei width, GLsizei height) = nullptr;
    void (*glRenderbufferStorageMultisample)(GLenum target, GLsizei samples, GLenum internalformat, GLsizei width, GLsizei height) = nullptr;
    void (*glReadPixels)(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, GLvoid* pixels) = nullptr;
    void (*glEGLImageTargetTexture2DOES)(GLenum target, QivEglImageKHR image) = nullptr;
    void (*glEGLImageTargetRenderbufferStorageOES)(GLenum target, QivEglImageKHR image) = nullptr;

    // Extended GLES 3.0 clear, unsigned/non-square uniforms, 3D/array textures, & introspection
    void (*glClearBufferfv)(GLenum buffer, GLint drawbuffer, const GLfloat* value) = nullptr;
    void (*glClearBufferiv)(GLenum buffer, GLint drawbuffer, const GLint* value) = nullptr;
    void (*glClearBufferuiv)(GLenum buffer, GLint drawbuffer, const GLuint* value) = nullptr;
    void (*glClearBufferfi)(GLenum buffer, GLint drawbuffer, GLfloat depth, GLint stencil) = nullptr;
    void (*glUniform1ui)(GLint location, GLuint v0) = nullptr;
    void (*glUniform2ui)(GLint location, GLuint v0, GLuint v1) = nullptr;
    void (*glUniform3ui)(GLint location, GLuint v0, GLuint v1, GLuint v2) = nullptr;
    void (*glUniform4ui)(GLint location, GLuint v0, GLuint v1, GLuint v2, GLuint v3) = nullptr;
    void (*glUniform1uiv)(GLint location, GLsizei count, const GLuint* value) = nullptr;
    void (*glUniform2uiv)(GLint location, GLsizei count, const GLuint* value) = nullptr;
    void (*glUniform3uiv)(GLint location, GLsizei count, const GLuint* value) = nullptr;
    void (*glUniform4uiv)(GLint location, GLsizei count, const GLuint* value) = nullptr;
    void (*glUniformMatrix2x3fv)(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value) = nullptr;
    void (*glUniformMatrix3x2fv)(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value) = nullptr;
    void (*glUniformMatrix2x4fv)(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value) = nullptr;
    void (*glUniformMatrix4x2fv)(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value) = nullptr;
    void (*glUniformMatrix3x4fv)(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value) = nullptr;
    void (*glUniformMatrix4x3fv)(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value) = nullptr;
    void (*glTexStorage3D)(GLenum target, GLsizei levels, GLenum internalformat, GLsizei width, GLsizei height, GLsizei depth) = nullptr;
    void (*glTexImage3D)(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLsizei depth, GLint border, GLenum format, GLenum type, const GLvoid* pixels) = nullptr;
    void (*glTexSubImage3D)(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLenum type, const GLvoid* pixels) = nullptr;
    void (*glCompressedTexImage3D)(GLenum target, GLint level, GLenum internalformat, GLsizei width, GLsizei height, GLsizei depth, GLint border, GLsizei imageSize, const GLvoid* data) = nullptr;
    void (*glCompressedTexSubImage3D)(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLsizei imageSize, const GLvoid* data) = nullptr;
    void (*glCopyTexSubImage3D)(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLint x, GLint y, GLsizei width, GLsizei height) = nullptr;
    void (*glFramebufferTextureLayer)(GLenum target, GLenum attachment, GLuint texture, GLint level, GLint layer) = nullptr;
    void (*glSampleCoverage)(GLfloat value, GLboolean invert) = nullptr;
    void (*glValidateProgram)(GLuint program) = nullptr;
    GLint (*glGetFragDataLocation)(GLuint program, const GLchar* name) = nullptr;
    void (*glGetIntegeri_v)(GLenum target, GLuint index, GLint* data) = nullptr;
    void (*glGetInteger64v)(GLenum pname, GLint64* data) = nullptr;
    void (*glGetInteger64i_v)(GLenum target, GLuint index, GLint64* data) = nullptr;
    void (*glGetActiveAttrib)(GLuint program, GLuint index, GLsizei bufSize, GLsizei* length, GLint* size, GLenum* type, GLchar* name) = nullptr;
    void (*glGetActiveUniform)(GLuint program, GLuint index, GLsizei bufSize, GLsizei* length, GLint* size, GLenum* type, GLchar* name) = nullptr;
    void (*glGetActiveUniformBlockName)(GLuint program, GLuint uniformBlockIndex, GLsizei bufSize, GLsizei* length, GLchar* uniformBlockName) = nullptr;
    void (*glGetActiveUniformBlockiv)(GLuint program, GLuint uniformBlockIndex, GLenum pname, GLint* params) = nullptr;
    void (*glGetActiveUniformsiv)(GLuint program, GLsizei uniformCount, const GLuint* uniformIndices, GLenum pname, GLint* params) = nullptr;
    void (*glGetTexParameteriv)(GLenum target, GLenum pname, GLint* params) = nullptr;
    void (*glGetTexParameterfv)(GLenum target, GLenum pname, GLfloat* params) = nullptr;
    void (*glGetSamplerParameteriv)(GLuint sampler, GLenum pname, GLint* params) = nullptr;
    void (*glGetSamplerParameterfv)(GLuint sampler, GLenum pname, GLfloat* params) = nullptr;
    void (*glGetUniformfv)(GLuint program, GLint location, GLfloat* params) = nullptr;
    void (*glGetUniformiv)(GLuint program, GLint location, GLint* params) = nullptr;
    void (*glGetUniformuiv)(GLuint program, GLint location, GLuint* params) = nullptr;
    void (*glVertexAttribI4i)(GLuint index, GLint x, GLint y, GLint z, GLint w) = nullptr;
    void (*glVertexAttribI4ui)(GLuint index, GLuint x, GLuint y, GLuint z, GLuint w) = nullptr;
    void* (*glMapBufferRange)(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access) = nullptr;
    GLboolean (*glUnmapBuffer)(GLenum target) = nullptr;
    void (*glGetInternalformativ)(GLenum target, GLenum internalformat, GLenum pname, GLsizei bufSize, GLint* params) = nullptr;
    void (*glTexParameteriv)(GLenum target, GLenum pname, const GLint* params) = nullptr;
    void (*glTexParameterfv)(GLenum target, GLenum pname, const GLfloat* params) = nullptr;
    void (*glSamplerParameteriv)(GLuint sampler, GLenum pname, const GLint* params) = nullptr;
    void (*glSamplerParameterfv)(GLuint sampler, GLenum pname, const GLfloat* params) = nullptr;

    // Optional OpenGL ES 3.1 / 3.2 functions (non-null on ANGLE Vulkan ES 3.2; null-guarded on ES 3.0)
    void (*glDispatchCompute)(GLuint num_groups_x, GLuint num_groups_y, GLuint num_groups_z) = nullptr;
    void (*glDispatchComputeIndirect)(GLintptr indirect) = nullptr;
    void (*glMemoryBarrier)(GLbitfield barriers) = nullptr;
    void (*glMemoryBarrierByRegion)(GLbitfield barriers) = nullptr;
    void (*glDrawArraysIndirect)(GLenum mode, const void* indirect) = nullptr;
    void (*glDrawElementsIndirect)(GLenum mode, GLenum type, const void* indirect) = nullptr;
    void (*glBindVertexBuffer)(GLuint bindingindex, GLuint buffer, GLintptr offset, GLsizei stride) = nullptr;
    void (*glVertexAttribFormat)(GLuint attribindex, GLint size, GLenum type, GLboolean normalized, GLuint relativeoffset) = nullptr;
    void (*glVertexAttribIFormat)(GLuint attribindex, GLint size, GLenum type, GLuint relativeoffset) = nullptr;
    void (*glVertexAttribBinding)(GLuint attribindex, GLuint bindingindex) = nullptr;
    void (*glVertexBindingDivisor)(GLuint bindingindex, GLuint divisor) = nullptr;
    void (*glTexStorage2DMultisample)(GLenum target, GLsizei samples, GLenum internalformat, GLsizei width, GLsizei height, GLboolean fixedsamplelocations) = nullptr;
    void (*glGetMultisamplefv)(GLenum pname, GLuint index, GLfloat* val) = nullptr;
    void (*glSampleMaski)(GLuint maskNumber, GLbitfield mask) = nullptr;
    void (*glFramebufferParameteri)(GLenum target, GLenum pname, GLint param) = nullptr;
    void (*glGetFramebufferParameteriv)(GLenum target, GLenum pname, GLint* params) = nullptr;
    void (*glBindImageTexture)(GLuint unit, GLuint texture, GLint level, GLboolean layered, GLint layer, GLenum access, GLenum format) = nullptr;
    void (*glGetTexLevelParameteriv)(GLenum target, GLint level, GLenum pname, GLint* params) = nullptr;
    void (*glGetTexLevelParameterfv)(GLenum target, GLint level, GLenum pname, GLfloat* params) = nullptr;
    void (*glGetProgramInterfaceiv)(GLuint program, GLenum programInterface, GLenum pname, GLint* params) = nullptr;
    GLuint (*glGetProgramResourceIndex)(GLuint program, GLenum programInterface, const GLchar* name) = nullptr;
    void (*glGetProgramResourceName)(GLuint program, GLenum programInterface, GLuint index, GLsizei bufSize, GLsizei* length, GLchar* name) = nullptr;
    void (*glGetProgramResourceiv)(GLuint program, GLenum programInterface, GLuint index, GLsizei propCount, const GLenum* props, GLsizei bufSize, GLsizei* length, GLint* params) = nullptr;
    GLint (*glGetProgramResourceLocation)(GLuint program, GLenum programInterface, const GLchar* name) = nullptr;
    void (*glProgramParameteri)(GLuint program, GLenum pname, GLint value) = nullptr;
    GLuint (*glCreateShaderProgramv)(GLenum type, GLsizei count, const GLchar* const* strings) = nullptr;
    void (*glGenProgramPipelines)(GLsizei n, GLuint* pipelines) = nullptr;
    void (*glDeleteProgramPipelines)(GLsizei n, const GLuint* pipelines) = nullptr;
    void (*glBindProgramPipeline)(GLuint pipeline) = nullptr;
    void (*glUseProgramStages)(GLuint pipeline, GLbitfield stages, GLuint program) = nullptr;
    void (*glActiveShaderProgram)(GLuint pipeline, GLuint program) = nullptr;
    void (*glValidateProgramPipeline)(GLuint pipeline) = nullptr;
    void (*glGetProgramPipelineiv)(GLuint pipeline, GLenum pname, GLint* params) = nullptr;
    void (*glGetProgramPipelineInfoLog)(GLuint pipeline, GLsizei bufSize, GLsizei* length, GLchar* infoLog) = nullptr;
    void (*glProgramUniform1iv)(GLuint program, GLint location, GLsizei count, const GLint* value) = nullptr;
    void (*glProgramUniform2iv)(GLuint program, GLint location, GLsizei count, const GLint* value) = nullptr;
    void (*glProgramUniform3iv)(GLuint program, GLint location, GLsizei count, const GLint* value) = nullptr;
    void (*glProgramUniform4iv)(GLuint program, GLint location, GLsizei count, const GLint* value) = nullptr;
    void (*glProgramUniform1uiv)(GLuint program, GLint location, GLsizei count, const GLuint* value) = nullptr;
    void (*glProgramUniform2uiv)(GLuint program, GLint location, GLsizei count, const GLuint* value) = nullptr;
    void (*glProgramUniform3uiv)(GLuint program, GLint location, GLsizei count, const GLuint* value) = nullptr;
    void (*glProgramUniform4uiv)(GLuint program, GLint location, GLsizei count, const GLuint* value) = nullptr;
    void (*glProgramUniform1fv)(GLuint program, GLint location, GLsizei count, const GLfloat* value) = nullptr;
    void (*glProgramUniform2fv)(GLuint program, GLint location, GLsizei count, const GLfloat* value) = nullptr;
    void (*glProgramUniform3fv)(GLuint program, GLint location, GLsizei count, const GLfloat* value) = nullptr;
    void (*glProgramUniform4fv)(GLuint program, GLint location, GLsizei count, const GLfloat* value) = nullptr;
    void (*glProgramUniformMatrix2fv)(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLfloat* value) = nullptr;
    void (*glProgramUniformMatrix3fv)(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLfloat* value) = nullptr;
    void (*glProgramUniformMatrix4fv)(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLfloat* value) = nullptr;
    void (*glProgramUniformMatrix2x3fv)(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLfloat* value) = nullptr;
    void (*glProgramUniformMatrix3x2fv)(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLfloat* value) = nullptr;
    void (*glProgramUniformMatrix2x4fv)(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLfloat* value) = nullptr;
    void (*glProgramUniformMatrix4x2fv)(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLfloat* value) = nullptr;
    void (*glProgramUniformMatrix3x4fv)(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLfloat* value) = nullptr;
    void (*glProgramUniformMatrix4x3fv)(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLfloat* value) = nullptr;
    void (*glGetBooleani_v)(GLenum target, GLuint index, GLboolean* data) = nullptr;
    void (*glCopyImageSubData)(GLuint srcName, GLenum srcTarget, GLint srcLevel, GLint srcX, GLint srcY, GLint srcZ, GLuint dstName, GLenum dstTarget, GLint dstLevel, GLint dstX, GLint dstY, GLint dstZ, GLsizei srcWidth, GLsizei srcHeight, GLsizei srcDepth) = nullptr;
    void (*glDrawElementsBaseVertex)(GLenum mode, GLsizei count, GLenum type, const void* indices, GLint basevertex) = nullptr;
    void (*glDrawRangeElementsBaseVertex)(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const void* indices, GLint basevertex) = nullptr;
    void (*glDrawElementsInstancedBaseVertex)(GLenum mode, GLsizei count, GLenum type, const void* indices, GLsizei instancecount, GLint basevertex) = nullptr;
    void (*glBlendBarrier)() = nullptr;
    void (*glEnablei)(GLenum target, GLuint index) = nullptr;
    void (*glDisablei)(GLenum target, GLuint index) = nullptr;
    GLboolean (*glIsEnabledi)(GLenum target, GLuint index) = nullptr;
    void (*glBlendEquationi)(GLuint buf, GLenum mode) = nullptr;
    void (*glBlendEquationSeparatei)(GLuint buf, GLenum modeRGB, GLenum modeAlpha) = nullptr;
    void (*glBlendFunci)(GLuint buf, GLenum src, GLenum dst) = nullptr;
    void (*glBlendFuncSeparatei)(GLuint buf, GLenum srcRGB, GLenum dstRGB, GLenum srcAlpha, GLenum dstAlpha) = nullptr;
    void (*glColorMaski)(GLuint index, GLboolean r, GLboolean g, GLboolean b, GLboolean a) = nullptr;
    void (*glFramebufferTexture)(GLenum target, GLenum attachment, GLuint texture, GLint level) = nullptr;
    void (*glPatchParameteri)(GLenum pname, GLint value) = nullptr;
    void (*glPrimitiveBoundingBox)(GLfloat minX, GLfloat minY, GLfloat minZ, GLfloat minW, GLfloat maxX, GLfloat maxY, GLfloat maxZ, GLfloat maxW) = nullptr;
    void (*glMinSampleShading)(GLfloat value) = nullptr;
    void (*glTexBuffer)(GLenum target, GLenum internalformat, GLuint buffer) = nullptr;
    void (*glTexBufferRange)(GLenum target, GLenum internalformat, GLuint buffer, GLintptr offset, GLsizeiptr size) = nullptr;
    void (*glTexStorage3DMultisample)(GLenum target, GLsizei samples, GLenum internalformat, GLsizei width, GLsizei height, GLsizei depth, GLboolean fixedsamplelocations) = nullptr;
    void (*glTexParameterIiv)(GLenum target, GLenum pname, const GLint* params) = nullptr;
    void (*glTexParameterIuiv)(GLenum target, GLenum pname, const GLuint* params) = nullptr;
    void (*glGetTexParameterIiv)(GLenum target, GLenum pname, GLint* params) = nullptr;
    void (*glGetTexParameterIuiv)(GLenum target, GLenum pname, GLuint* params) = nullptr;
    void (*glSamplerParameterIiv)(GLuint sampler, GLenum pname, const GLint* params) = nullptr;
    void (*glSamplerParameterIuiv)(GLuint sampler, GLenum pname, const GLuint* params) = nullptr;
    void (*glGetSamplerParameterIiv)(GLuint sampler, GLenum pname, GLint* params) = nullptr;
    void (*glGetSamplerParameterIuiv)(GLuint sampler, GLenum pname, GLuint* params) = nullptr;
    GLenum (*glGetGraphicsResetStatus)() = nullptr;

    [[nodiscard]] bool load(HMODULE egl_mod, HMODULE gles_mod) noexcept;
};

} // namespace qiv::gfx
