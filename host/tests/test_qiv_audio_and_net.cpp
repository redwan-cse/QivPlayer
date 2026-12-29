// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_audio_abi.h>
#include <qiv/abi/qiv_net_abi.h>
#include <qiv/abi/qiv_ring.h>
#include "devices/device_set.hpp"
#include "devices/qiv_audio.hpp"
#include "devices/qiv_net.hpp"
#include "devices/qiv_net_tcp.hpp"
#include "vmm/ioapic.hpp"
#include "vmm/qiv_bus.hpp"
#include "vmm/vm.hpp"
#include "vmm/whpx_partition.hpp"

#include <WinSock2.h>
#include <WS2tcpip.h>
#include <Windows.h>
#include <bcrypt.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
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

    // WASAPI write planner must NEVER inject mid-stream silence gaps when guest frames < avail.
    {
        // Buffer=960, padding=0, period=480, guest has 480 frames -> write only 480 real frames, 0 silence.
        const auto p = qiv::devices::plan_wasapi_write(960u, 0u, 480u, 480u, 4096u);
        REQUIRE(p.pcm_frames == 480u);
        REQUIRE(p.silent_frames == 0u);
    }
    {
        // Buffer=960, padding=480 (>= period), guest has 0 frames -> wait (write 0, do not pad silence).
        const auto p = qiv::devices::plan_wasapi_write(960u, 480u, 480u, 0u, 4096u);
        REQUIRE(p.pcm_frames == 0u);
        REQUIRE(p.silent_frames == 0u);
    }
    {
        // Buffer=960, padding=0 (< period), guest has 0 frames -> imminent underrun, pad 1 period of silence.
        const auto p = qiv::devices::plan_wasapi_write(960u, 0u, 480u, 0u, 4096u);
        REQUIRE(p.pcm_frames == 0u);
        REQUIRE(p.silent_frames == 480u);
    }
    {
        // Buffer=960, padding=100, avail=860, guest has 2000 frames -> write capped at avail=860.
        const auto p = qiv::devices::plan_wasapi_write(960u, 100u, 480u, 2000u, 4096u);
        REQUIRE(p.pcm_frames == 860u);
        REQUIRE(p.silent_frames == 0u);
    }

    // Native WASAPI mix format check accepts 48kHz float32 or 16-bit int, rejects 44.1kHz or 24/32-bit int.
    REQUIRE(qiv::devices::is_native_wasapi_mix_format(48000u, 2u, 32u, true));
    REQUIRE(qiv::devices::is_native_wasapi_mix_format(48000u, 2u, 16u, false));
    REQUIRE_FALSE(qiv::devices::is_native_wasapi_mix_format(44100u, 2u, 32u, true));
    REQUIRE_FALSE(qiv::devices::is_native_wasapi_mix_format(48000u, 2u, 24u, false));
    REQUIRE_FALSE(qiv::devices::is_native_wasapi_mix_format(48000u, 2u, 32u, false));
}

TEST_CASE("QivAudioDevice supports booting muted via initial_muted and live unmuting without disabling WASAPI", "[audio][hw]") {
    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 2});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);
    qiv::vmm::VirtualIoApic ioapic(part);
    auto bus_res = qiv::vmm::QivBus::create(part, &ioapic);
    REQUIRE(bus_res.has_value());
    auto& bus = *bus_res;

    qiv::devices::QivAudioConfig cfg{};
    cfg.enable_wasapi = true;
    cfg.initial_muted = true;
    auto dev_res = qiv::devices::QivAudioDevice::create(bus, cfg);
    REQUIRE(dev_res.has_value());
    auto& dev = *dev_res;

    REQUIRE(dev->is_muted());
    dev->set_muted(false);
    REQUIRE_FALSE(dev->is_muted());
    dev->set_muted(true);
    REQUIRE(dev->is_muted());
}

