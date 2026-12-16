// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "devices/host_address_set.hpp"

#include <WinSock2.h>
#include <WS2tcpip.h>
#include <iphlpapi.h>
#include <netioapi.h>

#include <algorithm>
#include <cstdio>

namespace qiv::devices {

namespace {

class SharedSrwGuard {
public:
    explicit SharedSrwGuard(SRWLOCK& lock) noexcept : lock_(lock) {
        AcquireSRWLockShared(&lock_);
    }
    ~SharedSrwGuard() noexcept {
        ReleaseSRWLockShared(&lock_);
    }
    SharedSrwGuard(const SharedSrwGuard&) = delete;
    SharedSrwGuard& operator=(const SharedSrwGuard&) = delete;

private:
    SRWLOCK& lock_;
};

class ExclusiveSrwGuard {
public:
    explicit ExclusiveSrwGuard(SRWLOCK& lock) noexcept : lock_(lock) {
        AcquireSRWLockExclusive(&lock_);
    }
    ~ExclusiveSrwGuard() noexcept {
        ReleaseSRWLockExclusive(&lock_);
    }
    ExclusiveSrwGuard(const ExclusiveSrwGuard&) = delete;
    ExclusiveSrwGuard& operator=(const ExclusiveSrwGuard&) = delete;

private:
    SRWLOCK& lock_;
};

void dedup_preserve_order(std::vector<uint32_t>& items) {
    std::vector<uint32_t> unique_items;
    unique_items.reserve(items.size());
    for (const uint32_t v : items) {
        if (v != 0u && std::ranges::find(unique_items, v) == unique_items.end()) {
            unique_items.push_back(v);
        }
    }
    items = std::move(unique_items);
}

[[nodiscard]] std::optional<HostNetworkInfo> enumerate_win32_host_network(std::string& err_out) {
    constexpr ULONG kMaxAdapterBufBytes = 16u * 1024u * 1024u;
    ULONG size = 32u * 1024u;
    std::vector<uint8_t> buf;
    ULONG rc = ERROR_BUFFER_OVERFLOW;

    for (int attempt = 0; attempt < 4 && rc == ERROR_BUFFER_OVERFLOW; ++attempt) {
        if (size == 0u || size > kMaxAdapterBufBytes) {
            err_out = "GetAdaptersAddresses requested out-of-bounds buffer size";
            return std::nullopt;
        }
        buf.resize(size);
        rc = ::GetAdaptersAddresses(
            AF_UNSPEC,
            GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_FRIENDLY_NAME,
            nullptr,
            reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()),
            &size);
    }

    if (rc == ERROR_NO_DATA) {
        return HostNetworkInfo{};
    }
    if (rc != NO_ERROR) {
        char msg[96]{};
        std::snprintf(msg, sizeof(msg), "GetAdaptersAddresses failed (rc=%lu)", static_cast<unsigned long>(rc));
        err_out = msg;
        return std::nullopt;
    }

    // Identify the interface carrying the IPv4 default route (1.1.1.1 / 0.0.0.0).
    DWORD default_if_index = 0u;
    sockaddr_in probe_dst{};
    probe_dst.sin_family = AF_INET;
    probe_dst.sin_addr.s_addr = htonl(0x01010101u);
    if (::GetBestInterfaceEx(reinterpret_cast<sockaddr*>(&probe_dst), &default_if_index) != NO_ERROR) {
        default_if_index = 0u;
    }

    HostNetworkInfo info{};
    std::vector<uint32_t> fallback_up_dns;
    bool saw_default_ipv6_dns = false;
    bool saw_any_ipv6_dns = false;

    for (auto* adapter = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
         adapter != nullptr;
         adapter = adapter->Next) {
        for (auto* ua = adapter->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
            const sockaddr* sa = ua->Address.lpSockaddr;
            if (sa != nullptr && sa->sa_family == AF_INET) {
                const auto* sin = reinterpret_cast<const sockaddr_in*>(sa);
                info.unicast_ipv4.push_back(ntohl(sin->sin_addr.s_addr));
            }
        }

        const bool is_default_iface = (default_if_index != 0u && adapter->IfIndex == default_if_index);
        const bool is_up_non_loopback =
            (adapter->OperStatus == IfOperStatusUp && adapter->IfType != IF_TYPE_SOFTWARE_LOOPBACK);
        for (auto* dns = adapter->FirstDnsServerAddress; dns != nullptr; dns = dns->Next) {
            const sockaddr* sa = dns->Address.lpSockaddr;
            if (sa == nullptr) {
                continue;
            }
            if (sa->sa_family == AF_INET) {
                const uint32_t ip = ntohl(reinterpret_cast<const sockaddr_in*>(sa)->sin_addr.s_addr);
                if (is_default_iface) {
                    info.dns_ipv4.push_back(ip);
                } else if (is_up_non_loopback) {
                    fallback_up_dns.push_back(ip);
                }
            } else if (sa->sa_family == AF_INET6) {
                if (is_default_iface) {
                    saw_default_ipv6_dns = true;
                } else if (is_up_non_loopback) {
                    saw_any_ipv6_dns = true;
                }
            }
        }
    }

