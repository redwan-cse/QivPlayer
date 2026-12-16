// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <WinSock2.h>
#include <Windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace qiv::devices {

// Tracks the Windows host's own unicast IPv4 interface addresses so the guest NAT
// can block guest-to-host egress (SSRF against services bound to host LAN/public IPs).
// Uses SRWLOCK for allocation-free, noexcept shared reads on the packet fast path.
class HostAddressSet {
public:
    using EnumeratorFn = std::function<std::optional<std::vector<uint32_t>>(std::string& err_out)>;
    static constexpr auto kFallbackRefreshInterval = std::chrono::seconds(30);

    HostAddressSet() noexcept = default;
    ~HostAddressSet();

    HostAddressSet(const HostAddressSet&) = delete;
    HostAddressSet& operator=(const HostAddressSet&) = delete;
    HostAddressSet(HostAddressSet&&) = delete;
    HostAddressSet& operator=(HostAddressSet&&) = delete;

    // Refreshes the address table from GetAdaptersAddresses (or test enumerator).
    // Returns false on error and preserves the previously stored address table.
    [[nodiscard]] bool refresh();

    // Refreshes when an OS unicast address-change callback marked the table dirty or
    // when kFallbackRefreshInterval has elapsed since the last refresh attempt.
    void refresh_if_needed(std::chrono::steady_clock::time_point now);

    // Registers NotifyUnicastIpAddressChange(AF_INET) for event-driven invalidation.
    void start_change_notifications() noexcept;
    void stop_change_notifications() noexcept;

    [[nodiscard]] bool contains(uint32_t ipv4_host_order) const noexcept;
    [[nodiscard]] std::vector<uint32_t> snapshot() const;
    [[nodiscard]] std::string last_error() const;

    // Deterministic unit-test hooks.
    void set_for_test(std::vector<uint32_t> addresses);
    void set_enumerator_for_test(EnumeratorFn enumerator);

private:
    static void WINAPI on_unicast_ip_change(
        PVOID caller_context,
        void* row,
        int notification_type) noexcept;

    mutable SRWLOCK lock_ = SRWLOCK_INIT;
    std::vector<uint32_t> addresses_;
    std::string last_error_;
    EnumeratorFn enumerator_;
    std::chrono::steady_clock::time_point last_refresh_{};
    std::atomic<bool> dirty_{false};
    HANDLE notify_handle_ = nullptr;
};

} // namespace qiv::devices
