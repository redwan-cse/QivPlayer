// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/root_status_contract.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0u) {
        return 0;
    }

    const std::string_view sv(reinterpret_cast<const char*>(data), size);

    const auto parsed_nosess = qiv::app::parse_root_status_json(sv);
    if (parsed_nosess.has_value()) {
        const auto ser = qiv::app::serialize_root_status_json(*parsed_nosess);
        if (ser.has_value()) {
            (void)qiv::app::parse_root_status_json(*ser);
        }
        (void)qiv::app::effective_runtime_state(*parsed_nosess, 10000u);
        (void)qiv::app::effective_manager_state(*parsed_nosess, 10000u);
        (void)qiv::app::format_sanitized_root_diagnostic(*parsed_nosess, sv);
    }

    qiv::app::RootSessionContext session{};
    session.instance_id = "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa";
    session.generation = 7u;
    session.boot_id = "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb";
    session.last_sequence = 10u;
    session.now_ms = 10000u;
    const auto parsed_sess = qiv::app::parse_root_status_json(sv, session);
    if (parsed_sess.has_value()) {
        const auto ser = qiv::app::serialize_root_status_json(*parsed_sess);
        if (ser.has_value()) {
            (void)qiv::app::parse_root_status_json(*ser, session);
        }
    }

    const auto state = qiv::app::parse_root_state_json(sv);
    if (state.has_value()) {
        (void)qiv::app::serialize_root_state_json(*state);
    }

    const auto op = qiv::app::parse_root_operation_json(sv);
    if (op.has_value()) {
        (void)qiv::app::serialize_root_operation_json(*op);
    }

    const auto boot = qiv::app::parse_root_boot_manifest_json(sv);
    if (boot.has_value()) {
        (void)qiv::app::serialize_root_boot_manifest_json(*boot);
    }

    return 0;
}
