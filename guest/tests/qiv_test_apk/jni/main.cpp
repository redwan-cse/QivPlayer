// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Minimal x86_64 NativeActivity APK for QivPlayer Phase 4 / 7A.5 Gates (zero external glue deps):
//   1. Default mode: renders a recognizable solid cyan/magenta split ES 3.0 frame via libEGL_qiv + libGLESv2_qiv.
//   2. Intent extra `alloc_mb` (e.g. --ei alloc_mb 128): dirties N MiB and exits cleanly
//      so host QivBalloonDevice reclaim drops Windows PrivateUsage by >= 64 MiB.
//   3. Intent extra `probe_mode`:
//        - `draw_hold`: renders cyan/magenta split frame once and keeps EGLSurface/ColorBuffer alive
//          without redrawing until window destroy (Phase 7A.5 W1 cross-uid isolation Test 1).
//        - `draw_loop`: continuously renders animating cyan/magenta frames so compositor frame counter
//          advances while another app saturates its ASG quota (Phase 7A.5 W1 quota Test 2).

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/log.h>
#include <android/native_activity.h>
#include <android/native_window.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

constexpr const char* kLogTag = "QivTestApk";

struct AppState {
    std::string probe_mode;
    int alloc_mb = 0;

    // Persistent EGL state for `draw_hold` mode.
    EGLDisplay hold_display = EGL_NO_DISPLAY;
    EGLSurface hold_surface = EGL_NO_SURFACE;
    EGLContext hold_context = EGL_NO_CONTEXT;

    // Continuous render loop state for `draw_loop` mode.
    ANativeWindow* loop_window = nullptr;
    std::atomic<bool> loop_running{false};
    std::thread loop_thread;
};

void clear_jni_exception(JNIEnv* env) noexcept {
    if (env != nullptr && env->ExceptionCheck()) {
        env->ExceptionClear();
    }
}

int query_int_extra(ANativeActivity* activity, const char* extra_name, int default_val) {
    if (activity == nullptr || activity->env == nullptr || extra_name == nullptr) {
        return default_val;
    }
    JNIEnv* env = activity->env;
    int val = default_val;
    jclass act_cls = env->GetObjectClass(activity->clazz);
    if (act_cls != nullptr) {
        jmethodID get_intent = env->GetMethodID(act_cls, "getIntent", "()Landroid/content/Intent;");
        jobject intent = (get_intent != nullptr) ? env->CallObjectMethod(activity->clazz, get_intent) : nullptr;
        clear_jni_exception(env);
        if (intent != nullptr) {
            jclass int_cls = env->GetObjectClass(intent);
            jmethodID get_int_extra = (int_cls != nullptr)
                ? env->GetMethodID(int_cls, "getIntExtra", "(Ljava/lang/String;I)I")
                : nullptr;
            if (get_int_extra != nullptr) {
                jstring key = env->NewStringUTF(extra_name);
                if (key != nullptr) {
                    val = env->CallIntMethod(intent, get_int_extra, key, default_val);
                    clear_jni_exception(env);
                    env->DeleteLocalRef(key);
                }
            }
            if (int_cls != nullptr) {
                env->DeleteLocalRef(int_cls);
            }
            env->DeleteLocalRef(intent);
        }
        env->DeleteLocalRef(act_cls);
    }
    return val;
}

std::string query_string_extra(ANativeActivity* activity, const char* extra_name) {
    if (activity == nullptr || activity->env == nullptr || extra_name == nullptr) {
        return {};
    }
    JNIEnv* env = activity->env;
    std::string out;
    jclass act_cls = env->GetObjectClass(activity->clazz);
    if (act_cls != nullptr) {
        jmethodID get_intent = env->GetMethodID(act_cls, "getIntent", "()Landroid/content/Intent;");
        jobject intent = (get_intent != nullptr) ? env->CallObjectMethod(activity->clazz, get_intent) : nullptr;
        clear_jni_exception(env);
        if (intent != nullptr) {
            jclass int_cls = env->GetObjectClass(intent);
            jmethodID get_str_extra = (int_cls != nullptr)
                ? env->GetMethodID(int_cls, "getStringExtra", "(Ljava/lang/String;)Ljava/lang/String;")
                : nullptr;
            if (get_str_extra != nullptr) {
                jstring key = env->NewStringUTF(extra_name);
                if (key != nullptr) {
                    auto jval = static_cast<jstring>(env->CallObjectMethod(intent, get_str_extra, key));
                    clear_jni_exception(env);
                    if (jval != nullptr) {
                        const char* chars = env->GetStringUTFChars(jval, nullptr);
                        if (chars != nullptr) {
                            out.assign(chars);
                            env->ReleaseStringUTFChars(jval, chars);
                        }
                        env->DeleteLocalRef(jval);
                    }
                    env->DeleteLocalRef(key);
                }
            }
            if (int_cls != nullptr) {
                env->DeleteLocalRef(int_cls);
            }
            env->DeleteLocalRef(intent);
        }
        env->DeleteLocalRef(act_cls);
    }
    return out;
}

