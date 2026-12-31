// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_bus_abi.h>
#include <qiv/abi/qiv_camera_abi.h>
#include "camera_media_test_helpers.hpp"
#include "devices/device_set.hpp"
#include "devices/media_camera_capture.hpp"
#include "devices/qiv_camera.hpp"
#include "devices/webcam_capture.hpp"
#include "patches/camera/qiv_camera_client.hpp"
#include "vmm/ioapic.hpp"
#include "vmm/qiv_bus.hpp"
#include "vmm/whpx_partition.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

std::string read_repo_text(const char* rel_path) {
    const std::filesystem::path full = std::filesystem::path(QIV_SOURCE_DIR) / rel_path;
    std::ifstream ifs(full, std::ios::binary);
    REQUIRE(ifs.is_open());
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

} // namespace

TEST_CASE("Phase 6H Camera ABI: QivCameraControlPage layout, QivBus aperture, and NV12 frame scaling", "[phase6h][camera]") {
    REQUIRE(static_cast<uint32_t>(QIV_DEV_CAMERA) == 7u);
    REQUIRE(QIV_CAMERA_MAGIC == 0x5143414Du);
    REQUIRE(QIV_CAMERA_VERSION == 1u);
    REQUIRE(QIV_CAMERA_NUM_SLOTS == 3u);
    REQUIRE(QIV_CAMERA_MAX_WIDTH == 1280u);
    REQUIRE(QIV_CAMERA_MAX_HEIGHT == 720u);
    REQUIRE(QIV_CAMERA_FMT_NV12 == 1u);

    REQUIRE(sizeof(QivCameraControlPage) == 4096u);
    REQUIRE(sizeof(QivCameraStartParams) == 16u);
    REQUIRE(sizeof(QivCameraFrameInfo) == 40u);
    REQUIRE((QIV_CAMERA_SLOT_SIZE % 4096u) == 0u);
    REQUIRE(QIV_CAMERA_SLOT_SIZE >= (QIV_CAMERA_MAX_WIDTH * QIV_CAMERA_MAX_HEIGHT * 3u) / 2u);
    REQUIRE(QIV_CAMERA_RING_TOTAL_SIZE == (QIV_CAMERA_NUM_SLOTS * QIV_CAMERA_SLOT_SIZE));
    REQUIRE(QIV_CAMERA_AUX_SIZE == 4096u);

    // QivBus rings aperture must keep >= 512 KiB headroom below IOAPIC while fitting all devices + camera.
    REQUIRE(qiv::vmm::QivBus::kRingsLimitGpa <= QIV_GPA_IOAPIC - 0x80000ULL);
    constexpr uint64_t kExistingRingsOverhead = 0x300000ULL; // ~3 MiB for blk + adb + balloon + touch + audio + net
    REQUIRE((qiv::vmm::QivBus::kRingsLimitGpa - QIV_GPA_RINGS_BASE) >=
            (kExistingRingsOverhead + QIV_CAMERA_RING_TOTAL_SIZE + QIV_CAMERA_AUX_SIZE));

    // Build a 1280x720 NV12 quadrant pattern:
    // Top-left: (Y=200, U=40, V=220), Top-right: (Y=120, U=210, V=60),
    // Bottom-left: (Y=60, U=100, V=100), Bottom-right: (Y=240, U=128, V=128).
    constexpr uint32_t kSrcW = 1280u;
    constexpr uint32_t kSrcH = 720u;
    constexpr uint32_t kSrcStride = 1280u;
    std::vector<uint8_t> src_nv12(kSrcStride * kSrcH * 3u / 2u, 0u);
    uint8_t* src_y = src_nv12.data();
    uint8_t* src_uv = src_nv12.data() + static_cast<size_t>(kSrcStride) * kSrcH;
    for (uint32_t y = 0u; y < kSrcH; ++y) {
        const bool bottom = (y >= kSrcH / 2u);
        for (uint32_t x = 0u; x < kSrcW; ++x) {
            const bool right = (x >= kSrcW / 2u);
            uint8_t lv = 200u;
            if (!bottom && right) { lv = 120u; }
            else if (bottom && !right) { lv = 60u; }
            else if (bottom && right) { lv = 240u; }
            src_y[static_cast<size_t>(y) * kSrcStride + x] = lv;
        }
    }
    for (uint32_t cy = 0u; cy < kSrcH / 2u; ++cy) {
        const bool bottom = (cy >= kSrcH / 4u);
        for (uint32_t cx = 0u; cx < kSrcW / 2u; ++cx) {
            const bool right = (cx >= kSrcW / 4u);
            uint8_t u = 40u, v = 220u;
            if (!bottom && right) { u = 210u; v = 60u; }
            else if (bottom && !right) { u = 100u; v = 100u; }
            else if (bottom && right) { u = 128u; v = 128u; }
            const size_t idx = static_cast<size_t>(cy) * kSrcStride + static_cast<size_t>(cx) * 2u;
            src_uv[idx] = u;
            src_uv[idx + 1u] = v;
        }
    }

    // 1. NV12 -> NV21 (cbcr_step == 2, interleaved VU) downscale to 640x480.
    constexpr uint32_t kDstW = 640u;
    constexpr uint32_t kDstH = 480u;
    std::vector<uint8_t> dst_y(kDstW * kDstH, 0u);
    std::vector<uint8_t> dst_vu(kDstW * (kDstH / 2u), 0u);
    REQUIRE(qiv::camera::scale_nv12_to_yuv420(
        src_nv12.data(), src_nv12.size(), kSrcW, kSrcH, kSrcStride,
        dst_y.data(), dst_vu.data() + 1u, dst_vu.data(),
        kDstW, kDstW, 2u, kDstW, kDstH, /*rotate_90=*/false, /*mirror_x=*/false));
    CHECK(dst_y[10u * kDstW + 10u] == 200u);
    CHECK(dst_y[10u * kDstW + (kDstW - 10u)] == 120u);
    CHECK(dst_y[(kDstH - 10u) * kDstW + 10u] == 60u);
    CHECK(dst_y[(kDstH - 10u) * kDstW + (kDstW - 10u)] == 240u);
    // Top-left chroma in NV21: dst_vu[0] = V (220), dst_vu[1] = U (40).
    CHECK(dst_vu[5u * kDstW + 10u] == 220u);
    CHECK(dst_vu[5u * kDstW + 11u] == 40u);

    // 2. NV12 -> I420 (cbcr_step == 1, planar U and V) with mirror_x = true (front camera).
    std::vector<uint8_t> dst_u((kDstW / 2u) * (kDstH / 2u), 0u);
    std::vector<uint8_t> dst_v((kDstW / 2u) * (kDstH / 2u), 0u);
    REQUIRE(qiv::camera::scale_nv12_to_yuv420(
        src_nv12.data(), src_nv12.size(), kSrcW, kSrcH, kSrcStride,
        dst_y.data(), dst_u.data(), dst_v.data(),
        kDstW, kDstW / 2u, 1u, kDstW, kDstH, /*rotate_90=*/false, /*mirror_x=*/true));
    // Mirrored: top-left now holds original top-right (Y=120, U=210, V=60).
    CHECK(dst_y[10u * kDstW + 10u] == 120u);
    CHECK(dst_u[5u * (kDstW / 2u) + 5u] == 210u);
    CHECK(dst_v[5u * (kDstW / 2u) + 5u] == 60u);

    // 3. NV12 -> RGBA32 conversion (pure cyan-ish / red-ish quadrants).
    std::vector<uint8_t> dst_rgba(kDstW * kDstH * 4u, 0u);
    REQUIRE(qiv::camera::scale_nv12_to_rgb(
        src_nv12.data(), src_nv12.size(), kSrcW, kSrcH, kSrcStride,
        dst_rgba.data(), kDstW * 4u, kDstW, kDstH, qiv::camera::RgbPixelLayout::RGBA, false));
    CHECK(dst_rgba[3u] == 255u); // Alpha = 255

    // 4. Reject invalid dimensions, truncated source buffer, and undersized strides cleanly.
    CHECK_FALSE(qiv::camera::scale_nv12_to_yuv420(
        nullptr, 0u, kSrcW, kSrcH, kSrcStride,
        dst_y.data(), dst_u.data(), dst_v.data(), kDstW, kDstW / 2u, 1u, kDstW, kDstH, false, false));
    CHECK_FALSE(qiv::camera::scale_nv12_to_yuv420(
        src_nv12.data(), 100u, kSrcW, kSrcH, kSrcStride,
        dst_y.data(), dst_u.data(), dst_v.data(), kDstW, kDstW / 2u, 1u, kDstW, kDstH, false, false));
    CHECK_FALSE(qiv::camera::scale_nv12_to_yuv420(
        src_nv12.data(), src_nv12.size(), 0u, kSrcH, kSrcStride,
        dst_y.data(), dst_u.data(), dst_v.data(), kDstW, kDstW / 2u, 1u, kDstW, kDstH, false, false));
    CHECK_FALSE(qiv::camera::scale_nv12_to_yuv420(
        src_nv12.data(), src_nv12.size(), kSrcW, kSrcH, kSrcW - 16u,
        dst_y.data(), dst_u.data(), dst_v.data(), kDstW, kDstW / 2u, 1u, kDstW, kDstH, false, false));

    // 4b. Review Focus #5 hardening: per-fd stream refcounting & -EAGAIN torn seqlock in qiv_camera.c,
    //     odd-seq retry in qiv_camera_client.hpp, and bytesPerPixel == 1 guard in EmulatedSensor hook.
    const std::string cam_drv = read_repo_text("guest/kernel/drivers/qiv/qiv_camera.c");
    CHECK(cam_drv.find("struct qiv_camera_fh") != std::string::npos);
    CHECK(cam_drv.find("active_streams") != std::string::npos);
    CHECK(cam_drv.find("-EAGAIN") != std::string::npos);

    const std::string cam_cli = read_repo_text("guest/android/patches/camera/qiv_camera_client.hpp");
    CHECK(cam_cli.find("errno == EAGAIN") != std::string::npos);

    const std::string cam_patch = read_repo_text("guest/android/patches/camera/apply_camera_patch.sh");
    CHECK(cam_patch.find("yuv_layout.bytesPerPixel == 1") != std::string::npos);
    CHECK(cam_patch.find("QIV_CAMERA_HAL_PATCH_V4") != std::string::npos);
    CHECK(cam_patch.find("EmulatedSensor::ProcessYUV420") != std::string::npos);
    CHECK(cam_patch.find("compute_sensor_prerotation_deg") != std::string::npos);

    // 4c. Center-crop aspect-ratio preservation: 16:9 (1280x720) -> 4:3 (640x480) crops to 960x720 centered.
    const auto crop_16_9_to_4_3 = qiv::camera::compute_center_crop(1280u, 720u, 640u, 480u);
    CHECK(crop_16_9_to_4_3.w == 960u);
    CHECK(crop_16_9_to_4_3.h == 720u);
    CHECK(crop_16_9_to_4_3.x0 == 160u);
    CHECK(crop_16_9_to_4_3.y0 == 0u);
    // 4:3 (640x480) -> 16:9 (1280x720) crops to 640x360 centered.
    const auto crop_4_3_to_16_9 = qiv::camera::compute_center_crop(640u, 480u, 1280u, 720u);
    CHECK(crop_4_3_to_16_9.w == 640u);
    CHECK(crop_4_3_to_16_9.h == 360u);
    CHECK(crop_4_3_to_16_9.x0 == 0u);
    CHECK(crop_4_3_to_16_9.y0 == 60u);

    // 4d. Triple-buffer seqlock consistency (QIV_CAMERA_NUM_SLOTS == 3):
    //     slot S stays untouched for delta 0..2, may be overwritten once delta >= 3.
    CHECK(qiv::camera::is_triple_buffer_read_consistent(10u, 10u));
    CHECK(qiv::camera::is_triple_buffer_read_consistent(10u, 11u));
    CHECK(qiv::camera::is_triple_buffer_read_consistent(10u, 12u));
    CHECK_FALSE(qiv::camera::is_triple_buffer_read_consistent(10u, 13u));
    CHECK_FALSE(qiv::camera::is_triple_buffer_read_consistent(10u, 14u));
    CHECK_FALSE(qiv::camera::is_triple_buffer_read_consistent(11u, 11u));
    CHECK(qiv::camera::is_triple_buffer_read_consistent(0xFFFFFFFEu, 0x00000000u));
    CHECK_FALSE(qiv::camera::is_triple_buffer_read_consistent(0xFFFFFFFEu, 0x00000002u));

    // 4e. LUT-accelerated full-resolution ZSL scaling (1280x720 -> 1856x1392) preserves rotated & non-rotated quadrants.
    constexpr uint32_t kZslW = 1856u;
    constexpr uint32_t kZslH = 1392u;
    std::vector<uint8_t> zsl_y(kZslW * kZslH, 0u);
    std::vector<uint8_t> zsl_u((kZslW / 2u) * (kZslH / 2u), 0u);
    std::vector<uint8_t> zsl_v((kZslW / 2u) * (kZslH / 2u), 0u);
    REQUIRE(qiv::camera::scale_nv12_to_yuv420(
        src_nv12.data(), src_nv12.size(), kSrcW, kSrcH, kSrcStride,
        zsl_y.data(), zsl_u.data(), zsl_v.data(),
        kZslW, kZslW / 2u, 1u, kZslW, kZslH, /*rotate_90=*/false, /*mirror_x=*/false));
    CHECK(zsl_y[20u * kZslW + 20u] == 200u);
    CHECK(zsl_y[20u * kZslW + (kZslW - 20u)] == 120u);
    CHECK(zsl_y[(kZslH - 20u) * kZslW + 20u] == 60u);
    CHECK(zsl_y[(kZslH - 20u) * kZslW + (kZslW - 20u)] == 240u);
    CHECK(zsl_u[10u * (kZslW / 2u) + 10u] == 40u);
    CHECK(zsl_v[10u * (kZslW / 2u) + 10u] == 220u);

    // Rotated 90 degrees CW (front camera) & 270 degrees CW / 90 CCW (back camera) checks,
    // including Phase 7B.7 front-camera rotate_and_crop upright fix (0 deg, never 180 upside down)
    // and digital zoom_ratio clamping.
    CHECK(qiv::camera::compute_sensor_prerotation_deg(90u, false, false) == 270);
    CHECK(qiv::camera::compute_sensor_prerotation_deg(90u, true, false) == 0);
    CHECK(qiv::camera::compute_sensor_prerotation_deg(270u, false, true) == 90);
    CHECK(qiv::camera::compute_sensor_prerotation_deg(270u, true, true) == 0);
    CHECK(qiv::camera::compute_sensor_prerotation_deg(0u, false, false) == 0);
    CHECK(qiv::camera::compute_sensor_prerotation_deg(180u, false, false) == 180);

    const auto zoom2x = qiv::camera::compute_center_crop_zoomed(1280u, 720u, 1280u, 720u, 2.0f);
    CHECK(zoom2x.x0 == 320u);
    CHECK(zoom2x.y0 == 180u);
    CHECK(zoom2x.w == 640u);
    CHECK(zoom2x.h == 360u);
    const auto zoom_nan = qiv::camera::compute_center_crop_zoomed(
        1280u, 720u, 1280u, 720u, std::numeric_limits<float>::quiet_NaN());
    CHECK(zoom_nan.w == 1280u);
    CHECK(zoom_nan.h == 720u);
    const auto zoom_hi = qiv::camera::compute_center_crop_zoomed(1280u, 720u, 1280u, 720u, 999.0f);
    CHECK(zoom_hi.w == 160u);
    CHECK(zoom_hi.h == 90u);

    std::vector<uint8_t> rot_rgba(kDstW * kDstH * 4u, 0u);
    REQUIRE(qiv::camera::scale_nv12_to_rgb_rot(
        src_nv12.data(), src_nv12.size(), kSrcW, kSrcH, kSrcStride,
        rot_rgba.data(), kDstW * 4u, kDstW, kDstH, qiv::camera::RgbPixelLayout::RGBA, 270, false, 1.0f));
    CHECK(rot_rgba[3u] == 255u);

    REQUIRE(qiv::camera::scale_nv12_to_yuv420_rot(
        src_nv12.data(), src_nv12.size(), kSrcW, kSrcH, kSrcStride,
        dst_y.data(), dst_u.data(), dst_v.data(),
        kDstW, kDstW / 2u, 1u, kDstW, kDstH, 90, /*mirror_x=*/false));
    // Under 90-deg CW: top-left dst (dx=0, dy=0) maps to bottom-left src (Y=60, U=100, V=100).
    CHECK(dst_y[10u * kDstW + 10u] == 60u);
    CHECK(dst_u[5u * (kDstW / 2u) + 5u] == 100u);
    CHECK(dst_v[5u * (kDstW / 2u) + 5u] == 100u);
    REQUIRE(qiv::camera::scale_nv12_to_yuv420_rot(
        src_nv12.data(), src_nv12.size(), kSrcW, kSrcH, kSrcStride,
        dst_y.data(), dst_u.data(), dst_v.data(),
        kDstW, kDstW / 2u, 1u, kDstW, kDstH, 270, /*mirror_x=*/false));
    // Under 270-deg CW (90 CCW): top-left dst (dx=0, dy=0) maps to top-right src (Y=120, U=210, V=60).
    CHECK(dst_y[10u * kDstW + 10u] == 120u);
    CHECK(dst_u[5u * (kDstW / 2u) + 5u] == 210u);
    CHECK(dst_v[5u * (kDstW / 2u) + 5u] == 60u);

    const std::string cam_patch_v5 = read_repo_text("guest/android/patches/camera/apply_camera_patch.sh");
    CHECK(cam_patch_v5.find("QIV_CAMERA_HAL_PATCH_V5") != std::string::npos);
    CHECK(cam_patch_v5.find("try_fill_rgb_rot") != std::string::npos);

    const std::string screen_cpp = read_repo_text("host/devices/screen_camera_capture.cpp");
    CHECK(screen_cpp.find("return HTCAPTION;") == std::string::npos);

    // 5. Verify kernel driver, ueventd (0660 system system), SELinux (strictly hal_camera_default), and AOSP patch wiring.
    const std::string kfrag = read_repo_text("guest/kernel/configs/linux-6.1-qiv-x86_64.fragment");
    CHECK(kfrag.find("CONFIG_QIV_CAMERA=y") != std::string::npos);

    const std::string uev = read_repo_text("guest/android/device/qiv/qivplayer/ueventd.qivplayer.rc");
    CHECK(uev.find("/dev/qiv_camera") != std::string::npos);
    CHECK(uev.find("0660") != std::string::npos);

    const std::string dev_te = read_repo_text("guest/android/device/qiv/qivplayer/sepolicy/device.te");
    CHECK(dev_te.find("type qiv_camera_device, dev_type;") != std::string::npos);

    const std::string fc = read_repo_text("guest/android/device/qiv/qivplayer/sepolicy/file_contexts");
    CHECK(fc.find("/dev/qiv_camera") != std::string::npos);
    CHECK(fc.find("qiv_camera_device") != std::string::npos);

    const std::string hal_te = read_repo_text("guest/android/device/qiv/qivplayer/sepolicy/qiv_hal.te");
    CHECK(hal_te.find("allow hal_camera_default qiv_camera_device:chr_file") != std::string::npos);
    CHECK(hal_te.find("allow appdomain qiv_camera_device") == std::string::npos);

    const std::string build_sh = read_repo_text("tools/build_aosp16.sh");
    CHECK(build_sh.find("apply_camera_patch.sh") != std::string::npos);

    const std::string linux_ci = read_repo_text("tools/ci_linux_check.sh");
    CHECK(linux_ci.find("guest/android/patches/camera/*.sh") != std::string::npos);
}

