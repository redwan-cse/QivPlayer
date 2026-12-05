// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Standalone guest OpenGL ES 3.0 spinning triangle linked dynamically against
// libEGL_qiv.so and libGLESv2_qiv.so (zero internal QivPlayer transport headers).

#include <EGL/egl.h>
#include <GLES3/gl3.h>

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace {

volatile sig_atomic_t g_stop = 0;

void handle_signal(int) {
    g_stop = 1;
}

double monotonic_seconds() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

GLuint compile_shader(GLenum type, const char* src) {
    const GLuint s = glCreateShader(type);
    if (s == 0u) {
        return 0u;
    }
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512]{};
        GLsizei len = 0;
        glGetShaderInfoLog(s, static_cast<GLsizei>(sizeof(log) - 1u), &len, log);
        std::fprintf(stderr, "gles_triangle: shader compile failed: %s\n", log);
        glDeleteShader(s);
        return 0u;
    }
    return s;
}

} // namespace

int main(int argc, char** argv) {
    uint32_t width = 640u;
    uint32_t height = 480u;
    uint64_t target_frames = 0u; // 0 = run continuously until SIGTERM/SIGINT
    float fixed_angle_step = 0.0f;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            char* end = nullptr;
            const unsigned long parsed = std::strtoul(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0' || parsed == 0ul || parsed > 8192ul) {
                std::fprintf(stderr, "gles_triangle: invalid --width '%s' (must be 1..8192)\n", argv[i]);
                return 2;
            }
            width = static_cast<uint32_t>(parsed);
        } else if (std::strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            char* end = nullptr;
            const unsigned long parsed = std::strtoul(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0' || parsed == 0ul || parsed > 8192ul) {
                std::fprintf(stderr, "gles_triangle: invalid --height '%s' (must be 1..8192)\n", argv[i]);
                return 2;
            }
            height = static_cast<uint32_t>(parsed);
        } else if (std::strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            target_frames = std::strtoull(argv[++i], nullptr, 10);
        } else if (std::strcmp(argv[i], "--angle-step") == 0 && i + 1 < argc) {
            fixed_angle_step = std::strtof(argv[++i], nullptr);
        }
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj = 0;
    EGLint min = 0;
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, &maj, &min)) {
        std::fprintf(stderr, "gles_triangle: eglInitialize failed (0x%04x)\n", eglGetError());
        return 1;
    }

    (void)eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint cfg_attribs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 24,
        EGL_NONE,
    };
    EGLConfig cfg = nullptr;
    EGLint num_cfg = 0;
    if (!eglChooseConfig(dpy, cfg_attribs, &cfg, 1, &num_cfg) || num_cfg < 1) {
        std::fprintf(stderr, "gles_triangle: eglChooseConfig failed\n");
        return 1;
    }

    const EGLNativeWindowType packed_size =
        (static_cast<EGLNativeWindowType>(width & 0xFFFFu) << 16) |
        static_cast<EGLNativeWindowType>(height & 0xFFFFu);
    EGLSurface surf = eglCreateWindowSurface(dpy, cfg, packed_size, nullptr);
    if (surf == EGL_NO_SURFACE) {
        std::fprintf(stderr, "gles_triangle: eglCreateWindowSurface failed\n");
        return 1;
    }

    const EGLint ctx_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attribs);
    if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, surf, surf, ctx)) {
        std::fprintf(stderr, "gles_triangle: eglCreateContext/MakeCurrent failed\n");
        return 1;
    }

    constexpr const char* kVertSrc =
        "#version 300 es\n"
        "layout(location = 0) in vec2 aPos;\n"
        "layout(location = 1) in vec3 aColor;\n"
        "uniform float uAngle;\n"
        "out vec3 vColor;\n"
        "void main() {\n"
        "    float c = cos(uAngle);\n"
        "    float s = sin(uAngle);\n"
        "    vec2 rotated = vec2(aPos.x * c - aPos.y * s, aPos.x * s + aPos.y * c);\n"
        "    gl_Position = vec4(rotated, 0.0, 1.0);\n"
        "    vColor = aColor;\n"
        "}\n";

    constexpr const char* kFragSrc =
        "#version 300 es\n"
        "precision mediump float;\n"
        "in vec3 vColor;\n"
        "out vec4 oColor;\n"
        "void main() {\n"
        "    oColor = vec4(vColor, 1.0);\n"
        "}\n";

    const GLuint vs = compile_shader(GL_VERTEX_SHADER, kVertSrc);
    const GLuint fs = compile_shader(GL_FRAGMENT_SHADER, kFragSrc);
    if (vs == 0u || fs == 0u) {
        return 1;
    }

    const GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    GLint linked = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[512]{};
        GLsizei len = 0;
        glGetProgramInfoLog(prog, static_cast<GLsizei>(sizeof(log) - 1u), &len, log);
        std::fprintf(stderr, "gles_triangle: program link failed: %s\n", log);
        return 1;
    }
    glDeleteShader(vs);
    glDeleteShader(fs);

    const GLint u_angle = glGetUniformLocation(prog, "uAngle");

    // Interleaved [x, y, r, g, b] vibrant RGB triangle
    const float vertices[] = {
         0.00f,  0.72f,   1.0f, 0.15f, 0.20f,
        -0.66f, -0.52f,   0.15f, 1.0f, 0.30f,
         0.66f, -0.52f,   0.20f, 0.45f, 1.0f,
    };

    GLuint vao = 0u;
    GLuint vbo = 0u;
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(sizeof(vertices)), vertices, GL_STATIC_DRAW);

    constexpr GLsizei kStride = 5 * static_cast<GLsizei>(sizeof(float));
    glEnableVertexAttribArray(0u);
    glVertexAttribPointer(0u, 2, GL_FLOAT, GL_FALSE, kStride, reinterpret_cast<const void*>(0));
    glEnableVertexAttribArray(1u);
    glVertexAttribPointer(1u, 3, GL_FLOAT, GL_FALSE, kStride, reinterpret_cast<const void*>(2 * sizeof(float)));

    glViewport(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
    glClearColor(0.06f, 0.08f, 0.14f, 1.0f);
    glUseProgram(prog);

    std::printf("QIV_TRIANGLE_READY width=%u height=%u egl=%d.%d\n", width, height, maj, min);
    std::fflush(stdout);

    const double t0 = monotonic_seconds();
    uint64_t frames = 0u;
    while (!g_stop && (target_frames == 0u || frames < target_frames)) {
        const float angle = (fixed_angle_step > 0.0f)
                                ? (static_cast<float>(frames) * fixed_angle_step)
                                : static_cast<float>((monotonic_seconds() - t0) * 1.8);
        glClear(GL_COLOR_BUFFER_BIT);
        glUniform1f(u_angle, angle);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        if (!eglSwapBuffers(dpy, surf)) {
            std::fprintf(stderr, "gles_triangle: eglSwapBuffers failed (0x%04x)\n", eglGetError());
            break;
        }
        ++frames;
    }

    const GLenum gl_err = glGetError();
    const double elapsed_s = monotonic_seconds() - t0;
    const double fps = (elapsed_s > 0.0) ? (static_cast<double>(frames) / elapsed_s) : 0.0;

    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    glDeleteProgram(prog);
    (void)eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    (void)eglDestroyContext(dpy, ctx);
    (void)eglDestroySurface(dpy, surf);
    (void)eglTerminate(dpy);

    std::printf(
        "QIV_TRIANGLE_DONE frames=%llu elapsed_ms=%.2f fps=%.2f gl_err=0x%x\n",
        static_cast<unsigned long long>(frames),
        elapsed_s * 1000.0,
        fps,
        static_cast<unsigned>(gl_err));
    std::fflush(stdout);
    return (gl_err == GL_NO_ERROR) ? 0 : 1;
}
