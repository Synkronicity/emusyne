// ISA Plug and Play: a real Windows-era SB16 announces its own identity and its own resource
// requirements over ports 279h/A79h, and Windows binds the driver from the identity rather than
// from a probe. A real PnP card comes up inactive and waits to be configured; DOS games expect
// 220h to answer the moment the machine is on, as it would on a card left configured by its DOS
// initialisation TSR.

#include <cstring>

#include "pc_bus.h"

namespace PC {

// EISA-compressed "PNPB003": the generic Sound Blaster 16 identity. MSDET's SB16AWE.INF binds
// *PNPB003 to PNPB003_Device, sb16.vxd with sb16snd.drv and sbfm.drv over it.
static constexpr u8 PNP_VENDOR[4] = {0x41, 0xD0, 0xB0, 0x03};
static constexpr u8 PNP_SERIAL[4] = {0x01, 0x00, 0x00, 0x00};

// The 32-byte LFSR sequence that moves every card from Wait-for-Key into Sleep. A card that has
// not seen the whole sequence, in order, ignores the bus entirely.
static constexpr u8 PNP_INIT_KEY[32] = {
    0x6A, 0xB5, 0xDA, 0xED, 0xF6, 0xFB, 0x7D, 0xBE, 0xDF, 0x6F, 0x37, 0x1B,
    0x0D, 0x86, 0xC3, 0x61, 0xB0, 0x58, 0x2C, 0x16, 0x8B, 0x45, 0xA2, 0xD1,
    0xE8, 0x74, 0x3A, 0x9D, 0xCE, 0xE7, 0x73, 0x39};

// The serial identifier's ninth byte, over the preceding 64 bits, LSB first. Same LFSR the
// initiation key is generated from: the host recomputes it during isolation and drops any card
// whose checksum disagrees, which is how it detects two cards driving the bus at once.
static u8 pnp_checksum(const u8 *id8) {
    u8 lfsr = 0x6A;
    for (u32 byte = 0; byte < 8; byte++)
        for (u32 bit = 0; bit < 8; bit++) {
            const u8 in = static_cast<u8>((id8[byte] >> bit) & 1);
            const u8 next = static_cast<u8>((lfsr ^ (lfsr >> 1) ^ in) & 1);
            lfsr = static_cast<u8>((lfsr >> 1) | (next << 7));
        }
    return lfsr;
}

// The resource data stream, read a byte at a time out of register 04h. It opens with the same
// nine identifier bytes the isolation protocol hands over.
void core::isapnp_build_resources() {
    u8 *out = isapnp.rom;
    u32 n = 0;
    auto put = [&](u8 v) { if (n < sizeof isapnp.rom) out[n++] = v; };

    u8 id[9];
    std::memcpy(id, PNP_VENDOR, 4);
    std::memcpy(id + 4, PNP_SERIAL, 4);
    id[8] = pnp_checksum(id);
    for (u8 b : id) put(b);

    put(0x0A); put(0x10); put(0x00); // PnP version 1.0, vendor revision 0

    static constexpr char name[] = "Sound Blaster 16";
    put(0x82); // large item: ANSI identifier string
    put(static_cast<u8>(sizeof name - 1));
    put(0x00);
    for (u32 i = 0; i < sizeof name - 1; i++) put(static_cast<u8>(name[i]));

    put(0x15); // logical device ID, 5 bytes
    for (u8 b : PNP_VENDOR) put(b);
    put(0x02); // supports the I/O range-check register

    auto io_window = [&](u16 base, u8 len) {
        put(0x47); // I/O port descriptor, 7 bytes
        put(0x01); // full 16-bit address decode
        put(static_cast<u8>(base)); put(static_cast<u8>(base >> 8));
        put(static_cast<u8>(base)); put(static_cast<u8>(base >> 8));
        put(0x01); // alignment
        put(len);
    };
    io_window(0x220, 0x10); // DSP and mixer
    io_window(0x330, 0x02); // MPU-401 MIDI
    io_window(0x388, 0x04); // OPL3

    put(0x22); put(0x20); put(0x00); // IRQ mask: 5 only
    put(0x2A); put(0x02); put(0x08); // 8-bit DMA: channel 1, count by byte
    put(0x2A); put(0x20); put(0x0A); // 16-bit DMA: channel 5, count by word

    put(0x79); // end tag
    put(0x00); // no stream checksum
    isapnp.rom_len = n;
}

void core::isapnp_reset() {
    isapnp = isapnp_t{};
    isapnp_build_resources();
}

// On the real board the interrupt and DMA the host selected in registers 70h/74h/75h drive the
// same steering logic the mixer's IRQ- and DMA-select registers report, so the two always agree;
// a driver is entitled to read 80h/81h back and believe them.
void core::isapnp_apply_config() {
    auto reg = [&](u8 index) -> u8 {
        return (index >= 0x31 && index - 0x31u < sizeof isapnp.config) ? isapnp.config[index - 0x31] : 0;
    };
    switch (reg(0x70) & 0x0F) { // IRQ select, mixer 80h
        case 2: sb16.mixer[0x80] = 0x01; break;
        case 5: sb16.mixer[0x80] = 0x02; break;
        case 7: sb16.mixer[0x80] = 0x04; break;
        case 10: sb16.mixer[0x80] = 0x08; break;
        default: break;
    }
    u8 dma = 0;
    switch (reg(0x74) & 0x07) { // 8-bit channel, mixer 81h low nibble
        case 0: dma |= 0x01; break;
        case 1: dma |= 0x02; break;
        case 3: dma |= 0x08; break;
        default: break;
    }
    switch (reg(0x75) & 0x07) { // 16-bit channel, high nibble
        case 5: dma |= 0x20; break;
        case 6: dma |= 0x40; break;
        case 7: dma |= 0x80; break;
        default: break;
    }
    if (dma) sb16.mixer[0x81] = dma;
}

// A write to 279h is always an address, in every state; it is how the initiation key arrives.
void core::isapnp_address_write(u8 val) {
    if (isapnp.phase == isapnp_t::state::wait_key) {
        // A mismatch restarts the match, but a byte that is itself the start of the key counts as
        // that start; hosts send two 00h writes first.
        if (val == PNP_INIT_KEY[isapnp.key_pos]) {
            if (++isapnp.key_pos == sizeof PNP_INIT_KEY) {
                isapnp.key_pos = 0;
                isapnp.phase = isapnp_t::state::sleep;
            }
        } else {
            isapnp.key_pos = (val == PNP_INIT_KEY[0]) ? 1 : 0;
        }
        return;
    }
    isapnp.addr = val;
}

void core::isapnp_data_write(u8 val) {
    if (isapnp.phase == isapnp_t::state::wait_key) return;
    switch (isapnp.addr) {
        case 0x00:
            // Set the relocatable read-data port. The host programs address bits 9:2; the low two
            // are always 1, so the port always lands on an address ending 11b (203h, 207h, ...).
            isapnp.read_port = static_cast<u16>((val << 2) | 3);
            break;
        case 0x02: // configuration control
            if (val & 0x01) { // reset every logical device's configuration
                isapnp.active = false;
                std::memset(isapnp.config, 0, sizeof isapnp.config);
            }
            if (val & 0x02) { // back to Wait for Key
                isapnp.phase = isapnp_t::state::wait_key;
                isapnp.key_pos = 0;
            }
            if (val & 0x04) { // full reset: the CSN goes too
                isapnp.csn = 0;
                isapnp.active = false;
            }
            break;
        case 0x03: { // Wake[CSN]
            const bool mine = (val == isapnp.csn);
            // CSN 0 calls every card that has not been given one; that is the isolation round.
            if (val == 0 && isapnp.csn == 0) {
                isapnp.phase = isapnp_t::state::isolation;
                isapnp.iso_bit = 0;
                isapnp.iso_second = false;
            } else if (mine && val != 0) {
                isapnp.phase = isapnp_t::state::config;
            } else {
                isapnp.phase = isapnp_t::state::sleep;
            }
            isapnp.rom_pos = 0;
            break;
        }
        case 0x06: // Card Select Number: assigning one ends this card's isolation
            isapnp.csn = val;
            if (isapnp.phase == isapnp_t::state::isolation) isapnp.phase = isapnp_t::state::config;
            break;
        case 0x07:
            isapnp.ld = val;
            break;
        case 0x30:
            isapnp.active = (val & 1) != 0;
            if (isapnp.active) isapnp_apply_config();
            break;
        default:
            if (isapnp.addr >= 0x31 && isapnp.addr - 0x31u < sizeof isapnp.config)
                isapnp.config[isapnp.addr - 0x31] = val;
            break;
    }
}

// Reads come from the relocatable read-data port, never from 279h.
u8 core::isapnp_data_read() {
    switch (isapnp.addr) {
        case 0x01: { // serial isolation
            if (isapnp.phase != isapnp_t::state::isolation || isapnp.iso_bit >= 72) return 0x00;
            u8 id[9];
            std::memcpy(id, PNP_VENDOR, 4);
            std::memcpy(id + 4, PNP_SERIAL, 4);
            id[8] = pnp_checksum(id);
            const bool one = (id[isapnp.iso_bit >> 3] >> (isapnp.iso_bit & 7)) & 1;
            // Two reads per bit: a card holding a 1 drives 55h then AAh, and a card holding a 0
            // drives nothing at all.
            const u8 value = one ? (isapnp.iso_second ? 0xAA : 0x55) : 0x00;
            if (isapnp.iso_second) isapnp.iso_bit++;
            isapnp.iso_second = !isapnp.iso_second;
            return value;
        }
        case 0x04: // resource data, one byte per read
            return isapnp.rom_pos < isapnp.rom_len ? isapnp.rom[isapnp.rom_pos++] : 0xFF;
        case 0x05: // status: bit 0 says the next resource byte is ready
            return 0x01;
        case 0x06:
            return isapnp.csn;
        case 0x07:
            return isapnp.ld;
        case 0x30:
            return isapnp.active ? 0x01 : 0x00;
        default:
            if (isapnp.addr >= 0x31 && isapnp.addr - 0x31u < sizeof isapnp.config)
                return isapnp.config[isapnp.addr - 0x31];
            return 0x00;
    }
}

// MPU-401, at the SB16's 330h: UART mode is all any Windows or DOS driver of the era asked of the
// card; Creative never implemented the intelligent mode of the original Roland part.

void core::mpu401_reset() {
    mpu.uart = false;
    mpu.rx_head = mpu.rx_tail = 0;
}

void core::mpu401_push(u8 val) {
    const u8 next = static_cast<u8>((mpu.rx_tail + 1) & (sizeof mpu.rx - 1));
    if (next == mpu.rx_head) return; // full: drop, as the real FIFO does
    mpu.rx[mpu.rx_tail] = val;
    mpu.rx_tail = next;
}

u8 core::mpu401_read(u16 port) {
    if (port & 1) {
        // Status: bit 7 clear means a byte is waiting to be read, bit 6 clear means the command
        // port will accept a write. Both are active low.
        return static_cast<u8>((mpu.rx_head == mpu.rx_tail ? 0x80 : 0x00) | 0x00);
    }
    if (mpu.rx_head == mpu.rx_tail) return 0xFF;
    const u8 value = mpu.rx[mpu.rx_head];
    mpu.rx_head = static_cast<u8>((mpu.rx_head + 1) & (sizeof mpu.rx - 1));
    return value;
}

void core::mpu401_write(u16 port, u8 val) {
    if (!(port & 1)) {
        // Data. In UART mode this is a MIDI byte on its way out.
        return;
    }
    switch (val) {
        case 0xFF: // reset
            mpu401_reset();
            mpu401_push(0xFE); // the acknowledgement every driver waits for
            break;
        case 0x3F: // enter UART mode
            mpu.uart = true;
            mpu401_push(0xFE);
            break;
        default:
            // Intelligent-mode commands are acknowledged; a driver that gets its FEh proceeds.
            if (!mpu.uart) mpu401_push(0xFE);
            break;
    }
}

} // namespace PC
