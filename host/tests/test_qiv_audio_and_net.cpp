// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_audio_abi.h>
#include <qiv/abi/qiv_net_abi.h>
#include <qiv/abi/qiv_ring.h>
#include "devices/device_set.hpp"
#include "devices/qiv_audio.hpp"
#include "devices/qiv_net.hpp"
#include "vmm/ioapic.hpp"
#include "vmm/qiv_bus.hpp"
#include "vmm/vm.hpp"
#include "vmm/whpx_partition.hpp"

#include <Windows.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace {

uint64_t filetime_to_u64(const FILETIME& ft) noexcept {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | static_cast<uint64_t>(ft.dwLowDateTime);
}

double measure_process_cpu_percent(std::chrono::milliseconds window) {
    FILETIME c0{}, e0{}, k0{}, u0{};
    FILETIME c1{}, e1{}, k1{}, u1{};
    const HANDLE self = GetCurrentProcess();
    (void)GetProcessTimes(self, &c0, &e0, &k0, &u0);
    const auto t0 = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(window);
    const auto t1 = std::chrono::steady_clock::now();
    (void)GetProcessTimes(self, &c1, &e1, &k1, &u1);
    const uint64_t proc_100ns = (filetime_to_u64(k1) - filetime_to_u64(k0)) +
                                (filetime_to_u64(u1) - filetime_to_u64(u0));
    const double wall_100ns = std::chrono::duration<double>(t1 - t0).count() * 1e7;
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const double cpus = static_cast<double>(si.dwNumberOfProcessors > 0 ? si.dwNumberOfProcessors : 1u);
    return (wall_100ns > 0.0) ? (100.0 * static_cast<double>(proc_100ns) / (wall_100ns * cpus)) : 0.0;
}

uint16_t ipv4_checksum(std::span<const uint8_t> hdr) noexcept {
    uint32_t sum = 0u;
    for (size_t i = 0u; i + 1u < hdr.size(); i += 2u) {
        sum += (static_cast<uint32_t>(hdr[i]) << 8) | hdr[i + 1u];
    }
    while ((sum >> 16) != 0u) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    return static_cast<uint16_t>(~sum & 0xFFFFu);
}

std::vector<uint8_t> build_ipv4_udp_eth_frame(uint32_t src_ip, uint32_t dst_ip, uint16_t src_port, uint16_t dst_port) {
    std::vector<uint8_t> f(14u + 20u + 8u + 4u, 0u);
    // Eth header: dst gateway MAC 52:54:00:12:34:02, src guest MAC 52:54:00:12:34:15, EtherType IPv4 (0x0800)
    f[0] = 0x52u; f[1] = 0x54u; f[2] = 0x00u; f[3] = 0x12u; f[4] = 0x34u; f[5] = 0x02u;
    f[6] = 0x52u; f[7] = 0x54u; f[8] = 0x00u; f[9] = 0x12u; f[10] = 0x34u; f[11] = 0x15u;
    f[12] = 0x08u; f[13] = 0x00u;
    // IPv4 header
    f[14] = 0x45u;
    const uint16_t total_len = 20u + 8u + 4u;
    f[16] = static_cast<uint8_t>(total_len >> 8);
    f[17] = static_cast<uint8_t>(total_len & 0xFFu);
    f[22] = 64u;
    f[23] = 17u; // UDP
    f[26] = static_cast<uint8_t>((src_ip >> 24) & 0xFFu);
    f[27] = static_cast<uint8_t>((src_ip >> 16) & 0xFFu);
    f[28] = static_cast<uint8_t>((src_ip >> 8) & 0xFFu);
    f[29] = static_cast<uint8_t>(src_ip & 0xFFu);
    f[30] = static_cast<uint8_t>((dst_ip >> 24) & 0xFFu);
    f[31] = static_cast<uint8_t>((dst_ip >> 16) & 0xFFu);
    f[32] = static_cast<uint8_t>((dst_ip >> 8) & 0xFFu);
    f[33] = static_cast<uint8_t>(dst_ip & 0xFFu);
    const uint16_t csum = ipv4_checksum(std::span<const uint8_t>(f.data() + 14u, 20u));
    f[24] = static_cast<uint8_t>(csum >> 8);
    f[25] = static_cast<uint8_t>(csum & 0xFFu);
    // UDP header
    f[34] = static_cast<uint8_t>(src_port >> 8);
    f[35] = static_cast<uint8_t>(src_port & 0xFFu);
    f[36] = static_cast<uint8_t>(dst_port >> 8);
    f[37] = static_cast<uint8_t>(dst_port & 0xFFu);
    f[38] = 0u; f[39] = 12u;
    f[42] = 'Q'; f[43] = 'I'; f[44] = 'V'; f[45] = '!';
    return f;
}

} // namespace

