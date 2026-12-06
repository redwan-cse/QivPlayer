// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Android AIDL Gralloc IAllocator (v2) service for QivPlayer.
// Allocates host GPU ColorBuffers via /dev/qiv_asg (rcCreateColorBuffer) and allocates
// ZERO guest RAM for GPU-only buffers (memfd_create only on SW_READ/SW_WRITE usage).

#include "qiv_gralloc_handle.h"
#include "qiv_asg_client.hpp"

#include <aidl/android/hardware/graphics/allocator/AllocationError.h>
#include <aidl/android/hardware/graphics/allocator/AllocationResult.h>
#include <aidl/android/hardware/graphics/allocator/BnAllocator.h>
#include <aidl/android/hardware/graphics/allocator/BufferDescriptorInfo.h>
#include <aidl/android/hardware/graphics/common/PixelFormat.h>
#include <aidlcommonsupport/NativeHandle.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <cutils/native_handle.h>
#include <log/log.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <vector>

namespace aidl::android::hardware::graphics::allocator::impl {

namespace {

constexpr uint32_t kGlRgba = 0x1908u;
constexpr uint32_t kDrmFormatAbgr8888 = 0x34324241u; // 'AB24' -> RGBA_8888
constexpr uint32_t kDrmFormatXbgr8888 = 0x34324258u; // 'XB24' -> RGBX_8888
constexpr uint32_t kDrmFormatArgb8888 = 0x34325241u; // 'AR24' -> BGRA_8888
constexpr uint32_t kDrmFormatRgb565 = 0x36314752u;   // 'RG16' -> RGB_565
constexpr uint32_t kDrmFormatR8 = 0x20203852u;       // 'R8  ' -> BLOB

uint32_t map_android_format_to_drm(common::PixelFormat fmt) noexcept {
    switch (fmt) {
        case common::PixelFormat::RGBX_8888:
            return kDrmFormatXbgr8888;
        case common::PixelFormat::BGRA_8888:
            return kDrmFormatArgb8888;
        case common::PixelFormat::RGB_565:
            return kDrmFormatRgb565;
        case common::PixelFormat::BLOB:
            return kDrmFormatR8;
        default:
            return kDrmFormatAbgr8888;
    }
}

uint32_t bytes_per_pixel_for_drm(uint32_t drm_fmt) noexcept {
    switch (drm_fmt) {
        case kDrmFormatRgb565:
            return 2u;
        case kDrmFormatR8:
            return 1u;
        default:
            return 4u;
    }
}

int create_shadow_memfd(uint32_t width, uint32_t height, uint32_t bpp) noexcept {
    const uint64_t bytes =
        static_cast<uint64_t>(width) * static_cast<uint64_t>(height) * static_cast<uint64_t>(bpp);
    if (bytes == 0ULL || bytes > 64ULL * 1024ULL * 1024ULL) {
        return -1;
    }
    const int fd = static_cast<int>(syscall(__NR_memfd_create, "qiv_gralloc_sw", MFD_CLOEXEC));
    if (fd < 0) {
        return -1;
    }
    if (ftruncate(fd, static_cast<off_t>(bytes)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

} // namespace

class QivAllocator final : public BnAllocator {
public:
    ndk::ScopedAStatus allocate(
        const std::vector<uint8_t>& descriptor,
        int32_t count,
        AllocationResult* out_result) override {
        if (descriptor.size() < sizeof(BufferDescriptorInfo) || count <= 0 || out_result == nullptr) {
            return ndk::ScopedAStatus::fromServiceSpecificError(
                static_cast<int32_t>(AllocationError::BAD_DESCRIPTOR));
        }
        BufferDescriptorInfo info{};
        std::memcpy(&info, descriptor.data(), sizeof(BufferDescriptorInfo));
        return allocate2(info, count, out_result);
    }

    ndk::ScopedAStatus allocate2(
        const BufferDescriptorInfo& descriptor,
        int32_t count,
        AllocationResult* out_result) override {
        if (count <= 0 || out_result == nullptr ||
            descriptor.width <= 0 || descriptor.height <= 0 ||
            descriptor.width > 8192 || descriptor.height > 8192) {
            return ndk::ScopedAStatus::fromServiceSpecificError(
                static_cast<int32_t>(AllocationError::BAD_DESCRIPTOR));
        }
        auto conn = qiv::guest_gfx::acquire_process_asg_connection();
        if (!conn) {
            return ndk::ScopedAStatus::fromServiceSpecificError(
                static_cast<int32_t>(AllocationError::NO_RESOURCES));
        }

        const uint32_t w = static_cast<uint32_t>(descriptor.width);
        const uint32_t h = static_cast<uint32_t>(descriptor.height);
        const uint64_t usage = static_cast<uint64_t>(descriptor.usage);
        const uint32_t drm_fmt = map_android_format_to_drm(descriptor.format);
        const uint32_t bpp = bytes_per_pixel_for_drm(drm_fmt);
        const bool need_sw = qiv_gralloc_needs_shadow_mem(usage);

        out_result->stride = static_cast<int32_t>(w);
        out_result->buffers.clear();
        out_result->buffers.reserve(static_cast<size_t>(count));

        std::vector<uint32_t> created_cbs;
        created_cbs.reserve(static_cast<size_t>(count));
        auto rollback_all = [&]() {
            out_result->buffers.clear();
            for (uint32_t cb : created_cbs) {
                conn->rc().rcDestroyColorBuffer(&conn->rc(), cb);
            }
            created_cbs.clear();
        };

        for (int32_t i = 0; i < count; ++i) {
            // Mark ColorBuffer as pending_adopt so the client's first IMapper::importBuffer()
            // adopts ref_count=1 and allocator-service.qiv never leaks D3D11 VRAM forever.
            const uint32_t host_cb = conn->rc().rcCreateColorBuffer(
                &conn->rc(), w, h, kGlRgba | QIV_COLOR_BUFFER_FLAG_PENDING_ADOPT);
            if (host_cb == 0u) {
                rollback_all();
                return ndk::ScopedAStatus::fromServiceSpecificError(
                    static_cast<int32_t>(AllocationError::NO_RESOURCES));
            }
            created_cbs.push_back(host_cb);

            int shadow_fd = -1;
            if (need_sw) {
                shadow_fd = create_shadow_memfd(w, h, bpp);
                if (shadow_fd < 0) {
                    rollback_all();
                    return ndk::ScopedAStatus::fromServiceSpecificError(
                        static_cast<int32_t>(AllocationError::NO_RESOURCES));
                }
            }

            QivGrallocHandle qh{};
            qiv_gralloc_handle_init(&qh, host_cb, w, h, w, drm_fmt, usage, shadow_fd);
            native_handle_t* nh = native_handle_create(qh.num_fds, qh.num_ints);
            if (nh == nullptr) {
                if (shadow_fd >= 0) {
                    close(shadow_fd);
                }
                rollback_all();
                return ndk::ScopedAStatus::fromServiceSpecificError(
                    static_cast<int32_t>(AllocationError::NO_RESOURCES));
            }
            int idx = 0;
            if (qh.num_fds == 1) {
                nh->data[idx++] = shadow_fd;
            }
            std::memcpy(&nh->data[idx], &qh.magic, static_cast<size_t>(qh.num_ints) * sizeof(uint32_t));
            out_result->buffers.push_back(::android::dupToAidl(nh));
            native_handle_close(nh);
            native_handle_delete(nh);
        }
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus isSupported(
        const BufferDescriptorInfo& descriptor,
        bool* out_supported) override {
        if (out_supported == nullptr) {
            return ndk::ScopedAStatus::fromServiceSpecificError(
                static_cast<int32_t>(AllocationError::BAD_DESCRIPTOR));
        }
        *out_supported = (descriptor.width > 0 && descriptor.width <= 8192 &&
                          descriptor.height > 0 && descriptor.height <= 8192 &&
                          descriptor.layerCount <= 1);
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getIMapperLibrarySuffix(std::string* out_suffix) override {
        if (out_suffix != nullptr) {
            *out_suffix = "qiv";
        }
        return ndk::ScopedAStatus::ok();
    }
};

} // namespace aidl::android::hardware::graphics::allocator::impl

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(4);
    auto service = ndk::SharedRefBase::make<
        aidl::android::hardware::graphics::allocator::impl::QivAllocator>();
    const std::string instance = std::string(
        aidl::android::hardware::graphics::allocator::IAllocator::descriptor) + "/default";
    const binder_status_t status = AServiceManager_addService(service->asBinder().get(), instance.c_str());
    if (status != STATUS_OK) {
        ALOGE("QivAllocator: failed to register service %s (%d)", instance.c_str(), status);
        return 1;
    }
    ABinderProcess_joinThreadPool();
    return 0;
}
