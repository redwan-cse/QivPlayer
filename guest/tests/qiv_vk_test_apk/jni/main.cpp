// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Native Vulkan + ASTC/ETC2 verification APK (QivVkTestApk), extended with
// Phase 7A.5 probe modes (`cross_uid_cb`, `asg_quota_flood`, `vk_hostile_lifetimes`,
// `vk_timeline_park`).
// Default mode (no `probe_mode` extra): queries vulkan.qiv.so via Android libvulkan.so
// (verifying honest Vulkan API version + ASTC/ETC2 features) and renders an orange/teal split frame.

#include "qiv_asg_probe.hpp"

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/log.h>
#include <android/native_activity.h>
#include <android/native_window.h>
#include <vulkan/vulkan.h>

#include <algorithm>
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
    int duration_ms = 60000;
    bool probe_finished = false;
    bool worker_started = false;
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

uint32_t find_vk_memory_type(
    const VkPhysicalDeviceMemoryProperties& props,
    uint32_t type_bits,
    VkMemoryPropertyFlags preferred) noexcept {
    for (uint32_t i = 0u; i < props.memoryTypeCount; ++i) {
        if ((type_bits & (1u << i)) != 0u &&
            (props.memoryTypes[i].propertyFlags & preferred) == preferred) {
            return i;
        }
    }
    for (uint32_t i = 0u; i < props.memoryTypeCount; ++i) {
        if ((type_bits & (1u << i)) != 0u) {
            return i;
        }
    }
    return UINT32_MAX;
}

