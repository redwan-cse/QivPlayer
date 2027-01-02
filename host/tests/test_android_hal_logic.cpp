// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/android_profile.hpp"
#include "devices/qiv_net.hpp"
#include "hardware/qiv/audio/qiv_audio_hal.hpp"
#include "hardware/qiv/codec2/qiv_c2_catalog.hpp"
#include "hardware/qiv/gralloc/qiv_gralloc_handle.h"
#include "hardware/qiv/gralloc/qiv_yuv_convert.h"
#include "hardware/qiv/hwc3/composer.hpp"
#include "hardware/qiv/hwc3/vsync_thread.hpp"
#include "hardware/qiv/memtrack/memtrack_records.hpp"
#include "hardware/qiv/gl/qiv_egl_config_logic.hpp"
#include "hardware/qiv/gl/qiv_gpu_identity.hpp"
#include "qiv_gfx/gl_client_state.hpp"
#include "qiv_gfx/ibo_shadow_cache.hpp"
#include "hardware/qiv/radio/qiv_radio_identity.hpp"
#include "hardware/qiv/vulkan/resource_tracker_qiv.hpp"
#include "hardware/qiv/vulkan/vk_cmd_recorder.hpp"
#include "patches/adbd/qiv_adb_framing.hpp"
#include "patches/digitalis/qiv_elf_page_audit.hpp"
#include "patches/digitalis/qiv_pcache.hpp"
#include "phase7b_gate_parsers.hpp"

#include <qiv/abi/qiv_asg_abi.h>
#include <qiv/secure_zero.hpp>
#include <qiv/thermal_power_model.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

namespace {
std::string read_repo_file(const char* rel) {
    const std::filesystem::path full = std::filesystem::path(QIV_SOURCE_DIR) / rel;
    std::ifstream ifs(full, std::ios::binary);
    REQUIRE(ifs.is_open());
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}
} // namespace

TEST_CASE("QivGrallocHandle validates ABI, magic, zero-RAM GPU-only policy, and lock rect bounds", "[hal][gralloc]") {
    static_assert(
        sizeof(QivGrallocHandle) - offsetof(QivGrallocHandle, magic) ==
        static_cast<size_t>(QIV_GRALLOC_HANDLE_NUM_INTS) * sizeof(uint32_t));
    const uint8_t kSampleToken[QIV_GRALLOC_TOKEN_BYTES] = {
        0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u, 0x88u,
        0x99u, 0xAAu, 0xBBu, 0xCCu, 0xDDu, 0xEEu, 0xFFu, 0x01u};

    QivGrallocHandle h{};
    qiv_gralloc_handle_init(&h, /*host_handle=*/42u, /*width=*/1280u, /*height=*/720u,
                            /*stride=*/1280u, /*drm_format=*/0x34324152u /*DRM_FORMAT_ABGR8888*/,
                            /*usage=*/QIV_GRALLOC_USAGE_GPU_RENDER_TARGET | QIV_GRALLOC_USAGE_GPU_TEXTURE,
                            /*shadow_fd=*/-1,
                            kSampleToken);

    REQUIRE(qiv_gralloc_handle_is_valid(&h));
    REQUIRE(h.magic == QIV_GRALLOC_HANDLE_MAGIC);
    REQUIRE(h.host_handle == 42u);
    REQUIRE(h.shadow_fd == -1);
    REQUIRE(h.num_fds == 0);
    REQUIRE(h.num_ints == QIV_GRALLOC_HANDLE_NUM_INTS);
    REQUIRE(QIV_GRALLOC_HANDLE_NUM_INTS == 12);
    REQUIRE(std::memcmp(h.cb_token, kSampleToken, QIV_GRALLOC_TOKEN_BYTES) == 0);
    {
        QivGrallocHandle legacy8 = h;
        legacy8.num_ints = 8;
        REQUIRE_FALSE(qiv_gralloc_handle_is_valid(&legacy8));

        constexpr uint8_t kZeroToken[QIV_GRALLOC_TOKEN_BYTES] = {};
        QivGrallocHandle zero_tok{};
        qiv_gralloc_handle_init(&zero_tok, 42u, 1280u, 720u, 1280u, 0x34324152u,
                                QIV_GRALLOC_USAGE_GPU_RENDER_TARGET, -1, kZeroToken);
        REQUIRE_FALSE(qiv_gralloc_handle_is_valid(&zero_tok));

        QivGrallocHandle null_tok{};
        qiv_gralloc_handle_init(&null_tok, 42u, 1280u, 720u, 1280u, 0x34324152u,
                                QIV_GRALLOC_USAGE_GPU_RENDER_TARGET, -1, nullptr);
        REQUIRE_FALSE(qiv_gralloc_handle_is_valid(&null_tok));
    }

    // GPU-only usage MUST NOT allocate any guest RAM shadow memfd!
    REQUIRE_FALSE(qiv_gralloc_needs_shadow_mem(QIV_GRALLOC_USAGE_GPU_RENDER_TARGET | QIV_GRALLOC_USAGE_GPU_TEXTURE));
    REQUIRE_FALSE(qiv_gralloc_needs_shadow_mem(QIV_GRALLOC_USAGE_COMPOSER_OVERLAY));
    // SW read or write MUST request lazy shadow memfd.
    REQUIRE(qiv_gralloc_needs_shadow_mem(QIV_GRALLOC_USAGE_SW_READ_OFTEN));
    REQUIRE(qiv_gralloc_needs_shadow_mem(QIV_GRALLOC_USAGE_SW_WRITE_OFTEN));
    REQUIRE(qiv_gralloc_needs_shadow_mem(QIV_GRALLOC_USAGE_GPU_TEXTURE | QIV_GRALLOC_USAGE_SW_READ_RARELY));

    // SW-backed handle carries shadow_fd (num_fds == 1).
    QivGrallocHandle sw{};
    qiv_gralloc_handle_init(&sw, 43u, 640u, 480u, 640u, 0x34324152u, QIV_GRALLOC_USAGE_SW_WRITE_OFTEN, 7, kSampleToken);
    REQUIRE(qiv_gralloc_handle_is_valid(&sw));
    REQUIRE(sw.num_fds == 1);
    REQUIRE(sw.shadow_fd == 7);

    // Corrupt magic or zero dimensions rejected.
    QivGrallocHandle bad = h;
    bad.magic = 0xDEADBEEFu;
    REQUIRE_FALSE(qiv_gralloc_handle_is_valid(&bad));
    bad = h;
    bad.host_handle = 0u;
    REQUIRE_FALSE(qiv_gralloc_handle_is_valid(&bad));
    bad = h;
    bad.width = 0u;
    REQUIRE_FALSE(qiv_gralloc_handle_is_valid(&bad));

    // Dirty/lock rect bounds validation prevents OOB & integer overflow.
    REQUIRE(qiv_gralloc_validate_lock_rect(1280u, 720u, 0, 0, 1280, 720));
    REQUIRE(qiv_gralloc_validate_lock_rect(1280u, 720u, 100, 100, 200, 200));
    REQUIRE_FALSE(qiv_gralloc_validate_lock_rect(1280u, 720u, -1, 0, 10, 10));
    REQUIRE_FALSE(qiv_gralloc_validate_lock_rect(1280u, 720u, 0, -5, 10, 10));
    REQUIRE_FALSE(qiv_gralloc_validate_lock_rect(1280u, 720u, 0, 0, 0, 10));
    REQUIRE_FALSE(qiv_gralloc_validate_lock_rect(1280u, 720u, 1200, 0, 100, 10));
    REQUIRE_FALSE(qiv_gralloc_validate_lock_rect(1280u, 720u, 0x7FFFFFF0, 0, 32, 1));

    // S1.5: verify guest allocator/mapper/EGL/HWC3 use Qiv token entries and never call legacy rcOpenColorBuffer(.
    const std::string alloc_src = read_repo_file("guest/android/hardware/qiv/gralloc/allocator.cpp");
    const std::string mapper_src = read_repo_file("guest/android/hardware/qiv/gralloc/mapper.cpp");
    const std::string egl_src = read_repo_file("guest/android/hardware/qiv/gl/egl_android.cpp");
    const std::string hwc3_src = read_repo_file("guest/android/hardware/qiv/hwc3/composer.cpp");
    REQUIRE(alloc_src.find("rcCreateColorBufferQiv(") != std::string::npos);
    REQUIRE(alloc_src.find("AIBinder_getCallingUid()") != std::string::npos);
    REQUIRE(mapper_src.find("rcOpenColorBufferQiv(") != std::string::npos);
    REQUIRE(mapper_src.find("rcOpenColorBuffer(") == std::string::npos);
    REQUIRE(egl_src.find("rcOpenColorBufferQiv(") != std::string::npos);
    REQUIRE(egl_src.find("rcOpenColorBuffer(") == std::string::npos);
    REQUIRE(hwc3_src.find("rcOpenColorBufferQiv(") != std::string::npos);
    REQUIRE(hwc3_src.find("rcOpenColorBuffer(") == std::string::npos);
}

TEST_CASE("QivHwc3Composer enforces CLIENT composition, posts exact ColorBuffer hostHandle, and computes VSync periods", "[hal][hwc3]") {
    std::vector<qiv::hwc3::ColorBufferRef> posted_targets;
    int next_fence = 100;

    qiv::hwc3::ComposerCallbacks cbs{};
    cbs.post_color_buffer = [&](const qiv::hwc3::ColorBufferRef& target) -> int32_t {
        posted_targets.push_back(target);
        return 0;
    };
    cbs.create_sync_fence = [&]() -> int {
        return next_fence++;
    };

    qiv::hwc3::QivHwc3Composer composer(1280u, 720u, 60u, std::move(cbs));
    REQUIRE(composer.width() == 1280u);
    REQUIRE(composer.height() == 720u);
    REQUIRE(composer.vsync_period_ns() == qiv::hwc3::vsync_period_ns_for_hz(60u));
    REQUIRE(qiv::hwc3::vsync_period_ns_for_hz(60u) == 16'666'666ULL);
    REQUIRE(qiv::hwc3::vsync_period_ns_for_hz(120u) == 8'333'333ULL);
    REQUIRE(qiv::hwc3::vsync_period_ns_for_hz(0u) == 16'666'666ULL);

    // Presenting without setting a client target MUST fail cleanly.
    int out_fence = -1;
    REQUIRE_FALSE(composer.present_display(out_fence));
    REQUIRE(out_fence == -1);
    REQUIRE(posted_targets.empty());

    // Validate display converts DEVICE/SOLID_COLOR layers to CLIENT composition.
    const uint64_t l1 = composer.create_layer();
    const uint64_t l2 = composer.create_layer();
    REQUIRE(composer.set_layer_composition(l1, qiv::hwc3::CompositionType::Device));
    REQUIRE(composer.set_layer_composition(l2, qiv::hwc3::CompositionType::Client));
    const auto changed = composer.validate_display();
    REQUIRE(changed.size() == 1u);
    REQUIRE(changed[0].layer_id == l1);
    REQUIRE(changed[0].new_type == qiv::hwc3::CompositionType::Client);

    // Set client target ColorBuffer host handle (77) + 128-bit token and present!
    const qiv::hwc3::ColorBufferRef zero_id{0u, {1u}};
    const qiv::hwc3::ColorBufferRef zero_tok{77u, {}};
    const qiv::hwc3::ColorBufferRef valid_target{
        77u, {0x01u, 0x02u, 0x03u, 0x04u, 0x05u, 0x06u, 0x07u, 0x08u,
              0x09u, 0x0Au, 0x0Bu, 0x0Cu, 0x0Du, 0x0Eu, 0x0Fu, 0x10u}};
    REQUIRE_FALSE(composer.has_client_target());
    REQUIRE_FALSE(composer.set_client_target(zero_id));
    REQUIRE_FALSE(composer.set_client_target(zero_tok));
    REQUIRE(composer.set_client_target(valid_target));
    REQUIRE(composer.has_client_target());
    REQUIRE(composer.present_display(out_fence));
    REQUIRE(posted_targets.size() == 1u);
    REQUIRE(posted_targets[0].host_handle == 77u);
    REQUIRE(posted_targets[0].token == valid_target.token);
    REQUIRE(out_fence == 100);
    REQUIRE(composer.presented_frames() == 1ULL);

    // HWC3 V3 LayerCommand CREATE/DESTROY lifecycle via ensure_layer + destroy_layer.
    composer.ensure_layer(42ULL);
    REQUIRE(composer.set_layer_composition(42ULL, qiv::hwc3::CompositionType::Device));
    const auto v3_changed = composer.validate_display();
    REQUIRE(v3_changed.size() == 1u);
    REQUIRE(v3_changed[0].layer_id == 42ULL);
    REQUIRE(composer.destroy_layer(42ULL));
    REQUIRE_FALSE(composer.destroy_layer(42ULL));

    // VSync deadline advancement produces strictly monotonic timestamps.
    const uint64_t t0 = 1'000'000'000ULL;
    const uint64_t t1 = qiv::hwc3::next_vsync_deadline_ns(t0, t0 + 5'000'000ULL, 16'666'666ULL);
    REQUIRE(t1 == t0 + 16'666'666ULL);
    const uint64_t t2 = qiv::hwc3::next_vsync_deadline_ns(t0, t0 + 40'000'000ULL, 16'666'666ULL);
    REQUIRE(t2 == t0 + 3ULL * 16'666'666ULL);

    // Dynamic HWC3 boot property parsing & safe clamping (Review Focus #3).
    const auto d_fhd = qiv::hwc3::parse_display_config("1920", "1080", "280", "120");
    REQUIRE(d_fhd.width == 1920u);
    REQUIRE(d_fhd.height == 1080u);
    REQUIRE(d_fhd.dpi == 280u);
    REQUIRE(d_fhd.refresh_hz == 120u);

    const auto d_4k = qiv::hwc3::parse_display_config("3840", "2160", "480", "60");
    REQUIRE(d_4k.width == 3840u);
    REQUIRE(d_4k.height == 2160u);
    REQUIRE(d_4k.dpi == 480u);
    REQUIRE(d_4k.refresh_hz == 60u);

    const auto d_portrait = qiv::hwc3::parse_display_config("720", "1280", "240", "60");
    REQUIRE(d_portrait.width == 720u);
    REQUIRE(d_portrait.height == 1280u);
    REQUIRE(d_portrait.dpi == 240u);
    REQUIRE(d_portrait.refresh_hz == 60u);

    const auto d_bad = qiv::hwc3::parse_display_config("abc", "-1", "9999", "999");
    REQUIRE(d_bad.width == 1280u);
    REQUIRE(d_bad.height == 720u);
    REQUIRE(d_bad.dpi == 640u);
    REQUIRE(d_bad.refresh_hz == 60u);

    qiv::hwc3::QivHwc3Composer dyn_comp(d_fhd, {});
    REQUIRE(dyn_comp.width() == 1920u);
    REQUIRE(dyn_comp.height() == 1080u);
    REQUIRE(dyn_comp.dpi() == 280u);
    REQUIRE(dyn_comp.vsync_period_ns() == qiv::hwc3::vsync_period_ns_for_hz(120u));
}

TEST_CASE("QivHwc3Composer exposes multi-mode 60-240Hz + rotated group and phase-aligns VSync deadlines", "[hal][hwc3][multimode]") {
    const qiv::hwc3::DisplayConfig boot_cfg{1920u, 1080u, 320u, 120u};
    qiv::hwc3::QivHwc3Composer comp(boot_cfg, {});

    // Non-square panel exposes 12 modes: 6 in configGroup 0 (1920x1080) + 6 in configGroup 1 (1080x1920).
    const auto& modes = comp.modes();
    REQUIRE(modes.size() == 12u);
    REQUIRE(comp.preferred_boot_config_id() == 2); // 120 Hz in {60, 90, 120, 144, 165, 240}
    REQUIRE(comp.active_config_id() == 2);
    REQUIRE(comp.vsync_period_ns() == qiv::hwc3::vsync_period_ns_for_hz(120u));

    const uint32_t expected_hz[6] = {60u, 90u, 120u, 144u, 165u, 240u};
    for (int32_t i = 0; i < 6; ++i) {
        const auto* m0 = comp.find_mode(i);
        REQUIRE(m0 != nullptr);
        REQUIRE(m0->config_id == i);
        REQUIRE(m0->config_group == 0);
        REQUIRE(m0->width == 1920u);
        REQUIRE(m0->height == 1080u);
        REQUIRE(m0->dpi == 320u);
        REQUIRE(m0->refresh_hz == expected_hz[i]);
        REQUIRE(m0->vsync_period_ns == qiv::hwc3::vsync_period_ns_for_hz(expected_hz[i]));

        const auto* m1 = comp.find_mode(6 + i);
        REQUIRE(m1 != nullptr);
        REQUIRE(m1->config_id == 6 + i);
        REQUIRE(m1->config_group == 1);
        REQUIRE(m1->width == 1080u);
        REQUIRE(m1->height == 1920u);
        REQUIRE(m1->dpi == 420u); // Standard Play Store Portrait FHD bucket
        REQUIRE(m1->refresh_hz == expected_hz[i]);
        REQUIRE(m1->vsync_period_ns == qiv::hwc3::vsync_period_ns_for_hz(expected_hz[i]));
    }

    // parse_display_config accepts 165/240 Hz and rejects unsupported 360/480 Hz back to 60 Hz.
    REQUIRE(qiv::hwc3::parse_display_config("2560", "1440", "420", "165").refresh_hz == 165u);
    REQUIRE(qiv::hwc3::parse_display_config("3840", "2160", "480", "240").refresh_hz == 240u);
    REQUIRE(qiv::hwc3::parse_display_config("1920", "1080", "320", "360").refresh_hz == 60u);
    REQUIRE(qiv::hwc3::parse_display_config("1920", "1080", "320", "480").refresh_hz == 60u);

    // Same-group refresh switch requires no display refresh; cross-group rotation switch does.
    REQUIRE_FALSE(comp.requires_refresh_for_switch(0));
    REQUIRE_FALSE(comp.requires_refresh_for_switch(4)); // 165 Hz same group
    REQUIRE(comp.requires_refresh_for_switch(8));       // 120 Hz rotated group
    REQUIRE(comp.set_active_config(0));
    REQUIRE(comp.active_config_id() == 0);
    REQUIRE(comp.vsync_period_ns() == qiv::hwc3::vsync_period_ns_for_hz(60u));
    REQUIRE(comp.width() == 1920u);
    REQUIRE(comp.height() == 1080u);

    REQUIRE(comp.set_active_config(8));
    REQUIRE(comp.active_config_id() == 8);
    REQUIRE(comp.width() == 1080u);
    REQUIRE(comp.height() == 1920u);
    REQUIRE(comp.dpi() == 420u);
    REQUIRE(comp.vsync_period_ns() == qiv::hwc3::vsync_period_ns_for_hz(120u));

    // Review Focus #1: out-of-range config IDs fail closed without mutating active config.
    REQUIRE(comp.find_mode(-1) == nullptr);
    REQUIRE(comp.find_mode(99) == nullptr);
    REQUIRE_FALSE(comp.set_active_config(-1));
    REQUIRE_FALSE(comp.set_active_config(99));
    REQUIRE(comp.active_config_id() == 8);
    REQUIRE(comp.width() == 1080u);
    REQUIRE(comp.height() == 1920u);

    // Square panel exposes only configGroup 0 (6 refresh modes).
    qiv::hwc3::QivHwc3Composer square(qiv::hwc3::DisplayConfig{1080u, 1080u, 320u, 165u}, {});
    REQUIRE(square.modes().size() == 6u);
    REQUIRE(square.preferred_boot_config_id() == 4); // 165 Hz

    // Host DXGI/DWM VBlank phase alignment & idle-AFK FPS cap + fail-closed invalid host periods.
    const uint64_t period_60 = qiv::hwc3::vsync_period_ns_for_hz(60u); // 16'666'666 ns
    const uint64_t origin = 1'000'000'000ULL;
    const uint64_t now = origin + 5'000'000ULL;
    const uint64_t host_phase = 2'000'000ULL;
    const uint64_t aligned = qiv::hwc3::align_vsync_deadline_ns(
        origin, now, period_60, host_phase, period_60, /*host_target_hz=*/0u);
    REQUIRE(aligned > now);
    REQUIRE(aligned <= now + period_60);
    REQUIRE((aligned % period_60) == host_phase);

    // Idle-AFK cap (15 Hz -> exact integer multiple of active period) stretches effective period
    // cleanly with 0 synthetic phase drift against Android SurfaceFlinger VSyncPredictor (Minor #2).
    const uint64_t idle_period_60 = qiv::hwc3::effective_vsync_period_ns(period_60, 15u);
    REQUIRE((idle_period_60 % period_60) == 0ULL);
    REQUIRE(idle_period_60 == period_60 * 4ULL);
    const uint64_t idle_dl = qiv::hwc3::align_vsync_deadline_ns(
        origin, now, period_60, 0ULL, period_60, /*host_target_hz=*/15u);
    REQUIRE(idle_dl > now);
    REQUIRE(idle_dl <= now + idle_period_60);
    REQUIRE((idle_dl % idle_period_60) == 0ULL);

    // Exhaustive integer-multiple invariant across all HWC3 modes {60,90,120,144,165,240} x idle caps {10,15,30}.
    for (uint32_t mode_hz : {60u, 90u, 120u, 144u, 165u, 240u}) {
        const uint64_t mp = qiv::hwc3::vsync_period_ns_for_hz(mode_hz);
        for (uint32_t cap_hz : {10u, 15u, 30u}) {
            const uint64_t cap_p = qiv::hwc3::vsync_period_ns_for_hz(cap_hz);
            const uint64_t ep = qiv::hwc3::effective_vsync_period_ns(mp, cap_hz);
            const uint64_t diff = (ep > cap_p) ? (ep - cap_p) : (cap_p - ep);
            REQUIRE(diff <= (mp / 2ULL) + 1ULL);
            REQUIRE((ep % mp) == 0ULL);
        }
    }

    // Deferred Minor #3: next_vsync_deadline_ns must saturate without unsigned wrap when
    // origin_ns == 0, now_ns == UINT64_MAX, period_ns == 1.
    REQUIRE(qiv::hwc3::next_vsync_deadline_ns(0ULL, UINT64_MAX, 1ULL) == UINT64_MAX);
    REQUIRE(qiv::hwc3::next_vsync_deadline_ns(100ULL, UINT64_MAX, 1ULL) == UINT64_MAX);

    // Hostile / zero / out-of-range host periods fall back cleanly to local next_vsync_deadline_ns.
    const uint64_t fallback_expected = qiv::hwc3::next_vsync_deadline_ns(origin, now, period_60);
    REQUIRE(qiv::hwc3::align_vsync_deadline_ns(origin, now, period_60, 999ULL, 0ULL, 0u) == fallback_expected);
    REQUIRE(qiv::hwc3::align_vsync_deadline_ns(origin, now, period_60, 999ULL, 100ULL, 0u) == fallback_expected);
    REQUIRE(qiv::hwc3::align_vsync_deadline_ns(origin, now, period_60, 999ULL, 999'999'999ULL, 0u) == fallback_expected);
}

TEST_CASE("QivAdbShmemFramer reassembles 1 MiB frames, enforces header bounds, and resets cleanly on host disconnect", "[hal][adbd]") {
    qiv::adbd::QivAdbFramer framer;

    // Build a 1 MiB ADB WRTE message split across 3 arbitrary byte chunks.
    const uint32_t payload_len = QIV_ADB_MAX_PAYLOAD;
    std::vector<uint8_t> payload(payload_len);
    for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<uint8_t>((i * 31u + 7u) & 0xFFu);
    }

    QivAdbMessageHeader hdr{};
    hdr.command = QIV_ADB_CMD_WRTE;
    hdr.arg0 = 1u;
    hdr.arg1 = 2u;
    hdr.data_length = payload_len;
    hdr.data_check = qiv::adbd::compute_adb_sum(payload.data(), payload.size());
    hdr.magic = hdr.command ^ 0xFFFFFFFFu;

    std::vector<uint8_t> wire(sizeof(QivAdbMessageHeader) + payload.size());
    std::memcpy(wire.data(), &hdr, sizeof(QivAdbMessageHeader));
    std::memcpy(wire.data() + sizeof(QivAdbMessageHeader), payload.data(), payload.size());

    std::vector<qiv::adbd::AdbPacket> packets;
    const size_t c1 = 12u; // Partial header
    const size_t c2 = 4096u;
    REQUIRE(framer.feed(wire.data(), c1, packets) == qiv::adbd::FeedStatus::Ok);
    REQUIRE(packets.empty());
    REQUIRE(framer.feed(wire.data() + c1, c2, packets) == qiv::adbd::FeedStatus::Ok);
    REQUIRE(packets.empty());
    REQUIRE(framer.feed(wire.data() + c1 + c2, wire.size() - c1 - c2, packets) == qiv::adbd::FeedStatus::Ok);
    REQUIRE(packets.size() == 1u);
    REQUIRE(packets[0].header.command == hdr.command);
    REQUIRE(packets[0].payload.size() == payload_len);
    REQUIRE(packets[0].payload == payload);

    // Oversized payload (> QIV_ADB_MAX_PAYLOAD) rejected cleanly.
    QivAdbMessageHeader bad_hdr = hdr;
    bad_hdr.data_length = QIV_ADB_MAX_PAYLOAD + 1u;
    REQUIRE(framer.feed(reinterpret_cast<const uint8_t*>(&bad_hdr), sizeof(bad_hdr), packets) ==
            qiv::adbd::FeedStatus::ProtocolError);

    // Review Focus #3: Host disconnect -> reset() -> clean reconnect accepts new A_CNXN packet!
    framer.reset();
    packets.clear();
    QivAdbMessageHeader cnxn{};
    cnxn.command = QIV_ADB_CMD_CNXN;
    cnxn.arg0 = QIV_ADB_PROTOCOL_VERSION;
    cnxn.arg1 = QIV_ADB_MAX_PAYLOAD;
    cnxn.data_length = 0u;
    cnxn.data_check = 0u;
    cnxn.magic = cnxn.command ^ 0xFFFFFFFFu;
    REQUIRE(framer.feed(reinterpret_cast<const uint8_t*>(&cnxn), sizeof(cnxn), packets) ==
            qiv::adbd::FeedStatus::Ok);
    REQUIRE(packets.size() == 1u);
    REQUIRE(packets[0].header.command == QIV_ADB_CMD_CNXN);
    REQUIRE(packets[0].header.arg0 == QIV_ADB_PROTOCOL_VERSION);
}

TEST_CASE("QivAudioHal validates 48 kHz stereo PCM framing, bounds, and chunked /dev/qiv_audio writes", "[hal][audio]") {
    using qiv::audio::QivAudioConfig;
    using qiv::audio::QivAudioSink;

    const QivAudioConfig cfg{};
    REQUIRE(cfg.sample_rate == 48000u);
    REQUIRE(cfg.channels == 2u);
    REQUIRE(cfg.bytes_per_sample == 2u);
    REQUIRE(cfg.frame_bytes() == 4u);
    REQUIRE(qiv::audio::validate_pcm_buffer(cfg, 1920u)); // 10 ms stereo S16LE
    REQUIRE_FALSE(qiv::audio::validate_pcm_buffer(cfg, 0u));
    REQUIRE_FALSE(qiv::audio::validate_pcm_buffer(cfg, 3u)); // Misaligned frame
    REQUIRE_FALSE(qiv::audio::validate_pcm_buffer(cfg, 16u * 1024u * 1024u)); // Oversized

    std::vector<uint8_t> written;
    size_t write_calls = 0u;
    QivAudioSink sink(cfg, [&](const uint8_t* data, size_t len) -> int64_t {
        ++write_calls;
        // Simulate partial writes of at most 512 bytes to verify loop completeness.
        const size_t n = std::min<size_t>(len, 512u);
        written.insert(written.end(), data, data + n);
        return static_cast<int64_t>(n);
    });

    std::vector<uint8_t> pcm(1920u, 0x5Au);
    const auto res = sink.write_pcm(pcm.data(), pcm.size());
    REQUIRE(res == 1920u);
    REQUIRE(write_calls == 4u);
    REQUIRE(written == pcm);
    REQUIRE(sink.frames_written() == 480ULL);

    // Reject misaligned write without invoking transport.
    REQUIRE(sink.write_pcm(pcm.data(), 5u) == 0u);
    REQUIRE(sink.frames_written() == 480ULL);
}

