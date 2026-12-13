<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# W4: Host platform

**Branch:** `feat/phase-7a5-w4-host-platform`. **Issues:** #15, #18, #20. **Touches guest:** no.

Read section 9 of the design first. This wave depends only on W0. Pull it forward whenever another
wave is waiting for the owner. No story here needs an image rebuild.

`qiv_net.cpp` was not read in full for this plan, so the NAT stories describe behaviour and name
the symbols seen in `qiv_net.hpp`: `QivNetConfig`, `is_blocked_egress_ipv4`, `NatFlow`, `flows_`,
`handle_udp`, `handle_tcp`, `worker_loop`. Read the implementation before each story and correct the
file list in your commit message.

### S4.1 NAT: host addresses and a table-driven egress policy (#18)

**Files:** Create `host/devices/host_address_set.hpp` and `.cpp`. Modify `host/devices/qiv_net.hpp`
and `.cpp` (`is_blocked_egress_ipv4` and its callers). Test: `host/tests/test_qiv_net.cpp`.

**Why:** `QivNetConfig` blocks host loopback and private ranges. It does not block the host's own
interface addresses. A connection from the VMM to the host's LAN or public address reaches services
on the host itself, so a guest app can talk to anything the host listens on. Link-local addresses,
which include cloud metadata endpoints, are a second gap to check.

**Do:**

- [ ] Failing test first: the table test below. Today the host's own address is allowed.
- [ ] Make the policy one function over one table of ranges, with a test row for each range. Cover:
      this-network, loopback, link-local, multicast, reserved, broadcast, and the private and
      carrier-grade NAT ranges that follow `block_private_lan`.
- [ ] `HostAddressSet`: read the host's unicast IPv4 addresses with `GetAdaptersAddresses`. Refresh
      on address change (`NotifyUnicastIpAddressChange`), and every 30 seconds as a fallback.
- [ ] If the list cannot be read at start-up, the NAT does not start, and says why. If a refresh
      fails later, keep the previous list.
- [ ] The addresses the NAT serves itself (its gateway and its DNS address) are not egress. Keep
      them working.
- [ ] The check runs when a flow is created, on the destination address the guest asked for.

**Example (not compiled):**

```cpp
class HostAddressSet {
public:
    // False when the adapter list could not be read. The previous set stays in place.
    [[nodiscard]] bool refresh() {
        ULONG size = 16u * 1024u;
        std::vector<uint8_t> buf;
        ULONG rc = ERROR_BUFFER_OVERFLOW;
        for (int attempt = 0; attempt < 3 && rc == ERROR_BUFFER_OVERFLOW; ++attempt) {
            buf.resize(size);
            rc = ::GetAdaptersAddresses(
                AF_INET,
                GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER |
                    GAA_FLAG_SKIP_FRIENDLY_NAME,
                nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &size);
        }
        if (rc != NO_ERROR) {
            return false;
        }
        std::vector<uint32_t> next;
        for (auto* adapter = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
             adapter != nullptr; adapter = adapter->Next) {
            for (auto* ua = adapter->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
                const sockaddr* sa = ua->Address.lpSockaddr;
                if (sa != nullptr && sa->sa_family == AF_INET) {
                    next.push_back(ntohl(reinterpret_cast<const sockaddr_in*>(sa)->sin_addr.s_addr));
                }
            }
        }
        std::ranges::sort(next);
        std::lock_guard lock(mutex_);
        addresses_ = std::move(next);
        return true;
    }

    [[nodiscard]] bool contains(uint32_t ipv4_host_order) const {
        std::lock_guard lock(mutex_);
        return std::ranges::binary_search(addresses_, ipv4_host_order);
    }

    void set_for_test(std::vector<uint32_t> addresses);   // sorted

private:
    mutable std::mutex mutex_;
    std::vector<uint32_t> addresses_;
};

TEST_CASE("NAT egress policy is a table, and the host's own address is in it", "[devices][net][f12]") {
    HostAddressSet host;
    host.set_for_test({ipv4("203.0.113.7")});
    const QivNetConfig cfg{};                       // defaults
    struct Case { const char* ip; bool blocked; };
    const Case cases[] = {
        {"0.0.0.0", true},         {"127.0.0.1", true},   {"169.254.169.254", true},
        {"10.1.2.3", true},        {"172.16.0.1", true},  {"192.168.1.1", true},
        {"100.64.0.1", true},      {"224.0.0.251", true}, {"240.0.0.1", true},
        {"255.255.255.255", true}, {"203.0.113.7", true}, // the host itself
        {"203.0.113.8", false},    {"1.1.1.1", false},
    };
    for (const Case& c : cases) {
        CAPTURE(c.ip);
        REQUIRE(is_blocked_egress_ipv4(cfg, host, ipv4(c.ip)) == c.blocked);
    }
}
```

