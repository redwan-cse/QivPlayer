// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Android AIDL Gralloc IAllocator (v2) service for QivPlayer.
// Allocates host GPU ColorBuffers via /dev/qiv_asg (rcCreateColorBufferQiv) and allocates
// ZERO guest RAM for GPU-only buffers (memfd_create only on SW_READ/SW_WRITE usage).

#include "qiv_gralloc_handle.h"
#include "qiv_yuv_convert.h"
#include "qiv_asg_client.hpp"

#include <aidl/android/hardware/graphics/allocator/AllocationError.h>
#include <aidl/android/hardware/graphics/allocator/AllocationResult.h>
#include <aidl/android/hardware/graphics/allocator/BnAllocator.h>
#include <aidl/android/hardware/graphics/allocator/BufferDescriptorInfo.h>
#include <aidl/android/hardware/graphics/common/PixelFormat.h>
#include <aidlcommonsupport/NativeHandle.h>
#include <android/binder_ibinder.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <cutils/native_handle.h>
#include <log/log.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

static_assert(
    sizeof(QivGrallocHandle) - offsetof(QivGrallocHandle, magic) ==
        static_cast<size_t>(QIV_GRALLOC_HANDLE_NUM_INTS) * sizeof(uint32_t),
    "QivGrallocHandle int payload must match QIV_GRALLOC_HANDLE_NUM_INTS");

namespace aidl::android::hardware::graphics::allocator::impl {

namespace {

constexpr uint32_t kGlRgba = 0x1908u;
constexpr uint32_t kDrmFormatAbgr8888 = 0x34324241u; // 'AB24' -> RGBA_8888
constexpr uint32_t kDrmFormatXbgr8888 = 0x34324258u; // 'XB24' -> RGBX_8888
constexpr uint32_t kDrmFormatArgb8888 = 0x34325241u; // 'AR24' -> BGRA_8888
constexpr uint32_t kDrmFormatRgb565 = 0x36314752u;   // 'RG16' -> RGB_565
constexpr uint32_t kDrmFormatR8 = 0x20203852u;       // 'R8  ' -> BLOB
constexpr uint64_t kUsageCameraOutput = 1ULL << 17;  // BufferUsage::CAMERA_OUTPUT
constexpr uint64_t kUsageVideoDecoder = 1ULL << 22;  // BufferUsage::VIDEO_DECODER

uint32_t map_android_format_to_drm(common::PixelFormat fmt, uint64_t usage) noexcept {
    switch (fmt) {
        case common::PixelFormat::RGBX_8888:
            return kDrmFormatXbgr8888;
        case common::PixelFormat::BGRA_8888:
            return kDrmFormatArgb8888;
        case common::PixelFormat::RGB_565:
            return kDrmFormatRgb565;
        case common::PixelFormat::BLOB:
            return kDrmFormatR8;
        case common::PixelFormat::YCBCR_420_888:
            return QIV_DRM_FORMAT_YUV420;
        case common::PixelFormat::YV12:
            return QIV_DRM_FORMAT_YVU420;
        case common::PixelFormat::YCRCB_420_SP:
            return QIV_DRM_FORMAT_NV21;
        case common::PixelFormat::IMPLEMENTATION_DEFINED:
            if ((usage & (kUsageVideoDecoder | kUsageCameraOutput)) != 0ULL) {
                return QIV_DRM_FORMAT_YUV420;
            }
            return kDrmFormatAbgr8888;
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

int create_shadow_memfd_bytes(uint64_t bytes) noexcept {
    if (bytes == 0ULL || bytes > 128ULL * 1024ULL * 1024ULL) {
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
        const uint32_t drm_fmt = map_android_format_to_drm(descriptor.format, usage);
        const bool is_yuv = qiv_is_yuv420_drm_format(drm_fmt);
        const QivYuv420Layout yuv_layout = is_yuv ? qiv_compute_yuv420_layout(drm_fmt, w, h) : QivYuv420Layout{};
        const uint32_t stride_px = is_yuv ? yuv_layout.y_stride : w;
        const uint64_t sw_bytes = is_yuv
            ? static_cast<uint64_t>(yuv_layout.total_bytes)
            : (static_cast<uint64_t>(w) * static_cast<uint64_t>(h) *
               static_cast<uint64_t>(bytes_per_pixel_for_drm(drm_fmt)));
        // Hardware VIDEO_DECODER-only YUV420 buffers skip allocating unused guest shadow RAM
        // (zero CPU readback into host D3D11 ColorBuffers); mediaswcodec/Camera2/ByteBuffer
        // YUV420 allocations retain their multi-plane shadow memfd.
        const bool need_sw = is_yuv
            ? qiv_gralloc_yuv_needs_shadow_mem(usage)
            : qiv_gralloc_needs_shadow_mem(usage);

        out_result->stride = static_cast<int32_t>(stride_px);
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

        const uint32_t calling_uid = static_cast<uint32_t>(AIBinder_getCallingUid());
        for (int32_t i = 0; i < count; ++i) {
            // Mark ColorBuffer as pending_adopt so the client's first IMapper::importBuffer()
            // adopts ref_count=1 and allocator-service.qiv never leaks D3D11 VRAM forever.
            // Pass the Binder caller's uid as onBehalfUid so host per-uid quotas charge the app.
            uint8_t cb_token[QIV_GRALLOC_TOKEN_BYTES]{};
            const uint32_t host_cb = conn->rc().rcCreateColorBufferQiv(
                &conn->rc(),
                w,
                h,
                kGlRgba | QIV_COLOR_BUFFER_FLAG_PENDING_ADOPT,
                calling_uid,
                cb_token,
                QIV_GRALLOC_TOKEN_BYTES);
            uint8_t tok_or = 0u;
            for (uint8_t b : cb_token) {
                tok_or = static_cast<uint8_t>(tok_or | b);
            }
            if (host_cb == 0u || tok_or == 0u) {
                if (host_cb != 0u) {
                    created_cbs.push_back(host_cb);
                }
                rollback_all();
                return ndk::ScopedAStatus::fromServiceSpecificError(
                    static_cast<int32_t>(AllocationError::NO_RESOURCES));
            }
            created_cbs.push_back(host_cb);

            int shadow_fd = -1;
            if (need_sw) {
                shadow_fd = create_shadow_memfd_bytes(sw_bytes);
                if (shadow_fd < 0) {
                    rollback_all();
                    return ndk::ScopedAStatus::fromServiceSpecificError(
                        static_cast<int32_t>(AllocationError::NO_RESOURCES));
                }
            }

            QivGrallocHandle qh{};
            qiv_gralloc_handle_init(&qh, host_cb, w, h, stride_px, drm_fmt, usage, shadow_fd, cb_token);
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
