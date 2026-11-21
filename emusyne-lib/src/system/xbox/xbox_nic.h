#pragma once
#include <algorithm>
#include <vector>
#include "helpers/int.h"
#include "helpers/report_unmodelled.h"

namespace XBOX::NVNET {
// The Ethernet controller's registers (BAR0, 1 KiB) and descriptors are the first nForce
// controller's, 10DE:01C3: 8-byte descriptors, a buffer's bus address and then flags (bits 31-16)
// over a length (15-0). Interrupt and MII status clear the bits written as ones.
// Transmit: a kick walks the transmit ring while its descriptors are VALID, gathers their buffers
// into a frame up to the one marked LASTPACKET, clears VALID in each and raises TX_OK; a descriptor
// holds the length less one. Receive: a frame goes into the buffer of the next AVAIL descriptor,
// whose length is the buffer's size; the descriptor is written back with AVAIL clear,
// DESCRIPTORVALID and the frame's length, and RX is raised.
struct mac {
    static constexpr u32 size = 0x400;
    enum : u32 {
        irq_status = 0x000, irq_mask = 0x004, transmitter_control = 0x084, transmitter_status = 0x088,
        receiver_control = 0x094, receiver_status = 0x098, tx_ring = 0x100, rx_ring = 0x104, ring_sizes = 0x108,
        setup5 = 0x130, txrx_control = 0x144, mii_status = 0x180, mii_control = 0x190, mii_data = 0x194,
    };
    static constexpr u32 irq_rx_error = 0x01, irq_rx = 0x02, irq_rx_nobuf = 0x04, irq_tx_error = 0x08;
    static constexpr u32 irq_tx_ok = 0x10, irq_link = 0x40;
    static constexpr u32 irq_modeled = irq_rx | irq_tx_ok | irq_link;
    static constexpr u32 irq_never_due = irq_rx_error | irq_rx_nobuf | irq_tx_error;
    static constexpr u32 txrx_kick = 0x1, txrx_idle = 0x8, txrx_reset = 0x10;
    static constexpr u32 mii_busy = 0x8000, mii_write = 0x400, mii_linkchange = 0x8;
    // Reads set once the controller has settled after TxRxControl's setup write; the driver waits.
    static constexpr u32 setup5_ready = 0x80000000;
    static constexpr u32 tx_valid = 0x80000000, tx_errors = 0x7cf80000, tx_lastpacket = 0x00010000;
    static constexpr u32 rx_avail = 0x80000000, rx_descriptor_valid = 0x00010000;
    // The PHY answers at this MII address; the others read as absent (all ones).
    static constexpr u8 phy_address = 1;
    struct memory {
        void *opaque;
        bool (*read)(void *, u32 address, void *data, u32 size);
        bool (*write)(void *, u32 address, const void *data, u32 size);
    };
    u32 regs[size / 4]{};
    u16 phy[32]{};
    u32 tx_next{}, rx_next{};
    bool cable{}, kick{};
    std::vector<u8> sending;
    void reset() {
        const bool plugged = cable;
        *this = {};
        phy[0] = 0x3100; // control: 100 Mb/s, autonegotiation on, full duplex
        phy[2] = 0x0000; // identifier
        phy[3] = 0x0000;
        phy[4] = 0x01e1; // advertising 10/100 half/full
        connect(plugged, false);
    }

    void connect(bool plugged, bool announce = true) {
        cable = plugged;
        phy[1] = plugged ? 0x782d : 0x7809; // status: 10/100 half/full capable, autonegotiation able (+ link, complete)
        phy[5] = plugged ? 0x41e1 : 0x0000; // link partner: acknowledged, 10/100 half/full
        if (announce) {
            regs[mii_status / 4] |= mii_linkchange;
            regs[irq_status / 4] |= irq_link;
        }
    }

    [[nodiscard]] bool irq() const { return (regs[irq_status / 4] & regs[irq_mask / 4]) != 0; }
    [[nodiscard]] bool receiving() const { return cable && (regs[receiver_control / 4] & 1); }
    bool read(u32 offset, u8 width, u32 &value) const {
        if ((width != 1 && width != 2 && width != 4) || (offset & (width - 1)) || offset >= size) return false;
        const u32 word = offset & ~3u, shift = (offset & 3) * 8;
        u32 reg;
        switch (word) {
            case transmitter_status: case receiver_status: reg = 0; break; // idle
            case txrx_control: reg = regs[word / 4] | txrx_idle; break;
            case setup5: reg = regs[word / 4] | setup5_ready; break;
            default: reg = regs[word / 4]; break;
        }
        value = width == 4 ? reg : (reg >> shift) & ((1u << (width * 8)) - 1);
        return true;
    }