**Verify:** `qiv_host_tests.exe "[devices][net][f12]"`. Expected: every row passes, and the existing
network tests still pass.

**Done when:** the guest cannot open a flow to any address the host owns, and the policy has one
table and one test.

### S4.2 NAT: flow eviction and a connection budget (#18)

**Files:** Modify `host/devices/qiv_net.hpp` and `.cpp` (flow creation, `flows_`, `NatFlow`).
Test: `host/tests/test_qiv_net.cpp`.

**Why:** `max_nat_sockets` is 512 and nothing is ever evicted. Once the table is full, every new
flow is refused, so one app that opens 512 flows cuts every other app off the network. And nothing
limits how fast the guest can make the host open connections.

**Do:**

- [ ] Failing test first: fill the table from one source, then open one more flow. Today it is
      refused.
- [ ] The NAT cannot tell apps apart: it sees packets, not uids. So the guarantee is this: a new
      flow always gets a slot, taken from the least valuable flow.
- [ ] Victim order: closed or closing TCP, then idle UDP, then TCP that never completed its
      handshake, then active UDP, then established TCP. Inside a class, the least recently active
      flow goes first. `NatFlow` already has `last_active`.
- [ ] An evicted TCP flow gets a reset towards the guest, so the app sees an error and not a hang.
- [ ] A token bucket for new TCP flows and one for new UDP flows. Start at 64 per second with a
      burst of 256, and 256 per second with a burst of 512. On empty, drop the packet: the guest
      retries. Use an injected clock so the test does not sleep.
- [ ] Count evictions and budget drops, and expose the counters where the other NAT counters are.

**Example (not compiled):**

```cpp
enum class FlowClass : uint8_t { Closed, IdleUdp, EmbryonicTcp, ActiveUdp, EstablishedTcp };

// The victim is the least recently active flow of the lowest class. Never null for a full table.
[[nodiscard]] const NatFlow* pick_victim(std::span<const NatFlow> flows, TimePoint now) noexcept {
    const NatFlow* victim = nullptr;
    FlowClass victim_class = FlowClass::EstablishedTcp;
    for (const NatFlow& flow : flows) {
        const FlowClass c = classify(flow, now);          // idle means no packet for 30 seconds
        if (victim == nullptr || c < victim_class ||
            (c == victim_class && flow.last_active < victim->last_active)) {
            victim = &flow;
            victim_class = c;
        }
    }
    return victim;
}

class TokenBucket {
public:
    constexpr TokenBucket(uint32_t per_second, uint32_t burst) noexcept
        : rate_(per_second), cap_milli_(uint64_t{burst} * 1000u), milli_(uint64_t{burst} * 1000u) {}

    [[nodiscard]] bool take(TimePoint now) noexcept {
        if (now > last_) {
            const auto elapsed_ms = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(now - last_).count());
            milli_ = std::min(cap_milli_, milli_ + elapsed_ms * rate_);   // rate per second = milli-tokens per ms
            last_ = now;
        }
        if (milli_ < 1000u) {
            return false;
        }
        milli_ -= 1000u;
        return true;
    }

private:
    uint32_t rate_;
    uint64_t cap_milli_;
    uint64_t milli_;
    TimePoint last_{};
};
```

**Verify:** `qiv_host_tests.exe "[devices][net][f12]"`: with 1000 flows opened from one source port
range, a flow from another source is admitted, the victim is the class the order says, and the
bucket refuses the 257th connection inside one second and admits again after the clock moves.

**Done when:** a full table never refuses a new flow, and the rate of new flows is bounded.

### S4.3 NAT: connected UDP and DNS reply matching (#18)

**Files:** Modify `host/devices/qiv_net.cpp` (`handle_udp`, the DNS forwarder).
Test: `host/tests/test_qiv_net.cpp`.