TEST_CASE("QivAudio period selection prefers low-latency IAudioClient3 minimum with 10ms fallback", "[audio]") {
    REQUIRE(qiv::devices::select_audio_period_frames(128u, 480u, true) == 128u);
    REQUIRE(qiv::devices::select_audio_period_frames(128u, 480u, false) == 480u);
    REQUIRE(qiv::devices::select_audio_period_frames(0u, 480u, true) == 480u);
    REQUIRE(qiv::devices::select_audio_period_frames(0u, 0u, true) == 480u);
}

TEST_CASE("QivNet SSRF filter blocks host loopback/link-local and validates malformed packets", "[net]") {
    // Review Focus #2: Host loopback (127.0.0.0/8), link-local (169.254.0.0/16), 0/8, multicast MUST be blocked.
    REQUIRE(qiv::devices::is_blocked_egress_ipv4(0x7F000001u /*127.0.0.1*/, true));
    REQUIRE(qiv::devices::is_blocked_egress_ipv4(0x7F010203u /*127.1.2.3*/, true));
    REQUIRE(qiv::devices::is_blocked_egress_ipv4(0xA9FEA9FEu /*169.254.169.254*/, true));
    REQUIRE(qiv::devices::is_blocked_egress_ipv4(0x00000001u /*0.0.0.1*/, true));
    REQUIRE(qiv::devices::is_blocked_egress_ipv4(0xE00000FB /*224.0.0.251*/, true));

    // Normal public unicast IPs pass cleanly.
    REQUIRE_FALSE(qiv::devices::is_blocked_egress_ipv4(0x01010101u /*1.1.1.1*/, true));
    REQUIRE_FALSE(qiv::devices::is_blocked_egress_ipv4(0x08080808u /*8.8.8.8*/, true));

    // Validate packet inspection helper on truncated vs valid SSRF frames.
    std::vector<uint8_t> truncated(10u, 0u);
    REQUIRE(qiv::devices::classify_guest_eth_frame(truncated) == qiv::devices::EthFrameClass::Malformed);

    // IPv4 fragments (MF bit or non-zero fragment offset) MUST be rejected before L4 parsing.
    auto frag_frame = build_ipv4_udp_eth_frame(0x0A00020Fu, 0x01010101u, 12345u, 53u);
    frag_frame[20] = 0x20u; // MF bit set
    REQUIRE(qiv::devices::classify_guest_eth_frame(frag_frame) == qiv::devices::EthFrameClass::Unsupported);

    // IPv4 total_len shorter than L4 header MUST be rejected even when Ethernet trailer padding exists.
    auto padded_short = build_ipv4_udp_eth_frame(0x0A00020Fu, 0x01010101u, 12345u, 53u);
    padded_short[16] = 0u;
    padded_short[17] = 24u; // IHL=20 + only 4 bytes (< 8 byte UDP header), despite 46-byte Eth frame
    REQUIRE(qiv::devices::classify_guest_eth_frame(padded_short) == qiv::devices::EthFrameClass::Malformed);

    const auto ssrf_frame = build_ipv4_udp_eth_frame(0x0A00020Fu, 0x7F000001u, 12345u, 5555u);
    REQUIRE(qiv::devices::classify_guest_eth_frame(ssrf_frame) == qiv::devices::EthFrameClass::BlockedSsrf);

    const auto pub_frame = build_ipv4_udp_eth_frame(0x0A00020Fu, 0x01010101u, 12345u, 53u);
    REQUIRE(qiv::devices::classify_guest_eth_frame(pub_frame) == qiv::devices::EthFrameClass::Ipv4Udp);
}

TEST_CASE("QivNetDevice propagates per-instance custom guest_mac into QivNetControlPage", "[net][hw]") {
    qiv::vmm::PartitionConfig pcfg{};
    pcfg.vcpu_count = 1;
    auto part_res = qiv::vmm::WhpxPartition::create(pcfg);
    REQUIRE(part_res.has_value());
    auto ioapic = std::make_unique<qiv::vmm::VirtualIoApic>(*part_res);
    auto bus_res = qiv::vmm::QivBus::create(*part_res, ioapic.get());
    REQUIRE(bus_res.has_value());

    qiv::devices::QivNetConfig ncfg{};
    ncfg.guest_mac = {0x02u, 0xAAu, 0xBBu, 0xCCu, 0xDDu, 0x42u};
    auto dev_res = qiv::devices::QivNetDevice::create(*bus_res, ncfg);
    REQUIRE(dev_res.has_value());
    auto dev = std::move(*dev_res);
    REQUIRE(dev->guest_mac() == ncfg.guest_mac);
}

