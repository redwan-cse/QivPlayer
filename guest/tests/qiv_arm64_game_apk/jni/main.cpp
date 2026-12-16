// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Strictly arm64-v8a native 3D game verification APK (QivArm64GameApk).
// Exercises Digitalis ARM64 NEON/TBL/FP codegen, ASTC/ETC2 -> BC3/BC7 GPU texture
// transcoding, live multi-touch WASD/360-camera/hotkey input logging, and 48 kHz
// PCM audio output routed through Android AAudio / AudioFlinger.

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/input.h>
#include <android/log.h>
#include <android/looper.h>
#include <android/native_activity.h>
#include <android/native_window.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <thread>
#include <type_traits>
#include <unistd.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace {

constexpr const char* kTag = "QivArm64Game";

struct DynApi {
    int (*log_print)(int, const char*, const char*, ...) = nullptr;

    EGLDisplay (*eglGetDisplay)(EGLNativeDisplayType) = nullptr;
    EGLBoolean (*eglInitialize)(EGLDisplay, EGLint*, EGLint*) = nullptr;
    EGLBoolean (*eglChooseConfig)(EGLDisplay, const EGLint*, EGLConfig*, EGLint, EGLint*) = nullptr;
    EGLSurface (*eglCreateWindowSurface)(EGLDisplay, EGLConfig, EGLNativeWindowType, const EGLint*) = nullptr;
    EGLContext (*eglCreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint*) = nullptr;
    EGLBoolean (*eglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext) = nullptr;
    EGLBoolean (*eglQuerySurface)(EGLDisplay, EGLSurface, EGLint, EGLint*) = nullptr;
    EGLBoolean (*eglSwapBuffers)(EGLDisplay, EGLSurface) = nullptr;
    EGLBoolean (*eglDestroyContext)(EGLDisplay, EGLContext) = nullptr;
    EGLBoolean (*eglDestroySurface)(EGLDisplay, EGLSurface) = nullptr;
    EGLBoolean (*eglTerminate)(EGLDisplay) = nullptr;

    void (*glViewport)(GLint, GLint, GLsizei, GLsizei) = nullptr;
    void (*glEnable)(GLenum) = nullptr;
    void (*glDisable)(GLenum) = nullptr;
    void (*glScissor)(GLint, GLint, GLsizei, GLsizei) = nullptr;
    void (*glClearColor)(GLfloat, GLfloat, GLfloat, GLfloat) = nullptr;
    void (*glClear)(GLbitfield) = nullptr;
    void (*glGenTextures)(GLsizei, GLuint*) = nullptr;
    void (*glBindTexture)(GLenum, GLuint) = nullptr;
    void (*glCompressedTexImage2D)(GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei, const void*) = nullptr;
    void (*glDeleteTextures)(GLsizei, const GLuint*) = nullptr;

    ALooper* (*ALooper_forThread)(void) = nullptr;
    void (*AInputQueue_attachLooper)(AInputQueue*, ALooper*, int, ALooper_callbackFunc, void*) = nullptr;
    void (*AInputQueue_detachLooper)(AInputQueue*) = nullptr;
    int32_t (*AInputQueue_getEvent)(AInputQueue*, AInputEvent**) = nullptr;
    int32_t (*AInputQueue_preDispatchEvent)(AInputQueue*, AInputEvent*) = nullptr;
    void (*AInputQueue_finishEvent)(AInputQueue*, AInputEvent*, int) = nullptr;
    int32_t (*AInputEvent_getType)(const AInputEvent*) = nullptr;
    size_t (*AMotionEvent_getPointerCount)(const AInputEvent*) = nullptr;
    float (*AMotionEvent_getX)(const AInputEvent*, size_t) = nullptr;
    float (*AMotionEvent_getY)(const AInputEvent*, size_t) = nullptr;