**Why:** the NAT's UDP sockets are not connected, so the host accepts a datagram from any sender on
a flow's port and forwards it to the guest. Anyone who can reach that port can inject packets into a
guest flow, including forged DNS answers.

**Do:**

- [ ] Failing test first: a datagram from an address that is not the flow's peer arrives on the
      flow's socket. It must not reach the guest.
- [ ] Key UDP flows by guest address and port plus destination address and port, and `connect()`
      each socket to its destination. The stack then drops datagrams from anyone else.
- [ ] This makes the NAT symmetric: one guest port gets a different host port per destination.
      Client-server traffic is unaffected. Peer-to-peer hole punching falls back to relays. Say so
      in the networking documentation.
- [ ] DNS forwarder: use a connected socket per query or per resolver, pick a fresh random
      transaction id for the upstream query with the system random source, and accept an answer
      only when the sender, the id and the question match a query that is still open. Restore the
      guest's id on the way back. Drop everything else and count it.
- [ ] Bound the open-query table and expire entries after a few seconds.

**Example (not compiled):**

```cpp
struct PendingDnsQuery {
    uint16_t guest_txid = 0u;
    uint16_t upstream_txid = 0u;        // random per query, from the system random source
    uint16_t guest_port = 0u;
    uint32_t resolver_ip = 0u;
    std::array<uint8_t, 32> question_hash{};   // name, type and class of the question
    TimePoint sent_at{};
};

[[nodiscard]] bool dns_reply_matches(const PendingDnsQuery& q, uint32_t from_ip, uint16_t from_port,
                                     std::span<const uint8_t> reply) noexcept {
    if (from_ip != q.resolver_ip || from_port != 53u || reply.size() < 12u) {
        return false;
    }
    const uint16_t txid = static_cast<uint16_t>((reply[0] << 8) | reply[1]);
    const bool is_response = (reply[2] & 0x80u) != 0u;
    return is_response && txid == q.upstream_txid && question_hash_of(reply) == q.question_hash;
}
```

**Verify:** `qiv_host_tests.exe "[devices][net][f12]"`: the stray datagram is dropped, a DNS answer
with the wrong id, the wrong sender or a different question is dropped, and the right one reaches the
guest with the guest's id.

**Done when:** no datagram reaches the guest unless it comes from the peer the guest addressed.

### S4.4 NAT: host resolver, test knob out of production (#18)

**Decision:** D11.

**Files:** Modify `host/devices/qiv_net.hpp` and `.cpp` (`QivNetConfig::upstream_dns`,
`test_loopback_alias_ip`), the CMake files that define build options, the tests that use the alias.
Test: `host/tests/test_qiv_net.cpp`.

**Why:** DNS is pinned to 1.1.1.1. That fails behind a firewall or a VPN that blocks outside
resolvers, and it ignores the names the host's own network serves. `test_loopback_alias_ip` is a
field of the production configuration that maps an address to the host's loopback, which is exactly
what S4.1 forbids.

**Do:**

- [ ] Failing test first: with the fallback resolver unreachable and a host resolver configured, a
      query is answered.
- [ ] Resolver list: the IPv4 DNS servers of the interface that carries the default route, read
      with `GetAdaptersAddresses`. Refresh it together with `HostAddressSet`. Try them in order with
      a short timeout, then 1.1.1.1.
- [ ] The forwarder's own upstream traffic is not guest egress. A resolver on a private address is
      allowed for the forwarder and stays blocked for the guest.
- [ ] If the host has only IPv6 resolvers, use the fallback and log it once. IPv6 is item 3 of
      `FOLLOW-UPS.md`.
- [ ] Move `test_loopback_alias_ip` behind a build option that is off in release builds and on for
      `qiv_host_tests`. In a release build the field does not exist. If W2 already added a build
      option for test hooks, use that one.
- [ ] Add a check to CI that the release preset is configured with the option off.

**Example (not compiled):**

```cpp
struct QivNetConfig {
    bool block_host_loopback = true;
    bool block_private_lan = true;
    uint32_t max_nat_sockets = 512u;
    bool use_host_resolvers = true;                 // D11
    uint32_t fallback_dns = ipv4_literal(1, 1, 1, 1);
#if defined(QIV_ENABLE_TEST_HOOKS)
    uint32_t test_loopback_alias_ip = 0u;           // never present in a release build
#endif
};
```