TEST_CASE("convert_capture_pcm_to_48k_s16le handles float32/int16, mono/stereo, 44.1k->48k resample, silence flag and invalid inputs", "[audio]") {
    using qiv::devices::convert_capture_pcm_to_48k_s16le;
    std::vector<int16_t> out;

    // 1. Mono float32 @ 48 kHz -> stereo S16_LE without clipping.
    std::array<float, 4> mono_f32{0.0f, 0.5f, -0.5f, 1.5f};
    const size_t n1 = convert_capture_pcm_to_48k_s16le(
        std::as_bytes(std::span<const float>(mono_f32)), 48000u, 1u, 32u, true, false, out);
    REQUIRE(n1 == 4u);
    REQUIRE(out.size() == 8u);
    REQUIRE(out[0] == 0);
    REQUIRE(out[1] == 0);
    REQUIRE(out[2] == out[3]);
    REQUIRE(out[2] > 16000);
    REQUIRE(out[4] < -16000);
    REQUIRE(out[6] == 32767);

    // 2. Stereo int16 @ 44.1 kHz -> 48 kHz resampled expected frame count.
    std::vector<int16_t> stereo_44k(441u * 2u, 12000);
    const size_t n2 = convert_capture_pcm_to_48k_s16le(
        std::as_bytes(std::span<const int16_t>(stereo_44k)), 44100u, 2u, 16u, false, false, out);
    REQUIRE(n2 == 480u);
    REQUIRE(out.size() == 960u);
    REQUIRE(out[0] > 11000);

    // 3. Silent flag emits exact zeros with expected frame count.
    const size_t n3 = convert_capture_pcm_to_48k_s16le(
        std::as_bytes(std::span<const float>(mono_f32)), 48000u, 1u, 32u, true, true, out);
    REQUIRE(n3 == 4u);
    for (int16_t s : out) {
        REQUIRE(s == 0);
    }

    // 4. Invalid format parameters fail closed with 0 frames.
    REQUIRE(convert_capture_pcm_to_48k_s16le(
        std::as_bytes(std::span<const float>(mono_f32)), 0u, 1u, 32u, true, false, out) == 0u);
    REQUIRE(convert_capture_pcm_to_48k_s16le(
        std::as_bytes(std::span<const float>(mono_f32)), 48000u, 0u, 32u, true, false, out) == 0u);
    std::array<std::byte, 3> trunc{};
    REQUIRE(convert_capture_pcm_to_48k_s16le(trunc, 48000u, 2u, 16u, false, false, out) == 0u);
}

TEST_CASE("compute_effective_audio_mute preserves manual mute across minimize/restore cycles", "[audio]") {
    using qiv::devices::compute_effective_audio_mute;
    REQUIRE_FALSE(compute_effective_audio_mute(false, false));
    REQUIRE(compute_effective_audio_mute(false, true));
    REQUIRE(compute_effective_audio_mute(true, false));
    REQUIRE(compute_effective_audio_mute(true, true));
}

