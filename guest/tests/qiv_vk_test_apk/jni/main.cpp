// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Native Vulkan 1.3 + ASTC/ETC2 verification APK (QivVkTestApk), extended with
// Phase 7A.5 W1 probe modes (`probe_mode=cross_uid_cb`, `probe_mode=asg_quota_flood`).
// Default mode (no `probe_mode` extra): queries vulkan.qiv.so via Android libvulkan.so
// (verifying Vulkan 1.3 + ASTC/ETC2 features) and renders an orange/teal split frame.

#include "qiv_asg_probe.hpp"

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/log.h>
#include <android/native_activity.h>
#include <android/native_window.h>
#include <vulkan/vulkan.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <errno.h>
#include <fcntl.h>
#include <string>
#include <sys/ioctl.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

constexpr const char* kTag = "QivVkTestApk";

struct AppState {
    ANativeActivity* activity = nullptr;
    ANativeWindow* window = nullptr;
    std::string probe_mode;
    uint32_t target_cb = 0u;
    int hold_ms = 6000;
    bool probe_finished = false;
    bool flood_started = false;
    std::atomic<bool> running{false};
    std::thread render_thread;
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

void run_quota_flood_worker(AppState* st) {
    // Allow Android's initial DecorView/HWUI RenderThread setup to settle before flooding.
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    const unsigned my_uid = static_cast<unsigned>(::getuid());
    std::vector<int> held_fds;
    held_fds.reserve(32u);

    int refused_errno = 0;
    uint32_t total_refusals = 0u;
    uint32_t unexpected_ok = 0u;

    for (uint32_t i = 0u; i < 64u && st->running.load(std::memory_order_acquire); ++i) {
        const int fd = ::open("/dev/qiv_asg", O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            refused_errno = errno;
            break;
        }
        qiv::probe::ProbeAsgCreateCtxIoctl req{};
        req.flags = 0u;
        if (::ioctl(fd, qiv::probe::kAsgIoctlCreateCtx, &req) == 0) {
            held_fds.push_back(fd);
            continue;
        }
        refused_errno = errno;
        (void)::close(fd);
        if (refused_errno == EMFILE) {
            ++total_refusals;
        }
        break;
    }

    __android_log_print(
        ANDROID_LOG_INFO, kTag,
        "QIV_PROBE_QUOTA_SATURATED uid=%u created=%zu refused_errno=%d",
        my_uid,
        held_fds.size(),
        refused_errno);

    const int clamp_ms = (st->hold_ms < 500) ? 500 : ((st->hold_ms > 30000) ? 30000 : st->hold_ms);
    const auto end_time = std::chrono::steady_clock::now() + std::chrono::milliseconds(clamp_ms);
    while (st->running.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < end_time) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (!st->running.load(std::memory_order_acquire)) {
            break;
        }
        const int probe_fd = ::open("/dev/qiv_asg", O_RDWR | O_CLOEXEC);
        if (probe_fd < 0) {
            continue;
        }
        qiv::probe::ProbeAsgCreateCtxIoctl req{};
        req.flags = 0u;
        if (::ioctl(probe_fd, qiv::probe::kAsgIoctlCreateCtx, &req) == 0) {
            ++unexpected_ok;
        } else if (errno == EMFILE) {
            ++total_refusals;
        }
        (void)::close(probe_fd);
    }

    for (int fd : held_fds) {
        (void)::close(fd);
    }
    held_fds.clear();

    __android_log_print(
        ANDROID_LOG_INFO, kTag,
        "QIV_PROBE_QUOTA_DONE uid=%u created_refused_errno=%d total_refusals=%u unexpected_ok=%u",
        my_uid,
        refused_errno,
        total_refusals,
        unexpected_ok);
}