**Verify:** `qiv_host_tests.exe "[devices][net][f12]"`. Build the release preset and show that the
symbol is absent: `Select-String -Path host\devices\*.cpp -Pattern test_loopback_alias_ip` finds it
only inside the guarded blocks, and the release configure log shows the option off.

**Done when:** DNS follows the host, and the alias cannot exist in a release build.

### S4.5 ADB: only authenticated sessions are protected (#20)

**Files:** Modify `host/devices/qiv_adb.hpp` and `.cpp` (`accept_pending_client`, the handling of
`client_has_used_streams`, the guest-to-host relay). Test: `host/tests/test_qiv_adb.cpp`.

**Why:** the bridge serves one client. `client_has_used_streams` is set as soon as the client sends
any header other than `CNXN` or `AUTH`, and `accept_pending_client` then refuses newcomers. A local
process can connect, send one stream command without ever authenticating, and keep the only slot.
The real `adb` is locked out until the VM restarts.

**Do:**

- [ ] Failing test first: a client that sends `OPEN` before the guest's `CNXN`, then a second client
      connects. Today the second client is refused.
- [ ] Only the guest's `adbd` can say that a client is authenticated: it sends `CNXN` to the client
      when the handshake is done. Parse the headers on the guest-to-host stream and switch the
      client to authenticated on the guest's `CNXN`.
- [ ] Before that, the client may send only `CNXN` and `AUTH`. Anything else drops the client.
- [ ] A newcomer replaces a client that is not authenticated and has held the slot for more than 5
      seconds. An authenticated client is not replaced, as today. No deadline is needed for a
      client that waits for the user to accept its key: it is only replaced when someone else wants
      the slot.
- [ ] Reset the state on every disconnect.
- [ ] Confirm that this transport never upgrades to TLS. If it did, the bridge could not see the
      guest's `CNXN`. Write down what you found.
- [ ] Limit of this fix, to state in the pull request: a process of the same Windows user that can
      read the user's ADB key can authenticate. That is outside what the bridge can decide.

**Example (not compiled):**

```cpp
inline constexpr uint32_t kAdbCnxn = 0x4e584e43u;   // "CNXN"
inline constexpr uint32_t kAdbAuth = 0x48545541u;   // "AUTH"
inline constexpr auto kUnauthenticatedGrace = std::chrono::seconds(5);

struct AdbClientPolicy {
    bool authenticated = false;
    TimePoint connected_at{};

    // Client to guest. False means drop the client.
    [[nodiscard]] bool client_may_send(uint32_t command) const noexcept {
        return authenticated || command == kAdbCnxn || command == kAdbAuth;
    }
    // Guest to client.
    void guest_sent(uint32_t command) noexcept {
        if (command == kAdbCnxn) {
            authenticated = true;
        }
    }
    // May a newly accepted connection take the slot?
    [[nodiscard]] bool may_be_replaced(TimePoint now) const noexcept {
        return !authenticated && (now - connected_at) >= kUnauthenticatedGrace;
    }
};

TEST_CASE("an unauthenticated ADB client cannot keep the slot", "[devices][adb][f14]") {
    AdbClientPolicy p{.authenticated = false, .connected_at = TimePoint{}};
    REQUIRE(p.client_may_send(kAdbCnxn));
    REQUIRE_FALSE(p.client_may_send(0x4e45504fu));            // "OPEN" before the handshake
    REQUIRE_FALSE(p.may_be_replaced(TimePoint{} + std::chrono::seconds(4)));
    REQUIRE(p.may_be_replaced(TimePoint{} + std::chrono::seconds(5)));
    p.guest_sent(kAdbCnxn);
    REQUIRE_FALSE(p.may_be_replaced(TimePoint{} + std::chrono::hours(1)));
    REQUIRE(p.client_may_send(0x4e45504fu));
}
```

**Verify:** `qiv_host_tests.exe "[devices][adb]"`, including the existing tests. On hardware, in
S4.8: a raw socket that sends `OPEN` is dropped, and `adb` connects afterwards.

**Done when:** only a client the guest authenticated can hold the slot against a newcomer.

### S4.6 Workers that cannot terminate the VMM (#20)

