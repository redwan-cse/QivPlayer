// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "vsync_thread.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <functional>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace qiv::hwc3 {

struct DisplayConfig {
    uint32_t width = 1280u;
    uint32_t height = 720u;
    uint32_t dpi = 320u;
    uint32_t refresh_hz = 60u;
};

struct HwcDisplayMode {
    int32_t config_id = 0;
    int32_t config_group = 0;
    uint32_t width = 1280u;
    uint32_t height = 720u;
    uint32_t dpi = 320u;
    uint32_t refresh_hz = 60u;
    uint64_t vsync_period_ns = 16'666'666ULL;
};

// Standard Play Store density buckets {240, 320, 420, 480, 640} matching host fluent_theme.cpp.
[[nodiscard]] constexpr uint32_t recommended_standard_dpi(uint32_t width, uint32_t height) noexcept {
    const uint32_t w = (width < 540u) ? 540u : (width > 3840u ? 3840u : width);
    const uint32_t h = (height < 540u) ? 540u : (height > 3840u ? 3840u : height);
    const uint32_t min_dim = (w < h) ? w : h;
    if (min_dim < 640u) {
        return 240u;
    }
    if (h > w) {
        if (min_dim <= 900u) {
            return 320u;
        }
        if (min_dim <= 1200u) {
            return 420u;
        }
        if (min_dim <= 1600u) {
            return 480u;
        }
        return 640u;
    }
    if (min_dim <= 1200u) {
        return 320u;
    }
    if (min_dim <= 1600u) {
        return 420u;
    }
    return 480u;
}

[[nodiscard]] constexpr bool is_supported_hwc_refresh_hz(uint32_t hz) noexcept {
    return hz == 60u || hz == 90u || hz == 120u || hz == 144u || hz == 165u || hz == 240u;
}

[[nodiscard]] inline DisplayConfig parse_display_config(
    std::string_view w_str,
    std::string_view h_str,
    std::string_view dpi_str,
    std::string_view hz_str) noexcept {
    auto parse_u32 = [](std::string_view sv, uint32_t fallback) noexcept -> uint32_t {
        if (sv.empty()) {
            return fallback;
        }
        uint32_t val = 0u;
        const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
        if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
            return fallback;
        }
        return val;
    };
    DisplayConfig cfg{};
    cfg.width = std::clamp(parse_u32(w_str, 1280u), 540u, 3840u);
    cfg.height = std::clamp(parse_u32(h_str, 720u), 540u, 3840u);
    cfg.dpi = std::clamp(parse_u32(dpi_str, 240u), 120u, 640u);
    const uint32_t raw_hz = parse_u32(hz_str, 60u);
    cfg.refresh_hz = is_supported_hwc_refresh_hz(raw_hz) ? raw_hz : 60u;
    return cfg;
}

enum class CompositionType : uint32_t {
    Invalid = 0,
    Client = 1,
    Device = 2,
    SolidColor = 3,
    Cursor = 4,
};

struct LayerChange {
    uint64_t layer_id = 0ULL;
    CompositionType new_type = CompositionType::Client;
};

struct ColorBufferRef {
    uint32_t host_handle = 0u;
    std::array<uint8_t, 16> token{};

    [[nodiscard]] bool valid() const noexcept {
        if (host_handle == 0u) {
            return false;
        }
        uint8_t acc = 0u;
        for (uint8_t b : token) {
            acc = static_cast<uint8_t>(acc | b);
        }
        return acc != 0u;
    }
};

struct ComposerCallbacks {
    std::function<int32_t(const ColorBufferRef& target)> post_color_buffer;
    std::function<int()> create_sync_fence;
};

// Portable HWC3 display state machine: forces CLIENT composition so SurfaceFlinger's
// RenderEngine composites all layers into a single GPU ColorBuffer, then dispatches
// zero-copy rcPostColorBuffer(client_target) to QivPlayer's AngleBackend.
class QivHwc3Composer {
public:
    static constexpr std::array<uint32_t, 6> kSupportedRefreshRates = {60u, 90u, 120u, 144u, 165u, 240u};

    QivHwc3Composer(
        uint32_t width,
        uint32_t height,
        uint32_t refresh_hz,
        ComposerCallbacks callbacks,
        uint32_t dpi = 240u)
        : callbacks_(std::move(callbacks)) {
        const uint32_t safe_w = (width > 0u) ? width : 1280u;
        const uint32_t safe_h = (height > 0u) ? height : 720u;
        const uint32_t safe_dpi = std::clamp(dpi > 0u ? dpi : 240u, 120u, 640u);
        const uint32_t pref_hz = is_supported_hwc_refresh_hz(refresh_hz) ? refresh_hz : 60u;

        const size_t n_rates = kSupportedRefreshRates.size();
        modes_.reserve((safe_w != safe_h) ? (n_rates * 2u) : n_rates);
        int32_t next_id = 0;
        for (uint32_t hz : kSupportedRefreshRates) {
            const int32_t id = next_id++;
            modes_.push_back(HwcDisplayMode{
                id,
                0,
                safe_w,
                safe_h,
                safe_dpi,
                hz,
                vsync_period_ns_for_hz(hz),
            });
            if (hz == pref_hz) {
                preferred_boot_config_id_ = id;
            }
        }
        if (safe_w != safe_h) {
            const uint32_t rot_dpi = recommended_standard_dpi(safe_h, safe_w);
            for (uint32_t hz : kSupportedRefreshRates) {
                modes_.push_back(HwcDisplayMode{
                    next_id++,
                    1,
                    safe_h,
                    safe_w,
                    rot_dpi,
                    hz,
                    vsync_period_ns_for_hz(hz),
                });
            }
        }
        active_config_id_ = preferred_boot_config_id_;
        sync_active_cache();
    }