    bool init() {
        void* h_log = dlopen("liblog.so", RTLD_NOW);
        void* h_egl = dlopen("libEGL.so", RTLD_NOW);
        void* h_gl  = dlopen("libGLESv3.so", RTLD_NOW);
        void* h_and = dlopen("libandroid.so", RTLD_NOW);
        if (!h_log || !h_egl || !h_gl || !h_and) {
            return false;
        }
        auto load = [](void* h, const char* sym, auto& out) -> bool {
            void* p = dlsym(h, sym);
            if (!p) { return false; }
            out = reinterpret_cast<std::remove_reference_t<decltype(out)>>(p);
            return true;
        };
        bool ok = true;
        ok &= load(h_log, "__android_log_print", log_print);
        ok &= load(h_egl, "eglGetDisplay", eglGetDisplay);
        ok &= load(h_egl, "eglInitialize", eglInitialize);
        ok &= load(h_egl, "eglChooseConfig", eglChooseConfig);
        ok &= load(h_egl, "eglCreateWindowSurface", eglCreateWindowSurface);
        ok &= load(h_egl, "eglCreateContext", eglCreateContext);
        ok &= load(h_egl, "eglMakeCurrent", eglMakeCurrent);
        ok &= load(h_egl, "eglQuerySurface", eglQuerySurface);
        ok &= load(h_egl, "eglSwapBuffers", eglSwapBuffers);
        ok &= load(h_egl, "eglDestroyContext", eglDestroyContext);
        ok &= load(h_egl, "eglDestroySurface", eglDestroySurface);
        ok &= load(h_egl, "eglTerminate", eglTerminate);
        ok &= load(h_gl, "glViewport", glViewport);
        ok &= load(h_gl, "glEnable", glEnable);
        ok &= load(h_gl, "glDisable", glDisable);
        ok &= load(h_gl, "glScissor", glScissor);
        ok &= load(h_gl, "glClearColor", glClearColor);
        ok &= load(h_gl, "glClear", glClear);
        ok &= load(h_gl, "glGenTextures", glGenTextures);
        ok &= load(h_gl, "glBindTexture", glBindTexture);
        ok &= load(h_gl, "glCompressedTexImage2D", glCompressedTexImage2D);
        ok &= load(h_gl, "glDeleteTextures", glDeleteTextures);
        ok &= load(h_and, "ALooper_forThread", ALooper_forThread);
        ok &= load(h_and, "AInputQueue_attachLooper", AInputQueue_attachLooper);
        ok &= load(h_and, "AInputQueue_detachLooper", AInputQueue_detachLooper);
        ok &= load(h_and, "AInputQueue_getEvent", AInputQueue_getEvent);
        ok &= load(h_and, "AInputQueue_preDispatchEvent", AInputQueue_preDispatchEvent);
        ok &= load(h_and, "AInputQueue_finishEvent", AInputQueue_finishEvent);
        ok &= load(h_and, "AInputEvent_getType", AInputEvent_getType);
        ok &= load(h_and, "AMotionEvent_getPointerCount", AMotionEvent_getPointerCount);
        ok &= load(h_and, "AMotionEvent_getX", AMotionEvent_getX);
        ok &= load(h_and, "AMotionEvent_getY", AMotionEvent_getY);
        return ok;
    }
};

DynApi g_api{};

struct GameState {
    ANativeWindow* window = nullptr;
    AInputQueue* input_queue = nullptr;
    std::atomic<bool> running{false};
    std::atomic<float> cam_x{0.0f};
    std::atomic<float> cam_y{0.0f};
    std::atomic<uint32_t> touch_events{0u};
    std::atomic<uint32_t> max_pointers{0u};
    std::thread render_thread;
};

// Exercises ARM64 NEON vqtbl1q_u8 (TBL lowering) + floating-point math under Digitalis.
uint32_t run_arm64_neon_selftest() {
#if defined(__aarch64__)
    const uint8_t tbl_bytes[16] = {
        15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0
    };
    const uint8_t idx_bytes[16] = {
        0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
    };
    uint8x16_t tbl = vld1q_u8(tbl_bytes);
    uint8x16_t idx = vld1q_u8(idx_bytes);
    uint8x16_t rev = vqtbl1q_u8(tbl, idx);
    uint8_t out[16]{};
    vst1q_u8(out, rev);
    uint32_t sum = 0u;
    for (uint8_t v : out) {
        sum += v;
    }
    return sum; // Expected: 120
#else
    return 0u;
#endif
}