void run_alloc_workload(int alloc_mb) {
    if (alloc_mb <= 0 || alloc_mb > 512) {
        return;
    }
    const size_t total = static_cast<size_t>(alloc_mb) * 1024u * 1024u;
    std::vector<uint8_t> buf(total, 0u);
    for (size_t off = 0; off < total; off += 4096u) {
        buf[off] = static_cast<uint8_t>((off >> 12) ^ 0xA5u);
    }
    volatile uint8_t sink = buf[total - 4096u];
    (void)sink;
    __android_log_print(ANDROID_LOG_INFO, kLogTag, "QIV_TEST_APK_ALLOC_DONE mb=%d", alloc_mb);
}

bool create_egl_window_context(
    ANativeWindow* win,
    EGLDisplay& out_display,
    EGLSurface& out_surface,
    EGLContext& out_context) {
    out_display = EGL_NO_DISPLAY;
    out_surface = EGL_NO_SURFACE;
    out_context = EGL_NO_CONTEXT;
    if (win == nullptr) {
        return false;
    }
    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, nullptr, nullptr)) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag, "eglInitialize failed");
        return false;
    }
    const EGLint cfg_attribs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE,
    };
    EGLConfig cfg = nullptr;
    EGLint num_cfg = 0;
    if (!eglChooseConfig(display, cfg_attribs, &cfg, 1, &num_cfg) || num_cfg < 1) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag, "eglChooseConfig failed");
        eglTerminate(display);
        return false;
    }
    const EGLint ctx_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLSurface surface = eglCreateWindowSurface(display, cfg, win, nullptr);
    EGLContext context = eglCreateContext(display, cfg, EGL_NO_CONTEXT, ctx_attribs);
    if (surface == EGL_NO_SURFACE || context == EGL_NO_CONTEXT ||
        !eglMakeCurrent(display, surface, surface, context)) {
        if (context != EGL_NO_CONTEXT) {
            eglDestroyContext(display, context);
        }
        if (surface != EGL_NO_SURFACE) {
            eglDestroySurface(display, surface);
        }
        eglTerminate(display);
        return false;
    }
    out_display = display;
    out_surface = surface;
    out_context = context;
    return true;
}

void destroy_egl_window_context(EGLDisplay& display, EGLSurface& surface, EGLContext& context) noexcept {
    if (display != EGL_NO_DISPLAY) {
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (context != EGL_NO_CONTEXT) {
            eglDestroyContext(display, context);
            context = EGL_NO_CONTEXT;
        }
        if (surface != EGL_NO_SURFACE) {
            eglDestroySurface(display, surface);
            surface = EGL_NO_SURFACE;
        }
        eglTerminate(display);
        display = EGL_NO_DISPLAY;
    }
}