    bool write(u32 offset, u8 width, u32 value) {
        if ((width != 1 && width != 2 && width != 4) || (offset & (width - 1)) || offset >= size) return false;
        const u32 word = offset & ~3u, shift = (offset & 3) * 8;
        const u32 lanes = (width == 4 ? 0xffffffffu : (1u << (width * 8)) - 1) << shift;
        value = (value << shift) & lanes;
        u32 &reg = regs[word / 4];
        switch (word) {
            case irq_status: case mii_status: reg &= ~value; return true;
            case irq_mask:
                reg = (reg & ~lanes) | value;
                if (const u32 unmodelled = reg & ~(irq_modeled | irq_never_due))
                    report_unmodelled("nForce Ethernet", "interrupts never raised enabled", unmodelled);
                return true;
            case transmitter_status: case receiver_status: return true;
            case txrx_control:
                if (value & txrx_kick) kick = true;
                if (value & txrx_reset) {
                    tx_next = rx_next = 0;
                    sending.clear();
                }
                reg = (reg & ~lanes) | (value & ~(txrx_kick | txrx_reset));
                return true;
            case tx_ring: tx_next = 0; reg = (reg & ~lanes) | value; return true;
            case rx_ring: rx_next = 0; reg = (reg & ~lanes) | value; return true;
            case mii_control: {
                value |= reg & ~lanes;
                const u8 address = (value >> 5) & 31, index = value & 31;
                if (value & mii_write) {
                    if (address == phy_address) phy_write(index, static_cast<u16>(regs[mii_data / 4]));
                } else {
                    regs[mii_data / 4] = address == phy_address ? phy[index] : 0xffff;
                }
                reg = value & ~mii_busy;
                return true;
            }
            default: reg = (reg & ~lanes) | value; return true;
        }
    }

    template<class Send> bool transmit(const memory &m, Send &&send) {
        kick = false;
        if (!(regs[transmitter_control / 4] & 1)) return true;
        const u32 base = regs[tx_ring / 4], count = (regs[ring_sizes / 4] & 0xffff) + 1;
        bool completed = false;
        for (u32 n = 0; n < count; ++n) {
            const u32 at = base + tx_next * 8;
            u32 d[2];
            if (!m.read(m.opaque, at, d, 8)) return false;
            if (!(d[1] & tx_valid)) break;
            const u32 length = (d[1] & 0xffff) + 1, was = static_cast<u32>(sending.size());
            if (was + length > 0x10000) sending.clear();
            sending.resize(sending.size() + length);
            if (!m.read(m.opaque, d[0], sending.data() + sending.size() - length, length)) return false;
            const u32 done = d[1] & ~(tx_valid | tx_errors);
            if (!m.write(m.opaque, at + 4, &done, 4)) return false;
            tx_next = (tx_next + 1) % count;
            completed = true;
            if (d[1] & tx_lastpacket) {
                if (cable) send(sending);
                sending.clear();
            }
        }
        if (completed) regs[irq_status / 4] |= irq_tx_ok;
        return true;
    }

    // padded to Ethernet's 60-byte minimum
    bool receive(const memory &m, const u8 *frame, u32 size) {
        if (!receiving()) return false;
        const u32 base = regs[rx_ring / 4], count = (regs[ring_sizes / 4] >> 16) + 1, at = base + rx_next * 8;
        u32 d[2];
        if (!m.read(m.opaque, at, d, 8) || !(d[1] & rx_avail)) return false;
        const u32 room = d[1] & 0xffff, length = std::min<u32>(std::max<u32>(size, 60), room);
        const u32 data = std::min<u32>(size, length);
        static constexpr u8 zeros[60]{};
        const u32 flags = rx_descriptor_valid | length;
        if (m.write(m.opaque, d[0], frame, data) && (data == length || m.write(m.opaque, d[0] + data, zeros, length - data)))
            m.write(m.opaque, at + 4, &flags, 4);
        rx_next = (rx_next + 1) % count;
        regs[irq_status / 4] |= irq_rx;
        return true;
    }

private:
    void phy_write(u8 index, u16 value) {
        switch (index) {
            case 0: phy[0] = value & ~0x8200; return; // reset and restart-autonegotiation self-clear
            case 1: case 2: case 3: case 5: return; // read-only
            default: phy[index] = value; return;
        }
    }
};

// First-generation nForce Ethernet PCI function.
struct pci_config {
    u32 memory_bar{}, io_bar{1};
    u16 command{};
    u8 interrupt_line{};
    bool profile_read{};
    bool read(u8 offset, u32 &value) {
        if (offset >= 0x40) profile_read = true;
        switch (offset) {
            case 0x00: value = 0x01c310de; return true;
            case 0x04: value = 0x00b00000 | command; return true;
            case 0x08: value = 0x020000b1; return true;
            case 0x10: value = memory_bar; return true;
            case 0x14: value = io_bar; return true;
            case 0x34: value = 0x44; return true;
            case 0x3c: value = 0x14010100 | interrupt_line; return true;
            case 0x44: value = 0xfe020001; return true;
            case 0x4c: value = 4; return true;
            default: value = 0; return true;
        }
    }

    bool write(u8 offset, u32 value, u32 mask) {
        const auto merge = [&](u32 old) { return (old & ~mask) | (value & mask); };
        switch (offset) {
            case 0x00: case 0x08: case 0x0c: case 0x34: case 0x44: return true;
            case 0x04:
                if (value & mask & 0xfff8) return false;
                command = merge(command) & 7;
                return true;
            case 0x10: memory_bar = merge(memory_bar) & 0xfffffc00; return true;
            case 0x14: io_bar = (merge(io_bar) & 0xfffffff8) | 1; return true;
            case 0x18: case 0x1c: case 0x20: case 0x24:
            case 0x28: case 0x2c: case 0x30: case 0x38: return true;
            case 0x3c: interrupt_line = merge(interrupt_line); return true;
            case 0x4c: return (value & mask) == (4u & mask);
            default: return offset >= 0x40 && !(value & mask);
        }
    }
};
}
