// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "qiv/abi/qiv_adb_abi.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace qiv::adbd {

enum class FeedStatus {
    Ok,
    ProtocolError,
};

struct AdbPacket {
    QivAdbMessageHeader header{};
    std::vector<uint8_t> payload;
};

[[nodiscard]] inline uint32_t compute_adb_sum(const uint8_t* data, size_t len) noexcept {
    uint32_t sum = 0u;
    if (data == nullptr) {
        return 0u;
    }
    for (size_t i = 0; i < len; ++i) {
        sum += data[i];
    }
    return sum;
}

// Reassembles ADB wire packets over /dev/qiv_adb byte stream, enforcing QIV_ADB_MAX_PAYLOAD
// and header magic invariants, and cleanly resetting on host TCP disconnect/reconnect.
class QivAdbFramer {
public:
    void reset() noexcept {
        buf_.clear();
        read_off_ = 0u;
    }

    [[nodiscard]] FeedStatus feed(
        const uint8_t* bytes,
        size_t len,
        std::vector<AdbPacket>& out_packets) {
        if (bytes != nullptr && len > 0u) {
            if (read_off_ > 0u && read_off_ == buf_.size()) {
                buf_.clear();
                read_off_ = 0u;
            }
            buf_.insert(buf_.end(), bytes, bytes + len);
        }

        while (buf_.size() - read_off_ >= sizeof(QivAdbMessageHeader)) {
            QivAdbMessageHeader hdr{};
            std::memcpy(&hdr, buf_.data() + read_off_, sizeof(QivAdbMessageHeader));
            if ((hdr.command ^ 0xFFFFFFFFu) != hdr.magic ||
                hdr.data_length > QIV_ADB_MAX_PAYLOAD) {
                reset();
                return FeedStatus::ProtocolError;
            }
            const size_t total = sizeof(QivAdbMessageHeader) + static_cast<size_t>(hdr.data_length);
            if (buf_.size() - read_off_ < total) {
                break;
            }

            AdbPacket pkt{};
            pkt.header = hdr;
            if (hdr.data_length > 0u) {
                pkt.payload.resize(hdr.data_length);
                std::memcpy(
                    pkt.payload.data(),
                    buf_.data() + read_off_ + sizeof(QivAdbMessageHeader),
                    hdr.data_length);
            }
            out_packets.push_back(std::move(pkt));
            read_off_ += total;
        }

        if (read_off_ > 0u) {
            if (read_off_ == buf_.size()) {
                buf_.clear();
                read_off_ = 0u;
            } else if (read_off_ >= 65536u) {
                buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(read_off_));
                read_off_ = 0u;
            }
        }
        return FeedStatus::Ok;
    }

private:
    std::vector<uint8_t> buf_;
    size_t read_off_ = 0u;
};

} // namespace qiv::adbd
