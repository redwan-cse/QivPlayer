// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/apk_bundle.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (data == nullptr) {
        return 0;
    }
    const std::span<const uint8_t> bytes(data, size);
    if (auto parsed = qiv::app::parse_zip_central_directory(bytes, size); parsed.has_value()) {
        (void)qiv::app::plan_split_apk_bundle(*parsed);
    }
    const std::string_view sv(reinterpret_cast<const char*>(data), size < 512u ? size : 512u);
    (void)qiv::app::is_safe_zip_relative_path(sv);
    (void)qiv::app::is_valid_android_package_name(sv);
    (void)qiv::app::classify_apk_package_path(sv);
    return 0;
}