bool probe_android_vulkan_icd() {
    uint32_t api_ver = 0u;
    if (vkEnumerateInstanceVersion(&api_ver) != VK_SUCCESS) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "vkEnumerateInstanceVersion failed");
        return false;
    }

    VkApplicationInfo app_info{};
    app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app_info.pApplicationName = "QivVkTestApk";
    app_info.apiVersion = VK_API_VERSION_1_3;

    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &app_info;

    VkInstance inst = VK_NULL_HANDLE;
    if (vkCreateInstance(&ci, nullptr, &inst) != VK_SUCCESS || inst == VK_NULL_HANDLE) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "vkCreateInstance failed");
        return false;
    }

    uint32_t pd_count = 0u;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    bool ok = false;
    if (vkEnumeratePhysicalDevices(inst, &pd_count, nullptr) == VK_SUCCESS && pd_count >= 1u) {
        uint32_t one = 1u;
        if (vkEnumeratePhysicalDevices(inst, &one, &pd) == VK_SUCCESS && pd != VK_NULL_HANDLE) {
            VkPhysicalDeviceProperties props{};
            VkPhysicalDeviceFeatures feats{};
            vkGetPhysicalDeviceProperties(pd, &props);
            vkGetPhysicalDeviceFeatures(pd, &feats);
            __android_log_print(
                ANDROID_LOG_INFO, kTag,
                "QIV_VK_TEST_ICD_OK device=%s api=%u.%u etc2=%u astc=%u",
                props.deviceName,
                VK_API_VERSION_MAJOR(props.apiVersion),
                VK_API_VERSION_MINOR(props.apiVersion),
                static_cast<unsigned>(feats.textureCompressionETC2),
                static_cast<unsigned>(feats.textureCompressionASTC_LDR));
            ok = (feats.textureCompressionETC2 == VK_TRUE) &&
                 (feats.textureCompressionASTC_LDR == VK_TRUE);
        }
    }

    vkDestroyInstance(inst, nullptr);
    return ok;
}

void upload_astc_test_texture() {
    // 16x16 ASTC 4x4 LDR void-extent blocks -> routed to host GPU TextureTranscoder (BC7).
    constexpr uint32_t kGlCompressedRgbaAstc4x4Khr = 0x93B0u;
    std::array<uint8_t, 16u * 16u> blocks{};
    for (size_t i = 0u; i < 16u; ++i) {
        uint8_t* b = blocks.data() + i * 16u;
        b[0] = 0xFCu; b[1] = 0xFDu;
        for (size_t j = 2u; j < 8u; ++j) { b[j] = 0xFFu; }
        b[8] = 0xFFu; b[9] = 0xFFu;   // R = 255
        b[10] = 0x80u; b[11] = 0x80u; // G = 128
        b[12] = 0x10u; b[13] = 0x10u; // B = 16
        b[14] = 0xFFu; b[15] = 0xFFu; // A = 255
    }
    GLuint tex = 0u;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glCompressedTexImage2D(
        GL_TEXTURE_2D, 0, kGlCompressedRgbaAstc4x4Khr, 16, 16, 0,
        static_cast<GLsizei>(blocks.size()), blocks.data());
    glDeleteTextures(1, &tex);
}

void render_loop(AppState* st) {
    const bool vk_ok = probe_android_vulkan_icd();

    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (dpy == EGL_NO_DISPLAY || eglInitialize(dpy, nullptr, nullptr) == EGL_FALSE) {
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
    if (eglChooseConfig(dpy, cfg_attrs, &cfg, 1, &num_cfg) == EGL_FALSE || num_cfg < 1) {
        return;
    }
    EGLSurface surf = eglCreateWindowSurface(dpy, cfg, st->window, nullptr);
    const EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (surf == EGL_NO_SURFACE || ctx == EGL_NO_CONTEXT ||
        eglMakeCurrent(dpy, surf, surf, ctx) == EGL_FALSE) {
        return;
    }

    upload_astc_test_texture();
    __android_log_print(ANDROID_LOG_INFO, kTag, "QIV_VK_TEST_READY vk_icd=%d", vk_ok ? 1 : 0);

    while (st->running.load(std::memory_order_acquire)) {
        EGLint w = 0, h = 0;
        eglQuerySurface(dpy, surf, EGL_WIDTH, &w);
        eglQuerySurface(dpy, surf, EGL_HEIGHT, &h);
        if (w <= 0 || h <= 0) {
            usleep(16000);
            continue;
        }
        glViewport(0, 0, w, h);
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, w / 2, h);
        glClearColor(1.0f, 0.45f, 0.0f, 1.0f); // Bright Orange left
        glClear(GL_COLOR_BUFFER_BIT);
        glScissor(w / 2, 0, w - w / 2, h);
        glClearColor(0.0f, 0.85f, 0.65f, 1.0f); // Teal right
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
        eglSwapBuffers(dpy, surf);
        usleep(16000);
    }

    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(dpy, ctx);
    eglDestroySurface(dpy, surf);
    eglTerminate(dpy);
}