TEST_CASE("Phase 6H Camera Color: BGRA32 and YUY2 to NV12 conversion accuracy and webcam enumeration", "[phase6h][camera]") {
    struct ColorCase {
        const char* name;
        uint8_t r;
        uint8_t g;
        uint8_t b;
        uint8_t expected_y;
        uint8_t expected_u;
        uint8_t expected_v;
    };
    // JFIF full-range (0..255) BT.601 reference values matching AOSP EmulatedSensor & JpegCompressor:
    // Y = (77*R + 150*G + 29*B + 128) >> 8
    // U = ((-43*R - 85*G + 128*B + 128) >> 8) + 128
    // V = ((128*R - 107*G - 21*B + 128) >> 8) + 128
    constexpr std::array<ColorCase, 5> kCases = {{
        {"Red",   255u,   0u,   0u,  77u,  85u, 255u},
        {"Green",   0u, 255u,   0u, 149u,  43u,  21u},
        {"Blue",    0u,   0u, 255u,  29u, 255u, 107u},
        {"White", 255u, 255u, 255u, 255u, 128u, 128u},
        {"Black",   0u,   0u,   0u,   0u, 128u, 128u},
    }};

    // Non-multiple-of-16 stride test with downscale 640x480 -> 320x240.
    constexpr uint32_t kSrcW = 640u;
    constexpr uint32_t kSrcH = 480u;
    constexpr uint32_t kSrcBgraStride = kSrcW * 4u + 12u;
    constexpr uint32_t kDstW = 320u;
    constexpr uint32_t kDstH = 240u;
    constexpr uint32_t kDstStride = 324u;

    std::vector<uint8_t> src_bgra(static_cast<size_t>(kSrcBgraStride) * kSrcH, 0u);
    std::vector<uint8_t> dst_y(static_cast<size_t>(kDstStride) * kDstH, 0u);
    std::vector<uint8_t> dst_uv(static_cast<size_t>(kDstStride) * (kDstH / 2u), 0u);

    for (const auto& c : kCases) {
        INFO("BGRA32->NV12 color=" << c.name);
        for (uint32_t y = 0u; y < kSrcH; ++y) {
            uint8_t* row = src_bgra.data() + static_cast<size_t>(y) * kSrcBgraStride;
            for (uint32_t x = 0u; x < kSrcW; ++x) {
                row[x * 4u + 0u] = c.b;
                row[x * 4u + 1u] = c.g;
                row[x * 4u + 2u] = c.r;
                row[x * 4u + 3u] = 255u;
            }
        }
        qiv::devices::convert_bgra32_to_nv12(
            src_bgra.data(), kSrcBgraStride, kSrcW, kSrcH,
            dst_y.data(), dst_uv.data(), kDstW, kDstH, kDstStride);
        CHECK(std::abs(static_cast<int>(dst_y[10u * kDstStride + 10u]) - static_cast<int>(c.expected_y)) <= 2);
        CHECK(std::abs(static_cast<int>(dst_uv[5u * kDstStride + 10u]) - static_cast<int>(c.expected_u)) <= 2);
        CHECK(std::abs(static_cast<int>(dst_uv[5u * kDstStride + 11u]) - static_cast<int>(c.expected_v)) <= 2);
    }

    // Bottom-up RGB32 (negative MF_MT_DEFAULT_STRIDE) vertical flip test:
    // Row 0..src_h/2-1 is RED in buffer (bottom of image); row src_h/2..src_h-1 is BLUE in buffer (top of image).
    for (uint32_t y = 0u; y < kSrcH; ++y) {
        uint8_t* row = src_bgra.data() + static_cast<size_t>(y) * kSrcBgraStride;
        const bool upper_mem = (y < kSrcH / 2u);
        for (uint32_t x = 0u; x < kSrcW; ++x) {
            row[x * 4u + 0u] = upper_mem ? 0u : 255u;   // B
            row[x * 4u + 1u] = 0u;                      // G
            row[x * 4u + 2u] = upper_mem ? 255u : 0u;   // R
            row[x * 4u + 3u] = 255u;
        }
    }
    qiv::devices::convert_bgra32_to_nv12(
        src_bgra.data(), kSrcBgraStride, kSrcW, kSrcH,
        dst_y.data(), dst_uv.data(), kDstW, kDstH, kDstStride, /*flip_vertical=*/true);
    // Top of output NV12 must be BLUE (JFIF Y~29, U~255, V~107); bottom must be RED (Y~77, U~85, V~255).
    CHECK(std::abs(static_cast<int>(dst_y[10u * kDstStride + 10u]) - 29) <= 2);
    CHECK(std::abs(static_cast<int>(dst_uv[5u * kDstStride + 10u]) - 255) <= 2);
    CHECK(std::abs(static_cast<int>(dst_uv[5u * kDstStride + 11u]) - 107) <= 2);
    CHECK(std::abs(static_cast<int>(dst_y[(kDstH - 10u) * kDstStride + 10u]) - 77) <= 2);
    CHECK(std::abs(static_cast<int>(dst_uv[(kDstH / 2u - 5u) * kDstStride + 10u]) - 85) <= 2);
    CHECK(std::abs(static_cast<int>(dst_uv[(kDstH / 2u - 5u) * kDstStride + 11u]) - 255) <= 2);

    // YUY2 -> NV12 conversion check (640x480 -> 320x240).
    constexpr uint32_t kSrcYuy2Stride = kSrcW * 2u + 8u;
    std::vector<uint8_t> src_yuy2(static_cast<size_t>(kSrcYuy2Stride) * kSrcH, 0u);
    for (uint32_t y = 0u; y < kSrcH; ++y) {
        uint8_t* row = src_yuy2.data() + static_cast<size_t>(y) * kSrcYuy2Stride;
        for (uint32_t x = 0u; x < kSrcW; x += 2u) {
            row[x * 2u + 0u] = 170u; // Y0
            row[x * 2u + 1u] = 210u; // U
            row[x * 2u + 2u] = 170u; // Y1
            row[x * 2u + 3u] = 60u;  // V
        }
    }
    qiv::devices::convert_yuy2_to_nv12(
        src_yuy2.data(), kSrcYuy2Stride, kSrcW, kSrcH,
        dst_y.data(), dst_uv.data(), kDstW, kDstH, kDstStride);
    CHECK(dst_y[10u * kDstStride + 10u] == 170u);
    CHECK(dst_uv[5u * kDstStride + 10u] == 210u);
    CHECK(dst_uv[5u * kDstStride + 11u] == 60u);

    // Review Focus #4: enumeration must never crash regardless of 0 or N physical webcams.
    const auto cams = qiv::devices::enumerate_host_webcams();
    for (const auto& cam : cams) {
        CHECK_FALSE(cam.id.empty());
        CHECK_FALSE(cam.friendly_name.empty());
    }
}