TEST_CASE("Android device tree ships touch IDC, keylayout, Ethernet eth0, keep-awake, and virtual battery config", "[hal][config]") {
    const std::string idc = read_repo_file("guest/android/device/qiv/qivplayer/qiv_touch.idc");
    REQUIRE(idc.find("touch.deviceType = touchScreen") != std::string::npos);
    REQUIRE(idc.find("touch.orientationAware = 1") != std::string::npos);

    const std::string kl = read_repo_file("guest/android/device/qiv/qivplayer/qiv_kbd.kl");
    REQUIRE(kl.find("key 52") != std::string::npos);
    REQUIRE(kl.find("PERIOD") != std::string::npos);
    REQUIRE(kl.find("key 53") != std::string::npos);
    REQUIRE(kl.find("SLASH") != std::string::npos);
    REQUIRE(kl.find("key 39") != std::string::npos);
    REQUIRE(kl.find("SEMICOLON") != std::string::npos);
    REQUIRE(kl.find("key 12") != std::string::npos);
    REQUIRE(kl.find("MINUS") != std::string::npos);
    REQUIRE(kl.find("key 158") != std::string::npos);
    REQUIRE(kl.find("BACK") != std::string::npos);
    REQUIRE(kl.find("key 172") != std::string::npos);
    REQUIRE(kl.find("HOME") != std::string::npos);
    REQUIRE(kl.find("key 580") != std::string::npos);
    REQUIRE(kl.find("APP_SWITCH") != std::string::npos);
    REQUIRE(kl.find("key 115") != std::string::npos);
    REQUIRE(kl.find("VOLUME_UP") != std::string::npos);
    REQUIRE(kl.find("key 114") != std::string::npos);
    REQUIRE(kl.find("VOLUME_DOWN") != std::string::npos);
    REQUIRE(kl.find("key 116") != std::string::npos);
    REQUIRE(kl.find("POWER") != std::string::npos);

    const std::string unavail = read_repo_file("guest/android/device/qiv/qivplayer/qiv_unavailable_features.xml");
    REQUIRE(unavail.find("android.hardware.bluetooth") != std::string::npos);
    REQUIRE(unavail.find("android.hardware.bluetooth_le") != std::string::npos);
    REQUIRE(unavail.find("<unavailable-feature") != std::string::npos);

    const std::string mk = read_repo_file("guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk");
    REQUIRE(mk.find("qiv_unavailable_features.xml") != std::string::npos);
    REQUIRE(mk.find("android.hardware.ethernet.xml") != std::string::npos);
    REQUIRE(mk.find("PRODUCT_MODEL := QivPlayer") != std::string::npos);
    REQUIRE(mk.find("QivPlayer x86_64") == std::string::npos);
    REQUIRE(mk.find("android.hardware.wifi.xml") != std::string::npos);
    REQUIRE(mk.find("wificond") != std::string::npos);
    REQUIRE(mk.find("wpa_supplicant") != std::string::npos);
    REQUIRE(mk.find("android.hardware.wifi-service") != std::string::npos);
    REQUIRE(mk.find("qiv_setup_wifi") != std::string::npos);
    REQUIRE(mk.find("wifi.interface=wlan0") != std::string::npos);
    REQUIRE(mk.find("ro.radio.noril=yes") == std::string::npos);
    REQUIRE(mk.find("android.hardware.radio-service.qiv") != std::string::npos);
    REQUIRE(mk.find("TeleService") != std::string::npos);
    REQUIRE(mk.find("android.hardware.telephony.gsm.xml") != std::string::npos);
    REQUIRE(mk.find("android.hardware.telephony.subscription.xml") != std::string::npos);
    REQUIRE(mk.find("webview") != std::string::npos);
    REQUIRE(mk.find("Launcher3QuickStep") != std::string::npos);
    REQUIRE(mk.find("Launcher3QuickStepGo") == std::string::npos);
    REQUIRE(mk.find("handheld_core_hardware.xml") != std::string::npos);
    REQUIRE(mk.find("Browser2") == std::string::npos);
    REQUIRE(mk.find("Gallery2") != std::string::npos);
    REQUIRE(mk.find("Camera2") != std::string::npos);
    REQUIRE(mk.find("Contacts") != std::string::npos);
    REQUIRE(mk.find("StorageManager") != std::string::npos);
    REQUIRE(mk.find("WallpaperPicker2") != std::string::npos);
    REQUIRE(mk.find("SettingsIntelligence") != std::string::npos);
    REQUIRE(mk.find("android.hardware.camera.provider@2.7-service-google") != std::string::npos);
    REQUIRE(mk.find("emu_camera_depth.json") != std::string::npos);
    REQUIRE(mk.find("media_profiles_V1_0.xml") != std::string::npos);
    REQUIRE(mk.find("tune2fs") != std::string::npos);
    REQUIRE(mk.find("qiv_chromium_policy.xml") != std::string::npos);
    REQUIRE(mk.find("QivAppCloner") == std::string::npos);
    REQUIRE(mk.find("-include device/qiv/qivplayer/prebuilt_apps/prebuilt_apps.mk") != std::string::npos);
    REQUIRE(mk.find("fw.max_users=10") != std::string::npos);
    REQUIRE(mk.find("fw.max_users=4") == std::string::npos);
    REQUIRE(mk.find("com.android.hardware.gatekeeper.nonsecure") != std::string::npos);
    REQUIRE(mk.find("android.hardware.gatekeeper-service.nonsecure") == std::string::npos);

    const std::string chr_policy = read_repo_file("guest/android/device/qiv/qivplayer/qiv_chromium_policy.xml");
    REQUIRE(chr_policy.find("org.chromium.chrome") != std::string::npos);
    REQUIRE(chr_policy.find("BrowserSignin") != std::string::npos);
    REQUIRE(chr_policy.find("SyncDisabled") != std::string::npos);
    REQUIRE(chr_policy.find("GlicSettings") != std::string::npos);

    const std::string egl_src = read_repo_file("guest/android/hardware/qiv/gl/egl_android.cpp");
    REQUIRE(egl_src.find("HAL_PIXEL_FORMAT_RGBX_8888") != std::string::npos);
    REQUIRE(egl_src.find("HAL_PIXEL_FORMAT_RGB_565") != std::string::npos);

    const std::string sync_apps = read_repo_file("tools/sync_consumer_apps.sh");
    REQUIRE(sync_apps.find("sha256sum") != std::string::npos);
    REQUIRE(sync_apps.find("Chromium.apk") != std::string::npos);
    REQUIRE(sync_apps.find("chromium-browser-snapshots") != std::string::npos);
    REQUIRE(sync_apps.find("uazo/cromite") == std::string::npos);
    REQUIRE(sync_apps.find("FossifyOrg/Gallery") == std::string::npos);

    const std::string manifest = read_repo_file("guest/android/device/qiv/qivplayer/manifest_qiv.xml");
    REQUIRE(manifest.find("android.hardware.radio.config") != std::string::npos);
    REQUIRE(manifest.find("android.hardware.radio.sim") != std::string::npos);
    REQUIRE(manifest.find("android.hardware.radio.network") != std::string::npos);
    REQUIRE(manifest.find("android.hardware.radio.modem") != std::string::npos);
    REQUIRE(manifest.find("android.hardware.radio.data") != std::string::npos);

    const std::string rc = read_repo_file("guest/android/device/qiv/qivplayer/init.qivplayer.rc");
    REQUIRE(rc.find("ifup eth0") != std::string::npos);
    REQUIRE(rc.find("qiv_setup_wifi") != std::string::npos);
    REQUIRE(rc.find("ro.boot.qiv_net_mode=eth") != std::string::npos);
    REQUIRE(rc.find("u:r:shell:s0") == std::string::npos);

    const std::string sys_rc = read_repo_file("guest/android/device/qiv/qivplayer/init.qivplayer.system_ext.rc");
    REQUIRE(sys_rc.find("setprop fw.max_users 10") != std::string::npos);
    REQUIRE(sys_rc.find("setprop fw.max_users 4") == std::string::npos);
    REQUIRE(sys_rc.find("service qiv-boot-setup /system/system_ext/bin/qiv_boot_complete.sh") != std::string::npos);
    REQUIRE(sys_rc.find("u:r:shell:s0") == std::string::npos);
    REQUIRE(sys_rc.find("ro.boot.qiv_gms_overlay=1") != std::string::npos);
    REQUIRE(sys_rc.find("/dev/block/qiv_blk3") != std::string::npos);
    REQUIRE(sys_rc.find("defcontext=u:object_r:system_file:s0") != std::string::npos);
    REQUIRE(sys_rc.find("mount overlay overlay /system/product") != std::string::npos);

    const std::string boot_sh = read_repo_file("guest/android/device/qiv/qivplayer/qiv_boot_complete.sh");
    REQUIRE(boot_sh.find("ro.boot.qiv_device_name") != std::string::npos);
    REQUIRE(boot_sh.find("/sys/module/virt_wifi/parameters/ssid") != std::string::npos);
    REQUIRE(boot_sh.find("stay_on_while_plugged_in 7") != std::string::npos);
    REQUIRE(boot_sh.find("screen_off_timeout") != std::string::npos);
    REQUIRE(boot_sh.find("2147483647") != std::string::npos);
    REQUIRE(boot_sh.find("screensaver_enabled 0") != std::string::npos);
    REQUIRE(boot_sh.find("doze_enabled 0") != std::string::npos);
    REQUIRE(boot_sh.find("cmd power wakeup") != std::string::npos);
    REQUIRE(boot_sh.find("cmd window dismiss-keyguard") != std::string::npos);
    // Phase 7B.3: realistic non-charging battery state is owned by android.hardware.health-service.qiv;
    // qiv_boot_complete.sh must not freeze BatteryService via `cmd battery set`.
    REQUIRE(boot_sh.find("cmd battery set") == std::string::npos);

    const std::string uev = read_repo_file("guest/android/device/qiv/qivplayer/ueventd.qivplayer.rc");
    REQUIRE(uev.find("/dev/qiv_audio") != std::string::npos);
    REQUIRE(uev.find("/dev/block/qiv_blk3") != std::string::npos);

    const std::string fc = read_repo_file("guest/android/device/qiv/qivplayer/sepolicy/file_contexts");
    REQUIRE(fc.find("/dev/block/qiv_blk3") != std::string::npos);
    REQUIRE(fc.find("/dev/block/zram0") != std::string::npos);
    REQUIRE(fc.find("same_process_hal_file") != std::string::npos);

    const std::string sc = read_repo_file("guest/android/device/qiv/qivplayer/sepolicy/service_contexts");
    REQUIRE(sc.find("mapper/qiv") != std::string::npos);
    REQUIRE(sc.find("hal_graphics_mapper_service") != std::string::npos);
    REQUIRE(sc.find("android.hardware.security.sharedsecret.ISharedSecret/gatekeeper") != std::string::npos);
    REQUIRE(sc.find("hal_gatekeeper_service") != std::string::npos);

    const std::string boot_te =
        read_repo_file("guest/android/device/qiv/qivplayer/sepolicy_system_ext/private/qiv_boot_setup.te");
    REQUIRE(boot_te.find("type qiv_boot_setup, domain, coredomain;") != std::string::npos);
    REQUIRE(boot_te.find("power_service") != std::string::npos);
    REQUIRE(boot_te.find("window_service") != std::string::npos);
    REQUIRE(boot_te.find("permissive") == std::string::npos);

    const std::string hal_te = read_repo_file("guest/android/device/qiv/qivplayer/sepolicy/qiv_hal.te");
    REQUIRE(hal_te.find("permissive") == std::string::npos);
    REQUIRE(hal_te.find("hal_client_domain(keystore, hal_gatekeeper)") != std::string::npos);

    const std::string prof = read_repo_file("host/app/android_profile.hpp");
    REQUIRE(prof.find("androidboot.selinux=enforcing") != std::string::npos);
    REQUIRE(prof.find("androidboot.selinux=permissive") == std::string::npos);
}

TEST_CASE("QivVkResourceTracker resolves Gralloc hostHandles, tracks Vulkan handles, and reports ASTC/ETC2 features", "[hal][vulkan]") {
    using qiv::vk::QivVkDeviceCaps;
    using qiv::vk::QivVkResourceTracker;

    const QivVkDeviceCaps caps = qiv::vk::default_qiv_vk_caps();
    REQUIRE(caps.api_version == qiv::gfx::kVkApiVersion1_2); // D5: honest cap at Vulkan 1.2
    REQUIRE(caps.vendor_id == 0x1AE0u);
    REQUIRE(caps.device_id == 0xC0DEu);
    REQUIRE(caps.supports_etc2);
    REQUIRE(caps.supports_astc_ldr);
    REQUIRE(caps.supports_timeline_semaphore);
    REQUIRE(caps.supports_android_native_buffer);

    QivVkResourceTracker tracker;
    REQUIRE(tracker.live_image_count() == 0u);

    // Valid Gralloc handle resolves its exact host ColorBuffer handle.
    const uint8_t kVkTok[QIV_GRALLOC_TOKEN_BYTES] = {
        0xA1u, 0xB2u, 0xC3u, 0xD4u, 0xE5u, 0xF6u, 0x07u, 0x18u,
        0x29u, 0x3Au, 0x4Bu, 0x5Cu, 0x6Du, 0x7Eu, 0x8Fu, 0x90u};
    QivGrallocHandle gh{};
    qiv_gralloc_handle_init(&gh, 777u, 1280u, 720u, 1280u, 0x34324152u,
                            QIV_GRALLOC_USAGE_GPU_RENDER_TARGET, -1, kVkTok);
    const auto resolved = qiv::vk::resolve_gralloc_host_handle(&gh);
    REQUIRE(resolved.has_value());
    REQUIRE(*resolved == 777u);

    // Corrupt Gralloc magic, zero host_handle, 8-int legacy handle, or zero token MUST be rejected.
    QivGrallocHandle bad_gh = gh;
    bad_gh.magic = 0xBAD00000u;
    REQUIRE_FALSE(qiv::vk::resolve_gralloc_host_handle(&bad_gh).has_value());
    bad_gh = gh;
    bad_gh.num_ints = 8;
    REQUIRE_FALSE(qiv::vk::resolve_gralloc_host_handle(&bad_gh).has_value());
    constexpr uint8_t kZeroVkTok[QIV_GRALLOC_TOKEN_BYTES] = {};
    QivGrallocHandle zero_tok_gh{};
    qiv_gralloc_handle_init(&zero_tok_gh, 777u, 1280u, 720u, 1280u, 0x34324152u,
                            QIV_GRALLOC_USAGE_GPU_RENDER_TARGET, -1, kZeroVkTok);
    REQUIRE_FALSE(qiv::vk::resolve_gralloc_host_handle(&zero_tok_gh).has_value());
    REQUIRE_FALSE(qiv::vk::resolve_gralloc_host_handle(nullptr).has_value());

    // CWE-14: qiv::secure_zero clears sensitive token buffers without dead-store elimination.
    std::array<uint8_t, QIV_GRALLOC_TOKEN_BYTES> scratch_tok{};
    std::memcpy(scratch_tok.data(), kVkTok, scratch_tok.size());
    qiv::secure_zero(std::span<uint8_t>{scratch_tok});
    for (uint8_t b : scratch_tok) {
        REQUIRE(b == 0u);
    }

    // Register & release Vulkan swapchain/Gralloc image handles cleanly.
    const uint64_t img_id = tracker.register_image(1280u, 720u, *resolved);
    REQUIRE(img_id != 0ULL);
    REQUIRE(tracker.live_image_count() == 1u);
    const auto img_info = tracker.find_image(img_id);
    REQUIRE(img_info.has_value());
    REQUIRE(img_info->host_color_buffer == 777u);
    REQUIRE(img_info->width == 1280u);
    REQUIRE(img_info->height == 720u);

    REQUIRE(tracker.destroy_image(img_id));
    REQUIRE_FALSE(tracker.destroy_image(img_id));
    REQUIRE(tracker.live_image_count() == 0u);

    // Packet builder uses generated Khronos vk.xml opcode IDs.
    const auto pkt = qiv::vk::build_vk_wire_header(QIV_VK_OP_vkQueueSubmit, 16u, 99ULL);
    REQUIRE(pkt.opcode == QIV_VK_OP_vkQueueSubmit);
    REQUIRE(pkt.packet_len == 16u);
    REQUIRE(pkt.sync_id == 99ULL);
}

TEST_CASE("OpenBook berberis.pcache v2 validates checksums, HotPcRegistry ASLR relocation, clamping, and removes duplicate binfmt_misc", "[hal][pcache]") {
    using qiv::pcache::HotPcRegistry;
    using qiv::pcache::PcacheEntry;
    using qiv::pcache::PcacheLoadStatus;
    using qiv::pcache::QivPcacheHeader;

    static_assert(qiv::pcache::kPcacheVersion == 2u);
    static_assert(qiv::pcache::kMaxPcacheEntriesPerLib == 4096u);
    static_assert(qiv::pcache::kPcacheFlagHotGear2 == 1u);

    const uint64_t fp = qiv::pcache::compute_library_fingerprint("/data/app/libqiv_arm64_game.so", 65536ULL, 1700000000ULL);
    REQUIRE(fp != 0ULL);

    const std::vector<PcacheEntry> orig = {
        {0x1000ULL, 32u, qiv::pcache::kPcacheFlagHotGear2},
        {0x1400ULL, 48u, qiv::pcache::kPcacheFlagHotGear2},
        {0x2800ULL, 16u, qiv::pcache::kPcacheFlagHotGear2},
    };
    const auto blob = qiv::pcache::serialize_pcache(fp, orig);
    REQUIRE(blob.size() == sizeof(QivPcacheHeader) + orig.size() * sizeof(PcacheEntry));

    // Valid v2 hit round-trip.
    std::vector<PcacheEntry> loaded;
    REQUIRE(qiv::pcache::validate_and_load_pcache(blob.data(), blob.size(), fp, loaded) == PcacheLoadStatus::Hit);
    REQUIRE(loaded.size() == orig.size());
    REQUIRE(loaded[1].guest_offset == 0x1400ULL);
    REQUIRE(loaded[1].insn_count == 48u);

    // Fingerprint mismatch (updated APK binary) returns Miss so cache regenerates.
    REQUIRE(qiv::pcache::validate_and_load_pcache(blob.data(), blob.size(), fp ^ 1ULL, loaded) == PcacheLoadStatus::Miss);

    // Stale v1 header (version == 1) MUST return Corrupt so runtime unlinks and regenerates cleanly.
    auto stale_v1 = blob;
    QivPcacheHeader v1_hdr{};
    std::memcpy(&v1_hdr, stale_v1.data(), sizeof(v1_hdr));
    v1_hdr.version = 1u;
    std::memcpy(stale_v1.data(), &v1_hdr, sizeof(v1_hdr));
    REQUIRE(qiv::pcache::validate_and_load_pcache(stale_v1.data(), stale_v1.size(), fp, loaded) ==
            PcacheLoadStatus::Corrupt);

    // Corrupted payload bitflip MUST be caught by FNV-1a checksum (Review Focus #5).
    auto corrupt_payload = blob;
    corrupt_payload.back() ^= 0xFFu;
    REQUIRE(qiv::pcache::validate_and_load_pcache(corrupt_payload.data(), corrupt_payload.size(), fp, loaded) ==
            PcacheLoadStatus::Corrupt);

    // Corrupted magic and truncated files MUST be caught safely.
    auto corrupt_magic = blob;
    corrupt_magic[0] ^= 0xAAu;
    REQUIRE(qiv::pcache::validate_and_load_pcache(corrupt_magic.data(), corrupt_magic.size(), fp, loaded) ==
            PcacheLoadStatus::Corrupt);
    REQUIRE(qiv::pcache::validate_and_load_pcache(blob.data(), 12u, fp, loaded) ==
            PcacheLoadStatus::Corrupt);

    // ASLR relocation round-trip: record at base 0x7000'0000, serialize v2, reload at 0x7F00'0000.
    constexpr uint64_t kColdBase = 0x7000'0000ULL;
    constexpr uint64_t kWarmBase = 0x7F00'0000ULL;
    constexpr uint64_t kLibSpan = 0x0010'0000ULL;
    HotPcRegistry cold_reg;
    cold_reg.register_library("/data/app/libqiv_arm64_game.so", kColdBase, kColdBase + kLibSpan, fp, {});
    REQUIRE(cold_reg.record_hot_pc(kColdBase + 0x1040ULL));
    REQUIRE_FALSE(cold_reg.record_hot_pc(kColdBase + 0x1040ULL)); // Duplicate ignored
    REQUIRE(cold_reg.record_hot_pc(kColdBase + 0x4200ULL));
    REQUIRE(cold_reg.record_hot_pc(kColdBase + 0x9F80ULL));
    REQUIRE_FALSE(cold_reg.record_hot_pc(kColdBase + kLibSpan)); // Out-of-bounds ignored
    REQUIRE_FALSE(cold_reg.record_hot_pc(kColdBase - 4ULL));     // Below base ignored

    const auto exported = cold_reg.export_entries("/data/app/libqiv_arm64_game.so");
    REQUIRE(exported.size() == 3u);
    const auto v2_blob = qiv::pcache::serialize_pcache(fp, exported);

    std::vector<PcacheEntry> reloaded;
    REQUIRE(qiv::pcache::validate_and_load_pcache(v2_blob.data(), v2_blob.size(), fp, reloaded) ==
            PcacheLoadStatus::Hit);
    REQUIRE(reloaded.size() == 3u);

    HotPcRegistry warm_reg;
    warm_reg.register_library("/data/app/libqiv_arm64_game.so", kWarmBase, kWarmBase + kLibSpan, fp, reloaded);
    REQUIRE(warm_reg.warm_promotion_count() == 0ULL);
    REQUIRE(warm_reg.is_known_hot_pc(kWarmBase + 0x1040ULL));
    REQUIRE(warm_reg.is_known_hot_pc(kWarmBase + 0x4200ULL));
    REQUIRE(warm_reg.is_known_hot_pc(kWarmBase + 0x9F80ULL));
    REQUIRE_FALSE(warm_reg.is_known_hot_pc(kWarmBase + 0x1044ULL));
    REQUIRE_FALSE(warm_reg.is_known_hot_pc(kColdBase + 0x1040ULL)); // Old ASLR base does not match
    REQUIRE_FALSE(warm_reg.is_known_hot_pc(kWarmBase + kLibSpan));
    REQUIRE(warm_reg.warm_promotion_count() == 3ULL);

    // Clamping (> 4096 unique PCs), deduplication, and periodic atomic flush trigger every 64 new entries.
    constexpr uint64_t kClampBase = 0x7100'0000ULL;
    constexpr uint64_t kClampSpan = 0x0100'0000ULL;
    HotPcRegistry clamp_reg;
    clamp_reg.register_library("/data/app/libhuge.so", kClampBase, kClampBase + kClampSpan, fp ^ 0x55ULL, {});
    size_t flush_triggers = 0u;
    std::vector<PcacheEntry> flush_snapshot;
    for (uint64_t i = 0u; i < 5000u; ++i) {
        const uint64_t pc = kClampBase + i * 4ULL;
        const bool inserted = clamp_reg.record_hot_pc(pc, &flush_snapshot);
        if (i < qiv::pcache::kMaxPcacheEntriesPerLib) {
            REQUIRE(inserted);
            if (((i + 1u) % 64u) == 0u) {
                ++flush_triggers;
                REQUIRE(flush_snapshot.size() == i + 1u);
            } else {
                REQUIRE(flush_snapshot.empty());
            }
        } else {
            REQUIRE_FALSE(inserted);
            REQUIRE(flush_snapshot.empty());
        }
    }
    REQUIRE(flush_triggers == qiv::pcache::kMaxPcacheEntriesPerLib / 64u);
    REQUIRE(clamp_reg.export_entries("/data/app/libhuge.so").size() == qiv::pcache::kMaxPcacheEntriesPerLib);

    // Duplicate check does not trigger flush or grow entry count.
    REQUIRE_FALSE(clamp_reg.record_hot_pc(kClampBase, &flush_snapshot));
    REQUIRE(flush_snapshot.empty());

    // One-time warm promotion log latch claims strictly once per process.
    REQUIRE(warm_reg.try_claim_warm_promotion_log());
    REQUIRE_FALSE(warm_reg.try_claim_warm_promotion_log());

    // Early bootstrap flush milestones {1, 8, 32} + periodic 64-entry flushes thereafter
    // ensure small/medium libraries persist hot PCs before Android am force-stop (SIGKILL).
    {
        HotPcRegistry early_reg;
        constexpr uint64_t kEarlyBase = 0x7200'0000ULL;
        early_reg.register_library(
            "/data/app/libsmall.so", kEarlyBase, kEarlyBase + 0x10'0000ULL,
            fp ^ 0x123ULL, {}, "/data/user/0/com.qivplayer.test/berberis_pcache/u1000_small.pcache");
        std::vector<size_t> flushed_counts;
        std::vector<uint64_t> flushed_seqs;
        qiv::pcache::PcacheFlushBatch batch{};
        for (uint64_t i = 0u; i < 165u; ++i) {
            REQUIRE(early_reg.record_hot_pc_for_flush(kEarlyBase + i * 4ULL, &batch));
            if (!batch.entries.empty()) {
                flushed_counts.push_back(batch.entries.size());
                flushed_seqs.push_back(batch.flush_seq);
            }
        }
        REQUIRE(flushed_counts == std::vector<size_t>{1u, 8u, 32u, 96u, 160u});
        REQUIRE(flushed_seqs == std::vector<uint64_t>{1ULL, 2ULL, 3ULL, 4ULL, 5ULL});
    }

    // PcacheFlushCoordinator drops stale out-of-order snapshots & late empty seeds.
    {
        qiv::pcache::PcacheFlushCoordinator coord;
        const std::string cpath = "/data/user/0/com.qivplayer.test/berberis_pcache/u1000_order.pcache";
        std::vector<uint64_t> committed_seqs;
        auto writer = [&](const qiv::pcache::PcacheFlushBatch& b) {
            committed_seqs.push_back(b.flush_seq);
            return true;
        };

        qiv::pcache::PcacheFlushBatch b2{"/data/app/libx.so", cpath, fp, 2ULL, {{0x100ULL, 0u, 1u}}};
        qiv::pcache::PcacheFlushBatch b1{"/data/app/libx.so", cpath, fp, 1ULL, {{0x100ULL, 0u, 1u}}};
        qiv::pcache::PcacheFlushBatch b0{"/data/app/libx.so", cpath, fp, 0ULL, {}};
        qiv::pcache::PcacheFlushBatch b3{"/data/app/libx.so", cpath, fp, 3ULL, {{0x100ULL, 0u, 1u}}};

        REQUIRE(coord.commit_batch(b2, writer));
        REQUIRE_FALSE(coord.commit_batch(b1, writer)); // Stale seq=1 rejected
        REQUIRE_FALSE(coord.commit_batch(b0, writer)); // Late empty seed rejected
        REQUIRE(coord.commit_batch(b3, writer));
        REQUIRE(committed_seqs == std::vector<uint64_t>{2ULL, 3ULL});
        REQUIRE(coord.last_committed_seq(cpath) == 3ULL);
    }

    // Same-path reload at a non-overlapping ASLR base in one HotPcRegistry evicts stale slot.
    {
        HotPcRegistry reload_reg;
        constexpr uint64_t kBaseA = 0x7000'0000ULL;
        constexpr uint64_t kBaseB = 0x7F00'0000ULL;
        reload_reg.register_library(
            "/data/app/libreload.so", kBaseA, kBaseA + 0x10'0000ULL,
            fp, {}, "/data/user/0/com.qivplayer.test/berberis_pcache/u1000_reload.pcache");
        REQUIRE(reload_reg.record_hot_pc(kBaseA + 0x1200ULL));
        REQUIRE(reload_reg.library_count() == 1u);

        const auto saved = reload_reg.export_entries("/data/app/libreload.so");
        reload_reg.register_library(
            "/data/app/libreload.so", kBaseB, kBaseB + 0x10'0000ULL,
            fp, saved, "/data/user/0/com.qivplayer.test/berberis_pcache/u1000_reload.pcache");
        REQUIRE(reload_reg.library_count() == 1u);
        REQUIRE_FALSE(reload_reg.is_known_hot_pc(kBaseA + 0x1200ULL));
        REQUIRE(reload_reg.is_known_hot_pc(kBaseB + 0x1200ULL));
        REQUIRE(reload_reg.export_entries("/data/app/libreload.so").size() == 1u);
        REQUIRE(reload_reg.take_dirty_snapshots().empty());
    }

    // /proc/self/maps executable range discovery parser (pure portable):
    // merges multi-segment r-xp of the same file, NEVER merges distinct files with the same
    // basename, prefers ARM64 guest paths for bare basenames, and rejects partial-name matches.
    constexpr std::string_view kSampleMaps =
        "7000000000-7000080000 r-xp 00010000 fd:01 101 /system/lib64/libc.so\n"
        "7000080000-7000090000 r-xp 00090000 fd:01 101 /system/lib64/libc.so\n"
        "7a10000000-7a10050000 r-xp 00010000 fd:01 202 /system/lib64/arm64/libc.so\n"
        "7a10050000-7a10070000 r-xp 00060000 fd:01 202 /system/lib64/arm64/libc.so\n"
        "7f10000000-7f10040000 r--p 00000000 fd:01 12345 /data/app/libgame.so\n"
        "7f10040000-7f10240000 r-xp 00040000 fd:01 12345 /data/app/libgame.so\n"
        "7f10240000-7f10280000 r-xp 00240000 fd:01 12345 /data/app/libgame.so\n"
        "7f10280000-7f10290000 r--p 00280000 fd:01 12345 /data/app/libgame.so\n"
        "7b00000000-7b00040000 r-xp 00000000 fd:01 303 /data/app/lib/arm64-v8a/libfoobar.so\n"
        "7b10000000-7b10040000 r-xp 00000000 fd:01 304 /data/app/lib/arm64-v8a/mylibfoo.so\n";
    uint64_t parsed_base = 0ULL;
    uint64_t parsed_size = 0ULL;
    REQUIRE(qiv::pcache::parse_proc_maps_exec_range(kSampleMaps, "/data/app/libgame.so", parsed_base, parsed_size));
    REQUIRE(parsed_base == 0x7F10040000ULL);
    REQUIRE(parsed_size == 0x00240000ULL); // Both r-xp segments of /data/app/libgame.so merged
    REQUIRE(qiv::pcache::parse_proc_maps_exec_range(kSampleMaps, "libc.so", parsed_base, parsed_size));
    REQUIRE(parsed_base == 0x7A10000000ULL); // Prefers /arm64/ guest libc.so; never merges host+guest!
    REQUIRE(parsed_size == 0x00070000ULL);
    REQUIRE_FALSE(qiv::pcache::parse_proc_maps_exec_range(kSampleMaps, "libfoo.so", parsed_base, parsed_size));
    REQUIRE_FALSE(qiv::pcache::parse_proc_maps_exec_range(kSampleMaps, "/data/app/missing.so", parsed_base, parsed_size));

    // Berberis ToHostProt strips PROT_EXEC from guest ARM64 mmaps (r-xp -> r--p): parser must
    // still discover the merged r--p code-bearing span and prefer ARM64 guest r--p over host r-xp.
    constexpr std::string_view kBerberisMaps =
        "7000000000-7000080000 r-xp 00010000 fd:01 101 /system/lib64/libc.so\n"
        "7a20000000-7a20010000 r--p 00000000 fd:01 202 /system/lib64/arm64/libc.so\n"
        "7a20010000-7a20090000 r--p 00010000 fd:01 202 /system/lib64/arm64/libc.so\n"
        "7a20090000-7a200a0000 rw-p 00090000 fd:01 202 /system/lib64/arm64/libc.so\n"
        "728e000000-728e010000 r--p 00000000 fd:01 505 /data/user/0/com.qivplayer.vk3dtest/cache/berberis_extract/libqiv_vk3d_test.so\n"
        "728e010000-728e050000 r--p 00010000 fd:01 505 /data/user/0/com.qivplayer.vk3dtest/cache/berberis_extract/libqiv_vk3d_test.so\n"
        "728e050000-728e060000 rw-p 00050000 fd:01 505 /data/user/0/com.qivplayer.vk3dtest/cache/berberis_extract/libqiv_vk3d_test.so\n";
    REQUIRE(qiv::pcache::parse_proc_maps_exec_range(
        kBerberisMaps,
        "/data/user/0/com.qivplayer.vk3dtest/cache/berberis_extract/libqiv_vk3d_test.so",
        parsed_base,
        parsed_size));
    REQUIRE(parsed_base == 0x728E000000ULL);
    REQUIRE(parsed_size == 0x00050000ULL);
    REQUIRE(qiv::pcache::parse_proc_maps_exec_range(kBerberisMaps, "libc.so", parsed_base, parsed_size));
    REQUIRE(parsed_base == 0x7A20000000ULL);
    REQUIRE(parsed_size == 0x00090000ULL);

    // Duplicate binfmt_misc mount MUST NOT exist in system_ext init script (berberis.rc already mounts it).
    const std::string sys_rc = read_repo_file("guest/android/device/qiv/qivplayer/init.qivplayer.system_ext.rc");
    REQUIRE(sys_rc.find("mount binfmt_misc") == std::string::npos);

    // Digitalis header & patch script enforce logd gating, warm-promotion marker, errno guard, and UID ownership.
    const std::string pcache_hpp = read_repo_file("guest/android/patches/digitalis/qiv_pcache.hpp");
    REQUIRE(pcache_hpp.find("QIV_PCACHE_WARM_PROMOTED") != std::string::npos);
    REQUIRE(pcache_hpp.find("QIV_PCACHE_FOREIGN_OWNER") != std::string::npos);
    REQUIRE(pcache_hpp.find("cst.st_uid != my_uid") != std::string::npos);
    REQUIRE(pcache_hpp.find("class ScopedErrno") != std::string::npos);

    const std::string digitalis_patch = read_repo_file("guest/android/patches/digitalis/apply_digitalis_patches.sh");
    REQUIRE(digitalis_patch.find("QIV_DIGITALIS_LOG_GATE_V1") != std::string::npos);
    REQUIRE(digitalis_patch.find("QIV_OPENBOOK_PCACHE_V2_HOOK") != std::string::npos);
    REQUIRE(digitalis_patch.find("IsConfigFlagSet(kVerboseTranslation)") != std::string::npos);
    REQUIRE(digitalis_patch.find("HeavyOptimizeAndInstallRegion") != std::string::npos);
    REQUIRE(digitalis_patch.find("note_warm_promotion") != std::string::npos);
    REQUIRE(digitalis_patch.find("berberis_HandleLiteCounterThresholdReached") != std::string::npos);
}

