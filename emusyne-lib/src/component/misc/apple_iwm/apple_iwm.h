#pragma once

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <vector>

#include "helpers/int.h"
#include "helpers/debug.h"
#include "helpers/cvec.h"
#include "helpers/physical_io.h"

namespace APPLE_IWM {
static constexpr u32 NO_SYMBOL = 0xFFFFFFFFu;

enum kind {
    mac, // classic IWM: motor speed set by software PWM (zoned CLV)
    apple2, // Disk II: fixed 300 RPM, 4-phase stepper
    swim // Quadra SWIM/FDHD: IWM-compatible, but the DRIVE sets its own zoned CLV speed
};

enum iwm_modes {
    M_IDLE,
    M_MOTOR_STOP_DELAY,
    M_ACTIVE,
    M_READ,
    M_WRITE
};

template<kind model, typename Bus, typename Disc> struct FDD {
    explicit FDD(Bus *bus_in, u32 num_in);
    void calculate_ticks_per_flux();
    bool floppy_inserted() const;
    void write_motor_on(bool onoff);
    void setup_track();
    void do_step();
    u8 read_reg(u8 which);
    void write_reg(u8 which);

    void flux_reepoch(u64 master);
    void flux_rebuild_map();
    u64 flux_abs_bits(u64 master) const;
    u8 head_byte_at(u64 master);
    std::vector<u32> flux_comp_pos;
    std::vector<u8> flux_comp_byte;
    u64 flux_epoch_master{};
    u64 flux_epoch_bits{};
    u64 flux_last_consumed{};
    u32 flux_map_track{0xFFFFFFFF};
    u8 flux_map_side{0xFF};

    Disc *disc{};
    bool clock();
    void set_pwm_dutycycle(i64 to);
    void refresh_speed();

    Bus *bus;
    u32 num;

    u32 RPM{};
    u32 pwm_val{};

    // The 400K drive, and the PWM 800K sold for the 128K/512K, is software-regulated via the sound
    // buffer's PWM channel, while the plain 800K drive in the Plus/512Ke and the SuperDrive set
    // their own speed per cylinder.
    bool drive_sets_own_speed{model == swim};

    // /SIDES is a drive capability line: an 800K mechanism reports double-sided even with a 400K
    // disk in it or none. The ROM uses it to identify the mechanism.
    bool drive_is_double_sided{model == swim};

    struct HEAD {
        u32 track_num{};
        u8 flux{};
        u8 side{};
        struct {
            bool is_stepping{};
            u64 start{};
            u64 end{};
        } stepping{};
    } head{};
    u8 step_direction{};
    bool mfm{};
    // 2M media = DD, 800K, in a SuperDrive.
    bool media_is_2m() const {
        if constexpr (model == apple2) return false;
        // 2M = double-density 400K/800K GCR media. HD 1.44MB MFM media is not 2m: the
        // SuperDrive senses the media's density hole and reports them differently.
        else return model == swim && disc != nullptr && !disc->mfm;
    }

    // Apple II Disk II: 4-phase stepper state
    u8 phases{}; // bitmask of energised phases (bits 0-3)
    u32 quarter_track{}; // head position in quarter-tracks; track = quarter_track/2
    double next_flux_tick{};
    double ticks_per_flux{};
    u64 track_pos;

    u64 last_RPM_change_time{};
    f32 last_RPM_change_pos{};
    u64 motor_on_master{};

    physical_io_device pio{};
    cvec_ptr<physical_io_device> ptr{};

    bool motor_on{};
    bool disk_switched{true}; // disk-changed line: 1 = changed. An EMPTY drive reads changed

    physical_io_device *device{};

    bool connected{};
    bool installed{};

    u64 input_clock_cnt{};

    struct {
        i64 avg_sum{};
        i64 avg_count{};
        i64 dutycycle{};
    } pwm;

private:
    [[nodiscard]] u64 cycles_per_second() const;
};

template<kind model, typename Bus, typename Disc> struct IWM {
    IWM(Bus *parent, u32 num_drives_in);
    u32 num_drives{};
    void reset();
    void clock();
    void update_pwm(u8 val);

    u16 do_read(u32 addr, u16 mask, u16 old, bool has_effect);
    void do_write(u32 addr, u16 mask, u16 val);
    void write_HEADSEL(u8 what);

    [[nodiscard]] bool floppy_write_protected() const;
    [[nodiscard]] bool floppy_inserted() const;
    Disc &add_disc();
    Bus *bus;
    FDD<model, Bus, Disc> drive[2];
    std::vector<Disc> my_disks{};
    FDD<model, Bus, Disc> *selected_drive = &drive[0];
    static constexpr u64 disk2_motor_off_delay = 14'318'180;
    u64 motor_off_at{~0ull};
    FDD<model, Bus, Disc> *motor_off_drive{};

    struct {
        u8 HEADSEL{}, CA0{}, CA1{}, CA2{}, LSTRB{}, ENABLE{}, SELECT{}, Q6{}, Q7{};
    } lines{};

    struct {
        i32 pos{};
        i32 buffer{-1};
    } write{};

    struct {
        u8 data{}, shifter{};
        union {
            struct {
                u8 mode : 5;
                u8 enable : 1;
                u8 mz : 1;
                u8 sense : 1;
            };
            u8 u{};
        } status{};

        union {
            struct {
                u8 latch : 1;
                u8 sync : 1;
                u8 onesec : 1;
                u8 fast : 1;
                u8 speed : 1;
                u8 test : 1;
                u8 mzreset : 1;
                u8 reserved : 1;
            };
            u8 u{};
        } mode{};
    } regs{};

    // ISM read FIFO: 2-entry. The real chip's sync detector flags the byte that ends a sync run;
    // 0xD5 is the address/data-mark prologue byte the 6&2 nibble alphabet reserves, it can never
    // appear as sector data. The chip's post-sync mark hunt: gap bytes are discarded until a mark
    // arrives, and the hunt re-arms on FIFO clear / action start.
    struct { u16 e[2]{}; u8 pos{}; u8 error{}; u8 await_mark{1}; } ism{};
    // MFM, 1.44MB media: a byte is 16 cells rather than GCR's variable-length self-synchronising
    // symbol.
    u16 mfm_sh{};
    i32 mfm_cnt{-1};
    u8 mfm_sync_run{};
    // Running CRC-16-CCITT over the current field. IBM System 34 covers the three A1 syncs and
    // the address mark, so presetting at the mark to 0xcdb4 -- the CRC state after A1 A1 A1,
    // verified numerically -- makes a good field reach 0 once its two CRC bytes are in. The
    // controller reports that as a per-symbol flag, and its handshake bit1 means "CRC NOT yet
    // zero". Asserting bit1 unconditionally read as a permanent CRC error to the driver, which
    // is why every MFM sector was rejected.
    u16 ism_crc{0xFFFF};
    u64 cycle_at{};
    void catch_up(u64 now);

    u16 ism_pop();
    [[nodiscard]] u8 ism_handshake();

    u8 get_drive_reg() const; // CA lines + head-select -> Sony drive register address
private:
    void access(u32 addr);
};

template<kind model, typename Bus, typename Disc>
FDD<model, Bus, Disc>::FDD(Bus *bus_in, u32 num_in) : bus(bus_in), num(num_in) {
}

template<kind model, typename Bus, typename Disc>
u64 FDD<model, Bus, Disc>::cycles_per_second() const
{
    if constexpr (model == mac || model == swim) return bus->clock.timing.cycles_per_second;
    else return 14318180;
}

template<kind model, typename Bus, typename Disc>
void FDD<model, Bus, Disc>::setup_track()
{
    auto &track = disc->disc.tracks[head.track_num];
    last_RPM_change_time = bus->clock.master_cycles;
    next_flux_tick = bus->clock.master_cycles - 1;
    track_pos = 0;
    if (drive_sets_own_speed) {
        // A self-regulating drive, SuperDrive or the plain 800K in the Plus/512Ke, picks its own
        // zoned CLV speed from the cylinder it is over. In MFM mode the spindle instead runs at one
        // fixed rate: 600 RPM for 2M DD media in a SuperDrive, 300 otherwise. Only GCR mode is
        // zoned. A SuperDrive powers up in MFM.
        if (model == swim && mfm) RPM = media_is_2m() ? 600 : 300;
        else RPM = static_cast<u32>(track.rpm);
        calculate_ticks_per_flux();
        flux_reepoch(bus->clock.master_cycles);
        flux_rebuild_map();
    }
}

// A mode switch changes only how fast the spindle turns; the head keeps its angular position.
template<kind model, typename Bus, typename Disc>
void FDD<model, Bus, Disc>::refresh_speed()
{
    if (!disc) return;
    auto &track = disc->disc.tracks[head.track_num];
    if (drive_sets_own_speed) {
        if (model == swim && mfm) RPM = media_is_2m() ? 600 : 300;
        else RPM = static_cast<u32>(track.rpm);
        calculate_ticks_per_flux();
        flux_reepoch(bus->clock.master_cycles);
        flux_rebuild_map();
    }
}

template<kind model, typename Bus, typename Disc>
void FDD<model, Bus, Disc>::calculate_ticks_per_flux()
{
    if (disc == nullptr)
        return;
    if (RPM == 0) { ticks_per_flux = 10000000000; }
    auto &track = disc->disc.tracks[head.track_num];
    double num_bits = track.encoded_data.num_bits;
    double bits_per_second = (num_bits * RPM) / 60.0;
    ticks_per_flux = cycles_per_second() / bits_per_second;
}

template<kind model, typename Bus, typename Disc>
void FDD<model, Bus, Disc>::flux_rebuild_map()
{
    flux_comp_pos.clear();
    flux_comp_byte.clear();
    if (!disc) return;
    auto &track = disc->disc.tracks[head.track_num];
    auto &es = (head.side && track.encoded_data1.num_bits) ? track.encoded_data1 : track.encoded_data;
    const u32 nb = es.num_bits;
    if (nb == 0) return;
    const u8 *bits = es.data.data();
    // MFM: a byte is 16 cells, clock interleaved with data, and the shifter locks onto the A1 sync
    // mark, raw 0x4489, a deliberate missing-clock violation that cannot occur in encoded data.
    bool media_mfm = false;
    if constexpr (model != apple2) media_mfm = disc->mfm;
    if (media_mfm) {
        u16 sh16 = 0;
        i32 cnt = -1;
        for (u32 i = 0; i < nb * 2; i++) {
            sh16 = static_cast<u16>((sh16 << 1) | bits[i % nb]);
            bool emit = false;
            u8 out = 0;
            if (sh16 == 0x4489) { // the mark itself decodes to 0xA1
                emit = true; out = 0xA1; cnt = 0;
            } else if (cnt >= 0 && ++cnt == 16) {
                for (i32 k = 0; k < 8; k++) // data bits sit at the odd cells: 14,12,...,0
                    out = static_cast<u8>((out << 1) | ((sh16 >> (14 - 2 * k)) & 1));
                emit = true; cnt = 0;
            }
            if (emit && i >= nb) { flux_comp_pos.push_back(i - nb); flux_comp_byte.push_back(out); }
        }
        flux_map_track = head.track_num;
        flux_map_side = head.side;
        return;
    }
    u8 sh = 0;
    for (u32 i = 0; i < nb * 2; i++) {
        sh = static_cast<u8>((sh << 1) | bits[i % nb]);
        if (sh & 0x80) {
            if (i >= nb) { flux_comp_pos.push_back(i - nb); flux_comp_byte.push_back(sh); }
            sh = 0;
        }
    }
    flux_map_track = head.track_num;
    flux_map_side = head.side;
}

template<kind model, typename Bus, typename Disc>
void FDD<model, Bus, Disc>::flux_reepoch(u64 master)
{
    flux_epoch_bits = flux_abs_bits(master);
    flux_epoch_master = master;
    flux_last_consumed = flux_epoch_bits;
}

template<kind model, typename Bus, typename Disc>
u64 FDD<model, Bus, Disc>::flux_abs_bits(u64 master) const
{
    if (!motor_on || RPM == 0 || head.stepping.is_stepping || ticks_per_flux <= 0)
        return flux_epoch_bits;
    if (master <= flux_epoch_master) return flux_epoch_bits;
    return flux_epoch_bits + static_cast<u64>((master - flux_epoch_master) / ticks_per_flux);
}

// The real IWM single-byte data register holds the byte that most recently latched under the
// head, and reading it clears the "valid" indication so the next read returns 0 until a new byte
// latches.
template<kind model, typename Bus, typename Disc>
u8 FDD<model, Bus, Disc>::head_byte_at(u64 master)
{
    if (!motor_on || !disc || RPM == 0) return 0;
    if (head.track_num != flux_map_track || head.side != flux_map_side) {
        const bool track_changed = (head.track_num != flux_map_track);
        // Both heads of a double-sided drive are mechanically linked and read the SAME angular
        // position at all times: a side switch just selects which surface's bit is under the head.
        // The driver toggles the SEL line to address status registers.
        const bool real_double_sided = disc->disc.tracks[head.track_num].encoded_data1.num_bits != 0;
        flux_rebuild_map();
        if (track_changed || !real_double_sided)
            flux_last_consumed = (flux_abs_bits(master) > 0) ? flux_abs_bits(master) - 1 : 0;
    }
    if (flux_comp_pos.empty()) return 0;
    auto &track = disc->disc.tracks[head.track_num];
    auto &es = (head.side && track.encoded_data1.num_bits) ? track.encoded_data1 : track.encoded_data;
    const u64 nb = es.num_bits;
    const u64 abs = flux_abs_bits(master);
    const u64 rev = abs / nb;
    const u32 pin = static_cast<u32>(abs % nb);
    u64 cand_abs; u32 idx;
    // A one-byte data register: each new completion overwrites the previous, so a CPU that falls
    // behind loses the intermediate byte.
    auto it = std::upper_bound(flux_comp_pos.begin(), flux_comp_pos.end(), pin);
    if (it == flux_comp_pos.begin()) {
        if (rev == 0) return 0;
        idx = static_cast<u32>(flux_comp_pos.size() - 1);
        cand_abs = (rev - 1) * nb + flux_comp_pos[idx];
    } else {
        idx = static_cast<u32>((it - flux_comp_pos.begin()) - 1);
        cand_abs = rev * nb + flux_comp_pos[idx];
    }
    if (cand_abs <= flux_last_consumed) return 0;
    flux_last_consumed = cand_abs;
    const u8 out = flux_comp_byte[idx];
    return out;
}

template<kind model, typename Bus, typename Disc>
void FDD<model, Bus, Disc>::write_motor_on(bool onoff)
{
    if (disc == nullptr) {
        return;
    }

    if (motor_on == onoff) {
        return;
    }

    if (onoff != motor_on) {
        if (onoff) {
            setup_track();
            motor_on_master = bus->clock.master_cycles;
            if constexpr (model == apple2) {
                RPM = 300;
                calculate_ticks_per_flux();
            }
        } else {
        }
    }
    motor_on = onoff;
    if (ptr.vec) ptr.get().disc_drive.motor_on = onoff;
}

template<kind model, typename Bus, typename Disc>
void FDD<model, Bus, Disc>::do_step()
{
    if (step_direction == 1) {
        if (head.track_num > 0) head.track_num -= 1;
    }
    else {
        if (disc && (head.track_num + 1) < disc->disc.tracks.size()) head.track_num += 1;
    }

    head.stepping.start = bus->clock.master_cycles;
    head.stepping.is_stepping = true;
    head.stepping.end = bus->clock.master_cycles + cycles_per_second() / 33;
    // A head step with media present re-arms the disk-changed line. This is how the .Sony driver
    // acknowledges an insertion it noticed via the in-place sense.
    if (disc) disk_switched = 0;
    setup_track();
}

template<kind model, typename Bus, typename Disc>
bool FDD<model, Bus, Disc>::floppy_inserted() const {
    return !!disc;
}

template<kind model, typename Bus, typename Disc>
void FDD<model, Bus, Disc>::set_pwm_dutycycle(i64 to) {
    if (to != pwm.dutycycle) {
        // Apple 3.5" drive spec: track 0 = 9.4% duty -> 305-380 RPM, track 79 = 91% duty ->
        // 625-780 RPM. A GCR disk's inner zone needs 590 RPM.
        constexpr i64 DUTY_T0 = 9;
        constexpr i64 SPEED_T0 = (380 + 305) / 2;
        constexpr i64 DUTY_T79 = 91;
        constexpr i64 SPEED_T79 = (625 + 780) / 2;
        i64 rpm = ((to - DUTY_T0) * (SPEED_T79 * 100 - SPEED_T0 * 100) / (DUTY_T79 - DUTY_T0)) / 100 + SPEED_T0;
        flux_reepoch(bus->clock.master_cycles);
        RPM = rpm < 60 ? 60 : static_cast<u32>(rpm);
        calculate_ticks_per_flux();
    }
    pwm.dutycycle = to;
}

template<kind model, typename Bus, typename Disc>
u8 FDD<model, Bus, Disc>::read_reg(u8 which) {
    u32 v = 0;

    if constexpr (model == mac || model == swim) {
        // Sony 3.5" drive status registers, addressed as CA0|CA1<<1|CA2<<2|side<<3.
        switch (which) {
            case 0x0: return step_direction; // step-direction latch
            case 0x1: return 1; // step complete
            case 0x2: return motor_on == 0; // motor running (active low)
            case 0x3: return disk_switched; // disk-changed: 1 = changed. The
            case 0x4: return head.flux; // RdData0 / index pulse
            case 0x5: return model == swim ? 1 : 0; // Quadra internal = SuperDrive
            case 0x6: return drive_is_double_sided ? 1 : 0; // /SIDES = drive capability
            case 0x7: return installed ? 0 : 1; // drive present (active low)
            case 0x8: return floppy_inserted() ^ 1; // no disk in place
            case 0x9: return disc ? !disc->write_protect : 1; // not write-protected
            case 0xa: return head.track_num != 0; // not on track 0
            case 0xb: { // tachometer, 120 pulses/rev
                if (!motor_on || !disc || RPM == 0) return 0;
                u64 edges_per_minute = RPM * 120;
                u64 ticks_per_edge = (cycles_per_second() * 60) / edges_per_minute;
                return static_cast<u8>((bus->clock.master_cycles / ticks_per_edge) & 1);
            }
            case 0xc: return 1; // RdData1 / index pulse
            case 0xd: return mfm; // current mode is MFM
            case 0xe: // Ready sense.
                if constexpr (model == swim) {
                    // A real Sony SuperDrive reports not-ready, 1, while the spindle spins up, then
                    // ready, 0: a single 1->0 edge the .Sony driver waits on before it will
                    // read/seek, never re-asserted across later seeks. The classic-IWM Mac driver
                    // reads this sense with the opposite convention.
                    if (!disc || !motor_on) return 1;
                    const u64 spinup = cycles_per_second() / 4;
                    return (bus->clock.master_cycles - motor_on_master >= spinup) ? 0 : 1;
                }
                return (disc && motor_on) ? 1 : 0;
            case 0xf: return media_is_2m() ? 1 : 0; // media class: 1 = DD (400K/800K
            default: return 0;
        }
    }

    switch (which) {
        case 0b0000:
            v = step_direction;
            return v;
        case 0b0001:
            v = floppy_inserted() ^ 1;
            return v;
        case 0b0010:
            v = head.stepping.is_stepping == false;
            return v;
        case 0b0011:
            if (!disc) return 1;
            v = !disc->write_protect;
            return v;
        case 0b0100:
            v = motor_on == 0;
            return v;
        case 0b0101:
            v = head.track_num != 0;
            return v;
        case 0b0110:
            v = disk_switched;
            return v;
        case 0b0111: {
            if (!motor_on) return 0;
            if (!disc) return 0;
            if (RPM == 0) return 0;
            u64 edges_per_minute = RPM * 120;
            u64 ticks_per_edge = (cycles_per_second() * 60) / edges_per_minute;
            u8 r = (bus->clock.master_cycles / ticks_per_edge) & 1;
            return r;
            }
        case 0b1000:
            return head.flux;
        case 0b1001:
            if (motor_on) return 1;
            return 1;
        case 0b1010:
            return 0;
        case 0b1011:
            return mfm;
            return 0;
        case 0b1100:
            return 0;
        case 0b1101:
            return 0;
        case 0b1110:
            return 0;
        case 0b1111:
            return 0;
    }
    NOGOHERE;
    return 0;
}

template<kind model, typename Bus, typename Disc>
void FDD<model, Bus, Disc>::write_reg(u8 which) {
    if constexpr (model == mac || model == swim) {
        // Sony 3.5" drive command registers, strobed by LSTRB, addressed the same way as the
        // status registers. Direction and the step pulse are separate strobes.
        switch (which) {
            case 0x0: step_direction = 0; return; // seek toward higher cylinder (+1)
            case 0x1: do_step(); return; // step pulse (uses latched direction)
            case 0x2: write_motor_on(true); return;
            case 0x4: step_direction = 1; return; // seek toward lower cylinder (-1)
            case 0x6: write_motor_on(false); return;
            case 0x7: // start eject
                // The ROM ejects non-boot floppies at power-on and the Finder on Put Away.
                if constexpr (model == swim) {
                    write_motor_on(false);
                    disc = nullptr;
                    disk_switched = 1; // media leaving = a change event too
                }
                return;
            case 0x9: mfm = true;  refresh_speed();
                      return; // MFM mode on
            case 0xc: disk_switched = 0; return; // clear disk-changed
            case 0xd: mfm = false; refresh_speed();
                      return; // GCR mode on
            default: return;
        }
    }

    enum regwrites {
        TRACKUP = 0b0000,
        TRACKDN = 0b1000,
        TRACKSTEP = 0b0010,
        MFMMODE = 0b0011,
        MOTORON = 0b0100,
        CLRSWITCHED = 0b1001,
        GCRMODE = 0b1011,
        MOTOROFF = 0b1100,
        EJECT = 0b1110,
    } whichrw = static_cast<regwrites>(which);

    switch (whichrw) {
        case TRACKUP:
            step_direction = 0;
            return;
        case TRACKDN:
            step_direction = 1;
            return;
        case MOTORON:
            write_motor_on(true);
            return;
        case MOTOROFF:
            write_motor_on(false);
            return;
        case TRACKSTEP:
            do_step();
            return;
        case MFMMODE:
            return;
        case GCRMODE:
            return;
        case CLRSWITCHED:
            return;
        case EJECT:
            printf("\nEJECT? NAH!");
            return;
        default:
            printf("\n unknown reg:%d   cyc:%lld", which, bus->clock.master_cycles);
            break;
    }
}

template<kind model, typename Bus, typename Disc>
bool FDD<model, Bus, Disc>::clock() {
    if (!motor_on) return false;
    if (!disc) return false;
    u64 tc = bus->clock.master_cycles;
    if (head.stepping.is_stepping) {
        if (tc >= head.stepping.end) {
            head.stepping.is_stepping = false;
            setup_track();
            //printf("\nHead step finished @%lld", bus->clock.master_cycles);
        }
        else return false;
    }
    if (RPM != 0) {
        while (next_flux_tick <= tc) {
            next_flux_tick += ticks_per_flux;
            auto &track = disc->disc.tracks[head.track_num];
            auto &estream = (head.side && track.encoded_data1.num_bits) ? track.encoded_data1
                                                                        : track.encoded_data;
            head.flux = estream.data[track_pos];
            track_pos = (track_pos + 1) % estream.num_bits;
            return true;
        }
    }
    return false;
}

template<kind model, typename Bus, typename Disc>
IWM<model, Bus, Disc>::IWM(Bus *parent, u32 num_drives_in) :
    num_drives(num_drives_in),
    bus(parent),
    drive{FDD<model, Bus, Disc>(parent, 0), FDD<model, Bus, Disc>(parent, 1)}
{
    my_disks.reserve(10);
    if constexpr (model == apple2) {
        // The Mac drives must read EMPTY until media is inserted, or the .Sony driver mounts a
        // phantom blank disk.
        Disc &f = my_disks.emplace_back();
        f.write_protect = false;
        drive[0].disc = &f;
    }
    // Probing an absent drive must read "not present" so the OS registers only the drives that
    // are really there. Drive 0 is always the internal mechanism.
    drive[0].installed = true;
    drive[1].installed = num_drives > 1;
}

template<kind model, typename Bus, typename Disc>
Disc &IWM<model, Bus, Disc>::add_disc()
{
    i64 index[2];
    for (u32 i = 0; i < 2; i++)
        index[i] = drive[i].disc ? drive[i].disc - my_disks.data() : -1;
    Disc &added = my_disks.emplace_back();
    for (u32 i = 0; i < 2; i++) {
        if (index[i] >= 0)
            drive[i].disc = &my_disks[static_cast<size_t>(index[i])];
    }
    return added;
}

template<kind model, typename Bus, typename Disc>
void IWM<model, Bus, Disc>::update_pwm(u8 val) {
    static constexpr u8 VALUE_TO_LEN[64] = {
        0, 1, 59, 2, 60, 40, 54, 3, 61, 32, 49, 41, 55, 19, 35, 4, 62, 52, 30, 33, 50, 12, 14,
        42, 56, 16, 27, 20, 36, 23, 44, 5, 63, 58, 39, 53, 31, 48, 18, 34, 51, 29, 11, 13, 15,
        26, 22, 43, 57, 38, 47, 17, 28, 10, 25, 21, 37, 46, 9, 24, 45, 8, 7, 6
    };
    for (auto &drv : drive) {
        drv.pwm.avg_sum += static_cast<i64>(VALUE_TO_LEN[val & 0x3F]) & 63;
        drv.pwm.avg_count++;
        if (drv.pwm.avg_count >= 100) {
            i64 idx = drv.pwm.avg_sum / (drv.pwm.avg_count / 10) - 11;
            if (idx < 0) idx = 0;
            if (idx > 399) idx = 399;
            drv.set_pwm_dutycycle((idx * 100) / 419);
            drv.pwm.avg_sum = 0;
            drv.pwm.avg_count = 0;
        }
    }
}

template<kind model, typename Bus, typename Disc>
void IWM<model, Bus, Disc>::reset() {
    if (motor_off_drive) motor_off_drive->write_motor_on(false);
    motor_off_at = ~0ull;
    motor_off_drive = nullptr;
    for (auto &d : drive) {
        d.head.track_num = 0;
        d.quarter_track = 0;
        d.phases = 0;
        d.RPM = 0;
    }
    if (drive[0].connected)
        drive[0].device = &drive[0].ptr.get();
    if (drive[1].connected)
        drive[1].device = &drive[1].ptr.get();
}

template<kind model, typename Bus, typename Disc>
u16 IWM<model, Bus, Disc>::do_read(u32 addr, u16 mask, u16 old, bool has_effect) {
    if (!has_effect) return 0xFFFF & mask;
    access(addr);
    u8 q67 = (lines.Q6 << 1) | lines.Q7;
    switch (q67) {
        case 0b00: {
            if constexpr (model == mac || model == swim) {
                if (!lines.ENABLE) return 0xFF;
            }
            if constexpr (model == mac || model == swim) {
                return selected_drive->head_byte_at(bus->clock.master_cycles);
            }
            u8 v = regs.data;
            regs.data = 0;
            return v; }
        case 0b10:
            if constexpr (model == mac || model == swim) {
                // The sense line reads the selected drive only while the controller is active,
                // ENABLE high. Inactive, no drive is connected to the head-amp, so the sense reads
                // its disconnected default of 1.
                regs.status.sense = lines.ENABLE ? selected_drive->read_reg(get_drive_reg()) : 1;
            } else {
                regs.status.sense = selected_drive->read_reg(get_drive_reg());
            }
            regs.status.mode = regs.mode.u & 0x1F;
            regs.status.enable = lines.ENABLE;

            if constexpr (model == apple2) regs.shifter = 0;
            return regs.status.u;
        case 0b01:
            return ((!(write.pos == 0 && write.buffer == -1) << 6) |
                ((write.buffer == -1) << 7));
        default: break;
    }
    printf("\nIWM unknown read! %04x q6:%d q7:%d", addr, lines.Q6, lines.Q7);
    return 0;
}

template<kind model, typename Bus, typename Disc>
void IWM<model, Bus, Disc>::clock() {
    // Both Mac drives run their spindles independently; only the selected one feeds RDDATA.
    bool fluxed;
    if constexpr (model == apple2) {
        if (bus->clock.master_cycles >= motor_off_at) {
            motor_off_at = ~0ull;
            motor_off_drive->write_motor_on(false);
            motor_off_drive = nullptr;
        }
        fluxed = selected_drive->clock();
    } else {
        const bool f0 = drive[0].clock();
        const bool f1 = drive[1].clock();
        fluxed = (selected_drive == &drive[0]) ? f0 : f1;
    }
    if (fluxed) {
        // GCR is self-synchronising: a symbol ends when the MSB reaches 1; MFM is not: it packs a
        // byte into 16 cells and locks phase on the A1 sync mark, raw 0x4489, a deliberate clock
        // violation that cannot occur in data.
        bool media_mfm = false;
        if constexpr (model != apple2)
            media_mfm = selected_drive->disc && selected_drive->disc->mfm;
        u32 sym = NO_SYMBOL;
        if (media_mfm) {
            mfm_sh = static_cast<u16>((mfm_sh << 1) | selected_drive->head.flux);
            if (mfm_sh == 0x4489) {
                // A field opens with THREE A1 syncs. The controller reports a single address mark
                // for the run -- it has a dedicated mark register, and delivering a mark through
                // the data register is an error, so the mark is the A1 itself rather than the
                // FE/FB that follows. Emitting all three would also overrun the 2-entry FIFO.
                // Report EVERY A1 of the sync run as a mark. The driver's address-mark search
                // reads FOUR bytes out of the mark register and compares them against an
                // expected sequence (a1 a1 a1 <mark>), restarting the whole search on any
                // mismatch -- so reporting only one A1 could never match, which is why correct,
                // CRC-valid sectors were rejected.
                mfm_cnt = 0;
                ++mfm_sync_run;
                sym = 0xA1u | 0x100u;
                // The sync detector itself satisfies the FIFO's hunt: everything from the address
                // mark onward belongs to the field. Waiting for the mark BYTE to clear it meant
                // the driver re-armed between marks and lost each field.
                // Only a full 3-sync run opens a field, so let the mark symbol itself clear the
                // hunt below rather than clearing it on every A1.
            } else if (mfm_cnt >= 0 && ++mfm_cnt == 16) {
                u8 v = 0;
                for (i32 k = 0; k < 8; k++) // data bits sit at the odd cells: 14,12,...,0
                    v = static_cast<u8>((v << 1) | ((mfm_sh >> (14 - 2 * k)) & 1));
                sym = v;
                if (mfm_sync_run >= 3) ism_crc = 0xCDB4; // preset: CRC after A1 A1 A1
                mfm_sync_run = 0;
                ism_crc ^= static_cast<u16>(v) << 8;
                for (i32 b = 0; b < 8; b++)
                    ism_crc = (ism_crc & 0x8000) ? static_cast<u16>((ism_crc << 1) ^ 0x1021)
                                                 : static_cast<u16>(ism_crc << 1);
                if (ism_crc == 0) sym |= 0x400u;
                mfm_cnt = 0;
            }
        } else {
            regs.shifter = (regs.shifter << 1) | selected_drive->head.flux;
            if (regs.shifter & 0x80) {
                sym = regs.shifter | ((regs.shifter == 0xD5) ? 0x100u : 0u);
                regs.shifter = 0;
            }
        }
        if (sym != NO_SYMBOL) {
            regs.data = static_cast<u8>(sym & 0xFF);

            if constexpr (model == swim) {
                // ISM read mode: ism 0x40 + action 0x08, write 0x10 clear. Before the first mark
                // of a sector the chip is still hunting sync: gap bytes are dropped and 0xD5
                // enters flagged as a MARK. Overrun sets error bit0 and drops the byte.
                if ((bus->swim.ism_mode & 0x58) == 0x48) {
                    const u16 v = static_cast<u16>(sym);
                    bool push = true;
                    // Gap bytes 0x4E/0x00 are dropped until a mark arrives, and everything from
                    // the mark to the end of the field flows. The driver re-arms the hunt between
                    // fields.
                    if (ism.await_mark) {
                        if (v & 0x100) ism.await_mark = 0;
                        else push = false;
                    }
                    if (push) {
                        if (ism.pos < 2) ism.e[ism.pos++] = v;
                        else {
                            ism.error |= 0x01;

                        }
                    }
                }
            }
        }
    };
}

template<kind model, typename Bus, typename Disc>
void IWM<model, Bus, Disc>::catch_up(u64 now) {
    if (now <= cycle_at) { cycle_at = now; return; }
    u64 n = now - cycle_at;
    if (n > 1000000) n = 1000000;
    bus->clock.master_cycles = now;
    for (u64 i = 0; i < n; i++) clock();
    cycle_at = now;
}

template<kind model, typename Bus, typename Disc>
u16 IWM<model, Bus, Disc>::ism_pop() {
    if (ism.pos == 0) return 0xFFFF;
    u16 r = ism.e[0];
    ism.e[0] = ism.e[1];
    ism.pos--;

    return r;
}

template<kind model, typename Bus, typename Disc>
u8 IWM<model, Bus, Disc>::ism_handshake() {
    // reg7 read-mode handshake:
    //   bit0 MARK      head of FIFO is an address mark
    //   bit1 CRCERR    running CRC is non-zero
    //   bit2 RDDATA    the raw read-data line, the cell currently under the head
    //   bit3 SENSE     the Sony status mux, addressed by the CA lines + head-select
    //   bit4 MOTORON   spindle running
    //   bit5 ERROR     sticky error latch
    //   bit6 DAT2BYTE  FIFO holds 2 bytes
    //   bit7 DAT1BYTE  FIFO holds >=1 byte
    u8 h = 0;
    bool media_mfm = false;
    if constexpr (model != apple2) media_mfm = selected_drive->disc && selected_drive->disc->mfm;
    if (ism.pos) {
        if (ism.e[0] & 0x100) h |= 0x01; // head of FIFO is an address mark
        // bit1 = "CRC not zero". GCR sector checksums are verified in software by the .Sony driver.
        if (!media_mfm || !(ism.e[0] & 0x400)) h |= 0x02;
    }
    if (selected_drive->head.flux) h |= 0x04;
    if (lines.ENABLE && selected_drive->read_reg(get_drive_reg())) h |= 0x08;
    if (selected_drive->motor_on) h |= 0x10;
    if (ism.error) h |= 0x20;
    if (ism.pos == 2) h |= 0xC0;
    else if (ism.pos == 1) h |= 0x80;
    return h;
}

template<kind model, typename Bus, typename Disc>
u8 IWM<model, Bus, Disc>::get_drive_reg() const {
    if constexpr (model == mac || model == swim) {
        // Sony 3.5" drive register address: the three CA lines pick the register, the
        // head-select line is the high bit.
        return (lines.CA2 << 2) | (lines.CA1 << 1) | lines.CA0 | (lines.HEADSEL << 3);
    }
    return lines.HEADSEL | (lines.CA0 << 1) | (lines.CA1 << 2) | (lines.CA2 << 3);
}

template<kind model, typename Bus, typename Disc>
void IWM<model, Bus, Disc>::access(u32 addr) {
    u32 reg = (model == mac || model == swim) ? ((addr >> 9) & 15) : (addr & 15);
    if constexpr (model == apple2) {
        switch (reg) {
            // Phase controls (Disk II 4-phase stepper)
            // Even regs 0,2,4,6 = PHASE 0-3 OFF
            // Odd  regs 1,3,5,7 = PHASE 0-3 ON
            case 0: case 2: case 4: case 6:
                selected_drive->phases &= ~(1u << (reg >> 1));
                break;
            case 1: case 3: case 5: case 7: {
                u8 p = reg >> 1; // phase number 0-3
                if (!(selected_drive->phases & (1u << p))) {
                    // Newly energised phase -- compute stepper movement.
                    // Phase p corresponds to quarter-tracks p, p+4, p+8, ...
                    // Find the nearest such QT to the current position.
                    i32 curr_qt = static_cast<i32>(selected_drive->quarter_track);
                    i32 delta = static_cast<i32>(p) - (curr_qt & 3); // raw, may be +/-3
                    if (delta > 2) delta -= 4; // choose shorter path
                    if (delta < -2) delta += 4; // delta now in {-2,-1,0,+1,+2}

                    i32 max_qt = selected_drive->disc ? static_cast<i32>(selected_drive->disc->disc.tracks.size() * 2 - 2) : 68; // 35-track image ... QT 0..68
                    i32 new_qt = curr_qt + delta;
                    if (new_qt < 0) new_qt = 0;
                    if (new_qt > max_qt) new_qt = max_qt;

                    if (new_qt != curr_qt) {
                        selected_drive->quarter_track = static_cast<u32>(new_qt);
                        u32 new_track = static_cast<u32>(new_qt) >> 1;
                        if (new_track != selected_drive->head.track_num) {
                            //printf("\n[IWM] Step: QT %d...%d  track %d...%d", curr_qt, new_qt, selected_drive->head.track_num, new_track);
                            selected_drive->head.track_num = new_track;
                            if (selected_drive->disc)
                                selected_drive->setup_track();
                        }
                    }
                }
                selected_drive->phases |= (1u << p);
                break;
            }
            case 8:
                if (selected_drive->motor_on && motor_off_at == ~0ull) {
                    motor_off_at = bus->clock.master_cycles + disk2_motor_off_delay;
                    motor_off_drive = selected_drive;
                }
                break;
            case 9:
                if (motor_off_drive && motor_off_drive != selected_drive) motor_off_drive->write_motor_on(false);
                motor_off_at = ~0ull;
                motor_off_drive = nullptr;
                selected_drive->write_motor_on(true);
                break;
            case 10: selected_drive = &drive[0]; break;
            case 11:
                // Its status reads "not present", reg 7, which is how the .Sony driver learns the
                // external bay is empty.
                selected_drive = &drive[1];
                break;
            case 12: lines.Q6 = 0; break;
            case 13: lines.Q6 = 1; break;
            case 14: lines.Q7 = 0; break;
            case 15: lines.Q7 = 1; break;
        }
        return;
    }
    switch (reg) {
        case 0: lines.CA0 = 0; break;
        case 1: lines.CA0 = 1; break;
        case 2: lines.CA1 = 0; break;
        case 3: lines.CA1 = 1; break;
        case 4: lines.CA2 = 0; break;
        case 5: lines.CA2 = 1; break;
        case 6: lines.LSTRB = 0; break;
        case 7: lines.LSTRB = 1; selected_drive->write_reg(get_drive_reg()); break;
        case 8: lines.ENABLE = 0; break;
        case 9: lines.ENABLE = 1; break;
        case 10:
            lines.SELECT = 0;
            selected_drive = &drive[0];
            break;
        case 11:
            lines.SELECT = 1;
            // Mac/SWIM: SELECT picks internal(0)/external(1); drive[1].installed=false is how
            // the .Sony probe learns the bay is empty. Leaving selection on drive[0] made the
            // absent external bay answer "drive exists" -- the OS then services a phantom
            // second floppy forever (and its post-insert flow forks from real hardware's).
            if constexpr (model == apple2) {
                if (num_drives > 1) selected_drive = &drive[1];
            } else {
                selected_drive = &drive[1];
            }
            break;
        case 12: lines.Q6 = 0; break;
        case 13: lines.Q6 = 1; break;
        case 14: lines.Q7 = 0; break;
        case 15: lines.Q7 = 1; break;
    }
}

template<kind model, typename Bus, typename Disc>
void IWM<model, Bus, Disc>::write_HEADSEL(u8 what) {
    lines.HEADSEL = what;
    drive[0].head.side = what;
    drive[1].head.side = what;
}

template<kind model, typename Bus, typename Disc>
void IWM<model, Bus, Disc>::do_write(u32 addr, u16 mask, u16 val) {
    access(addr);
    u8 q67e = (lines.Q6 << 2) | (lines.Q7 << 1) | lines.ENABLE;
    switch (q67e) {
        case 0b110:
            regs.mode.u = val;
            return;
        case 0b111:
            if (write.buffer == -1) {
                printf("\nDisk write with data in buffer..");
            }
            write.buffer = val;
            return;
    }
}
}