void draw_split_cyan_magenta(int w, int h, int bar_phase) noexcept {
    glViewport(0, 0, w, h);
    glEnable(GL_SCISSOR_TEST);
    glScissor(0, 0, w / 2, h);
    glClearColor(0.0f, 1.0f, 1.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glScissor(w / 2, 0, w - w / 2, h);
    glClearColor(1.0f, 0.0f, 1.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    if (bar_phase >= 0 && h >= 32) {
        const int bar_h = 8;
        const int bar_y = (bar_phase * 13) % (h - bar_h);
        glScissor(0, bar_y, w, bar_h);
        glClearColor(1.0f, 1.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    glDisable(GL_SCISSOR_TEST);
}

void render_split_frame_once(ANativeWindow* win, AppState* hold_state) {
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLSurface surface = EGL_NO_SURFACE;
    EGLContext context = EGL_NO_CONTEXT;
    if (!create_egl_window_context(win, display, surface, context)) {
        return;
    }
    const int w = ANativeWindow_getWidth(win);
    const int h = ANativeWindow_getHeight(win);
    __android_log_print(ANDROID_LOG_INFO, kLogTag, "QIV_TEST_APK_READY width=%d height=%d", w, h);
    draw_split_cyan_magenta(w, h, -1);
    eglSwapBuffers(display, surface);

    if (hold_state != nullptr) {
        hold_state->hold_display = display;
        hold_state->hold_surface = surface;
        hold_state->hold_context = context;
        return;
    }
    destroy_egl_window_context(display, surface, context);
}

void render_loop_worker(AppState* st) {
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLSurface surface = EGL_NO_SURFACE;
    EGLContext context = EGL_NO_CONTEXT;
    if (!create_egl_window_context(st->loop_window, display, surface, context)) {
        return;
    }
    const int init_w = ANativeWindow_getWidth(st->loop_window);
    const int init_h = ANativeWindow_getHeight(st->loop_window);
    __android_log_print(ANDROID_LOG_INFO, kLogTag, "QIV_TEST_APK_READY width=%d height=%d", init_w, init_h);

    int frame = 0;
    while (st->loop_running.load(std::memory_order_acquire)) {
        EGLint w = 0;
        EGLint h = 0;
        eglQuerySurface(display, surface, EGL_WIDTH, &w);
        eglQuerySurface(display, surface, EGL_HEIGHT, &h);
        if (w <= 0 || h <= 0) {
            usleep(16000);
            continue;
        }
        draw_split_cyan_magenta(w, h, frame++);
        eglSwapBuffers(display, surface);
        usleep(25000);
    }
    destroy_egl_window_context(display, surface, context);
}

void stop_active_modes(AppState* st) {
    if (st == nullptr) {
        return;
    }
    st->loop_running.store(false, std::memory_order_release);
    if (st->loop_thread.joinable()) {
        st->loop_thread.join();
    }
    st->loop_window = nullptr;
    destroy_egl_window_context(st->hold_display, st->hold_surface, st->hold_context);
}

void on_native_window_created(ANativeActivity* activity, ANativeWindow* window) {
    auto* st = static_cast<AppState*>(activity != nullptr ? activity->instance : nullptr);
    if (st == nullptr) {
        render_split_frame_once(window, nullptr);
        return;
    }

    if (st->probe_mode == "draw_hold") {
        stop_active_modes(st);
        __android_log_print(
            ANDROID_LOG_INFO, kLogTag,
            "QIV_TEST_APK_OWNER uid=%u pid=%d mode=draw_hold",
            static_cast<unsigned>(::getuid()),
            static_cast<int>(::getpid()));
        render_split_frame_once(window, st);
        return;
    }

    if (st->probe_mode == "draw_loop") {
        stop_active_modes(st);
        __android_log_print(
            ANDROID_LOG_INFO, kLogTag,
            "QIV_TEST_APK_OWNER uid=%u pid=%d mode=draw_loop",
            static_cast<unsigned>(::getuid()),
            static_cast<int>(::getpid()));
        st->loop_window = window;
        st->loop_running.store(true, std::memory_order_release);
        st->loop_thread = std::thread(render_loop_worker, st);
        return;
    }

    render_split_frame_once(window, nullptr);
    if (st->alloc_mb > 0) {
        run_alloc_workload(st->alloc_mb);
        ANativeActivity_finish(activity);
    }
}

void on_native_window_destroyed(ANativeActivity* activity, ANativeWindow* /*window*/) {
    auto* st = static_cast<AppState*>(activity != nullptr ? activity->instance : nullptr);
    stop_active_modes(st);
}

void on_destroy(ANativeActivity* activity) {
    auto* st = static_cast<AppState*>(activity != nullptr ? activity->instance : nullptr);
    if (st != nullptr) {
        stop_active_modes(st);
        delete st;
        activity->instance = nullptr;
    }
}

} // namespace

extern "C" __attribute__((visibility("default"))) void ANativeActivity_onCreate(
    ANativeActivity* activity,
    void*,
    size_t) {
    if (activity == nullptr || activity->callbacks == nullptr) {
        return;
    }
    auto* st = new AppState{};
    st->probe_mode = query_string_extra(activity, "probe_mode");
    st->alloc_mb = query_int_extra(activity, "alloc_mb", 0);
    activity->instance = st;
    activity->callbacks->onNativeWindowCreated = on_native_window_created;
    activity->callbacks->onNativeWindowDestroyed = on_native_window_destroyed;
    activity->callbacks->onDestroy = on_destroy;
}
