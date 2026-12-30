// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// libFuzzer + ASan/UBSan target exercising Phase 7B.4 display mode parsing,
// multi-mode HWC3 state transitions, and VSync phase-alignment math.

#include "hwc3/composer.hpp"
#include "hwc3/vsync_thread.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace {

template <typename T>
bool read_pod(const uint8_t*& p, size_t& rem, T& out) noexcept {
    if (rem < sizeof(T)) {
        return false;
    }
    std::memcpy(&out, p, sizeof(T));
    p += sizeof(T);
    rem -= sizeof(T);
    return true;
}

std::string_view read_token(const uint8_t*& p, size_t& rem) noexcept {
    if (rem == 0u) {
        return {};
    }
    const size_t len = static_cast<size_t>(*p) & 0x0Fu;
    ++p;
    --rem;
    const size_t take = (len < rem) ? len : rem;
    std::string_view sv(reinterpret_cast<const char*>(p), take);
    p += take;
    rem -= take;
    return sv;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0u) {
        return 0;
    }

    const uint8_t* p = data;
    size_t rem = size;

    // 1. Fuzz parse_display_config with arbitrary ASCII/binary tokens.
    const auto w_sv = read_token(p, rem);
    const auto h_sv = read_token(p, rem);
    const auto dpi_sv = read_token(p, rem);
    const auto hz_sv = read_token(p, rem);
    const qiv::hwc3::DisplayConfig cfg = qiv::hwc3::parse_display_config(w_sv, h_sv, dpi_sv, hz_sv);

    if (cfg.width < 540u || cfg.width > 3840u ||
        cfg.height < 540u || cfg.height > 3840u ||
        cfg.dpi < 120u || cfg.dpi > 640u) {
        __builtin_trap();
    }

    // 2. Fuzz QivHwc3Composer multi-mode table & config switches (including invalid IDs).
    qiv::hwc3::QivHwc3Composer composer(cfg, {});
    const size_t n_rates = qiv::hwc3::QivHwc3Composer::kSupportedRefreshRates.size();
    const size_t expected_modes = (cfg.width == cfg.height) ? n_rates : (n_rates * 2u);
    if (composer.modes().size() != expected_modes) {
        __builtin_trap();
    }

    uint8_t op_count = 0u;
    while (rem >= sizeof(int32_t) && op_count < 16u) {
        int32_t cfg_id = 0;
        if (!read_pod(p, rem, cfg_id)) {
            break;
        }
        const int32_t prev_id = composer.active_config_id();
        const bool ok = composer.set_active_config(cfg_id);
        const auto* mode = composer.find_mode(cfg_id);
        if (ok != (mode != nullptr)) {
            __builtin_trap();
        }
        if (!ok && composer.active_config_id() != prev_id) {
            __builtin_trap();
        }
        (void)composer.requires_refresh_for_switch(cfg_id);
        ++op_count;
    }

    // 3. Fuzz align_vsync_deadline_ns across arbitrary 64-bit timestamps and hostile periods.
    uint64_t origin_ns = 0ULL;
    uint64_t now_ns = 0ULL;
    uint64_t active_period_ns = 0ULL;
    uint64_t host_phase_ns = 0ULL;
    uint64_t host_period_ns = 0ULL;
    uint32_t host_target_hz = 0u;
    (void)read_pod(p, rem, origin_ns);
    (void)read_pod(p, rem, now_ns);
    (void)read_pod(p, rem, active_period_ns);
    (void)read_pod(p, rem, host_phase_ns);
    (void)read_pod(p, rem, host_period_ns);
    (void)read_pod(p, rem, host_target_hz);

    const uint64_t aligned = qiv::hwc3::align_vsync_deadline_ns(
        origin_ns, now_ns, active_period_ns, host_phase_ns, host_period_ns, host_target_hz);
    if (aligned < now_ns && now_ns >= origin_ns) {
        __builtin_trap();
    }

    return 0;
}
