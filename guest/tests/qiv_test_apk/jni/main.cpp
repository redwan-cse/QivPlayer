// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Minimal x86_64 NativeActivity APK for QivPlayer Phase 4 Gate (zero external glue deps):
//   1. Renders a recognizable solid cyan/magenta split ES 3.0 frame via libEGL_qiv + libGLESv2_qiv.
//   2. Supports intent extra `alloc_mb` (e.g. --ei alloc_mb 128) to dirty N MiB and exit cleanly
//      so host QivBalloonDevice reclaim drops Windows PrivateUsage by >= 64 MiB.

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/log.h>
#include <android/native_activity.h>
#include <android/native_window.h>

#include <cstdint>
#include <vector>

namespace {

constexpr const char* kLogTag = "QivTestApk";

int query_alloc_mb_extra(ANativeActivity* activity) {
    if (activity == nullptr || activity->env == nullptr) {
        return 0;
    }
    JNIEnv* env = activity->env;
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
    return alloc_mb;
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

void render_split_frame(ANativeWindow* win) {
    if (win == nullptr) {
        return;
    }
    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, nullptr, nullptr)) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag, "eglInitialize failed");
        return;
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
        return;
    }
    const EGLint ctx_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLSurface surface = eglCreateWindowSurface(display, cfg, win, nullptr);
    EGLContext context = eglCreateContext(display, cfg, EGL_NO_CONTEXT, ctx_attribs);
    if (surface != EGL_NO_SURFACE && context != EGL_NO_CONTEXT &&
        eglMakeCurrent(display, surface, surface, context)) {
        const int w = ANativeWindow_getWidth(win);
        const int h = ANativeWindow_getHeight(win);
        __android_log_print(ANDROID_LOG_INFO, kLogTag, "QIV_TEST_APK_READY width=%d height=%d", w, h);
        glViewport(0, 0, w, h);
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, w / 2, h);
        glClearColor(0.0f, 1.0f, 1.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glScissor(w / 2, 0, w - w / 2, h);
        glClearColor(1.0f, 0.0f, 1.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
        eglSwapBuffers(display, surface);
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
    if (context != EGL_NO_CONTEXT) {
        eglDestroyContext(display, context);
    }
    if (surface != EGL_NO_SURFACE) {
        eglDestroySurface(display, surface);
    }
    eglTerminate(display);
}

void on_native_window_created(ANativeActivity* activity, ANativeWindow* window) {
    render_split_frame(window);
    const int alloc_mb = query_alloc_mb_extra(activity);
    if (alloc_mb > 0) {
        run_alloc_workload(alloc_mb);
        ANativeActivity_finish(activity);
    }
}

} // namespace

extern "C" __attribute__((visibility("default"))) void ANativeActivity_onCreate(
    ANativeActivity* activity,
    void*,
    size_t) {
    if (activity != nullptr && activity->callbacks != nullptr) {
        activity->callbacks->onNativeWindowCreated = on_native_window_created;
    }
}