TEST_CASE("QivRadioIdentity validates MCC/MNC, carrier defaults, Luhn IMEI, and deterministic IMSI/ICCID", "[hal][radio]") {
    // Default fallback produces T-Mobile US (310260), 15-digit IMSI, 19-digit ICCID, Luhn-valid IMEI.
    const auto def_id = qiv::radio::parse_radio_identity("", "", "");
    REQUIRE(def_id.carrier_name == "T-Mobile");
    REQUIRE(def_id.mcc == "310");
    REQUIRE(def_id.mnc == "260");
    REQUIRE(def_id.mcc_mnc == "310260");
    REQUIRE(def_id.imsi.size() == 15u);
    REQUIRE(def_id.imsi.starts_with("310260"));
    REQUIRE(def_id.iccid.size() == 19u);
    REQUIRE(def_id.iccid.starts_with("89"));
    REQUIRE(def_id.imei.size() == 15u);
    REQUIRE(qiv::radio::is_valid_luhn_digits(def_id.imei));

    // Custom 5-digit MCC+MNC (3-digit MCC + 2-digit MNC, e.g. Vodafone UK 23415).
    const auto uk_id = qiv::radio::parse_radio_identity("Vodafone", "23415", "353918090000015");
    REQUIRE(uk_id.carrier_name == "Vodafone");
    REQUIRE(uk_id.mcc == "234");
    REQUIRE(uk_id.mnc == "15");
    REQUIRE(uk_id.mcc_mnc == "23415");
    REQUIRE(uk_id.imsi.size() == 15u);
    REQUIRE(uk_id.imsi.starts_with("23415"));
    REQUIRE(uk_id.imei == "353918090000015");

    // Malformed MCC/MNC and invalid-Luhn IMEI safely fall back to valid defaults.
    const auto bad_id = qiv::radio::parse_radio_identity("AT&T", "abc", "123456789012340");
    REQUIRE(bad_id.carrier_name == "AT&T");
    REQUIRE(bad_id.mcc == "310");
    REQUIRE(bad_id.mnc == "260");
    REQUIRE(bad_id.mcc_mnc == "310260");
    REQUIRE(qiv::radio::is_valid_luhn_digits(bad_id.imei));
    REQUIRE(bad_id.msisdn == "+15550100123");

    // Custom virtual SIM phone number (MSISDN) passes through when valid, falls back when unsafe.
    const auto msisdn_ok = qiv::radio::parse_radio_identity("T-Mobile", "310260", "353918090000015", "+14155550199");
    REQUIRE(msisdn_ok.msisdn == "+14155550199");
    const auto msisdn_bad = qiv::radio::parse_radio_identity("T-Mobile", "310260", "353918090000015", "bad;msisdn");
    REQUIRE(msisdn_bad.msisdn == "+15550100123");
}

TEST_CASE("QivGpuIdentity decodes boot GPU strings, infers Vulkan vendor IDs, and init patch is wired", "[hal][identity]") {
    REQUIRE(qiv::gfx::decode_qiv_boot_gpu_string("Adreno~(TM)~750") == "Adreno (TM) 750");
    REQUIRE(qiv::gfx::decode_qiv_boot_gpu_string("Pixel~9~Pro~XL") == "Pixel 9 Pro XL");
    REQUIRE(qiv::gfx::decode_qiv_boot_gpu_string("").empty());

    REQUIRE(qiv::gfx::infer_vulkan_vendor_id("Qualcomm", "Adreno (TM) 750", 0x1AE0u) == 0x5143u);
    REQUIRE(qiv::gfx::infer_vulkan_vendor_id("ARM", "Mali-G715", 0x1AE0u) == 0x13B5u);
    REQUIRE(qiv::gfx::infer_vulkan_vendor_id("Samsung", "Samsung Xclipse 530", 0x1AE0u) == 0x144Du);
    REQUIRE(qiv::gfx::infer_vulkan_vendor_id("Huawei", "Maleoon 910", 0x1AE0u) == 0x19E5u);
    REQUIRE(qiv::gfx::infer_vulkan_vendor_id("", "", 0x1AE0u) == 0x1AE0u);

    const std::string init_patch = read_repo_file("guest/android/patches/init/apply_init_patch.sh");
    REQUIRE(init_patch.find("RO_PRODUCT_PROPS") != std::string::npos);
    REQUIRE(init_patch.find("ro.vendor.qiv_gpu_") != std::string::npos);
    REQUIRE(init_patch.find("ro.boot.qiv_") != std::string::npos);

    const std::string build_sh = read_repo_file("tools/build_aosp16.sh");
    REQUIRE(build_sh.find("apply_init_patch.sh") != std::string::npos);

    const std::string prop_te = read_repo_file("guest/android/device/qiv/qivplayer/sepolicy/property.te");
    REQUIRE(prop_te.find("vendor_qiv_gpu_prop") != std::string::npos);
    const std::string prop_ctx = read_repo_file("guest/android/device/qiv/qivplayer/sepolicy/property_contexts");
    REQUIRE(prop_ctx.find("ro.vendor.qiv_gpu_renderer") != std::string::npos);

    // Regression check: Skia on Adreno/Mali uses per-instance client arrays (divisor > 0) with a server-side IBO.
    qiv::gfx::GLClientState st{};
    const float per_inst[6] = {1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f};
    st.bind_buffer(0x8892u /*GL_ARRAY_BUFFER*/, 0u);
    st.enable_vertex_attrib_array(1u, true);
    st.vertex_attrib_pointer(1u, 2, 0x1406u /*GL_FLOAT*/, 0u, 0, per_inst);
    st.vertex_attrib_divisor(1u, 1u);
    REQUIRE(st.has_client_vertex_arrays());
    REQUIRE_FALSE(st.has_client_per_vertex_arrays());
    std::vector<uint8_t> staged;
    REQUIRE(st.stage_client_array_instanced(1u, 0, 4, 3, staged));
    REQUIRE(staged.size() == 3u * 2u * sizeof(float));
    // Divisor 2 across 5 instances requires ceil(5/2) = 3 elements.
    st.vertex_attrib_divisor(1u, 2u);
    REQUIRE(st.stage_client_array_instanced(1u, 0, 4, 5, staged));
    REQUIRE(staged.size() == 3u * 2u * sizeof(float));

    // Per-VAO attribute isolation: modifying VAO 7 MUST NOT corrupt default VAO 0.
    st.bind_vertex_array(7u);
    REQUIRE_FALSE(st.has_client_vertex_arrays());
    st.bind_buffer(0x8892u, 42u); // GL_ARRAY_BUFFER = VBO 42
    st.enable_vertex_attrib_array(0u, true);
    st.vertex_attrib_pointer(0u, 3, 0x1406u, 0u, 12, nullptr);
    st.bind_buffer(0x8892u, 0u);
    const float mixed_client[6] = {10.0f, 11.0f, 20.0f, 21.0f, 30.0f, 31.0f};
    st.enable_vertex_attrib_array(2u, true);
    st.vertex_attrib_pointer(2u, 2, 0x1406u, 0u, 0, mixed_client);
    // Invalid stride < 0 MUST NOT overwrite valid attrib 2 state.
    st.vertex_attrib_pointer(2u, 2, 0x1406u, 0u, -4, nullptr);
    REQUIRE(st.attrib(2u).pointer == mixed_client);
    REQUIRE(st.has_client_vertex_arrays());
    REQUIRE(st.has_client_per_vertex_arrays());
    REQUIRE(st.has_server_per_vertex_arrays());
    // Mixed server-VBO + client-array with first=1 & preserve_first_offset=true pads vertex 0.
    std::vector<uint8_t> padded;
    REQUIRE(st.stage_client_array_instanced(2u, 1, 2, 1, padded, true));
    REQUIRE(padded.size() == 3u * 2u * sizeof(float));
    float out_v[6]{};
    std::memcpy(out_v, padded.data(), sizeof(out_v));
    REQUIRE(out_v[0] == 0.0f);
    REQUIRE(out_v[2] == 20.0f);
    REQUIRE(out_v[5] == 31.0f);
    // Deleting VBO 42 unbinds it from active VAO 7 slot 0 cleanly.
    st.delete_buffer(42u);
    REQUIRE(st.attrib(0u).bound_vbo == 0u);
    REQUIRE_FALSE(st.has_server_per_vertex_arrays());
    // Switching back to VAO 0 preserves original instanced attrib 1 intact.
    st.bind_vertex_array(0u);
    REQUIRE(st.attrib(1u).divisor == 2u);
    REQUIRE(st.has_client_vertex_arrays());
    st.delete_vertex_array(7u);
}

TEST_CASE("QivYuv420 layout aligns multi-plane buffers and converts BT.709/BT.601 color bars accurately", "[hal][gralloc][yuv]") {
    REQUIRE(qiv_is_yuv420_drm_format(QIV_DRM_FORMAT_YUV420));
    REQUIRE(qiv_is_yuv420_drm_format(QIV_DRM_FORMAT_YVU420));
    REQUIRE(qiv_is_yuv420_drm_format(QIV_DRM_FORMAT_NV21));
    REQUIRE_FALSE(qiv_is_yuv420_drm_format(0x34324241u)); // ABGR8888

    // Even (1920x1080, 1080x1920) and odd (854x480, 17x13) dimensions across YU12, YV12, NV21.
    const uint32_t formats[] = {QIV_DRM_FORMAT_YUV420, QIV_DRM_FORMAT_YVU420, QIV_DRM_FORMAT_NV21};
    const uint32_t dims[][2] = {{1920u, 1080u}, {1080u, 1920u}, {854u, 480u}, {17u, 13u}};
    for (uint32_t fmt : formats) {
        for (const auto& d : dims) {
            const uint32_t w = d[0];
            const uint32_t h = d[1];
            const QivYuv420Layout lay = qiv_compute_yuv420_layout(fmt, w, h);
            REQUIRE(lay.y_stride >= w);
            REQUIRE((lay.y_stride % 16u) == 0u);
            REQUIRE((lay.uv_stride % 16u) == 0u);
            REQUIRE(lay.y_offset == 0u);
            const size_t y_size = static_cast<size_t>(lay.y_stride) * h;
            const uint32_t ch = (h + 1u) / 2u;
            const size_t uv_plane_bytes = static_cast<size_t>(lay.uv_stride) * ch;
            if (fmt == QIV_DRM_FORMAT_NV21) {
                REQUIRE(lay.uv_pixel_stride == 2u);
                REQUIRE(lay.v_offset >= y_size);
                REQUIRE(lay.u_offset == lay.v_offset + 1u);
                REQUIRE(lay.v_offset + uv_plane_bytes <= lay.total_bytes);
            } else {
                REQUIRE(lay.uv_pixel_stride == 1u);
                if (fmt == QIV_DRM_FORMAT_YUV420) {
                    REQUIRE(lay.u_offset >= y_size);
                    REQUIRE(lay.v_offset >= lay.u_offset + uv_plane_bytes);
                    REQUIRE(lay.v_offset + uv_plane_bytes <= lay.total_bytes);
                } else {
                    REQUIRE(lay.v_offset >= y_size);
                    REQUIRE(lay.u_offset >= lay.v_offset + uv_plane_bytes);
                    REQUIRE(lay.u_offset + uv_plane_bytes <= lay.total_bytes);
                }
            }
        }
    }

    // Color-bar accuracy check: white, black, red, green, blue for BT.601 and BT.709 (limited range).
    struct ColorSample {
        uint8_t y, u, v;
        uint8_t r, g, b;
    };
    const ColorSample bt601_samples[] = {
        {235, 128, 128, 255, 255, 255}, // White
        {16,  128, 128, 0,   0,   0},   // Black
        {81,  90,  240, 255, 0,   0},   // Red
        {145, 54,  34,  0,   255, 0},   // Green
        {41,  240, 110, 0,   0,   255}, // Blue
    };
    const ColorSample bt709_samples[] = {
        {235, 128, 128, 255, 255, 255}, // White
        {16,  128, 128, 0,   0,   0},   // Black
        {63,  102, 240, 255, 0,   0},   // Red
        {173, 42,  26,  0,   255, 0},   // Green
        {32,  240, 118, 0,   0,   255}, // Blue
    };

    auto verify_suite = [&](uint32_t fmt, bool bt709, const ColorSample* samples, size_t n) {
        const uint32_t w = 4u;
        const uint32_t h = 4u;
        const QivYuv420Layout lay = qiv_compute_yuv420_layout(fmt, w, h);
        for (size_t s = 0; s < n; ++s) {
            std::vector<uint8_t> src(lay.total_bytes, 0u);
            for (size_t row = 0; row < static_cast<size_t>(h); ++row) {
                for (size_t col = 0; col < static_cast<size_t>(w); ++col) {
                    src[lay.y_offset + row * static_cast<size_t>(lay.y_stride) + col] = samples[s].y;
                }
            }
            for (size_t crow = 0; crow < static_cast<size_t>(h / 2u); ++crow) {
                for (size_t ccol = 0; ccol < static_cast<size_t>(w / 2u); ++ccol) {
                    src[lay.u_offset + crow * static_cast<size_t>(lay.uv_stride) +
                        ccol * static_cast<size_t>(lay.uv_pixel_stride)] = samples[s].u;
                    src[lay.v_offset + crow * static_cast<size_t>(lay.uv_stride) +
                        ccol * static_cast<size_t>(lay.uv_pixel_stride)] = samples[s].v;
                }
            }
            const size_t pixel_count = static_cast<size_t>(w) * static_cast<size_t>(h);
            std::vector<uint8_t> rgba(pixel_count * 4u, 0u);
            REQUIRE(qiv_yuv420_to_rgba8888(fmt, w, h, src.data(), src.size(), rgba.data(), rgba.size(), bt709, false));
            for (size_t px = 0; px < pixel_count; ++px) {
                const int dr = std::abs(static_cast<int>(rgba[px * 4u + 0u]) - static_cast<int>(samples[s].r));
                const int dg = std::abs(static_cast<int>(rgba[px * 4u + 1u]) - static_cast<int>(samples[s].g));
                const int db = std::abs(static_cast<int>(rgba[px * 4u + 2u]) - static_cast<int>(samples[s].b));
                REQUIRE(dr <= 2);
                REQUIRE(dg <= 2);
                REQUIRE(db <= 2);
                REQUIRE(rgba[px * 4u + 3u] == 255u);
            }
        }
        // Truncated src or dst MUST return false safely with zero OOB.
        std::vector<uint8_t> small_src(lay.total_bytes - 1u, 0u);
        std::vector<uint8_t> dst(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0u);
        REQUIRE_FALSE(qiv_yuv420_to_rgba8888(fmt, w, h, small_src.data(), small_src.size(), dst.data(), dst.size(), bt709, false));
        std::vector<uint8_t> full_src(lay.total_bytes, 0u);
        REQUIRE_FALSE(qiv_yuv420_to_rgba8888(fmt, w, h, full_src.data(), full_src.size(), dst.data(), dst.size() - 1u, bt709, false));
    };

    for (uint32_t fmt : formats) {
        verify_suite(fmt, false, bt601_samples, 5u);
        verify_suite(fmt, true, bt709_samples, 5u);
    }

    // Verify Codec2 XMLs & SELinux media rules are wired in device tree.
    const std::string codecs_xml = read_repo_file("guest/android/device/qiv/qivplayer/media_codecs.xml");
    REQUIRE(codecs_xml.find("media_codecs_google_c2_video.xml") != std::string::npos);
    REQUIRE(codecs_xml.find("media_codecs_google_c2_audio.xml") != std::string::npos);
    const std::string perf_xml = read_repo_file("guest/android/device/qiv/qivplayer/media_codecs_performance_c2.xml");
    REQUIRE(perf_xml.find("c2.android.avc.decoder") != std::string::npos);
    REQUIRE(perf_xml.find("c2.android.vp9.decoder") != std::string::npos);
    REQUIRE(perf_xml.find("c2.android.av1.decoder") != std::string::npos);
    const std::string mk = read_repo_file("guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk");
    REQUIRE(mk.find("media_codecs.xml") != std::string::npos);
    REQUIRE(mk.find("media_codecs_performance_c2.xml") != std::string::npos);
    const std::string hal_te = read_repo_file("guest/android/device/qiv/qivplayer/sepolicy/qiv_hal.te");
    REQUIRE(hal_te.find("allow mediaswcodec hal_graphics_allocator_default_tmpfs") != std::string::npos);

    // Row-strip YUV420 conversion MUST match full-frame conversion byte-for-byte across odd heights.
    for (uint32_t fmt : formats) {
        const uint32_t w = 17u;
        const uint32_t h = 13u;
        const QivYuv420Layout lay = qiv_compute_yuv420_layout(fmt, w, h);
        std::vector<uint8_t> src(lay.total_bytes, 0u);
        for (size_t i = 0; i < src.size(); ++i) {
            src[i] = static_cast<uint8_t>((i * 37u + 19u) & 0xFFu);
        }
        const size_t full_rgba_bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
        std::vector<uint8_t> full_rgba(full_rgba_bytes, 0u);
        REQUIRE(qiv_yuv420_to_rgba8888(fmt, w, h, src.data(), src.size(), full_rgba.data(), full_rgba.size(), true, false));
        std::vector<uint8_t> striped_rgba(full_rgba_bytes, 0u);
        for (uint32_t y = 0u; y < h; y += 4u) {
            const uint32_t rows = std::min<uint32_t>(4u, h - y);
            REQUIRE(qiv_yuv420_rows_to_rgba8888(
                fmt, w, h, y, rows, src.data(), src.size(),
                striped_rgba.data() + static_cast<size_t>(y) * static_cast<size_t>(w) * 4u,
                static_cast<size_t>(rows) * static_cast<size_t>(w) * 4u, true, false));
        }
        REQUIRE(striped_rgba == full_rgba);
        // Out-of-range row strip MUST fail safely.
        REQUIRE_FALSE(qiv_yuv420_rows_to_rgba8888(
            fmt, w, h, h, 1u, src.data(), src.size(), striped_rgba.data(), static_cast<size_t>(w) * 4u, true, false));
    }

    // Verify offline pre-mount qiv_resize_data aborts maintenance when e2fsck reports uncorrected errors
    // and supports non-destructive ext4 project+quota migration for Android 16 vold::PrepareAppDirFromRoot.
    const std::string resize_cpp = read_repo_file("guest/android/hardware/qiv/storage/qiv_resize_data.cpp");
    REQUIRE(resize_cpp.find("aborting pre-mount /data maintenance to protect user data") != std::string::npos);
    REQUIRE(resize_cpp.find("/system/bin/tune2fs") != std::string::npos);
    REQUIRE(resize_cpp.find("project,quota") != std::string::npos);
    REQUIRE(resize_cpp.find("usrquota,grpquota,prjquota") != std::string::npos);
}

TEST_CASE("Phase 6F Security: validated public IPv4 formatting rejects blocked egress addresses", "[phase6f][security]") {
    REQUIRE_FALSE(qiv::devices::format_allowed_egress_ipv4(0x7F000001u).has_value()); // 127.0.0.1 loopback
    REQUIRE_FALSE(qiv::devices::format_allowed_egress_ipv4(0xC0A80101u).has_value()); // 192.168.1.1 LAN
    REQUIRE_FALSE(qiv::devices::format_allowed_egress_ipv4(0x0A000202u).has_value()); // 10.0.2.2 private
    REQUIRE_FALSE(qiv::devices::format_allowed_egress_ipv4(0xA9FEA9FEu).has_value()); // 169.254.169.254 link-local
    REQUIRE_FALSE(qiv::devices::format_allowed_egress_ipv4(0x00000000u).has_value()); // 0.0.0.0 unspecified

    const auto cf_dns = qiv::devices::format_allowed_egress_ipv4(0x01010101u);
    REQUIRE(cf_dns.has_value());
    REQUIRE(*cf_dns == "1.1.1.1");

    const auto cf_edge = qiv::devices::format_allowed_egress_ipv4(0x681084E5u);
    REQUIRE(cf_edge.has_value());
    REQUIRE(*cf_edge == "104.16.132.229");
}

TEST_CASE("Phase 6F IBO Shadow Cache: bounds, index types, sub-data, copy, and LRU eviction", "[phase6f][ibo]") {
    constexpr uint32_t kUByte = 0x1401u;  // GL_UNSIGNED_BYTE
    constexpr uint32_t kUShort = 0x1403u; // GL_UNSIGNED_SHORT
    constexpr uint32_t kUInt = 0x1405u;   // GL_UNSIGNED_INT

    qiv::gfx::IboShadowCache cache;
    REQUIRE(cache.total_bytes() == 0u);

    // 1. Quad IBO (GL_UNSIGNED_SHORT): two quads [0,1,2,2,1,3] at off=0 and [4,5,6,6,5,7] at off=12.
    const uint16_t quads[12] = {0, 1, 2, 2, 1, 3, 4, 5, 6, 6, 5, 7};
    cache.on_buffer_data(10u, sizeof(quads), quads);
    REQUIRE(cache.total_bytes() == sizeof(quads));

    uint32_t max_v = 999u;
    REQUIRE(cache.find_max_vertex(10u, 0u, 6u, kUShort, max_v));
    REQUIRE(max_v == 3u);
    REQUIRE(cache.find_max_vertex(10u, 12u, 6u, kUShort, max_v));
    REQUIRE(max_v == 7u);
    REQUIRE(cache.find_max_vertex(10u, 0u, 12u, kUShort, max_v));
    REQUIRE(max_v == 7u);

    // Out-of-bounds offset/count & integer overflow MUST fail safely.
    REQUIRE_FALSE(cache.find_max_vertex(10u, 14u, 6u, kUShort, max_v));
    REQUIRE_FALSE(cache.find_max_vertex(10u, sizeof(quads), 1u, kUShort, max_v));
    REQUIRE_FALSE(cache.find_max_vertex(10u, std::numeric_limits<size_t>::max() - 2u, 4u, kUShort, max_v));
    REQUIRE_FALSE(cache.find_max_vertex(10u, 0u, 0u, kUShort, max_v));
    REQUIRE_FALSE(cache.find_max_vertex(10u, 0u, 6u, 0x1406u /*GL_FLOAT*/, max_v));
    REQUIRE_FALSE(cache.find_max_vertex(999u, 0u, 6u, kUShort, max_v));

    // 2. GL_UNSIGNED_BYTE and GL_UNSIGNED_INT + huge index (>= 0x0FFFFFFF) rejection.
    const uint8_t b_idx[4] = {1u, 9u, 4u, 250u};
    cache.on_buffer_data(11u, sizeof(b_idx), b_idx);
    REQUIRE(cache.find_max_vertex(11u, 0u, 4u, kUByte, max_v));
    REQUIRE(max_v == 250u);

    const uint32_t u_idx[3] = {12u, 4096u, 33u};
    cache.on_buffer_data(12u, sizeof(u_idx), u_idx);
    REQUIRE(cache.find_max_vertex(12u, 0u, 3u, kUInt, max_v));
    REQUIRE(max_v == 4096u);

    const uint32_t bad_idx[2] = {0u, 0x0FFFFFFFu};
    cache.on_buffer_data(13u, sizeof(bad_idx), bad_idx);
    REQUIRE_FALSE(cache.find_max_vertex(13u, 0u, 2u, kUInt, max_v));

    // 3. Zero-initialized allocation (nullptr data) + on_buffer_sub_data() populates cleanly.
    cache.on_buffer_data(14u, 12u, nullptr);
    const uint16_t sub[3] = {10u, 25u, 18u};
    cache.on_buffer_sub_data(14u, 6u, sizeof(sub), sub);
    REQUIRE(cache.find_max_vertex(14u, 0u, 3u, kUShort, max_v));
    REQUIRE(max_v == 0u);
    REQUIRE(cache.find_max_vertex(14u, 6u, 3u, kUShort, max_v));
    REQUIRE(max_v == 25u);

    // 4. on_copy_buffer_sub_data: copies from shadowed source, invalidates on unshadowed source.
    cache.on_buffer_data(15u, 12u, nullptr);
    cache.on_copy_buffer_sub_data(14u, 15u, 6u, 0u, 6u);
    REQUIRE(cache.find_max_vertex(15u, 0u, 3u, kUShort, max_v));
    REQUIRE(max_v == 25u);
    cache.on_copy_buffer_sub_data(999u /*unshadowed*/, 15u, 0u, 0u, 6u);
    REQUIRE_FALSE(cache.find_max_vertex(15u, 0u, 3u, kUShort, max_v));

    // 5. Per-buffer cap (> 4 MiB) evicts stale buffer; context cap (16 MiB) never exceeded.
    std::vector<uint8_t> big_buf(qiv::gfx::IboShadowCache::kMaxBufferBytes + 16u, 0u);
    cache.on_buffer_data(10u, big_buf.size(), big_buf.data());
    REQUIRE_FALSE(cache.find_max_vertex(10u, 0u, 6u, kUShort, max_v));

    // Fill 5 buffers of 4 MiB each -> total_bytes MUST stay <= 16 MiB (oldest evicted).
    for (uint32_t id = 100u; id < 105u; ++id) {
        cache.on_buffer_data(id, qiv::gfx::IboShadowCache::kMaxBufferBytes, nullptr);
        REQUIRE(cache.total_bytes() <= qiv::gfx::IboShadowCache::kMaxContextBytes);
    }
    REQUIRE(cache.total_bytes() == qiv::gfx::IboShadowCache::kMaxContextBytes);
    REQUIRE_FALSE(cache.contains(100u));
    REQUIRE(cache.contains(104u));

    // 6. on_delete_buffer() reclaims bytes cleanly.
    for (uint32_t id = 100u; id < 105u; ++id) {
        cache.on_delete_buffer(id);
    }
    cache.on_delete_buffer(11u);
    cache.on_delete_buffer(12u);
    cache.on_delete_buffer(13u);
    cache.on_delete_buffer(14u);
    REQUIRE(cache.total_bytes() == 0u);

    // 7. ANGLE BufferGL pattern: index buffer uploaded via GL_ARRAY_BUFFER (is_ibo=false), then
    //    pinned on GL_ELEMENT_ARRAY_BUFFER bind (mark_ibo), survives 24 MiB of unpinned VBO churn.
    const uint16_t angle_quad[6] = {0u, 1u, 2u, 2u, 1u, 3u};
    cache.on_buffer_data(200u, sizeof(angle_quad), angle_quad, /*is_ibo=*/false);
    cache.mark_ibo(200u);
    for (uint32_t vbo_id = 300u; vbo_id < 306u; ++vbo_id) {
        cache.on_buffer_data(vbo_id, qiv::gfx::IboShadowCache::kMaxBufferBytes, nullptr, /*is_ibo=*/false);
        REQUIRE(cache.total_bytes() <= qiv::gfx::IboShadowCache::kMaxContextBytes);
    }
    REQUIRE(cache.contains(200u));
    REQUIRE(cache.find_max_vertex(200u, 0u, 6u, kUShort, max_v));
    REQUIRE(max_v == 3u);
    for (uint32_t vbo_id = 300u; vbo_id < 306u; ++vbo_id) {
        cache.on_delete_buffer(vbo_id);
    }
    cache.on_delete_buffer(200u);
    REQUIRE(cache.total_bytes() == 0u);
}