**Files:** Modify `host/devices/qiv_adb.cpp` and `host/devices/qiv_net.cpp` (`worker_loop`,
`handle_udp`, `handle_tcp`, and the thread entry points), `.clang-tidy` or a per-directory override.
Test: `host/tests/test_qiv_adb.cpp`, `host/tests/test_qiv_net.cpp`.

**Why:** `worker_loop`, `handle_udp` and `handle_tcp` are `noexcept` and allocate. One
`std::bad_alloc` or `std::system_error` inside them calls `std::terminate`, and the whole VMM and
the guest's unsaved state go with it. A device thread should lose its device, not the machine.

**Do:**

- [ ] Failing test first: a test-only fault point makes the worker throw. Today the test process
      terminates.
- [ ] The thread entry stays `noexcept` and contains the only `try`. Everything it calls may throw.
      Remove `noexcept` from helpers that allocate.
- [ ] On an exception: mark the device failed, close its sockets, log one line. That path must not
      allocate. The VM keeps running with that device down.
- [ ] Decide and document what a failed device does next: it stays down until the VM restarts.
      Restart logic is not part of this story.
- [ ] Turn on `bugprone-exception-escape` for `host/devices/`. Fix what it reports there. If it
      reports problems elsewhere, list them in the pull request. Do not widen this story.

**Example (not compiled):**

```cpp
void QivAdbDevice::worker_entry() noexcept {
    try {
        worker_loop();                    // may throw: allocation, system_error
    } catch (const std::exception& e) {
        fail_device(e.what());
    } catch (...) {
        fail_device("unknown exception");
    }
}

void QivAdbDevice::fail_device(const char* why) noexcept {
    // Runs when memory may be exhausted: no allocation, no formatting into std::string.
    failed_.store(true, std::memory_order_release);
    close_client_noexcept();
    log_literal("qiv_adb worker stopped", why);
}
```

**Verify:** `qiv_host_tests.exe "[devices][adb][f14],[devices][net][f14]"`: after the injected
throw the process is alive, the device reports failed, and the other device still passes its tests.
`.\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo` is clean with the new check on (per D15).

**Done when:** no exception in a device worker can end the process, and clang-tidy enforces it.

### S4.7 ANGLE: bundled, pinned, loaded from the exe folder (#15)

**Files:** Modify `host/gfx/angle_backend.cpp` (`build_angle_search_dirs`, the two
`LoadLibraryExW` calls), the host's `main` (default DLL directories), the CMake files (a
development option), `tools/package_release.ps1`. Create `third_party/angle/ANGLE_PINS.json`.
Test: `host/tests/test_angle_backend.cpp`.

**Why:** `build_angle_search_dirs` returns the exe folder, then the `QIV_ANGLE_DIR` environment
variable, then `J:\DevDrive\qiv-deps\stage\angle\bin`. The DLLs are loaded with
`LOAD_WITH_ALTERED_SEARCH_PATH`, whose search for dependencies still ends in the current directory
and `PATH`. Any process of the same user can point the variable at its own DLL, and
`package_release.ps1` copies ANGLE only when it happens to be present, so a package can ship without
it and fall through to those paths.

**Do:**

- [ ] Failing test first: with `QIV_ANGLE_DIR` set, a build without the development option returns
      exactly one search directory.
- [ ] Release builds search the exe folder only. `QIV_DEV_ANGLE_FALLBACK` stays `OFF` in the
      release preset; `QIV_ANGLE_DIR` works only when built with `QIV_DEV_ANGLE_FALLBACK=ON`.
      Delete the hard-coded drive path from the source.
- [ ] Add a CMake post-build copy of the staged ANGLE DLLs next to `qivplayer.exe` and
      `qiv_host_tests.exe`, from a directory given at configure time (e.g. a CMake cache path
      variable), skipped cleanly when unset.
- [ ] `tools/package_release.ps1` refuses a build tree that has `QIV_DEV_ANGLE_FALLBACK` set to
      `ON`.
- [ ] Load with an absolute path and
      `LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32`. Dependencies then come from
      ANGLE's folder or System32, never from the current directory or `PATH`.
- [ ] System libraries that are loaded by name (the Vulkan loader, Media Foundation) use
      `LOAD_LIBRARY_SEARCH_SYSTEM32`. Call `SetDefaultDllDirectories` early in `main`.
