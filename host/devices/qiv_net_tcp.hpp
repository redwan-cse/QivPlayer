// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <span>
#include <utility>
#include <vector>

namespace qiv::devices {

struct TcpParsedOptions {
    uint16_t mss = 1400u;
    uint8_t wscale = 0u;
    bool has_wscale = false;
};

[[nodiscard]] inline TcpParsedOptions parse_tcp_options(std::span<const uint8_t> opts) noexcept {
    TcpParsedOptions out{};
    size_t i = 0u;
    while (i < opts.size()) {
        const uint8_t kind = opts[i];
        if (kind == 0u) { // End of Option List
            break;
        }
        if (kind == 1u) { // No-Operation
            ++i;
            continue;
        }
        if (i + 1u >= opts.size()) {
            break;
        }
        const uint8_t len = opts[i + 1u];
        if (len < 2u || i + static_cast<size_t>(len) > opts.size()) {
            break;
        }
        if (kind == 2u && len == 4u) { // MSS
            const uint16_t raw_mss = static_cast<uint16_t>(
                (static_cast<uint16_t>(opts[i + 2u]) << 8) | opts[i + 3u]);
            out.mss = std::clamp<uint16_t>(raw_mss, 536u, 1400u);
        } else if (kind == 3u && len == 3u) { // Window Scale (RFC 7323)
            out.has_wscale = true;
            out.wscale = std::min<uint8_t>(opts[i + 2u], 14u);
        }
        i += static_cast<size_t>(len);
    }
    return out;
}

[[nodiscard]] inline bool tcp_seq_lt(uint32_t a, uint32_t b) noexcept {
    return static_cast<int32_t>(a - b) < 0;
}

[[nodiscard]] inline bool tcp_seq_le(uint32_t a, uint32_t b) noexcept {
    return static_cast<int32_t>(a - b) <= 0;
}

struct TcpUnackedSegment {
    uint32_t seq = 0u;
    std::vector<uint8_t> payload;
    uint64_t sent_ms = 0u;
    bool is_fin = false;

    [[nodiscard]] uint32_t seq_len() const noexcept {
        return static_cast<uint32_t>(payload.size()) + (is_fin ? 1u : 0u);
    }
};

struct TcpAckAction {
    enum class Kind : uint8_t {
        None = 0,
        FastRetransmit,
    };

    Kind kind = Kind::None;
    const TcpUnackedSegment* segment = nullptr;
};

struct TcpRetransmitAction {
    enum class Kind : uint8_t {
        None = 0,
        Retransmit,
        ZeroWindowProbe,
        AbortReset,
    };

    Kind kind = Kind::None;
    const TcpUnackedSegment* segment = nullptr;
    uint32_t probe_seq = 0u;
};

class TcpSendWindow {
public:
    static constexpr uint32_t kMaxWindowBytes = 256u * 1024u;
    static constexpr uint64_t kBaseRtoMs = 250u;
    static constexpr uint64_t kMaxRtoMs = 4000u;
    static constexpr uint64_t kZeroWindowProbeMs = 500u;
    static constexpr uint32_t kMaxRetries = 8u;

    void reset(uint32_t initial_seq, uint32_t initial_peer_wnd = 65535u) noexcept {
        unacked_.clear();
        snd_una_ = initial_seq;
        snd_nxt_ = initial_seq;
        peer_wnd_ = initial_peer_wnd;
        dup_ack_count_ = 0u;
        rto_ms_ = kBaseRtoMs;
        retry_count_ = 0u;
        retransmit_timer_start_ms_ = 0u;
        zero_wnd_active_ = false;
        last_zero_wnd_probe_ms_ = 0u;
    }

    [[nodiscard]] uint32_t snd_una() const noexcept { return snd_una_; }
    [[nodiscard]] uint32_t snd_nxt() const noexcept { return snd_nxt_; }
    [[nodiscard]] uint32_t peer_wnd() const noexcept { return peer_wnd_; }
    [[nodiscard]] uint32_t in_flight_bytes() const noexcept { return snd_nxt_ - snd_una_; }
    [[nodiscard]] bool has_unacked() const noexcept { return !unacked_.empty(); }
    [[nodiscard]] uint64_t current_rto_ms() const noexcept { return rto_ms_; }
    [[nodiscard]] uint32_t retry_count() const noexcept { return retry_count_; }

    [[nodiscard]] uint32_t can_send_bytes(uint32_t peer_wnd) const noexcept {
        const uint32_t effective_wnd = std::min(peer_wnd, kMaxWindowBytes);
        const uint32_t in_flight = in_flight_bytes();
        return (effective_wnd > in_flight) ? (effective_wnd - in_flight) : 0u;
    }

    void record_sent(uint32_t seq, std::vector<uint8_t> payload, uint64_t now_ms, bool is_fin = false) {
        const uint32_t len = static_cast<uint32_t>(payload.size()) + (is_fin ? 1u : 0u);
        if (len == 0u) {
            return;
        }
        if (unacked_.empty()) {
            retransmit_timer_start_ms_ = now_ms;
        }
        unacked_.push_back(TcpUnackedSegment{
            .seq = seq,
            .payload = std::move(payload),
            .sent_ms = now_ms,
            .is_fin = is_fin,
        });
        const uint32_t seg_end = seq + len;
        if (tcp_seq_lt(snd_nxt_, seg_end)) {
            snd_nxt_ = seg_end;
        }
    }