TEST_CASE("Phase 6F Guest Config: AIDL Codec2, Clearkey DRM, nodelalloc, release-keys, su removal, and local adb_keys sync", "[phase6f][guest_cfg]") {
    const std::string mk = read_repo_file("guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk");
    REQUIRE(mk.find("media.c2.hal.selection=aidl") != std::string::npos);
    REQUIRE(mk.find("debug.c2.use_dmabufheaps=1") != std::string::npos);
    REQUIRE(mk.find("android.hardware.drm-service.clearkey") != std::string::npos);

    const std::string fstab = read_repo_file("guest/android/device/qiv/qivplayer/fstab.qivplayer");
    REQUIRE(fstab.find("nodelalloc") != std::string::npos);
    REQUIRE(fstab.find("barrier=1") != std::string::npos);

    const std::string rc = read_repo_file("guest/android/device/qiv/qivplayer/init.qivplayer.system_ext.rc");
    REQUIRE(rc.find("qiv_sync_adb_key") != std::string::npos);
    REQUIRE(rc.find("ro.boot.qiv_hostname") != std::string::npos);

    const std::string boot_sh = read_repo_file("guest/android/device/qiv/qivplayer/qiv_boot_complete.sh");
    REQUIRE(boot_sh.find("tr '~' ' '") != std::string::npos);

    const std::string init_te = read_repo_file("guest/android/device/qiv/qivplayer/sepolicy_system_ext/private/init.te");
    REQUIRE(init_te.find("adb_keys_file") != std::string::npos);
    REQUIRE(init_te.find("service_contexts_file") != std::string::npos);

    const std::string swcodec_te =
        read_repo_file("guest/android/device/qiv/qivplayer/sepolicy_system_ext/private/mediaswcodec.te");
    REQUIRE(swcodec_te.find("type mediaswcodec_tmpfs, file_type, mlstrustedobject;") != std::string::npos);
    REQUIRE(swcodec_te.find("tmpfs_domain(mediaswcodec)") != std::string::npos);
    REQUIRE(swcodec_te.find("typeattribute mediaswcodec mlstrustedsubject;") != std::string::npos);
    REQUIRE(swcodec_te.find("allow mediaswcodec mediaserver_tmpfs:file") != std::string::npos);
    REQUIRE(swcodec_te.find("allow mediaswcodec appdomain_tmpfs:file") != std::string::npos);

    const std::string init_patch = read_repo_file("guest/android/patches/init/apply_init_patch.sh");
    REQUIRE(init_patch.find("QIV_BOOT_PRODUCT_PROPS_PATCH_V9") != std::string::npos);
    REQUIRE(init_patch.find("ro.boot.qiv_gles_version") != std::string::npos);
    REQUIRE(init_patch.find("ro.opengles.version") != std::string::npos);
    REQUIRE(init_patch.find("ro.boot.qiv_hwui_renderer") != std::string::npos);
    REQUIRE(init_patch.find("debug.hwui.renderer") != std::string::npos);
    REQUIRE(init_patch.find("ro.boot.qiv_board_platform") != std::string::npos);
    REQUIRE(init_patch.find("ro.board.platform") != std::string::npos);
    REQUIRE(init_patch.find("ro.boot.qiv_soc_manufacturer") != std::string::npos);
    REQUIRE(init_patch.find("ro.soc.manufacturer") != std::string::npos);
    REQUIRE(init_patch.find("ro.boot.qiv_soc_model") != std::string::npos);
    REQUIRE(init_patch.find("ro.soc.model") != std::string::npos);
    REQUIRE(init_patch.find("first_stage_init.cpp") != std::string::npos);
    REQUIRE(init_patch.find("StageQivHostAdbKey") != std::string::npos);
    REQUIRE(init_patch.find("UmountSecondStageRes") != std::string::npos);
    REQUIRE(init_patch.find("qiv_host_adb_key") != std::string::npos);
    REQUIRE(init_patch.find("builtins.cpp") != std::string::npos);
    REQUIRE(init_patch.find("do_qiv_sync_adb_key") != std::string::npos);
    REQUIRE(init_patch.find("O_DIRECTORY | O_NOFOLLOW") != std::string::npos);
    REQUIRE(init_patch.find("fstatat") != std::string::npos);
    REQUIRE(init_patch.find("65536") != std::string::npos);
    // S3.5a (Rule A): init patch must never spoof build type, build tags, or fingerprint suffix.
    REQUIRE(init_patch.find("release-keys") == std::string::npos);
    REQUIRE(init_patch.find(":user/release-keys") == std::string::npos);
    REQUIRE(init_patch.find("\"ro.build.type\"") == std::string::npos);
    REQUIRE(init_patch.find("ro.vendor_dlkm.build.tags") == std::string::npos);
    REQUIRE(init_patch.find("ro.build.display.id") == std::string::npos);

    const std::string storage_bp = read_repo_file("guest/android/hardware/qiv/storage/Android.bp");
    REQUIRE(storage_bp.find("overrides: [\"su\"]") != std::string::npos);

    const std::string build_sh = read_repo_file("tools/build_aosp16.sh");
    REQUIRE(build_sh.find("system/xbin/su") != std::string::npos);
}

TEST_CASE("Phase 6H Compat: standard handheld profile, single-write low_ram, and idle-free AOSP Sensors HAL", "[phase6h][compat]") {
    const std::string mk = read_repo_file("guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk");
    CHECK(mk.find("go_defaults_common.mk") == std::string::npos);
    CHECK(mk.find("frameworks/native/data/etc/handheld_core_hardware.xml") != std::string::npos);
    CHECK(mk.find("android.hardware.touchscreen.multitouch.jazzhand.xml") != std::string::npos);
    // Phase 7B.2: android.hardware.location.gps.xml restored, backed by android.hardware.gnss-service.qiv + /dev/qiv_gnss.
    CHECK(mk.find("android.hardware.location.gps.xml") != std::string::npos);
    CHECK(mk.find("android.hardware.sensor.gyroscope.xml") != std::string::npos);
    CHECK(mk.find("android.hardware.sensor.light.xml") != std::string::npos);
    CHECK(mk.find("android.hardware.sensor.proximity.xml") != std::string::npos);
    CHECK(mk.find("android.software.webview.xml") != std::string::npos);
    CHECK(mk.find("com.android.hardware.sensors") != std::string::npos);
    CHECK(mk.find("dalvik.vm.heapgrowthlimit=256m") != std::string::npos);
    CHECK(mk.find("dalvik.vm.heapsize=512m") != std::string::npos);

    // Review Focus #1: ro.config.low_ram must never be written unconditionally to true in early-init.
    const std::string sys_rc = read_repo_file("guest/android/device/qiv/qivplayer/init.qivplayer.system_ext.rc");
    CHECK(sys_rc.find("setprop ro.config.low_ram true") == std::string::npos);

    const std::string init_patch = read_repo_file("guest/android/patches/init/apply_init_patch.sh");
    CHECK(init_patch.find("QIV_BOOT_PRODUCT_PROPS_PATCH_V9") != std::string::npos);
    CHECK(init_patch.find("(qiv_low_ram == \"1\") ? \"true\" : \"false\"") != std::string::npos);

    // Review Focus #3: com.android.hardware.sensors memfd FMQ compatibility under sys.use_memfd=true.
    const std::string hal_te = read_repo_file("guest/android/device/qiv/qivplayer/sepolicy/qiv_hal.te");
    CHECK(hal_te.find("type hal_sensors_default_tmpfs, file_type, mlstrustedobject;") != std::string::npos);
    CHECK(hal_te.find("tmpfs_domain(hal_sensors_default)") != std::string::npos);
    CHECK(hal_te.find("allow system_server hal_sensors_default_tmpfs:file") != std::string::npos);
}

TEST_CASE("Phase 6H Apps: Chrome, Firefox, and Facebook runtime compatibility invariants", "[phase6h][apps]") {
    // 1. Framework compat patch: restore @UnsupportedAppUsage on CombinedDeliMessageQueue.next()
    //    (Firefox x86_64 TargetSdkVersion=37 GeckoLoader.nativeRun hiddenapi crash) and guard
    //    gpuservice GpuWork::getBpfMap() against missing gpu_work_period BPF map SIGABRT.
    const std::string fw_patch = read_repo_file("guest/android/patches/framework/apply_framework_compat_patch.sh");
    CHECK(fw_patch.find("QIV_FRAMEWORK_COMPAT_PATCH_V1") != std::string::npos);
    CHECK(fw_patch.find("CombinedDeliMessageQueue/MessageQueue.java") != std::string::npos);
    CHECK(fw_patch.find("@UnsupportedAppUsage") != std::string::npos);
    CHECK(fw_patch.find("Message next()") != std::string::npos);
    CHECK(fw_patch.find("GpuWork.cpp") != std::string::npos);
    CHECK(fw_patch.find("access(mapPath, F_OK)") != std::string::npos);

    const std::string build_sh = read_repo_file("tools/build_aosp16.sh");
    CHECK(build_sh.find("apply_framework_compat_patch.sh") != std::string::npos);

    const std::string linux_ci = read_repo_file("tools/ci_linux_check.sh");
    CHECK(linux_ci.find("guest/android/patches/framework/*.sh") != std::string::npos);

    // 2. EGL native fence sync acceptance for Chromium/Chrome/WebView ANGLE SyncEGL.
    const std::string egl = read_repo_file("guest/android/hardware/qiv/gl/egl_android.cpp");
    CHECK(egl.find("EGL_SYNC_NATIVE_FENCE_ANDROID") != std::string::npos);
    CHECK(egl.find("EGL_SYNC_NATIVE_FENCE_FD_ANDROID") != std::string::npos);
    CHECK(egl.find("g_sync_types") != std::string::npos);

    // 3. Sensors HAL FMQ memfd access to system_server_tmpfs under sys.use_memfd=true (0 AVCs).
    const std::string hal_te = read_repo_file("guest/android/device/qiv/qivplayer/sepolicy/qiv_hal.te");
    CHECK(hal_te.find("allow hal_sensors_default system_server_tmpfs:file { read write map getattr };") !=
          std::string::npos);

    // 4. Preinstalled Chromium no-signin policy stays scoped strictly to org.chromium.chrome.
    const std::string cr_policy = read_repo_file("guest/android/device/qiv/qivplayer/qiv_chromium_policy.xml");
    CHECK(cr_policy.find("package-name=\"org.chromium.chrome\"") != std::string::npos);
    CHECK(cr_policy.find("com.android.chrome") == std::string::npos);
}

TEST_CASE("QivVkCmdRecorder packs dynamic rendering, pipelines, barriers, and CopyBufferToImage2 into QIV_VK_OP_QIV_CMD_BUFFER_BLOB", "[hal][vulkan]") {
    using qiv::gfx::VkWireReader;
    using qiv::vk::QivVkCmdRecorder;

    QivVkCmdRecorder rec;
    REQUIRE(rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT));
    REQUIRE(rec.is_recording());

    const auto buf_handle = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(11ULL));
    const auto img_handle = reinterpret_cast<VkImage>(static_cast<uintptr_t>(22ULL));
    const auto view_handle = reinterpret_cast<VkImageView>(static_cast<uintptr_t>(33ULL));
    const auto pipe_handle = reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(44ULL));
    const auto layout_handle = reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(55ULL));
    const auto ds_handle = reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(66ULL));

    VkImageMemoryBarrier2 barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = img_handle;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    VkDependencyInfo dep{};
    dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep.imageMemoryBarrierCount = 1u;
    dep.pImageMemoryBarriers = &barrier;
    rec.cmd_pipeline_barrier2(&dep);

    VkBufferImageCopy2 copy_reg{};
    copy_reg.sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2;
    copy_reg.bufferOffset = 128ULL;
    copy_reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
    copy_reg.imageExtent = {64u, 64u, 1u};
    VkCopyBufferToImageInfo2 copy_info{};
    copy_info.sType = VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2;
    copy_info.srcBuffer = buf_handle;
    copy_info.dstImage = img_handle;
    copy_info.dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    copy_info.regionCount = 1u;
    copy_info.pRegions = &copy_reg;
    rec.cmd_copy_buffer_to_image2(&copy_info);

    VkRenderingAttachmentInfo color_att{};
    color_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    color_att.imageView = view_handle;
    color_att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color_att.clearValue.color.float32[0] = 0.25f;
    color_att.clearValue.color.float32[3] = 1.0f;
    VkRenderingInfo ren_info{};
    ren_info.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ren_info.renderArea = {{0, 0}, {64u, 64u}};
    ren_info.layerCount = 1u;
    ren_info.colorAttachmentCount = 1u;
    ren_info.pColorAttachments = &color_att;
    rec.cmd_begin_rendering(&ren_info);
    rec.cmd_bind_pipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_handle);
    const uint32_t dyn_off = 256u;
    rec.cmd_bind_descriptor_sets(
        VK_PIPELINE_BIND_POINT_GRAPHICS, layout_handle, 0u, 1u, &ds_handle, 1u, &dyn_off);
    rec.cmd_set_cull_mode(VK_CULL_MODE_BACK_BIT);
    rec.cmd_draw(3u, 1u, 0u, 0u);
    rec.cmd_end_rendering();

    REQUIRE(rec.end());
    REQUIRE(rec.ok());
    REQUIRE(rec.cmd_count() == 8u);

    const std::vector<uint8_t> pkt = rec.build_blob_packet(/*cmd_buf_id=*/777ULL, /*sync_id=*/99ULL);
    REQUIRE(pkt.size() > sizeof(QivVkPacketHeader));

    QivVkPacketHeader hdr{};
    auto outer = VkWireReader::open_packet(pkt, hdr);
    REQUIRE(outer.has_value());
    REQUIRE(hdr.opcode == QIV_VK_OP_QIV_CMD_BUFFER_BLOB);
    REQUIRE(hdr.sync_id == 99ULL);

    uint64_t cb_id = 0ULL;
    uint32_t begin_flags = 0u;
    uint32_t has_inh = 1u;
    uint32_t cmd_count = 0u;
    std::span<const uint8_t> stream;
    REQUIRE(outer->read_pod(cb_id));
    REQUIRE(outer->read_pod(begin_flags));
    REQUIRE(outer->read_pod(has_inh));
    REQUIRE(outer->read_pod(cmd_count));
    REQUIRE(outer->read_bytes(stream));
    REQUIRE(outer->at_end());
    REQUIRE(cb_id == 777ULL);
    REQUIRE(begin_flags == VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);
    REQUIRE(has_inh == 0u);
    REQUIRE(cmd_count == 8u);

    VkWireReader cmd_r(stream);
    auto read_op = [&cmd_r]() -> uint32_t {
        uint32_t op = 0u;
        REQUIRE(cmd_r.read_pod(op));
        return op;
    };

    // 1. PipelineBarrier2
    REQUIRE(read_op() == QIV_VK_OP_vkCmdPipelineBarrier2);
    uint32_t dep_flags = 0u;
    std::vector<qiv::gfx::vk_wire::WireMemoryBarrier2> wm;
    std::vector<qiv::gfx::vk_wire::WireBufferMemoryBarrier2> wb;
    std::vector<qiv::gfx::vk_wire::WireImageMemoryBarrier2> wi;
    REQUIRE(cmd_r.read_pod(dep_flags));
    REQUIRE(cmd_r.read_array(wm, 64u));
    REQUIRE(cmd_r.read_array(wb, 64u));
    REQUIRE(cmd_r.read_array(wi, 64u));
    REQUIRE(wi.size() == 1u);
    REQUIRE(wi[0].image_id == 22ULL);

    // 2. CopyBufferToImage2
    REQUIRE(read_op() == QIV_VK_OP_vkCmdCopyBufferToImage2);
    uint64_t c_buf = 0ULL, c_img = 0ULL;
    uint32_t c_lay = 0u;
    std::vector<qiv::gfx::vk_wire::WireBufferImageCopy> c_regs;
    REQUIRE(cmd_r.read_pod(c_buf));
    REQUIRE(cmd_r.read_pod(c_img));
    REQUIRE(cmd_r.read_pod(c_lay));
    REQUIRE(cmd_r.read_array(c_regs, 64u));
    REQUIRE(c_buf == 11ULL);
    REQUIRE(c_img == 22ULL);
    REQUIRE(c_regs.size() == 1u);
    REQUIRE(c_regs[0].buffer_offset == 128ULL);

    // 3. BeginRendering
    REQUIRE(read_op() == QIV_VK_OP_vkCmdBeginRendering);
    uint32_t r_flags = 0u, r_layers = 0u, r_mask = 0u;
    qiv::gfx::vk_wire::WireRect2D r_area{};
    std::vector<qiv::gfx::vk_wire::WireRenderingAttachment> r_cols;
    uint8_t has_d = 1u, has_s = 1u;
    REQUIRE(cmd_r.read_pod(r_flags));
    REQUIRE(cmd_r.read_pod(r_area));
    REQUIRE(cmd_r.read_pod(r_layers));
    REQUIRE(cmd_r.read_pod(r_mask));
    REQUIRE(cmd_r.read_array(r_cols, 16u));
    REQUIRE(cmd_r.read_pod(has_d));
    REQUIRE(cmd_r.read_pod(has_s));
    REQUIRE(r_cols.size() == 1u);
    REQUIRE(r_cols[0].image_view_id == 33ULL);
    REQUIRE(has_d == 0u);
    REQUIRE(has_s == 0u);

    // 4. BindPipeline
    REQUIRE(read_op() == QIV_VK_OP_vkCmdBindPipeline);
    uint32_t bp = 99u;
    uint64_t pid = 0ULL;
    REQUIRE(cmd_r.read_pod(bp));
    REQUIRE(cmd_r.read_pod(pid));
    REQUIRE(bp == VK_PIPELINE_BIND_POINT_GRAPHICS);
    REQUIRE(pid == 44ULL);

    // 5. BindDescriptorSets
    REQUIRE(read_op() == QIV_VK_OP_vkCmdBindDescriptorSets);
    uint32_t ds_bp = 99u, first_set = 99u;
    uint64_t ds_layout = 0ULL;
    std::vector<uint64_t> set_ids;
    std::vector<uint32_t> dyn_offs;
    REQUIRE(cmd_r.read_pod(ds_bp));
    REQUIRE(cmd_r.read_pod(ds_layout));
    REQUIRE(cmd_r.read_pod(first_set));
    REQUIRE(cmd_r.read_array(set_ids, 16u));
    REQUIRE(cmd_r.read_array(dyn_offs, 16u));
    REQUIRE(ds_layout == 55ULL);
    REQUIRE(set_ids == std::vector<uint64_t>{66ULL});
    REQUIRE(dyn_offs == std::vector<uint32_t>{256u});

    // 6. SetCullMode
    REQUIRE(read_op() == QIV_VK_OP_vkCmdSetCullMode);
    QivVkPodCmdSetCullMode cull_pod{};
    REQUIRE(cmd_r.read_pod(cull_pod));
    REQUIRE(cull_pod.cullMode == VK_CULL_MODE_BACK_BIT);

    // 7. Draw
    REQUIRE(read_op() == QIV_VK_OP_vkCmdDraw);
    QivVkPodCmdDraw draw_pod{};
    REQUIRE(cmd_r.read_pod(draw_pod));
    REQUIRE(draw_pod.vertexCount == 3u);
    REQUIRE(draw_pod.instanceCount == 1u);

    // 8. EndRendering
    REQUIRE(read_op() == QIV_VK_OP_vkCmdEndRendering);
    REQUIRE(cmd_r.at_end());
}

TEST_CASE("GuestPrivateDataStore, build_honest_device_extensions, and has_usable_host_vulkan enforce caps & isolation", "[hal][vulkan]") {
    using qiv::vk::GuestPrivateDataStore;

    // 1. GuestPrivateDataStore stores, overwrites, retrieves 0 when unset, and destroys cleanly.
    GuestPrivateDataStore pds;
    const uint64_t slot1 = pds.create_slot();
    const uint64_t slot2 = pds.create_slot();
    REQUIRE(slot1 != 0ULL);
    REQUIRE(slot2 != 0ULL);
    REQUIRE(slot1 != slot2);

    constexpr uint32_t kObjBuf = 9u; // VK_OBJECT_TYPE_BUFFER
    constexpr uint32_t kObjImg = 10u; // VK_OBJECT_TYPE_IMAGE
    REQUIRE(pds.get_data(kObjBuf, 100ULL, slot1) == 0ULL);
    REQUIRE(pds.set_data(kObjBuf, 100ULL, slot1, 0xCAFEBABE12345678ULL));
    REQUIRE(pds.set_data(kObjImg, 100ULL, slot1, 0xDEADBEEF00000001ULL));
    REQUIRE(pds.set_data(kObjBuf, 100ULL, slot2, 42ULL));
    REQUIRE(pds.get_data(kObjBuf, 100ULL, slot1) == 0xCAFEBABE12345678ULL);
    REQUIRE(pds.get_data(kObjImg, 100ULL, slot1) == 0xDEADBEEF00000001ULL);
    REQUIRE(pds.get_data(kObjBuf, 100ULL, slot2) == 42ULL);

    // Overwrite and destroy slot1; slot2 must remain intact.
    REQUIRE(pds.set_data(kObjBuf, 100ULL, slot1, 999ULL));
    REQUIRE(pds.get_data(kObjBuf, 100ULL, slot1) == 999ULL);
    REQUIRE(pds.destroy_slot(slot1));
    REQUIRE_FALSE(pds.destroy_slot(slot1));
    REQUIRE(pds.get_data(kObjBuf, 100ULL, slot1) == 0ULL);
    REQUIRE(pds.get_data(kObjImg, 100ULL, slot1) == 0ULL);
    REQUIRE(pds.get_data(kObjBuf, 100ULL, slot2) == 42ULL);
    REQUIRE_FALSE(pds.set_data(kObjBuf, 100ULL, slot1, 1ULL));

    // 2. has_usable_host_vulkan returns false when api_version == 0 (ANGLE/software fallback).
    QivVkHostCapsPayload zero_caps{};
    REQUIRE(zero_caps.api_version == 0u);
    REQUIRE_FALSE(qiv::vk::has_usable_host_vulkan(zero_caps));

    QivVkHostCapsPayload ok_caps{};
    ok_caps.api_version = (1u << 22) | (3u << 12);
    REQUIRE(qiv::vk::has_usable_host_vulkan(ok_caps));

    // 2b. Guest ANGLE-on-Vulkan clients are declined cleanly until AHB + provoking_vertex land.
    {
        VkApplicationInfo angle_app{};
        angle_app.pEngineName = "ANGLE";
        VkInstanceCreateInfo angle_ci{};
        angle_ci.pApplicationInfo = &angle_app;
        REQUIRE(qiv::vk::is_guest_angle_vulkan_client(&angle_ci));

        VkApplicationInfo vk3d_app{};
        vk3d_app.pEngineName = "QivVk3D";
        VkInstanceCreateInfo vk3d_ci{};
        vk3d_ci.pApplicationInfo = &vk3d_app;
        REQUIRE_FALSE(qiv::vk::is_guest_angle_vulkan_client(&vk3d_ci));

        VkInstanceCreateInfo null_app_ci{};
        REQUIRE_FALSE(qiv::vk::is_guest_angle_vulkan_client(&null_app_ci));
        REQUIRE_FALSE(qiv::vk::is_guest_angle_vulkan_client(nullptr));
    }

    // 3. build_honest_device_extensions strictly gates on host ext_bits and never exposes AHB/YCbCr.
    auto has_ext = [](const std::vector<qiv::vk::QivVkExtensionDesc>& exts, const char* name) {
        for (const auto& e : exts) {
            if (std::strcmp(e.name, name) == 0) {
                return true;
            }
        }
        return false;
    };

    ok_caps.ext_bits = 0ULL;
    ok_caps.vk12_feature_bits = 0ULL;
    const auto min_exts = qiv::vk::build_honest_device_extensions(ok_caps);
    REQUIRE(has_ext(min_exts, "VK_ANDROID_native_buffer"));
    REQUIRE_FALSE(has_ext(min_exts, "VK_KHR_dynamic_rendering"));
    REQUIRE_FALSE(has_ext(min_exts, "VK_KHR_synchronization2"));
    REQUIRE_FALSE(has_ext(min_exts, "VK_KHR_timeline_semaphore"));
    REQUIRE_FALSE(has_ext(min_exts, "VK_KHR_separate_depth_stencil_layouts"));
    REQUIRE_FALSE(has_ext(min_exts, "VK_ANDROID_external_memory_android_hardware_buffer"));
    REQUIRE_FALSE(has_ext(min_exts, "VK_KHR_sampler_ycbcr_conversion"));

    ok_caps.ext_bits =
        qiv::gfx::kVkExtDynamicRendering |
        qiv::gfx::kVkExtSynchronization2 |
        qiv::gfx::kVkExtTimelineSemaphore;
    ok_caps.vk12_feature_bits = ~0ULL;
    const auto full_exts = qiv::vk::build_honest_device_extensions(ok_caps);
    REQUIRE(has_ext(full_exts, "VK_KHR_dynamic_rendering"));
    REQUIRE(has_ext(full_exts, "VK_KHR_synchronization2"));
    REQUIRE(has_ext(full_exts, "VK_KHR_timeline_semaphore"));
    REQUIRE(has_ext(full_exts, "VK_KHR_separate_depth_stencil_layouts"));
    REQUIRE_FALSE(has_ext(full_exts, "VK_ANDROID_external_memory_android_hardware_buffer"));
    REQUIRE_FALSE(has_ext(full_exts, "VK_KHR_sampler_ycbcr_conversion"));
}

TEST_CASE("Shadow memory dirty-span upload skips gpu_dirty gaps and non-clobbering download preserves CPU writes", "[hal][vulkan]") {
    using qiv::vk::ShadowRangeState;
    using qiv::vk::ShadowSpan;
    using qiv::vk::apply_shadow_download_bytes;
    using qiv::vk::collect_shadow_dirty_spans;

    constexpr uint64_t kAllocSize = 8192ULL; // 2 pages of 4096B
    std::vector<uint8_t> shadow(kAllocSize, 0u);
    std::vector<uint8_t> mirror(kAllocSize, 0u);
    std::vector<uint8_t> page_synced(2u, 0u);

    // 1. Unsynced pages with an active gpu_dirty range [128, 384) skip [128, 384) unless CPU mutated it.
    shadow[200] = 0x77u; // Explicit CPU write inside gpu_dirty gap
    const std::vector<ShadowRangeState> gpu_ranges = {
        {128ULL, 256ULL, true}, // [128, 384)
    };
    const auto first_spans = collect_shadow_dirty_spans(
        shadow.data(), mirror.data(), kAllocSize, page_synced,
        0ULL, kAllocSize, /*force_full=*/false, gpu_ranges);
    REQUIRE(first_spans == std::vector<ShadowSpan>{
        {0ULL, 128ULL},
        {200ULL, 1ULL},
        {384ULL, kAllocSize - 384ULL},
    });

    // Simulate upload finishing cleanly on page 0 & 1 and mark synced.
    std::copy(shadow.begin(), shadow.end(), mirror.begin());
    page_synced[0] = 1u;
    page_synced[1] = 1u;
    REQUIRE(collect_shadow_dirty_spans(
        shadow.data(), mirror.data(), kAllocSize, page_synced,
        0ULL, kAllocSize, /*force_full=*/false, gpu_ranges).empty());

    // 2. Same-page sub-64B / intra-page CPU write [256, 260) while GPU writes [0, 256) and [260, 320).
    shadow[256] = 0xAAu;
    shadow[257] = 0xBBu;
    shadow[258] = 0xCCu;
    shadow[259] = 0xDDu;
    shadow[4095] = 0x11u;
    shadow[4096] = 0x22u; // Adjacent across page boundary

    const auto subpage_spans = collect_shadow_dirty_spans(
        shadow.data(), mirror.data(), kAllocSize, page_synced,
        0ULL, kAllocSize, /*force_full=*/false);
    REQUIRE(subpage_spans == std::vector<ShadowSpan>{
        {256ULL, 4ULL},
        {4095ULL, 2ULL},
    });

    // 3. GPU wait download (overwrite_cpu_dirty=false) merges GPU output into clean bytes [0, 320)
    // WITHOUT clobbering pending CPU write at [256, 260), while updating mirror so upload still detects [256, 260).
    std::vector<uint8_t> host_bytes(320u, 0x5Au);
    host_bytes[256] = 0x01u;
    host_bytes[257] = 0x02u;
    host_bytes[258] = 0x03u;
    host_bytes[259] = 0x04u;
    apply_shadow_download_bytes(
        shadow.data(), mirror.data(), 0ULL, host_bytes.data(), host_bytes.size(),
        /*overwrite_cpu_dirty=*/false);

    REQUIRE(shadow[0] == 0x5Au);
    REQUIRE(shadow[255] == 0x5Au);
    REQUIRE(shadow[256] == 0xAAu);
    REQUIRE(shadow[257] == 0xBBu);
    REQUIRE(shadow[258] == 0xCCu);
    REQUIRE(shadow[259] == 0xDDu);
    REQUIRE(shadow[260] == 0x5Au);
    REQUIRE(shadow[319] == 0x5Au);
    REQUIRE(mirror[256] == 0x01u);

    const auto post_wait_spans = collect_shadow_dirty_spans(
        shadow.data(), mirror.data(), kAllocSize, page_synced,
        0ULL, kAllocSize, /*force_full=*/false);
    REQUIRE(post_wait_spans == std::vector<ShadowSpan>{
        {256ULL, 4ULL},
        {4095ULL, 2ULL},
    });

    // 4. Explicit invalidate (overwrite_cpu_dirty=true) discards pending CPU writes in range.
    apply_shadow_download_bytes(
        shadow.data(), mirror.data(), 0ULL, host_bytes.data(), host_bytes.size(),
        /*overwrite_cpu_dirty=*/true);
    REQUIRE(shadow[256] == 0x01u);
    REQUIRE(mirror[256] == 0x01u);
    const auto post_inv_spans = collect_shadow_dirty_spans(
        shadow.data(), mirror.data(), kAllocSize, page_synced,
        0ULL, kAllocSize, /*force_full=*/false);
    REQUIRE(post_inv_spans == std::vector<ShadowSpan>{{4095ULL, 2ULL}});
}