    QivHwc3Composer(DisplayConfig cfg, ComposerCallbacks callbacks)
        : QivHwc3Composer(cfg.width, cfg.height, cfg.refresh_hz, std::move(callbacks), cfg.dpi) {}

    [[nodiscard]] const std::vector<HwcDisplayMode>& modes() const noexcept { return modes_; }
    [[nodiscard]] int32_t active_config_id() const noexcept { return active_config_id_; }
    [[nodiscard]] int32_t preferred_boot_config_id() const noexcept { return preferred_boot_config_id_; }

    [[nodiscard]] const HwcDisplayMode* find_mode(int32_t config_id) const noexcept {
        if (config_id < 0 || static_cast<size_t>(config_id) >= modes_.size()) {
            return nullptr;
        }
        return &modes_[static_cast<size_t>(config_id)];
    }

    [[nodiscard]] bool requires_refresh_for_switch(int32_t target_config_id) const noexcept {
        const HwcDisplayMode* target = find_mode(target_config_id);
        const HwcDisplayMode* cur = find_mode(active_config_id_);
        if (target == nullptr || cur == nullptr) {
            return false;
        }
        return target->config_group != cur->config_group;
    }

    [[nodiscard]] bool set_active_config(int32_t config_id) noexcept {
        if (find_mode(config_id) == nullptr) {
            return false;
        }
        active_config_id_ = config_id;
        sync_active_cache();
        return true;
    }

    [[nodiscard]] uint32_t width() const noexcept { return width_; }
    [[nodiscard]] uint32_t height() const noexcept { return height_; }
    [[nodiscard]] uint32_t dpi() const noexcept { return dpi_; }
    [[nodiscard]] uint64_t vsync_period_ns() const noexcept { return vsync_period_ns_; }
    [[nodiscard]] uint64_t presented_frames() const noexcept { return presented_frames_; }

    [[nodiscard]] uint64_t create_layer() {
        const uint64_t id = next_layer_id_++;
        layers_.emplace(id, CompositionType::Device);
        return id;
    }

    void ensure_layer(uint64_t layer_id) {
        layers_.try_emplace(layer_id, CompositionType::Device);
        if (layer_id >= next_layer_id_) {
            next_layer_id_ = layer_id + 1ULL;
        }
    }

    bool destroy_layer(uint64_t layer_id) {
        return layers_.erase(layer_id) > 0u;
    }

    [[nodiscard]] bool has_client_target() const noexcept {
        return client_target_.valid();
    }

    [[nodiscard]] bool set_layer_composition(uint64_t layer_id, CompositionType type) {
        auto it = layers_.find(layer_id);
        if (it == layers_.end()) {
            return false;
        }
        it->second = type;
        return true;
    }

    [[nodiscard]] std::vector<LayerChange> validate_display() {
        std::vector<LayerChange> changes;
        for (auto& [id, type] : layers_) {
            if (type != CompositionType::Client) {
                type = CompositionType::Client;
                changes.push_back(LayerChange{id, CompositionType::Client});
            }
        }
        return changes;
    }

    [[nodiscard]] bool set_client_target(const ColorBufferRef& target) noexcept {
        if (!target.valid()) {
            return false;
        }
        client_target_ = target;
        return true;
    }

    [[nodiscard]] bool present_display(int& out_present_fence_fd) {
        out_present_fence_fd = -1;
        if (!client_target_.valid() || !callbacks_.post_color_buffer) {
            return false;
        }
        if (callbacks_.post_color_buffer(client_target_) != 0) {
            return false;
        }
        if (callbacks_.create_sync_fence) {
            out_present_fence_fd = callbacks_.create_sync_fence();
        }
        ++presented_frames_;
        return true;
    }

private:
    void sync_active_cache() noexcept {
        if (const HwcDisplayMode* m = find_mode(active_config_id_); m != nullptr) {
            width_ = m->width;
            height_ = m->height;
            dpi_ = m->dpi;
            vsync_period_ns_ = m->vsync_period_ns;
        }
    }

    std::vector<HwcDisplayMode> modes_;
    int32_t active_config_id_ = 0;
    int32_t preferred_boot_config_id_ = 0;
    uint32_t width_ = 1280u;
    uint32_t height_ = 720u;
    uint32_t dpi_ = 240u;
    uint64_t vsync_period_ns_ = 16'666'666ULL;
    ComposerCallbacks callbacks_{};
    uint64_t next_layer_id_ = 1ULL;
    std::unordered_map<uint64_t, CompositionType> layers_;
    ColorBufferRef client_target_{};
    uint64_t presented_frames_ = 0ULL;
};

} // namespace qiv::hwc3