void on_window_created(ANativeActivity* activity, ANativeWindow* window) {
    auto* st = static_cast<AppState*>(activity->instance);
    if (st == nullptr || st->probe_finished) {
        return;
    }
    if (st->probe_mode == "asg_quota_flood") {
        if (!st->flood_started) {
            st->flood_started = true;
            st->running.store(true, std::memory_order_release);
            st->render_thread = std::thread(run_quota_flood_worker, st);
        }
        return;
    }
    st->window = window;
    st->running.store(true, std::memory_order_release);
    st->render_thread = std::thread(render_loop, st);
}

void on_window_destroyed(ANativeActivity* activity, ANativeWindow* /*window*/) {
    auto* st = static_cast<AppState*>(activity->instance);
    if (st == nullptr) {
        return;
    }
    if (st->probe_mode == "asg_quota_flood") {
        // Keep quota flood contexts held while a second app takes foreground on top.
        st->window = nullptr;
        return;
    }
    st->running.store(false, std::memory_order_release);
    if (st->render_thread.joinable()) {
        st->render_thread.join();
    }
    st->window = nullptr;
}

void on_destroy(ANativeActivity* activity) {
    auto* st = static_cast<AppState*>(activity->instance);
    if (st != nullptr) {
        st->running.store(false, std::memory_order_release);
        if (st->render_thread.joinable()) {
            st->render_thread.join();
        }
        st->window = nullptr;
        delete st;
        activity->instance = nullptr;
    }
}

} // namespace

extern "C" void ANativeActivity_onCreate(
    ANativeActivity* activity,
    void* /*savedState*/,
    size_t /*savedStateSize*/) {
    auto* st = new AppState{};
    st->activity = activity;
    st->probe_mode = query_string_extra(activity, "probe_mode");
    st->target_cb = static_cast<uint32_t>(query_int_extra(activity, "target_cb", 0));
    st->hold_ms = query_int_extra(activity, "hold_ms", 6000);
    activity->instance = st;
    activity->callbacks->onNativeWindowCreated = on_window_created;
    activity->callbacks->onNativeWindowDestroyed = on_window_destroyed;
    activity->callbacks->onDestroy = on_destroy;

    if (st->probe_mode == "cross_uid_cb") {
        st->probe_finished = true;
        const auto res = qiv::probe::run_cross_uid_cb_probe(st->target_cb);
        __android_log_print(
            ANDROID_LOG_INFO, kTag,
            "QIV_PROBE_CROSS_UID uid=%u target_cb=%u transport_ok=%d "
            "old_open=%d zero_open=%d read=%d read_nz=%u update=%d post=%d "
            "strike3_open=%d strike3_killed=%d vk_hs=%d vk_bind=%d vk_poisoned=%d",
            static_cast<unsigned>(::getuid()),
            st->target_cb,
            res.transport_ok ? 1 : 0,
            static_cast<int>(res.old_open_rc),
            static_cast<int>(res.zero_open_rc),
            static_cast<int>(res.read_rc),
            res.read_nonzero_bytes,
            static_cast<int>(res.update_rc),
            static_cast<int>(res.post_rc),
            static_cast<int>(res.strike3_open_rc),
            res.strike3_killed ? 1 : 0,
            static_cast<int>(res.vk_hs_rc),
            static_cast<int>(res.vk_bind_rc),
            res.vk_poisoned ? 1 : 0);
        ANativeActivity_finish(activity);
    }
}
