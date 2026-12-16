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

struct HostNetworkInfo {
    std::vector<uint32_t> unicast_ipv4;
    std::vector<uint32_t> dns_ipv4;
    bool ipv6_only_dns = false;
};

// Tracks the Windows host's own unicast IPv4 interface addresses and default-route IPv4
// DNS resolvers so the guest NAT blocks guest-to-host egress while forwarding DNS via the
// host's resolver list (D11). Uses SRWLOCK for allocation-free, noexcept shared reads.
class HostAddressSet {
public:
    using EnumeratorFn = std::function<std::optional<std::vector<uint32_t>>(std::string& err_out)>;
    using NetworkEnumeratorFn = std::function<std::optional<HostNetworkInfo>(std::string& err_out)>;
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
    [[nodiscard]] std::vector<uint32_t> dns_resolvers() const;
    [[nodiscard]] bool ipv6_only_dns() const noexcept;
    [[nodiscard]] std::string last_error() const;

    // Deterministic unit-test hooks.
    void set_for_test(std::vector<uint32_t> addresses);
    void set_resolvers_for_test(std::vector<uint32_t> resolvers, bool ipv6_only = false);
    void set_enumerator_for_test(EnumeratorFn enumerator);
    void set_network_enumerator_for_test(NetworkEnumeratorFn enumerator);

private:
    static void WINAPI on_unicast_ip_change(
        PVOID caller_context,
        void* row,
        int notification_type) noexcept;

    mutable SRWLOCK lock_ = SRWLOCK_INIT;
    std::vector<uint32_t> addresses_;
    std::vector<uint32_t> dns_resolvers_;
    bool ipv6_only_dns_ = false;
    std::string last_error_;
    EnumeratorFn enumerator_;
    NetworkEnumeratorFn network_enumerator_;
    std::chrono::steady_clock::time_point last_refresh_{};
    std::atomic<bool> dirty_{false};
    HANDLE notify_handle_ = nullptr;
};

} // namespace qiv::devices
