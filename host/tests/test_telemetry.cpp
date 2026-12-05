#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "shell/telemetry.hpp"

TEST_CASE("classify_hardware assigns laptop, balanced, and desktop profiles accurately", "[shell][telemetry]") {
    const auto laptop = qiv::shell::classify_hardware(4ULL << 30, 4);
    REQUIRE(laptop.tier == qiv::shell::HardwareTier::LowRamLaptop);
    REQUIRE(laptop.recommended_vcpus == 2);
    REQUIRE(laptop.initial_ram_mb == 768);
    REQUIRE(laptop.max_ram_mb == 1536);
    REQUIRE(laptop.low_ram_guest == true);
    REQUIRE(laptop.pin_slabs == false);

    const auto balanced = qiv::shell::classify_hardware(8ULL << 30, 8);
    REQUIRE(balanced.tier == qiv::shell::HardwareTier::Balanced);
    REQUIRE(balanced.recommended_vcpus == 4);
    REQUIRE(balanced.initial_ram_mb == 1024);
    REQUIRE(balanced.max_ram_mb == 2048);
    REQUIRE(balanced.low_ram_guest == true);
    REQUIRE(balanced.pin_slabs == false);

    const auto desktop = qiv::shell::classify_hardware(64ULL << 30, 20);
    REQUIRE(desktop.tier == qiv::shell::HardwareTier::DesktopHighPerf);
    REQUIRE(desktop.recommended_vcpus == 8);
    REQUIRE(desktop.initial_ram_mb == 4096);
    REQUIRE(desktop.max_ram_mb == 4096);
    REQUIRE(desktop.low_ram_guest == false);
    REQUIRE(desktop.pin_slabs == true);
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