#if defined(QIV_ENABLE_TEST_HOOKS) && QIV_ENABLE_TEST_HOOKS
TEST_CASE("QivAudioDevice initializes h2g capture ring, stays 0% idle when stopped, and streams frames only while capture_state is RUNNING", "[audio][hw]") {
    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 2});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);
    qiv::vmm::VirtualIoApic ioapic(part);
    auto bus_res = qiv::vmm::QivBus::create(part, &ioapic);
    REQUIRE(bus_res.has_value());
    auto& bus = *bus_res;

    qiv::devices::QivAudioConfig cfg{};
    cfg.enable_wasapi = false;
    cfg.enable_capture = true;
    cfg.output_endpoint_id = "nonexistent-speaker-id";
    cfg.input_endpoint_id = "nonexistent-mic-id";
    auto dev_res = qiv::devices::QivAudioDevice::create(bus, cfg);
    REQUIRE(dev_res.has_value());
    auto& dev = *dev_res;

    // Minimized mute preserves manual mute state.
    REQUIRE_FALSE(dev->is_effectively_muted());
    dev->set_minimized_muted(true);
    REQUIRE(dev->is_effectively_muted());
    REQUIRE_FALSE(dev->is_muted());
    dev->set_minimized_muted(false);
    REQUIRE_FALSE(dev->is_effectively_muted());
    dev->set_muted(true);
    dev->set_minimized_muted(true);
    dev->set_minimized_muted(false);
    REQUIRE(dev->is_effectively_muted());
    dev->set_muted(false);

    dev->set_test_capture_tone_hz(440u);
    // Final review #4: no-op endpoint setter calls must NOT bump generation (no live-reload audio glitch).
    const uint32_t out_gen0 = dev->output_endpoint_generation_for_test();
    const uint32_t in_gen0 = dev->input_endpoint_generation_for_test();
    dev->set_output_endpoint("nonexistent-speaker-id");
    dev->set_input_endpoint("nonexistent-mic-id");
    REQUIRE(dev->output_endpoint_generation_for_test() == out_gen0);
    REQUIRE(dev->input_endpoint_generation_for_test() == in_gen0);

    dev->set_output_endpoint("default");
    dev->set_output_endpoint("");
    dev->set_output_endpoint("default");
    dev->set_input_endpoint("default");
    dev->set_input_endpoint("");
    dev->set_input_endpoint("default");
    REQUIRE(dev->output_endpoint_generation_for_test() == out_gen0 + 1u);
    REQUIRE(dev->input_endpoint_generation_for_test() == in_gen0 + 1u);

    dev->set_output_endpoint("unknown-hot-unplug-speaker");
    dev->set_input_endpoint("unknown-hot-unplug-mic");
    REQUIRE(dev->output_endpoint_generation_for_test() == out_gen0 + 2u);
    REQUIRE(dev->input_endpoint_generation_for_test() == in_gen0 + 2u);
    // Repeated identical endpoint ID must be a no-op.
    dev->set_output_endpoint("unknown-hot-unplug-speaker");
    dev->set_input_endpoint("unknown-hot-unplug-mic");
    REQUIRE(dev->output_endpoint_generation_for_test() == out_gen0 + 2u);
    REQUIRE(dev->input_endpoint_generation_for_test() == in_gen0 + 2u);
    dev->start();

    // Must remain strictly idle while capture_state == STOPPED.
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    REQUIRE_FALSE(dev->is_capture_active());
    REQUIRE(dev->frames_captured() == 0u);
    REQUIRE_FALSE(dev->is_failed());

    // Locate QivAudioControlPage and h2g ring directly through QivBus test view.
    auto* ctrl = dev->control_page_for_test();
    REQUIRE(ctrl != nullptr);
    REQUIRE((ctrl->features & QIV_AUDIO_FEAT_CAPTURE) != 0u);
    REQUIRE(ctrl->h2g_ring_offset == QIV_AUDIO_H2G_OFFSET);
    REQUIRE(ctrl->h2g_ring_size == sizeof(QivRingHeader) + QIV_AUDIO_H2G_RING_CAPACITY);

    // Activate capture and verify host streams non-zero 440 Hz PCM frames.
    std::atomic_ref<uint32_t>(ctrl->capture_state).store(QIV_AUDIO_STATE_RUNNING, std::memory_order_release);
    dev->notify_doorbell_for_test();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (dev->frames_captured() < 960u && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(dev->is_capture_active());
    REQUIRE(dev->frames_captured() >= 960u);

    // Verify non-zero samples actually landed in h2g ring.
    std::vector<int16_t> got(480u * 2u, 0);
    const size_t popped = dev->pop_capture_for_test(std::as_writable_bytes(std::span<int16_t>(got)));
    REQUIRE(popped >= 480u);
    bool non_zero = false;
    for (int16_t s : got) {
        if (s != 0) {
            non_zero = true;
            break;
        }
    }
    REQUIRE(non_zero);

    // Stop capture and confirm prompt teardown (<= 250 ms, Review Focus #3).
    std::atomic_ref<uint32_t>(ctrl->capture_state).store(QIV_AUDIO_STATE_STOPPED, std::memory_order_release);
    dev->notify_doorbell_for_test();
    const auto stop_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
    while (dev->is_capture_active() && std::chrono::steady_clock::now() < stop_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE_FALSE(dev->is_capture_active());
    REQUIRE_FALSE(dev->is_failed());
    dev->stop();
}
#endif

TEST_CASE("QivNet SSRF filter blocks host loopback/link-local/private LAN and validates malformed packets", "[net]") {
    // Review Focus #2: Host loopback (127.0.0.0/8), link-local (169.254.0.0/16), 0/8,
    // RFC 1918 private LAN (10/8, 172.16/12, 192.168/16), CGNAT (100.64/10), and multicast MUST be blocked.
    REQUIRE(qiv::devices::is_blocked_egress_ipv4(0x7F000001u /*127.0.0.1*/, true));
    REQUIRE(qiv::devices::is_blocked_egress_ipv4(0x7F010203u /*127.1.2.3*/, true));
    REQUIRE(qiv::devices::is_blocked_egress_ipv4(0xA9FEA9FEu /*169.254.169.254*/, true));
    REQUIRE(qiv::devices::is_blocked_egress_ipv4(0x00000001u /*0.0.0.1*/, true));
    REQUIRE(qiv::devices::is_blocked_egress_ipv4(0xE00000FBu /*224.0.0.251*/, true));
    REQUIRE(qiv::devices::is_blocked_egress_ipv4(0xFFFFFFFFu /*255.255.255.255*/, true));
    REQUIRE(qiv::devices::is_blocked_egress_ipv4(0x0A000001u /*10.0.0.1*/, true));
    REQUIRE(qiv::devices::is_blocked_egress_ipv4(0x0A0002FFu /*10.0.2.255*/, true));
    REQUIRE(qiv::devices::is_blocked_egress_ipv4(0xAC100001u /*172.16.0.1*/, true));
    REQUIRE(qiv::devices::is_blocked_egress_ipv4(0xAC1FFFFEu /*172.31.255.254*/, true));
    REQUIRE(qiv::devices::is_blocked_egress_ipv4(0xC0A80101u /*192.168.1.1*/, true));
    REQUIRE(qiv::devices::is_blocked_egress_ipv4(0x64400001u /*100.64.0.1*/, true));
    REQUIRE(qiv::devices::is_blocked_egress_ipv4(0x647FFFFEu /*100.127.255.254*/, true));

    // Normal public unicast IPs (including adjacent non-private ranges) pass cleanly.
    REQUIRE_FALSE(qiv::devices::is_blocked_egress_ipv4(0x01010101u /*1.1.1.1*/, true));
    REQUIRE_FALSE(qiv::devices::is_blocked_egress_ipv4(0x08080808u /*8.8.8.8*/, true));
    REQUIRE_FALSE(qiv::devices::is_blocked_egress_ipv4(0xAC0F0001u /*172.15.0.1*/, true));
    REQUIRE_FALSE(qiv::devices::is_blocked_egress_ipv4(0xAC200001u /*172.32.0.1*/, true));
    REQUIRE_FALSE(qiv::devices::is_blocked_egress_ipv4(0x643F0001u /*100.63.0.1*/, true));
    REQUIRE_FALSE(qiv::devices::is_blocked_egress_ipv4(0x64800001u /*100.128.0.1*/, true));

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

    const auto lan_frame = build_ipv4_udp_eth_frame(0x0A00020Fu, 0xC0A80101u, 12345u, 80u);
    REQUIRE(qiv::devices::classify_guest_eth_frame(lan_frame) == qiv::devices::EthFrameClass::BlockedSsrf);

    // Virtual DNS (10.0.2.3) passes frame classifier to handle_udp/handle_tcp for port-53 enforcement.
    const auto vdns_frame = build_ipv4_udp_eth_frame(0x0A00020Fu, 0x0A000203u, 12345u, 53u);
    REQUIRE(qiv::devices::classify_guest_eth_frame(vdns_frame) == qiv::devices::EthFrameClass::Ipv4Udp);

    const auto pub_frame = build_ipv4_udp_eth_frame(0x0A00020Fu, 0x01010101u, 12345u, 53u);
    REQUIRE(qiv::devices::classify_guest_eth_frame(pub_frame) == qiv::devices::EthFrameClass::Ipv4Udp);
}

TEST_CASE("TcpSendWindow enforces guest RCV.WND, handles 32-bit wrap, fast-retransmits on 3 dup-ACKs, and backs off RTO", "[net][tcp]") {
    using namespace qiv::devices;

    // 1. TCP options parsing: MSS clamped to 1400, WSCALE clamped to 14, NOP/EOL and truncated safely handled.
    {
        const std::array<uint8_t, 12> valid_opts{
            2u, 4u, 0x05u, 0xB4u, // MSS = 1460 -> clamped to 1400
            1u,                   // NOP
            3u, 3u, 7u,           // WSCALE = 7
            1u, 1u, 0u, 0u        // NOP, NOP, EOL
        };
        const auto parsed = parse_tcp_options(valid_opts);
        REQUIRE(parsed.mss == 1400u);
        REQUIRE(parsed.has_wscale);
        REQUIRE(parsed.wscale == 7u);

        const std::array<uint8_t, 7> extreme_opts{
            2u, 4u, 0x00u, 0x80u, // MSS = 128 -> clamped up to 536
            3u, 3u, 20u           // WSCALE = 20 -> clamped down to 14
        };
        const auto parsed_extreme = parse_tcp_options(extreme_opts);
        REQUIRE(parsed_extreme.mss == 536u);
        REQUIRE(parsed_extreme.has_wscale);
        REQUIRE(parsed_extreme.wscale == 14u);

        const std::array<uint8_t, 4> truncated_opts{2u, 4u, 0x05u, 0x00u};
        const auto parsed_trunc = parse_tcp_options(std::span<const uint8_t>(truncated_opts.data(), 3u));
        REQUIRE(parsed_trunc.mss == 1400u);
        REQUIRE_FALSE(parsed_trunc.has_wscale);

        const std::array<uint8_t, 3> zero_len_opts{2u, 0u, 1u};
        const auto parsed_zero = parse_tcp_options(zero_len_opts);
        REQUIRE(parsed_zero.mss == 1400u);
    }

    // 2. Modular 32-bit sequence comparisons across 0xFFFFFFFF -> 0 wrap.
    REQUIRE(tcp_seq_lt(0xFFFFFFF0u, 0x00000010u));
    REQUIRE_FALSE(tcp_seq_lt(0x00000010u, 0xFFFFFFF0u));
    REQUIRE(tcp_seq_le(0x00000010u, 0x00000010u));
    REQUIRE(tcp_seq_le(0xFFFFFFF0u, 0x00000010u));

    // 3. 32-bit sequence wrap-around window accounting & ACK draining.
    {
        TcpSendWindow win{};
        win.reset(0xFFFFFF00u, 1024u);
        REQUIRE(win.can_send_bytes(1024u) == 1024u);
        win.record_sent(0xFFFFFF00u, std::vector<uint8_t>(512u, 0xABu), 100u);
        REQUIRE(win.in_flight_bytes() == 512u);
        REQUIRE(win.snd_nxt() == 0x00000100u);
        REQUIRE(win.can_send_bytes(1024u) == 512u);

        const auto ack_act = win.on_ack(0x00000100u, 1024u, 120u);
        REQUIRE(ack_act.kind == TcpAckAction::Kind::None);
        REQUIRE_FALSE(win.has_unacked());
        REQUIRE(win.snd_una() == 0x00000100u);
        REQUIRE(win.can_send_bytes(1024u) == 1024u);
    }

    // 4. Zero-window pacing and 500 ms zero-window probe.
    {
        TcpSendWindow win{};
        win.reset(1000u, 4096u);
        REQUIRE(win.can_send_bytes(0u) == 0u);
        (void)win.on_ack(1000u, 0u, 1000u);
        REQUIRE(win.poll_retransmit(1499u).kind == TcpRetransmitAction::Kind::None);
        const auto probe = win.poll_retransmit(1500u);
        REQUIRE(probe.kind == TcpRetransmitAction::Kind::ZeroWindowProbe);
        REQUIRE(probe.probe_seq == 999u);
        // Next probe waits another 500 ms unless window reopens.
        REQUIRE(win.poll_retransmit(1999u).kind == TcpRetransmitAction::Kind::None);
        REQUIRE(win.poll_retransmit(2000u).kind == TcpRetransmitAction::Kind::ZeroWindowProbe);
        // Reopening window stops probes cleanly.
        (void)win.on_ack(1000u, 8192u, 2010u);
        REQUIRE(win.poll_retransmit(3000u).kind == TcpRetransmitAction::Kind::None);
    }

    // 5. Pure window updates do NOT trigger FastRetransmit (RFC 5681 §2), while 3 identical dup-ACKs do.
    {
        TcpSendWindow win{};
        win.reset(5000u, 32768u);
        win.record_sent(5000u, std::vector<uint8_t>(1000u, 0x11u), 10u);
        win.record_sent(6000u, std::vector<uint8_t>(1000u, 0x22u), 11u);
        // 3 consecutive window updates (peer_wnd changing) MUST NOT trigger FastRetransmit.
        REQUIRE(win.on_ack(5000u, 40960u, 15u).kind == TcpAckAction::Kind::None);
        REQUIRE(win.on_ack(5000u, 49152u, 16u).kind == TcpAckAction::Kind::None);
        REQUIRE(win.on_ack(5000u, 65535u, 17u).kind == TcpAckAction::Kind::None);
        // Now 3 identical duplicate ACKs with unchanged window trigger FastRetransmit.
        REQUIRE(win.on_ack(5000u, 65535u, 20u).kind == TcpAckAction::Kind::None);
        REQUIRE(win.on_ack(5000u, 65535u, 21u).kind == TcpAckAction::Kind::None);
        const auto fast = win.on_ack(5000u, 65535u, 22u);
        REQUIRE(fast.kind == TcpAckAction::Kind::FastRetransmit);
        REQUIRE(fast.segment != nullptr);
        REQUIRE(fast.segment->seq == 5000u);
        REQUIRE(fast.segment->payload.size() == 1000u);
    }

    // 6. Exponential RTO backoff (250 -> 500 -> 1000 -> 2000 -> 4000 ms cap) and AbortReset after 8 retries.
    {
        TcpSendWindow win{};
        win.reset(10000u, 65535u);
        win.record_sent(10000u, std::vector<uint8_t>(500u, 0x55u), 1000u);

        uint64_t now_ms = 1000u;
        const std::array<uint64_t, 8> expected_rto{250u, 500u, 1000u, 2000u, 4000u, 4000u, 4000u, 4000u};
        for (size_t i = 0; i < expected_rto.size(); ++i) {
            REQUIRE(win.poll_retransmit(now_ms + expected_rto[i] - 1u).kind == TcpRetransmitAction::Kind::None);
            now_ms += expected_rto[i];
            const auto rtx = win.poll_retransmit(now_ms);
            REQUIRE(rtx.kind == TcpRetransmitAction::Kind::Retransmit);
            REQUIRE(rtx.segment != nullptr);
            REQUIRE(rtx.segment->seq == 10000u);
        }
        // After 8 retries, next RTO expiration aborts with RST.
        now_ms += 4000u;
        REQUIRE(win.poll_retransmit(now_ms).kind == TcpRetransmitAction::Kind::AbortReset);
    }

    // 7. Default max_nat_sockets raised to 512 for modern Android/Play Store concurrency.
    REQUIRE(QivNetConfig{}.max_nat_sockets == 512u);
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

#if defined(QIV_ENABLE_TEST_HOOKS) && QIV_ENABLE_TEST_HOOKS
TEST_CASE("Live Linux 6.1 qiv_audio bidirectional playback, capture read(), and SIGKILL capture stop", "[audio][capture][hw]") {
    const std::filesystem::path root(QIV_SOURCE_DIR);
    std::filesystem::path bzimage = root / "build" / "guest" / "bzImage";
    wchar_t stage_buf[MAX_PATH]{};
    const DWORD stage_len = GetEnvironmentVariableW(L"QIV_AOSP_STAGE_DIR", stage_buf, MAX_PATH);
    if (stage_len > 0u && stage_len < MAX_PATH) {
        const auto cand = std::filesystem::path(stage_buf) / "bzImage";
        if (std::filesystem::exists(cand)) {
            bzimage = cand;
        }
    }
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
    dcfg.audio_enable_wasapi = false;
    dcfg.audio_enable_capture = true;
    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);
    REQUIRE(devices->audio_device() != nullptr);
    devices->audio_device()->set_test_capture_tone_hz(440u);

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
    REQUIRE_FALSE(devices->audio_device()->is_capture_active());

    // 1. Playback + capture read() of 19200 bytes (100 ms @ 48 kHz stereo S16_LE) and verify non-zero PCM.
    send_cmd(
        "dd if=/dev/zero of=/dev/qiv_audio bs=4800 count=4 2>/dev/null && "
        "dd if=/dev/qiv_audio of=/tmp/cap.pcm bs=4800 count=4 2>/dev/null && "
        "SZ=$(wc -c </tmp/cap.pcm) && NZ=$(tr -d '\\0' </tmp/cap.pcm | wc -c) && "
        "printf 'CAP_SZ=%s_NZ=%s\\n' \"$SZ\" \"$NZ\"");
    const bool got_cap = wait_for_serial("CAP_SZ=19200_NZ=", 5000);
    {
        std::lock_guard lock(serial_mu);
        INFO("serial_log=\n" << serial_log);
        REQUIRE(got_cap);
        const size_t pos = serial_log.find("CAP_SZ=19200_NZ=");
        REQUIRE(pos != std::string::npos);
        const int nz = std::atoi(serial_log.c_str() + pos + 16);
        REQUIRE(nz > 100);
    }
    REQUIRE(devices->audio_device()->frames_played() >= 4800u);
    REQUIRE(devices->audio_device()->frames_captured() >= 4800u);

    // 2. Concurrent playback + capture SIGKILL (Review Focus #3 + Final review #1):
    //    Keep a playback writer open while SIGKILLing the capture reader, verify capture stops <= 250 ms
    //    while playback continues uninterrupted, and verify a subsequent silent capture session sees
    //    zero stale 440 Hz bytes from the previous session.
    const uint64_t played_before_sigkill = devices->audio_device()->frames_played();
    send_cmd(
        "(dd if=/dev/zero of=/dev/qiv_audio bs=4800 count=40 2>/dev/null; echo PLAY_CONC_DONE) & "
        "(dd if=/dev/qiv_audio of=/dev/null bs=4800 2>/dev/null) & CPID=$!; echo CPID_STARTED");
    REQUIRE(wait_for_serial("CPID_STARTED", 3000));
    const auto active_dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
    while (!devices->audio_device()->is_capture_active() && std::chrono::steady_clock::now() < active_dl) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(devices->audio_device()->is_capture_active());

    send_cmd("kill -9 $CPID 2>/dev/null; wait $CPID 2>/dev/null; echo CPID_KILLED");
    REQUIRE(wait_for_serial("CPID_KILLED", 3000));
    const auto stop_dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
    while (devices->audio_device()->is_capture_active() && std::chrono::steady_clock::now() < stop_dl) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE_FALSE(devices->audio_device()->is_capture_active());
    REQUIRE(wait_for_serial("PLAY_CONC_DONE", 5000));
    REQUIRE(devices->audio_device()->frames_played() >= played_before_sigkill + 48000u);

    // 2b. Fresh capture session with silence (0 Hz tone) must NOT read stale 440 Hz PCM from prior session.
    devices->audio_device()->set_test_capture_tone_hz(0u);
    send_cmd(
        "dd if=/dev/qiv_audio of=/tmp/cap_clean.pcm bs=4800 count=2 2>/dev/null && "
        "SZ2=$(wc -c </tmp/cap_clean.pcm) && NZ2=$(tr -d '\\0' </tmp/cap_clean.pcm | wc -c) && "
        "printf 'CLEAN_SZ=%s_NZ=%s\\n' \"$SZ2\" \"$NZ2\"");
    const bool got_clean = wait_for_serial("CLEAN_SZ=9600_NZ=", 5000);
    {
        std::lock_guard lock(serial_mu);
        INFO("serial_log=\n" << serial_log);
        REQUIRE(got_clean);
        const size_t pos = serial_log.find("CLEAN_SZ=9600_NZ=");
        REQUIRE(pos != std::string::npos);
        const int nz2 = std::atoi(serial_log.c_str() + pos + 17);
        REQUIRE(nz2 == 0);
    }

    // 3. Verify < 1.0% idle host CPU once capture & playback are stopped.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const double idle_cpu = measure_process_cpu_percent(std::chrono::milliseconds(1000));
    INFO("audio_capture idle_cpu_pct=" << idle_cpu);
    REQUIRE(idle_cpu < 1.0);

    vm->request_stop();
    vm->join();
    REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);
    devices->stop();
}
#endif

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

