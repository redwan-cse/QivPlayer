// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "vsync_thread.hpp"

#include <cstdint>
#include <functional>
#include <unordered_map>
#include <vector>

namespace qiv::hwc3 {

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

struct ComposerCallbacks {
    std::function<int32_t(uint32_t host_handle)> post_color_buffer;
    std::function<uint64_t()> create_sync_fence;
};

// Portable HWC3 display state machine: forces CLIENT composition so SurfaceFlinger's
// RenderEngine composites all layers into a single GPU ColorBuffer, then dispatches
// zero-copy rcPostColorBuffer(client_target) to QivPlayer's AngleBackend.
class QivHwc3Composer {
public:
    QivHwc3Composer(uint32_t width, uint32_t height, uint32_t refresh_hz, ComposerCallbacks callbacks)
        : width_(width > 0u ? width : 1280u),
          height_(height > 0u ? height : 720u),
          vsync_period_ns_(vsync_period_ns_for_hz(refresh_hz)),
          callbacks_(std::move(callbacks)) {}

    [[nodiscard]] uint32_t width() const noexcept { return width_; }
    [[nodiscard]] uint32_t height() const noexcept { return height_; }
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
        return client_target_host_handle_ != 0u;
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

    [[nodiscard]] bool set_client_target(uint32_t host_handle) noexcept {
        if (host_handle == 0u) {
            return false;
        }
        client_target_host_handle_ = host_handle;
        return true;
    }

    [[nodiscard]] bool present_display(uint64_t& out_sync_fence) {
        out_sync_fence = 0ULL;
        if (client_target_host_handle_ == 0u || !callbacks_.post_color_buffer) {
            return false;
        }
        if (callbacks_.post_color_buffer(client_target_host_handle_) != 0) {
            return false;
        }
        if (callbacks_.create_sync_fence) {
            out_sync_fence = callbacks_.create_sync_fence();
        }
        ++presented_frames_;
        return true;
    }

private:
    uint32_t width_ = 1280u;
    uint32_t height_ = 720u;
    uint64_t vsync_period_ns_ = 16'666'666ULL;
    ComposerCallbacks callbacks_{};
    uint64_t next_layer_id_ = 1ULL;
    std::unordered_map<uint64_t, CompositionType> layers_;
    uint32_t client_target_host_handle_ = 0u;
    uint64_t presented_frames_ = 0ULL;
};

} // namespace qiv::hwc3