struct AAudioStreamBuilder;
struct AAudioStream;

void play_boot_tone_aaudio() {
    using aaudio_result_t = int32_t;
    using aaudio_format_t = int32_t;
    using aaudio_direction_t = int32_t;

    constexpr aaudio_result_t kAaudioOk = 0;
    constexpr aaudio_format_t kAaudioFormatPcmI16 = 1;
    constexpr aaudio_direction_t kAaudioDirectionOutput = 0;
    constexpr int32_t kSampleRate = 48000;
    constexpr int32_t kChannelCount = 2;
    constexpr int32_t kTotalFrames = 2400;
    constexpr int64_t kWriteTimeoutNs = 1'000'000'000LL;

    void* h_aaudio = ::dlopen("libaaudio.so", RTLD_NOW);
    if (h_aaudio == nullptr) {
        if (g_api.log_print) {
            g_api.log_print(ANDROID_LOG_ERROR, kTag, "QIV_ARM64_AUDIO_BYTES=-1 reason=dlopen_failed");
        }
        return;
    }

    auto load_sym = [](void* h, const char* sym, auto& out) -> bool {
        void* p = ::dlsym(h, sym);
        if (p == nullptr) {
            return false;
        }
        out = reinterpret_cast<std::remove_reference_t<decltype(out)>>(p);
        return true;
    };

    aaudio_result_t (*fn_create_builder)(AAudioStreamBuilder**) = nullptr;
    void (*fn_set_direction)(AAudioStreamBuilder*, aaudio_direction_t) = nullptr;
    void (*fn_set_format)(AAudioStreamBuilder*, aaudio_format_t) = nullptr;
    void (*fn_set_channel_count)(AAudioStreamBuilder*, int32_t) = nullptr;
    void (*fn_set_sample_rate)(AAudioStreamBuilder*, int32_t) = nullptr;
    aaudio_result_t (*fn_open_stream)(AAudioStreamBuilder*, AAudioStream**) = nullptr;
    aaudio_result_t (*fn_delete_builder)(AAudioStreamBuilder*) = nullptr;
    aaudio_result_t (*fn_request_start)(AAudioStream*) = nullptr;
    aaudio_result_t (*fn_write)(AAudioStream*, const void*, int32_t, int64_t) = nullptr;
    int64_t (*fn_get_frames_read)(AAudioStream*) = nullptr;
    aaudio_result_t (*fn_request_stop)(AAudioStream*) = nullptr;
    aaudio_result_t (*fn_close)(AAudioStream*) = nullptr;

    bool syms_ok = true;
    syms_ok &= load_sym(h_aaudio, "AAudio_createStreamBuilder", fn_create_builder);
    syms_ok &= load_sym(h_aaudio, "AAudioStreamBuilder_setDirection", fn_set_direction);
    syms_ok &= load_sym(h_aaudio, "AAudioStreamBuilder_setFormat", fn_set_format);
    syms_ok &= load_sym(h_aaudio, "AAudioStreamBuilder_setChannelCount", fn_set_channel_count);
    syms_ok &= load_sym(h_aaudio, "AAudioStreamBuilder_setSampleRate", fn_set_sample_rate);
    syms_ok &= load_sym(h_aaudio, "AAudioStreamBuilder_openStream", fn_open_stream);
    syms_ok &= load_sym(h_aaudio, "AAudioStreamBuilder_delete", fn_delete_builder);
    syms_ok &= load_sym(h_aaudio, "AAudioStream_requestStart", fn_request_start);
    syms_ok &= load_sym(h_aaudio, "AAudioStream_write", fn_write);
    syms_ok &= load_sym(h_aaudio, "AAudioStream_getFramesRead", fn_get_frames_read);
    syms_ok &= load_sym(h_aaudio, "AAudioStream_requestStop", fn_request_stop);
    syms_ok &= load_sym(h_aaudio, "AAudioStream_close", fn_close);
    if (!syms_ok) {
        if (g_api.log_print) {
            g_api.log_print(ANDROID_LOG_ERROR, kTag, "QIV_ARM64_AUDIO_BYTES=-1 reason=dlsym_failed");
        }
        return;
    }

    AAudioStreamBuilder* builder = nullptr;
    if (fn_create_builder(&builder) != kAaudioOk || builder == nullptr) {
        if (g_api.log_print) {
            g_api.log_print(ANDROID_LOG_ERROR, kTag, "QIV_ARM64_AUDIO_BYTES=-1 reason=create_builder");
        }
        return;
    }

    fn_set_direction(builder, kAaudioDirectionOutput);
    fn_set_format(builder, kAaudioFormatPcmI16);
    fn_set_channel_count(builder, kChannelCount);
    fn_set_sample_rate(builder, kSampleRate);

    AAudioStream* stream = nullptr;
    const aaudio_result_t opened = fn_open_stream(builder, &stream);
    (void)fn_delete_builder(builder);
    if (opened != kAaudioOk || stream == nullptr) {
        if (g_api.log_print) {
            g_api.log_print(ANDROID_LOG_ERROR, kTag, "QIV_ARM64_AUDIO_BYTES=-1 reason=open_stream_%d", opened);
        }
        return;
    }

    std::array<int16_t, static_cast<size_t>(kTotalFrames) * static_cast<size_t>(kChannelCount)> pcm{};
    for (size_t i = 0u; i < static_cast<size_t>(kTotalFrames); ++i) {
        const float phase = 2.0f * 3.14159265f * 440.0f * static_cast<float>(i) / 48000.0f;
        const int16_t s = static_cast<int16_t>(std::sin(phase) * 4000.0f);
        pcm[i * 2u + 0u] = s;
        pcm[i * 2u + 1u] = s;
    }

    ssize_t bytes_written = -1;
    if (fn_request_start(stream) == kAaudioOk) {
        int32_t written_frames = 0;
        bool write_ok = true;
        while (written_frames < kTotalFrames) {
            const int32_t remaining = kTotalFrames - written_frames;
            const aaudio_result_t res = fn_write(
                stream,
                pcm.data() + static_cast<size_t>(written_frames) * static_cast<size_t>(kChannelCount),
                remaining,
                kWriteTimeoutNs);
            if (res <= 0) {
                write_ok = false;
                break;
            }
            written_frames += res;
        }
        if (write_ok && written_frames == kTotalFrames) {
            // Allow AudioFlinger and the AIDL primary audio HAL to consume and flush the tone.
            for (int wait_i = 0; wait_i < 100; ++wait_i) {
                if (fn_get_frames_read(stream) >= static_cast<int64_t>(kTotalFrames)) {
                    break;
                }
                ::usleep(10000);
            }
            ::usleep(80000);
            bytes_written = static_cast<ssize_t>(written_frames) * static_cast<ssize_t>(kChannelCount) *
                            static_cast<ssize_t>(sizeof(int16_t));
        }
    }

    (void)fn_request_stop(stream);
    (void)fn_close(stream);
    if (g_api.log_print) {
        g_api.log_print(ANDROID_LOG_INFO, kTag, "QIV_ARM64_AUDIO_BYTES=%zd", bytes_written);
    }
}

