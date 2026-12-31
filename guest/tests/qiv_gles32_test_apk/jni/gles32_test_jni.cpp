// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Native OpenGL ES 3.1/3.2 + 2x/4x MSAA end-to-end verification suite (QivGles32TestApk).
// Loads libEGL.so, libGLESv3.so, and liblog.so strictly via dlopen/dlsym so the exact same
// binary compiles cleanly for both native x86_64 and Digitalis-translated arm64-v8a.

#define EGL_EGLEXT_PROTOTYPES 0
#define GL_GLEXT_PROTOTYPES 0

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl32.h>
#include <android/log.h>
#include <jni.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <vector>

namespace {

constexpr const char* kTag = "QivGles32Test";
#if defined(__aarch64__)
constexpr const char* kAbiName = "arm64-v8a";
#elif defined(__x86_64__)
constexpr const char* kAbiName = "x86_64";
#else
constexpr const char* kAbiName = "unknown";
#endif

using PfnLogPrint = int (*)(int, const char*, const char*, ...);

struct EglProcs {
    PFNEGLGETDISPLAYPROC getDisplay = nullptr;
    PFNEGLINITIALIZEPROC initialize = nullptr;
    PFNEGLTERMINATEPROC terminate = nullptr;
    PFNEGLCHOOSECONFIGPROC chooseConfig = nullptr;
    PFNEGLGETCONFIGATTRIBPROC getConfigAttrib = nullptr;
    PFNEGLCREATEPBUFFERSURFACEPROC createPbufferSurface = nullptr;
    PFNEGLDESTROYSURFACEPROC destroySurface = nullptr;
    PFNEGLCREATECONTEXTPROC createContext = nullptr;
    PFNEGLDESTROYCONTEXTPROC destroyContext = nullptr;
    PFNEGLMAKECURRENTPROC makeCurrent = nullptr;
    PFNEGLGETERRORPROC getError = nullptr;
    PFNEGLGETPROCADDRESSPROC getProcAddress = nullptr;
};

struct GlProcs {
    decltype(&glGetError) getError = nullptr;
    decltype(&glGetIntegerv) getIntegerv = nullptr;
    decltype(&glGetString) getString = nullptr;
    decltype(&glViewport) viewport = nullptr;
    decltype(&glClearColor) clearColor = nullptr;
    decltype(&glClear) clear = nullptr;
    decltype(&glFinish) finish = nullptr;
    decltype(&glReadPixels) readPixels = nullptr;

    decltype(&glCreateShader) createShader = nullptr;
    decltype(&glShaderSource) shaderSource = nullptr;
    decltype(&glCompileShader) compileShader = nullptr;
    decltype(&glGetShaderiv) getShaderiv = nullptr;
    decltype(&glGetShaderInfoLog) getShaderInfoLog = nullptr;
    decltype(&glDeleteShader) deleteShader = nullptr;
    decltype(&glCreateProgram) createProgram = nullptr;
    decltype(&glAttachShader) attachShader = nullptr;
    decltype(&glLinkProgram) linkProgram = nullptr;
    decltype(&glGetProgramiv) getProgramiv = nullptr;
    decltype(&glGetProgramInfoLog) getProgramInfoLog = nullptr;
    decltype(&glUseProgram) useProgram = nullptr;
    decltype(&glDeleteProgram) deleteProgram = nullptr;
    decltype(&glGetUniformLocation) getUniformLocation = nullptr;
    decltype(&glUniform1i) uniform1i = nullptr;
    decltype(&glUniform4f) uniform4f = nullptr;

    decltype(&glGenBuffers) genBuffers = nullptr;
    decltype(&glDeleteBuffers) deleteBuffers = nullptr;
    decltype(&glBindBuffer) bindBuffer = nullptr;
    decltype(&glBindBufferBase) bindBufferBase = nullptr;
    decltype(&glBufferData) bufferData = nullptr;
    decltype(&glMapBufferRange) mapBufferRange = nullptr;
    decltype(&glUnmapBuffer) unmapBuffer = nullptr;

    decltype(&glGenVertexArrays) genVertexArrays = nullptr;
    decltype(&glDeleteVertexArrays) deleteVertexArrays = nullptr;
    decltype(&glBindVertexArray) bindVertexArray = nullptr;
    decltype(&glEnableVertexAttribArray) enableVertexAttribArray = nullptr;
    decltype(&glVertexAttribPointer) vertexAttribPointer = nullptr;

    decltype(&glGenFramebuffers) genFramebuffers = nullptr;
    decltype(&glDeleteFramebuffers) deleteFramebuffers = nullptr;
    decltype(&glBindFramebuffer) bindFramebuffer = nullptr;
    decltype(&glFramebufferRenderbuffer) framebufferRenderbuffer = nullptr;
    decltype(&glFramebufferTexture2D) framebufferTexture2D = nullptr;
    decltype(&glCheckFramebufferStatus) checkFramebufferStatus = nullptr;
    decltype(&glBlitFramebuffer) blitFramebuffer = nullptr;

    decltype(&glGenRenderbuffers) genRenderbuffers = nullptr;
    decltype(&glDeleteRenderbuffers) deleteRenderbuffers = nullptr;
    decltype(&glBindRenderbuffer) bindRenderbuffer = nullptr;
    decltype(&glRenderbufferStorage) renderbufferStorage = nullptr;
    decltype(&glRenderbufferStorageMultisample) renderbufferStorageMultisample = nullptr;
    decltype(&glGetRenderbufferParameteriv) getRenderbufferParameteriv = nullptr;

    decltype(&glGenTextures) genTextures = nullptr;
    decltype(&glDeleteTextures) deleteTextures = nullptr;
    decltype(&glActiveTexture) activeTexture = nullptr;
    decltype(&glBindTexture) bindTexture = nullptr;
    decltype(&glTexStorage2D) texStorage2D = nullptr;
    decltype(&glTexSubImage2D) texSubImage2D = nullptr;

