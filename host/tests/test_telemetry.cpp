#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "shell/telemetry.hpp"

TEST_CASE("classify_hardware assigns laptop, balanced, and desktop profiles accurately", "[shell][telemetry]") {
    // < 9 GiB (4 GiB and 8 GiB laptops) -> LowRamLaptop
    const auto laptop4 = qiv::shell::classify_hardware(4ULL << 30, 4);
    REQUIRE(laptop4.tier == qiv::shell::HardwareTier::LowRamLaptop);
    REQUIRE(laptop4.recommended_vcpus == 2);
    REQUIRE(laptop4.initial_ram_mb == 1024);
    REQUIRE(laptop4.max_ram_mb == 2048);
    REQUIRE(laptop4.default_width == 1280u);
    REQUIRE(laptop4.default_height == 720u);
    REQUIRE(laptop4.default_dpi == 240u);
    REQUIRE(laptop4.default_refresh_hz == 60u);
    REQUIRE(laptop4.low_ram_guest == true);
    REQUIRE(laptop4.pin_slabs == false);
    REQUIRE(laptop4.prefer_angle_auto == true);
    REQUIRE(laptop4.aggressive_balloon_reclaim == true);
    REQUIRE_FALSE(qiv::shell::should_pin_guest_slabs(laptop4, false));

    const auto laptop8 = qiv::shell::classify_hardware(8ULL << 30, 8);
    REQUIRE(laptop8.tier == qiv::shell::HardwareTier::LowRamLaptop);
    REQUIRE(laptop8.recommended_vcpus == 2);
    REQUIRE(laptop8.initial_ram_mb == 1024);
    REQUIRE(laptop8.max_ram_mb == 2048);
    REQUIRE(laptop8.default_width == 1280u);
    REQUIRE(laptop8.default_height == 720u);
    REQUIRE(laptop8.default_dpi == 240u);
    REQUIRE(laptop8.default_refresh_hz == 60u);
    REQUIRE(laptop8.low_ram_guest == true);
    REQUIRE(laptop8.pin_slabs == false);
    REQUIRE(laptop8.prefer_angle_auto == true);
    REQUIRE(laptop8.aggressive_balloon_reclaim == true);
    REQUIRE_FALSE(qiv::shell::should_pin_guest_slabs(laptop8, false));

    // 9..<15 GiB (e.g. 12 GiB laptop) -> Balanced
    const auto balanced12 = qiv::shell::classify_hardware(12ULL << 30, 8);
    REQUIRE(balanced12.tier == qiv::shell::HardwareTier::Balanced);
    REQUIRE(balanced12.recommended_vcpus == 4);
    REQUIRE(balanced12.initial_ram_mb == 3072);
    REQUIRE(balanced12.max_ram_mb == 6144);
    REQUIRE(balanced12.default_storage_gb == 64u);
    REQUIRE(balanced12.default_width == 1920u);
    REQUIRE(balanced12.default_height == 1080u);
    REQUIRE(balanced12.default_dpi == 280u);
    REQUIRE(balanced12.default_refresh_hz == 60u);
    REQUIRE(balanced12.low_ram_guest == false);
    REQUIRE(balanced12.pin_slabs == false);
    REQUIRE(balanced12.prefer_angle_auto == false);
    REQUIRE(balanced12.aggressive_balloon_reclaim == false);
    REQUIRE_FALSE(qiv::shell::should_pin_guest_slabs(balanced12, false));

    // >= 15 GiB (e.g. 16 GiB, 64 GiB desktops) -> DesktopHighPerf
    const auto desktop16 = qiv::shell::classify_hardware(16ULL << 30, 12);
    REQUIRE(desktop16.tier == qiv::shell::HardwareTier::DesktopHighPerf);
    REQUIRE(desktop16.recommended_vcpus == 4);
    REQUIRE(desktop16.initial_ram_mb == 4096);
    REQUIRE(desktop16.max_ram_mb == 8192);
    REQUIRE(desktop16.default_storage_gb == 64u);
    REQUIRE(desktop16.default_width == 1920u);
    REQUIRE(desktop16.default_height == 1080u);
    REQUIRE(desktop16.default_dpi == 280u);
    REQUIRE(desktop16.default_refresh_hz == 120u);
    REQUIRE(desktop16.low_ram_guest == false);
    REQUIRE(desktop16.pin_slabs == true);
    REQUIRE(desktop16.prefer_angle_auto == false);
    REQUIRE(desktop16.aggressive_balloon_reclaim == false);
    REQUIRE(qiv::shell::should_pin_guest_slabs(desktop16, false));
    REQUIRE_FALSE(qiv::shell::should_pin_guest_slabs(desktop16, true));

    // Review Focus #1 guardrail: forged pin_slabs=true on < 9 GiB host MUST still return false.
    auto forged = laptop8;
    forged.pin_slabs = true;
    REQUIRE_FALSE(qiv::shell::should_pin_guest_slabs(forged, false));
    REQUIRE_FALSE(qiv::shell::should_pin_guest_slabs(forged, true));
}

TEST_CASE("detect_host_hardware and query_process_memory return sane live metrics", "[shell][telemetry]") {
    const auto hw = qiv::shell::detect_host_hardware();
    REQUIRE(hw.host_ram_bytes >= (2ULL << 30));
    REQUIRE(hw.logical_cpus >= 1);
    REQUIRE(hw.recommended_vcpus >= 1);

    const auto mem = qiv::shell::query_process_memory();
    REQUIRE(mem.private_working_set_bytes > 0);
    REQUIRE(mem.commit_charge_bytes > 0);
    REQUIRE(mem.private_working_set_bytes <= mem.total_working_set_bytes);
}

TEST_CASE("FrameTimeTracker computes fps, p50, and p99 accurately without heap allocation", "[shell][telemetry]") {
    qiv::shell::FrameTimeTracker tracker;
    REQUIRE(tracker.sample_count() == 0);
    REQUIRE(tracker.fps() == 0.0);
    REQUIRE(tracker.p50_ms() == 0.0);
    REQUIRE(tracker.p99_ms() == 0.0);

    for (int i = 0; i < 100; ++i) {
        tracker.record_frame_ms(8.333);
    }
    tracker.record_frame_ms(16.667);

    REQUIRE(tracker.sample_count() == 101);
    REQUIRE(tracker.fps() == Catch::Approx(118.83).margin(0.5));
    REQUIRE(tracker.p50_ms() == Catch::Approx(8.333).margin(0.001));
    REQUIRE(tracker.p99_ms() >= 16.0);
}