    dedup_preserve_order(info.dns_ipv4);
    if (info.dns_ipv4.empty()) {
        dedup_preserve_order(fallback_up_dns);
        info.dns_ipv4 = std::move(fallback_up_dns);
    }
    info.ipv6_only_dns = info.dns_ipv4.empty() && (saw_default_ipv6_dns || saw_any_ipv6_dns);
    return info;
}

void sort_and_dedup(std::vector<uint32_t>& addrs) {
    std::ranges::sort(addrs);
    const auto dup = std::ranges::unique(addrs);
    addrs.erase(dup.begin(), dup.end());
}

} // namespace

HostAddressSet::~HostAddressSet() {
    stop_change_notifications();
}

void WINAPI HostAddressSet::on_unicast_ip_change(
    PVOID caller_context,
    void* /*row*/,
    int /*notification_type*/) noexcept {
    if (caller_context != nullptr) {
        auto* self = static_cast<HostAddressSet*>(caller_context);
        self->dirty_.store(true, std::memory_order_release);
    }
}

void HostAddressSet::start_change_notifications() noexcept {
    if (notify_handle_ != nullptr) {
        return;
    }
    using CallbackT = PUNICAST_IPADDRESS_CHANGE_CALLBACK;
    HANDLE handle = nullptr;
    const NETIO_STATUS st = ::NotifyUnicastIpAddressChange(
        AF_INET,
        reinterpret_cast<CallbackT>(&HostAddressSet::on_unicast_ip_change),
        this,
        FALSE,
        &handle);
    if (st == NO_ERROR && handle != nullptr) {
        notify_handle_ = handle;
    }
}

void HostAddressSet::stop_change_notifications() noexcept {
    if (notify_handle_ != nullptr) {
        (void)::CancelMibChangeNotify2(notify_handle_);
        notify_handle_ = nullptr;
    }
}

bool HostAddressSet::refresh() {
    EnumeratorFn enumerator_copy;
    NetworkEnumeratorFn net_enumerator_copy;
    {
        SharedSrwGuard guard(lock_);
        enumerator_copy = enumerator_;
        net_enumerator_copy = network_enumerator_;
    }

    std::string err;
    std::optional<HostNetworkInfo> result;
    if (net_enumerator_copy) {
        result = net_enumerator_copy(err);
    } else if (enumerator_copy) {
        if (auto addrs = enumerator_copy(err); addrs.has_value()) {
            HostNetworkInfo info{};
            info.unicast_ipv4 = std::move(*addrs);
            result = std::move(info);
        }
    } else {
        result = enumerate_win32_host_network(err);
    }
    const auto now = std::chrono::steady_clock::now();

    if (!result.has_value()) {
        ExclusiveSrwGuard guard(lock_);
        last_error_ = err.empty() ? "host address enumeration failed" : std::move(err);
        last_refresh_ = now;
        dirty_.store(false, std::memory_order_release);
        return false;
    }

    sort_and_dedup(result->unicast_ipv4);
    dedup_preserve_order(result->dns_ipv4);
    {
        ExclusiveSrwGuard guard(lock_);
        addresses_ = std::move(result->unicast_ipv4);
        dns_resolvers_ = std::move(result->dns_ipv4);
        ipv6_only_dns_ = result->ipv6_only_dns;
        last_error_.clear();
        last_refresh_ = now;
    }
    dirty_.store(false, std::memory_order_release);
    return true;
}

void HostAddressSet::refresh_if_needed(std::chrono::steady_clock::time_point now) {
    bool need = dirty_.load(std::memory_order_acquire);
    if (!need) {
        SharedSrwGuard guard(lock_);
        if (last_refresh_.time_since_epoch().count() == 0 ||
            (now >= last_refresh_ && (now - last_refresh_) >= kFallbackRefreshInterval)) {
            need = true;
        }
    }
    if (need) {
        (void)refresh();
    }
}

bool HostAddressSet::contains(uint32_t ipv4_host_order) const noexcept {
    SharedSrwGuard guard(lock_);
    return std::ranges::binary_search(addresses_, ipv4_host_order);
}

std::vector<uint32_t> HostAddressSet::snapshot() const {
    SharedSrwGuard guard(lock_);
    return addresses_;
}

std::vector<uint32_t> HostAddressSet::dns_resolvers() const {
    SharedSrwGuard guard(lock_);
    return dns_resolvers_;
}

bool HostAddressSet::ipv6_only_dns() const noexcept {
    SharedSrwGuard guard(lock_);
    return ipv6_only_dns_;
}

std::string HostAddressSet::last_error() const {
    SharedSrwGuard guard(lock_);
    return last_error_;
}

void HostAddressSet::set_for_test(std::vector<uint32_t> addresses) {
    sort_and_dedup(addresses);
    ExclusiveSrwGuard guard(lock_);
    addresses_ = std::move(addresses);
    last_error_.clear();
    last_refresh_ = std::chrono::steady_clock::now();
    dirty_.store(false, std::memory_order_release);
}

void HostAddressSet::set_resolvers_for_test(std::vector<uint32_t> resolvers, bool ipv6_only) {
    dedup_preserve_order(resolvers);
    ExclusiveSrwGuard guard(lock_);
    dns_resolvers_ = std::move(resolvers);
    ipv6_only_dns_ = ipv6_only;
}

void HostAddressSet::set_enumerator_for_test(EnumeratorFn enumerator) {
    ExclusiveSrwGuard guard(lock_);
    enumerator_ = std::move(enumerator);
}

void HostAddressSet::set_network_enumerator_for_test(NetworkEnumeratorFn enumerator) {
    ExclusiveSrwGuard guard(lock_);
    network_enumerator_ = std::move(enumerator);
}

} // namespace qiv::devices
