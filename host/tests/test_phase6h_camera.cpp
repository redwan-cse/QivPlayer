// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_bus_abi.h>
#include <qiv/abi/qiv_camera_abi.h>
#include "patches/camera/qiv_camera_client.hpp"
#include "vmm/qiv_bus.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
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
