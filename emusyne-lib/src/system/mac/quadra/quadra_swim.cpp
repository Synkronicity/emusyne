#include "quadra_bus.h"
#include "quadra_timing.h"
#include "helpers/audio_ring.h"
#include "helpers/hardware_session.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace macquadra {

// Load a DiskCopy-4.2 / raw floppy image into the drive (called from the bring-up probe).
// TODO(swim-floppy): the drive itself is not wired yet. The right implementation UPGRADES
// Jocasta's own APPLE_IWM component (component/misc/apple_iwm, already boots the classic Mac
// and Apple II) to model the Quadra's newer FDHD-style drive -- hardware speed control instead
// of the classic software-PWM zoned CLV, plus the SWIM ISM register interface on top of the
// IWM soft-switches. Reuse APPLE_IWM::FDD for the drive mechanics (track stepping, the drive-
// register sense mux in FDD::read_reg, the GCR read shifter in IWM::do_read) and add the ISM
// veneer here. Snow's swim/{mod,iwm,ism,drive}.rs are REFERENCE ONLY for the newer drive's
// behaviour -- do not port. See [[quadra700-bringup]].
bool core::swim_mount_floppy(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    const long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return false; }
    BUF b(static_cast<size_t>(sz));
    const bool rd = fread(b.ptr, 1, static_cast<size_t>(sz), f) == static_cast<size_t>(sz);
    fclose(f);
    if (!rd) return false;
    floppy::mac::DISC &d = iwm.my_disks.emplace_back();
    if (!d.load(path, b)) { iwm.my_disks.pop_back(); return false; }
    iwm.drive[0].disc = &d;
    return true;
}

// ISM phases register: low nibble = CA0/CA1/CA2/LSTRB values, high nibble = per-line output
// enables; a non-driven line keeps its old level. A LSTRB rising edge strobes the Sony
// command register addressed by the CA lines + head-select.
void core::swim_ism_phases(u8 data)
{
    swim.phases = data;
    const u8 en = data >> 4;
    if (en & 1) iwm.lines.CA0 = data & 1;
    if (en & 2) iwm.lines.CA1 = (data >> 1) & 1;
    if (en & 4) iwm.lines.CA2 = (data >> 2) & 1;
    if (en & 8) {
        const u8 lstrb = (data >> 3) & 1;
        if (lstrb && !iwm.lines.LSTRB && iwm.lines.ENABLE)
            iwm.selected_drive->write_reg(iwm.get_drive_reg());
        iwm.lines.LSTRB = lstrb;
    }
}

// ISM mode register side effects. Drive enable = motoron bit (0x80) gating the two select
// bits (0x02 internal / 0x04 external); head-select is mode bit 0x20 (the Quadra's SEL line
// comes from the SWIM, not VIA1); bit0 holds the FIFO cleared and re-arms the mark hunt, as
// does the start of a read action (0x08 up, 0x10 down) -- the driver clears between sectors.
void core::swim_ism_mode_effects(u8 prev_mode)
{
    const u8 devsel = (swim.ism_mode & 0x80) ? (swim.ism_mode >> 1) & 3 : 0;
    iwm.lines.ENABLE = devsel != 0;
    if (devsel == 1) iwm.selected_drive = &iwm.drive[0];
    else if (devsel == 2) iwm.selected_drive = &iwm.drive[1];
    if ((swim.ism_mode ^ prev_mode) & 0x20) iwm.write_HEADSEL((swim.ism_mode >> 5) & 1);
    // CLFIFO is a write STROBE, not a latched mode bit.
    if (swim.ism_mode & 0x01) {
        // CLFIFO empties the FIFO, clears the error latch AND re-arms the sync hunt. This is the
        // driver's explicit between-field reset -- without it nothing stops the gap bytes after a
        // field from streaming on and overrunning the 2-entry FIFO, which latches a sticky error.
        // (Entering the read action must NOT re-arm; the driver does that mid-field.)
        // CLFIFO empties the FIFO and clears the error latch. It does NOT restart the sync
        // hunt: the driver strobes it between the address-mark search and the data read.
        iwm.ism.pos = 0; iwm.ism.error = 0;
        swim.ism_mode &= static_cast<u8>(~0x01);
    }
    if ((swim.ism_mode & 0x18) == 0x08 && (prev_mode & 0x18) != 0x08) {
        iwm.ism.pos = 0;
        // Entering the read action re-arms the sync hunt: nothing reaches the FIFO until the
        // next A1, 0x4489, comes under the head. The .Sony MFM reader does stop-action / CLFIFO /
        // start-action between fields and then expects the very first bytes it pops to BE the
        // next mark run. Re-arming is MFM-only, gated on the drive's own GCR/MFM mode bit,
        // commands 0x9/0xd: MFM carries hard byte phase that only a 0x4489 missing-clock mark
        // can re-establish. GCR is self-clocking: a symbol simply ends when the MSB reaches 1,
        // so it re-locks within a byte and has no phase to hunt for.
        if (iwm.selected_drive->mfm) {
            iwm.ism.await_mark = 1;
            iwm.mfm_cnt = -1;
            iwm.mfm_sh = 0;
            iwm.mfm_sync_run = 0;
        }
        iwm.regs.shifter = 0;
    }
}

