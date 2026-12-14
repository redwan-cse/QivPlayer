// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Android IMapper v5 (mapper.qiv.so) for QivPlayer.
// Imports host ColorBuffer handles via rcOpenColorBufferQiv, releases via rcCloseColorBuffer,
// implements full Gralloc5 StandardMetadata queries, and syncs SW-locked regions with host ANGLE.

#include "qiv_gralloc_handle.h"
#include "qiv_yuv_convert.h"
#include "qiv_asg_client.hpp"

#include <android/hardware/graphics/mapper/IMapper.h>
#include <android/hardware/graphics/mapper/utils/IMapperMetadataTypes.h>
#include <cutils/native_handle.h>
#include <log/log.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace qiv::gralloc {

namespace {

using namespace ::android::hardware::graphics::mapper;

constexpr uint32_t kGlRgba = 0x1908u;
constexpr uint32_t kGlBgraExt = 0x80E1u;
constexpr uint32_t kGlUnsignedByte = 0x1401u;
constexpr uint32_t kDrmFormatAbgr8888 = 0x34324241u;
constexpr uint32_t kDrmFormatXbgr8888 = 0x34324258u;
constexpr uint32_t kDrmFormatArgb8888 = 0x34325241u;
constexpr uint32_t kDrmFormatRgb565 = 0x36314752u;
constexpr uint32_t kDrmFormatR8 = 0x20203852u;

PixelFormat map_drm_to_android_format(uint32_t drm_fmt) noexcept {
    switch (drm_fmt) {
        case kDrmFormatXbgr8888:
            return PixelFormat::RGBX_8888;
        case kDrmFormatArgb8888:
            return PixelFormat::BGRA_8888;
        case kDrmFormatRgb565:
            return PixelFormat::RGB_565;
        case kDrmFormatR8:
            return PixelFormat::BLOB;
        case QIV_DRM_FORMAT_YUV420:
            return PixelFormat::YCBCR_420_888;
        case QIV_DRM_FORMAT_YVU420:
            return PixelFormat::YV12;
        case QIV_DRM_FORMAT_NV21:
            return PixelFormat::YCRCB_420_SP;
        default:
            return PixelFormat::RGBA_8888;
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

size_t compute_allocation_bytes(const QivGrallocHandle& info) noexcept {
    if (qiv_is_yuv420_drm_format(info.drm_format)) {
        return qiv_compute_yuv420_layout(info.drm_format, info.width, info.height).total_bytes;
    }
    return static_cast<size_t>(info.stride) * static_cast<size_t>(info.height) *
           static_cast<size_t>(bytes_per_pixel_for_drm(info.drm_format));
}

struct ImportedBuffer {
    QivGrallocHandle info{};
    native_handle_t* handle = nullptr;
    void* mapped_ptr = nullptr;
    size_t mapped_bytes = 0u;
    bool locked_for_write = false;
    ARect lock_rect{};
    Dataspace dataspace = Dataspace::UNKNOWN;
    BlendMode blend_mode = BlendMode::INVALID;
};

std::mutex g_mapper_mu;
std::unordered_map<buffer_handle_t, ImportedBuffer> g_imported;

bool unpack_handle(buffer_handle_t raw, QivGrallocHandle& out) noexcept {
    if (raw == nullptr || raw->numInts != QIV_GRALLOC_HANDLE_NUM_INTS ||
        (raw->numFds != 0 && raw->numFds != 1)) {
        return false;
    }
    std::memset(&out, 0, sizeof(out));
    out.version = raw->version;
    out.num_fds = raw->numFds;
    out.num_ints = raw->numInts;
    out.shadow_fd = (raw->numFds == 1) ? raw->data[0] : -1;
    std::memcpy(&out.magic, &raw->data[raw->numFds], static_cast<size_t>(raw->numInts) * sizeof(uint32_t));
    return qiv_gralloc_handle_is_valid(&out);
}

std::vector<PlaneLayout> build_plane_layouts(const QivGrallocHandle& info) {
    auto make_comp = [](int64_t type_val, int64_t off, int64_t sz) {
        PlaneLayoutComponent c{};
        c.type = ExtendableType{"android.hardware.graphics.common.PlaneLayoutComponentType", type_val};
        c.offsetInBits = off;
        c.sizeInBits = sz;
        return c;
    };

    if (qiv_is_yuv420_drm_format(info.drm_format)) {
        const QivYuv420Layout yuv = qiv_compute_yuv420_layout(info.drm_format, info.width, info.height);
        const int64_t cw = static_cast<int64_t>((info.width + 1u) / 2u);
        const int64_t ch = static_cast<int64_t>((info.height + 1u) / 2u);

        PlaneLayout y_plane{};
        y_plane.offsetInBytes = static_cast<int64_t>(yuv.y_offset);
        y_plane.sampleIncrementInBits = 8;
        y_plane.strideInBytes = static_cast<int64_t>(yuv.y_stride);
        y_plane.widthInSamples = static_cast<int64_t>(info.width);
        y_plane.heightInSamples = static_cast<int64_t>(info.height);
        y_plane.totalSizeInBytes = y_plane.strideInBytes * y_plane.heightInSamples;
        y_plane.horizontalSubsampling = 1;
        y_plane.verticalSubsampling = 1;
        y_plane.components.push_back(make_comp(1 << 0, 0, 8)); // Y

        if (info.drm_format == QIV_DRM_FORMAT_NV21) {
            PlaneLayout vu_plane{};
            vu_plane.offsetInBytes = static_cast<int64_t>(yuv.v_offset);
            vu_plane.sampleIncrementInBits = 16;
            vu_plane.strideInBytes = static_cast<int64_t>(yuv.uv_stride);
            vu_plane.widthInSamples = cw;
            vu_plane.heightInSamples = ch;
            vu_plane.totalSizeInBytes = vu_plane.strideInBytes * ch;
            vu_plane.horizontalSubsampling = 2;
            vu_plane.verticalSubsampling = 2;
            vu_plane.components.push_back(make_comp(1 << 2, 0, 8)); // CR at +0
            vu_plane.components.push_back(make_comp(1 << 1, 8, 8)); // CB at +1
            return {std::move(y_plane), std::move(vu_plane)};
        }

        PlaneLayout u_plane{};
        u_plane.offsetInBytes = static_cast<int64_t>(yuv.u_offset);
        u_plane.sampleIncrementInBits = 8;
        u_plane.strideInBytes = static_cast<int64_t>(yuv.uv_stride);
        u_plane.widthInSamples = cw;
        u_plane.heightInSamples = ch;
        u_plane.totalSizeInBytes = u_plane.strideInBytes * ch;
        u_plane.horizontalSubsampling = 2;
        u_plane.verticalSubsampling = 2;
        u_plane.components.push_back(make_comp(1 << 1, 0, 8)); // CB

        PlaneLayout v_plane{};
        v_plane.offsetInBytes = static_cast<int64_t>(yuv.v_offset);
        v_plane.sampleIncrementInBits = 8;
        v_plane.strideInBytes = static_cast<int64_t>(yuv.uv_stride);
        v_plane.widthInSamples = cw;
        v_plane.heightInSamples = ch;
        v_plane.totalSizeInBytes = v_plane.strideInBytes * ch;
        v_plane.horizontalSubsampling = 2;
        v_plane.verticalSubsampling = 2;
        v_plane.components.push_back(make_comp(1 << 2, 0, 8)); // CR

        if (info.drm_format == QIV_DRM_FORMAT_YVU420) {
            return {std::move(y_plane), std::move(v_plane), std::move(u_plane)};
        }
        return {std::move(y_plane), std::move(u_plane), std::move(v_plane)};
    }

    const uint32_t bpp = bytes_per_pixel_for_drm(info.drm_format);
    PlaneLayout layout{};
    layout.offsetInBytes = 0;
    layout.sampleIncrementInBits = static_cast<int64_t>(bpp * 8u);
    layout.strideInBytes = static_cast<int64_t>(info.stride) * static_cast<int64_t>(bpp);
    layout.widthInSamples = static_cast<int64_t>(info.width);
    layout.heightInSamples = static_cast<int64_t>(info.height);
    layout.totalSizeInBytes = layout.strideInBytes * layout.heightInSamples;
    layout.horizontalSubsampling = 1;
    layout.verticalSubsampling = 1;

    if (info.drm_format == kDrmFormatRgb565) {
        layout.components.push_back(make_comp(1 << 10, 11, 5)); // R
        layout.components.push_back(make_comp(1 << 11, 5, 6));  // G
        layout.components.push_back(make_comp(1 << 12, 0, 5));  // B
    } else if (info.drm_format == kDrmFormatR8) {
        layout.components.push_back(make_comp(1 << 20, 0, 8));  // RAW
    } else {
        layout.components.push_back(make_comp(1 << 10, 0, 8));  // R
        layout.components.push_back(make_comp(1 << 11, 8, 8));  // G
        layout.components.push_back(make_comp(1 << 12, 16, 8)); // B
        if (info.drm_format != kDrmFormatXbgr8888) {
            layout.components.push_back(make_comp(1 << 30, 24, 8)); // A
        }
    }
    return {std::move(layout)};
}

void sync_shadow_from_host(const ImportedBuffer& buf) {
    if (buf.mapped_ptr == nullptr || buf.mapped_bytes == 0u ||
        buf.info.drm_format == kDrmFormatR8 || qiv_is_yuv420_drm_format(buf.info.drm_format)) {
        // YUV420 buffers keep authoritative decoded planes in the shared memfd.
        return;
    }
    auto conn = qiv::guest_gfx::acquire_process_asg_connection();
    if (!conn) {
        return;
    }
    if (buf.info.drm_format == kDrmFormatRgb565) {
        const size_t rgba_bytes = static_cast<size_t>(buf.info.width) * static_cast<size_t>(buf.info.height) * 4u;
        std::vector<uint8_t> rgba(rgba_bytes, 0u);
        if (conn->rc().rcReadColorBuffer(
                &conn->rc(), buf.info.host_handle, 0u, 0u, buf.info.width, buf.info.height,
                kGlRgba, kGlUnsignedByte, rgba.data(), static_cast<uint32_t>(rgba.size())) == 0) {
            auto* dst = static_cast<uint16_t*>(buf.mapped_ptr);
            const size_t count = static_cast<size_t>(buf.info.width) * static_cast<size_t>(buf.info.height);
            for (size_t i = 0; i < count; ++i) {
                const uint16_t r = static_cast<uint16_t>(rgba[i * 4u + 0u] >> 3);
                const uint16_t g = static_cast<uint16_t>(rgba[i * 4u + 1u] >> 2);
                const uint16_t b = static_cast<uint16_t>(rgba[i * 4u + 2u] >> 3);
                dst[i] = static_cast<uint16_t>((r << 11) | (g << 5) | b);
            }
        }
        return;
    }
    const uint32_t gl_fmt = (buf.info.drm_format == kDrmFormatArgb8888) ? kGlBgraExt : kGlRgba;
    (void)conn->rc().rcReadColorBuffer(
        &conn->rc(),
        buf.info.host_handle,
        0u,
        0u,
        buf.info.width,
        buf.info.height,
        gl_fmt,
        kGlUnsignedByte,
        buf.mapped_ptr,
        static_cast<uint32_t>(buf.mapped_bytes));
}

void sync_shadow_to_host(const ImportedBuffer& buf) {
    if (buf.mapped_ptr == nullptr || buf.mapped_bytes == 0u || buf.info.drm_format == kDrmFormatR8) {
        return;
    }
    if (qiv_is_yuv420_drm_format(buf.info.drm_format)) {
        // CPU-only YUV420 buffers (e.g., Camera2 ZSL ring / ImageReader / software codec buffers
        // without GPU_TEXTURE, GPU_RENDER_TARGET, or COMPOSER_* usage) read directly from the
        // shared memfd; skip the expensive CPU YUV->RGBA conversion & host ASG texture upload.
        constexpr uint64_t kGpuOrComposerUsageMask =
            QIV_GRALLOC_USAGE_GPU_TEXTURE |
            QIV_GRALLOC_USAGE_GPU_RENDER_TARGET |
            QIV_GRALLOC_USAGE_COMPOSER_OVERLAY |
            (1ULL << 12) | // COMPOSER_CLIENT_TARGET
            (1ULL << 15) | // COMPOSER_CURSOR
            (1ULL << 24) | // GPU_DATA_BUFFER
            (1ULL << 25) | // GPU_CUBE_MAP
            (1ULL << 26);  // GPU_MIPMAP_COMPLETE
        if ((qiv_gralloc_handle_usage(&buf.info) & kGpuOrComposerUsageMask) == 0ULL) {
            return;
        }
    }
    auto conn = qiv::guest_gfx::acquire_process_asg_connection();
    if (!conn) {
        return;
    }
    if (qiv_is_yuv420_drm_format(buf.info.drm_format)) {
        if (buf.info.width == 0u || buf.info.height == 0u) {
            return;
        }
        const uint32_t ds_raw = static_cast<uint32_t>(buf.dataspace);
        const uint32_t std_bits = ds_raw & 0x003F0000u;   // STANDARD_MASK
        const uint32_t range_bits = ds_raw & 0x38000000u; // RANGE_MASK
        bool bt709 = (buf.info.width >= 1280u || buf.info.height >= 720u);
        bool full_range = false;
        if (std_bits == (1u << 16) || std_bits == (6u << 16) || ds_raw == 0x0104u) {
            bt709 = true; // BT709 / BT2020 fallback
        } else if (std_bits == (2u << 16) || std_bits == (4u << 16) ||
                   ds_raw == 0x0101u || ds_raw == 0x0102u || ds_raw == 0x0103u) {
            bt709 = false; // BT601
        }
        if (range_bits == (1u << 27) || ds_raw == 0x0101u) {
            full_range = true;
        } else if (range_bits == (2u << 27)) {
            full_range = false;
        }
        // Stream in <= 2 MiB row strips so 4K/8K video stays well within ASG wire limits and
        // never pins a large multi-megabyte thread-local RGBA allocation on codec threads.
        constexpr size_t kMaxStripBytes = 2u * 1024u * 1024u;
        const size_t row_bytes = static_cast<size_t>(buf.info.width) * 4u;
        uint32_t max_rows = static_cast<uint32_t>(std::max<size_t>(1u, kMaxStripBytes / row_bytes));
        if (max_rows > 128u) {
            max_rows = 128u;
        }
        if (max_rows > 2u && (max_rows & 1u) != 0u) {
            --max_rows; // Keep even chroma alignment for strips.
        }
        const size_t scratch_bytes = row_bytes * std::min<uint32_t>(max_rows, buf.info.height);
        thread_local std::vector<uint8_t> rgba_scratch;
        if (rgba_scratch.size() < scratch_bytes) {
            rgba_scratch.resize(scratch_bytes);
        }
        for (uint32_t y = 0u; y < buf.info.height; y += max_rows) {
            const uint32_t strip_h = std::min<uint32_t>(max_rows, buf.info.height - y);
            const size_t strip_bytes = row_bytes * strip_h;
            if (!qiv_yuv420_rows_to_rgba8888(
                    buf.info.drm_format,
                    buf.info.width,
                    buf.info.height,
                    y,
                    strip_h,
                    static_cast<const uint8_t*>(buf.mapped_ptr),
                    buf.mapped_bytes,
                    rgba_scratch.data(),
                    strip_bytes,
                    bt709,
                    full_range)) {
                break;
            }
            (void)conn->rc().rcUpdateColorBuffer(
                &conn->rc(),
                buf.info.host_handle,
                0u,
                y,
                buf.info.width,
                strip_h,
                kGlRgba,
                kGlUnsignedByte,
                rgba_scratch.data(),
                static_cast<uint32_t>(strip_bytes));
        }
        return;
    }
    if (buf.info.drm_format == kDrmFormatRgb565) {
        const size_t count = static_cast<size_t>(buf.info.width) * static_cast<size_t>(buf.info.height);
        std::vector<uint8_t> rgba(count * 4u, 0xFFu);
        const auto* src = static_cast<const uint16_t*>(buf.mapped_ptr);
        for (size_t i = 0; i < count; ++i) {
            const uint16_t p = src[i];
            const uint8_t r5 = static_cast<uint8_t>((p >> 11) & 0x1Fu);
            const uint8_t g6 = static_cast<uint8_t>((p >> 5) & 0x3Fu);
            const uint8_t b5 = static_cast<uint8_t>(p & 0x1Fu);
            rgba[i * 4u + 0u] = static_cast<uint8_t>((r5 << 3) | (r5 >> 2));
            rgba[i * 4u + 1u] = static_cast<uint8_t>((g6 << 2) | (g6 >> 4));
            rgba[i * 4u + 2u] = static_cast<uint8_t>((b5 << 3) | (b5 >> 2));
            rgba[i * 4u + 3u] = 0xFFu;
        }
        (void)conn->rc().rcUpdateColorBuffer(
            &conn->rc(), buf.info.host_handle, 0u, 0u, buf.info.width, buf.info.height,
            kGlRgba, kGlUnsignedByte, rgba.data(), static_cast<uint32_t>(rgba.size()));
        return;
    }
    const uint32_t gl_fmt = (buf.info.drm_format == kDrmFormatArgb8888) ? kGlBgraExt : kGlRgba;
    (void)conn->rc().rcUpdateColorBuffer(
        &conn->rc(),
        buf.info.host_handle,
        0u,
        0u,
        buf.info.width,
        buf.info.height,
        gl_fmt,
        kGlUnsignedByte,
        buf.mapped_ptr,
        static_cast<uint32_t>(buf.mapped_bytes));
}

AIMapper_Error qiv_import_buffer(const native_handle_t* raw, buffer_handle_t* out_handle) {
    if (raw == nullptr || out_handle == nullptr) {
        return AIMAPPER_ERROR_BAD_BUFFER;
    }
    QivGrallocHandle qh{};
    if (!unpack_handle(raw, qh)) {
        return AIMAPPER_ERROR_BAD_BUFFER;
    }
    {
        auto conn = qiv::guest_gfx::acquire_process_asg_connection();
        if (!conn) {
            ALOGW("qiv_import_buffer: failed acquiring /dev/qiv_asg connection for cb=%u", qh.host_handle);
            return AIMAPPER_ERROR_NO_RESOURCES;
        }
        const int32_t rc = conn->rc().rcOpenColorBufferQiv(
            &conn->rc(), qh.host_handle, qh.cb_token, QIV_GRALLOC_TOKEN_BYTES);
        if (rc != 0) {
            ALOGW("qiv_import_buffer: rcOpenColorBufferQiv(cb=%u) failed (rc=%d)", qh.host_handle, rc);
            return AIMAPPER_ERROR_NO_RESOURCES;
        }
    }
    native_handle_t* cloned = native_handle_clone(raw);
    if (cloned == nullptr) {
        if (auto conn = qiv::guest_gfx::acquire_process_asg_connection()) {
            conn->rc().rcCloseColorBuffer(&conn->rc(), qh.host_handle);
        }
        return AIMAPPER_ERROR_NO_RESOURCES;
    }
    if (cloned->numFds == 1) {
        qh.shadow_fd = cloned->data[0];
    }

    std::lock_guard lock(g_mapper_mu);
    ImportedBuffer entry{};
    entry.info = qh;
    entry.handle = cloned;
    g_imported.emplace(cloned, entry);
    *out_handle = cloned;
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error qiv_free_buffer(buffer_handle_t handle) {
    ImportedBuffer entry{};
    {
        std::lock_guard lock(g_mapper_mu);
        auto it = g_imported.find(handle);
        if (it == g_imported.end()) {
            return AIMAPPER_ERROR_BAD_BUFFER;
        }
        entry = it->second;
        g_imported.erase(it);
    }
    if (entry.mapped_ptr != nullptr && entry.mapped_bytes > 0u) {
        munmap(entry.mapped_ptr, entry.mapped_bytes);
    }
    if (auto conn = qiv::guest_gfx::acquire_process_asg_connection()) {
        conn->rc().rcCloseColorBuffer(&conn->rc(), entry.info.host_handle);
    }
    if (entry.handle != nullptr) {
        native_handle_close(entry.handle);
        native_handle_delete(entry.handle);
    }
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error qiv_lock(
    buffer_handle_t handle,
    uint64_t cpu_usage,
    ARect access_region,
    int acquire_fence,
    void** out_data) {
    if (acquire_fence >= 0) {
        close(acquire_fence);
    }
    if (out_data == nullptr) {
        return AIMAPPER_ERROR_BAD_VALUE;
    }
    std::lock_guard lock(g_mapper_mu);
    auto it = g_imported.find(handle);
    if (it == g_imported.end()) {
        return AIMAPPER_ERROR_BAD_BUFFER;
    }
    auto& buf = it->second;
    if (access_region.left == 0 && access_region.top == 0 &&
        access_region.right == 0 && access_region.bottom == 0) {
        access_region.right = static_cast<int32_t>(buf.info.width);
        access_region.bottom = static_cast<int32_t>(buf.info.height);
    }
    if (access_region.left < 0 || access_region.top < 0 ||
        access_region.right <= access_region.left ||
        access_region.bottom <= access_region.top) {
        return AIMAPPER_ERROR_BAD_VALUE;
    }
    const int64_t rw64 = static_cast<int64_t>(access_region.right) - static_cast<int64_t>(access_region.left);
    const int64_t rh64 = static_cast<int64_t>(access_region.bottom) - static_cast<int64_t>(access_region.top);
    if (rw64 > INT32_MAX || rh64 > INT32_MAX ||
        !qiv_gralloc_validate_lock_rect(
            buf.info.width, buf.info.height,
            access_region.left, access_region.top,
            static_cast<int32_t>(rw64), static_cast<int32_t>(rh64))) {
        return AIMAPPER_ERROR_BAD_VALUE;
    }
    if (buf.info.shadow_fd < 0) {
        return AIMAPPER_ERROR_UNSUPPORTED;
    }
    const size_t total_bytes = compute_allocation_bytes(buf.info);
    if (total_bytes == 0u) {
        return AIMAPPER_ERROR_BAD_BUFFER;
    }
    if (buf.mapped_ptr == nullptr) {
        void* p = mmap(nullptr, total_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, buf.info.shadow_fd, 0);
        if (p == MAP_FAILED) {
            return AIMAPPER_ERROR_NO_RESOURCES;
        }
        buf.mapped_ptr = p;
        buf.mapped_bytes = total_bytes;
    }

    if ((cpu_usage & QIV_GRALLOC_USAGE_SW_READ_MASK) != 0ULL) {
        sync_shadow_from_host(buf);
    }
    buf.locked_for_write = ((cpu_usage & QIV_GRALLOC_USAGE_SW_WRITE_MASK) != 0ULL);
    buf.lock_rect = access_region;
    *out_data = buf.mapped_ptr;
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error qiv_unlock(buffer_handle_t handle, int* out_release_fence) {
    if (out_release_fence != nullptr) {
        *out_release_fence = -1;
    }
    std::lock_guard lock(g_mapper_mu);
    auto it = g_imported.find(handle);
    if (it == g_imported.end()) {
        return AIMAPPER_ERROR_BAD_BUFFER;
    }
    auto& buf = it->second;
    if (buf.locked_for_write && buf.mapped_ptr != nullptr) {
        sync_shadow_to_host(buf);
        buf.locked_for_write = false;
    }
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error qiv_get_transport_size(buffer_handle_t handle, uint32_t* out_num_fds, uint32_t* out_num_ints) {
    if (handle == nullptr || out_num_fds == nullptr || out_num_ints == nullptr) {
        return AIMAPPER_ERROR_BAD_BUFFER;
    }
    *out_num_fds = static_cast<uint32_t>(handle->numFds);
    *out_num_ints = static_cast<uint32_t>(handle->numInts);
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error qiv_flush_locked_buffer(buffer_handle_t handle) {
    std::lock_guard lock(g_mapper_mu);
    auto it = g_imported.find(handle);
    if (it == g_imported.end()) {
        return AIMAPPER_ERROR_BAD_BUFFER;
    }
    auto& buf = it->second;
    if (buf.locked_for_write && buf.mapped_ptr != nullptr) {
        sync_shadow_to_host(buf);
    }
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error qiv_reread_locked_buffer(buffer_handle_t handle) {
    std::lock_guard lock(g_mapper_mu);
    auto it = g_imported.find(handle);
    if (it == g_imported.end()) {
        return AIMAPPER_ERROR_BAD_BUFFER;
    }
    const auto& buf = it->second;
    if (buf.mapped_ptr != nullptr && buf.mapped_bytes > 0u) {
        sync_shadow_from_host(buf);
    }
    return AIMAPPER_ERROR_NONE;
}

int32_t qiv_get_standard_metadata(
    buffer_handle_t handle,
    int64_t standard_type,
    void* out_data,
    size_t out_data_size) {
    QivGrallocHandle info{};
    Dataspace ds = Dataspace::UNKNOWN;
    BlendMode bm = BlendMode::INVALID;
    {
        std::lock_guard lock(g_mapper_mu);
        auto it = g_imported.find(handle);
        if (it != g_imported.end()) {
            info = it->second.info;
            ds = it->second.dataspace;
            bm = it->second.blend_mode;
        } else if (!unpack_handle(handle, info)) {
            return -AIMAPPER_ERROR_BAD_BUFFER;
        }
    }

    const auto type = static_cast<StandardMetadataType>(standard_type);
    return provideStandardMetadata(
        type,
        out_data,
        out_data_size,
        [&]<StandardMetadataType T>(auto&& provide) -> int32_t {
            if constexpr (T == StandardMetadataType::BUFFER_ID) {
                return provide(static_cast<uint64_t>(info.host_handle));
            } else if constexpr (T == StandardMetadataType::NAME) {
                return provide(std::string("qiv_color_buffer"));
            } else if constexpr (T == StandardMetadataType::WIDTH) {
                return provide(static_cast<uint64_t>(info.width));
            } else if constexpr (T == StandardMetadataType::HEIGHT) {
                return provide(static_cast<uint64_t>(info.height));
            } else if constexpr (T == StandardMetadataType::LAYER_COUNT) {
                return provide(static_cast<uint64_t>(1ULL));
            } else if constexpr (T == StandardMetadataType::PIXEL_FORMAT_REQUESTED) {
                return provide(map_drm_to_android_format(info.drm_format));
            } else if constexpr (T == StandardMetadataType::PIXEL_FORMAT_FOURCC) {
                return provide(info.drm_format);
            } else if constexpr (T == StandardMetadataType::PIXEL_FORMAT_MODIFIER) {
                return provide(static_cast<uint64_t>(0ULL));
            } else if constexpr (T == StandardMetadataType::USAGE) {
                return provide(static_cast<BufferUsage>(qiv_gralloc_handle_usage(&info)));
            } else if constexpr (T == StandardMetadataType::ALLOCATION_SIZE) {
                const uint64_t sz = static_cast<uint64_t>(compute_allocation_bytes(info));
                return provide(sz);
            } else if constexpr (T == StandardMetadataType::PROTECTED_CONTENT) {
                return provide(static_cast<uint64_t>(0ULL));
            } else if constexpr (T == StandardMetadataType::COMPRESSION) {
                return provide(ExtendableType{"android.hardware.graphics.common.Compression", 0});
            } else if constexpr (T == StandardMetadataType::INTERLACED) {
                return provide(ExtendableType{"android.hardware.graphics.common.Interlaced", 0});
            } else if constexpr (T == StandardMetadataType::CHROMA_SITING) {
                return provide(ExtendableType{"android.hardware.graphics.common.ChromaSiting", 0});
            } else if constexpr (T == StandardMetadataType::PLANE_LAYOUTS) {
                return provide(build_plane_layouts(info));
            } else if constexpr (T == StandardMetadataType::CROP) {
                Rect r{};
                r.left = 0;
                r.top = 0;
                r.right = static_cast<int32_t>(info.width);
                r.bottom = static_cast<int32_t>(info.height);
                return provide(std::vector<Rect>{r});
            } else if constexpr (T == StandardMetadataType::DATASPACE) {
                return provide(ds);
            } else if constexpr (T == StandardMetadataType::BLEND_MODE) {
                return provide(bm);
            } else if constexpr (T == StandardMetadataType::SMPTE2086) {
                return provide(std::optional<Smpte2086>{});
            } else if constexpr (T == StandardMetadataType::CTA861_3) {
                return provide(std::optional<Cta861_3>{});
            } else if constexpr (T == StandardMetadataType::STRIDE) {
                return provide(info.stride);
            } else {
                return -AIMAPPER_ERROR_UNSUPPORTED;
            }
        });
}

int32_t qiv_get_metadata(
    buffer_handle_t handle,
    AIMapper_MetadataType metadata_type,
    void* out_data,
    size_t out_data_size) {
    if (metadata_type.name != nullptr &&
        std::strcmp(metadata_type.name, "android.hardware.graphics.common.StandardMetadataType") == 0) {
        return qiv_get_standard_metadata(handle, metadata_type.value, out_data, out_data_size);
    }
    return -AIMAPPER_ERROR_UNSUPPORTED;
}

AIMapper_Error qiv_set_standard_metadata(
    buffer_handle_t handle,
    int64_t standard_type,
    const void* metadata,
    size_t metadata_size) {
    if (metadata == nullptr) {
        return AIMAPPER_ERROR_BAD_VALUE;
    }
    std::lock_guard lock(g_mapper_mu);
    auto it = g_imported.find(handle);
    if (it == g_imported.end()) {
        return AIMAPPER_ERROR_BAD_BUFFER;
    }
    const auto type = static_cast<StandardMetadataType>(standard_type);
    return applyStandardMetadata(
        type,
        metadata,
        metadata_size,
        [&]<StandardMetadataType T>(auto&& val) -> AIMapper_Error {
            if constexpr (T == StandardMetadataType::DATASPACE) {
                it->second.dataspace = val;
                return AIMAPPER_ERROR_NONE;
            } else if constexpr (T == StandardMetadataType::BLEND_MODE) {
                it->second.blend_mode = val;
                return AIMAPPER_ERROR_NONE;
            } else if constexpr (T == StandardMetadataType::SMPTE2086 ||
                                 T == StandardMetadataType::CTA861_3) {
                return AIMAPPER_ERROR_NONE;
            } else {
                return AIMAPPER_ERROR_UNSUPPORTED;
            }
        });
}

AIMapper_Error qiv_set_metadata(
    buffer_handle_t handle,
    AIMapper_MetadataType metadata_type,
    const void* metadata,
    size_t metadata_size) {
    if (metadata_type.name != nullptr &&
        std::strcmp(metadata_type.name, "android.hardware.graphics.common.StandardMetadataType") == 0) {
        return qiv_set_standard_metadata(handle, metadata_type.value, metadata, metadata_size);
    }
    return AIMAPPER_ERROR_UNSUPPORTED;
}

AIMapper_Error qiv_list_supported_metadata_types(
    const AIMapper_MetadataTypeDescription** out_list,
    size_t* out_count) {
    static constexpr const char* kStdName = "android.hardware.graphics.common.StandardMetadataType";
    static const AIMapper_MetadataTypeDescription kSupported[] = {
        {{kStdName, static_cast<int64_t>(StandardMetadataType::BUFFER_ID)}, "", true, false, {}},
        {{kStdName, static_cast<int64_t>(StandardMetadataType::NAME)}, "", true, false, {}},
        {{kStdName, static_cast<int64_t>(StandardMetadataType::WIDTH)}, "", true, false, {}},
        {{kStdName, static_cast<int64_t>(StandardMetadataType::HEIGHT)}, "", true, false, {}},
        {{kStdName, static_cast<int64_t>(StandardMetadataType::LAYER_COUNT)}, "", true, false, {}},
        {{kStdName, static_cast<int64_t>(StandardMetadataType::PIXEL_FORMAT_REQUESTED)}, "", true, false, {}},
        {{kStdName, static_cast<int64_t>(StandardMetadataType::PIXEL_FORMAT_FOURCC)}, "", true, false, {}},
        {{kStdName, static_cast<int64_t>(StandardMetadataType::PIXEL_FORMAT_MODIFIER)}, "", true, false, {}},
        {{kStdName, static_cast<int64_t>(StandardMetadataType::USAGE)}, "", true, false, {}},
        {{kStdName, static_cast<int64_t>(StandardMetadataType::ALLOCATION_SIZE)}, "", true, false, {}},
        {{kStdName, static_cast<int64_t>(StandardMetadataType::PROTECTED_CONTENT)}, "", true, false, {}},
        {{kStdName, static_cast<int64_t>(StandardMetadataType::COMPRESSION)}, "", true, false, {}},
        {{kStdName, static_cast<int64_t>(StandardMetadataType::INTERLACED)}, "", true, false, {}},
        {{kStdName, static_cast<int64_t>(StandardMetadataType::CHROMA_SITING)}, "", true, false, {}},
        {{kStdName, static_cast<int64_t>(StandardMetadataType::PLANE_LAYOUTS)}, "", true, false, {}},
        {{kStdName, static_cast<int64_t>(StandardMetadataType::CROP)}, "", true, false, {}},
        {{kStdName, static_cast<int64_t>(StandardMetadataType::DATASPACE)}, "", true, true, {}},
        {{kStdName, static_cast<int64_t>(StandardMetadataType::BLEND_MODE)}, "", true, true, {}},
        {{kStdName, static_cast<int64_t>(StandardMetadataType::STRIDE)}, "", true, false, {}},
    };
    *out_list = kSupported;
    *out_count = sizeof(kSupported) / sizeof(kSupported[0]);
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error qiv_dump_buffer(buffer_handle_t, AIMapper_DumpBufferCallback, void*) {
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error qiv_dump_all_buffers(AIMapper_BeginDumpBufferCallback, AIMapper_DumpBufferCallback, void*) {
    return AIMAPPER_ERROR_NONE;
}

AIMapper_Error qiv_get_reserved_region(buffer_handle_t, void** out_region, uint64_t* out_size) {
    *out_region = nullptr;
    *out_size = 0ULL;
    return AIMAPPER_ERROR_UNSUPPORTED;
}

} // namespace

} // namespace qiv::gralloc

extern "C" AIMapper_Error AIMapper_loadIMapper(AIMapper* _Nullable* _Nonnull out_impl) {
    static AIMapper s_mapper{};
    s_mapper.version = AIMAPPER_VERSION_5;
    s_mapper.v5.importBuffer = qiv::gralloc::qiv_import_buffer;
    s_mapper.v5.freeBuffer = qiv::gralloc::qiv_free_buffer;
    s_mapper.v5.getTransportSize = qiv::gralloc::qiv_get_transport_size;
    s_mapper.v5.lock = qiv::gralloc::qiv_lock;
    s_mapper.v5.unlock = qiv::gralloc::qiv_unlock;
    s_mapper.v5.flushLockedBuffer = qiv::gralloc::qiv_flush_locked_buffer;
    s_mapper.v5.rereadLockedBuffer = qiv::gralloc::qiv_reread_locked_buffer;
    s_mapper.v5.getMetadata = qiv::gralloc::qiv_get_metadata;
    s_mapper.v5.getStandardMetadata = qiv::gralloc::qiv_get_standard_metadata;
    s_mapper.v5.setMetadata = qiv::gralloc::qiv_set_metadata;
    s_mapper.v5.setStandardMetadata = qiv::gralloc::qiv_set_standard_metadata;
    s_mapper.v5.listSupportedMetadataTypes = qiv::gralloc::qiv_list_supported_metadata_types;
    s_mapper.v5.dumpBuffer = qiv::gralloc::qiv_dump_buffer;
    s_mapper.v5.dumpAllBuffers = qiv::gralloc::qiv_dump_all_buffers;
    s_mapper.v5.getReservedRegion = qiv::gralloc::qiv_get_reserved_region;
    *out_impl = &s_mapper;
    return AIMAPPER_ERROR_NONE;
}