    [[nodiscard]] TcpAckAction on_ack(
        uint32_t ack_num,
        uint32_t peer_wnd,
        uint64_t now_ms,
        bool is_pure_ack = true) noexcept {
        const uint32_t prev_peer_wnd = peer_wnd_;
        peer_wnd_ = peer_wnd;
        if (peer_wnd == 0u) {
            if (!zero_wnd_active_) {
                zero_wnd_active_ = true;
                last_zero_wnd_probe_ms_ = now_ms;
            }
        } else {
            zero_wnd_active_ = false;
        }

        if (tcp_seq_lt(snd_una_, ack_num) && tcp_seq_le(ack_num, snd_nxt_)) {
            snd_una_ = ack_num;
            while (!unacked_.empty()) {
                auto& front = unacked_.front();
                const uint32_t seg_end = front.seq + front.seq_len();
                if (tcp_seq_le(seg_end, snd_una_)) {
                    unacked_.pop_front();
                } else if (tcp_seq_lt(front.seq, snd_una_)) {
                    const uint32_t acked_prefix = snd_una_ - front.seq;
                    if (acked_prefix < front.payload.size()) {
                        front.payload.erase(
                            front.payload.begin(),
                            front.payload.begin() + static_cast<std::ptrdiff_t>(acked_prefix));
                    } else {
                        front.payload.clear();
                    }
                    front.seq = snd_una_;
                    break;
                } else {
                    break;
                }
            }
            dup_ack_count_ = 0u;
            rto_ms_ = kBaseRtoMs;
            retry_count_ = 0u;
            retransmit_timer_start_ms_ = now_ms;
            return {};
        }

        // RFC 5681 §2: pure window updates (peer_wnd changed) are NOT duplicate ACKs.
        if (is_pure_ack &&
            ack_num == snd_una_ &&
            peer_wnd == prev_peer_wnd &&
            !unacked_.empty() &&
            peer_wnd > 0u) {
            ++dup_ack_count_;
            if (dup_ack_count_ >= 3u) {
                dup_ack_count_ = 0u;
                retransmit_timer_start_ms_ = now_ms;
                return TcpAckAction{
                    .kind = TcpAckAction::Kind::FastRetransmit,
                    .segment = &unacked_.front(),
                };
            }
        }
        return {};
    }

    [[nodiscard]] TcpRetransmitAction poll_retransmit(uint64_t now_ms) noexcept {
        if (zero_wnd_active_ && peer_wnd_ == 0u) {
            if (now_ms >= last_zero_wnd_probe_ms_ &&
                (now_ms - last_zero_wnd_probe_ms_) >= kZeroWindowProbeMs) {
                last_zero_wnd_probe_ms_ = now_ms;
                return TcpRetransmitAction{
                    .kind = TcpRetransmitAction::Kind::ZeroWindowProbe,
                    .segment = nullptr,
                    .probe_seq = snd_una_ - 1u,
                };
            }
            return {};
        }

        if (!unacked_.empty()) {
            if (now_ms >= retransmit_timer_start_ms_ &&
                (now_ms - retransmit_timer_start_ms_) >= rto_ms_) {
                if (retry_count_ >= kMaxRetries) {
                    return TcpRetransmitAction{
                        .kind = TcpRetransmitAction::Kind::AbortReset,
                        .segment = nullptr,
                        .probe_seq = 0u,
                    };
                }
                ++retry_count_;
                rto_ms_ = std::min(rto_ms_ * 2u, kMaxRtoMs);
                retransmit_timer_start_ms_ = now_ms;
                dup_ack_count_ = 0u;
                return TcpRetransmitAction{
                    .kind = TcpRetransmitAction::Kind::Retransmit,
                    .segment = &unacked_.front(),
                    .probe_seq = 0u,
                };
            }
        }
        return {};
    }

    [[nodiscard]] uint64_t next_timer_ms(uint64_t now_ms) const noexcept {
        constexpr uint64_t kInf = ~uint64_t{0u};
        if (zero_wnd_active_ && peer_wnd_ == 0u) {
            const uint64_t due = last_zero_wnd_probe_ms_ + kZeroWindowProbeMs;
            return (due > now_ms) ? (due - now_ms) : 0u;
        }
        if (!unacked_.empty()) {
            const uint64_t due = retransmit_timer_start_ms_ + rto_ms_;
            return (due > now_ms) ? (due - now_ms) : 0u;
        }
        return kInf;
    }

private:
    std::deque<TcpUnackedSegment> unacked_;
    uint32_t snd_una_ = 0u;
    uint32_t snd_nxt_ = 0u;
    uint32_t peer_wnd_ = 65535u;
    uint32_t dup_ack_count_ = 0u;
    uint64_t rto_ms_ = kBaseRtoMs;
    uint32_t retry_count_ = 0u;
    uint64_t retransmit_timer_start_ms_ = 0u;
    bool zero_wnd_active_ = false;
    uint64_t last_zero_wnd_probe_ms_ = 0u;
};

} // namespace qiv::devices