u8 core::swim_access(u32 reg, u8 data, bool write, bool has_effect)
{
    if (has_effect) iwm.catch_up(cpu.live_icount);
    if (swim.ism_mode & 0x40) {
        // The SWIM's ISM register file is: 0 data, 1 mark, 2 error read-to-clear, 3 param,
        // 4 phases, 5 setup, 6 mode, 7 handshake: RDDATA + fifo-fullness. The .Sony driver
        // programs 16 timing bytes through reg3 and reads them back before starting a transfer.
        if (write) {
            const u8 prev_mode = swim.ism_mode;
            switch (reg & 7) {
                case 3:                         swim.ism_param[swim.ism_param_idx] = data;
                        swim.ism_param_idx = (swim.ism_param_idx + 1) & 15; break;
                case 4: swim_ism_phases(data); break;
                case 5: swim.ism_setup = data; break;
                case 6: swim.ism_mode &= static_cast<u8>(~data); // mode0: clear bits (bit6 -> IWM)
                        swim.ism_param_idx = 0;
                        swim_ism_mode_effects(prev_mode); break;
                case 7: swim.ism_mode |= data; // mode1: set bits
                        swim_ism_mode_effects(prev_mode); break;
                default: break;
            }
            return 0;
        }
        switch (reg & 7) {
            case 0: { u16 r = iwm.ism_pop(); if (r == 0xFFFF) iwm.ism.error |= 4;
                      else if (r & 0x100) iwm.ism.error |= 2; return static_cast<u8>(r); }
            case 1: { u16 r = iwm.ism_pop(); if (r == 0xFFFF) iwm.ism.error |= 4;
                      return static_cast<u8>(r); }
            case 2: { u8 e = iwm.ism.error; iwm.ism.error = 0; return e; }
            case 3: { u8 r = swim.ism_param[swim.ism_param_idx];
                      swim.ism_param_idx = (swim.ism_param_idx + 1) & 15; return r; }
            case 4: return swim.phases;
            case 5: return swim.ism_setup;
            case 6: return swim.ism_mode;
            case 7: return iwm.ism_handshake();
            default: return 0xFF;
        }
    }

    // SWIM's IWM->ISM escape: the ROM flips to ISM by writing the 0x40-bit pattern 1,0,1,1 to reg 15.
    if (write && reg == 0xF) {
        const u8 prev = swim.ism_switch_count;
        switch (swim.ism_switch_count) {
            case 0: case 2: if (data & 0x40) swim.ism_switch_count++; break;
            case 1: if (!(data & 0x40)) swim.ism_switch_count++; break;
            case 3: if (data & 0x40) { swim.ism_mode |= 0x40; } break;
        }
        if (swim.ism_switch_count != prev + 1) swim.ism_switch_count = 0;
        if (swim.ism_mode & 0x40) return 0;
    }

    if (write) { iwm.do_write(reg << 9, 0xFF, data); return 0; }
    const u8 iwmrv = static_cast<u8>(iwm.do_read(reg << 9, 0xFF, 0, has_effect) & 0xFF);

    return iwmrv;
}


} // namespace macquadra