- [ ] `ANGLE_PINS.json`: the ANGLE commit, the build arguments, and the SHA-256 of every DLL that
      ships. Compute the hashes from the staged binaries on the workstation. If they are not there,
      stop and ask the owner. Do not invent hashes.
- [ ] `package_release.ps1` fails when a pinned file is missing or its hash differs, and puts
      ANGLE's licence text in the package.
- [ ] A missing ANGLE at start-up produces one clear error that names the folder that was searched.

**Example (not compiled):**

```cpp
[[nodiscard]] std::vector<std::filesystem::path> build_angle_search_dirs() {
    std::vector<std::filesystem::path> dirs;
    dirs.push_back(executable_dir());
#if defined(QIV_DEV_ANGLE_FALLBACK)
    if (const auto dev = read_env_w(L"QIV_ANGLE_DIR"); dev && std::filesystem::path(*dev).is_absolute()) {
        dirs.emplace_back(*dev);
    }
#endif
    return dirs;
}

[[nodiscard]] HMODULE load_angle_dll(const std::filesystem::path& dir, const wchar_t* name) noexcept {
    const std::filesystem::path full = dir / name;      // absolute: the flag below requires it
    return ::LoadLibraryExW(full.c_str(), nullptr,
                            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
}
```

```powershell
# tools/package_release.ps1
$pins = Get-Content -Raw (Join-Path $RepoRoot 'third_party\angle\ANGLE_PINS.json') | ConvertFrom-Json
foreach ($entry in $pins.files.PSObject.Properties) {
    $path = Join-Path $AngleDir $entry.Name
    if (-not (Test-Path -LiteralPath $path)) { throw "ANGLE file missing: $($entry.Name)" }
    $actual = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($actual -ne $entry.Value.ToLowerInvariant()) { throw "ANGLE hash mismatch: $($entry.Name)" }
    Copy-Item -LiteralPath $path -Destination $StageDir
}
```

**Verify:** `qiv_host_tests.exe "[gfx][angle][f10]"`. Run the packager with one ANGLE DLL renamed:
it must fail. Run it normally: the package contains the DLLs and the licence. The clean-machine run
is S6.4.

**Done when:** a release build cannot load ANGLE from anywhere but its own folder, and a package
without the pinned ANGLE cannot be made.

### S4.8 W4 gate (#15, #18, #20)

**Files:** Extend `host/tests/test_phase7a5_hw.cpp` with tests tagged `[phase7a5][hw][net]` and
`[phase7a5][hw][adb]`.

**Do:**

- [ ] Network: a listener on the host's own LAN address is not reachable from the guest. A public
      test address is. A name resolves. Use the project's isolated instance, never the owner's.
- [ ] ADB: a raw socket that sends a stream command before the handshake is dropped, and the test's
      private `adb` server connects afterwards.
- [ ] Run the three existing hardware gates. This wave changed no guest code, so the staged
      development image is still valid if it was built from a commit this branch contains. Show
      that, or mark the gates "not run".
- [ ] Idle CPU: the address refresh and the resolver refresh must not move it. Report the number.

**Verify (D16 W4 gate set: 3 core gates + wave-touched NAT/ADB/ANGLE/multi-window gates):**

```powershell
$env:QIV_REQUIRE_PHASE7A_HW = '1'
$env:QIV_REQUIRE_PHASE5_GAMING = '1'
$env:QIV_REQUIRE_PHASE6H_HW = '1'
$env:QIV_REQUIRE_PHASE6B_RELIABILITY = '1'
$env:QIV_REQUIRE_PHASE6F_HW = '1'
$env:QIV_REQUIRE_PHASE6G_HW = '1'
foreach ($filter in '[phase7a5][hw][net],[phase7a5][hw][adb]', '[phase7a][hw]', '[phase5][hw]', '[phase6h][gpu][hw]', '[phase6b][hw]', '[phase6f][identity][hw]', '[phase6g][multiwindow][hw]') {
    $slug = ($filter -replace '[^A-Za-z0-9]+', '_').Trim('_')
    .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe $filter -r console -r "junit::out=$env:TEMP\qiv-hw-$slug.xml"
}
```
Verify each JUnit report has `tests > 0`, `failures == 0`, `errors == 0` and `skipped == 0` (per the master plan command block).

**Done when:** the wave gate in the master plan passes on the wave head, the draft pull request has
the evidence table, and you have stopped for the owner.