TEST_CASE("Live Linux 6.1 qiv_audio drains PCM and qiv_net handles ARP/ICMP/SSRF at <1% idle CPU", "[audio][net][hw]") {
    const std::filesystem::path root(QIV_SOURCE_DIR);
    const auto bzimage = root / "build" / "guest" / "bzImage";
    const auto initramfs = root / "build" / "guest" / "initramfs.cpio.gz";
    REQUIRE(std::filesystem::exists(bzimage));
    REQUIRE(std::filesystem::exists(initramfs));

    std::mutex serial_mu;
    std::string serial_log;
    qiv::vmm::VmConfig vcfg{};
    vcfg.bzimage_path = bzimage;
    vcfg.initramfs_path = initramfs;
    vcfg.cmdline = "console=ttyS0,115200 earlycon=uart8250,io,0x3f8 acpi=force panic=-1 quiet";
    vcfg.vcpu_count = 2;
    vcfg.initial_ram_bytes = 256ULL << 20;
    vcfg.max_ram_bytes = 256ULL << 20;
    vcfg.serial_tx_cb = [&](uint8_t ch) {
        std::lock_guard lock(serial_mu);
        serial_log.push_back(static_cast<char>(ch));
    };

    auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    qiv::devices::DeviceSetConfig dcfg{};
    dcfg.enable_audio = true;
    dcfg.audio_enable_wasapi = false; // Use deterministic silent sink in automated test
    dcfg.enable_net = true;
    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);
    REQUIRE(devices->audio_device() != nullptr);
    REQUIRE(devices->net_device() != nullptr);

    devices->start();
    vm->start();

    auto wait_for_serial = [&](const std::string& needle, int timeout_ms) -> bool {
        const auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < dl) {
            {
                std::lock_guard lock(serial_mu);
                if (serial_log.find(needle) != std::string::npos) {
                    return true;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        return false;
    };

    auto send_cmd = [&](const std::string& cmd) {
        const std::string line = cmd + "\n";
        vm->send_serial_input(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(line.data()), line.size()));
    };

    REQUIRE(wait_for_serial("QIV_PHASE1_READY", 5000));
    REQUIRE(devices->audio_device()->is_guest_ready());
    REQUIRE(devices->net_device()->is_guest_ready());

    // 1. Write 4800 stereo S16 frames (100 ms = 19200 bytes) to /dev/qiv_audio and verify host drained it.
    send_cmd("test -c /dev/qiv_audio && dd if=/dev/zero of=/dev/qiv_audio bs=4800 count=4 2>/dev/null && printf 'AUD_%s\\n' OK || printf 'AUD_%s\\n' FAIL");
    REQUIRE(wait_for_serial("AUD_OK", 4000));
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    REQUIRE(devices->audio_device()->frames_played() >= 4800u);

    // 2. Bring up eth0 with guest IP 10.0.2.15/24, ping gateway 10.0.2.2 (exercises ARP + ICMP reply).
    send_cmd("ip addr add 10.0.2.15/24 dev eth0 && ip link set eth0 up && ip route add default via 10.0.2.2 && ping -c 2 -W 2 10.0.2.2 >/dev/null && printf 'NET_GW_%s\\n' OK || printf 'NET_GW_%s\\n' FAIL");
    REQUIRE(wait_for_serial("NET_GW_OK", 5000));

    // 3. Review Focus #2: Attempt to reach host link-local metadata IP 169.254.169.254 via eth0 -> MUST be blocked by SSRF filter!
    send_cmd("ping -c 1 -W 1 169.254.169.254 >/dev/null 2>&1; printf 'SSRF_%s\\n' DONE");
    REQUIRE(wait_for_serial("SSRF_DONE", 3000));
    REQUIRE(devices->net_device()->dropped_ssrf_packets() >= 1u);

    // 4. Verify < 1.0% idle host CPU and 0 HLT exits once audio is closed and net is idle.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const double idle_cpu = measure_process_cpu_percent(std::chrono::milliseconds(1000));
    INFO("audio+net idle_cpu_pct=" << idle_cpu);
    REQUIRE(idle_cpu < 1.0);

    vm->request_stop();
    vm->join();
    REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);
    devices->stop();
}

