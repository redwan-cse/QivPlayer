// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Minimal x86_64 NativeActivity APK for QivPlayer Phase 4 Gate:
//   1. Renders a recognizable solid cyan/magenta split ES 3.0 frame via libEGL_qiv + libGLESv2_qiv.
//   2. Supports intent extra `alloc_mb` (e.g. --ei alloc_mb 128) to dirty N MiB and exit cleanly
//      so host QivBalloonDevice reclaim drops Windows PrivateUsage by >= 64 MiB.

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/log.h>
#include <android/native_activity.h>
#include <android_native_app_glue.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

constexpr const char* kLogTag = "QivTestApk";

struct AppState {
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLSurface surface = EGL_NO_SURFACE;
    EGLContext context = EGL_NO_CONTEXT;
    int width = 0;
    int height = 0;
    bool ready = false;
    bool alloc_ran = false;
};

int query_alloc_mb_extra(ANativeActivity* activity) {
    if (activity == nullptr || activity->vm == nullptr) {
        return 0;
    }
    JNIEnv* env = nullptr;
    if (activity->vm->AttachCurrentThread(&env, nullptr) != JNI_OK || env == nullptr) {
        return 0;
    }
    int alloc_mb = 0;
    jclass act_cls = env->GetObjectClass(activity->clazz);
    jmethodID get_intent = env->GetMethodID(act_cls, "getIntent", "()Landroid/content/Intent;");
    jobject intent = env->CallObjectMethod(activity->clazz, get_intent);
    if (intent != nullptr) {
        jclass int_cls = env->GetObjectClass(intent);
        jmethodID get_int_extra = env->GetMethodID(int_cls, "getIntExtra", "(Ljava/lang/String;I)I");
        jstring key = env->NewStringUTF("alloc_mb");
        alloc_mb = env->CallIntMethod(intent, get_int_extra, key, 0);
        env->DeleteLocalRef(key);
        env->DeleteLocalRef(int_cls);
        env->DeleteLocalRef(intent);
    }
    env->DeleteLocalRef(act_cls);
    activity->vm->DetachCurrentThread();
    return alloc_mb;
}

void init_egl(AppState& st, ANativeWindow* win) {
    if (win == nullptr || st.ready) {
        return;
    }
    st.display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    eglInitialize(st.display, nullptr, nullptr);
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
    if (!eglChooseConfig(st.display, cfg_attribs, &cfg, 1, &num_cfg) || num_cfg < 1) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag, "eglChooseConfig failed");
        return;
    }
    const EGLint ctx_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    st.surface = eglCreateWindowSurface(st.display, cfg, win, nullptr);
    st.context = eglCreateContext(st.display, cfg, EGL_NO_CONTEXT, ctx_attribs);
    if (st.surface == EGL_NO_SURFACE || st.context == EGL_NO_CONTEXT ||
        !eglMakeCurrent(st.display, st.surface, st.surface, st.context)) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag, "eglMakeCurrent failed");
        return;
    }
    st.width = ANativeWindow_getWidth(win);
    st.height = ANativeWindow_getHeight(win);
    st.ready = true;
    __android_log_print(ANDROID_LOG_INFO, kLogTag, "QIV_TEST_APK_READY width=%d height=%d", st.width, st.height);
}

void term_egl(AppState& st) {
    if (st.display != EGL_NO_DISPLAY) {
        eglMakeCurrent(st.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (st.context != EGL_NO_CONTEXT) {
            eglDestroyContext(st.display, st.context);
        }
        if (st.surface != EGL_NO_SURFACE) {
            eglDestroySurface(st.display, st.surface);
        }
        eglTerminate(st.display);
    }
    st.display = EGL_NO_DISPLAY;
    st.surface = EGL_NO_SURFACE;
    st.context = EGL_NO_CONTEXT;
    st.ready = false;
}

void draw_split_frame(AppState& st) {
    if (!st.ready || st.width <= 0 || st.height <= 0) {
        return;
    }
    glViewport(0, 0, st.width, st.height);
    glEnable(GL_SCISSOR_TEST);
    // Left half: bright cyan (0, 1, 1, 1)
    glScissor(0, 0, st.width / 2, st.height);
    glClearColor(0.0f, 1.0f, 1.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    // Right half: bright magenta (1, 0, 1, 1)
    glScissor(st.width / 2, 0, st.width - st.width / 2, st.height);
    glClearColor(1.0f, 0.0f, 1.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    eglSwapBuffers(st.display, st.surface);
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

void on_app_cmd(android_app* app, int32_t cmd) {
    auto* st = static_cast<AppState*>(app->userData);
    if (cmd == APP_CMD_INIT_WINDOW && app->window != nullptr) {
        init_egl(*st, app->window);
        draw_split_frame(*st);
    } else if (cmd == APP_CMD_TERM_WINDOW) {
        term_egl(*st);
    }
}

} // namespace

void android_main(android_app* app) {
    AppState st{};
    app->userData = &st;
    app->onAppCmd = on_app_cmd;

    const int alloc_mb = query_alloc_mb_extra(app->activity);

    while (!app->destroyRequested) {
        int events = 0;
        android_poll_source* source = nullptr;
        while (ALooper_pollOnce(st.ready ? 16 : -1, nullptr, &events, reinterpret_cast<void**>(&source)) >= 0) {
            if (source != nullptr) {
                source->process(app, source);
            }
            if (app->destroyRequested) {
                break;
            }
        }
        if (st.ready) {
            draw_split_frame(st);
            if (alloc_mb > 0 && !st.alloc_ran) {
                st.alloc_ran = true;
                run_alloc_workload(alloc_mb);
                ANativeActivity_finish(app->activity);
            }
        }
    }
    term_egl(st);
}
