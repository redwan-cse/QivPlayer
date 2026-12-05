// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <span>

namespace qiv::vmm {

class SerialUart16550 {
public:
    static constexpr uint16_t kCom1BasePort = 0x3F8;
    static constexpr uint16_t kCom1PortCount = 8;

    // Note: tx_cb and irq_cb are invoked without holding mutex_ and may run concurrently across vCPUs.
    SerialUart16550(std::function<void(uint8_t)> tx_cb, std::function<void()> irq_cb);

    [[nodiscard]] uint8_t read_port(uint16_t offset) noexcept;
    void write_port(uint16_t offset, uint8_t value) noexcept;
    void enqueue_rx(std::span<const uint8_t> bytes);

private:
    static constexpr size_t kMaxRxFifo = 4096;

    std::mutex mutex_;
    std::function<void(uint8_t)> tx_cb_;
    std::function<void()> irq_cb_;

    std::deque<uint8_t> rx_fifo_;
    uint8_t dll_ = 0x0C; // 9600 baud default divisor
    uint8_t dlm_ = 0x00;
    uint8_t ier_ = 0x00;
    uint8_t lcr_ = 0x03; // 8N1
    uint8_t mcr_ = 0x00;
    uint8_t scr_ = 0x00;
    bool fifo_enabled_ = false;
    bool thre_irq_pending_ = false;
};

} // namespace qiv::vmm