TEST_CASE("QivVk end_command_buffer_with_sync flushes coherent Type-1 shadow bytes before QIV_VK_OP_QIV_CMD_BUFFER_BLOB", "[hal][vulkan]") {
    using qiv::gfx::VkWireReader;
    using qiv::gfx::VkWireWriter;
    using qiv::vk::QivVkCmdRecorder;
    using qiv::vk::collect_shadow_dirty_spans;

    // 1. Simulate vkMapMemory on Type-1 coherent shadow allocation and write compressed ETC2 texels.
    constexpr uint64_t kMemId = 77ULL;
    constexpr uint64_t kAllocSize = 4096ULL;
    std::vector<uint8_t> shadow(kAllocSize, 0u);
    std::vector<uint8_t> mirror(kAllocSize, 0u);
    std::vector<uint8_t> page_synced(1u, 0u);

    const std::array<uint8_t, 16> etc2_bytes = {
        0xFEu, 0xDCu, 0xBAu, 0x98u, 0x76u, 0x54u, 0x32u, 0x10u,
        0x01u, 0x23u, 0x45u, 0x67u, 0x89u, 0xABu, 0xCDu, 0xEFu,
    };
    constexpr uint64_t kTexOffset = 64ULL;
    std::memcpy(shadow.data() + kTexOffset, etc2_bytes.data(), etc2_bytes.size());

    // 2. Record vkCmdCopyBufferToImage without calling vkQueueSubmit.
    QivVkCmdRecorder rec;
    REQUIRE(rec.begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr));
    VkBufferImageCopy region{};
    region.bufferOffset = kTexOffset;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
    region.imageExtent = {4u, 4u, 1u};
    rec.cmd_copy_buffer_to_image(
        reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(11ULL)),
        reinterpret_cast<VkImage>(static_cast<uintptr_t>(22ULL)),
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        1u,
        &region);

    std::vector<uint32_t> sent_opcodes;
    std::vector<uint8_t> uploaded_bytes;
    uint64_t next_sync = 1ULL;

    const VkResult res = qiv::vk::end_command_buffer_with_sync(
        rec,
        /*host_cb_id=*/33ULL,
        [&]() noexcept { return next_sync++; },
        [&]() -> VkResult {
            const auto spans = collect_shadow_dirty_spans(
                shadow.data(), mirror.data(), kAllocSize, page_synced,
                0ULL, kAllocSize, /*force_full=*/false);
            REQUIRE_FALSE(spans.empty());
            for (const auto& sp : spans) {
                VkWireWriter w;
                REQUIRE(w.write_pod<uint64_t>(kMemId));
                REQUIRE(w.write_pod<uint64_t>(sp.offset));
                REQUIRE(w.write_bytes(shadow.data() + sp.offset, static_cast<size_t>(sp.size)));
                const auto pkt = w.finish_packet(QIV_VK_OP_QIV_MEMORY_UPLOAD, next_sync++);
                QivVkPacketHeader hdr{};
                auto rr = VkWireReader::open_packet(pkt, hdr);
                REQUIRE(rr.has_value());
                sent_opcodes.push_back(hdr.opcode);
                uploaded_bytes.resize(kAllocSize, 0u);
                std::memcpy(mirror.data() + sp.offset, shadow.data() + sp.offset, static_cast<size_t>(sp.size));
                std::memcpy(uploaded_bytes.data() + sp.offset, shadow.data() + sp.offset, static_cast<size_t>(sp.size));
            }
            page_synced[0] = 1u;
            return VK_SUCCESS;
        },
        [&](const std::vector<uint8_t>& blob_pkt) -> VkResult {
            QivVkPacketHeader hdr{};
            auto rr = VkWireReader::open_packet(blob_pkt, hdr);
            REQUIRE(rr.has_value());
            sent_opcodes.push_back(hdr.opcode);
            return VK_SUCCESS;
        });

    REQUIRE(res == VK_SUCCESS);
    REQUIRE(sent_opcodes.size() == 2u);
    REQUIRE(sent_opcodes[0] == QIV_VK_OP_QIV_MEMORY_UPLOAD);
    REQUIRE(sent_opcodes[1] == QIV_VK_OP_QIV_CMD_BUFFER_BLOB);
    REQUIRE(std::memcmp(uploaded_bytes.data() + kTexOffset, etc2_bytes.data(), etc2_bytes.size()) == 0);
    REQUIRE(collect_shadow_dirty_spans(
        shadow.data(), mirror.data(), kAllocSize, page_synced,
        0ULL, kAllocSize, /*force_full=*/false).empty());
}

