// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Minimal x86_64 NativeActivity APK for QivPlayer Phase 4 / 7A.5 Gates (zero external glue deps):
//   1. Default mode: renders a recognizable solid cyan/magenta split ES 3.0 frame via libEGL_qiv + libGLESv2_qiv.
//   2. Intent extra `alloc_mb` (e.g. --ei alloc_mb 128): dirties N MiB and exits cleanly
//      so host QivBalloonDevice reclaim drops Windows PrivateUsage by >= 64 MiB.
//   3. Intent extra `probe_mode`:
//        - `draw_hold`: renders cyan/magenta split frame once and keeps EGLSurface/ColorBuffer alive
//          without redrawing until window destroy (Phase 7A.5 W1 cross-uid isolation Test 1).
//        - `draw_loop`: continuously renders animating cyan/magenta frames so compositor frame counter
//          advances while another app saturates its ASG quota or runs hostile Vulkan lifetimes.
//        - `draw_loop_translucent`: translucent RGBA_8888 continuous loop on TranslucentNativeActivity
//          so SurfaceFlinger alpha-composites this app over a Vulkan client underneath (W2 S2.11 Test 2).
//        - `vk_submit_rate`: dynamically loads libvulkan.so and times N vkQueueSubmit+vkWaitForFences
//          iterations to prove shared-queue stall isolation (W2 S2.11 Test 4).
//        - `audio_raw_denied`: attempts open("/dev/qiv_audio", O_WRONLY) as an app and logs uid/fd/errno
//          to prove non-audio apps cannot open the raw audio device node (W3 S3.1 / #12).

#define VK_NO_PROTOTYPES
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/log.h>
#include <android/native_activity.h>
#include <android/native_window.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <dlfcn.h>
#include <fcntl.h>
#include <string>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <vector>

namespace {

constexpr const char* kLogTag = "QivTestApk";

struct AppState {
    std::string probe_mode;
    int alloc_mb = 0;
    int submit_count = 60;
    bool translucent = false;
    bool probe_finished = false;

    // Persistent EGL state for `draw_hold` mode.
    EGLDisplay hold_display = EGL_NO_DISPLAY;
    EGLSurface hold_surface = EGL_NO_SURFACE;
    EGLContext hold_context = EGL_NO_CONTEXT;

