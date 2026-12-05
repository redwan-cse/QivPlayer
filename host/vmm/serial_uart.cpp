// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vmm/serial_uart.hpp"

#include <utility>

namespace qiv::vmm {

SerialUart16550::SerialUart16550(
    std::function<void(uint8_t)> tx_cb,
    std::function<void()> irq_cb)
    : tx_cb_(std::move(tx_cb)), irq_cb_(std::move(irq_cb)) {}

uint8_t SerialUart16550::read_port(uint16_t offset) noexcept {
    std::lock_guard lock(mutex_);
    const bool dlab = (lcr_ & 0x80u) != 0;

    switch (offset & 0x07u) {
    case 0: // RBR or DLL
        if (dlab) {
            return dll_;
        }
        if (rx_fifo_.empty()) {
            return 0x00u;
        }
        {
            const uint8_t ch = rx_fifo_.front();
            rx_fifo_.pop_front();
            return ch;
        }
    case 1: // IER or DLM
        return dlab ? dlm_ : ier_;
    case 2: { // IIR
        uint8_t iir = fifo_enabled_ ? 0xC0u : 0x00u;
        if ((ier_ & 0x01u) != 0 && !rx_fifo_.empty()) {
            iir |= 0x04u; // Received Data Available
        } else if ((ier_ & 0x02u) != 0 && thre_irq_pending_) {
            iir |= 0x02u; // Transmitter Holding Register Empty
            thre_irq_pending_ = false;
        } else {
            iir |= 0x01u; // No interrupt pending
        }
        return iir;
    }
    case 3: // LCR
        return lcr_;
    case 4: // MCR
        return mcr_;
    case 5: { // LSR: TEMT (0x40) | THRE (0x20) | DR (0x01)
        uint8_t lsr = 0x60u;
        if (!rx_fifo_.empty()) {
            lsr |= 0x01u;
        }
        return lsr;
    }
    case 6: { // MSR
        if ((mcr_ & 0x10u) != 0) {
            // 16550A loopback mode: MCR[1]=RTS->CTS(4), MCR[0]=DTR->DSR(5),
            // MCR[2]=OUT1->RI(6), MCR[3]=OUT2->DCD(7).
            uint8_t msr = 0;
            if ((mcr_ & 0x02u) != 0) msr |= 0x10u; // CTS
            if ((mcr_ & 0x01u) != 0) msr |= 0x20u; // DSR
            if ((mcr_ & 0x04u) != 0) msr |= 0x40u; // RI
            if ((mcr_ & 0x08u) != 0) msr |= 0x80u; // DCD
            return msr;
        }
        return 0xB0u; // DCD | DSR | CTS asserted
    }
    case 7: // SCR
        return scr_;
    default:
        return 0xFFu;
    }
}

void SerialUart16550::write_port(uint16_t offset, uint8_t value) noexcept {
    bool emit_tx = false;
    bool fire_irq = false;

    {
        std::lock_guard lock(mutex_);
        const bool dlab = (lcr_ & 0x80u) != 0;
        const auto has_pending_irq = [&]() noexcept {
            return ((ier_ & 0x01u) != 0 && !rx_fifo_.empty()) ||
                   ((ier_ & 0x02u) != 0 && thre_irq_pending_);
        };
        const auto out2_enabled = [&]() noexcept { return (mcr_ & 0x08u) != 0; };

        switch (offset & 0x07u) {
        case 0: // THR or DLL
            if (dlab) {
                dll_ = value;
            } else if ((mcr_ & 0x10u) != 0) {
                // Loopback mode: echo into RX FIFO for Linux 8250 autoconfig.
                if (rx_fifo_.size() < kMaxRxFifo) {
                    rx_fifo_.push_back(value);
                }
                if ((ier_ & 0x01u) != 0 && out2_enabled()) {
                    fire_irq = true;
                }
            } else {
                emit_tx = true;
                thre_irq_pending_ = true;
                if ((ier_ & 0x02u) != 0 && out2_enabled()) {
                    fire_irq = true;
                }
            }
            break;
        case 1: // IER or DLM
            if (dlab) {
                dlm_ = value;
            } else {
                const uint8_t prev_ier = ier_;
                ier_ = value & 0x0Fu;
                if ((ier_ & 0x02u) != 0 && (prev_ier & 0x02u) == 0) {
                    thre_irq_pending_ = true;
                }
                if (has_pending_irq() && out2_enabled()) {
                    fire_irq = true;
                }
            }
            break;
        case 2: // FCR
            fifo_enabled_ = (value & 0x01u) != 0;
            if ((value & 0x02u) != 0) {
                rx_fifo_.clear();
            }
            if ((value & 0x04u) != 0) {
                thre_irq_pending_ = false;
            }
            break;
        case 3: // LCR
            lcr_ = value;
            break;
        case 4: { // MCR
            const bool prev_out2 = out2_enabled();
            mcr_ = value;
            if (!prev_out2 && out2_enabled() && has_pending_irq()) {
                fire_irq = true;
            }
            break;
        }
        case 7: // SCR
            scr_ = value;
            break;
        default:
            break;
        }
    }

    if (emit_tx && tx_cb_) {
        tx_cb_(value);
    }
    if (fire_irq && irq_cb_) {
        irq_cb_();
    }
}

void SerialUart16550::enqueue_rx(std::span<const uint8_t> bytes) {
    bool fire_irq = false;
    {
        std::lock_guard lock(mutex_);
        for (uint8_t b : bytes) {
            if (rx_fifo_.size() < kMaxRxFifo) {
                rx_fifo_.push_back(b);
            }
        }
        if ((ier_ & 0x01u) != 0 && !rx_fifo_.empty() && (mcr_ & 0x08u) != 0) {
            fire_irq = true;
        }
    }
    if (fire_irq && irq_cb_) {
        irq_cb_();
    }
}

} // namespace qiv::vmm
