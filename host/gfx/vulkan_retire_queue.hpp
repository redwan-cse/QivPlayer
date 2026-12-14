// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <utility>
#include <vector>

namespace qiv::gfx {

// Bounded per-session FIFO queue of native Vulkan handle destroys deferred until
// their last-use submission serial has completed on VulkanSyncThread.
// Drained exclusively on the session thread under VulkanResourceTable::mutex().
class VulkanRetireQueue {
public:
    static constexpr size_t kMaxItems = 4096u;

    [[nodiscard]] bool push(uint64_t last_use_serial, std::function<void()> destroy) {
        if (items_.size() >= kMaxItems) {
            return false;
        }
        items_.push_back({last_use_serial, std::move(destroy)});
        return true;
    }

    // Runs every item whose serial has completed, oldest first.
    // Ready items are moved out before running so a child destroy releasing a
    // parent can safely push new items without invalidating iteration.
    size_t drain(uint64_t completed_serial) {
        size_t total_run = 0u;
        while (!items_.empty()) {
            const auto first_waiting = std::stable_partition(
                items_.begin(), items_.end(),
                [completed_serial](const Item& item) noexcept { return item.serial <= completed_serial; });
            if (first_waiting == items_.begin()) {
                break;
            }
            std::vector<Item> ready(
                std::make_move_iterator(items_.begin()),
                std::make_move_iterator(first_waiting));
            items_.erase(items_.begin(), first_waiting);
            total_run += ready.size();
            for (Item& item : ready) {
                if (item.destroy) {
                    item.destroy();
                }
            }
        }
        return total_run;
    }

    // Runs every queued item during session teardown after all GPU work has drained.
    void drain_all() {
        while (!items_.empty()) {
            std::vector<Item> batch;
            batch.swap(items_);
            for (Item& item : batch) {
                if (item.destroy) {
                    item.destroy();
                }
            }
        }
    }

    [[nodiscard]] bool empty() const noexcept { return items_.empty(); }
    [[nodiscard]] size_t size() const noexcept { return items_.size(); }

    [[nodiscard]] uint64_t oldest_serial() const noexcept {
        if (items_.empty()) {
            return 0ULL;
        }
        uint64_t oldest = std::numeric_limits<uint64_t>::max();
        for (const Item& item : items_) {
            if (item.serial < oldest) {
                oldest = item.serial;
            }
        }
        return oldest;
    }

private:
    struct Item {
        uint64_t serial = 0ULL;
        std::function<void()> destroy;
    };

    std::vector<Item> items_;
};

} // namespace qiv::gfx