void upload_compressed_game_textures() {
    constexpr uint32_t kGlCompressedRgba8Etc2Eac = 0x9278u;
    constexpr uint32_t kGlCompressedRgbaAstc8x8Khr = 0x93B7u;

    std::array<uint8_t, 16u * 16u * 16u> etc2_blocks{};
    for (size_t i = 0u; i < 256u; ++i) {
        uint8_t* b = etc2_blocks.data() + i * 16u;
        b[0] = 0xFFu;
        b[8] = 0x44u;
        b[9] = 0xDDu;
        b[10] = 0xEEu;
    }
    GLuint tex1 = 0u;
    g_api.glGenTextures(1, &tex1);
    g_api.glBindTexture(GL_TEXTURE_2D, tex1);
    g_api.glCompressedTexImage2D(
        GL_TEXTURE_2D, 0, kGlCompressedRgba8Etc2Eac, 64, 64, 0,
        static_cast<GLsizei>(etc2_blocks.size()), etc2_blocks.data());

    std::array<uint8_t, 8u * 8u * 16u> astc_blocks{};
    for (size_t i = 0u; i < 64u; ++i) {
        uint8_t* b = astc_blocks.data() + i * 16u;
        b[0] = 0xFCu; b[1] = 0xFDu;
        for (size_t j = 2u; j < 8u; ++j) { b[j] = 0xFFu; }
        b[8] = 0x20u; b[9] = 0x20u;
        b[10] = 0xE0u; b[11] = 0xE0u;
        b[12] = 0x60u; b[13] = 0x60u;
        b[14] = 0xFFu; b[15] = 0xFFu;
    }
    GLuint tex2 = 0u;
    g_api.glGenTextures(1, &tex2);
    g_api.glBindTexture(GL_TEXTURE_2D, tex2);
    g_api.glCompressedTexImage2D(
        GL_TEXTURE_2D, 0, kGlCompressedRgbaAstc8x8Khr, 64, 64, 0,
        static_cast<GLsizei>(astc_blocks.size()), astc_blocks.data());

    g_api.glDeleteTextures(1, &tex1);
    g_api.glDeleteTextures(1, &tex2);
}