TEST_CASE("Live Linux 6.1 virt_wifi exposes cmdline SSID and routes ICMP over wlan0 at <1% idle CPU", "[wifi][hw]") {
    const std::filesystem::path root(QIV_SOURCE_DIR);
    const auto bzimage = root / "build" / "guest" / "bzImage";
    const auto initramfs = root / "build" / "guest" / "initramfs.cpio.gz";
    REQUIRE(std::filesystem::exists(bzimage));
    REQUIRE(std::filesystem::exists(initramfs));

    std::mutex serial_mu;
    std::string serial_log;
    qiv::vmm::VmConfig vcfg{};
    vcfg.bzimage_path = bzimage;
    vcfg.initramfs_path = initramfs;
    vcfg.cmdline =
        "console=ttyS0,115200 earlycon=uart8250,io,0x3f8 acpi=force panic=-1 quiet "
        "virt_wifi.ssid=Tenda_092f08c1f0ea";
    vcfg.vcpu_count = 2;
    vcfg.initial_ram_bytes = 256ULL << 20;
    vcfg.max_ram_bytes = 256ULL << 20;
    vcfg.serial_tx_cb = [&](uint8_t ch) {
        std::lock_guard lock(serial_mu);
        serial_log.push_back(static_cast<char>(ch));
    };

    auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    qiv::devices::DeviceSetConfig dcfg{};
    dcfg.enable_net = true;
    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);
    REQUIRE(devices->net_device() != nullptr);

    devices->start();
    vm->start();

    auto wait_for_serial = [&](const std::string& needle, int timeout_ms) -> bool {
        const auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < dl) {
            {
                std::lock_guard lock(serial_mu);
                if (serial_log.find(needle) != std::string::npos) {
                    return true;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        return false;
    };

    auto send_cmd = [&](const std::string& cmd) {
        const std::string line = cmd + "\n";
        vm->send_serial_input(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(line.data()), line.size()));
    };

    REQUIRE(wait_for_serial("QIV_PHASE1_READY", 5000));
    REQUIRE(devices->net_device()->is_guest_ready());

    // 1. Verify /sys/module/virt_wifi/parameters/ssid matches cmdline override.
    send_cmd("printf 'VW_SSID=%s\\n' \"$(cat /sys/module/virt_wifi/parameters/ssid 2>/dev/null)\"");
    REQUIRE(wait_for_serial("VW_SSID=Tenda_092f08c1f0ea", 3000));

    // 2. Rename eth0 -> buried_eth0, attach virt_wifi wlan0, connect via nl80211 to cmdline SSID, and ping gateway 10.0.2.2.
    send_cmd(
        "/sbin/ip link set eth0 down && /sbin/ip link set eth0 name buried_eth0 && "
        "/sbin/ip link add link buried_eth0 name wlan0 type virt_wifi && "
        "test -d /sys/class/net/wlan0/wireless && "
        "/sbin/ip link set buried_eth0 up && /sbin/ip link set wlan0 up && "
        "/bin/qiv_wifi_connect wlan0 Tenda_092f08c1f0ea && echo WIFI_CONN_SENT");
    {
        const bool sent = wait_for_serial("WIFI_CONN_SENT", 5000);
        std::lock_guard lock(serial_mu);
        INFO("wifi_serial=" << serial_log);
        REQUIRE(sent);
    }
    send_cmd(
        "for i in 1 2 3 4 5 6 7 8; do [ \"$(cat /sys/class/net/wlan0/carrier 2>/dev/null)\" = \"1\" ] && break; sleep 1; done && "
        "/sbin/ip addr add 10.0.2.15/24 dev wlan0 && /sbin/ip route add default via 10.0.2.2 && "
        "ping -c 2 -W 2 10.0.2.2 >/dev/null && printf 'WIFI_GW_%s\\n' OK || printf 'WIFI_GW_%s\\n' FAIL");
    const bool wifi_gw_ok = wait_for_serial("WIFI_GW_OK", 15000);
    {
        std::lock_guard lock(serial_mu);
        INFO("wifi_serial=" << serial_log);
        REQUIRE(wifi_gw_ok);
    }

    // 3. Verify < 1.0% idle host CPU and 0 HLT exits.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const double idle_cpu = measure_process_cpu_percent(std::chrono::milliseconds(1000));
    INFO("virt_wifi idle_cpu_pct=" << idle_cpu);
    REQUIRE(idle_cpu < 1.0);

    vm->request_stop();
    vm->join();
    REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);
    devices->stop();
}
