#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_bus_abi.h>
#include "vmm/whpx_partition.hpp"

#include <Windows.h>

TEST_CASE("query_whpx_capabilities detects WHPX hypervisor and TSC frequency", "[vmm][whpx]") {
    const auto caps = qiv::vmm::query_whpx_capabilities();
    REQUIRE(caps.has_value());
    REQUIRE(caps->hypervisor_present);
    REQUIRE(caps->tsc_frequency_hz > 0);
}

TEST_CASE("WhpxPartition creates x2APIC partition with interrupt triggers and doorbells", "[vmm][whpx]") {
    qiv::vmm::PartitionConfig cfg{};
    cfg.vcpu_count = 2;

    auto part_res = qiv::vmm::WhpxPartition::create(cfg);
    INFO((part_res.has_value() ? std::string("OK") : part_res.error()));
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);

    REQUIRE(part.handle() != nullptr);
    REQUIRE(part.vcpu_count() == 2);
    REQUIRE((part.apic_mode() == WHvX64LocalApicEmulationModeX2Apic ||
             part.apic_mode() == WHvX64LocalApicEmulationModeXApic));

    auto trig_res = part.create_interrupt_trigger(0, QIV_IRQ_VECTOR_BASE);
    INFO((trig_res.has_value() ? std::string("OK") : trig_res.error()));
    REQUIRE(trig_res.has_value());
    auto [trig_handle, trig_event] = *trig_res;
    REQUIRE(trig_handle != nullptr);
    REQUIRE(trig_event != nullptr);
    REQUIRE(SUCCEEDED(part.delete_trigger(trig_handle)));
    CloseHandle(trig_event);

    HANDLE doorbell_evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    REQUIRE(doorbell_evt != nullptr);
    auto db_res = part.create_doorbell(QIV_GPA_DOORBELL_BASE, 4, doorbell_evt);
    INFO((db_res.has_value() ? std::string("OK") : db_res.error()));
    REQUIRE(db_res.has_value());
    REQUIRE(*db_res != nullptr);
    REQUIRE(SUCCEEDED(part.delete_notification_port(*db_res)));
    CloseHandle(doorbell_evt);
}