int on_input_event(int /*fd*/, int /*events*/, void* data) {
    auto* st = static_cast<GameState*>(data);
    if (st == nullptr || st->input_queue == nullptr) {
        return 1;
    }
    AInputEvent* ev = nullptr;
    while (g_api.AInputQueue_getEvent(st->input_queue, &ev) >= 0) {
        if (g_api.AInputQueue_preDispatchEvent(st->input_queue, ev) != 0) {
            continue;
        }
        int32_t handled = 0;
        if (g_api.AInputEvent_getType(ev) == AINPUT_EVENT_TYPE_MOTION) {
            const size_t ptrs = g_api.AMotionEvent_getPointerCount(ev);
            const float x0 = (ptrs > 0u) ? g_api.AMotionEvent_getX(ev, 0u) : 0.0f;
            const float y0 = (ptrs > 0u) ? g_api.AMotionEvent_getY(ev, 0u) : 0.0f;
            st->cam_x.store(x0, std::memory_order_relaxed);
            st->cam_y.store(y0, std::memory_order_relaxed);
            const uint32_t cnt = st->touch_events.fetch_add(1u, std::memory_order_relaxed) + 1u;
            uint32_t prev_max = st->max_pointers.load(std::memory_order_relaxed);
            while (static_cast<uint32_t>(ptrs) > prev_max &&
                   !st->max_pointers.compare_exchange_weak(prev_max, static_cast<uint32_t>(ptrs))) {
            }
            if ((cnt <= 16u || (cnt % 10u) == 0u) && g_api.log_print) {
                g_api.log_print(
                    ANDROID_LOG_INFO, kTag,
                    "QIV_ARM64_INPUT count=%u ptrs=%zu x=%.1f y=%.1f",
                    cnt, ptrs, x0, y0);
            }
            handled = 1;
        }
        g_api.AInputQueue_finishEvent(st->input_queue, ev, handled);
    }
    return 1;
}

void render_loop(GameState* st) {
    const uint32_t neon_sum = run_arm64_neon_selftest();
    play_boot_tone_aaudio();

    EGLDisplay dpy = g_api.eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (dpy == EGL_NO_DISPLAY || g_api.eglInitialize(dpy, nullptr, nullptr) == EGL_FALSE) {
        return;
    }
    const EGLint cfg_attrs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE,
    };
    EGLConfig cfg = nullptr;
    EGLint num_cfg = 0;
    if (g_api.eglChooseConfig(dpy, cfg_attrs, &cfg, 1, &num_cfg) == EGL_FALSE || num_cfg < 1) {
        return;
    }
    EGLSurface surf = g_api.eglCreateWindowSurface(dpy, cfg, st->window, nullptr);
    const EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLContext ctx = g_api.eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (surf == EGL_NO_SURFACE || ctx == EGL_NO_CONTEXT ||
        g_api.eglMakeCurrent(dpy, surf, surf, ctx) == EGL_FALSE) {
        return;
    }

    upload_compressed_game_textures();

