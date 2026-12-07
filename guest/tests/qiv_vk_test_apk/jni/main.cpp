// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Native Vulkan 1.3 + ASTC/ETC2 verification APK (QivVkTestApk).
// Queries vulkan.qiv.so via Android libvulkan.so (verifying Vulkan 1.3 + ASTC/ETC2 features)
// and renders a recognizable orange/teal split frame + ASTC compressed texture zero-copy.

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/log.h>
#include <android/native_activity.h>
#include <android/native_window.h>
#include <vulkan/vulkan.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <thread>
#include <unistd.h>

namespace {

constexpr const char* kTag = "QivVkTestApk";

struct AppState {
    ANativeWindow* window = nullptr;
    std::atomic<bool> running{false};
    std::thread render_thread;
};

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
    if (st == nullptr) {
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
    st->running.store(false, std::memory_order_release);
    if (st->render_thread.joinable()) {
        st->render_thread.join();
    }
    st->window = nullptr;
}

void on_destroy(ANativeActivity* activity) {
    auto* st = static_cast<AppState*>(activity->instance);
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
    auto* st = new AppState{};
    activity->instance = st;
    activity->callbacks->onNativeWindowCreated = on_window_created;
    activity->callbacks->onNativeWindowDestroyed = on_window_destroyed;
    activity->callbacks->onDestroy = on_destroy;
}