TEST_CASE("QivVk gates depth/float format features, disables ASTC_HDR, clamps transcoded maxExtent, and enforces limits", "[hal][vulkan]") {
    using qiv::vk::compute_format_properties;
    using qiv::vk::compute_image_format_properties;
    using qiv::vk::compute_max_inline_uniform_total_size;
    using qiv::vk::populate_physical_device_limits;
    using qiv::vk::populate_vk12_features;
    using qiv::vk::populate_vk13_features;
    using qiv::vk::populate_vk13_properties;

    // 1. Zeroed / conservative host caps must NOT advertise D24, X8_D24, depth linear filter, or R32 linear/blend.
    QivVkHostCapsPayload empty_caps{};
    VkFormatFeatureFlags2 lin = 0ULL;
    VkFormatFeatureFlags2 opt = 0ULL;
    VkFormatFeatureFlags2 buf = 0ULL;

    compute_format_properties(empty_caps, VK_FORMAT_D24_UNORM_S8_UINT, lin, opt, buf);
    REQUIRE(opt == 0ULL);
    compute_format_properties(empty_caps, VK_FORMAT_X8_D24_UNORM_PACK32, lin, opt, buf);
    REQUIRE(opt == 0ULL);

    compute_format_properties(empty_caps, VK_FORMAT_D16_UNORM, lin, opt, buf);
    REQUIRE((opt & VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT) != 0ULL);
    REQUIRE((opt & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT) == 0ULL);

    compute_format_properties(empty_caps, VK_FORMAT_D32_SFLOAT, lin, opt, buf);
    REQUIRE((opt & VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT) != 0ULL);
    REQUIRE((opt & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT) == 0ULL);

    for (VkFormat f32 : {VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT}) {
        compute_format_properties(empty_caps, f32, lin, opt, buf);
        REQUIRE((opt & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT) != 0ULL);
        REQUIRE((opt & VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT) != 0ULL);
        REQUIRE((opt & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT) == 0ULL);
        REQUIRE((opt & VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BLEND_BIT) == 0ULL);
        REQUIRE((lin & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT) == 0ULL);
    }

    // 2. Host-probed capability bits enable only the matching depth/float features.
    QivVkHostCapsPayload probed = empty_caps;
    probed.ext_bits =
        qiv::gfx::kVkExtFmtD24UnormS8Uint |
        qiv::gfx::kVkExtFmtD16UnormLinearFilter |
        qiv::gfx::kVkExtFmtR32FloatLinearFilter |
        qiv::gfx::kVkExtFmtR32FloatBlend;

    compute_format_properties(probed, VK_FORMAT_D24_UNORM_S8_UINT, lin, opt, buf);
    REQUIRE((opt & VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT) != 0ULL);
    compute_format_properties(probed, VK_FORMAT_X8_D24_UNORM_PACK32, lin, opt, buf);
    REQUIRE(opt == 0ULL); // Still off without kVkExtFmtX8D24UnormPack32

    compute_format_properties(probed, VK_FORMAT_D16_UNORM, lin, opt, buf);
    REQUIRE((opt & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0ULL);
    compute_format_properties(probed, VK_FORMAT_D32_SFLOAT, lin, opt, buf);
    REQUIRE((opt & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT) == 0ULL);

    compute_format_properties(probed, VK_FORMAT_R32_SFLOAT, lin, opt, buf);
    REQUIRE((opt & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0ULL);
    REQUIRE((opt & VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BLEND_BIT) != 0ULL);
    REQUIRE((lin & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT) == 0ULL);

    // 3. Unbacked Vulkan 1.2/1.3 features (samplerFilterMinmax,
    // descriptorBindingInlineUniformBlockUpdateAfterBind, subgroupSizeControl, computeFullSubgroups,
    // textureCompressionASTC_HDR) are ALWAYS forced VK_FALSE even if all synthetic capability bits
    // are set, while backed features like separateDepthStencilLayouts, subgroupBroadcastDynamicId,
    // and inlineUniformBlock propagate faithfully.
    probed.vk12_feature_bits = ~0ULL;
    VkPhysicalDeviceVulkan12Features f12{};
    f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    populate_vk12_features(probed, f12);
    REQUIRE(f12.timelineSemaphore == VK_TRUE);
    REQUIRE(f12.imagelessFramebuffer == VK_TRUE);
    REQUIRE(f12.samplerFilterMinmax == VK_FALSE);
    REQUIRE(f12.descriptorIndexing == VK_FALSE);
    REQUIRE(f12.runtimeDescriptorArray == VK_FALSE);
    REQUIRE(f12.separateDepthStencilLayouts == VK_TRUE);
    REQUIRE(f12.subgroupBroadcastDynamicId == VK_TRUE);

    probed.vk13_feature_bits = ~0ULL;
    VkPhysicalDeviceVulkan13Features f13{};
    f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    populate_vk13_features(probed, f13);
    REQUIRE(f13.inlineUniformBlock == VK_TRUE);
    REQUIRE(f13.synchronization2 == VK_TRUE);
    REQUIRE(f13.dynamicRendering == VK_TRUE);
    REQUIRE(f13.descriptorBindingInlineUniformBlockUpdateAfterBind == VK_FALSE);
    REQUIRE(f13.subgroupSizeControl == VK_TRUE);
    REQUIRE(f13.computeFullSubgroups == VK_TRUE);
    REQUIRE(f13.textureCompressionASTC_HDR == VK_FALSE);
    compute_format_properties(probed, VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK, lin, opt, buf);
    REQUIRE(opt == 0ULL);

    // 3b. Vulkan 1.3 properties propagate requiredSubgroupSizeStages strictly from subgroupSizeControl
    // and clamp maxInlineUniformTotalSize to UINT32_MAX instead of wrapping 32-bit multiplication.
    REQUIRE(compute_max_inline_uniform_total_size(256u, 4u) == 1024u);
    REQUIRE(compute_max_inline_uniform_total_size(65536u, 65536u) ==
            std::numeric_limits<uint32_t>::max());
    REQUIRE(compute_max_inline_uniform_total_size(4194304u, 4194304u) ==
            std::numeric_limits<uint32_t>::max());
    QivVkHostCapsPayload huge_iub_caps = probed;
    huge_iub_caps.max_inline_uniform_block_size = 4194304u;
    huge_iub_caps.max_descriptor_set_inline_uniform_blocks = 4194304u;
    VkPhysicalDeviceLimits dummy_lim{};
    dummy_lim.minTexelBufferOffsetAlignment = 64u;
    VkPhysicalDeviceVulkan13Properties p13{};
    p13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES;
    populate_vk13_properties(huge_iub_caps, dummy_lim, p13);
    REQUIRE(p13.requiredSubgroupSizeStages == VK_SHADER_STAGE_COMPUTE_BIT);
    REQUIRE(p13.maxInlineUniformTotalSize == std::numeric_limits<uint32_t>::max());
    huge_iub_caps.vk13_feature_bits &= ~qiv::gfx::kVk13FeatSubgroupSizeControl;
    populate_vk13_properties(huge_iub_caps, dummy_lim, p13);
    REQUIRE(p13.requiredSubgroupSizeStages == 0u);

    // 4. Transcoded-only ETC2/ASTC clamp maxExtent to <= 8192 even when host maxImageDimension2D == 16384.
    QivVkHostCapsPayload tc_caps{};
    tc_caps.max_image_dimension_2d = 16384u;
    tc_caps.feature_bits = qiv::gfx::kVkFeatTextureCompressionBC;
    tc_caps.ext_bits = qiv::gfx::kVkExtTranscodeETC2 | qiv::gfx::kVkExtTranscodeASTC_LDR;

    VkImageFormatProperties ifp{};
    REQUIRE(compute_image_format_properties(
        tc_caps, VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK,
        VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT, &ifp) == VK_SUCCESS);
    REQUIRE(ifp.maxExtent.width == 8192u);
    REQUIRE(ifp.maxExtent.height == 8192u);
    REQUIRE(ifp.maxMipLevels == 14u);

    REQUIRE(compute_image_format_properties(
        tc_caps, VK_FORMAT_ASTC_4x4_UNORM_BLOCK,
        VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT, &ifp) == VK_SUCCESS);
    REQUIRE(ifp.maxExtent.width == 8192u);
    REQUIRE(ifp.maxExtent.height == 8192u);
    REQUIRE(ifp.maxMipLevels == 14u);

    // Native formats keep full 16384 maxExtent.
    REQUIRE(compute_image_format_properties(
        tc_caps, VK_FORMAT_BC7_UNORM_BLOCK,
        VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT, &ifp) == VK_SUCCESS);
    REQUIRE(ifp.maxExtent.width == 16384u);
    REQUIRE(ifp.maxExtent.height == 16384u);

    tc_caps.ext_bits |= qiv::gfx::kVkExtNativeETC2;
    REQUIRE(compute_image_format_properties(
        tc_caps, VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK,
        VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT, &ifp) == VK_SUCCESS);
    REQUIRE(ifp.maxExtent.width == 16384u);

    // 5. Limits enforce maxPerStageResources >= max(per-stage limits) and viewportBoundsRange consistency.
    tc_caps.max_per_stage_descriptor_sampled_images = 1024u;
    tc_caps.max_per_stage_descriptor_samplers = 512u;
    tc_caps.max_per_stage_resources = 0u;
    VkPhysicalDeviceLimits lim{};
    populate_physical_device_limits(tc_caps, lim);
    REQUIRE(lim.maxPerStageResources >= lim.maxPerStageDescriptorSamplers);
    REQUIRE(lim.maxPerStageResources >= lim.maxPerStageDescriptorUniformBuffers);
    REQUIRE(lim.maxPerStageResources >= lim.maxPerStageDescriptorStorageBuffers);
    REQUIRE(lim.maxPerStageResources >= lim.maxPerStageDescriptorSampledImages);
    REQUIRE(lim.maxPerStageResources >= lim.maxPerStageDescriptorStorageImages);
    REQUIRE(lim.maxPerStageResources >= lim.maxPerStageDescriptorInputAttachments);
    REQUIRE(lim.maxPerStageResources >= 1024u);
    REQUIRE(lim.maxViewportDimensions[0] == 16384u);
    REQUIRE(lim.maxViewportDimensions[1] == 16384u);
    REQUIRE(lim.viewportBoundsRange[0] == -32768.0f);
    REQUIRE(lim.viewportBoundsRange[1] == 32767.0f);

    // 5b. Feature-gated VkPhysicalDeviceLimits (dEQP-VK.info.device_properties):
    //     limits must stay at unsupported values when features are absent and meet
    //     Vulkan 1.0/1.2 minimums whenever the corresponding host feature bits are set.
    {
        QivVkHostCapsPayload no_feat_caps{};
        VkPhysicalDeviceLimits off_lim{};
        populate_physical_device_limits(no_feat_caps, off_lim);
        REQUIRE(off_lim.maxTessellationGenerationLevel == 0u);
        REQUIRE(off_lim.maxTessellationPatchSize == 0u);
        REQUIRE(off_lim.maxGeometryShaderInvocations == 0u);
        REQUIRE(off_lim.maxFragmentDualSrcAttachments == 0u);
        REQUIRE(off_lim.subPixelInterpolationOffsetBits == 0u);
        REQUIRE(off_lim.storageImageSampleCounts == VK_SAMPLE_COUNT_1_BIT);
        REQUIRE(off_lim.lineWidthRange[1] == 1.0f);
        REQUIRE(off_lim.pointSizeRange[1] == 1.0f);

        QivVkHostCapsPayload all_feat_caps{};
        all_feat_caps.feature_bits =
            qiv::gfx::kVkFeatTessellationShader |
            qiv::gfx::kVkFeatGeometryShader |
            qiv::gfx::kVkFeatDualSrcBlend |
            qiv::gfx::kVkFeatSampleRateShading |
            qiv::gfx::kVkFeatShaderStorageImageMultisample |
            qiv::gfx::kVkFeatWideLines |
            qiv::gfx::kVkFeatLargePoints;
        VkPhysicalDeviceLimits on_lim{};
        populate_physical_device_limits(all_feat_caps, on_lim);
        REQUIRE(on_lim.maxTessellationGenerationLevel >= 64u);
        REQUIRE(on_lim.maxTessellationPatchSize >= 32u);
        REQUIRE(on_lim.maxTessellationControlPerVertexInputComponents >= 64u);
        REQUIRE(on_lim.maxTessellationControlPerVertexOutputComponents >= 64u);
        REQUIRE(on_lim.maxTessellationControlPerPatchOutputComponents >= 120u);
        REQUIRE(on_lim.maxTessellationControlTotalOutputComponents >= 2048u);
        REQUIRE(on_lim.maxTessellationEvaluationInputComponents >= 64u);
        REQUIRE(on_lim.maxTessellationEvaluationOutputComponents >= 64u);
        REQUIRE(on_lim.maxGeometryShaderInvocations >= 32u);
        REQUIRE(on_lim.maxGeometryInputComponents >= 64u);
        REQUIRE(on_lim.maxGeometryOutputComponents >= 64u);
        REQUIRE(on_lim.maxGeometryOutputVertices >= 256u);
        REQUIRE(on_lim.maxGeometryTotalOutputComponents >= 1024u);
        REQUIRE(on_lim.maxFragmentDualSrcAttachments >= 1u);
        REQUIRE(on_lim.subPixelInterpolationOffsetBits >= 4u);
        REQUIRE((on_lim.storageImageSampleCounts & (VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT)) ==
                (VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT));
        REQUIRE(on_lim.lineWidthRange[1] >= 8.0f);
        REQUIRE(on_lim.pointSizeRange[1] >= 64.0f);
    }

    // 6. SELinux policy grants gpuservice least-privilege access to /dev/qiv_asg and GPU identity
    // properties so `cmd gpu vkjson` succeeds under Enforcing SELinux with 0 AVCs.
    const std::string hal_te = read_repo_file("guest/android/device/qiv/qivplayer/sepolicy/qiv_hal.te");
    REQUIRE(hal_te.find("allow gpuservice qiv_asg_device:chr_file { open read write ioctl map getattr };") !=
            std::string::npos);
    REQUIRE(hal_te.find("get_prop(gpuservice, vendor_qiv_gpu_prop)") != std::string::npos);
    const std::string prop_ctx = read_repo_file("guest/android/device/qiv/qivplayer/sepolicy/property_contexts");
    REQUIRE(prop_ctx.find("persist.vendor.qiv.allow_angle_vulkan") != std::string::npos);

    // 7. Protocol version + opcode-table hash handshake validation fails closed on any mismatch.
    QivVkHostCapsPayload valid_caps{};
    valid_caps.struct_version = qiv::gfx::kQivVkHostCapsVersion;
    valid_caps.api_version = VK_API_VERSION_1_3;
    valid_caps.wire_protocol_version = QIV_VK_WIRE_PROTOCOL_VERSION;
    valid_caps.opcode_table_hash = QIV_VK_OPCODE_TABLE_HASH;
    REQUIRE(qiv::vk::validate_host_caps_handshake(valid_caps));
    REQUIRE(qiv::vk::has_usable_host_vulkan(valid_caps));

    {
        auto bad_ver = valid_caps;
        bad_ver.wire_protocol_version = QIV_VK_WIRE_PROTOCOL_VERSION + 1u;
        REQUIRE_FALSE(qiv::vk::validate_host_caps_handshake(bad_ver));
        REQUIRE_FALSE(qiv::vk::has_usable_host_vulkan(bad_ver));
    }
    {
        auto bad_hash = valid_caps;
        bad_hash.opcode_table_hash ^= 1ULL;
        REQUIRE_FALSE(qiv::vk::validate_host_caps_handshake(bad_hash));
        REQUIRE_FALSE(qiv::vk::has_usable_host_vulkan(bad_hash));
    }
    {
        auto bad_struct = valid_caps;
        bad_struct.struct_version = 1u;
        REQUIRE_FALSE(qiv::vk::validate_host_caps_handshake(bad_struct));
        REQUIRE_FALSE(qiv::vk::has_usable_host_vulkan(bad_struct));
    }

    // 8. Automated preview & release GitHub workflows are removed (manual releases only).
    const auto repo_root = std::filesystem::path(QIV_SOURCE_DIR);
    REQUIRE_FALSE(std::filesystem::exists(repo_root / ".github/workflows/preview.yml"));
    REQUIRE_FALSE(std::filesystem::exists(repo_root / ".github/workflows/release.yml"));
    REQUIRE_FALSE(std::filesystem::exists(repo_root / ".github/release.yml"));
}

TEST_CASE("F4: Vulkan feature XMLs are SKU-gated, unbacked dEQP XMLs are removed, and conformanceVersion is zeroed", "[hal][vulkan][f4]") {
    // 1. qivplayer_x86_64.mk installs Vulkan XMLs strictly under etc/permissions/sku_vk11/ and
    //    etc/permissions/sku_vk12/ (level-0 / compute-0) and drops unbacked dEQP level XMLs.
    const std::string mk = read_repo_file("guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk");
    REQUIRE(mk.find("$(TARGET_COPY_OUT_VENDOR)/etc/permissions/sku_vk11/android.hardware.vulkan.version.xml") !=
            std::string::npos);
    REQUIRE(mk.find("$(TARGET_COPY_OUT_VENDOR)/etc/permissions/sku_vk11/android.hardware.vulkan.level.xml") !=
            std::string::npos);
    REQUIRE(mk.find("$(TARGET_COPY_OUT_VENDOR)/etc/permissions/sku_vk11/android.hardware.vulkan.compute.xml") !=
            std::string::npos);
    REQUIRE(mk.find("$(TARGET_COPY_OUT_VENDOR)/etc/permissions/sku_vk12/android.hardware.vulkan.version.xml") !=
            std::string::npos);
    REQUIRE(mk.find("$(TARGET_COPY_OUT_VENDOR)/etc/permissions/sku_vk12/android.hardware.vulkan.level.xml") !=
            std::string::npos);
    REQUIRE(mk.find("$(TARGET_COPY_OUT_VENDOR)/etc/permissions/sku_vk12/android.hardware.vulkan.compute.xml") !=
            std::string::npos);
    REQUIRE(mk.find("$(TARGET_COPY_OUT_VENDOR)/etc/permissions/sku_vk/") == std::string::npos);
    REQUIRE(mk.find("$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.") ==
            std::string::npos);
    REQUIRE(mk.find("deqp.level") == std::string::npos);

    const std::string vk12_xml =
        read_repo_file("guest/android/device/qiv/qivplayer/android.hardware.vulkan.version-1_2.xml");
    REQUIRE(vk12_xml.find("android.hardware.vulkan.version") != std::string::npos);
    REQUIRE(vk12_xml.find("4202496") != std::string::npos);

    // 2. append_gfx_sku_cmdline sets androidboot.product.vendor.sku=vk12|vk11|angle cleanly and idempotently.
    std::string cmd = "androidboot.hardware=qivplayer androidboot.selinux=enforcing init=/init";
    qiv::app::append_gfx_sku_cmdline(cmd, true, qiv::gfx::kVkApiVersion1_2);
    REQUIRE(cmd ==
            "androidboot.hardware=qivplayer androidboot.selinux=enforcing init=/init "
            "androidboot.product.vendor.sku=vk12");

    qiv::app::append_gfx_sku_cmdline(cmd, true, qiv::gfx::kVkApiVersion1_1);
    REQUIRE(cmd ==
            "androidboot.hardware=qivplayer androidboot.selinux=enforcing init=/init "
            "androidboot.product.vendor.sku=vk11");

    qiv::app::append_gfx_sku_cmdline(cmd, false, qiv::gfx::kVkApiVersion1_2);
    REQUIRE(cmd ==
            "androidboot.hardware=qivplayer androidboot.selinux=enforcing init=/init "
            "androidboot.product.vendor.sku=angle");

    // Mid-string replacement preserves unrelated tokens and leaves no double spaces.
    std::string mid =
        "foo=1 androidboot.product.vendor.sku=vk12 my_androidboot.product.vendor.sku=keep bar=2";
    qiv::app::append_gfx_sku_cmdline(mid, false, 0u);
    REQUIRE(mid == "foo=1 my_androidboot.product.vendor.sku=keep bar=2 androidboot.product.vendor.sku=angle");

    std::string empty;
    qiv::app::append_gfx_sku_cmdline(empty, true, qiv::gfx::kVkApiVersion1_2);
    REQUIRE(empty == "androidboot.product.vendor.sku=vk12");

    // 3. fill_driver_properties reports honest VkConformanceVersion{0, 0, 0, 0} (unsubmitted to Khronos CTS)
    //    and neutral driverName == "QivPlayer" for the non-preset baseline.
    for (uint32_t vid : {0x5143u, 0x1AE0u}) {
        VkDriverId driver_id{};
        char driver_name[VK_MAX_DRIVER_NAME_SIZE]{};
        char driver_info[VK_MAX_DRIVER_INFO_SIZE]{};
        VkConformanceVersion conf{1u, 3u, 2u, 1u};
        qiv::vk::fill_driver_properties(vid, VK_API_VERSION_1_2, driver_id, driver_name, driver_info, conf);
        REQUIRE(conf.major == 0u);
        REQUIRE(conf.minor == 0u);
        REQUIRE(conf.subminor == 0u);
        REQUIRE(conf.patch == 0u);
        if (vid == 0x1AE0u) {
            REQUIRE(std::string_view(driver_name) == "QivPlayer");
        } else {
            REQUIRE(std::strlen(driver_name) > 0u);
        }
        REQUIRE(std::strlen(driver_info) > 0u);
    }
}

TEST_CASE("S3.1 /dev/qiv_audio is restricted to 0660 audioserver:audio with neverallow appdomain and AAudio APK",
          "[hal][audio][phase7a5][s31]") {
    const std::string uev = read_repo_file("guest/android/device/qiv/qivplayer/ueventd.qivplayer.rc");
    REQUIRE(uev.find("/dev/qiv_audio") != std::string::npos);
    REQUIRE(uev.find("/dev/qiv_audio            0660   audioserver audio") != std::string::npos);
    REQUIRE(uev.find("/dev/qiv_audio            0666") == std::string::npos);

    const std::string drv = read_repo_file("guest/kernel/drivers/qiv/qiv_audio.c");
    REQUIRE(drv.find("adev->misc.mode = 0660;") != std::string::npos);
    REQUIRE(drv.find("adev->misc.mode = 0666;") == std::string::npos);

    const std::string hal_te = read_repo_file("guest/android/device/qiv/qivplayer/sepolicy/qiv_hal.te");
    REQUIRE(hal_te.find("\nallow appdomain qiv_audio_device") == std::string::npos);
    REQUIRE(hal_te.rfind("allow appdomain qiv_audio_device", 0u) == std::string::npos);
    REQUIRE(hal_te.find("neverallow appdomain qiv_audio_device:chr_file { open read write ioctl };") !=
            std::string::npos);
    REQUIRE(hal_te.find("allow hal_audio_default qiv_audio_device:chr_file") != std::string::npos);
    REQUIRE(hal_te.find("allow audioserver qiv_audio_device:chr_file") != std::string::npos);

    const std::string dev_te = read_repo_file("guest/android/device/qiv/qivplayer/sepolicy/device.te");
    REQUIRE(dev_te.find("type qiv_audio_device, dev_type;") != std::string::npos);
    REQUIRE(dev_te.find("type qiv_audio_device, dev_type, mlstrustedobject;") == std::string::npos);

    const std::string apk = read_repo_file("guest/tests/qiv_arm64_game_apk/jni/main.cpp");
    REQUIRE(apk.find("\"/dev/qiv_audio\"") == std::string::npos);
    REQUIRE(apk.find("libaaudio.so") != std::string::npos);
    REQUIRE(apk.find("AAudio_createStreamBuilder") != std::string::npos);
    REQUIRE(apk.find("AAudioStream_write") != std::string::npos);
}

TEST_CASE("S3.2 unbacked feature XMLs are removed, Bluetooth stays unavailable, and evidence TSV exists",
          "[hal][features][phase7a5][s32]") {
    const std::string mk = read_repo_file("guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk");
    // Phase 7B.2: android.hardware.location.gps.xml is backed by android.hardware.gnss-service.qiv + /dev/qiv_gnss.
    REQUIRE(mk.find("android.hardware.location.gps.xml") != std::string::npos);
    // Phase 7B.3: android.hardware.audio.low_latency.xml is backed by PRIMARY|FAST (10 ms) + QivAudioDevice IAudioClient3.
    REQUIRE(mk.find("android.hardware.audio.low_latency.xml") != std::string::npos);
    // Phase 7B.7: android.hardware.camera.autofocus.xml is backed by EmulatedRequestState::ProcessAF() + AIDL V3 ICameraProvider.
    REQUIRE(mk.find("android.hardware.camera.autofocus.xml") != std::string::npos);
    REQUIRE(mk.find("android.hardware.camera.flash-autofocus.xml") == std::string::npos);
    REQUIRE(mk.find("android.hardware.camera.concurrent.xml") == std::string::npos);
    REQUIRE(mk.find("android.hardware.camera.full.xml") == std::string::npos);
    REQUIRE(mk.find("android.hardware.camera.front.xml") != std::string::npos);
    REQUIRE(mk.find("android.hardware.vulkan.version-1_1.xml") != std::string::npos);
    REQUIRE(mk.find("android.hardware.vulkan.version-1_2.xml") != std::string::npos);
    REQUIRE(mk.find("ro.surface_flinger.vsync_event_phase_offset_ns=1000000") != std::string::npos);
    REQUIRE(mk.find("ro.surface_flinger.vsync_sf_event_phase_offset_ns=1000000") != std::string::npos);

    const std::string unavail = read_repo_file(
        "guest/android/device/qiv/qivplayer/qiv_unavailable_features.xml");
    REQUIRE(unavail.find("android.hardware.bluetooth") != std::string::npos);
    // Phase 7B.3: android.hardware.microphone is now backed by bidirectional /dev/qiv_audio WASAPI capture.
    REQUIRE(unavail.find("android.hardware.microphone") == std::string::npos);

    const std::string tsv = read_repo_file(
        "guest/android/device/qiv/qivplayer/feature_evidence.tsv");
    REQUIRE(tsv.find("android.hardware.vulkan.version-1_2.xml") != std::string::npos);
    REQUIRE(tsv.find("android.hardware.audio.output.xml") != std::string::npos);
    REQUIRE(tsv.find("android.hardware.audio.low_latency.xml") != std::string::npos);
    REQUIRE(tsv.find("android.hardware.location.gps.xml") != std::string::npos);
    REQUIRE(tsv.find("android.hardware.camera.autofocus.xml") != std::string::npos);

    // Phase 7B.7: Upright WindowManager orientation lock (prevents sideways YouTube in Tablet & Phone Fullscreen)
    // and honest GL_OES_compressed_ETC1_RGB8_texture exposure in libGLESv2_qiv.
    const std::string boot_sh = read_repo_file("guest/android/device/qiv/qivplayer/qiv_boot_complete.sh");
    REQUIRE(boot_sh.find("cmd window fixed-to-user-rotation enabled") != std::string::npos);
    REQUIRE(boot_sh.find("cmd window user-rotation lock 0") != std::string::npos);
    REQUIRE(boot_sh.find("cmd window set-ignore-orientation-request true") != std::string::npos);

    const std::string fw_cfg = read_repo_file(
        "guest/android/device/qiv/qivplayer/overlay/frameworks/base/core/res/res/values/config.xml");
    REQUIRE(fw_cfg.find("config_letterboxIsPolicyForIgnoringRequestedOrientationEnabled\">true<") != std::string::npos);
    REQUIRE(fw_cfg.find("config_letterboxBackgroundType\">0<") != std::string::npos);
    REQUIRE(fw_cfg.find("config_letterboxIsEducationEnabled\">false<") != std::string::npos);

    const std::string gl2_cpp = read_repo_file("guest/android/hardware/qiv/gl/gles2_android.cpp");
    REQUIRE(gl2_cpp.find("\"GL_OES_compressed_ETC1_RGB8_texture\"") != std::string::npos);
}

TEST_CASE("S3.3 kernel build pins verified SHA-256 and enforces dev/shipping hardening fragments",
          "[hal][kernel][phase7a5][s33]") {
    const std::string build_sh = read_repo_file("guest/kernel/scripts/build_kernel.sh");
    REQUIRE(build_sh.find(
                "KERNEL_TARBALL_SHA256=\"e47276bbbc8aa191c5421ff2f6e0da87e25073042bc242e4afb1e53ab4ddcd80\"") !=
            std::string::npos);
    const size_t verify_pos = build_sh.find("verify_tarball \"${TARBALL}\"");
    const size_t extract_pos = build_sh.find("tar -xf \"${TARBALL}\"");
    REQUIRE(verify_pos != std::string::npos);
    REQUIRE(extract_pos != std::string::npos);
    REQUIRE(verify_pos < extract_pos);
    REQUIRE(build_sh.find("QIV_KERNEL_FLAVOUR") != std::string::npos);

    const std::string base_frag = read_repo_file("guest/kernel/configs/linux-6.1-qiv-x86_64.fragment");
    REQUIRE(base_frag.find("CONFIG_RANDOMIZE_BASE=n") == std::string::npos);

    const std::string hard_frag = read_repo_file("guest/kernel/configs/linux-6.1-qiv-hardening.fragment");
    REQUIRE(hard_frag.find("CONFIG_RANDOMIZE_BASE=y") != std::string::npos);
    REQUIRE(hard_frag.find("CONFIG_STACKPROTECTOR_STRONG=y") != std::string::npos);
    REQUIRE(hard_frag.find("CONFIG_HARDENED_USERCOPY=y") != std::string::npos);
    REQUIRE(hard_frag.find("CONFIG_FORTIFY_SOURCE=y") != std::string::npos);
    REQUIRE(hard_frag.find("CONFIG_SLAB_FREELIST_HARDENED=y") != std::string::npos);
    REQUIRE(hard_frag.find("CONFIG_INIT_ON_ALLOC_DEFAULT_ON=y") != std::string::npos);
    REQUIRE(hard_frag.find("CONFIG_STRICT_KERNEL_RWX=y") != std::string::npos);
    REQUIRE(hard_frag.find("CONFIG_MODULE_SIG_FORCE=y") != std::string::npos);
    REQUIRE(hard_frag.find("CONFIG_SECURITY_DMESG_RESTRICT=y") != std::string::npos);
    REQUIRE(hard_frag.find("CONFIG_IKCONFIG_PROC=y") != std::string::npos);

    const std::string ship_frag = read_repo_file("guest/kernel/configs/linux-6.1-qiv-shipping.fragment");
    REQUIRE(ship_frag.find("# CONFIG_DEBUG_FS is not set") != std::string::npos);
    REQUIRE(ship_frag.find("# CONFIG_USER_NS is not set") != std::string::npos);
    REQUIRE(ship_frag.find("# CONFIG_SECURITY_SELINUX_DEVELOP is not set") != std::string::npos);
}

TEST_CASE("S3.4 hot-PC profile cache lives in app-private dir with no /data/misc/berberis and offset bounds check",
          "[hal][pcache][phase7a5][s34]") {
    const std::string sys_rc = read_repo_file("guest/android/device/qiv/qivplayer/init.qivplayer.system_ext.rc");
    REQUIRE(sys_rc.find("/data/misc/berberis") == std::string::npos);

    const std::string fc = read_repo_file(
        "guest/android/device/qiv/qivplayer/sepolicy_system_ext/private/file_contexts");
    REQUIRE(fc.find("/data/misc/berberis") == std::string::npos);

    const std::string pcache_hpp = read_repo_file("guest/android/patches/digitalis/qiv_pcache.hpp");
    REQUIRE(pcache_hpp.find("/data/misc/berberis") == std::string::npos);
    REQUIRE(pcache_hpp.find("pcache_dir_is_private") != std::string::npos);
    REQUIRE(pcache_hpp.find("pcache_prepare") != std::string::npos);
    REQUIRE(pcache_hpp.find("set_app_private_dir") != std::string::npos);
    REQUIRE(pcache_hpp.find("O_NOFOLLOW") != std::string::npos);

    const std::string patch_sh = read_repo_file("guest/android/patches/digitalis/apply_digitalis_patches.sh");
    REQUIRE(patch_sh.find("set_app_private_dir") != std::string::npos);

    const std::string readme = read_repo_file("guest/android/patches/digitalis/README.md");
    REQUIRE(readme.find("/data/misc/berberis") == std::string::npos);
    REQUIRE(readme.find("berberis_pcache") != std::string::npos);

    // Loaded offsets outside the guest library's executable span or misaligned must return Corrupt.
    const uint64_t fp = qiv::pcache::compute_library_fingerprint("/data/app/libs34.so", 8192ULL, 99ULL);
    const std::vector<qiv::pcache::PcacheEntry> oob_entries = {
        {0x1000ULL, 4u, qiv::pcache::kPcacheFlagHotGear2},
        {0x20000ULL, 4u, qiv::pcache::kPcacheFlagHotGear2},
    };
    const auto oob_blob = qiv::pcache::serialize_pcache(fp, oob_entries);
    std::vector<qiv::pcache::PcacheEntry> loaded;
    REQUIRE(qiv::pcache::validate_and_load_pcache(
                oob_blob.data(), oob_blob.size(), fp, loaded, 0x10000ULL) ==
            qiv::pcache::PcacheLoadStatus::Corrupt);
    REQUIRE(loaded.empty());

    const std::vector<qiv::pcache::PcacheEntry> unaligned_entries = {
        {0x1002ULL, 4u, qiv::pcache::kPcacheFlagHotGear2},
    };
    const auto unaligned_blob = qiv::pcache::serialize_pcache(fp, unaligned_entries);
    REQUIRE(qiv::pcache::validate_and_load_pcache(
                unaligned_blob.data(), unaligned_blob.size(), fp, loaded, 0x10000ULL) ==
            qiv::pcache::PcacheLoadStatus::Corrupt);
    REQUIRE(loaded.empty());
}

TEST_CASE("S3.5a adds real user lunch target, moves test APKs to PRODUCT_PACKAGES_DEBUG, and removes build-type/tag rewrite",
          "[hal][phase7a5][s35a]") {
    const std::string ap = read_repo_file("guest/android/device/qiv/qivplayer/AndroidProducts.mk");
    REQUIRE(ap.find("qivplayer_x86_64-bp4a-user ") != std::string::npos);

    const std::string mk = read_repo_file("guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk");
    const size_t dbg_pos = mk.find("PRODUCT_PACKAGES_DEBUG +=");
    const size_t test_apk_pos = mk.find("QivTestApk");
    const size_t vk_apk_pos = mk.find("QivVkTestApk");
    REQUIRE(dbg_pos != std::string::npos);
    REQUIRE(test_apk_pos != std::string::npos);
    REQUIRE(vk_apk_pos != std::string::npos);
    REQUIRE(test_apk_pos > dbg_pos);
    REQUIRE(vk_apk_pos > dbg_pos);

    const std::string init_patch = read_repo_file("guest/android/patches/init/apply_init_patch.sh");
    REQUIRE(init_patch.find("QIV_BOOT_PRODUCT_PROPS_PATCH_V9") != std::string::npos);
    REQUIRE(init_patch.find("ro.boot.qiv_gles_version") != std::string::npos);
    REQUIRE(init_patch.find("ro.opengles.version") != std::string::npos);
    REQUIRE(init_patch.find("ro.boot.qiv_hwui_renderer") != std::string::npos);
    REQUIRE(init_patch.find("debug.hwui.renderer") != std::string::npos);
    REQUIRE(init_patch.find("ro.boot.qiv_board_platform") != std::string::npos);
    REQUIRE(init_patch.find("ro.board.platform") != std::string::npos);
    REQUIRE(init_patch.find("ro.boot.qiv_soc_manufacturer") != std::string::npos);
    REQUIRE(init_patch.find("ro.soc.manufacturer") != std::string::npos);
    REQUIRE(init_patch.find("ro.boot.qiv_soc_model") != std::string::npos);
    REQUIRE(init_patch.find("ro.soc.model") != std::string::npos);
    REQUIRE(init_patch.find("release-keys") == std::string::npos);
    REQUIRE(init_patch.find(":userdebug/test-keys") == std::string::npos);
    REQUIRE(init_patch.find("\"ro.build.type\"") == std::string::npos);
    REQUIRE(init_patch.find("qiv_sync_adb_key") != std::string::npos);
    REQUIRE(init_patch.find("ro.vendor.qiv_gpu_") != std::string::npos);
}

TEST_CASE("S3.5b shipping signing pipeline refuses missing/in-repo keys and certificate scanner rejects AOSP test certs",
          "[hal][phase7a5][s35b]") {
    const std::string build_sh = read_repo_file("tools/build_aosp16.sh");
    REQUIRE(build_sh.find("QIV_IMAGE_FLAVOUR") != std::string::npos);
    REQUIRE(build_sh.find("QIV_RELEASE_KEYS_DIR") != std::string::npos);
    REQUIRE(build_sh.find("sign_target_files_apks") != std::string::npos);
    REQUIRE(build_sh.find("img_from_target_files") != std::string::npos);
    REQUIRE(build_sh.find("scan_image_certs.py") != std::string::npos);
    REQUIRE(build_sh.find("META/apexkeys.txt") != std::string::npos);
    REQUIRE(build_sh.find("META/apkcerts.txt") != std::string::npos);

    const std::string scanner = read_repo_file("tools/scan_image_certs.py");
    REQUIRE(scanner.find("build/make/target/product/security") != std::string::npos);
    REQUIRE(scanner.find("avbpubkey") != std::string::npos);
    REQUIRE(scanner.find("apksigner") != std::string::npos);
}

TEST_CASE("S6.2 ICD advertises mandatory VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 sampling and coalesces sparse shadow uploads outside gpu_dirty ranges",
          "[hal][vulkan][s62]") {
    using qiv::vk::ShadowRangeState;
    using qiv::vk::ShadowSpan;
    using qiv::vk::collect_shadow_dirty_spans;
    using qiv::vk::compute_format_properties;
    using qiv::vk::compute_image_format_properties;

    QivVkHostCapsPayload hc{};
    hc.api_version = VK_API_VERSION_1_2;
    hc.max_image_dimension_2d = 8192u;
    hc.max_image_array_layers = 256u;

    VkFormatFeatureFlags2 lin2 = 0ULL;
    VkFormatFeatureFlags2 opt2 = 0ULL;
    VkFormatFeatureFlags2 buf2 = 0ULL;
    compute_format_properties(hc, VK_FORMAT_E5B9G9R9_UFLOAT_PACK32, lin2, opt2, buf2);
    REQUIRE((opt2 & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT) != 0ULL);
    REQUIRE((opt2 & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0ULL);
    REQUIRE((opt2 & VK_FORMAT_FEATURE_2_BLIT_SRC_BIT) != 0ULL);
    REQUIRE((opt2 & VK_FORMAT_FEATURE_2_TRANSFER_SRC_BIT) != 0ULL);
    REQUIRE((opt2 & VK_FORMAT_FEATURE_2_TRANSFER_DST_BIT) != 0ULL);
    REQUIRE((opt2 & VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT) == 0ULL);

    VkImageFormatProperties props{};
    REQUIRE(compute_image_format_properties(
                hc,
                VK_FORMAT_E5B9G9R9_UFLOAT_PACK32,
                VK_IMAGE_TYPE_2D,
                VK_IMAGE_TILING_OPTIMAL,
                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                &props) == VK_SUCCESS);
    REQUIRE(compute_image_format_properties(
                hc,
                VK_FORMAT_E5B9G9R9_UFLOAT_PACK32,
                VK_IMAGE_TYPE_2D,
                VK_IMAGE_TILING_OPTIMAL,
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                &props) == VK_ERROR_FORMAT_NOT_SUPPORTED);

    // Sparse float32 staging write (00 00 80 3F repeated across 16 KiB) fragments into
    // 4096 2-byte spans without coalescing, and collapses into 1 contiguous span with
    // max_coalesce_gap = 4096 while still protecting active gpu_dirty ranges.
    constexpr uint64_t kBufSize = 16384ULL;
    std::vector<uint8_t> shadow(kBufSize, 0u);
    std::vector<uint8_t> mirror(kBufSize, 0u);
    std::vector<uint8_t> page_synced(4u, 1u);
    for (size_t i = 0u; i < kBufSize; i += 4u) {
        shadow[i + 2u] = 0x80u;
        shadow[i + 3u] = 0x3Fu;
    }
    const auto uncoalesced = collect_shadow_dirty_spans(
        shadow.data(), mirror.data(), kBufSize, page_synced, 0ULL, kBufSize, false);
    REQUIRE(uncoalesced.size() == 4096u);

    const auto coalesced = collect_shadow_dirty_spans(
        shadow.data(), mirror.data(), kBufSize, page_synced, 0ULL, kBufSize, false, {}, 4096ULL);
    REQUIRE(coalesced == std::vector<ShadowSpan>{{0ULL, kBufSize}});

    // Coalescing must never bridge across an active gpu_dirty range.
    std::fill(shadow.begin(), shadow.end(), 0u);
    shadow[10] = 0xAAu;
    shadow[300] = 0xBBu; // CPU write inside gpu_dirty [256, 512)
    shadow[600] = 0xCCu;
    const std::vector<ShadowRangeState> gpu_dirty_ranges = {
        {256ULL, 256ULL, true},
    };
    const auto protected_spans = collect_shadow_dirty_spans(
        shadow.data(), mirror.data(), kBufSize, page_synced, 0ULL, kBufSize, false, gpu_dirty_ranges, 4096ULL);
    REQUIRE(protected_spans == std::vector<ShadowSpan>{
        {0ULL, 64ULL},
        {300ULL, 1ULL},
        {576ULL, 64ULL},
    });
}

TEST_CASE("ELF64 AArch64 PT_LOAD validator accepts 4KB/16KB libs, rejects hostile headers, and validates 16KB qiv_pcache spans",
          "[hal][digitalis][pagesize]") {
    using namespace qiv::elf_audit;
    using qiv::pcache::PcacheEntry;
    using qiv::pcache::PcacheLoadStatus;

    static_assert(kElfMachineAarch64 == 183u);
    static_assert(kPageAlign4K == 4096ULL);
    static_assert(kPageAlign16K == 16384ULL);
    static_assert(is_power_of_two(4096ULL));
    static_assert(is_power_of_two(16384ULL));
    static_assert(!is_power_of_two(0ULL));
    static_assert(!is_power_of_two(12288ULL));

    auto wr16 = [](std::vector<uint8_t>& buf, size_t off, uint16_t v) {
        buf[off] = static_cast<uint8_t>(v & 0xFFu);
        buf[off + 1u] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
    };
    auto wr32 = [](std::vector<uint8_t>& buf, size_t off, uint32_t v) {
        for (size_t i = 0u; i < 4u; ++i) {
            buf[off + i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu);
        }
    };
    auto wr64 = [](std::vector<uint8_t>& buf, size_t off, uint64_t v) {
        for (size_t i = 0u; i < 8u; ++i) {
            buf[off + i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu);
        }
    };

    struct PhdrSpec {
        uint32_t type;
        uint32_t flags;
        uint64_t offset;
        uint64_t vaddr;
        uint64_t filesz;
        uint64_t memsz;
        uint64_t align;
    };

    auto build_elf64 = [&](std::span<const PhdrSpec> phdrs,
                           uint16_t machine = kElfMachineAarch64,
                           uint8_t ei_class = 2u,
                           uint8_t ei_data = 1u,
                           uint16_t phentsize = 56u) {
        constexpr size_t kEhdrSize = 64u;
        std::vector<uint8_t> elf(kEhdrSize + phdrs.size() * phentsize, 0u);
        elf[0] = 0x7Fu;
        elf[1] = 'E';
        elf[2] = 'L';
        elf[3] = 'F';
        elf[4] = ei_class;
        elf[5] = ei_data;
        elf[6] = 1u; // EV_CURRENT
        wr16(elf, 16u, 3u); // ET_DYN
        wr16(elf, 18u, machine);
        wr32(elf, 20u, 1u);
        wr64(elf, 32u, kEhdrSize); // e_phoff
        wr16(elf, 52u, static_cast<uint16_t>(kEhdrSize));
        wr16(elf, 54u, phentsize);
        wr16(elf, 56u, static_cast<uint16_t>(phdrs.size()));
        for (size_t i = 0u; i < phdrs.size(); ++i) {
            const size_t base = kEhdrSize + i * phentsize;
            if (phentsize >= 56u) {
                wr32(elf, base + 0u, phdrs[i].type);
                wr32(elf, base + 4u, phdrs[i].flags);
                wr64(elf, base + 8u, phdrs[i].offset);
                wr64(elf, base + 16u, phdrs[i].vaddr);
                wr64(elf, base + 24u, phdrs[i].vaddr);
                wr64(elf, base + 32u, phdrs[i].filesz);
                wr64(elf, base + 40u, phdrs[i].memsz);
                wr64(elf, base + 48u, phdrs[i].align);
            }
        }
        return elf;
    };

    // 1. Valid 4 KB-aligned AArch64 shared library.
    {
        const std::array<PhdrSpec, 2> phdrs = {{
            {1u /*PT_LOAD*/, 5u /*PF_R|PF_X*/, 0x1000ULL, 0x1000ULL, 0x2000ULL, 0x2000ULL, kPageAlign4K},
            {1u /*PT_LOAD*/, 6u /*PF_R|PF_W*/, 0x3000ULL, 0x3000ULL, 0x0400ULL, 0x1000ULL, kPageAlign4K},
        }};
        const auto elf = build_elf64(phdrs);
        const auto res = inspect_aarch64_elf_loads(elf);
        REQUIRE(res.has_value());
        REQUIRE(res->load_segment_count == 2u);
        REQUIRE(res->has_exec_load);
        REQUIRE(res->min_pt_load_align == kPageAlign4K);
        REQUIRE(res->max_pt_load_align == kPageAlign4K);
        REQUIRE(res->exec_span_bytes == 0x2000ULL);
        REQUIRE(is_compatible_with_4k_host_kernel(*res));
    }

    // 2. Valid 16 KB-aligned AArch64 shared library (Android 16 standard) + non-PT_LOAD entries ignored.
    {
        const std::array<PhdrSpec, 3> phdrs = {{
            {1u /*PT_LOAD*/, 5u /*PF_R|PF_X*/, 0x4000ULL, 0x4000ULL, 0x8000ULL, 0x8000ULL, kPageAlign16K},
            {1u /*PT_LOAD*/, 6u /*PF_R|PF_W*/, 0xC000ULL, 0xC000ULL, 0x0800ULL, 0x4000ULL, kPageAlign16K},
            {2u /*PT_DYNAMIC*/, 6u, 0xC000ULL, 0xC000ULL, 0x100ULL, 0x100ULL, 8ULL},
        }};
        const auto elf = build_elf64(phdrs);
        const auto res = inspect_aarch64_elf_loads(elf);
        REQUIRE(res.has_value());
        REQUIRE(res->load_segment_count == 2u);
        REQUIRE(res->has_exec_load);
        REQUIRE(res->min_pt_load_align == kPageAlign16K);
        REQUIRE(res->max_pt_load_align == kPageAlign16K);
        REQUIRE(res->exec_span_bytes == 0x8000ULL);
        REQUIRE(is_compatible_with_4k_host_kernel(*res));
    }

    // 3. Review Focus #1: Hostile / malformed ELF64 inputs must fail closed (std::nullopt).
    {
        const std::array<PhdrSpec, 1> good_phdr = {{
            {1u, 5u, 0x1000ULL, 0x1000ULL, 0x1000ULL, 0x1000ULL, kPageAlign4K},
        }};
        const auto base_elf = build_elf64(good_phdr);

        // Truncated < 64 B
        REQUIRE_FALSE(inspect_aarch64_elf_loads(std::span<const uint8_t>(base_elf.data(), 63u)).has_value());
        // Bad ELF magic
        auto bad_magic = base_elf;
        bad_magic[0] = 0x00u;
        REQUIRE_FALSE(inspect_aarch64_elf_loads(bad_magic).has_value());
        // 32-bit ELF (EI_CLASS = 1)
        REQUIRE_FALSE(inspect_aarch64_elf_loads(build_elf64(good_phdr, kElfMachineAarch64, 1u, 1u)).has_value());
        // Big-endian ELF (EI_DATA = 2)
        REQUIRE_FALSE(inspect_aarch64_elf_loads(build_elf64(good_phdr, kElfMachineAarch64, 2u, 2u)).has_value());
        // Wrong architecture (x86_64 = 62)
        REQUIRE_FALSE(inspect_aarch64_elf_loads(build_elf64(good_phdr, 62u)).has_value());
        // e_phoff past EOF
        auto bad_phoff = base_elf;
        wr64(bad_phoff, 32u, 0xFFFF'FFFF'FFFF'FFC0ULL);
        REQUIRE_FALSE(inspect_aarch64_elf_loads(bad_phoff).has_value());
        // e_phnum overflow / past EOF
        auto bad_phnum = base_elf;
        wr16(bad_phnum, 56u, 65535u);
        REQUIRE_FALSE(inspect_aarch64_elf_loads(bad_phnum).has_value());
        // e_phentsize < 56
        REQUIRE_FALSE(inspect_aarch64_elf_loads(build_elf64(good_phdr, kElfMachineAarch64, 2u, 1u, 40u)).has_value());
        // p_align == 0
        const std::array<PhdrSpec, 1> align0 = {{{1u, 5u, 0x1000ULL, 0x1000ULL, 0x1000ULL, 0x1000ULL, 0ULL}}};
        REQUIRE_FALSE(inspect_aarch64_elf_loads(build_elf64(align0)).has_value());
        // p_align non-power-of-two (12288)
        const std::array<PhdrSpec, 1> align_bad = {{{1u, 5u, 0x1000ULL, 0x1000ULL, 0x1000ULL, 0x1000ULL, 12288ULL}}};
        REQUIRE_FALSE(inspect_aarch64_elf_loads(build_elf64(align_bad)).has_value());
        // p_memsz < p_filesz
        const std::array<PhdrSpec, 1> bad_memsz = {{{1u, 5u, 0x1000ULL, 0x1000ULL, 0x2000ULL, 0x1000ULL, kPageAlign4K}}};
        REQUIRE_FALSE(inspect_aarch64_elf_loads(build_elf64(bad_memsz)).has_value());
        // p_vaddr + p_memsz uint64 wrap
        const std::array<PhdrSpec, 1> wrap_va = {{
            {1u, 5u, 0x1000ULL, std::numeric_limits<uint64_t>::max() - 0xFFULL, 0x100ULL, 0x1000ULL, kPageAlign4K},
        }};
        REQUIRE_FALSE(inspect_aarch64_elf_loads(build_elf64(wrap_va)).has_value());
        // Sub-4KB alignment (e.g. 2048) is valid power-of-two ELF but incompatible with 4KB host kernel
        const std::array<PhdrSpec, 1> align_2k = {{{1u, 5u, 0x800ULL, 0x800ULL, 0x800ULL, 0x800ULL, 2048ULL}}};
        const auto res_2k = inspect_aarch64_elf_loads(build_elf64(align_2k));
        REQUIRE(res_2k.has_value());
        REQUIRE_FALSE(is_compatible_with_4k_host_kernel(*res_2k));
    }

    // 4. Review Focus #2: 16 KB-aligned executable segment offsets validate cleanly in qiv_pcache.hpp.
    {
        const uint64_t fp16 = qiv::pcache::compute_library_fingerprint("/data/app/libqiv_ps_16k.so", 65536ULL, 9999ULL);
        constexpr uint64_t kExecSpan16K = 0x8000ULL;
        const std::vector<PcacheEntry> valid_16k = {
            {0x4000ULL, 24u, qiv::pcache::kPcacheFlagHotGear2},
            {0x4104ULL, 40u, qiv::pcache::kPcacheFlagHotGear2},
            {0x7FFCULL, 8u, qiv::pcache::kPcacheFlagHotGear2},
        };
        const auto blob = qiv::pcache::serialize_pcache(fp16, valid_16k);
        std::vector<PcacheEntry> loaded;
        REQUIRE(qiv::pcache::validate_and_load_pcache(blob.data(), blob.size(), fp16, loaded, kExecSpan16K) ==
                PcacheLoadStatus::Hit);
        REQUIRE(loaded.size() == 3u);

        // Out-of-span (0x8000 == exec_span_bytes) and unaligned (0x4002) reject as Corrupt.
        const auto oob_blob = qiv::pcache::serialize_pcache(
            fp16, std::vector<PcacheEntry>{{0x8000ULL, 8u, qiv::pcache::kPcacheFlagHotGear2}});
        REQUIRE(qiv::pcache::validate_and_load_pcache(oob_blob.data(), oob_blob.size(), fp16, loaded, kExecSpan16K) ==
                PcacheLoadStatus::Corrupt);
        const auto unaligned_blob = qiv::pcache::serialize_pcache(
            fp16, std::vector<PcacheEntry>{{0x4002ULL, 8u, qiv::pcache::kPcacheFlagHotGear2}});
        REQUIRE(qiv::pcache::validate_and_load_pcache(
                    unaligned_blob.data(), unaligned_blob.size(), fp16, loaded, kExecSpan16K) ==
                PcacheLoadStatus::Corrupt);
    }
}

TEST_CASE("QivPageSizeArm64Apk builds 4KB and 16KB arm64-v8a libs, verifies readelf alignment, and stays debug-only",
          "[hal][digitalis][pagesize]") {
    const std::string bp = read_repo_file("guest/tests/qiv_pagesize_arm64_apk/Android.bp");
    REQUIRE(bp.find("name: \"libqiv_ps_4k\"") != std::string::npos);
    REQUIRE(bp.find("-Wl,-z,max-page-size=4096") != std::string::npos);
    REQUIRE(bp.find("name: \"libqiv_ps_16k\"") != std::string::npos);
    REQUIRE(bp.find("-Wl,-z,max-page-size=16384") != std::string::npos);
    REQUIRE(bp.find("name: \"libqiv_ps_runner\"") != std::string::npos);
    REQUIRE(bp.find("name: \"QivPageSizeArm64Apk\"") != std::string::npos);
    // All three shared libs must declare native_bridge_supported: true for arm64-v8a output.
    size_t nb_count = 0u;
    size_t pos = 0u;
    while ((pos = bp.find("native_bridge_supported: true", pos)) != std::string::npos) {
        ++nb_count;
        pos += 29u;
    }
    REQUIRE(nb_count >= 3u);

    const std::string manifest = read_repo_file("guest/tests/qiv_pagesize_arm64_apk/AndroidManifest.xml");
    REQUIRE(manifest.find("package=\"com.qivplayer.pagesize.arm64\"") != std::string::npos);
    REQUIRE(manifest.find("android:debuggable=\"true\"") != std::string::npos);
    REQUIRE(manifest.find("android:value=\"qiv_ps_runner\"") != std::string::npos);

    // Review Focus #3: every JNI source enforces compile-time AArch64-only guard.
    for (const char* rel : {
             "guest/tests/qiv_pagesize_arm64_apk/jni/lib_4k.cpp",
             "guest/tests/qiv_pagesize_arm64_apk/jni/lib_16k.cpp",
             "guest/tests/qiv_pagesize_arm64_apk/jni/runner.cpp",
         }) {
        const std::string src = read_repo_file(rel);
        REQUIRE(src.find("#if !defined(__aarch64__)") != std::string::npos);
        REQUIRE(src.find("#error") != std::string::npos);
    }
    const std::string runner = read_repo_file("guest/tests/qiv_pagesize_arm64_apk/jni/runner.cpp");
    REQUIRE(runner.find("sysconf(_SC_PAGESIZE)") != std::string::npos);
    REQUIRE(runner.find("dl_iterate_phdr") != std::string::npos);
    REQUIRE(runner.find("QIV_PAGESIZE_OK") != std::string::npos);

    // Review Focus #5 & Final Review Important #4:
    // QivPageSizeArm64Apk (like QivArm64GameApk and QivVk3DTestApk) is a staged-only debug test APK
    // repackaged strictly with arm64-v8a .so libs into <STAGE_DIR>/qiv_pagesize_arm64.apk — NEVER
    // preinstalled in PRODUCT_PACKAGES or PRODUCT_PACKAGES_DEBUG (which would leave a .so-less
    // crashing stub under /system/app/QivPageSizeArm64Apk).
    const std::string mk = read_repo_file("guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk");
    REQUIRE(mk.find("QivPageSizeArm64Apk") == std::string::npos);

    // Review Focus #3 & #5 & Final Review Important #3:
    // build_aosp16.sh verifies readelf -l 0x1000 / 0x4000, bans x86_64, cleans stale
    // QivPageSizeArm64Apk and libqiv_ps_*.so before build, and guards both shipping and *-user builds.
    const std::string build_sh = read_repo_file("tools/build_aosp16.sh");
    REQUIRE(build_sh.find("QivPageSizeArm64Apk") != std::string::npos);
    REQUIRE(build_sh.find("repackage_arm64_multi_so_apk") != std::string::npos);
    REQUIRE(build_sh.find("readelf -l") != std::string::npos);
    REQUIRE(build_sh.find("0x1000") != std::string::npos);
    REQUIRE(build_sh.find("0x4000") != std::string::npos);
    REQUIRE(build_sh.find("lib/x86_64/") != std::string::npos);
    REQUIRE(build_sh.find("system/app/QivPageSizeArm64Apk") != std::string::npos);
    REQUIRE(build_sh.find("system/lib64/libqiv_ps_*.so") != std::string::npos);
    REQUIRE(build_sh.find("system/lib64/arm64/libqiv_ps_*.so") != std::string::npos);
    // Verify stale system/app/QivPageSizeArm64Apk cleanup runs unconditionally (not gated behind *-user).
    const size_t stale_app_pos = build_sh.find("system/app/QivVk3DTestApk");
    const size_t user_stale_pos = build_sh.find("if [[ \"${LUNCH_TARGET}\" == *-user ]]; then", stale_app_pos);
    REQUIRE(stale_app_pos != std::string::npos);
    REQUIRE(user_stale_pos != std::string::npos);
    const std::string unconditional_cleanup = build_sh.substr(stale_app_pos, user_stale_pos - stale_app_pos);
    REQUIRE(unconditional_cleanup.find("system/app/QivPageSizeArm64Apk") != std::string::npos);
    // Verify both shipping and *-user guards check for leaked libqiv_ps_*.so libraries.
    const size_t ship_guard = build_sh.find("debug test APK or libqiv_ps_*.so unexpectedly present in shipping build");
    const size_t user_guard = build_sh.find("debug test APK or libqiv_ps_*.so unexpectedly present in user build");
    REQUIRE(ship_guard != std::string::npos);
    REQUIRE(user_guard != std::string::npos);
    REQUIRE(build_sh.find("libqiv_ps_*.so", ship_guard - 600u) < ship_guard);
    REQUIRE(build_sh.find("libqiv_ps_*.so", user_guard - 600u) < user_guard);
    REQUIRE(build_sh.find("debug test artifact leaked into shipping target_files") != std::string::npos);
    // Regression: repackage_arm64_multi_so_apk signs with platform.pk8 matching Android.bp certificate: "platform".
    const size_t multi_fn = build_sh.find("repackage_arm64_multi_so_apk()");
    REQUIRE(multi_fn != std::string::npos);
    const size_t multi_end = build_sh.find("\n}\n", multi_fn);
    REQUIRE(multi_end != std::string::npos);
    const std::string multi_body = build_sh.substr(multi_fn, multi_end - multi_fn);
    REQUIRE(multi_body.find("security/platform.pk8") != std::string::npos);
    REQUIRE(multi_body.find("security/platform.x509.pem") != std::string::npos);

    // Final Review Important #2: live [phase7b][hw][pagesize] gate pins all 3 pcache files,
    // per-library QIV_PCACHE_HIT for both 4 KB and 16 KB .so libs, and active WebView package.
    const std::string hw_src = read_repo_file("host/tests/test_phase7b_hw.cpp");
    REQUIRE(hw_src.find("pcache_count >= 3u") != std::string::npos);
    REQUIRE(hw_src.find("has_pcache_hit_for_lib(warm_log, \"libqiv_ps_4k.so\")") != std::string::npos);
    REQUIRE(hw_src.find("has_pcache_hit_for_lib(warm_log, \"libqiv_ps_16k.so\")") != std::string::npos);
    REQUIRE(hw_src.find("has_active_webview_package(wv_dump.output, \"com.android.webview\")") != std::string::npos);
}

TEST_CASE("WebView overlay config preserves GMS-free com.android.webview fallback and pins Play WebView signatures",
          "[hal][webview]") {
    const std::string mk = read_repo_file("guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk");
    REQUIRE(mk.find("PRODUCT_PACKAGE_OVERLAYS += device/qiv/qivplayer/overlay") != std::string::npos);

    const std::string xml = read_repo_file(
        "guest/android/device/qiv/qivplayer/overlay/frameworks/base/core/res/res/xml/config_webview_packages.xml");
    REQUIRE(xml.find("<webviewproviders>") != std::string::npos);
    REQUIRE(xml.find("</webviewproviders>") != std::string::npos);
    REQUIRE(xml.find("TODO") == std::string::npos);
    REQUIRE(xml.find("TBD") == std::string::npos);

    // Review Focus #4 (Android 16 WebViewUpdateServiceImpl2):
    // Strip XML comments before inspecting providers so a header comment mentioning
    // availableByDefault="true" can never mask a misordered <webviewprovider> entry.
    REQUIRE(qiv::phase7b::first_default_webview_provider(xml) == "com.android.webview");

    // Negative control: comment mentions availableByDefault="true", while com.google.android.webview
    // is wrongly declared availableByDefault="true" ahead of com.android.webview.
    const std::string bad_xml =
        "<!-- availableByDefault=\"true\" isFallback=\"true\" -->\n"
        "<webviewproviders>\n"
        "  <webviewprovider packageName=\"com.google.android.webview\" availableByDefault=\"true\"/>\n"
        "  <webviewprovider packageName=\"com.android.webview\" availableByDefault=\"true\" isFallback=\"true\"/>\n"
        "</webviewproviders>\n";
    REQUIRE(qiv::phase7b::first_default_webview_provider(bad_xml) == "com.google.android.webview");
    REQUIRE(qiv::phase7b::first_default_webview_provider(bad_xml) != "com.android.webview");

    const size_t body_pos = xml.find("<webviewproviders>");
    const size_t first_avail = xml.find("availableByDefault=\"true\"", body_pos);
    const size_t aosp_pos = xml.find("packageName=\"com.android.webview\"", body_pos);
    const size_t google_wv_pos = xml.find("packageName=\"com.google.android.webview\"", body_pos);
    const size_t chrome_pos = xml.find("packageName=\"com.android.chrome\"", body_pos);
    REQUIRE(first_avail != std::string::npos);
    REQUIRE(aosp_pos != std::string::npos);
    REQUIRE(google_wv_pos != std::string::npos);
    REQUIRE(chrome_pos != std::string::npos);

    // com.android.webview block appears first and owns the first availableByDefault="true" inside <webviewproviders>.
    REQUIRE(aosp_pos < google_wv_pos);
    REQUIRE(aosp_pos < chrome_pos);
    const size_t aosp_end = xml.find("</webviewprovider>", aosp_pos);
    REQUIRE(aosp_end != std::string::npos);
    REQUIRE(first_avail > aosp_pos);
    REQUIRE(first_avail < aosp_end);
    const std::string aosp_block = xml.substr(aosp_pos, aosp_end - aosp_pos);
    REQUIRE(aosp_block.find("availableByDefault=\"true\"") != std::string::npos);
    REQUIRE(aosp_block.find("isFallback=\"true\"") != std::string::npos);

    // com.google.android.webview and com.android.chrome are opt-in (availableByDefault="false")
    // and pinned to non-empty official X.509 DER base64 <signature> elements.
    auto check_signed_optin = [&](size_t pkg_pos, std::string_view expected_prefix) {
        const size_t end = xml.find("</webviewprovider>", pkg_pos);
        REQUIRE(end != std::string::npos);
        const std::string blk = xml.substr(pkg_pos, end - pkg_pos);
        REQUIRE(blk.find("availableByDefault=\"false\"") != std::string::npos);
        const size_t s0 = blk.find("<signature>");
        const size_t s1 = blk.find("</signature>");
        REQUIRE(s0 != std::string::npos);
        REQUIRE(s1 != std::string::npos);
        REQUIRE(s1 > s0 + 11u);
        const std::string sig = blk.substr(s0 + 11u, s1 - (s0 + 11u));
        REQUIRE(sig.size() >= 800u);
        REQUIRE(sig.starts_with(expected_prefix));
    };
    check_signed_optin(google_wv_pos, "MIIDuzCCAqOgAwIBAgIJANi6DgBQG4ZT");
    check_signed_optin(chrome_pos, "MIIEQzCCAyugAwIBAgIJAMLgh0ZkSjCN");
}

TEST_CASE("Phase 7B.1 live gate parsers pin per-library pcache hits and active WebView package",
          "[hal][digitalis][pagesize][webview]") {
    const std::string warm_log_both =
        "12-28 18:00:01.000  1234  1234 I berberis: QIV_PCACHE_HIT path=/data/app/base.apk!/lib/arm64-v8a/libqiv_ps_4k.so entries=12 base=0x1000 size=0x3000 cache=/data/user/0/pkg/berberis_pcache/a.pcache\n"
        "12-28 18:00:01.001  1234  1234 I berberis: QIV_PCACHE_HIT path=/data/app/base.apk!/lib/arm64-v8a/libqiv_ps_16k.so entries=9 base=0x4000 size=0xc000 cache=/data/user/0/pkg/berberis_pcache/b.pcache\n";
    REQUIRE(qiv::phase7b::has_pcache_hit_for_lib(warm_log_both, "libqiv_ps_4k.so"));
    REQUIRE(qiv::phase7b::has_pcache_hit_for_lib(warm_log_both, "libqiv_ps_16k.so"));

    // Reject if libqiv_ps_16k.so is missing or has entries=0, or only matches a different library.
    const std::string warm_log_4k_only =
        "12-28 18:00:01.000  1234  1234 I berberis: QIV_PCACHE_HIT path=/data/app/base.apk!/lib/arm64-v8a/libqiv_ps_4k.so entries=12 base=0x1000\n"
        "12-28 18:00:01.001  1234  1234 I berberis: QIV_PCACHE_HIT path=/data/app/base.apk!/lib/arm64-v8a/libqiv_ps_16k.so entries=0 base=0x4000\n"
        "12-28 18:00:01.002  1234  1234 I berberis: QIV_PCACHE_POPULATED path=/data/app/base.apk!/lib/arm64-v8a/libqiv_ps_16k.so entries=5 base=0x4000\n";
    REQUIRE(qiv::phase7b::has_pcache_hit_for_lib(warm_log_4k_only, "libqiv_ps_4k.so"));
    REQUIRE_FALSE(qiv::phase7b::has_pcache_hit_for_lib(warm_log_4k_only, "libqiv_ps_16k.so"));
    // Substring boundary check: libqiv_ps_4k.so must not match libqiv_ps_4k_extra.so.
    const std::string warm_log_sub =
        "I berberis: QIV_PCACHE_HIT path=/lib/libqiv_ps_4k_extra.so entries=5 base=0x1000\n";
    REQUIRE_FALSE(qiv::phase7b::has_pcache_hit_for_lib(warm_log_sub, "libqiv_ps_4k.so"));

    // Active WebView package parser must require the Current WebView package header line itself.
    const std::string dumpsys_ok =
        "Current WebView Update Service state\n"
        "  Current WebView package (name, version): (com.android.webview, 134.0.6998.135)\n"
        "  WebView packages:\n"
        "    com.google.android.webview is NOT installed.\n";
    REQUIRE(qiv::phase7b::has_active_webview_package(dumpsys_ok, "com.android.webview"));
    REQUIRE_FALSE(qiv::phase7b::has_active_webview_package(dumpsys_ok, "com.google.android.webview"));

    const std::string dumpsys_wrong_active =
        "Current WebView Update Service state\n"
        "  Current WebView package (name, version): (com.google.android.webview, 134.0.0.0)\n"
        "  WebView packages:\n"
        "    com.android.webview is NOT installed.\n";
    REQUIRE_FALSE(qiv::phase7b::has_active_webview_package(dumpsys_wrong_active, "com.android.webview"));
}

TEST_CASE("Phase 7B.2 GNSS HAL: AIDL V7 service, VINTF, DAC 0660 gps, SELinux neverallow, feature evidence, and golden lists",
          "[hal][gnss]") {
    // 1. AIDL V7 HAL source, Android.bp, init rc, and VINTF manifest.
    const std::string bp = read_repo_file("guest/android/hardware/qiv/gnss/Android.bp");
    REQUIRE(bp.find("android.hardware.gnss-service.qiv") != std::string::npos);
    REQUIRE(bp.find("android.hardware.gnss-V7-ndk") != std::string::npos);
    REQUIRE(bp.find("qiv-gnss.rc") != std::string::npos);

    const std::string rc = read_repo_file("guest/android/hardware/qiv/gnss/qiv-gnss.rc");
    REQUIRE(rc.find("/vendor/bin/hw/android.hardware.gnss-service.qiv") != std::string::npos);
    REQUIRE(rc.find("user gps") != std::string::npos);
    REQUIRE(rc.find("group gps") != std::string::npos);

    const std::string hal_cpp = read_repo_file("guest/android/hardware/qiv/gnss/QivGnss.cpp");
    REQUIRE(hal_cpp.find("/dev/qiv_gnss") != std::string::npos);
    REQUIRE(hal_cpp.find("QIV_GNSS_IOC_START") != std::string::npos);
    REQUIRE(hal_cpp.find("QIV_GNSS_IOC_STOP") != std::string::npos);
    REQUIRE(hal_cpp.find("QIV_GNSS_IOC_WAIT_FIX") != std::string::npos);
    REQUIRE(hal_cpp.find("CLOCK_BOOTTIME") != std::string::npos);

    const std::string vintf = read_repo_file("guest/android/device/qiv/qivplayer/manifest_qiv.xml");
    REQUIRE(vintf.find("<name>android.hardware.gnss</name>") != std::string::npos);
    REQUIRE(vintf.find("<fqname>IGnss/default</fqname>") != std::string::npos);

    // 2. Review Focus #4: DAC 0660 gps gps + SELinux qiv_gnss_device + neverallow appdomain.
    const std::string uev = read_repo_file("guest/android/device/qiv/qivplayer/ueventd.qivplayer.rc");
    REQUIRE(uev.find("/dev/qiv_gnss") != std::string::npos);
    REQUIRE(uev.find("0660") != std::string::npos);
    REQUIRE(uev.find("gps") != std::string::npos);

    const std::string dev_te = read_repo_file("guest/android/device/qiv/qivplayer/sepolicy/device.te");
    REQUIRE(dev_te.find("type qiv_gnss_device, dev_type;") != std::string::npos);

    const std::string fc = read_repo_file("guest/android/device/qiv/qivplayer/sepolicy/file_contexts");
    REQUIRE(fc.find("/dev/qiv_gnss") != std::string::npos);
    REQUIRE(fc.find("qiv_gnss_device") != std::string::npos);
    REQUIRE(fc.find("android\\.hardware\\.gnss-service\\.qiv") != std::string::npos);
    REQUIRE(fc.find("hal_gnss_default_exec") != std::string::npos);

    const std::string hal_te = read_repo_file("guest/android/device/qiv/qivplayer/sepolicy/qiv_hal.te");
    REQUIRE(hal_te.find("allow hal_gnss_default qiv_gnss_device:chr_file") != std::string::npos);
    REQUIRE(hal_te.find("neverallow appdomain qiv_gnss_device:chr_file") != std::string::npos);

    // 3. Review Focus #5: honest location.gps.xml + feature_evidence.tsv + golden lists + debug probe APK isolation.
    const std::string mk = read_repo_file("guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk");
    REQUIRE(mk.find("android.hardware.gnss-service.qiv") != std::string::npos);
    REQUIRE(mk.find("android.hardware.location.gps.xml") != std::string::npos);
    REQUIRE(mk.find("QivGnssTestApk") == std::string::npos);

    const std::string ev = read_repo_file("guest/android/device/qiv/qivplayer/feature_evidence.tsv");
    REQUIRE(ev.find("android.hardware.location.gps.xml\t") != std::string::npos);

    for (const char* golden_rel : {
             "guest/tests/golden/features_angle.txt",
             "guest/tests/golden/features_vk11.txt",
             "guest/tests/golden/features_vk12.txt",
         }) {
        const std::string g = read_repo_file(golden_rel);
        REQUIRE(g.find("feature:android.hardware.location.gps") != std::string::npos);
    }

    const std::string probe_java = read_repo_file(
        "guest/tests/qiv_gnss_test_apk/src/com/qivplayer/gnss/test/GnssTestActivity.java");
    REQUIRE(probe_java.find("LocationManager.GPS_PROVIDER") != std::string::npos);
    REQUIRE(probe_java.find("/dev/qiv_gnss") != std::string::npos);
    REQUIRE(probe_java.find("QIV_GNSS_FIX") != std::string::npos);

    const std::string build_sh = read_repo_file("tools/build_aosp16.sh");
    REQUIRE(build_sh.find("QivGnssTestApk") != std::string::npos);
    REQUIRE(build_sh.find("qiv_gnss_test.apk") != std::string::npos);
    REQUIRE(build_sh.find("system/app/QivGnssTestApk") != std::string::npos);
}

TEST_CASE("Phase 7B.4 ThermalModel & ADPF PowerSessionTracker enforce nominal cool telemetry, headroom and bounded sessions",
          "[hal][thermal_power]") {
    using qiv::hal::PowerSessionTracker;
    using qiv::hal::ThermalModel;
    using qiv::hal::ThermalSensorType;

    // 1. All 5 nominal cool sensors at NONE (0) throttling.
    const auto temps = ThermalModel::temperatures();
    REQUIRE(temps.size() == 5u);
    float skin_c = 0.0f;
    for (const auto& t : temps) {
        REQUIRE(t.throttling_status == 0);
        REQUIRE(t.value_c >= 25.0f);
        REQUIRE(t.value_c <= 40.0f);
        if (t.type == static_cast<int32_t>(ThermalSensorType::Skin)) {
            skin_c = t.value_c;
        }
    }
    REQUIRE(skin_c == 32.0f);

    // Filtered query returns exact sensor only.
    const auto only_skin = ThermalModel::temperatures(static_cast<int32_t>(ThermalSensorType::Skin));
    REQUIRE(only_skin.size() == 1u);
    REQUIRE(only_skin[0].value_c == 32.0f);
    REQUIRE(ThermalModel::temperatures(999).empty());

    // 2. Thresholds: monotonic hot_c (LIGHT=43..SHUTDOWN=65) with SKIN strictly below LIGHT.
    const auto thresholds = ThermalModel::thresholds();
    REQUIRE(thresholds.size() == 5u);
    const auto skin_thresh = ThermalModel::thresholds(static_cast<int32_t>(ThermalSensorType::Skin));
    REQUIRE(skin_thresh.size() == 1u);
    REQUIRE(skin_thresh[0].hot_c[1] == 43.0f);
    REQUIRE(skin_thresh[0].hot_c[2] == 47.0f);
    REQUIRE(skin_thresh[0].hot_c[3] == 51.0f);
    REQUIRE(skin_thresh[0].hot_c[4] == 55.0f);
    REQUIRE(skin_thresh[0].hot_c[5] == 60.0f);
    REQUIRE(skin_thresh[0].hot_c[6] == 65.0f);
    for (size_t i = 2u; i < 7u; ++i) {
        REQUIRE(skin_thresh[0].hot_c[i] > skin_thresh[0].hot_c[i - 1u]);
    }
    REQUIRE(skin_c < skin_thresh[0].hot_c[1]);

    // Review Focus #2: forecast_skin_temperature_c never returns NaN/Inf across extreme/negative horizons.
    for (int32_t horizon : {-100, -1, 0, 10, 60, 999999}) {
        const float f = ThermalModel::forecast_skin_temperature_c(horizon);
        REQUIRE(std::isfinite(f));
        REQUIRE(f == 32.0f);
    }

    // 3. Review Focus #2: ADPF PowerSessionTracker bounds & cleanup.
    PowerSessionTracker tracker;
    REQUIRE(tracker.active_session_count() == 0u);

    // Reject empty tids, >64 tids, tid <= 0 (Minor #6), invalid durationNanos.
    const std::vector<int32_t> empty_tids{};
    const std::vector<int32_t> valid_tids{101, 102};
    const std::vector<int32_t> zero_tid{101, 0};
    const std::vector<int32_t> neg_tid{-5};
    std::vector<int32_t> huge_tids(PowerSessionTracker::kMaxTidsPerSession + 1u, 1);
    REQUIRE_FALSE(tracker.create_session(100, 10001, empty_tids, 8'333'333).has_value());
    REQUIRE_FALSE(tracker.create_session(100, 10001, zero_tid, 8'333'333).has_value());
    REQUIRE_FALSE(tracker.create_session(100, 10001, neg_tid, 8'333'333).has_value());
    REQUIRE_FALSE(tracker.create_session(100, 10001, huge_tids, 8'333'333).has_value());
    REQUIRE_FALSE(tracker.create_session(100, 10001, valid_tids, 0).has_value());
    REQUIRE_FALSE(tracker.create_session(100, 10001, valid_tids, -5).has_value());
    REQUIRE_FALSE(tracker.create_session(100, 10001, valid_tids, 1'000'000'001LL).has_value());

    // Deferred Minor #6: Per-UID sub-quota prevents a single UID from starving all 128 global slots.
    REQUIRE(PowerSessionTracker::kMaxHintSessionsPerUid == 32u);
    std::vector<uint64_t> uid_cap_ids;
    for (size_t i = 0u; i < PowerSessionTracker::kMaxHintSessionsPerUid; ++i) {
        auto id = tracker.create_session(300 + static_cast<int32_t>(i), 10001, valid_tids, 8'333'333);
        REQUIRE(id.has_value());
        uid_cap_ids.push_back(*id);
    }
    REQUIRE_FALSE(tracker.create_session(400, 10001, valid_tids, 8'333'333).has_value()); // UID 10001 capped
    // Another UID can still create sessions cleanly.
    auto other_uid = tracker.create_session(401, 10002, valid_tids, 8'333'333);
    REQUIRE(other_uid.has_value());
    REQUIRE_FALSE(tracker.update_threads(*other_uid, zero_tid));
    REQUIRE_FALSE(tracker.update_threads(*other_uid, neg_tid));
    REQUIRE(tracker.close_session(*other_uid));
    for (uint64_t id : uid_cap_ids) {
        REQUIRE(tracker.close_session(id));
    }
    REQUIRE(tracker.active_session_count() == 0u);

    // Fill up to kMaxHintSessions (128) across 4 UIDs, reject 129th cleanly, then close all back to 0.
    std::vector<uint64_t> ids;
    ids.reserve(PowerSessionTracker::kMaxHintSessions);
    for (size_t i = 0u; i < PowerSessionTracker::kMaxHintSessions; ++i) {
        const int32_t uid = 10001 + static_cast<int32_t>(i / PowerSessionTracker::kMaxHintSessionsPerUid);
        auto id = tracker.create_session(200 + static_cast<int32_t>(i), uid, valid_tids, 8'333'333);
        REQUIRE(id.has_value());
        ids.push_back(*id);
    }
    REQUIRE(tracker.active_session_count() == PowerSessionTracker::kMaxHintSessions);
    REQUIRE_FALSE(tracker.create_session(999, 10099, valid_tids, 8'333'333).has_value());

    // Update target and reject invalid target.
    REQUIRE(tracker.update_target(ids[0], 16'666'666));
    REQUIRE_FALSE(tracker.update_target(ids[0], 0));
    REQUIRE_FALSE(tracker.update_target(999999ULL, 8'333'333));

    for (uint64_t id : ids) {
        REQUIRE(tracker.close_session(id));
    }
    REQUIRE_FALSE(tracker.close_session(ids[0])); // double-close returns false
    REQUIRE(tracker.active_session_count() == 0u);

    // Modes tracking (GAME=14, INTERACTIVE=7, LAUNCH=5).
    REQUIRE(tracker.set_mode(14u, true));
    REQUIRE(tracker.is_mode_active(14u));
    REQUIRE(tracker.set_mode(14u, false));
    REQUIRE_FALSE(tracker.is_mode_active(14u));
    REQUIRE_FALSE(tracker.set_mode(128u, true)); // out-of-range mode fails closed

    // 4. Static repo checks: product makefile & SELinux file_contexts replace example power HAL.
    const std::string mk = read_repo_file("guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk");
    REQUIRE(mk.find("android.hardware.thermal-service.qiv") != std::string::npos);
    REQUIRE(mk.find("android.hardware.power-service.qiv") != std::string::npos);
    REQUIRE(mk.find("android.hardware.power-service.example") == std::string::npos);

    const std::string fc = read_repo_file("guest/android/device/qiv/qivplayer/sepolicy/file_contexts");
    REQUIRE(fc.find("android\\.hardware\\.thermal-service\\.qiv") != std::string::npos);
    REQUIRE(fc.find("hal_thermal_default_exec") != std::string::npos);
    REQUIRE(fc.find("android\\.hardware\\.power-service\\.qiv") != std::string::npos);
    REQUIRE(fc.find("hal_power_default_exec") != std::string::npos);

    // 5. Review Fix #3: BoundedCallbackRegistry supports binder-death pruning without leaking slots.
    qiv::hal::BoundedCallbackRegistry<int, 64u> cb_reg;
    using RegRes = qiv::hal::BoundedCallbackRegistry<int, 64u>::RegisterResult;
    for (uint64_t tok = 1ULL; tok <= 64ULL; ++tok) {
        REQUIRE(cb_reg.register_entry(tok, static_cast<int>(tok)) == RegRes::Ok);
    }
    REQUIRE(cb_reg.size() == 64u);
    REQUIRE(cb_reg.register_entry(1ULL, 1) == RegRes::Duplicate);
    REQUIRE(cb_reg.register_entry(65ULL, 65) == RegRes::Full);

    // Simulate crashed clients via prune_dead_token: slots must be reclaimed cleanly.
    REQUIRE(cb_reg.prune_dead_token(10ULL));
    REQUIRE_FALSE(cb_reg.prune_dead_token(10ULL)); // idempotent
    REQUIRE(cb_reg.size() == 63u);
    REQUIRE(cb_reg.register_entry(65ULL, 65) == RegRes::Ok);
    REQUIRE(cb_reg.size() == 64u);
    REQUIRE(cb_reg.unregister_token(65ULL));
    REQUIRE(cb_reg.size() == 63u);

    // Static check: QivThermal.cpp must link binder death with onUnlinked cleanup and prune dead tokens.
    const std::string thermal_cpp = read_repo_file("guest/android/hardware/qiv/thermal/QivThermal.cpp");
    REQUIRE(thermal_cpp.find("AIBinder_DeathRecipient_setOnUnlinked") != std::string::npos);
    REQUIRE(thermal_cpp.find("AIBinder_linkToDeath") != std::string::npos);
    REQUIRE(thermal_cpp.find("AIBinder_unlinkToDeath") != std::string::npos);
    REQUIRE(thermal_cpp.find("prune_dead_token") != std::string::npos);
}

TEST_CASE("QivC2Store catalog filtering and QivAllocator GPU-only YUV shadow-memfd policy", "[hal][codec2]") {
    using namespace qiv::codec2;

    // 1. Capability mask 0 -> zero hardware components registered (clean mediaswcodec fallback).
    const auto none = qiv_c2_list_enabled_codecs(0u);
    REQUIRE(none.empty());
    REQUIRE(qiv_c2_find_codec_by_name("c2.qiv.avc.decoder", 0u) == nullptr);

    // 2. Partial host mask (e.g. missing AV1/HEVC extensions) -> exact matching subset only.
    const uint32_t partial_mask = QIV_VIDEO_CODEC_AVC_DEC | QIV_VIDEO_CODEC_VP9_DEC;
    const auto partial = qiv_c2_list_enabled_codecs(partial_mask);
    REQUIRE(partial.size() == 2u);
    REQUIRE(std::string_view(partial[0].name) == "c2.qiv.avc.decoder");
    REQUIRE(std::string_view(partial[1].name) == "c2.qiv.vp9.decoder");
    REQUIRE(partial[0].rank == 0x80u);
    REQUIRE(partial[1].rank == 0x80u);
    REQUIRE_FALSE(partial[0].is_encoder);
    REQUIRE_FALSE(partial[1].is_encoder);
    REQUIRE(qiv_c2_find_codec_by_name("c2.qiv.avc.decoder", partial_mask) != nullptr);
    REQUIRE(qiv_c2_find_codec_by_name("c2.qiv.av1.decoder", partial_mask) == nullptr);
    REQUIRE(qiv_c2_find_codec_by_name("c2.qiv.hevc.encoder", partial_mask) == nullptr);

    // 3. Full 6-codec mask -> all 4 decoders + 2 encoders at rank 0x80 (beats c2.android.* 0x200).
    const uint32_t full_mask =
        QIV_VIDEO_CODEC_AVC_DEC | QIV_VIDEO_CODEC_HEVC_DEC |
        QIV_VIDEO_CODEC_VP9_DEC | QIV_VIDEO_CODEC_AV1_DEC |
        QIV_VIDEO_CODEC_AVC_ENC | QIV_VIDEO_CODEC_HEVC_ENC;
    const auto all = qiv_c2_list_enabled_codecs(full_mask);
    REQUIRE(all.size() == 6u);
    for (const auto& c : all) {
        REQUIRE(c.rank == 0x80u);
        REQUIRE(qiv_c2_find_codec_by_name(c.name, full_mask) != nullptr);
    }
    REQUIRE(std::string_view(all[4].name) == "c2.qiv.avc.encoder");
    REQUIRE(all[4].is_encoder);
    REQUIRE(std::string_view(all[5].name) == "c2.qiv.hevc.encoder");
    REQUIRE(all[5].is_encoder);
    REQUIRE(qiv_c2_find_codec_by_name("c2.qiv.unknown", full_mask) == nullptr);

    // 4. QivAllocator GPU-only YUV optimization:
    //    VIDEO_DECODER without SW_READ/SW_WRITE skips guest shadow memfd (0 guest RAM waste).
    REQUIRE_FALSE(qiv_gralloc_yuv_needs_shadow_mem(QIV_GRALLOC_USAGE_VIDEO_DECODER));
    REQUIRE_FALSE(qiv_gralloc_yuv_needs_shadow_mem(
        QIV_GRALLOC_USAGE_VIDEO_DECODER | QIV_GRALLOC_USAGE_GPU_TEXTURE | QIV_GRALLOC_USAGE_COMPOSER_OVERLAY));
    //    SW_READ or SW_WRITE (ByteBuffer mode, mediaswcodec, Camera2) MUST retain shadow memfd.
    REQUIRE(qiv_gralloc_yuv_needs_shadow_mem(
        QIV_GRALLOC_USAGE_VIDEO_DECODER | QIV_GRALLOC_USAGE_SW_READ_OFTEN));
    REQUIRE(qiv_gralloc_yuv_needs_shadow_mem(
        QIV_GRALLOC_USAGE_VIDEO_DECODER | QIV_GRALLOC_USAGE_SW_WRITE_OFTEN));
    REQUIRE(qiv_gralloc_yuv_needs_shadow_mem(QIV_GRALLOC_USAGE_SW_WRITE_OFTEN));
    REQUIRE(qiv_gralloc_yuv_needs_shadow_mem(0ULL)); // legacy YUV without VIDEO_DECODER keeps shadow memfd

    // 5. Unpacking raw native_handle_t payload handles both num_fds==0 (GPU-only) and num_fds==1 (SW shadow).
    const uint8_t kTok[QIV_GRALLOC_TOKEN_BYTES] = {
        0xA1u, 0xB2u, 0xC3u, 0xD4u, 0xE5u, 0xF6u, 0x07u, 0x18u,
        0x29u, 0x3Au, 0x4Bu, 0x5Cu, 0x6Du, 0x7Eu, 0x8Fu, 0x90u};
    QivGrallocHandle src{};
    qiv_gralloc_handle_init(&src, 99u, 1920u, 1080u, 1920u, QIV_DRM_FORMAT_YUV420,
                            QIV_GRALLOC_USAGE_VIDEO_DECODER | QIV_GRALLOC_USAGE_GPU_TEXTURE, -1, kTok);
    int32_t data0[QIV_GRALLOC_HANDLE_NUM_INTS]{};
    std::memcpy(data0, &src.magic, sizeof(data0));
    QivGrallocHandle unpacked0{};
    REQUIRE(qiv_c2_unpack_gralloc_handle(QIV_GRALLOC_HANDLE_VERSION, 0, QIV_GRALLOC_HANDLE_NUM_INTS, data0, unpacked0));
    REQUIRE(unpacked0.host_handle == 99u);
    REQUIRE(unpacked0.shadow_fd == -1);
    REQUIRE(std::memcmp(unpacked0.cb_token, kTok, QIV_GRALLOC_TOKEN_BYTES) == 0);

    QivGrallocHandle src_sw{};
    qiv_gralloc_handle_init(&src_sw, 100u, 1920u, 1080u, 1920u, QIV_DRM_FORMAT_YUV420,
                            QIV_GRALLOC_USAGE_VIDEO_DECODER | QIV_GRALLOC_USAGE_SW_READ_OFTEN, 12, kTok);
    int32_t data1[1 + QIV_GRALLOC_HANDLE_NUM_INTS]{};
    data1[0] = 12;
    std::memcpy(&data1[1], &src_sw.magic, static_cast<size_t>(QIV_GRALLOC_HANDLE_NUM_INTS) * sizeof(uint32_t));
    QivGrallocHandle unpacked1{};
    REQUIRE(qiv_c2_unpack_gralloc_handle(QIV_GRALLOC_HANDLE_VERSION, 1, QIV_GRALLOC_HANDLE_NUM_INTS, data1, unpacked1));
    REQUIRE(unpacked1.host_handle == 100u);
    REQUIRE(unpacked1.shadow_fd == 12);
    REQUIRE(std::memcmp(unpacked1.cb_token, kTok, QIV_GRALLOC_TOKEN_BYTES) == 0);

    // Reject bad num_ints / bad num_fds / null data.
    QivGrallocHandle bad_out{};
    REQUIRE_FALSE(qiv_c2_unpack_gralloc_handle(QIV_GRALLOC_HANDLE_VERSION, 2, QIV_GRALLOC_HANDLE_NUM_INTS, data1, bad_out));
    REQUIRE_FALSE(qiv_c2_unpack_gralloc_handle(QIV_GRALLOC_HANDLE_VERSION, 0, 8, data0, bad_out));
    REQUIRE_FALSE(qiv_c2_unpack_gralloc_handle(QIV_GRALLOC_HANDLE_VERSION, 0, QIV_GRALLOC_HANDLE_NUM_INTS, nullptr, bad_out));

    // 6. Annex-B CSD extractor pulls SPS/PPS for H.264 and VPS/SPS/PPS for HEVC without slice data.
    const std::vector<uint8_t> h264_au = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0x00, 0x1E, // SPS (type 7)
        0x00, 0x00, 0x00, 0x01, 0x68, 0xCE, 0x3C, 0x80, // PPS (type 8)
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21, // IDR (type 5)
    };
    const auto h264_csd = qiv_c2_extract_annexb_csd(h264_au, /*is_hevc=*/false);
    REQUIRE(h264_csd.size() == 16u);
    REQUIRE(h264_csd[4] == 0x67u);
    REQUIRE(h264_csd[12] == 0x68u);

    const std::vector<uint8_t> hevc_au = {
        0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0C, // VPS (type 32 -> 0x40)
        0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, // SPS (type 33 -> 0x42)
        0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xC0, // PPS (type 34 -> 0x44)
        0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xAF, // IDR_W_RADL (type 19 -> 0x26)
    };
    const auto hevc_csd = qiv_c2_extract_annexb_csd(hevc_au, /*is_hevc=*/true);
    REQUIRE(hevc_csd.size() == 21u);
    REQUIRE(hevc_csd[4] == 0x40u);
    REQUIRE(hevc_csd[11] == 0x42u);
    REQUIRE(hevc_csd[18] == 0x44u);

    // 7. Visible crop dimensions match host D3D11 cropped NV12 output (1920x1088 -> 1920x1080, 640x368 -> 640x360).
    const auto v1080 = qiv_c2_visible_dims(1920u, 1088u, 0u, 0u, 1920u, 1080u, 320u, 240u);
    REQUIRE(v1080.width == 1920u);
    REQUIRE(v1080.height == 1080u);
    const auto v360 = qiv_c2_visible_dims(640u, 368u, 0u, 0u, 640u, 360u, 320u, 240u);
    REQUIRE(v360.width == 640u);
    REQUIRE(v360.height == 360u);
    const auto vnocrop = qiv_c2_visible_dims(1280u, 720u, 0u, 0u, 0u, 0u, 320u, 240u);
    REQUIRE(vnocrop.width == 1280u);
    REQUIRE(vnocrop.height == 720u);

    // 8. Review Fix #3 & #15b: EAGAIN/INPUT_NOT_CONSUMED retry guard & chroma stride bounds check.
    REQUIRE(qiv_c2_should_retry_submit(QIV_VIDEO_STATUS_EAGAIN, 0u, 0u, 8u));
    REQUIRE(qiv_c2_should_retry_submit(QIV_VIDEO_STATUS_OK, QIV_VIDEO_FLAG_INPUT_NOT_CONSUMED, 0u, 8u));
    REQUIRE_FALSE(qiv_c2_should_retry_submit(QIV_VIDEO_STATUS_OK, QIV_VIDEO_FLAG_OUTPUT_READY, 0u, 8u));
    REQUIRE_FALSE(qiv_c2_should_retry_submit(QIV_VIDEO_STATUS_EAGAIN, 0u, 8u, 8u));
    REQUIRE_FALSE(qiv_c2_should_retry_submit(QIV_VIDEO_STATUS_EIO, 0u, 0u, 8u));

    REQUIRE(qiv_c2_validate_yuv420_strides(640u, 360u, 640, 640, 640, 2, 2));  // semi-planar NV12/NV21
    REQUIRE(qiv_c2_validate_yuv420_strides(640u, 360u, 640, 320, 320, 1, 1));  // planar I420
    REQUIRE_FALSE(qiv_c2_validate_yuv420_strides(640u, 360u, 640, 320, 320, 2, 2)); // chroma rowInc too small for colInc=2
    REQUIRE_FALSE(qiv_c2_validate_yuv420_strides(640u, 360u, 639, 640, 640, 2, 2)); // luma rowInc too small
    REQUIRE_FALSE(qiv_c2_validate_yuv420_strides(640u, 360u, 640, 640, 640, 0, 2)); // zero colInc

    // 9. Deferred Minors #1 & #2: truthful per-app concurrent-instances XML limits & least-privilege policy/.rc/SELinux.
    const std::string xml = read_repo_file("guest/android/device/qiv/qivplayer/media_codecs_qiv_c2.xml");
    REQUIRE(xml.find("concurrent-instances\" max=\"16\"") == std::string::npos);
    REQUIRE(xml.find("concurrent-instances\" max=\"4\"") != std::string::npos);
    REQUIRE(xml.find("concurrent-instances\" max=\"2\"") != std::string::npos);

    const std::string seccomp =
        read_repo_file("guest/android/hardware/qiv/codec2/seccomp_policy/qiv-codec2-x86_64.policy");
    REQUIRE(seccomp.find("process_vm_readv") == std::string::npos);

    const std::string rc =
        read_repo_file("guest/android/hardware/qiv/codec2/android.hardware.media.c2-service.qiv.rc");
    REQUIRE(rc.find("group mediacodec") != std::string::npos);
    REQUIRE(rc.find("camera") == std::string::npos);
    REQUIRE(rc.find("mediadrm") == std::string::npos);
    REQUIRE(rc.find("drmrpc") == std::string::npos);

    const std::string hal_te = read_repo_file("guest/android/device/qiv/qivplayer/sepolicy/qiv_hal.te");
    REQUIRE(hal_te.find("allowxperm mediacodec qiv_video_device:chr_file ioctl { 0x5601-0x5606 }") != std::string::npos);
}

TEST_CASE("QivMemtrack privilege gate, record builder, and least-privilege SELinux/VINTF wiring", "[hal][memtrack]") {
    // 1. Only root (0) and system (1000) may query per-UID GPU memory via QIV_ASG_IOCTL_QUERY_MEMTRACK.
    REQUIRE(qiv_asg_memtrack_caller_allowed(0u) == 1);
    REQUIRE(qiv_asg_memtrack_caller_allowed(1000u) == 1);
    REQUIRE(qiv_asg_memtrack_caller_allowed(2000u) == 0);
    REQUIRE(qiv_asg_memtrack_caller_allowed(10000u) == 0);
    REQUIRE(qiv_asg_memtrack_caller_allowed(10250u) == 0);

    // 2. Portable record builder maps GL -> gl_bytes, GRAPHICS -> gfx_bytes, OTHER -> empty,
    //    omits zero-byte records, and tags FLAG_SMAPS_UNACCOUNTED | FLAG_PRIVATE.
    const auto gl_recs = qiv::memtrack::build_memtrack_records(
        qiv::memtrack::QueryKind::Gl, /*gl_bytes=*/4ULL * 1024ULL * 1024ULL, /*gfx_bytes=*/8ULL * 1024ULL * 1024ULL);
    REQUIRE(gl_recs.size() == 1u);
    REQUIRE(gl_recs[0].size_in_bytes == static_cast<int64_t>(4ULL * 1024ULL * 1024ULL));
    REQUIRE(gl_recs[0].flags == (qiv::memtrack::kFlagSmapsUnaccounted | qiv::memtrack::kFlagPrivate));

    const auto gfx_recs = qiv::memtrack::build_memtrack_records(
        qiv::memtrack::QueryKind::Graphics, /*gl_bytes=*/4ULL * 1024ULL * 1024ULL, /*gfx_bytes=*/8ULL * 1024ULL * 1024ULL);
    REQUIRE(gfx_recs.size() == 1u);
    REQUIRE(gfx_recs[0].size_in_bytes == static_cast<int64_t>(8ULL * 1024ULL * 1024ULL));
    REQUIRE(gfx_recs[0].flags == (qiv::memtrack::kFlagSmapsUnaccounted | qiv::memtrack::kFlagPrivate));

    REQUIRE(qiv::memtrack::build_memtrack_records(qiv::memtrack::QueryKind::Gl, 0ULL, 8192ULL).empty());
    REQUIRE(qiv::memtrack::build_memtrack_records(qiv::memtrack::QueryKind::Graphics, 8192ULL, 0ULL).empty());
    REQUIRE(qiv::memtrack::build_memtrack_records(qiv::memtrack::QueryKind::Other, 8192ULL, 8192ULL).empty());

    // 3. Verify SELinux, VINTF manifest, init .rc, and product registration for query-only IMemtrack.
    const std::string mk = read_repo_file("guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk");
    REQUIRE(mk.find("android.hardware.memtrack-service.qiv") != std::string::npos);

    const std::string hal_te = read_repo_file("guest/android/device/qiv/qivplayer/sepolicy/qiv_hal.te");
    REQUIRE(hal_te.find("allow hal_memtrack_default qiv_asg_device:chr_file") != std::string::npos);

    const std::string fc = read_repo_file("guest/android/device/qiv/qivplayer/sepolicy/file_contexts");
    REQUIRE(fc.find("hal_memtrack_default_exec") != std::string::npos);

    const std::string rc =
        read_repo_file("guest/android/hardware/qiv/memtrack/android.hardware.memtrack-service.qiv.rc");
    REQUIRE(rc.find("user system") != std::string::npos);

    const std::string xml =
        read_repo_file("guest/android/hardware/qiv/memtrack/android.hardware.memtrack-service.qiv.xml");
    REQUIRE(xml.find("android.hardware.memtrack") != std::string::npos);
    REQUIRE(xml.find("IMemtrack/default") != std::string::npos);
}

TEST_CASE("Phase 7B.6B Guest EGL/GLES 3.2: MSAA configs, honest version ceiling, Adreno GL_VERSION, and cmdline",
          "[hal][gles32]") {
    // 1. Review Focus #4: Adreno GL_VERSION formatting matches active ES 3.0 vs ES 3.2 honestly.
    const auto adreno740 = qiv::gfx::lookup_adreno_tier_metadata("Adreno (TM) 740");
    REQUIRE(adreno740.has_value());
    const std::string v30 = qiv::gfx::format_adreno_gl_version(*adreno740, /*es32_active=*/false);
    const std::string v32 = qiv::gfx::format_adreno_gl_version(*adreno740, /*es32_active=*/true);
    REQUIRE(v30 == "OpenGL ES 3.0 V@0744.0 QivPlayer");
    REQUIRE(v32 == "OpenGL ES 3.2 V@0744.0 QivPlayer");
    REQUIRE(v30.find("3.2") == std::string::npos);
    REQUIRE(v32.find("ANGLE") == std::string::npos);

    const auto adreno840 = qiv::gfx::lookup_adreno_tier_metadata("Adreno (TM) 840");
    REQUIRE(adreno840.has_value());
    REQUIRE(qiv::gfx::format_adreno_gl_version(*adreno840, false) == "OpenGL ES 3.0 V@0805.0 QivPlayer");
    REQUIRE(qiv::gfx::format_adreno_gl_version(*adreno840, true) == "OpenGL ES 3.2 V@0805.0 QivPlayer");

    // 2. Host cmdline plumbing emits 196610 strictly for 0x30002, fails closed to 196608 otherwise,
    //    and deduplicates prior androidboot.qiv_gles_version= tokens.
    std::string cmd = "console=ttyS0 androidboot.qiv_gles_version=999999 init=/init";
    qiv::app::append_gles_version_cmdline(cmd, 0x30002u);
    REQUIRE(cmd.find("androidboot.qiv_gles_version=196610") != std::string::npos);
    REQUIRE(cmd.find("999999") == std::string::npos);

    qiv::app::append_gles_version_cmdline(cmd, 0x30000u);
    REQUIRE(cmd.find("androidboot.qiv_gles_version=196608") != std::string::npos);
    REQUIRE(cmd.find("196610") == std::string::npos);

    qiv::app::append_gles_version_cmdline(cmd, 0x30001u); // not ES 3.2 -> fail closed to 196608
    REQUIRE(cmd.find("androidboot.qiv_gles_version=196608") != std::string::npos);
    qiv::app::append_gles_version_cmdline(cmd, 0u);
    REQUIRE(cmd.find("androidboot.qiv_gles_version=196608") != std::string::npos);

    // 3. EGL MSAA config matching: id=1 (0-sample) remains first by default; 2x/4x MSAA match cleanly; 8x/16x rejected.
    const auto all_cfgs = qiv::gfx::qiv_egl_choose_matching_configs(nullptr);
    REQUIRE(all_cfgs.size() == 8u);
    REQUIRE(all_cfgs[0].id == 1u);
    REQUIRE(all_cfgs[0].sample_buffers == 0);
    REQUIRE(all_cfgs[0].samples == 0);

    const int32_t zero_msaa[] = {0x3031 /*EGL_SAMPLES*/, 0, 0x3038 /*EGL_NONE*/};
    const auto zero_matches = qiv::gfx::qiv_egl_choose_matching_configs(zero_msaa);
    REQUIRE_FALSE(zero_matches.empty());
    REQUIRE(zero_matches[0].id == 1u);

    const int32_t msaa2[] = {0x3032 /*EGL_SAMPLE_BUFFERS*/, 1, 0x3031 /*EGL_SAMPLES*/, 2, 0x3038};
    const auto msaa2_matches = qiv::gfx::qiv_egl_choose_matching_configs(msaa2);
    REQUIRE(msaa2_matches.size() == 2u);
    REQUIRE(msaa2_matches[0].id == 7u);
    REQUIRE(msaa2_matches[0].samples == 2);
    REQUIRE(msaa2_matches[1].id == 8u);
    REQUIRE(msaa2_matches[1].samples == 4);

    const int32_t msaa4[] = {0x3031 /*EGL_SAMPLES*/, 4, 0x3038};
    const auto msaa4_matches = qiv::gfx::qiv_egl_choose_matching_configs(msaa4);
    REQUIRE(msaa4_matches.size() == 1u);
    REQUIRE(msaa4_matches[0].id == 8u);
    REQUIRE(msaa4_matches[0].sample_buffers == 1);
    REQUIRE(msaa4_matches[0].samples == 4);

    const int32_t msaa8[] = {0x3031 /*EGL_SAMPLES*/, 8, 0x3038};
    REQUIRE(qiv::gfx::qiv_egl_choose_matching_configs(msaa8).empty());
    const int32_t msaa16[] = {0x3031 /*EGL_SAMPLES*/, 16, 0x3038};
    REQUIRE(qiv::gfx::qiv_egl_choose_matching_configs(msaa16).empty());

    // 4. Review Focus #4: Context version parsing & honest ES 3.0 vs ES 3.2 ceiling enforcement.
    int32_t maj = 0, min = 0;
    const int32_t ctx32[] = {0x3098 /*EGL_CONTEXT_MAJOR_VERSION*/, 3, 0x30FB /*EGL_CONTEXT_MINOR_VERSION_KHR*/, 2, 0x3038};
    qiv::gfx::qiv_egl_parse_context_version_attribs(ctx32, maj, min);
    REQUIRE(maj == 3);
    REQUIRE(min == 2);

    uint32_t packed = 0u;
    REQUIRE_FALSE(qiv::gfx::qiv_egl_validate_context_version(3, 2, 0x30000u, packed)); // D3D11 rejects 3.2!
    REQUIRE_FALSE(qiv::gfx::qiv_egl_validate_context_version(3, 1, 0x30000u, packed)); // D3D11 rejects 3.1!
    REQUIRE(qiv::gfx::qiv_egl_validate_context_version(3, 0, 0x30000u, packed));
    REQUIRE(packed == 0x30000u);
    REQUIRE(qiv::gfx::qiv_egl_validate_context_version(2, 0, 0x30000u, packed));
    REQUIRE(packed == 0x20000u);

    REQUIRE(qiv::gfx::qiv_egl_validate_context_version(3, 2, 0x30002u, packed));
    REQUIRE(packed == 0x30002u);
    REQUIRE(qiv::gfx::qiv_egl_validate_context_version(3, 1, 0x30002u, packed));
    REQUIRE(packed == 0x30002u);
    REQUIRE(qiv::gfx::qiv_egl_validate_context_version(3, 0, 0x30002u, packed));
    REQUIRE(packed == 0x30002u);
    REQUIRE(qiv::gfx::qiv_egl_validate_context_version(2, 0, 0x30002u, packed));
    REQUIRE(packed == 0x20000u);

    REQUIRE_FALSE(qiv::gfx::qiv_egl_validate_context_version(3, 3, 0x30002u, packed));
    REQUIRE_FALSE(qiv::gfx::qiv_egl_validate_context_version(4, 0, 0x30002u, packed));
    REQUIRE_FALSE(qiv::gfx::qiv_egl_validate_context_version(3, -1, 0x30002u, packed));
    REQUIRE_FALSE(qiv::gfx::qiv_egl_validate_context_version(2, 1, 0x30002u, packed));

    // 5. Guest libGLESv2_qiv static checks: GLES 3.2 header, MSAA RenderbufferMeta samples, dynamic version & exports.
    const std::string gles = read_repo_file("guest/android/hardware/qiv/gl/gles2_android.cpp");
    REQUIRE(gles.find("<GLES3/gl32.h>") != std::string::npos);
    REQUIRE(gles.find("glDispatchCompute") != std::string::npos);
    REQUIRE(gles.find("glCopyImageSubData") != std::string::npos);
    REQUIRE(gles.find("glGetBufferSubDataBuf") != std::string::npos);
    REQUIRE(gles.find("glGetInternalformativBuf") != std::string::npos);
    REQUIRE(gles.find("format_adreno_gl_version") != std::string::npos);
    REQUIRE(gles.find("m.samples") != std::string::npos);
}

TEST_CASE("Phase 7B.9 shipping serial log AVC scanner detects QivPlayer domain denials", "[phase7b][shipping_avc]") {
    const std::string_view sample_log =
        "[    1.200] init: starting service 'vendor.qiv.gnss'...\r\n"
        "[    2.345] type=1400 audit(0.0:12): avc:  denied  { read } for comm=\"qiv_gnss\" "
        "scontext=u:r:hal_gnss_default:s0 tcontext=u:object_r:qiv_gnss_device:s0 tclass=chr_file permissive=0\r\n"
        "[    3.456] type=1400 audit(0.0:13): avc: denied { open } for comm=\"vendor_qiv_audio\" "
        "scontext=u:r:vendor_qiv_hal:s0 tcontext=u:object_r:device:s0 tclass=chr_file permissive=0\n"
        "[    4.567] type=1400 audit(0.0:14): avc:  denied  { write } for comm=\"unrelated_daemon\" "
        "scontext=u:r:init:s0 tcontext=u:object_r:sysfs:s0 tclass=file permissive=0\n"
        "[    5.678] type=1400 audit(0.0:15): avc:  granted  { read } for comm=\"qiv_gnss\" "
        "scontext=u:r:hal_gnss_default:s0 tcontext=u:object_r:qiv_gnss_device:s0 tclass=chr_file\n"
        "[    6.789] type=1400 audit(0.0:16): avc:  denied  { ioctl } for comm=\"composer\" "
        "scontext=u:r:hal_graphics_composer_default:s0 tcontext=u:object_r:qiv_asg_device:s0 tclass=chr_file permissive=0\n";

    const auto denials = qiv::phase7b::find_qiv_avc_denials_in_serial_log(sample_log);
    REQUIRE(denials.size() == 3u);
    REQUIRE(denials[0].find("hal_gnss_default") != std::string::npos);
    REQUIRE(denials[1].find("vendor_qiv_hal") != std::string::npos);
    REQUIRE(denials[2].find("hal_graphics_composer_default") != std::string::npos);

    const std::string_view clean_log =
        "[    0.100] Linux version 6.1.193\n"
        "[    1.500] init: starting service 'vendor.qiv.health'\n"
        "[    2.500] type=1400 audit(0.0:20): avc:  denied  { read } for comm=\"foo\" "
        "scontext=u:r:init:s0 tcontext=u:object_r:sysfs:s0 tclass=file permissive=0\n";
    REQUIRE(qiv::phase7b::find_qiv_avc_denials_in_serial_log(clean_log).empty());
}

TEST_CASE("Phase 7B.9 shipping VINTF HIDL detector catches single-quoted, double-quoted, and spaced attributes",
          "[phase7b][shipping_vintf]") {
    REQUIRE(qiv::phase7b::contains_hidl_vintf_entry(R"(<hal format="hidl"><name>foo</name></hal>)"));
    REQUIRE(qiv::phase7b::contains_hidl_vintf_entry("<hal format='hidl'><name>foo</name></hal>"));
    REQUIRE(qiv::phase7b::contains_hidl_vintf_entry("<hal format = 'HIDL'><name>foo</name></hal>"));
    REQUIRE(qiv::phase7b::contains_hidl_vintf_entry(R"(<hal format = "hidl"><name>foo</name></hal>)"));
    REQUIRE_FALSE(qiv::phase7b::contains_hidl_vintf_entry(R"(<hal format="aidl"><name>android.hardware.gnss</name></hal>)"));
    REQUIRE_FALSE(qiv::phase7b::contains_hidl_vintf_entry("<hal format='aidl'><name>android.hardware.health</name></hal>"));
    REQUIRE_FALSE(qiv::phase7b::contains_hidl_vintf_entry(""));
}
