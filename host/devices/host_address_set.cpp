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

[[nodiscard]] std::optional<std::vector<uint32_t>> enumerate_win32_host_ipv4(std::string& err_out) {
    constexpr ULONG kMaxAdapterBufBytes = 16u * 1024u * 1024u;
    ULONG size = 16u * 1024u;
    std::vector<uint8_t> buf;
    ULONG rc = ERROR_BUFFER_OVERFLOW;

    for (int attempt = 0; attempt < 4 && rc == ERROR_BUFFER_OVERFLOW; ++attempt) {
        if (size == 0u || size > kMaxAdapterBufBytes) {
            err_out = "GetAdaptersAddresses requested out-of-bounds buffer size";
            return std::nullopt;
        }
        buf.resize(size);
        rc = ::GetAdaptersAddresses(
            AF_INET,
            GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER |
                GAA_FLAG_SKIP_FRIENDLY_NAME,
            nullptr,
            reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()),
            &size);
    }

    if (rc == ERROR_NO_DATA) {
        return std::vector<uint32_t>{};
    }
    if (rc != NO_ERROR) {
        char msg[96]{};
        std::snprintf(msg, sizeof(msg), "GetAdaptersAddresses failed (rc=%lu)", static_cast<unsigned long>(rc));
        err_out = msg;
        return std::nullopt;
    }

    std::vector<uint32_t> next;
    for (auto* adapter = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
         adapter != nullptr;
         adapter = adapter->Next) {
        for (auto* ua = adapter->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
            const sockaddr* sa = ua->Address.lpSockaddr;
            if (sa != nullptr && sa->sa_family == AF_INET) {
                const auto* sin = reinterpret_cast<const sockaddr_in*>(sa);
                next.push_back(ntohl(sin->sin_addr.s_addr));
            }
        }
    }
    return next;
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
    {
        SharedSrwGuard guard(lock_);
        enumerator_copy = enumerator_;
    }

    std::string err;
    auto result = enumerator_copy ? enumerator_copy(err) : enumerate_win32_host_ipv4(err);
    const auto now = std::chrono::steady_clock::now();

    if (!result.has_value()) {
        ExclusiveSrwGuard guard(lock_);
        last_error_ = err.empty() ? "host address enumeration failed" : std::move(err);
        last_refresh_ = now;
        dirty_.store(false, std::memory_order_release);
        return false;
    }

    sort_and_dedup(*result);
    {
        ExclusiveSrwGuard guard(lock_);
        addresses_ = std::move(*result);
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

void HostAddressSet::set_enumerator_for_test(EnumeratorFn enumerator) {
    ExclusiveSrwGuard guard(lock_);
    enumerator_ = std::move(enumerator);
}

} // namespace qiv::devices