    // Continuous render loop state for `draw_loop` / `draw_loop_translucent` modes.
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

void draw_split_cyan_magenta(int w, int h, int bar_phase, float alpha = 1.0f) noexcept {
    glViewport(0, 0, w, h);
    glEnable(GL_SCISSOR_TEST);
    glScissor(0, 0, w / 2, h);
    glClearColor(0.0f, 1.0f, 1.0f, alpha);
    glClear(GL_COLOR_BUFFER_BIT);
    glScissor(w / 2, 0, w - w / 2, h);
    glClearColor(1.0f, 0.0f, 1.0f, alpha);
    glClear(GL_COLOR_BUFFER_BIT);
    if (bar_phase >= 0 && h >= 32) {
        const int bar_h = 8;
        const int bar_y = (bar_phase * 13) % (h - bar_h);
        glScissor(0, bar_y, w, bar_h);
        glClearColor(1.0f, 1.0f, 0.0f, alpha);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    glDisable(GL_SCISSOR_TEST);
}

void run_audio_raw_denied_probe() {
    const unsigned my_uid = static_cast<unsigned>(::getuid());
    errno = 0;
    const int fd = ::open("/dev/qiv_audio", O_WRONLY | O_CLOEXEC);
    const int err = (fd < 0) ? errno : 0;
    if (fd >= 0) {
        ::close(fd);
    }
    __android_log_print(
        ANDROID_LOG_INFO, kLogTag,
        "QIV_PROBE_AUDIO_RAW uid=%u fd=%d errno=%d",
        my_uid, fd, err);
}

void run_vk_submit_rate(int requested_submits) {
    const unsigned my_uid = static_cast<unsigned>(::getuid());
    const int submit_count = std::clamp(requested_submits, 10, 500);
    uint32_t errors = 0u;
    int64_t elapsed_ms = 0;
    int64_t max_ms = 0;
    int64_t rate_hz = 0;
    int completed = 0;

    void* vk_lib = ::dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    auto gipa = (vk_lib != nullptr)
                    ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(::dlsym(vk_lib, "vkGetInstanceProcAddr"))
                    : nullptr;
    if (gipa == nullptr) {
        __android_log_print(
            ANDROID_LOG_ERROR, kLogTag,
            "QIV_TEST_VK_SUBMIT_RATE uid=%u submits=0 elapsed_ms=0 max_ms=0 rate_hz=0 errors=1",
            my_uid);
        if (vk_lib != nullptr) {
            (void)::dlclose(vk_lib);
        }
        return;
    }

    auto load_inst = [&](VkInstance inst, const char* name, auto& fn) -> bool {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(gipa(inst, name));
        return fn != nullptr;
    };
    PFN_vkCreateInstance p_create_inst = nullptr;
    PFN_vkDestroyInstance p_destroy_inst = nullptr;
    PFN_vkEnumeratePhysicalDevices p_enum_pd = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties p_get_mem_props = nullptr;
    PFN_vkCreateDevice p_create_dev = nullptr;
    PFN_vkGetDeviceProcAddr p_gdpa = nullptr;

    VkInstance inst = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;

    PFN_vkDestroyDevice p_destroy_dev = nullptr;
    PFN_vkGetDeviceQueue p_get_queue = nullptr;
    PFN_vkDeviceWaitIdle p_dev_wait_idle = nullptr;
    PFN_vkCreateBuffer p_create_buf = nullptr;
    PFN_vkDestroyBuffer p_destroy_buf = nullptr;
    PFN_vkGetBufferMemoryRequirements p_get_buf_req = nullptr;
    PFN_vkAllocateMemory p_alloc_mem = nullptr;
    PFN_vkFreeMemory p_free_mem = nullptr;
    PFN_vkBindBufferMemory p_bind_buf = nullptr;
    PFN_vkCreateCommandPool p_create_pool = nullptr;
    PFN_vkDestroyCommandPool p_destroy_pool = nullptr;
    PFN_vkAllocateCommandBuffers p_alloc_cbs = nullptr;
    PFN_vkBeginCommandBuffer p_begin_cb = nullptr;
    PFN_vkEndCommandBuffer p_end_cb = nullptr;
    PFN_vkCmdFillBuffer p_cmd_fill = nullptr;
    PFN_vkCreateFence p_create_fence = nullptr;
    PFN_vkDestroyFence p_destroy_fence = nullptr;
    PFN_vkWaitForFences p_wait_fences = nullptr;
    PFN_vkResetFences p_reset_fences = nullptr;
    PFN_vkQueueSubmit p_queue_submit = nullptr;

    do {
        if (!load_inst(VK_NULL_HANDLE, "vkCreateInstance", p_create_inst)) {
            ++errors;
            break;
        }
        VkApplicationInfo app_info{};
        app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app_info.pApplicationName = "QivTestApk";
        app_info.apiVersion = VK_API_VERSION_1_2;
        VkInstanceCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ici.pApplicationInfo = &app_info;
        if (p_create_inst(&ici, nullptr, &inst) != VK_SUCCESS || inst == VK_NULL_HANDLE) {
            ++errors;
            break;
        }
        if (!load_inst(inst, "vkDestroyInstance", p_destroy_inst) ||
            !load_inst(inst, "vkEnumeratePhysicalDevices", p_enum_pd) ||
            !load_inst(inst, "vkGetPhysicalDeviceMemoryProperties", p_get_mem_props) ||
            !load_inst(inst, "vkCreateDevice", p_create_dev) ||
            !load_inst(inst, "vkGetDeviceProcAddr", p_gdpa)) {
            ++errors;
            break;
        }

        uint32_t pd_count = 0u;
        VkPhysicalDevice pd = VK_NULL_HANDLE;
        if (p_enum_pd(inst, &pd_count, nullptr) != VK_SUCCESS || pd_count == 0u) {
            ++errors;
            break;
        }
        uint32_t one = 1u;
        if (p_enum_pd(inst, &one, &pd) != VK_SUCCESS || pd == VK_NULL_HANDLE) {
            ++errors;
            break;
        }
        VkPhysicalDeviceMemoryProperties mem_props{};
        p_get_mem_props(pd, &mem_props);

        const float q_prio = 1.0f;
        VkDeviceQueueCreateInfo qci{};
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = 0u;
        qci.queueCount = 1u;
        qci.pQueuePriorities = &q_prio;
        VkDeviceCreateInfo dci{};
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.queueCreateInfoCount = 1u;
        dci.pQueueCreateInfos = &qci;
        if (p_create_dev(pd, &dci, nullptr, &dev) != VK_SUCCESS || dev == VK_NULL_HANDLE) {
            ++errors;
            break;
        }

        auto load_dev = [&](const char* name, auto& fn) -> bool {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(p_gdpa(dev, name));
            return fn != nullptr;
        };
        if (!load_dev("vkDestroyDevice", p_destroy_dev) ||
            !load_dev("vkGetDeviceQueue", p_get_queue) ||
            !load_dev("vkDeviceWaitIdle", p_dev_wait_idle) ||
            !load_dev("vkCreateBuffer", p_create_buf) ||
            !load_dev("vkDestroyBuffer", p_destroy_buf) ||
            !load_dev("vkGetBufferMemoryRequirements", p_get_buf_req) ||
            !load_dev("vkAllocateMemory", p_alloc_mem) ||
            !load_dev("vkFreeMemory", p_free_mem) ||
            !load_dev("vkBindBufferMemory", p_bind_buf) ||
            !load_dev("vkCreateCommandPool", p_create_pool) ||
            !load_dev("vkDestroyCommandPool", p_destroy_pool) ||
            !load_dev("vkAllocateCommandBuffers", p_alloc_cbs) ||
            !load_dev("vkBeginCommandBuffer", p_begin_cb) ||
            !load_dev("vkEndCommandBuffer", p_end_cb) ||
            !load_dev("vkCmdFillBuffer", p_cmd_fill) ||
            !load_dev("vkCreateFence", p_create_fence) ||
            !load_dev("vkDestroyFence", p_destroy_fence) ||
            !load_dev("vkWaitForFences", p_wait_fences) ||
            !load_dev("vkResetFences", p_reset_fences) ||
            !load_dev("vkQueueSubmit", p_queue_submit)) {
            ++errors;
            break;
        }

        VkQueue queue = VK_NULL_HANDLE;
        p_get_queue(dev, 0u, 0u, &queue);

        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = 4096ULL;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (p_create_buf(dev, &bci, nullptr, &buf) != VK_SUCCESS) {
            ++errors;
            break;
        }
        VkMemoryRequirements req{};
        p_get_buf_req(dev, buf, &req);
        uint32_t mem_idx = UINT32_MAX;
        for (uint32_t i = 0u; i < mem_props.memoryTypeCount; ++i) {
            if ((req.memoryTypeBits & (1u << i)) != 0u) {
                mem_idx = i;
                break;
            }
        }
        if (mem_idx == UINT32_MAX) {
            ++errors;
            break;
        }
        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = std::max<VkDeviceSize>(req.size, 4096ULL);
        mai.memoryTypeIndex = mem_idx;
        if (p_alloc_mem(dev, &mai, nullptr, &mem) != VK_SUCCESS ||
            p_bind_buf(dev, buf, mem, 0ULL) != VK_SUCCESS) {
            ++errors;
            break;
        }

        VkCommandPoolCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpci.queueFamilyIndex = 0u;
        if (p_create_pool(dev, &cpci, nullptr, &pool) != VK_SUCCESS) {
            ++errors;
            break;
        }
        VkCommandBufferAllocateInfo cbai{};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1u;
        VkCommandBuffer cb = VK_NULL_HANDLE;
        if (p_alloc_cbs(dev, &cbai, &cb) != VK_SUCCESS) {
            ++errors;
            break;
        }
        VkCommandBufferBeginInfo cbbi{};
        cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        cbbi.flags = 0u;
        if (p_begin_cb(cb, &cbbi) != VK_SUCCESS) {
            ++errors;
            break;
        }
        p_cmd_fill(cb, buf, 0ULL, 4096ULL, 0x12345678u);
        if (p_end_cb(cb) != VK_SUCCESS) {
            ++errors;
            break;
        }

        VkFenceCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (p_create_fence(dev, &fci, nullptr, &fence) != VK_SUCCESS) {
            ++errors;
            break;
        }

        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1u;
        si.pCommandBuffers = &cb;

        constexpr uint64_t kWaitNs = 5'000'000'000ULL;
        for (int w = 0; w < 5; ++w) {
            if (p_queue_submit(queue, 1u, &si, fence) != VK_SUCCESS ||
                p_wait_fences(dev, 1u, &fence, VK_TRUE, kWaitNs) != VK_SUCCESS ||
                p_reset_fences(dev, 1u, &fence) != VK_SUCCESS) {
                ++errors;
                break;
            }
        }
        if (errors != 0u) {
            break;
        }

        const auto t_start = std::chrono::steady_clock::now();
        int64_t max_us = 0;
        for (int i = 0; i < submit_count; ++i) {
            const auto s0 = std::chrono::steady_clock::now();
            const VkResult r_sub = p_queue_submit(queue, 1u, &si, fence);
            const VkResult r_wait = (r_sub == VK_SUCCESS)
                                        ? p_wait_fences(dev, 1u, &fence, VK_TRUE, kWaitNs)
                                        : r_sub;
            const VkResult r_rst = (r_wait == VK_SUCCESS)
                                       ? p_reset_fences(dev, 1u, &fence)
                                       : r_wait;
            const auto s1 = std::chrono::steady_clock::now();
            const int64_t us = std::chrono::duration_cast<std::chrono::microseconds>(s1 - s0).count();
            max_us = std::max(max_us, us);
            if (r_rst != VK_SUCCESS) {
                ++errors;
                break;
            }
            ++completed;
        }
        const auto t_end = std::chrono::steady_clock::now();
        const int64_t total_us =
            std::chrono::duration_cast<std::chrono::microseconds>(t_end - t_start).count();
        elapsed_ms = std::max<int64_t>(1, total_us / 1000);
        max_ms = (max_us + 500) / 1000;
        rate_hz = (total_us > 0) ? ((static_cast<int64_t>(completed) * 1'000'000LL) / total_us) : 0;
    } while (false);

    if (dev != VK_NULL_HANDLE) {
        if (p_dev_wait_idle != nullptr) {
            (void)p_dev_wait_idle(dev);
        }
        if (fence != VK_NULL_HANDLE && p_destroy_fence != nullptr) {
            p_destroy_fence(dev, fence, nullptr);
        }
        if (pool != VK_NULL_HANDLE && p_destroy_pool != nullptr) {
            p_destroy_pool(dev, pool, nullptr);
        }
        if (buf != VK_NULL_HANDLE && p_destroy_buf != nullptr) {
            p_destroy_buf(dev, buf, nullptr);
        }
        if (mem != VK_NULL_HANDLE && p_free_mem != nullptr) {
            p_free_mem(dev, mem, nullptr);
        }
        if (p_destroy_dev != nullptr) {
            p_destroy_dev(dev, nullptr);
        }
    }
    if (inst != VK_NULL_HANDLE && p_destroy_inst != nullptr) {
        p_destroy_inst(inst, nullptr);
    }
    if (vk_lib != nullptr) {
        (void)::dlclose(vk_lib);
    }

    __android_log_print(
        ANDROID_LOG_INFO, kLogTag,
        "QIV_TEST_VK_SUBMIT_RATE uid=%u submits=%d elapsed_ms=%lld max_ms=%lld rate_hz=%lld errors=%u",
        my_uid,
        completed,
        static_cast<long long>(elapsed_ms),
        static_cast<long long>(max_ms),
        static_cast<long long>(rate_hz),
        errors);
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
    if (st->translucent && st->loop_window != nullptr) {
        (void)ANativeWindow_setBuffersGeometry(st->loop_window, 0, 0, WINDOW_FORMAT_RGBA_8888);
    }
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLSurface surface = EGL_NO_SURFACE;
    EGLContext context = EGL_NO_CONTEXT;
    if (!create_egl_window_context(st->loop_window, display, surface, context)) {
        return;
    }
    const int init_w = ANativeWindow_getWidth(st->loop_window);
    const int init_h = ANativeWindow_getHeight(st->loop_window);
    __android_log_print(ANDROID_LOG_INFO, kLogTag, "QIV_TEST_APK_READY width=%d height=%d", init_w, init_h);

    const float clear_alpha = st->translucent ? 0.35f : 1.0f;
    const useconds_t sleep_us = st->translucent ? 16000u : 25000u;
    int frame = 0;
    auto last_swap = std::chrono::steady_clock::now();
    bool has_last_swap = false;
    int win_frames = 0;
    int64_t win_max_us = 0;
    int64_t win_sum_us = 0;

    while (st->loop_running.load(std::memory_order_acquire)) {
        EGLint w = 0;
        EGLint h = 0;
        eglQuerySurface(display, surface, EGL_WIDTH, &w);
        eglQuerySurface(display, surface, EGL_HEIGHT, &h);
        if (w <= 0 || h <= 0) {
            usleep(16000);
            continue;
        }
        draw_split_cyan_magenta(w, h, frame++, clear_alpha);
        eglSwapBuffers(display, surface);
        const auto now = std::chrono::steady_clock::now();
        if (has_last_swap && frame > 5) {
            const int64_t dt_us =
                std::chrono::duration_cast<std::chrono::microseconds>(now - last_swap).count();
            win_max_us = std::max(win_max_us, dt_us);
            win_sum_us += dt_us;
            ++win_frames;
            if (win_frames >= 15) {
                const int64_t max_ms = (win_max_us + 500) / 1000;
                const int64_t avg_ms = ((win_sum_us / win_frames) + 500) / 1000;
                __android_log_print(
                    ANDROID_LOG_INFO, kLogTag,
                    "QIV_TEST_APK_LOOP_STATS frames=%d win_frames=%d max_ms=%lld avg_ms=%lld",
                    frame,
                    win_frames,
                    static_cast<long long>(max_ms),
                    static_cast<long long>(avg_ms));
                win_frames = 0;
                win_max_us = 0;
                win_sum_us = 0;
            }
        }
        last_swap = now;
        has_last_swap = true;
        usleep(sleep_us);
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
    if (st->probe_finished) {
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

    if (st->probe_mode == "draw_loop" || st->probe_mode == "draw_loop_translucent") {
        stop_active_modes(st);
        st->translucent = (st->probe_mode == "draw_loop_translucent");
        __android_log_print(
            ANDROID_LOG_INFO, kLogTag,
            "QIV_TEST_APK_OWNER uid=%u pid=%d mode=%s",
            static_cast<unsigned>(::getuid()),
            static_cast<int>(::getpid()),
            st->probe_mode.c_str());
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
    st->submit_count = query_int_extra(activity, "submit_count", 60);
    activity->instance = st;
    activity->callbacks->onNativeWindowCreated = on_native_window_created;
    activity->callbacks->onNativeWindowDestroyed = on_native_window_destroyed;
    activity->callbacks->onDestroy = on_destroy;

    if (st->probe_mode == "vk_submit_rate") {
        st->probe_finished = true;
        run_vk_submit_rate(st->submit_count);
        ANativeActivity_finish(activity);
    } else if (st->probe_mode == "audio_raw_denied") {
        st->probe_finished = true;
        run_audio_raw_denied_probe();
        ANativeActivity_finish(activity);
    }
}