void run_vk_hostile_lifetimes_worker(AppState* st) {
    // Allow DecorView/HWUI setup to settle before stressing Vulkan lifetimes.
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    const unsigned my_uid = static_cast<unsigned>(::getuid());
    const int clamp_ms = std::clamp(st->duration_ms, 5000, 120000);
    __android_log_print(
        ANDROID_LOG_INFO, kTag,
        "QIV_VK_HOSTILE_STARTED uid=%u duration_ms=%d",
        my_uid,
        clamp_ms);

    VkInstance inst = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    uint32_t iters = 0u;
    uint32_t errors = 0u;
    const auto t0 = std::chrono::steady_clock::now();

    do {
        VkApplicationInfo app_info{};
        app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app_info.pApplicationName = "QivVkHostileLifetimes";
        app_info.apiVersion = VK_API_VERSION_1_2;
        VkInstanceCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ici.pApplicationInfo = &app_info;
        if (vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS || inst == VK_NULL_HANDLE) {
            __android_log_print(ANDROID_LOG_ERROR, kTag, "hostile: vkCreateInstance failed");
            ++errors;
            break;
        }

        uint32_t pd_count = 0u;
        VkPhysicalDevice pd = VK_NULL_HANDLE;
        if (vkEnumeratePhysicalDevices(inst, &pd_count, nullptr) != VK_SUCCESS || pd_count == 0u) {
            __android_log_print(ANDROID_LOG_ERROR, kTag, "hostile: no physical devices");
            ++errors;
            break;
        }
        uint32_t one = 1u;
        if (vkEnumeratePhysicalDevices(inst, &one, &pd) != VK_SUCCESS || pd == VK_NULL_HANDLE) {
            ++errors;
            break;
        }
        VkPhysicalDeviceMemoryProperties mem_props{};
        vkGetPhysicalDeviceMemoryProperties(pd, &mem_props);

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
        if (vkCreateDevice(pd, &dci, nullptr, &dev) != VK_SUCCESS || dev == VK_NULL_HANDLE) {
            __android_log_print(ANDROID_LOG_ERROR, kTag, "hostile: vkCreateDevice failed");
            ++errors;
            break;
        }
        VkQueue queue = VK_NULL_HANDLE;
        vkGetDeviceQueue(dev, 0u, 0u, &queue);

        VkCommandPoolCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpci.queueFamilyIndex = 0u;
        if (vkCreateCommandPool(dev, &cpci, nullptr, &cmd_pool) != VK_SUCCESS) {
            __android_log_print(ANDROID_LOG_ERROR, kTag, "hostile: vkCreateCommandPool failed");
            ++errors;
            break;
        }

        constexpr uint32_t kBatch = 4u;
        constexpr VkDeviceSize kBufSize = 4096ULL;
        const auto deadline = t0 + std::chrono::milliseconds(clamp_ms);
        auto next_tick = t0 + std::chrono::seconds(5);
        uint32_t batches = 0u;

        while (st->running.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline) {
            std::array<VkCommandBuffer, kBatch> cbs{};
            VkCommandBufferAllocateInfo cbai{};
            cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            cbai.commandPool = cmd_pool;
            cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cbai.commandBufferCount = kBatch;
            if (const VkResult r = vkAllocateCommandBuffers(dev, &cbai, cbs.data()); r != VK_SUCCESS) {
                __android_log_print(
                    ANDROID_LOG_ERROR, kTag, "hostile: vkAllocateCommandBuffers rc=%d", static_cast<int>(r));
                ++errors;
                break;
            }

            uint32_t submitted_in_batch = 0u;
            for (uint32_t k = 0u; k < kBatch; ++k) {
                VkBuffer buf_src = VK_NULL_HANDLE;
                VkBuffer buf_dst = VK_NULL_HANDLE;
                VkDeviceMemory mem_src = VK_NULL_HANDLE;
                VkDeviceMemory mem_dst = VK_NULL_HANDLE;
                VkFence fence = VK_NULL_HANDLE;

                VkBufferCreateInfo src_ci{};
                src_ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
                src_ci.size = kBufSize;
                src_ci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                src_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

                VkBufferCreateInfo dst_ci{};
                dst_ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
                dst_ci.size = kBufSize;
                dst_ci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                dst_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

                VkResult step_rc = vkCreateBuffer(dev, &src_ci, nullptr, &buf_src);
                if (step_rc == VK_SUCCESS) {
                    step_rc = vkCreateBuffer(dev, &dst_ci, nullptr, &buf_dst);
                }
                VkMemoryRequirements req_src{};
                VkMemoryRequirements req_dst{};
                if (step_rc == VK_SUCCESS) {
                    vkGetBufferMemoryRequirements(dev, buf_src, &req_src);
                    vkGetBufferMemoryRequirements(dev, buf_dst, &req_dst);
                    const uint32_t idx_src = find_vk_memory_type(
                        mem_props, req_src.memoryTypeBits,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
                    const uint32_t idx_dst = find_vk_memory_type(
                        mem_props, req_dst.memoryTypeBits,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
                    if (idx_src == UINT32_MAX || idx_dst == UINT32_MAX) {
                        step_rc = VK_ERROR_OUT_OF_DEVICE_MEMORY;
                    } else {
                        VkMemoryAllocateInfo mai_src{};
                        mai_src.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
                        mai_src.allocationSize = std::max<VkDeviceSize>(req_src.size, kBufSize);
                        mai_src.memoryTypeIndex = idx_src;
                        VkMemoryAllocateInfo mai_dst{};
                        mai_dst.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
                        mai_dst.allocationSize = std::max<VkDeviceSize>(req_dst.size, kBufSize);
                        mai_dst.memoryTypeIndex = idx_dst;
                        step_rc = vkAllocateMemory(dev, &mai_src, nullptr, &mem_src);
                        if (step_rc == VK_SUCCESS) {
                            step_rc = vkAllocateMemory(dev, &mai_dst, nullptr, &mem_dst);
                        }
                    }
                }
                if (step_rc == VK_SUCCESS) {
                    step_rc = vkBindBufferMemory(dev, buf_src, mem_src, 0ULL);
                }
                if (step_rc == VK_SUCCESS) {
                    step_rc = vkBindBufferMemory(dev, buf_dst, mem_dst, 0ULL);
                }
                if (step_rc == VK_SUCCESS) {
                    VkCommandBufferBeginInfo bi{};
                    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
                    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                    step_rc = vkBeginCommandBuffer(cbs[k], &bi);
                }
                if (step_rc == VK_SUCCESS) {
                    vkCmdFillBuffer(cbs[k], buf_src, 0ULL, kBufSize, iters + 1u);
                    VkMemoryBarrier mb{};
                    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
                    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                    vkCmdPipelineBarrier(
                        cbs[k],
                        VK_PIPELINE_STAGE_TRANSFER_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT,
                        0u, 1u, &mb, 0u, nullptr, 0u, nullptr);
                    VkBufferCopy region{};
                    region.srcOffset = 0ULL;
                    region.dstOffset = 0ULL;
                    region.size = kBufSize;
                    vkCmdCopyBuffer(cbs[k], buf_src, buf_dst, 1u, &region);
                    step_rc = vkEndCommandBuffer(cbs[k]);
                }
                if (step_rc == VK_SUCCESS) {
                    VkFenceCreateInfo fci{};
                    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
                    step_rc = vkCreateFence(dev, &fci, nullptr, &fence);
                }
                if (step_rc == VK_SUCCESS) {
                    VkSubmitInfo si{};
                    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                    si.commandBufferCount = 1u;
                    si.pCommandBuffers = &cbs[k];
                    step_rc = vkQueueSubmit(queue, 1u, &si, fence);
                }

                // Hostile immediate destroys while submission is still in-flight (zero wait).
                if (buf_src != VK_NULL_HANDLE) vkDestroyBuffer(dev, buf_src, nullptr);
                if (buf_dst != VK_NULL_HANDLE) vkDestroyBuffer(dev, buf_dst, nullptr);
                if (mem_src != VK_NULL_HANDLE) vkFreeMemory(dev, mem_src, nullptr);
                if (mem_dst != VK_NULL_HANDLE) vkFreeMemory(dev, mem_dst, nullptr);
                if (fence != VK_NULL_HANDLE) vkDestroyFence(dev, fence, nullptr);

                if (step_rc != VK_SUCCESS) {
                    __android_log_print(
                        ANDROID_LOG_ERROR, kTag,
                        "hostile: iter=%u failed rc=%d", iters, static_cast<int>(step_rc));
                    ++errors;
                    break;
                }
                ++iters;
                ++submitted_in_batch;
            }

            // Free the entire batch of in-flight command buffers without waiting (exercises S2.4).
            vkFreeCommandBuffers(dev, cmd_pool, kBatch, cbs.data());
            if (errors != 0u) {
                break;
            }
            ++batches;
            if ((batches % 8u) == 0u && submitted_in_batch > 0u) {
                if (const VkResult r = vkResetCommandPool(dev, cmd_pool, 0u); r != VK_SUCCESS) {
                    __android_log_print(
                        ANDROID_LOG_ERROR, kTag, "hostile: vkResetCommandPool rc=%d", static_cast<int>(r));
                    ++errors;
                    break;
                }
            }

            const auto now = std::chrono::steady_clock::now();
            if (now >= next_tick) {
                const auto el_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - t0).count();
                __android_log_print(
                    ANDROID_LOG_INFO, kTag,
                    "QIV_VK_HOSTILE_TICK uid=%u iters=%u elapsed_ms=%lld errors=%u",
                    my_uid, iters, static_cast<long long>(el_ms), errors);
                next_tick = now + std::chrono::seconds(5);
            }
        }
    } while (false);

    if (dev != VK_NULL_HANDLE) {
        (void)vkDeviceWaitIdle(dev);
        if (cmd_pool != VK_NULL_HANDLE) {
            vkDestroyCommandPool(dev, cmd_pool, nullptr);
        }
        vkDestroyDevice(dev, nullptr);
    }
    if (inst != VK_NULL_HANDLE) {
        vkDestroyInstance(inst, nullptr);
    }

    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    __android_log_print(
        ANDROID_LOG_INFO, kTag,
        "QIV_VK_HOSTILE_DONE uid=%u iters=%u elapsed_ms=%lld errors=%u",
        my_uid,
        iters,
        static_cast<long long>(elapsed_ms),
        errors);
}

void run_vk_timeline_park_worker(AppState* st) {
    // Allow DecorView/HWUI setup to settle before parking a timeline wait.
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    const unsigned my_uid = static_cast<unsigned>(::getuid());
    const int clamp_ms = std::clamp(st->hold_ms, 1000, 60000);

    VkInstance inst = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkResult submit_rc = VK_ERROR_INITIALIZATION_FAILED;
    constexpr uint64_t kUnpromisedWaitVal = 99ULL;

    do {
        VkApplicationInfo app_info{};
        app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app_info.pApplicationName = "QivVkTimelinePark";
        app_info.apiVersion = VK_API_VERSION_1_2;
        VkInstanceCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ici.pApplicationInfo = &app_info;
        if (vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS || inst == VK_NULL_HANDLE) {
            break;
        }

        uint32_t pd_count = 0u;
        VkPhysicalDevice pd = VK_NULL_HANDLE;
        if (vkEnumeratePhysicalDevices(inst, &pd_count, nullptr) != VK_SUCCESS || pd_count == 0u) {
            break;
        }
        uint32_t one = 1u;
        if (vkEnumeratePhysicalDevices(inst, &one, &pd) != VK_SUCCESS || pd == VK_NULL_HANDLE) {
            break;
        }
        VkPhysicalDeviceMemoryProperties mem_props{};
        vkGetPhysicalDeviceMemoryProperties(pd, &mem_props);

        VkPhysicalDeviceVulkan12Features feat12{};
        feat12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        feat12.timelineSemaphore = VK_TRUE;

        const float q_prio = 1.0f;
        VkDeviceQueueCreateInfo qci{};
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = 0u;
        qci.queueCount = 1u;
        qci.pQueuePriorities = &q_prio;
        VkDeviceCreateInfo dci{};
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.pNext = &feat12;
        dci.queueCreateInfoCount = 1u;
        dci.pQueueCreateInfos = &qci;
        if (vkCreateDevice(pd, &dci, nullptr, &dev) != VK_SUCCESS || dev == VK_NULL_HANDLE) {
            break;
        }
        VkQueue queue = VK_NULL_HANDLE;
        vkGetDeviceQueue(dev, 0u, 0u, &queue);

        VkSemaphoreTypeCreateInfo stci{};
        stci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
        stci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        stci.initialValue = 0ULL;
        VkSemaphoreCreateInfo sci{};
        sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        sci.pNext = &stci;
        VkSemaphore tl_sem = VK_NULL_HANDLE;
        if (vkCreateSemaphore(dev, &sci, nullptr, &tl_sem) != VK_SUCCESS) {
            break;
        }

        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = 4096ULL;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VkBuffer buf = VK_NULL_HANDLE;
        if (vkCreateBuffer(dev, &bci, nullptr, &buf) != VK_SUCCESS) {
            break;
        }
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(dev, buf, &req);
        const uint32_t mem_idx = find_vk_memory_type(mem_props, req.memoryTypeBits, 0u);
        if (mem_idx == UINT32_MAX) {
            break;
        }
        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = std::max<VkDeviceSize>(req.size, 4096ULL);
        mai.memoryTypeIndex = mem_idx;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        if (vkAllocateMemory(dev, &mai, nullptr, &mem) != VK_SUCCESS ||
            vkBindBufferMemory(dev, buf, mem, 0ULL) != VK_SUCCESS) {
            break;
        }

        VkCommandPoolCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpci.queueFamilyIndex = 0u;
        VkCommandPool pool = VK_NULL_HANDLE;
        if (vkCreateCommandPool(dev, &cpci, nullptr, &pool) != VK_SUCCESS) {
            break;
        }
        VkCommandBufferAllocateInfo cbai{};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1u;
        VkCommandBuffer cb = VK_NULL_HANDLE;
        if (vkAllocateCommandBuffers(dev, &cbai, &cb) != VK_SUCCESS) {
            break;
        }
        VkCommandBufferBeginInfo cbbi{};
        cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        if (vkBeginCommandBuffer(cb, &cbbi) != VK_SUCCESS) {
            break;
        }
        vkCmdFillBuffer(cb, buf, 0ULL, 4096ULL, 0xCAFEBABEu);
        if (vkEndCommandBuffer(cb) != VK_SUCCESS) {
            break;
        }

        const uint64_t wait_val = kUnpromisedWaitVal;
        const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkTimelineSemaphoreSubmitInfo tlsi{};
        tlsi.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        tlsi.waitSemaphoreValueCount = 1u;
        tlsi.pWaitSemaphoreValues = &wait_val;
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.pNext = &tlsi;
        si.waitSemaphoreCount = 1u;
        si.pWaitSemaphores = &tl_sem;
        si.pWaitDstStageMask = &wait_stage;
        si.commandBufferCount = 1u;
        si.pCommandBuffers = &cb;
        submit_rc = vkQueueSubmit(queue, 1u, &si, VK_NULL_HANDLE);
    } while (false);

    __android_log_print(
        ANDROID_LOG_INFO, kTag,
        "QIV_VK_TIMELINE_PARKED uid=%u submit_rc=%d wait_val=%llu",
        my_uid,
        static_cast<int>(submit_rc),
        static_cast<unsigned long long>(kUnpromisedWaitVal));

    // Hold the parked session open without ever signaling kUnpromisedWaitVal.
    // Do NOT call vkDestroyDevice/vkDeviceWaitIdle here because qiv_vkDestroyDevice issues
    // an internal wait-idle submit that queues behind the intentionally unsignaled wait;
    // the harness terminates this process via `am force-stop`, verifying host teardown
    // drops parked submissions and leaks zero native handles.
    const auto end_time = std::chrono::steady_clock::now() + std::chrono::milliseconds(clamp_ms);
    while (st->running.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < end_time) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    __android_log_print(
        ANDROID_LOG_INFO, kTag,
        "QIV_VK_TIMELINE_DONE uid=%u submit_rc=%d",
        my_uid,
        static_cast<int>(submit_rc));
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
                "QIV_VK_TEST_ICD_OK device=%s api=%u.%u etc2=%u astc=%u api_raw=%u",
                props.deviceName,
                VK_API_VERSION_MAJOR(props.apiVersion),
                VK_API_VERSION_MINOR(props.apiVersion),
                static_cast<unsigned>(feats.textureCompressionETC2),
                static_cast<unsigned>(feats.textureCompressionASTC_LDR),
                static_cast<unsigned>(props.apiVersion));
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

bool is_background_probe_mode(const std::string& mode) noexcept {
    return mode == "asg_quota_flood" ||
           mode == "vk_hostile_lifetimes" ||
           mode == "vk_timeline_park";
}

void on_window_created(ANativeActivity* activity, ANativeWindow* window) {
    auto* st = static_cast<AppState*>(activity->instance);
    if (st == nullptr || st->probe_finished) {
        return;
    }
    if (is_background_probe_mode(st->probe_mode)) {
        if (!st->worker_started) {
            st->worker_started = true;
            st->running.store(true, std::memory_order_release);
            if (st->probe_mode == "asg_quota_flood") {
                st->render_thread = std::thread(run_quota_flood_worker, st);
            } else if (st->probe_mode == "vk_hostile_lifetimes") {
                st->render_thread = std::thread(run_vk_hostile_lifetimes_worker, st);
            } else {
                st->render_thread = std::thread(run_vk_timeline_park_worker, st);
            }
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
    if (is_background_probe_mode(st->probe_mode)) {
        // Keep background probe worker alive while a second app takes foreground on top.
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
    st->duration_ms = query_int_extra(activity, "duration_ms", 60000);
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
