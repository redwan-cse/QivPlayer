// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 OR Apache-2.0
#pragma once

#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>

namespace qiv::radio {

struct RadioIdentity {
    std::string carrier_name = "T-Mobile";
    std::string mcc = "310";
    std::string mnc = "260";
    std::string mcc_mnc = "310260";
    std::string imei = "353918090000015";
    std::string imsi = "310260000000001";
    std::string iccid = "8901310260000000017";
    std::string msisdn = "+15550100123";
};

[[nodiscard]] inline bool is_all_digits(std::string_view s) noexcept {
    if (s.empty()) {
        return false;
    }
    for (char ch : s) {
        if (ch < '0' || ch > '9') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline char compute_luhn_check_digit(std::string_view prefix_digits) noexcept {
    int sum = 0;
    bool dbl = true;
    for (size_t i = prefix_digits.size(); i > 0u; --i) {
        int d = prefix_digits[i - 1u] - '0';
        if (dbl) {
            d *= 2;
            if (d > 9) {
                d -= 9;
            }
        }
        sum += d;
        dbl = !dbl;
    }
    return static_cast<char>('0' + ((10 - (sum % 10)) % 10));
}

[[nodiscard]] inline bool is_valid_luhn_digits(std::string_view digits) noexcept {
    if (digits.size() < 2u || !is_all_digits(digits)) {
        return false;
    }
    const char expected = compute_luhn_check_digit(digits.substr(0u, digits.size() - 1u));
    return digits.back() == expected;
}

[[nodiscard]] inline bool is_valid_msisdn(std::string_view msisdn) noexcept {
    if (msisdn.size() < 4u || msisdn.size() > 18u) {
        return false;
    }
    size_t pos = 0u;
    if (msisdn[0] == '+') {
        pos = 1u;
    }
    const size_t digit_count = msisdn.size() - pos;
    if (digit_count < 4u || digit_count > 17u) {
        return false;
    }
    return is_all_digits(msisdn.substr(pos));
}

[[nodiscard]] inline RadioIdentity parse_radio_identity(
    std::string_view carrier_raw,
    std::string_view mcc_mnc_raw,
    std::string_view imei_raw,
    std::string_view msisdn_raw = {}) {
    RadioIdentity id{};

    // Validate carrier name (1..32 printable ASCII chars).
    if (!carrier_raw.empty() && carrier_raw.size() <= 32u) {
        bool ok = true;
        for (char ch : carrier_raw) {
            if (ch < 0x20 || ch > 0x7E) {
                ok = false;
                break;
            }
        }
        if (ok) {
            id.carrier_name = std::string(carrier_raw);
        }
    }

    // Validate MCC (3 digits) + MNC (2 or 3 digits).
    if ((mcc_mnc_raw.size() == 5u || mcc_mnc_raw.size() == 6u) && is_all_digits(mcc_mnc_raw)) {
        id.mcc = std::string(mcc_mnc_raw.substr(0u, 3u));
        id.mnc = std::string(mcc_mnc_raw.substr(3u));
        id.mcc_mnc = std::string(mcc_mnc_raw);
    }

    // Validate 15-digit Luhn IMEI.
    if (imei_raw.size() == 15u && is_valid_luhn_digits(imei_raw)) {
        id.imei = std::string(imei_raw);
    }

    // Derive deterministic 15-digit synthetic IMSI: <mcc><mnc> + trailing IMEI subscriber digits.
    const std::string sub_tail = id.imei.substr(6u, 8u);
    std::string imsi = id.mcc_mnc;
    while (imsi.size() + sub_tail.size() < 15u) {
        imsi.push_back('0');
    }
    imsi += sub_tail;
    if (imsi.size() > 15u) {
        imsi.resize(15u);
    }
    id.imsi = std::move(imsi);

    // Derive deterministic 19-digit Luhn-checked ICCID: 8901 + <mcc><mnc> + subscriber + Luhn check.
    std::string iccid_body = "8901" + id.mcc_mnc;
    while (iccid_body.size() < 18u) {
        iccid_body.push_back(id.imei[(iccid_body.size() * 3u) % id.imei.size()]);
    }
    if (iccid_body.size() > 18u) {
        iccid_body.resize(18u);
    }
    iccid_body.push_back(compute_luhn_check_digit(iccid_body));
    id.iccid = std::move(iccid_body);

    if (is_valid_msisdn(msisdn_raw)) {
        id.msisdn = std::string(msisdn_raw);
    }

    return id;
}

} // namespace qiv::radio
