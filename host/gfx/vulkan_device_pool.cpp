// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gfx/vulkan_device_pool.hpp"

#include <chrono>
#include <utility>
#include <vector>

namespace qiv::gfx {

namespace {

uint64_t default_steady_ms() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

} // namespace

VkDeviceLease::VkDeviceLease(VkDevicePool* pool, std::shared_ptr<VkDevicePoolEntry> entry) noexcept
    : pool_(pool), entry_(std::move(entry)) {}

VkDeviceLease::~VkDeviceLease() {
    reset();
}

VkDeviceLease::VkDeviceLease(VkDeviceLease&& other) noexcept
    : pool_(std::exchange(other.pool_, nullptr)),
      entry_(std::move(other.entry_)) {}

VkDeviceLease& VkDeviceLease::operator=(VkDeviceLease&& other) noexcept {
    if (this != &other) {
        reset();
        pool_ = std::exchange(other.pool_, nullptr);
        entry_ = std::move(other.entry_);
    }
    return *this;
}

void VkDeviceLease::reset() noexcept {
    if (pool_ != nullptr && entry_ != nullptr) {
        pool_->release_lease(entry_);
    }
    pool_ = nullptr;
    entry_.reset();
}

VkDevicePool::VkDevicePool(VkDevicePoolCallbacks callbacks)
    : cbs_(std::move(callbacks)) {}

VkDevicePool::~VkDevicePool() {
    shutdown();
}

uint64_t VkDevicePool::current_time_ms() const noexcept {
    return cbs_.now_ms ? cbs_.now_ms() : default_steady_ms();
}

bool VkDevicePool::is_strictly_idle_locked(const VkDevicePoolEntry& e) noexcept {
    return e.active_leases == 0u &&
           e.pending_retirements.load(std::memory_order_acquire) == 0u;
}

void VkDevicePool::destroy_entry_unlocked(std::shared_ptr<VkDevicePoolEntry> entry) noexcept {
    if (!entry) {
        return;
    }
    if (cbs_.destroy_device) {
        cbs_.destroy_device(*entry);
    }
}

void VkDevicePool::attach_external_system_entry(std::shared_ptr<VkDevicePoolEntry> system_entry) {
    std::lock_guard lock(mutex_);
    system_entry_ = std::move(system_entry);
    system_entry_external_ = (system_entry_ != nullptr);
}

std::expected<VkDeviceLease, VkResult> VkDevicePool::acquire_for_principal(
    const qiv::devices::GuestPrincipal& who) {
    if (who.is_system()) {
        std::shared_ptr<VkDevicePoolEntry> sys;
        {
            std::lock_guard lock(mutex_);
            if (shut_down_) {
                return std::unexpected(VK_ERROR_DEVICE_LOST);
            }
            if (system_entry_) {
                ++system_entry_->active_leases;
                sys = system_entry_;
                return VkDeviceLease(this, std::move(sys));
            }
        }
        if (!cbs_.create_device) {
            return std::unexpected(VK_ERROR_INITIALIZATION_FAILED);
        }
        auto created = cbs_.create_device(0u, /*is_system=*/true);
        if (!created.has_value()) {
            return std::unexpected(created.error());
        }
        std::shared_ptr<VkDevicePoolEntry> discard;
        {
            std::lock_guard lock(mutex_);
            if (shut_down_) {
                discard = std::move(*created);
            } else if (!system_entry_) {
                system_entry_ = std::move(*created);
                system_entry_->is_system = true;
                system_entry_->active_leases = 1u;
                sys = system_entry_;
            } else {
                discard = std::move(*created);
                ++system_entry_->active_leases;
                sys = system_entry_;
            }
        }
        if (discard) {
            destroy_entry_unlocked(std::move(discard));
        }
        if (!sys) {
            return std::unexpected(VK_ERROR_DEVICE_LOST);
        }
        return VkDeviceLease(this, std::move(sys));
    }

    // Isolated per-app-UID path (uid >= 10000).
    const uint32_t uid = who.uid;
    std::vector<std::shared_ptr<VkDevicePoolEntry>> to_destroy;

    {
        std::lock_guard lock(mutex_);
        if (shut_down_) {
            return std::unexpected(VK_ERROR_DEVICE_LOST);
        }
        if (auto it = app_entries_.find(uid); it != app_entries_.end() && it->second != nullptr) {
            ++it->second->active_leases;
            return VkDeviceLease(this, it->second);
        }

        // First evict any strictly-idle entries past kIdleEvictMs.
        const uint64_t now = current_time_ms();
        for (auto it = app_entries_.begin(); it != app_entries_.end();) {
            if (it->second && is_strictly_idle_locked(*it->second) &&
                now >= it->second->last_release_ms &&
                (now - it->second->last_release_ms) >= kIdleEvictMs) {
                it->second->evicted = true;
                to_destroy.push_back(std::move(it->second));
                it = app_entries_.erase(it);
            } else {
                ++it;
            }
        }

        // If still at K = 16, evict the single least-recently-used strictly-idle app device.
        if (app_entries_.size() >= kMaxAppUidDevices) {
            auto victim = app_entries_.end();
            uint64_t oldest_ms = UINT64_MAX;
            for (auto it = app_entries_.begin(); it != app_entries_.end(); ++it) {
                if (it->second && is_strictly_idle_locked(*it->second)) {
                    if (victim == app_entries_.end() || it->second->last_release_ms < oldest_ms) {
                        victim = it;
                        oldest_ms = it->second->last_release_ms;
                    }
                }
            }
            if (victim == app_entries_.end()) {
                // All 16 per-UID devices have active leases or pending retirements; NEVER share
                // another app UID's VkDevice (Review Focus #4 / D5).
                for (auto& d : to_destroy) {
                    destroy_entry_unlocked(std::move(d));
                }
                return std::unexpected(VK_ERROR_TOO_MANY_OBJECTS);
            }
            victim->second->evicted = true;
            to_destroy.push_back(std::move(victim->second));
            app_entries_.erase(victim);
        }
    }

    // Destroy evicted idle devices outside mutex_ so vkDeviceWaitIdle never blocks other UIDs.
    for (auto& d : to_destroy) {
        destroy_entry_unlocked(std::move(d));
    }
    to_destroy.clear();

    if (!cbs_.create_device) {
        return std::unexpected(VK_ERROR_INITIALIZATION_FAILED);
    }
    auto created = cbs_.create_device(uid, /*is_system=*/false);
    if (!created.has_value()) {
        return std::unexpected(created.error());
    }

    std::shared_ptr<VkDevicePoolEntry> chosen;
    std::shared_ptr<VkDevicePoolEntry> discard;
    {
        std::lock_guard lock(mutex_);
        if (shut_down_) {
            discard = std::move(*created);
        } else if (auto it = app_entries_.find(uid); it != app_entries_.end() && it->second != nullptr) {
            // Concurrent open for the same UID raced us: reuse winner, discard duplicate.
            discard = std::move(*created);
            ++it->second->active_leases;
            chosen = it->second;
        } else if (app_entries_.size() >= kMaxAppUidDevices) {
            // Concurrent open for another UID filled the slot while we created outside lock.
            discard = std::move(*created);
        } else {
            auto entry = std::move(*created);
            entry->uid = uid;
            entry->is_system = false;
            entry->active_leases = 1u;
            app_entries_[uid] = entry;
            chosen = std::move(entry);
        }
    }

    if (discard) {
        destroy_entry_unlocked(std::move(discard));
    }
    if (!chosen) {
        return std::unexpected(shut_down_ ? VK_ERROR_DEVICE_LOST : VK_ERROR_TOO_MANY_OBJECTS);
    }
    return VkDeviceLease(this, std::move(chosen));
}

void VkDevicePool::release_lease(const std::shared_ptr<VkDevicePoolEntry>& entry) noexcept {
    if (!entry) {
        return;
    }
    const uint64_t now = current_time_ms();
    std::lock_guard lock(mutex_);
    if (entry->active_leases > 0u) {
        --entry->active_leases;
    }
    if (entry->active_leases == 0u) {
        entry->last_release_ms = now;
    }
}

void VkDevicePool::evict_expired_idle() noexcept {
    std::vector<std::shared_ptr<VkDevicePoolEntry>> to_destroy;
    {
        std::lock_guard lock(mutex_);
        const uint64_t now = current_time_ms();
        for (auto it = app_entries_.begin(); it != app_entries_.end();) {
            if (it->second && is_strictly_idle_locked(*it->second) &&
                now >= it->second->last_release_ms &&
                (now - it->second->last_release_ms) >= kIdleEvictMs) {
                it->second->evicted = true;
                to_destroy.push_back(std::move(it->second));
                it = app_entries_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& d : to_destroy) {
        destroy_entry_unlocked(std::move(d));
    }
}

void VkDevicePool::account_uid_vram(uint32_t uid, int64_t delta_bytes) noexcept {
    std::lock_guard lock(vram_mutex_);
    uint64_t& cur = uid_vram_[uid];
    if (delta_bytes >= 0) {
        const uint64_t add = static_cast<uint64_t>(delta_bytes);
        cur = (UINT64_MAX - cur < add) ? UINT64_MAX : (cur + add);
    } else {
        const uint64_t sub = static_cast<uint64_t>(-(delta_bytes + 1)) + 1ULL;
        if (sub >= cur) {
            uid_vram_.erase(uid);
        } else {
            cur -= sub;
        }
    }
}

uint64_t VkDevicePool::uid_vram_bytes(uint32_t uid) const noexcept {
    std::lock_guard lock(vram_mutex_);
    if (auto it = uid_vram_.find(uid); it != uid_vram_.end()) {
        return it->second;
    }
    return 0ULL;
}

uint32_t VkDevicePool::active_app_uid_device_count() const noexcept {
    std::lock_guard lock(mutex_);
    return static_cast<uint32_t>(app_entries_.size());
}

void VkDevicePool::wait_all_idle() noexcept {
    std::vector<std::shared_ptr<VkDevicePoolEntry>> snap;
    {
        std::lock_guard lock(mutex_);
        snap.reserve(app_entries_.size());
        for (const auto& [_, e] : app_entries_) {
            if (e) {
                snap.push_back(e);
            }
        }
    }
    if (cbs_.wait_idle) {
        for (auto& e : snap) {
            cbs_.wait_idle(*e);
        }
    }
}

void VkDevicePool::shutdown() noexcept {
    std::vector<std::shared_ptr<VkDevicePoolEntry>> to_destroy;
    std::shared_ptr<VkDevicePoolEntry> owned_sys;
    {
        std::lock_guard lock(mutex_);
        if (shut_down_) {
            return;
        }
        shut_down_ = true;
        for (auto& [_, e] : app_entries_) {
            if (e) {
                e->evicted = true;
                to_destroy.push_back(std::move(e));
            }
        }
        app_entries_.clear();
        if (!system_entry_external_ && system_entry_) {
            owned_sys = std::move(system_entry_);
        } else {
            system_entry_.reset();
        }
    }
    for (auto& d : to_destroy) {
        destroy_entry_unlocked(std::move(d));
    }
    if (owned_sys) {
        destroy_entry_unlocked(std::move(owned_sys));
    }
}

} // namespace qiv::gfx
