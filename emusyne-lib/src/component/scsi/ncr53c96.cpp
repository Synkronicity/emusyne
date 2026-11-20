#include <cstdio>
#include <cstring>

#include "ncr53c96.h"

namespace SCSI {
// Status register.
static constexpr u8 S_PHASE_MASK = 0x07;
static constexpr u8 S_TC0 = 0x10;
static constexpr u8 S_INT = 0x80; // interrupt pending, mirrors the IRQ line

// Interrupt status register.
static constexpr u8 I_SELECTED = 0x01;
static constexpr u8 I_FUNCTION = 0x08; // function complete
static constexpr u8 I_BUS = 0x10; // bus service
static constexpr u8 I_DISCONNECT = 0x20; // also: selection timed out -- nobody at that ID
static constexpr u8 I_SCSI_RESET = 0x80;

// Commands (the DMA-enable bit 7 is masked off before dispatch).
static constexpr u8 CM_NOP = 0x00;
static constexpr u8 CM_FLUSH_FIFO = 0x01;
static constexpr u8 CM_RESET = 0x02;
static constexpr u8 CM_RESET_BUS = 0x03;
static constexpr u8 CD_SELECT = 0x41;
static constexpr u8 CD_SELECT_ATN = 0x42;
static constexpr u8 CD_SELECT_ATN_STOP = 0x43;
static constexpr u8 CI_XFER = 0x10; // transfer info
static constexpr u8 CI_COMPLETE = 0x11; // command complete sequence
static constexpr u8 CI_MSG_ACCEPT = 0x12;
static constexpr u8 CI_PAD = 0x18;

// Roughly 250ms of the driver's own timeout, in CPU cycles at 25-40MHz. The exact value is
// not observable -- the Mac only cares that selecting an empty ID eventually reports
// DISCONNECT rather than hanging -- but it must not be instant, or the probe outruns it.
static constexpr i64 SELECT_TIMEOUT_CYCLES = 200000;

void ncr53c96::reset()
{
    reset_chip();
    for (auto &t : targets) { /* media stays mounted across a chip reset */ }
}

void ncr53c96::reset_chip()
{
    status = 0; istatus = 0; seq_step = 0;
    config1 = config2 = config3 = 0;
    clock_conv = sync_period = sync_offset = timeout = 0;
    bus_id = 0; command = 0;
    tcount = tcounter = 0;
    fifo_pos = 0;
    cur_phase = phase::bus_free;
    sel_target = nullptr;
    cdb_len = 0; data_pos = 0; scsi_status = 0;
    data_in.clear(); data_out.clear();
    drq = false; sel_timer = 0;
    clear_irq();
}

void ncr53c96::set_irq(u8 flags)
{
    istatus |= flags;
    status |= S_INT;
    if (!irq) {
        irq = true;
        if (irq_out.func) irq_out.func(irq_out.ptr, 1);
    }
}

void ncr53c96::clear_irq()
{
    istatus = 0;
    status = static_cast<u8>(status & ~S_INT);
    if (irq) {
        irq = false;
        if (irq_out.func) irq_out.func(irq_out.ptr, 0);
    }
}

u8 ncr53c96::fifo_pop()
{
    if (!fifo_pos) return 0;
    const u8 v = fifo[0];
    for (u32 i = 1; i < fifo_pos; i++) fifo[i - 1] = fifo[i];
    fifo_pos--;
    if (cur_phase == phase::data_in && data_pos >= data_in.size() && !fifo_pos) {
        set_phase(phase::status);
        drq = false;
    }
    return v;
}

void ncr53c96::set_phase(phase p)
{
    cur_phase = p;
    if (p == phase::bus_free) status = static_cast<u8>(status & ~S_PHASE_MASK);
    else status = static_cast<u8>((status & ~S_PHASE_MASK) | (static_cast<u8>(p) & S_PHASE_MASK));
}

u8 ncr53c96::read(u32 reg, bool has_effect)
{
    switch (reg & 0xF) {
        case 0: return static_cast<u8>(tcounter & 0xFF);
        case 1: return static_cast<u8>((tcounter >> 8) & 0xFF);
        case 2: { // FIFO
            if (!has_effect) return fifo_pos ? fifo[0] : 0;
            return fifo_pop();
        }
        case 3: return command;
        case 4:
            // TC0 (bit 4) reflects the live transfer counter being zero -- it is not a
            // latched flag. The ROM's post-reset check reads it this way.
            return static_cast<u8>((status & ~S_TC0) | (tcounter == 0 ? S_TC0 : 0));
        case 5: { // interrupt status -- reading clears it and the IRQ line
            const u8 v = istatus;
            if (has_effect) {
                if (v) seq_step = 0;
                clear_irq();
            }
            return v;
        }
        case 6: return seq_step;
        case 7:
            // FIFO flags (low 5 bits = byte count). During a pseudo-DMA data-in burst the chip
            // has pulled the transfer into its 16-byte FIFO; a driver that gates on the FIFO
            // watermark (bit 4 = the FIFO holds a full 16-byte burst) before draining DAFB's
            // window needs to see it. We stream straight from data_in, so report the staged depth
            // capped at the FIFO size. The ROM SCSI Manager polls TC0/istatus instead and never
            // reads this in data-in, so it is unaffected.
            if (command == (CI_XFER | 0x80) &&
                (cur_phase == phase::data_in ||
                 (cur_phase == phase::status && data_pos < data_in.size()))) {
                // Staged depth keeps reporting through the end of the final burst -- the bus
                // is already in STATUS then, but the driver still polls here for its bytes.
                const u32 rem = data_pos < data_in.size() ? static_cast<u32>(data_in.size() - data_pos) : fifo_pos;
                return static_cast<u8>((rem > 16 ? 16 : rem) & 0x1F);
            }
            return static_cast<u8>(fifo_pos & 0x1F);
        case 8: return config1;
        case 0xB: return config2;
        case 0xC: return config3;
        default: return 0;
    }
}

void ncr53c96::write(u32 reg, u8 val)
{
    switch (reg & 0xF) {
        case 0: tcount = (tcount & 0xFF00) | val; return;
        case 1: tcount = (tcount & 0x00FF) | (static_cast<u32>(val) << 8); return;
        case 2: // FIFO write. In COMMAND phase this IS the CDB streaming to the target.
            if (cur_phase == phase::command && sel_target) push_command_byte(val);
            else fifo_push(val);
            return;
        case 3: do_command(val); return;
        case 4: bus_id = static_cast<u8>(val & 7); return;
        case 5: timeout = val; return;
        case 6: sync_period = val; return;
        case 7: sync_offset = val; return;
        case 8: config1 = val; host_id = static_cast<u8>(val & 7); return;
        case 9: clock_conv = val; return;
        case 0xA: return; // test register
        case 0xB: config2 = val; return;
        case 0xC: config3 = val; return;
        default: return;
    }
}

void ncr53c96::do_command(u8 cmd)
{
    command = cmd;
    const u8 c = static_cast<u8>(cmd & 0x7F);
    if (command & 0x80) tcounter = tcount;
    else tcounter = 0;

    switch (c) {
        case CM_NOP:
            return;

        case CM_FLUSH_FIFO:
            fifo_clear();
            return;

        case CM_RESET:
            reset_chip();
            return;

        case CM_RESET_BUS:
            // Resetting the bus interrupts unless config1 bit 6 disables the report. The
            // driver then polls status for the interrupt and TC0; TC0 is computed from the
            // (now zero) transfer counter in the status read, so nothing is forced here.
            set_phase(phase::bus_free);
            sel_target = nullptr;
            if (!(config1 & 0x40)) set_irq(I_SCSI_RESET);
            return;

        case CD_SELECT:
        case CD_SELECT_ATN:
        case CD_SELECT_ATN_STOP:
            start_select(c != CD_SELECT);
            return;

        case CI_XFER:
            step_phase();
            return;

        case CI_COMPLETE:
            // The driver accepts status + the command-complete message in one go.
            if (sel_target) {
                fifo_clear();
                fifo_push(scsi_status);
                fifo_push(0x00); // COMMAND COMPLETE
                set_phase(phase::msg_in);
                seq_step = 0;
                set_irq(I_FUNCTION | I_BUS);
            }
            return;

        case CI_MSG_ACCEPT:
            // Message accepted: the target drops off and the bus goes free.
            set_phase(phase::bus_free);
            sel_target = nullptr;
            set_irq(I_DISCONNECT);
            return;

        case CI_PAD:
            return;

        default:
            return;
    }
}

void ncr53c96::start_select(bool with_atn)
{
    seq_step = 0;
    // The FIFO holds the command block. With ATN it is preceded by an identify message,
    // which nothing here needs -- drop it and keep the CDB.
    u32 at = 0;
    if (with_atn && fifo_pos) at = 1;
    cdb_len = 0;
    for (u32 i = at; i < fifo_pos && cdb_len < sizeof(cdb); i++) cdb[cdb_len++] = fifo[i];
    fifo_clear();

    device *t = (bus_id < NUM_IDS) ? &targets[bus_id] : nullptr;
    if (!t || !t->present()) {
        // Nobody home. Arm the timeout -- the answer arrives later, in tick().
        sel_target = nullptr;
        sel_timer = SELECT_TIMEOUT_CYCLES;
        return;
    }

    sel_target = t;
    sel_timer = 0;
    scsi_status = 0x00;
    data_in.clear(); data_out.clear(); data_pos = 0;
    if (cdb_len > 0) {
        // The CDB was pre-loaded into the FIFO before SELECT -- execute it now.
        run_command_phase();
    } else {
        // SELECT with an EMPTY FIFO = the Quadra's DMA path: the command block arrives AFTER
        // selection via DMA. Per MAME ncr53c90 (the "makes macqd700 happy" case): set seq=1,
        // assert DRQ, and raise NO interrupt yet -- just wait for the CDB to be DMA'd in. Running
        // an empty command here returned CHECK CONDITION and made the ROM re-probe forever; raising
        // an interrupt here made its handler mis-step. The command runs once the CDB is complete.
        set_phase(phase::command);
        seq_step = 1;
        drq = true;
    }
}

void ncr53c96::push_command_byte(u8 v)
{
    // COMMAND phase after SELECT+DMA: the chip streams command bytes onto the bus as the
    // initiator writes them, so the FIFO drains as fast as it fills. Collect the CDB directly
    // (leaving the FIFO reading empty) and run once the opcode's group length has arrived. The
    // ROM SCSI Manager doesn't care how deep the FIFO gets, but the Apple disk driver polls the
    // FIFO-flags register for "command sent" and spins forever if the bytes just pile up.
    if (cdb_len < sizeof(cdb)) cdb[cdb_len++] = v;
    if (tcounter) tcounter--;
    // CDB length is implied by the opcode group (top 3 bits of byte 0): group 0 = 6,
    // groups 1/2/6/7 = 10, and group 5 = 12. AppleCD uses 10-byte vendor commands.
    static const u8 grp_len[8] = {6, 10, 10, 6, 6, 12, 10, 10};
    if (cdb_len >= grp_len[(cdb[0] >> 5) & 7]) { drq = false; run_command_phase(); }
}

void ncr53c96::run_command_phase()
{
    if (!sel_target) return;
    // The command block came across with the selection, so execute it now and let the
    // driver pull the results phase by phase.
    data_in.clear();
    data_out.clear();
    data_pos = 0;

    const u32 want_out = sel_target->expected_out_bytes(cdb, cdb_len);
    if (want_out) {
        // A write: the target needs bytes from the initiator before it can do anything.
        data_out.reserve(want_out);
        set_phase(phase::data_out);
        seq_step = 4;
        drq = true;
        set_irq(I_FUNCTION | I_BUS);
        return;
    }

    scsi_status = sel_target->command(cdb, cdb_len, data_in, data_out);
    if (!data_in.empty()) {
        // Enter DATA IN with the FIFO empty and nothing consumed yet. Do NOT pre-stage the
        // first byte: the driver flushes the FIFO (RESET FIFO) right before it starts the
        // transfer, so a pre-staged byte would be discarded while data_pos had already moved
        // past it -- dropping byte 0 of every sector and shifting the whole read by one.
        set_phase(phase::data_in);
        fifo_clear();
        drq = true;
    } else {
        set_phase(phase::status);
        drq = false;
    }
    seq_step = 4; // selection + command sent
    set_irq(I_FUNCTION | I_BUS);
}

// TRANSFER INFO: move the current phase along by whatever the transfer counter asked for.
void ncr53c96::step_phase()
{
    switch (cur_phase) {
        case phase::command:
            // The initiator has clocked the CDB into the FIFO (or via DMA, which lands in the
            // FIFO). Latch it and run the command; results come back phase by phase.
            cdb_len = 0;
            for (u32 i = 0; i < fifo_pos && cdb_len < sizeof(cdb); i++) cdb[cdb_len++] = fifo[i];
            fifo_clear();
            if (cdb_len > 0) run_command_phase();
            else { set_phase(phase::status); set_irq(I_FUNCTION | I_BUS); }
            return;

        case phase::data_in:
            // All bytes handed over -> the next TRANSFER INFO finds the target in STATUS.
            if (data_pos >= data_in.size() && !fifo_pos) {
                set_phase(phase::status);
                drq = false;
                set_irq(I_BUS);
                return;
            }
            if (command & 0x80) {
                // DMA/blind read. The ROM's read loop, per 16-byte (tcount) burst, does:
                //   write TRANSFER INFO+DMA -> spin on BTST #4,status (TC0) -> blind-read
                //   `tcount` words from the pseudo-DMA window -> spin on BTST #7,status (S_INT)
                //   -> read istatus -> DBRA.
                // The whole sector already sits in data_in, so the "receive" is instant: report
                // the burst ready the way that loop waits for it -- TC0 set (bit4) AND the
                // transfer-complete interrupt -- then let dma_read() stream the bytes out. TC0
                // is signalled by a zero transfer counter; the window read does not touch it.
                //
                // On the real chip the burst is pulled from the target BEFORE the interrupt, so
                // if it covers the rest of the data the bus is ALREADY in STATUS when the ISR
                // reads the status register. The System-7 disk driver checks exactly that: seeing
                // DATA-IN there reads as a phase error, and it responds by REQUEST SENSEing after
                // every command and mounting its volumes write-protected ("disk might be locked").
                // The staged bytes drain through the window regardless (see dma_read).
                tcounter = 0;
                drq = true;
                if (data_pos + tcount >= data_in.size()) set_phase(phase::status);
                set_irq(I_BUS);
                return;
            }
            // A non-DMA TRANSFER INFO receives one byte. The transfer counter only controls a
            // DMA command; System 7's programmed-I/O handler issues one plain TI per byte and
            // consumes one FIFO byte after each phase-service interrupt.
            if (!fifo_pos && data_pos < data_in.size()) fifo_push(data_in[data_pos++]);
            if (data_pos >= data_in.size()) {
                set_phase(phase::status);
                drq = false;
            }
            set_irq(I_BUS);
            return;

        case phase::data_out: {
            // PIO-pushed bytes live in the FIFO; fold them into the payload first.
            for (u32 i = 0; i < fifo_pos; i++) data_out.push_back(fifo[i]);
            fifo_clear();
            // Run the command only once the payload is complete. The ROM streams the bytes
            // FIRST and then issues TRANSFER INFO (complete here); System 7's disk driver
            // ARMS the transfer first and then DMA-streams -- for that flow this just arms
            // (dma_write finishes the command when the last byte lands). Running on the
            // arming TI executed every WRITE with an empty payload -> CHECK CONDITION ->
            // the driver REQUEST SENSEd every command and kept the volume read-only.
            const u32 want = sel_target ? sel_target->expected_out_bytes(cdb, cdb_len) : 0;
            if (data_out.size() < want) {
                // Armed: signal the phase service so the driver starts streaming its burst.
                drq = true;
                set_irq(I_BUS);
                return;
            }
            finish_data_out();
            return;
        }

        case phase::status:
            fifo_clear();
            fifo_push(scsi_status);
            set_phase(phase::msg_in);
            set_irq(I_FUNCTION | I_BUS);
            return;

        case phase::msg_in:
            fifo_clear();
            fifo_push(0x00); // COMMAND COMPLETE
            set_irq(I_FUNCTION | I_BUS);
            return;

        default:
            set_irq(I_BUS);
            return;
    }
}

u8 ncr53c96::dma_read()
{
    // Staged data keeps draining after the bus has moved to STATUS: the final burst advances
    // the phase before the host has blind-read the bytes out of the window (see step_phase).
    if (cur_phase != phase::data_in &&
        !(cur_phase == phase::status && (fifo_pos || data_pos < data_in.size()))) return 0;
    // Stream the next sector byte. The ROM blind-reads a fixed burst per TRANSFER INFO and
    // re-arms each burst itself (setting TC0 + the interrupt in step_phase), so there is no
    // per-byte counter or interrupt bookkeeping here -- just hand the bytes over in order.
    if (fifo_pos) return fifo_pop();
    if (data_pos < data_in.size()) {
        const u8 b = data_in[data_pos++];
        // Real targets change to STATUS phase after the final data byte. If we instead wait for
        // the next TRANSFER INFO to advance the phase, a SCSIComplete issued right after a blind
        // read (which the ROM does, reading exactly N bytes then stopping) finds the bus still in
        // DATA_IN and returns scComplPhaseErr(10) -- even though the status is GOOD. The ROM SCSI
        // Manager's own reads tolerate that, but the loaded Apple disk driver's boot-block read
        // path treats it as a hard error and retries forever. Advance to STATUS on the last byte.
        if (data_pos >= data_in.size()) { set_phase(phase::status); drq = false; }
        return b;
    }
    return 0;
}

void ncr53c96::dma_write(u8 v)
{
    if (cur_phase == phase::command) { push_command_byte(v); return; } // CDB via pseudo-DMA window
    if (cur_phase != phase::data_out) return;
    data_out.push_back(v);
    if (tcounter) tcounter--;
    // Last byte of an armed write: run the command now (see step_phase data_out).
    if (sel_target && data_out.size() >= sel_target->expected_out_bytes(cdb, cdb_len))
        finish_data_out();
}

// The write payload is complete: execute it and report status.
void ncr53c96::finish_data_out()
{
    scsi_status = sel_target ? sel_target->command(cdb, cdb_len, data_in, data_out) : 0x02;
    set_phase(phase::status);
    drq = false;
    set_irq(I_FUNCTION | I_BUS);
}

void ncr53c96::tick(i64 cycles)
{
    if (sel_timer > 0) {
        sel_timer -= cycles;
        if (sel_timer <= 0) {
            sel_timer = 0;
            // Selection timed out: report it exactly as an empty ID on real hardware does,
            // which is what lets the Mac's probe conclude "nothing here" and move on.
            set_phase(phase::bus_free);
            seq_step = 0;
            set_irq(I_DISCONNECT);
        }
    }
}
} // namespace SCSI