#if defined(QIV_ENABLE_TEST_HOOKS)
TEST_CASE("Live Linux 6.1 qiv_net sustains 20 MiB TCP download with SHA-256 match and <1% idle CPU", "[net][tcp][hw]") {
    const std::filesystem::path root(QIV_SOURCE_DIR);
    const auto bzimage = root / "build" / "guest" / "bzImage";
    const auto initramfs = root / "build" / "guest" / "initramfs.cpio.gz";
    REQUIRE(std::filesystem::exists(bzimage));
    REQUIRE(std::filesystem::exists(initramfs));

    // Deterministic 20 MiB payload generated in 64 KiB chunks; compute host SHA-256 via BCrypt.
    constexpr size_t kChunkBytes = 64u * 1024u;
    constexpr size_t kNumChunks = 320u; // 320 * 64 KiB = 20 MiB
    std::vector<uint8_t> payload_chunk(kChunkBytes);

    BCRYPT_ALG_HANDLE h_alg = nullptr;
    BCRYPT_HASH_HANDLE h_hash = nullptr;
    REQUIRE(BCryptOpenAlgorithmProvider(&h_alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0u) == 0);
    REQUIRE(BCryptCreateHash(h_alg, &h_hash, nullptr, 0u, nullptr, 0u, 0u) == 0);
    uint32_t rng = 0x6B123456u;
    auto fill_chunk = [](std::vector<uint8_t>& buf, uint32_t& state) {
        for (size_t i = 0; i < buf.size(); ++i) {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            buf[i] = static_cast<uint8_t>(state & 0xFFu);
        }
    };
    for (size_t c = 0; c < kNumChunks; ++c) {
        fill_chunk(payload_chunk, rng);
        REQUIRE(BCryptHashData(h_hash, payload_chunk.data(), static_cast<ULONG>(payload_chunk.size()), 0u) == 0);
    }
    std::array<uint8_t, 32> digest{};
    REQUIRE(BCryptFinishHash(h_hash, digest.data(), static_cast<ULONG>(digest.size()), 0u) == 0);
    BCryptDestroyHash(h_hash);
    BCryptCloseAlgorithmProvider(h_alg, 0u);

    std::string expected_sha;
    expected_sha.reserve(64u);
    for (uint8_t b : digest) {
        expected_sha += std::format("{:02x}", b);
    }

    WSADATA wsa{};
    REQUIRE(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    SOCKET listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    REQUIRE(listen_sock != INVALID_SOCKET);
    sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind_addr.sin_port = 0u;
    REQUIRE(bind(listen_sock, reinterpret_cast<const sockaddr*>(&bind_addr), sizeof(bind_addr)) == 0);
    REQUIRE(listen(listen_sock, 4) == 0);
    sockaddr_in bound_addr{};
    int bound_len = sizeof(bound_addr);
    REQUIRE(getsockname(listen_sock, reinterpret_cast<sockaddr*>(&bound_addr), &bound_len) == 0);
    const uint16_t server_port = ntohs(bound_addr.sin_port);
    REQUIRE(server_port != 0u);

    std::atomic<bool> server_stop{false};
    std::atomic<uint64_t> bytes_sent{0u};
    std::thread server_thread([&]() {
        SOCKET client = accept(listen_sock, nullptr, nullptr);
        if (client == INVALID_SOCKET) {
            return;
        }
        std::vector<uint8_t> buf(kChunkBytes);
        uint32_t s_rng = 0x6B123456u;
        for (size_t c = 0; c < kNumChunks && !server_stop.load(std::memory_order_acquire); ++c) {
            fill_chunk(buf, s_rng);
            size_t off = 0u;
            while (off < buf.size() && !server_stop.load(std::memory_order_acquire)) {
                const int n = send(client, reinterpret_cast<const char*>(buf.data() + off),
                                   static_cast<int>(buf.size() - off), 0);
                if (n <= 0) {
                    closesocket(client);
                    return;
                }
                off += static_cast<size_t>(n);
                bytes_sent.fetch_add(static_cast<uint64_t>(n), std::memory_order_relaxed);
            }
        }
        (void)shutdown(client, SD_SEND);
        // Drain peer EOF gracefully so client receives clean FIN without RST.
        char drain_buf[64];
        while (!server_stop.load(std::memory_order_acquire)) {
            const int r = recv(client, drain_buf, sizeof(drain_buf), 0);
            if (r <= 0) {
                break;
            }
        }
        closesocket(client);
    });

    bool wsa_active = true;
    auto cleanup_server = [&]() {
        server_stop.store(true, std::memory_order_release);
        if (listen_sock != INVALID_SOCKET) {
            closesocket(listen_sock);
            listen_sock = INVALID_SOCKET;
        }
        if (server_thread.joinable()) {
            server_thread.join();
        }
        if (wsa_active) {
            WSACleanup();
            wsa_active = false;
        }
    };
    struct ScopeGuard {
        decltype(cleanup_server)& fn;
        bool active = true;
        ~ScopeGuard() {
            if (active) {
                fn();
            }
        }
    } server_guard{cleanup_server};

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
    if (!vm_res.has_value()) {
        cleanup_server();
    }
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    qiv::devices::DeviceSetConfig dcfg{};
    dcfg.enable_net = true;
    // Scoped strictly to this loopback throughput test; production default remains true/0.
    dcfg.net_cfg.block_host_loopback = false;
    dcfg.net_cfg.test_loopback_alias_ip = 0xC6336401u; // 198.51.100.1 -> 127.0.0.1
    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    if (!ds_res.has_value()) {
        cleanup_server();
    }
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);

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
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return false;
    };
    auto send_cmd = [&](const std::string& cmd) {
        const std::string line = cmd + "\n";
        vm->send_serial_input(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(line.data()), line.size()));
    };

    const bool ready = wait_for_serial("QIV_PHASE1_READY", 5000);
    if (!ready) {
        vm->request_stop();
        vm->join();
        devices->stop();
        cleanup_server();
    }
    REQUIRE(ready);

    send_cmd("ip addr add 10.0.2.15/24 dev eth0 && ip link set eth0 up && ip route add default via 10.0.2.2 && echo NET_UP_OK");
    const bool net_up = wait_for_serial("NET_UP_OK", 4000);
    REQUIRE(net_up);

    const auto t_dl_start = std::chrono::steady_clock::now();
    send_cmd(std::format(
        "busybox nc 198.51.100.1 {} | busybox sha256sum | sed 's/^/TCP20M_SHA=/'",
        server_port));
    const bool sha_ok = wait_for_serial("TCP20M_SHA=" + expected_sha, 15000);
    const double dl_secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_dl_start).count();
    {
        std::lock_guard lock(serial_mu);
        INFO("expected_sha=" << expected_sha);
        INFO("bytes_sent=" << bytes_sent.load() << " dl_secs=" << dl_secs
             << " tcp_retransmits=" << devices->net_device()->tcp_retransmits());
        INFO("serial_log=" << serial_log);
        REQUIRE(sha_ok);
    }
    REQUIRE(bytes_sent.load() == kChunkBytes * kNumChunks);

    // Wait for TCP flow to drain and verify <1.0% idle host CPU and 0 HLT exits.
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    const double idle_cpu = measure_process_cpu_percent(std::chrono::milliseconds(1000));
    INFO("tcp20m_idle_cpu_pct=" << idle_cpu << " dl_secs=" << dl_secs);
    REQUIRE(idle_cpu < 1.0);

    vm->request_stop();
    vm->join();
    REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);
    devices->stop();
    server_guard.active = false;
    cleanup_server();
}
#endif // defined(QIV_ENABLE_TEST_HOOKS)