    decltype(&glDrawArrays) drawArrays = nullptr;
    // ES 3.1 / 3.2 entry points
    PFNGLDISPATCHCOMPUTEPROC dispatchCompute = nullptr;
    PFNGLMEMORYBARRIERPROC memoryBarrier = nullptr;
    PFNGLDRAWARRAYSINDIRECTPROC drawArraysIndirect = nullptr;
    PFNGLDRAWELEMENTSBASEVERTEXPROC drawElementsBaseVertex = nullptr;
    PFNGLCOPYIMAGESUBDATAPROC copyImageSubData = nullptr;
    PFNGLTEXBUFFERPROC texBuffer = nullptr;
};

template <typename Fn>
bool load_sym(void* lib, const char* name, Fn& out) {
    out = reinterpret_cast<Fn>(dlsym(lib, name));
    return out != nullptr;
}

template <typename Fn>
bool load_gl(void* gles_lib, PFNEGLGETPROCADDRESSPROC gpa, const char* name, Fn& out) {
    void* p = dlsym(gles_lib, name);
    if (p == nullptr && gpa != nullptr) {
        p = reinterpret_cast<void*>(gpa(name));
    }
    out = reinterpret_cast<Fn>(p);
    return out != nullptr;
}

GLuint compile_shader(const GlProcs& gl, GLenum type, const char* src, std::string& err) {
    GLuint sh = gl.createShader(type);
    if (sh == 0u) {
        err = "createShader_failed";
        return 0u;
    }
    gl.shaderSource(sh, 1, &src, nullptr);
    gl.compileShader(sh);
    GLint ok = GL_FALSE;
    gl.getShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (ok == GL_FALSE) {
        char log[512]{};
        GLsizei len = 0;
        gl.getShaderInfoLog(sh, sizeof(log) - 1, &len, log);
        err = std::string("shader_compile_fail:") + log;
        gl.deleteShader(sh);
        return 0u;
    }
    return sh;
}

GLuint link_program(const GlProcs& gl, const std::vector<GLuint>& shaders, std::string& err) {
    GLuint prog = gl.createProgram();
    if (prog == 0u) {
        err = "createProgram_failed";
        return 0u;
    }
    for (GLuint s : shaders) {
        gl.attachShader(prog, s);
    }
    gl.linkProgram(prog);
    GLint ok = GL_FALSE;
    gl.getProgramiv(prog, GL_LINK_STATUS, &ok);
    if (ok == GL_FALSE) {
        char log[512]{};
        GLsizei len = 0;
        gl.getProgramInfoLog(prog, sizeof(log) - 1, &len, log);
        err = std::string("program_link_fail:") + log;
        gl.deleteProgram(prog);
        return 0u;
    }
    return prog;
}

bool near_rgba(const uint8_t px[4], uint8_t r, uint8_t g, uint8_t b, uint8_t tol = 10u) {
    auto diff = [](uint8_t a, uint8_t c) -> uint8_t { return (a > c) ? (a - c) : (c - a); };
    return diff(px[0], r) <= tol && diff(px[1], g) <= tol && diff(px[2], b) <= tol;
}

std::string run_suite() {
    void* log_lib = dlopen("liblog.so", RTLD_NOW | RTLD_LOCAL);
    PfnLogPrint log_print =
        log_lib ? reinterpret_cast<PfnLogPrint>(dlsym(log_lib, "__android_log_print")) : nullptr;

    auto emit_info = [&](const std::string& msg) {
        if (log_print != nullptr) {
            log_print(ANDROID_LOG_INFO, kTag, "%s", msg.c_str());
        }
    };

    void* egl_lib = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
    void* gles_lib = dlopen("libGLESv3.so", RTLD_NOW | RTLD_LOCAL);
    if (gles_lib == nullptr) {
        gles_lib = dlopen("libGLESv2.so", RTLD_NOW | RTLD_LOCAL);
    }
    if (egl_lib == nullptr || gles_lib == nullptr) {
        if (egl_lib) dlclose(egl_lib);
        if (gles_lib) dlclose(gles_lib);
        if (log_lib) dlclose(log_lib);
        return std::string("QIV_GLES32_FAIL detail=dlopen_egl_gles_failed abi=") + kAbiName;
    }

    EglProcs egl{};
    const bool egl_ok =
        load_sym(egl_lib, "eglGetDisplay", egl.getDisplay) &&
        load_sym(egl_lib, "eglInitialize", egl.initialize) &&
        load_sym(egl_lib, "eglTerminate", egl.terminate) &&
        load_sym(egl_lib, "eglChooseConfig", egl.chooseConfig) &&
        load_sym(egl_lib, "eglGetConfigAttrib", egl.getConfigAttrib) &&
        load_sym(egl_lib, "eglCreatePbufferSurface", egl.createPbufferSurface) &&
        load_sym(egl_lib, "eglDestroySurface", egl.destroySurface) &&
        load_sym(egl_lib, "eglCreateContext", egl.createContext) &&
        load_sym(egl_lib, "eglDestroyContext", egl.destroyContext) &&
        load_sym(egl_lib, "eglMakeCurrent", egl.makeCurrent) &&
        load_sym(egl_lib, "eglGetError", egl.getError) &&
        load_sym(egl_lib, "eglGetProcAddress", egl.getProcAddress);

    GlProcs gl{};
    const bool gl_ok = egl_ok &&
        load_gl(gles_lib, egl.getProcAddress, "glGetError", gl.getError) &&
        load_gl(gles_lib, egl.getProcAddress, "glGetIntegerv", gl.getIntegerv) &&
        load_gl(gles_lib, egl.getProcAddress, "glGetString", gl.getString) &&
        load_gl(gles_lib, egl.getProcAddress, "glViewport", gl.viewport) &&
        load_gl(gles_lib, egl.getProcAddress, "glClearColor", gl.clearColor) &&
        load_gl(gles_lib, egl.getProcAddress, "glClear", gl.clear) &&
        load_gl(gles_lib, egl.getProcAddress, "glFinish", gl.finish) &&
        load_gl(gles_lib, egl.getProcAddress, "glReadPixels", gl.readPixels) &&
        load_gl(gles_lib, egl.getProcAddress, "glCreateShader", gl.createShader) &&
        load_gl(gles_lib, egl.getProcAddress, "glShaderSource", gl.shaderSource) &&
        load_gl(gles_lib, egl.getProcAddress, "glCompileShader", gl.compileShader) &&
        load_gl(gles_lib, egl.getProcAddress, "glGetShaderiv", gl.getShaderiv) &&
        load_gl(gles_lib, egl.getProcAddress, "glGetShaderInfoLog", gl.getShaderInfoLog) &&
        load_gl(gles_lib, egl.getProcAddress, "glDeleteShader", gl.deleteShader) &&
        load_gl(gles_lib, egl.getProcAddress, "glCreateProgram", gl.createProgram) &&
        load_gl(gles_lib, egl.getProcAddress, "glAttachShader", gl.attachShader) &&
        load_gl(gles_lib, egl.getProcAddress, "glLinkProgram", gl.linkProgram) &&
        load_gl(gles_lib, egl.getProcAddress, "glGetProgramiv", gl.getProgramiv) &&
        load_gl(gles_lib, egl.getProcAddress, "glGetProgramInfoLog", gl.getProgramInfoLog) &&
        load_gl(gles_lib, egl.getProcAddress, "glUseProgram", gl.useProgram) &&
        load_gl(gles_lib, egl.getProcAddress, "glDeleteProgram", gl.deleteProgram) &&
        load_gl(gles_lib, egl.getProcAddress, "glGetUniformLocation", gl.getUniformLocation) &&
        load_gl(gles_lib, egl.getProcAddress, "glUniform1i", gl.uniform1i) &&
        load_gl(gles_lib, egl.getProcAddress, "glUniform4f", gl.uniform4f) &&
        load_gl(gles_lib, egl.getProcAddress, "glGenBuffers", gl.genBuffers) &&
        load_gl(gles_lib, egl.getProcAddress, "glDeleteBuffers", gl.deleteBuffers) &&
        load_gl(gles_lib, egl.getProcAddress, "glBindBuffer", gl.bindBuffer) &&
        load_gl(gles_lib, egl.getProcAddress, "glBindBufferBase", gl.bindBufferBase) &&
        load_gl(gles_lib, egl.getProcAddress, "glBufferData", gl.bufferData) &&
        load_gl(gles_lib, egl.getProcAddress, "glMapBufferRange", gl.mapBufferRange) &&
        load_gl(gles_lib, egl.getProcAddress, "glUnmapBuffer", gl.unmapBuffer) &&
        load_gl(gles_lib, egl.getProcAddress, "glGenVertexArrays", gl.genVertexArrays) &&
        load_gl(gles_lib, egl.getProcAddress, "glDeleteVertexArrays", gl.deleteVertexArrays) &&
        load_gl(gles_lib, egl.getProcAddress, "glBindVertexArray", gl.bindVertexArray) &&
        load_gl(gles_lib, egl.getProcAddress, "glEnableVertexAttribArray", gl.enableVertexAttribArray) &&
        load_gl(gles_lib, egl.getProcAddress, "glVertexAttribPointer", gl.vertexAttribPointer) &&
        load_gl(gles_lib, egl.getProcAddress, "glGenFramebuffers", gl.genFramebuffers) &&
        load_gl(gles_lib, egl.getProcAddress, "glDeleteFramebuffers", gl.deleteFramebuffers) &&
        load_gl(gles_lib, egl.getProcAddress, "glBindFramebuffer", gl.bindFramebuffer) &&
        load_gl(gles_lib, egl.getProcAddress, "glFramebufferRenderbuffer", gl.framebufferRenderbuffer) &&
        load_gl(gles_lib, egl.getProcAddress, "glFramebufferTexture2D", gl.framebufferTexture2D) &&
        load_gl(gles_lib, egl.getProcAddress, "glCheckFramebufferStatus", gl.checkFramebufferStatus) &&
        load_gl(gles_lib, egl.getProcAddress, "glBlitFramebuffer", gl.blitFramebuffer) &&
        load_gl(gles_lib, egl.getProcAddress, "glGenRenderbuffers", gl.genRenderbuffers) &&
        load_gl(gles_lib, egl.getProcAddress, "glDeleteRenderbuffers", gl.deleteRenderbuffers) &&
        load_gl(gles_lib, egl.getProcAddress, "glBindRenderbuffer", gl.bindRenderbuffer) &&
        load_gl(gles_lib, egl.getProcAddress, "glRenderbufferStorage", gl.renderbufferStorage) &&
        load_gl(gles_lib, egl.getProcAddress, "glRenderbufferStorageMultisample", gl.renderbufferStorageMultisample) &&
        load_gl(gles_lib, egl.getProcAddress, "glGetRenderbufferParameteriv", gl.getRenderbufferParameteriv) &&
        load_gl(gles_lib, egl.getProcAddress, "glGenTextures", gl.genTextures) &&
        load_gl(gles_lib, egl.getProcAddress, "glDeleteTextures", gl.deleteTextures) &&
        load_gl(gles_lib, egl.getProcAddress, "glActiveTexture", gl.activeTexture) &&
        load_gl(gles_lib, egl.getProcAddress, "glBindTexture", gl.bindTexture) &&
        load_gl(gles_lib, egl.getProcAddress, "glTexStorage2D", gl.texStorage2D) &&
        load_gl(gles_lib, egl.getProcAddress, "glTexSubImage2D", gl.texSubImage2D) &&
        load_gl(gles_lib, egl.getProcAddress, "glDrawArrays", gl.drawArrays) &&
        load_gl(gles_lib, egl.getProcAddress, "glDispatchCompute", gl.dispatchCompute) &&
        load_gl(gles_lib, egl.getProcAddress, "glMemoryBarrier", gl.memoryBarrier) &&
        load_gl(gles_lib, egl.getProcAddress, "glDrawArraysIndirect", gl.drawArraysIndirect) &&
        load_gl(gles_lib, egl.getProcAddress, "glDrawElementsBaseVertex", gl.drawElementsBaseVertex) &&
        load_gl(gles_lib, egl.getProcAddress, "glCopyImageSubData", gl.copyImageSubData) &&
        load_gl(gles_lib, egl.getProcAddress, "glTexBuffer", gl.texBuffer);

    if (!gl_ok) {
        dlclose(egl_lib);
        dlclose(gles_lib);
        if (log_lib) dlclose(log_lib);
        return std::string("QIV_GLES32_FAIL detail=missing_gl32_symbols abi=") + kAbiName;
    }

    GLint major = 0;
    GLint minor = 0;
    int msaa2_cfg = 0;
    GLint msaa4_samples = 0;
    int compute_ok = 0;
    int indirect_ok = 0;
    int geom_ok = 0;
    int texbuf_ok = 0;
    int copy_ok = 0;
    int basevtx_ok = 0;
    std::string detail;
    std::string gl_ver_str;

    EGLDisplay dpy = egl.getDisplay(EGL_DEFAULT_DISPLAY);
    EGLSurface surf = EGL_NO_SURFACE;
    EGLContext ctx = EGL_NO_CONTEXT;

    do {
        if (dpy == EGL_NO_DISPLAY || !egl.initialize(dpy, nullptr, nullptr)) {
            detail = "eglInitialize_failed";
            break;
        }

        // 1. Verify EGL_SAMPLES=2 MSAA config matching.
        const EGLint msaa2_attribs[] = {
            EGL_RED_SIZE, 8,
            EGL_GREEN_SIZE, 8,
            EGL_BLUE_SIZE, 8,
            EGL_ALPHA_SIZE, 8,
            EGL_SAMPLE_BUFFERS, 1,
            EGL_SAMPLES, 2,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR,
            EGL_NONE,
        };
        EGLConfig msaa2_cfgs[4]{};
        EGLint msaa2_num = 0;
        if (egl.chooseConfig(dpy, msaa2_attribs, msaa2_cfgs, 4, &msaa2_num) && msaa2_num > 0) {
            EGLint samples_val = 0;
            if (egl.getConfigAttrib(dpy, msaa2_cfgs[0], EGL_SAMPLES, &samples_val) && samples_val >= 2) {
                msaa2_cfg = 1;
            }
        }
        if (msaa2_cfg == 0) {
            detail = "msaa2_config_missing";
            break;
        }

        // 2. Choose pbuffer config and create OpenGL ES 3.2 context.
        const EGLint pb_cfg_attribs[] = {
            EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR,
            EGL_RED_SIZE, 8,
            EGL_GREEN_SIZE, 8,
            EGL_BLUE_SIZE, 8,
            EGL_ALPHA_SIZE, 8,
            EGL_NONE,
        };
        EGLConfig pb_cfg = nullptr;
        EGLint pb_num = 0;
        if (!egl.chooseConfig(dpy, pb_cfg_attribs, &pb_cfg, 1, &pb_num) || pb_num < 1) {
            detail = "pbuffer_config_missing";
            break;
        }
        const EGLint pb_attribs[] = {EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_NONE};
        surf = egl.createPbufferSurface(dpy, pb_cfg, pb_attribs);
        if (surf == EGL_NO_SURFACE) {
            detail = "createPbufferSurface_failed";
            break;
        }
        const EGLint ctx_attribs[] = {
            EGL_CONTEXT_MAJOR_VERSION_KHR, 3,
            EGL_CONTEXT_MINOR_VERSION_KHR, 2,
            EGL_NONE,
        };
        ctx = egl.createContext(dpy, pb_cfg, EGL_NO_CONTEXT, ctx_attribs);
        if (ctx == EGL_NO_CONTEXT) {
            char buf[64]{};
            std::snprintf(buf, sizeof(buf), "createContext32_failed_err=0x%x", egl.getError());
            detail = buf;
            break;
        }
        if (!egl.makeCurrent(dpy, surf, surf, ctx)) {
            detail = "makeCurrent_failed";
            break;
        }

        gl.getIntegerv(GL_MAJOR_VERSION, &major);
        gl.getIntegerv(GL_MINOR_VERSION, &minor);
        const char* vstr = reinterpret_cast<const char*>(gl.getString(GL_VERSION));
        gl_ver_str = (vstr != nullptr) ? vstr : "";
        if (major != 3 || minor != 2) {
            detail = "unexpected_gl_version:" + gl_ver_str;
            break;
        }

        // 3. ES 3.1 Compute Shader + SSBO + glMemoryBarrier + glMapBufferRange(READ).
        {
            const char* cs_src =
                "#version 310 es\n"
                "layout(local_size_x = 16, local_size_y = 1, local_size_z = 1) in;\n"
                "layout(std430, binding = 0) buffer OutBuf { uint data[]; };\n"
                "void main() {\n"
                "    uint idx = gl_GlobalInvocationID.x;\n"
                "    data[idx] = 0x13579BDFu + idx * 17u;\n"
                "}\n";
            GLuint cs = compile_shader(gl, GL_COMPUTE_SHADER, cs_src, detail);
            if (cs == 0u) break;
            GLuint prog = link_program(gl, {cs}, detail);
            gl.deleteShader(cs);
            if (prog == 0u) break;

            GLint wg[3] = {0, 0, 0};
            gl.getProgramiv(prog, GL_COMPUTE_WORK_GROUP_SIZE, wg);

            GLuint ssbo = 0u;
            gl.genBuffers(1, &ssbo);
            gl.bindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
            constexpr uint32_t kCount = 64u;
            std::vector<uint32_t> zeros(kCount, 0u);
            gl.bufferData(GL_SHADER_STORAGE_BUFFER, kCount * sizeof(uint32_t), zeros.data(), GL_DYNAMIC_COPY);
            gl.bindBufferBase(GL_SHADER_STORAGE_BUFFER, 0u, ssbo);

            gl.useProgram(prog);
            gl.dispatchCompute(4u, 1u, 1u);
            gl.memoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
            gl.finish();

            bool match = (wg[0] == 16 && wg[1] == 1 && wg[2] == 1);
            const auto* mapped = static_cast<const uint32_t*>(
                gl.mapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, kCount * sizeof(uint32_t), GL_MAP_READ_BIT));
            if (mapped == nullptr) {
                match = false;
                detail = "compute_map_null";
            } else {
                for (uint32_t i = 0u; i < kCount; ++i) {
                    const uint32_t expected = 0x13579BDFu + i * 17u;
                    if (mapped[i] != expected) {
                        char buf[96]{};
                        std::snprintf(buf, sizeof(buf), "compute_mismatch_i=%u_got=0x%x_exp=0x%x", i, mapped[i], expected);
                        detail = buf;
                        match = false;
                        break;
                    }
                }
                gl.unmapBuffer(GL_SHADER_STORAGE_BUFFER);
            }
            gl.deleteBuffers(1, &ssbo);
            gl.deleteProgram(prog);
            if (!match) break;
            compute_ok = 1;
        }

        // Common solid-color shader & reusable 64x64 single-sample resolve FBO.
        const char* vs_solid =
            "#version 310 es\n"
            "layout(location = 0) in vec2 aPos;\n"
            "void main() { gl_Position = vec4(aPos, 0.0, 1.0); }\n";
        const char* fs_solid =
            "#version 310 es\n"
            "precision mediump float;\n"
            "uniform vec4 uColor;\n"
            "out vec4 fragColor;\n"
            "void main() { fragColor = uColor; }\n";
        GLuint vs = compile_shader(gl, GL_VERTEX_SHADER, vs_solid, detail);
        GLuint fs = (vs != 0u) ? compile_shader(gl, GL_FRAGMENT_SHADER, fs_solid, detail) : 0u;
        GLuint solid_prog = (vs != 0u && fs != 0u) ? link_program(gl, {vs, fs}, detail) : 0u;
        if (vs != 0u) gl.deleteShader(vs);
        if (fs != 0u) gl.deleteShader(fs);
        if (solid_prog == 0u) break;
        const GLint u_color = gl.getUniformLocation(solid_prog, "uColor");

        GLuint resolve_fbo = 0u;
        GLuint resolve_rbo = 0u;
        gl.genFramebuffers(1, &resolve_fbo);
        gl.genRenderbuffers(1, &resolve_rbo);
        gl.bindRenderbuffer(GL_RENDERBUFFER, resolve_rbo);
        gl.renderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, 64, 64);
        gl.bindFramebuffer(GL_FRAMEBUFFER, resolve_fbo);
        gl.framebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, resolve_rbo);

        // 4. 4x MSAA Renderbuffer + glGetRenderbufferParameteriv(GL_RENDERBUFFER_SAMPLES) + resolve blit.
        {
            GLuint msaa_fbo = 0u;
            GLuint msaa_rbo = 0u;
            gl.genFramebuffers(1, &msaa_fbo);
            gl.genRenderbuffers(1, &msaa_rbo);
            gl.bindRenderbuffer(GL_RENDERBUFFER, msaa_rbo);
            gl.renderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA8, 64, 64);
            gl.getRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_SAMPLES, &msaa4_samples);
            gl.bindFramebuffer(GL_FRAMEBUFFER, msaa_fbo);
            gl.framebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, msaa_rbo);

            const GLenum st = gl.checkFramebufferStatus(GL_FRAMEBUFFER);
            bool ok = (msaa4_samples == 4 && st == GL_FRAMEBUFFER_COMPLETE);
            if (!ok) {
                char buf[96]{};
                std::snprintf(buf, sizeof(buf), "msaa4_setup_fail_samples=%d_fbo=0x%x", msaa4_samples, st);
                detail = buf;
            } else {
                const float tri[6] = {-1.0f, -1.0f, 3.0f, -1.0f, -1.0f, 3.0f};
                GLuint vao = 0u, vbo = 0u;
                gl.genVertexArrays(1, &vao);
                gl.genBuffers(1, &vbo);
                gl.bindVertexArray(vao);
                gl.bindBuffer(GL_ARRAY_BUFFER, vbo);
                gl.bufferData(GL_ARRAY_BUFFER, sizeof(tri), tri, GL_STATIC_DRAW);
                gl.enableVertexAttribArray(0);
                gl.vertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);

                gl.viewport(0, 0, 64, 64);
                gl.clearColor(0.0f, 0.0f, 1.0f, 1.0f);
                gl.clear(GL_COLOR_BUFFER_BIT);
                gl.useProgram(solid_prog);
                gl.uniform4f(u_color, 0.0f, 1.0f, 0.0f, 1.0f);
                gl.drawArrays(GL_TRIANGLES, 0, 3);

                gl.bindFramebuffer(GL_READ_FRAMEBUFFER, msaa_fbo);
                gl.bindFramebuffer(GL_DRAW_FRAMEBUFFER, resolve_fbo);
                gl.blitFramebuffer(0, 0, 64, 64, 0, 0, 64, 64, GL_COLOR_BUFFER_BIT, GL_NEAREST);
                gl.bindFramebuffer(GL_FRAMEBUFFER, resolve_fbo);
                gl.finish();

                uint8_t px[4]{};
                gl.readPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
                if (!near_rgba(px, 0u, 255u, 0u)) {
                    char buf[96]{};
                    std::snprintf(buf, sizeof(buf), "msaa4_px=(%u,%u,%u)", px[0], px[1], px[2]);
                    detail = buf;
                    msaa4_samples = 0;
                    ok = false;
                }
                gl.deleteBuffers(1, &vbo);
                gl.deleteVertexArrays(1, &vao);
            }
            gl.deleteRenderbuffers(1, &msaa_rbo);
            gl.deleteFramebuffers(1, &msaa_fbo);
            if (!ok) {
                gl.deleteRenderbuffers(1, &resolve_rbo);
                gl.deleteFramebuffers(1, &resolve_fbo);
                gl.deleteProgram(solid_prog);
                break;
            }
        }

        // 5. ES 3.1 glDrawArraysIndirect from GL_DRAW_INDIRECT_BUFFER.
        {
            const float tri[6] = {-1.0f, -1.0f, 3.0f, -1.0f, -1.0f, 3.0f};
            const uint32_t cmd[4] = {3u, 1u, 0u, 0u};
            GLuint vao = 0u, vbo = 0u, ind = 0u;
            gl.genVertexArrays(1, &vao);
            gl.genBuffers(1, &vbo);
            gl.genBuffers(1, &ind);
            gl.bindVertexArray(vao);
            gl.bindBuffer(GL_ARRAY_BUFFER, vbo);
            gl.bufferData(GL_ARRAY_BUFFER, sizeof(tri), tri, GL_STATIC_DRAW);
            gl.enableVertexAttribArray(0);
            gl.vertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
            gl.bindBuffer(GL_DRAW_INDIRECT_BUFFER, ind);
            gl.bufferData(GL_DRAW_INDIRECT_BUFFER, sizeof(cmd), cmd, GL_STATIC_DRAW);

            gl.bindFramebuffer(GL_FRAMEBUFFER, resolve_fbo);
            gl.viewport(0, 0, 64, 64);
            gl.clearColor(0.0f, 0.0f, 0.0f, 1.0f);
            gl.clear(GL_COLOR_BUFFER_BIT);
            gl.useProgram(solid_prog);
            gl.uniform4f(u_color, 1.0f, 0.0f, 0.0f, 1.0f);
            gl.drawArraysIndirect(GL_TRIANGLES, nullptr);
            gl.finish();

            uint8_t px[4]{};
            gl.readPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            gl.bindBuffer(GL_DRAW_INDIRECT_BUFFER, 0u);
            gl.deleteBuffers(1, &ind);
            gl.deleteBuffers(1, &vbo);
            gl.deleteVertexArrays(1, &vao);
            if (!near_rgba(px, 255u, 0u, 0u)) {
                char buf[96]{};
                std::snprintf(buf, sizeof(buf), "indirect_px=(%u,%u,%u)", px[0], px[1], px[2]);
                detail = buf;
                gl.deleteRenderbuffers(1, &resolve_rbo);
                gl.deleteFramebuffers(1, &resolve_fbo);
                gl.deleteProgram(solid_prog);
                break;
            }
            indirect_ok = 1;
        }

        // 6. ES 3.2 glDrawElementsBaseVertex.
        {
            const float verts[12] = {
                -9.0f, -9.0f, -8.0f, -9.0f, -9.0f, -8.0f, // indices 0..2 off-screen
                -1.0f, -1.0f,  3.0f, -1.0f, -1.0f,  3.0f, // indices 3..5 full-screen
            };
            const uint16_t indices[3] = {0u, 1u, 2u};
            GLuint vao = 0u, vbo = 0u, ibo = 0u;
            gl.genVertexArrays(1, &vao);
            gl.genBuffers(1, &vbo);
            gl.genBuffers(1, &ibo);
            gl.bindVertexArray(vao);
            gl.bindBuffer(GL_ARRAY_BUFFER, vbo);
            gl.bufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
            gl.enableVertexAttribArray(0);
            gl.vertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
            gl.bindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
            gl.bufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices, GL_STATIC_DRAW);

            gl.bindFramebuffer(GL_FRAMEBUFFER, resolve_fbo);
            gl.clearColor(0.0f, 0.0f, 0.0f, 1.0f);
            gl.clear(GL_COLOR_BUFFER_BIT);
            gl.useProgram(solid_prog);
            gl.uniform4f(u_color, 0.0f, 1.0f, 1.0f, 1.0f);
            gl.drawElementsBaseVertex(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, nullptr, 3);
            gl.finish();

            uint8_t px[4]{};
            gl.readPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            gl.deleteBuffers(1, &ibo);
            gl.deleteBuffers(1, &vbo);
            gl.deleteVertexArrays(1, &vao);
            if (!near_rgba(px, 0u, 255u, 255u)) {
                char buf[96]{};
                std::snprintf(buf, sizeof(buf), "basevtx_px=(%u,%u,%u)", px[0], px[1], px[2]);
                detail = buf;
                gl.deleteRenderbuffers(1, &resolve_rbo);
                gl.deleteFramebuffers(1, &resolve_fbo);
                gl.deleteProgram(solid_prog);
                break;
            }
            basevtx_ok = 1;
        }

        // 7. ES 3.2 glCopyImageSubData.
        {
            GLuint texs[2]{};
            gl.genTextures(2, texs);
            std::vector<uint8_t> src_pixels(16u * 16u * 4u, 0u);
            for (size_t i = 0u; i < 16u * 16u; ++i) {
                src_pixels[i * 4u + 0u] = 0x22u;
                src_pixels[i * 4u + 1u] = 0x88u;
                src_pixels[i * 4u + 2u] = 0xCCu;
                src_pixels[i * 4u + 3u] = 0xFFu;
            }
            gl.bindTexture(GL_TEXTURE_2D, texs[0]);
            gl.texStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 16, 16);
            gl.texSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 16, 16, GL_RGBA, GL_UNSIGNED_BYTE, src_pixels.data());

            gl.bindTexture(GL_TEXTURE_2D, texs[1]);
            gl.texStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 16, 16);

            gl.copyImageSubData(texs[0], GL_TEXTURE_2D, 0, 0, 0, 0,
                                texs[1], GL_TEXTURE_2D, 0, 0, 0, 0, 16, 16, 1);

            GLuint copy_fbo = 0u;
            gl.genFramebuffers(1, &copy_fbo);
            gl.bindFramebuffer(GL_FRAMEBUFFER, copy_fbo);
            gl.framebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texs[1], 0);
            gl.finish();
            uint8_t px[4]{};
            gl.readPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            gl.deleteFramebuffers(1, &copy_fbo);
            gl.deleteTextures(2, texs);
            if (!near_rgba(px, 0x22u, 0x88u, 0xCCu, 4u)) {
                char buf[96]{};
                std::snprintf(buf, sizeof(buf), "copy_px=(%u,%u,%u)", px[0], px[1], px[2]);
                detail = buf;
                gl.deleteRenderbuffers(1, &resolve_rbo);
                gl.deleteFramebuffers(1, &resolve_fbo);
                gl.deleteProgram(solid_prog);
                break;
            }
            copy_ok = 1;
        }

        // 8. ES 3.2 glTexBuffer + samplerBuffer texelFetch.
        {
            const char* vs_tb =
                "#version 320 es\n"
                "const vec2 kTri[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));\n"
                "void main() { gl_Position = vec4(kTri[gl_VertexID], 0.0, 1.0); }\n";
            const char* fs_tb =
                "#version 320 es\n"
                "precision highp float;\n"
                "uniform highp samplerBuffer uTexBuf;\n"
                "out vec4 fragColor;\n"
                "void main() { fragColor = texelFetch(uTexBuf, 0); }\n";
            GLuint tvs = compile_shader(gl, GL_VERTEX_SHADER, vs_tb, detail);
            GLuint tfs = (tvs != 0u) ? compile_shader(gl, GL_FRAGMENT_SHADER, fs_tb, detail) : 0u;
            GLuint tb_prog = (tvs != 0u && tfs != 0u) ? link_program(gl, {tvs, tfs}, detail) : 0u;
            if (tvs != 0u) gl.deleteShader(tvs);
            if (tfs != 0u) gl.deleteShader(tfs);
            if (tb_prog == 0u) {
                gl.deleteRenderbuffers(1, &resolve_rbo);
                gl.deleteFramebuffers(1, &resolve_fbo);
                gl.deleteProgram(solid_prog);
                break;
            }

            const uint8_t tb_data[16] = {
                0xAAu, 0x55u, 0x33u, 0xFFu,
                0xAAu, 0x55u, 0x33u, 0xFFu,
                0xAAu, 0x55u, 0x33u, 0xFFu,
                0xAAu, 0x55u, 0x33u, 0xFFu,
            };
            GLuint tb_buf = 0u, tb_tex = 0u, empty_vao = 0u;
            gl.genBuffers(1, &tb_buf);
            gl.bindBuffer(GL_TEXTURE_BUFFER, tb_buf);
            gl.bufferData(GL_TEXTURE_BUFFER, sizeof(tb_data), tb_data, GL_STATIC_DRAW);
            gl.genTextures(1, &tb_tex);
            gl.activeTexture(GL_TEXTURE0);
            gl.bindTexture(GL_TEXTURE_BUFFER, tb_tex);
            gl.texBuffer(GL_TEXTURE_BUFFER, GL_RGBA8, tb_buf);

            gl.genVertexArrays(1, &empty_vao);
            gl.bindVertexArray(empty_vao);
            gl.bindFramebuffer(GL_FRAMEBUFFER, resolve_fbo);
            gl.viewport(0, 0, 64, 64);
            gl.clearColor(0.0f, 0.0f, 0.0f, 1.0f);
            gl.clear(GL_COLOR_BUFFER_BIT);
            gl.useProgram(tb_prog);
            gl.uniform1i(gl.getUniformLocation(tb_prog, "uTexBuf"), 0);
            gl.drawArrays(GL_TRIANGLES, 0, 3);
            gl.finish();

            uint8_t px[4]{};
            gl.readPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            gl.deleteVertexArrays(1, &empty_vao);
            gl.deleteTextures(1, &tb_tex);
            gl.deleteBuffers(1, &tb_buf);
            gl.deleteProgram(tb_prog);
            if (!near_rgba(px, 0xAAu, 0x55u, 0x33u, 6u)) {
                char buf[96]{};
                std::snprintf(buf, sizeof(buf), "texbuf_px=(%u,%u,%u)", px[0], px[1], px[2]);
                detail = buf;
                gl.deleteRenderbuffers(1, &resolve_rbo);
                gl.deleteFramebuffers(1, &resolve_fbo);
                gl.deleteProgram(solid_prog);
                break;
            }
            texbuf_ok = 1;
        }

        // 9. ES 3.2 Geometry Shader emitting a full-screen magenta quad from 1 point.
        {
            const char* vs_gs =
                "#version 320 es\n"
                "void main() { gl_Position = vec4(0.0, 0.0, 0.0, 1.0); }\n";
            const char* gs_src =
                "#version 320 es\n"
                "layout(points) in;\n"
                "layout(triangle_strip, max_vertices = 4) out;\n"
                "void main() {\n"
                "    gl_Position = vec4(-1.0, -1.0, 0.0, 1.0); EmitVertex();\n"
                "    gl_Position = vec4( 1.0, -1.0, 0.0, 1.0); EmitVertex();\n"
                "    gl_Position = vec4(-1.0,  1.0, 0.0, 1.0); EmitVertex();\n"
                "    gl_Position = vec4( 1.0,  1.0, 0.0, 1.0); EmitVertex();\n"
                "    EndPrimitive();\n"
                "}\n";
            const char* fs_gs =
                "#version 320 es\n"
                "precision mediump float;\n"
                "out vec4 fragColor;\n"
                "void main() { fragColor = vec4(1.0, 0.0, 1.0, 1.0); }\n";
            GLuint gvs = compile_shader(gl, GL_VERTEX_SHADER, vs_gs, detail);
            GLuint ggs = (gvs != 0u) ? compile_shader(gl, GL_GEOMETRY_SHADER, gs_src, detail) : 0u;
            GLuint gfs = (ggs != 0u) ? compile_shader(gl, GL_FRAGMENT_SHADER, fs_gs, detail) : 0u;
            GLuint gs_prog = (gvs != 0u && ggs != 0u && gfs != 0u) ? link_program(gl, {gvs, ggs, gfs}, detail) : 0u;
            if (gvs != 0u) gl.deleteShader(gvs);
            if (ggs != 0u) gl.deleteShader(ggs);
            if (gfs != 0u) gl.deleteShader(gfs);
            if (gs_prog == 0u) {
                gl.deleteRenderbuffers(1, &resolve_rbo);
                gl.deleteFramebuffers(1, &resolve_fbo);
                gl.deleteProgram(solid_prog);
                break;
            }

            GLuint empty_vao = 0u;
            gl.genVertexArrays(1, &empty_vao);
            gl.bindVertexArray(empty_vao);
            gl.bindFramebuffer(GL_FRAMEBUFFER, resolve_fbo);
            gl.viewport(0, 0, 64, 64);
            gl.clearColor(0.0f, 0.0f, 0.0f, 1.0f);
            gl.clear(GL_COLOR_BUFFER_BIT);
            gl.useProgram(gs_prog);
            gl.drawArrays(GL_POINTS, 0, 1);
            gl.finish();

            uint8_t px[4]{};
            gl.readPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            gl.deleteVertexArrays(1, &empty_vao);
            gl.deleteProgram(gs_prog);
            if (!near_rgba(px, 255u, 0u, 255u)) {
                char buf[96]{};
                std::snprintf(buf, sizeof(buf), "geom_px=(%u,%u,%u)", px[0], px[1], px[2]);
                detail = buf;
                gl.deleteRenderbuffers(1, &resolve_rbo);
                gl.deleteFramebuffers(1, &resolve_fbo);
                gl.deleteProgram(solid_prog);
                break;
            }
            geom_ok = 1;
        }

        gl.deleteRenderbuffers(1, &resolve_rbo);
        gl.deleteFramebuffers(1, &resolve_fbo);
        gl.deleteProgram(solid_prog);
    } while (false);

    if (dpy != EGL_NO_DISPLAY) {
        egl.makeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (ctx != EGL_NO_CONTEXT) egl.destroyContext(dpy, ctx);
        if (surf != EGL_NO_SURFACE) egl.destroySurface(dpy, surf);
        egl.terminate(dpy);
    }

    const bool all_pass =
        (major == 3 && minor == 2 && msaa2_cfg == 1 && msaa4_samples == 4 &&
         compute_ok == 1 && indirect_ok == 1 && geom_ok == 1 && texbuf_ok == 1 &&
         copy_ok == 1 && basevtx_ok == 1);

    char out[512]{};
    if (all_pass) {
        std::snprintf(
            out, sizeof(out),
            "QIV_GLES32_PASS major=%d minor=%d msaa2_cfg=%d msaa4_samples=%d compute_ok=%d "
            "indirect_ok=%d geom_ok=%d texbuf_ok=%d copy_ok=%d basevtx_ok=%d abi=%s version=\"%s\"",
            major, minor, msaa2_cfg, msaa4_samples, compute_ok,
            indirect_ok, geom_ok, texbuf_ok, copy_ok, basevtx_ok, kAbiName, gl_ver_str.c_str());
    } else {
        std::snprintf(
            out, sizeof(out),
            "QIV_GLES32_FAIL major=%d minor=%d msaa2_cfg=%d msaa4_samples=%d compute_ok=%d "
            "indirect_ok=%d geom_ok=%d texbuf_ok=%d copy_ok=%d basevtx_ok=%d abi=%s detail=%s",
            major, minor, msaa2_cfg, msaa4_samples, compute_ok,
            indirect_ok, geom_ok, texbuf_ok, copy_ok, basevtx_ok, kAbiName,
            detail.empty() ? "unknown" : detail.c_str());
    }

    emit_info(out);
    dlclose(egl_lib);
    dlclose(gles_lib);
    if (log_lib) dlclose(log_lib);
    return std::string(out);
}

} // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_com_qivplayer_gles32test_MainActivity_nativeRunGles32Suite(JNIEnv* env, jclass) {
    const std::string res = run_suite();
    return env->NewStringUTF(res.c_str());
}