TEST_CASE("Phase 6H Camera Device: on-demand lifecycle, missing webcam fallback, synthetic frame, and <=250ms stop", "[phase6h][camera][hw]") {
    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 2});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);

    qiv::vmm::VirtualIoApic ioapic(part);
    auto bus_res = qiv::vmm::QivBus::create(part, &ioapic);
    REQUIRE(bus_res.has_value());
    auto qbus = std::move(*bus_res);

    qiv::devices::QivCameraConfig cfg{};
    cfg.initial_source = "webcam:nonexistent_device_xyz";
    auto cam_res = qiv::devices::QivCameraDevice::create(qbus, cfg);
    INFO((cam_res.has_value() ? std::string("OK") : cam_res.error()));
    REQUIRE(cam_res.has_value());
    auto cam = std::move(*cam_res);

    auto* ctrl = cam->control_page_for_test();
    REQUIRE(ctrl != nullptr);
    REQUIRE(ctrl->magic == QIV_CAMERA_MAGIC);
    REQUIRE(ctrl->version == QIV_CAMERA_VERSION);
    REQUIRE(std::atomic_ref<uint32_t>(ctrl->host_ready).load(std::memory_order_acquire) == 1u);
    REQUIRE_FALSE(cam->is_capture_active());
    REQUIRE(cam->frames_published() == 0ULL);

    cam->start();

    // 1. Missing webcam falls back cleanly to QIV_CAMERA_STATUS_USE_VIRTUAL_SCENE (Review Focus #4).
    std::atomic_ref<uint32_t>(ctrl->req_width).store(640u, std::memory_order_relaxed);
    std::atomic_ref<uint32_t>(ctrl->req_height).store(480u, std::memory_order_relaxed);
    std::atomic_ref<uint32_t>(ctrl->req_fps).store(30u, std::memory_order_relaxed);
    std::atomic_ref<uint32_t>(ctrl->stream_state).store(QIV_CAMERA_STATE_RUNNING, std::memory_order_release);
    qbus.signal_doorbell_mmio(cam->doorbell_offset_for_test());

    bool saw_virtual_fallback = false;
    for (int i = 0; i < 60; ++i) {
        const uint32_t flags = std::atomic_ref<uint32_t>(ctrl->status_flags).load(std::memory_order_acquire);
        if ((flags & QIV_CAMERA_STATUS_USE_VIRTUAL_SCENE) != 0u) {
            saw_virtual_fallback = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(saw_virtual_fallback);

    // 2. Deterministic synthetic NV12 frame injection publishes real host frames cleanly.
    constexpr uint32_t kTestW = 320u;
    constexpr uint32_t kTestH = 240u;
    std::vector<uint8_t> cyan_nv12(kTestW * kTestH * 3u / 2u, 0u);
    std::memset(cyan_nv12.data(), 170u, kTestW * kTestH);
    uint8_t* uv = cyan_nv12.data() + kTestW * kTestH;
    for (size_t i = 0; i < (kTestW * kTestH) / 2u; i += 2u) {
        uv[i] = 166u;     // U (cyan)
        uv[i + 1u] = 16u; // V (cyan)
    }
    cam->set_synthetic_test_frame(cyan_nv12, kTestW, kTestH);

    bool saw_frame_ready = false;
    for (int i = 0; i < 60; ++i) {
        const uint32_t flags = std::atomic_ref<uint32_t>(ctrl->status_flags).load(std::memory_order_acquire);
        if ((flags & QIV_CAMERA_STATUS_FRAME_READY) != 0u &&
            (flags & QIV_CAMERA_STATUS_USE_VIRTUAL_SCENE) == 0u &&
            cam->frames_published() > 0ULL) {
            saw_frame_ready = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(saw_frame_ready);
    REQUIRE(cam->is_capture_active());
    REQUIRE(std::atomic_ref<uint32_t>(ctrl->frame_width).load(std::memory_order_acquire) == kTestW);
    REQUIRE(std::atomic_ref<uint32_t>(ctrl->frame_height).load(std::memory_order_acquire) == kTestH);

    // 3. Guest STOP transitions is_capture_active() -> false within <= 250 ms (Review Focus #5).
    const auto t_stop = std::chrono::steady_clock::now();
    std::atomic_ref<uint32_t>(ctrl->stream_state).store(QIV_CAMERA_STATE_STOPPED, std::memory_order_release);
    qbus.signal_doorbell_mmio(cam->doorbell_offset_for_test());
    while (cam->is_capture_active()) {
        const double elapsed_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_stop).count();
        if (elapsed_ms > 500.0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    const double stop_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_stop).count();
    INFO("stop_ms=" << stop_ms);
    REQUIRE_FALSE(cam->is_capture_active());
    REQUIRE(stop_ms <= 250.0);

    cam->clear_synthetic_test_frame();

    // 4. Switching source to explicit "virtual" while running immediately selects AOSP Virtual Scene with 0 capture.
    cam->set_source("virtual");
    std::atomic_ref<uint32_t>(ctrl->stream_state).store(QIV_CAMERA_STATE_RUNNING, std::memory_order_release);
    qbus.signal_doorbell_mmio(cam->doorbell_offset_for_test());
    bool saw_explicit_virtual = false;
    for (int i = 0; i < 60; ++i) {
        const uint32_t flags = std::atomic_ref<uint32_t>(ctrl->status_flags).load(std::memory_order_acquire);
        if ((flags & QIV_CAMERA_STATUS_USE_VIRTUAL_SCENE) != 0u && !cam->is_capture_active()) {
            saw_explicit_virtual = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(saw_explicit_virtual);
    REQUIRE(cam->current_source() == "virtual");

    cam->stop();
}

TEST_CASE("Phase 7B.7 Camera Media Injection: QR letterbox framing, WIC PNG load/fail-closed, and MF MP4 looping", "[phase6h][camera][phase7b7]") {
    // 1. Square 1:1 QR code (512x512) letterboxed into 16:9 (1280x720) preserves all 4 corners cleanly.
    const auto lb_sq = qiv::devices::compute_letterbox_fit_rect(512u, 512u, 1280u, 720u);
    CHECK(lb_sq.x0 == 280u);
    CHECK(lb_sq.y0 == 0u);
    CHECK(lb_sq.w == 720u);
    CHECK(lb_sq.h == 720u);

    // Ultrawide 2560x720 into 1280x720 pillar/letterboxes vertically (centered y0=180, h=360).
    const auto lb_wide = qiv::devices::compute_letterbox_fit_rect(2560u, 720u, 1280u, 720u);
    CHECK(lb_wide.x0 == 0u);
    CHECK(lb_wide.y0 == 180u);
    CHECK(lb_wide.w == 1280u);
    CHECK(lb_wide.h == 360u);

    // Build a 128x128 BGRA32 QR-style test image: black corner finder squares on pure white background.
    constexpr uint32_t kQrDim = 128u;
    std::vector<uint8_t> qr_bgra(kQrDim * kQrDim * 4u, 255u);
    for (uint32_t y = 0u; y < kQrDim; ++y) {
        for (uint32_t x = 0u; x < kQrDim; ++x) {
            const bool tl = (x < 32u && y < 32u);
            const bool tr = (x >= kQrDim - 32u && y < 32u);
            const bool bl = (x < 32u && y >= kQrDim - 32u);
            if (tl || tr || bl) {
                const size_t off = (static_cast<size_t>(y) * kQrDim + x) * 4u;
                qr_bgra[off + 0u] = 0u;
                qr_bgra[off + 1u] = 0u;
                qr_bgra[off + 2u] = 0u;
                qr_bgra[off + 3u] = 255u;
            }
        }
    }

    constexpr uint32_t kDstW = 640u;
    constexpr uint32_t kDstH = 360u;
    std::vector<uint8_t> nv12_y(kDstW * kDstH, 0u);
    std::vector<uint8_t> nv12_uv(kDstW * (kDstH / 2u), 0u);
    qiv::devices::convert_bgra32_to_nv12_letterbox(
        qr_bgra.data(), kQrDim * 4u, kQrDim, kQrDim,
        nv12_y.data(), nv12_uv.data(), kDstW, kDstH, kDstW, 240u, false);
    // Left margin outside square [0..139] must be neutral light border (Y=240, U=128, V=128).
    CHECK(nv12_y[10u * kDstW + 10u] == 240u);
    CHECK(nv12_uv[5u * kDstW + 10u] == 128u);
    CHECK(nv12_uv[5u * kDstW + 11u] == 128u);
    // Top-left finder square inside letterbox (x0=140, w=360 -> [140..229], y=[0..89]) must be black (Y <= 5).
    CHECK(nv12_y[20u * kDstW + 160u] <= 5u);
    // Top-right finder square inside letterbox (x=[410..499], y=[0..89]) must be black (Y <= 5).
    CHECK(nv12_y[20u * kDstW + 460u] <= 5u);
    // Center of QR image must remain white (Y >= 250).
    CHECK(nv12_y[180u * kDstW + 320u] >= 250u);

    // 2. WIC PNG generation + ImageCameraCaptureSession open & fail-closed checks (Review Focus #1).
    const auto tmp_root = std::filesystem::temp_directory_path() / "qiv_7b7_cam_media_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp_root, ec);
    REQUIRE(std::filesystem::create_directories(tmp_root, ec));
    struct Cleanup {
        std::filesystem::path dir;
        ~Cleanup() {
            std::error_code rm_ec;
            std::filesystem::remove_all(dir, rm_ec);
        }
    } cleanup{tmp_root};

    const auto qr_png = tmp_root / "qr_test.png";
    REQUIRE(qiv::tests::write_bgra32_png_for_test(qr_png.string(), qr_bgra, kQrDim, kQrDim));

    qiv::devices::ImageCameraCaptureSession img_sess;
    REQUIRE(img_sess.open(qr_png.string(), 640u, 360u));
    REQUIRE(img_sess.is_open());
    std::vector<uint8_t> out_nv12(QIV_CAMERA_SLOT_SIZE, 0u);
    uint32_t out_w = 0u, out_h = 0u;
    REQUIRE(img_sess.copy_frame_nv12(out_nv12.data(), out_nv12.size(), out_w, out_h));
    CHECK(out_w == 640u);
    CHECK(out_h == 360u);
    CHECK(out_nv12[10u * 640u + 10u] == 240u);
    CHECK(out_nv12[20u * 640u + 160u] <= 5u);
    CHECK(out_nv12[180u * 640u + 320u] >= 250u);
    img_sess.close();
    CHECK_FALSE(img_sess.is_open());

    // Corrupt / truncated PNG & missing file fail closed without leaking handles.
    const auto bad_png = tmp_root / "corrupt.png";
    {
        std::ofstream ofs(bad_png, std::ios::binary);
        ofs.write("\x89PNG\r\n\x1a\nBAD", 11);
    }
    CHECK_FALSE(img_sess.open(bad_png.string(), 640u, 360u));
    CHECK_FALSE(img_sess.is_open());
    CHECK_FALSE(img_sess.open((tmp_root / "does_not_exist.png").string(), 640u, 360u));

    // 3. Valid H.264 MP4 generation + VideoCameraCaptureSession decoding & EOF looping.
    const auto test_mp4 = tmp_root / "loop_test.mp4";
    REQUIRE(qiv::tests::write_test_h264_mp4_for_test(test_mp4.string(), 320u, 240u, 10u));

    qiv::devices::VideoCameraCaptureSession vid_sess;
    REQUIRE(vid_sess.open(test_mp4.string(), 320u, 240u));
    REQUIRE(vid_sess.is_open());
    uint32_t frames_ok = 0u;
    for (int i = 0; i < 16; ++i) {
        uint32_t vw = 0u, vh = 0u, frame_ms = 0u;
        bool fatal = false;
        if (vid_sess.read_next_frame_nv12(out_nv12.data(), out_nv12.size(), vw, vh, frame_ms, fatal)) {
            REQUIRE_FALSE(fatal);
            CHECK(vw == 320u);
            CHECK(vh == 240u);
            CHECK(frame_ms >= 16u);
            ++frames_ok;
        }
    }
    // Reading 16 frames from a 10-frame clip proves seamless EOF looping.
    REQUIRE(frames_ok >= 14u);
    vid_sess.close();
    CHECK_FALSE(vid_sess.is_open());

    const auto bad_mp4 = tmp_root / "corrupt.mp4";
    {
        std::ofstream ofs(bad_mp4, std::ios::binary);
        ofs.write("NOT_AN_MP4", 10);
    }
    CHECK_FALSE(vid_sess.open(bad_mp4.string(), 320u, 240u));
    CHECK_FALSE(vid_sess.is_open());

    // 4. Transparent-background QR PNG (alpha=0 light background, alpha=255 black modules) must composite
    //    over border_luma (240) instead of rendering solid black (Review Finding #3).
    {
        std::vector<uint8_t> alpha_qr(kQrDim * kQrDim * 4u, 0u); // B=0, G=0, R=0, A=0 (transparent)
        for (uint32_t y = 0u; y < kQrDim; ++y) {
            for (uint32_t x = 0u; x < kQrDim; ++x) {
                const bool tl = (x < 32u && y < 32u);
                const bool tr = (x >= kQrDim - 32u && y < 32u);
                const bool bl = (x < 32u && y >= kQrDim - 32u);
                if (tl || tr || bl) {
                    const size_t off = (static_cast<size_t>(y) * kQrDim + x) * 4u;
                    alpha_qr[off + 3u] = 255u; // Opaque black finder module
                }
            }
        }
        std::vector<uint8_t> ay(kDstW * kDstH, 0u);
        std::vector<uint8_t> auv(kDstW * (kDstH / 2u), 0u);
        qiv::devices::convert_bgra32_to_nv12_letterbox(
            alpha_qr.data(), kQrDim * 4u, kQrDim, kQrDim,
            ay.data(), auv.data(), kDstW, kDstH, kDstW, 240u, false);
        // Opaque black finder square stays black (Y <= 5).
        CHECK(ay[20u * kDstW + 160u] <= 5u);
        // Transparent QR center composites cleanly over neutral border_luma=240 (Y in [235, 245], U/V == 128).
        CHECK(ay[180u * kDstW + 320u] >= 235u);
        CHECK(ay[180u * kDstW + 320u] <= 245u);
        CHECK(auv[90u * kDstW + 320u] == 128u);
        CHECK(auv[90u * kDstW + 321u] == 128u);
    }

    // 5. Media Foundation dynamic format normalization (CURRENTMEDIATYPECHANGED / open) enforces bounds,
    //    recomputes default stride when absent, and rejects negative NV12 strides (Review Finding #4).
    {
        qiv::devices::NormalizedVideoFormat fmt{};
        // Oversized dimensions fail closed.
        CHECK_FALSE(qiv::devices::normalize_mf_video_format(true, 16384u, 1080u, 16384u, true, fmt));
        CHECK_FALSE(qiv::devices::normalize_mf_video_format(false, 1u, 1080u, 4u, true, fmt));
        // Negative stride on NV12 fails closed (scale_nv12_to_nv12 does not flip vertically).
        CHECK_FALSE(qiv::devices::normalize_mf_video_format(
            true, 640u, 480u, static_cast<uint32_t>(-640), true, fmt));
        // Missing stride recomputes exact default stride instead of retaining stale previous resolution stride.
        REQUIRE(qiv::devices::normalize_mf_video_format(true, 1280u, 720u, 0u, false, fmt));
        CHECK(fmt.width == 1280u);
        CHECK(fmt.height == 720u);
        CHECK(fmt.stride == 1280);
        REQUIRE(qiv::devices::normalize_mf_video_format(false, 640u, 480u, 0u, false, fmt));
        CHECK(fmt.stride == 2560);
        // Bottom-up BGRA32 (negative stride) with sufficient magnitude is allowed.
        REQUIRE(qiv::devices::normalize_mf_video_format(
            false, 640u, 480u, static_cast<uint32_t>(-2560), true, fmt));
        CHECK(fmt.stride == -2560);
        // Undersized stride fails closed.
        CHECK_FALSE(qiv::devices::normalize_mf_video_format(false, 640u, 480u, 640u, true, fmt));
    }

    // Minor #7: Widened uint64_t stride checks prevent 32-bit multiplication wrap on extreme synthetic dims.
    {
        std::vector<uint8_t> tiny_nv12(4u * 4u * 3u / 2u, 128u);
        uint8_t dummy_y[64]{};
        uint8_t dummy_cb[64]{};
        uint8_t dummy_cr[64]{};
        // half_w = 0x40000001u, (half_w - 1) * 4u wraps in 32-bit to 0, +1 = 1 <= cbcr_stride(16)!
        CHECK_FALSE(qiv::camera::scale_nv12_to_yuv420_rot(
            tiny_nv12.data(), tiny_nv12.size(), 4u, 4u, 4u,
            dummy_y, dummy_cb, dummy_cr,
            0x80000002u, 16u, 4u, 0x80000002u, 4u, 0, false));
        // dst_w = 0x40000001u, bpp = 4u -> dst_w * 4u wraps in 32-bit to 4 <= dst_stride(16)!
        CHECK_FALSE(qiv::camera::scale_nv12_to_rgb_rot(
            tiny_nv12.data(), tiny_nv12.size(), 4u, 4u, 4u,
            dummy_y, 16u, 0x40000001u, 4u, qiv::camera::RgbPixelLayout::RGBA, 0, false));
    }

    // Minor #9: Production media_camera_capture.hpp must NOT expose test-only fixture writers.
    {
        const std::string hdr = read_repo_text("host/devices/media_camera_capture.hpp");
        CHECK(hdr.find("write_bgra32_png_for_test") == std::string::npos);
        CHECK(hdr.find("write_test_h264_mp4_for_test") == std::string::npos);
    }
}

TEST_CASE("Phase 7B.7 Camera Device: live hot-switch between image_file, video_file, invalid path fallback, and <=250ms stop", "[phase6h][camera][hw]") {
    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 2});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);

    qiv::vmm::VirtualIoApic ioapic(part);
    auto bus_res = qiv::vmm::QivBus::create(part, &ioapic);
    REQUIRE(bus_res.has_value());
    auto qbus = std::move(*bus_res);

    const auto tmp_root = std::filesystem::temp_directory_path() / "qiv_7b7_cam_dev_hw";
    std::error_code ec;
    std::filesystem::remove_all(tmp_root, ec);
    REQUIRE(std::filesystem::create_directories(tmp_root, ec));
    struct Cleanup {
        std::filesystem::path dir;
        ~Cleanup() {
            std::error_code rm_ec;
            std::filesystem::remove_all(dir, rm_ec);
        }
    } cleanup{tmp_root};

    std::vector<uint8_t> solid_bgra(64u * 64u * 4u, 255u);
    for (size_t i = 0; i < solid_bgra.size(); i += 4u) {
        solid_bgra[i + 0u] = 200u; // B
        solid_bgra[i + 1u] = 220u; // G
        solid_bgra[i + 2u] = 30u;  // R
        solid_bgra[i + 3u] = 255u;
    }
    const auto img_path = tmp_root / "qr.png";
    const auto mp4_path = tmp_root / "clip.mp4";
    REQUIRE(qiv::tests::write_bgra32_png_for_test(img_path.string(), solid_bgra, 64u, 64u));
    REQUIRE(qiv::tests::write_test_h264_mp4_for_test(mp4_path.string(), 320u, 240u, 8u));

    qiv::devices::QivCameraConfig cfg{};
    cfg.initial_source = "image_file";
    cfg.initial_media_path = img_path.string();
    auto cam_res = qiv::devices::QivCameraDevice::create(qbus, cfg);
    REQUIRE(cam_res.has_value());
    auto cam = std::move(*cam_res);
    auto* ctrl = cam->control_page_for_test();
    REQUIRE(ctrl != nullptr);

    cam->start();
    std::atomic_ref<uint32_t>(ctrl->req_width).store(640u, std::memory_order_relaxed);
    std::atomic_ref<uint32_t>(ctrl->req_height).store(480u, std::memory_order_relaxed);
    std::atomic_ref<uint32_t>(ctrl->req_fps).store(30u, std::memory_order_relaxed);
    std::atomic_ref<uint32_t>(ctrl->stream_state).store(QIV_CAMERA_STATE_RUNNING, std::memory_order_release);
    qbus.signal_doorbell_mmio(cam->doorbell_offset_for_test());

    bool img_ready = false;
    for (int i = 0; i < 80; ++i) {
        const uint32_t f = std::atomic_ref<uint32_t>(ctrl->status_flags).load(std::memory_order_acquire);
        if ((f & QIV_CAMERA_STATUS_FRAME_READY) != 0u && cam->frames_published() > 0ULL) {
            img_ready = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    REQUIRE(img_ready);
    REQUIRE(cam->is_capture_active());
    const uint64_t after_img_frames = cam->frames_published();

    // Hot-switch live to video_file MP4.
    cam->set_source("video_file", mp4_path.string());
    bool vid_ready = false;
    for (int i = 0; i < 100; ++i) {
        if (cam->frames_published() >= after_img_frames + 3ULL && cam->is_capture_active()) {
            vid_ready = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    REQUIRE(vid_ready);

    // Hot-switch to invalid media path -> falls back cleanly to AOSP Virtual Scene on a SINGLE open attempt
    // without a 500 ms retry storm while guest keeps streaming (Review Finding #5).
    const uint64_t attempts_before_invalid = cam->media_open_attempts();
    cam->set_source("image_file", (tmp_root / "missing.png").string());
    bool fallback_ok = false;
    for (int i = 0; i < 80; ++i) {
        const uint32_t f = std::atomic_ref<uint32_t>(ctrl->status_flags).load(std::memory_order_acquire);
        if ((f & QIV_CAMERA_STATUS_USE_VIRTUAL_SCENE) != 0u && !cam->is_capture_active()) {
            fallback_ok = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    REQUIRE(fallback_ok);
    const uint64_t attempts_after_fail = cam->media_open_attempts();
    REQUIRE(attempts_after_fail == attempts_before_invalid + 1ULL);
    // Hold open > 700 ms (past the old 500 ms retry timer): worker must stay asleep (0 extra open attempts).
    std::this_thread::sleep_for(std::chrono::milliseconds(750));
    CHECK(cam->media_open_attempts() == attempts_after_fail);

    // Switch back to video_file and verify generation bump resumes immediately and STOP releases <= 250 ms.
    cam->set_source("video_file", mp4_path.string());
    bool vid_back = false;
    for (int i = 0; i < 80; ++i) {
        if (cam->is_capture_active()) {
            vid_back = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    REQUIRE(vid_back);

    const auto t0 = std::chrono::steady_clock::now();
    std::atomic_ref<uint32_t>(ctrl->stream_state).store(QIV_CAMERA_STATE_STOPPED, std::memory_order_release);
    qbus.signal_doorbell_mmio(cam->doorbell_offset_for_test());
    while (cam->is_capture_active()) {
        if (std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() > 500.0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    const double stop_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    REQUIRE_FALSE(cam->is_capture_active());
    REQUIRE(stop_ms <= 250.0);

    cam->stop();
}