#if defined(__aarch64__)
    const char* arch_str = "arm64-v8a";
#else
    const char* arch_str = "non-arm64";
#endif
    if (g_api.log_print) {
        g_api.log_print(
            ANDROID_LOG_INFO, kTag,
            "QIV_ARM64_GAME_READY arch=%s neon_tbl_sum=%u",
            arch_str, neon_sum);
    }

    while (st->running.load(std::memory_order_acquire)) {
        EGLint w = 0, h = 0;
        g_api.eglQuerySurface(dpy, surf, EGL_WIDTH, &w);
        g_api.eglQuerySurface(dpy, surf, EGL_HEIGHT, &h);
        if (w <= 0 || h <= 0) {
            usleep(16000);
            continue;
        }
        const bool has_input = st->touch_events.load(std::memory_order_relaxed) > 0u;
        g_api.glViewport(0, 0, w, h);
        g_api.glEnable(GL_SCISSOR_TEST);
        g_api.glScissor(0, 0, w / 2, h);
        if (has_input) {
            g_api.glClearColor(1.0f, 0.85f, 0.05f, 1.0f);
        } else {
            g_api.glClearColor(0.05f, 0.90f, 0.25f, 1.0f);
        }
        g_api.glClear(GL_COLOR_BUFFER_BIT);
        g_api.glScissor(w / 2, 0, w - w / 2, h);
        g_api.glClearColor(0.15f, 0.25f, 0.95f, 1.0f);
        g_api.glClear(GL_COLOR_BUFFER_BIT);
        g_api.glDisable(GL_SCISSOR_TEST);
        g_api.eglSwapBuffers(dpy, surf);
        usleep(16000);
    }

    g_api.eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    g_api.eglDestroyContext(dpy, ctx);
    g_api.eglDestroySurface(dpy, surf);
    g_api.eglTerminate(dpy);
}

void on_window_created(ANativeActivity* activity, ANativeWindow* window) {
    auto* st = static_cast<GameState*>(activity->instance);
    if (st == nullptr) {
        return;
    }
    st->window = window;
    st->running.store(true, std::memory_order_release);
    st->render_thread = std::thread(render_loop, st);
}

void on_window_destroyed(ANativeActivity* activity, ANativeWindow* /*window*/) {
    auto* st = static_cast<GameState*>(activity->instance);
    if (st == nullptr) {
        return;
    }
    st->running.store(false, std::memory_order_release);
    if (st->render_thread.joinable()) {
        st->render_thread.join();
    }
    st->window = nullptr;
}

void on_input_queue_created(ANativeActivity* activity, AInputQueue* queue) {
    auto* st = static_cast<GameState*>(activity->instance);
    if (st == nullptr) {
        return;
    }
    st->input_queue = queue;
    ALooper* looper = g_api.ALooper_forThread();
    if (looper != nullptr) {
        g_api.AInputQueue_attachLooper(queue, looper, 1, on_input_event, st);
    }
}

void on_input_queue_destroyed(ANativeActivity* activity, AInputQueue* queue) {
    auto* st = static_cast<GameState*>(activity->instance);
    if (st == nullptr) {
        return;
    }
    g_api.AInputQueue_detachLooper(queue);
    st->input_queue = nullptr;
}

void on_destroy(ANativeActivity* activity) {
    auto* st = static_cast<GameState*>(activity->instance);
    if (st != nullptr) {
        on_window_destroyed(activity, nullptr);
        delete st;
        activity->instance = nullptr;
    }
}

} // namespace

extern "C" void ANativeActivity_onCreate(
    ANativeActivity* activity,
    void* /*savedState*/,
    size_t /*savedStateSize*/) {
    if (!g_api.init()) {
        return;
    }
    auto* st = new GameState{};
    activity->instance = st;
    activity->callbacks->onNativeWindowCreated = on_window_created;
    activity->callbacks->onNativeWindowDestroyed = on_window_destroyed;
    activity->callbacks->onInputQueueCreated = on_input_queue_created;
    activity->callbacks->onInputQueueDestroyed = on_input_queue_destroyed;
    activity->callbacks->onDestroy = on_destroy;
}
