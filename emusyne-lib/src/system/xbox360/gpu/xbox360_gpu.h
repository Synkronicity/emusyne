#pragma once
#include <array>
#include <atomic>
#include <bit>
#include <vector>
#include <cstddef>
#include <deque>

#include "system/xbox360/xbox360_flip_catcher.h"
#include "helpers/emu_rdtsc.h"
#include "helpers/int.h"
#include "../xbox360_bar_registers.h"
#include "xenos_cp.h"
#include "xenos_edram.h"

// Xenos's registers behind PCI 0:2.0's BAR0 (CB: 0xE4000000). Most are kept as written (see
// xbox360_bar_registers.h). The memory controller's readback is modelled: CB 8192's board-init script
// trains the two memory channels, whose registers sit at +0x2000 and +0x2100, checks each setting
// it loads by reading it back, and tests RAM by writing patterns through the channels' raw command
// path and reading them with the CPU. Both are modelled as that use shows them.
namespace XBOX360::GPU {

struct core {
    BAR::block regs{BAR::xenos_gpu()};
    // Per channel, the setting last loaded through its control register (+0x2028 / +0x2128).
    std::array<u32, 2> loaded{};
    std::array<bool, 2> has_loaded{};

    // The raw command path, per channel: words queued at +0x2030 for the next writes, and each
    // bank's open row.
    struct channel {
        std::deque<u32> queued{};
        std::array<u32, 8> open_row{};
        std::array<bool, 8> row_open{};
        // Per chip group (command bits 13 and 14, active-low selects): driving its ID on DQ.
        std::array<bool, 2> id_out{};
    };
    std::array<channel, 2> channels{};
    // RAM, which the channels' writes reach.
    u8 *ram{};
    u64 ram_size{};
    // XBOX360_MC_TRACE set: every raw command printed.
    bool trace{};
    // XBOX360_DISPLAY_TRACE set: every display register write (+0x6000-0x65FF) printed, its value
    // as the CPU wrote it.
    bool display_trace{};
    // +0xE0: CONFIG_CNTL on ATI's parts (Linux's radeon_reg.h and r128_reg.h, as documentation),
    // whose bits 0-1 and 2-3 swap the bytes of the frame buffer apertures for a big-endian host
    // (r128_reg.h's APER_0_BIG_ENDIAN_16BPP_SWAP 1, _32BPP_SWAP 2; QEMU's ati-vga APER_0_ENDIAN 3,
    // APER_1_ENDIAN 0xC). What bit 4, the one written here, does has no source: taken as the
    // register aperture's byte-order switch below (inferred; a Radeon register reference giving
    // CONFIG_CNTL's bits 4-5, or a read of a CB-written register on hardware before and after the
    // write, would settle it). Register values, little-endian (the CPU sees them swapped):
    // libxenon's xenos_init_phase0 and the 4532 kernel (0x80109610) write 0x00000010 (0x10000000
    // as the CPU stores it); libxenon's Xe_pReset then requires it to read 0x10000000 (0x10 to the
    // CPU, "value after reset not ok" otherwise), and the kernel (0x80109604) skips that write
    // where it reads so already, a warm start. Modelled as that use shows: reads 0 at power-on (a
    // cold start: inferred), and the write makes it read 0x10000000. Any other write stops.
    static constexpr u32 E0_WRITE = 0x00000010, E0_AFTER = 0x10000000;
    u32 e0{};
    // XDVO_REGISTER_INDEX (+0x7950) and _DATA (+0x7954), the Xenon emulator's names: the GPU's
    // own path to the ANA's registers. libxenon's xenos_ana_write and the 1888 kernel (0x8009D0C4)
    // write the index, then the data, and wait while the index still reads the address. Each
    // transfer is done at once; what the index then reads has no source: 0xFF, an address neither
    // the kernel's tables nor libxenon's use (both write ANA register 0 this way too, so 0 would
    // never read done). Both readers only need it to differ from the address written; an index
    // that moves on by one after each data write (as the display's DC_LUT_RW_INDEX does with its
    // colour writes on AVIVO) would satisfy them too. A read of +0x7950 after a transfer on
    // hardware (libxenon on a console) would settle it. The register reaches the ANA the SMC's I2C
    // reaches too (ana_write, the board's).
    static constexpr u32 XDVO_INDEX = 0x7950, XDVO_DATA = 0x7954, XDVO_DONE = 0xff;
    bool xdvo_done{};
    u32 xdvo_index{};
    void (*ana_write)(void *machine, u32 reg, u32 value){};
    // The command processor's microcode RAMs (the Xenon emulator's register names, documentation
    // only): the PFP's at +0x117C (address) and +0x1180 (data), 288 words; the ME's at +0x7E0
    // (write address), +0x7E4 (read address) and +0x7E8 (data), 2304 words. Each data access moves
    // its address on by one. The 4532 kernel (0x800AB9F8) loads both, a word at a time, and reads
    // each back whole, discarding what it reads. Nothing runs the microcode.
    static constexpr u32 PFP_WORDS = 288, ME_WORDS = 2304;
    std::vector<u32> pfp_ucode = std::vector<u32>(PFP_WORDS), me_ucode = std::vector<u32>(ME_WORDS);
    // +0x14000-0x1FFFF: 0x3000 dwords, 4096 96-bit shader instructions' worth, which CB_B 1942 clears
    // (its table at 0x6A60) between +0x3408 writes of 0x800 and 0x1000800. Taken for a window on the
    // shader instruction memory (inferred from its size); kept and read back, nothing else.
    static constexpr u32 SHADER_WINDOW = 0x14000, SHADER_WINDOW_END = 0x20000;
    std::vector<u32> shader_window = std::vector<u32>((SHADER_WINDOW_END - SHADER_WINDOW) / 4);
    u32 pfp_addr{}, me_waddr{}, me_raddr{};

    // The display controller (D1, AMD's AVIVO layout as the 1888 kernel uses it, 0x80093F28 and
    // 0x80094068): the scan-out draws its primary surface (scanout); its timing, scaler and the rest are
    // not modelled. Its line counter (+0x6530, read as the kernel's vertical
    // blank wait, 0x80093F00, reads it) is derived from where the machine's time falls in its frame,
    // lines from the programmed vertical total (+0x6010, the line count less one; NTSC's 525 in the
    // kernel's boot mode 0).
    // The frame: frame_num / frame_den machine cycles (3.2 GHz) long, frames from frame_origin on.
    // Not a whole number of cycles at every rate: NTSC's 1001/60000 s is 160,160,000/3. Its rate
    // from the programmed mode (frame_rate_from_mode), NTSC's before one is set, unless the rate is
    // set (set_rate: rate_num / rate_den cycles, 0 for the mode's; kept across a reset). One
    // schedule: the vertical blank and the line compare fall in these frames, and the board's frame
    // ends at their starts (frame_end_after). Under the display's lock; frame_period is the period
    // for readers without it (the frontend's pacing): frame_num << 16 | frame_den.
    static constexpr u64 NTSC_FRAME_NUM = 160'160'000, NTSC_FRAME_DEN = 3, PAL_FRAME_NUM = 64'000'000, PAL_FRAME_DEN = 1;
    u64 frame_num{NTSC_FRAME_NUM}, frame_den{NTSC_FRAME_DEN}, frame_origin{};
    u64 rate_num{}, rate_den{};
    std::atomic<u64> frame_period{NTSC_FRAME_NUM << 16 | NTSC_FRAME_DEN};
    // A machine time as a time into the frames, in 1/frame_den cycles (0 before frame_origin), and
    // such a time back to the first machine cycle at or after it.
    [[nodiscard]] u64 frame_time(u64 t) const { return (t > frame_origin ? t - frame_origin : 0) * frame_den; }
    [[nodiscard]] u64 machine_time(u64 ft) const { return frame_origin + (ft + frame_den - 1) / frame_den; }
    void frame_rate_from_mode();
    void set_frame_period(u64 num, u64 den);
    // The rate set (num / den cycles a frame, den below 65,536; 0, 0 for the mode's), at once.
    void set_rate(u64 num, u64 den);
    // The machine time the frame after the one `now` falls in starts.
    [[nodiscard]] u64 frame_end_after(u64 now) const;
    // The display controller's block, +0x6000-0x65FF: kept as written, and every register reads 0
    // until written (the owner's decision, 2026-12-02: no source gives their power-on values; where
    // the code wants another, adjust that register). Each first such read is reported.
    static constexpr u32 DISPLAY_BASE = 0x6000, DISPLAY_END = 0x6600;
    std::array<u32, (DISPLAY_END - DISPLAY_BASE) / 4> display{};
    std::array<bool, (DISPLAY_END - DISPLAY_BASE) / 4> display_written{};
    // The display's colour lookup table (libxenon's DC_LUT_* names, at AVIVO's offsets): 256 entries
    // of 10-bit red, green and blue (DC_LUT_30_COLOR: red in bits 20-29, green 10-19, blue 0-9),
    // each written at DC_LUT_RW_INDEX (+0x6488), which moves on by one after each; DC_LUT_AUTOFILL
    // (+0x64A0) bit 0 fills it as a straight line. The scan-out looks each pixel's 8-bit red, green
    // and blue up in it before the scaler. The kernel loads one at boot (a 2.5/2.2 power, about) and
    // games load their own (Dishonored's fades, frame by frame). A straight line until written.
    static constexpr u32 LUT_ENTRIES = 256;
    std::array<u32, LUT_ENTRIES> lut = [] {
        std::array<u32, LUT_ENTRIES> t{};
        for (u32 i = 0; i < LUT_ENTRIES; ++i) {
            const u32 v = (i * 1023 + 127) / 255;
            t[i] = v << 20 | v << 10 | v;
        }
        return t;
    }();
    u32 lut_index{};
    // The table as the scan-out takes it (under the display's lock).
    void lut_copy(std::array<u32, LUT_ENTRIES> &out) const {
        const display_hold hold(*this);
        out = lut;
    }

    // The command processor (xenos_cp.h): its registers in BAR0 go to it, and its writes to the
    // display block come back here (board_register).
    XENOS::core cp;
    // The EDRAM link (xenos_edram.h): BAR0 +0x3C00 and +0x3C40-0x3CB4.
    XENOS::edram link;
    // RAM for the command processor, once the board has it.
    void connect(u8 *memory, u64 bytes);
    // The board's graphics interrupt (the Xenos bridge's routing and the interrupt controller), for
    // the CP's INTERRUPT packets: kept across resets.
    void *machine{};
    bool (*interrupt)(void *machine, u32 cpu_mask, char *why, size_t why_size){};
    // The command processor's resolves kept on the GPU (XENOS::cp_port::kept_pages), to the machine.
    void (*kept_pages)(void *machine, u32 begin, u32 end, bool on){};
    bool (*kept_page)(void *machine, u32 physical){};
    void (*page_story)(void *machine, u32 physical, char *out, size_t size){};
    void (*keep_pages)(void *machine, u32 begin, u32 end, u64 serial, std::vector<u32> *taken){};
    bool (*take_back)(void *machine, u32 begin, u32 end){};
    // A write the CPU can see is in RAM (XENOS::cp_port::memory_written), to the machine. Any thread.
    void (*memory_written)(void *machine){};
    // The display's events looked for, and a held ring tried again: each millisecond.
    bool tick(u64 now, char *why, size_t why_size);
    // A ring held by a WAIT_REG_MEM tried again: the board calls it every WAIT_POLL cycles while the
    // ring is held. The packet's own poll interval (its last word, 0x100 in Direct3D's) is GPU clocks,
    // about half a microsecond; a millisecond's poll let the CPU run far ahead of the GPU (bootanim
    // rewrote a frame's data between its predicated tiles, which then showed two frames at once).
    static constexpr u64 WAIT_POLL = 4096;
    bool poll(u64 now, char *why, size_t why_size) {
        clock = now;
        return cp.retry(why, why_size);
    }
    // The display's vertical blank interrupt (AVIVO's names, AMD's register documentation):
    // D1MODE_VBLANK_STATUS (+0x6534) bit 0 set where the vertical blank starts, acknowledged by writing its
    // bit 4; the summary at +0x6544 bit 0; D1MODE_INT_MASK (+0x6540) bit 0 raises the graphics
    // interrupt (the board's, `graphics_interrupt`).
    static constexpr u32 VBLANK_STATUS = 0x6534, VLINE_STATUS = 0x653c, INT_MASK = 0x6540, INT_STATUS = 0x6544;
    bool vblank_occurred{};
    // The primary surface's address (+0x6110) written: the machine told after it, the display's lock let go (`changed`: to
    // another address). A game's flip.
    void (*surface_written)(void *machine, u32 address, bool changed){};
    // The display's events (display_events): the times each was last looked for, and the machine
    // time of the next (the board calls display_events when it passes).
    // display_due is read without the display's lock (the timeline asks whether it has passed).
    u64 vblank_checked{}, vline_checked{};
    std::atomic<u64> display_due{};
    // The vertical blanks raised, the machine time the last was due at (frame_origin + n periods + its line's offset), and
    // those that fell together with a later one (two due between two looks: one interrupt for both).
    u64 vblanks{}, vblank_at{}, vblanks_merged{}, vblanks_unseen{}; // unseen: raised with the last not acknowledged yet
    // `ahead`: by the machine's timeline thread before it has the machine's lock (the GPU's clock and the renderer's loss left to
    // its next event in turn).
    bool display_events(u64 now, char *why, size_t why_size, bool ahead = false);
    [[nodiscard]] bool crtc_lines(u64 &lines, u64 &first_active, u64 &blank_start) const;
    // The field a flip at `now` is for: the one whose hard deadline (halfway through its active scanout) is the next to come,
    // so begun already where the flip is late for it. False before a mode is set.
    [[nodiscard]] bool field_at(u64 now, flip_catcher::field &f) const;
    // Whether the last vertical blank's interrupt is not acknowledged yet.
    [[nodiscard]] bool vblank_pending() const;
    [[nodiscard]] bool vline_frame_offset(u64 lines, u64 first, u64 blank_start, u64 &offset) const;
    // The line compare (+0x6538): set when the line counter enters it, D1MODE_VLINE_STATUS
    // (+0x653C) bit 0 until bit 4 is written there; the summary at +0x6544 bit 16.
    bool vline_occurred{};
    // The display line counter at a machine time (xbox360_gpu.cpp); `lines`, the vertical total.
    [[nodiscard]] u64 line_counter(u64 now, u64 &lines) const;
    bool (*graphics_interrupt)(void *machine, char *why, size_t why_size){};
    // The scan-out's primary surface (D1GRPH, AVIVO's names as libxenon's xenos.h gives them, as
    // documentation): its address (+0x6110), pitch in pixels (+0x6120), the window in it from the
    // surface offsets (+0x6124, +0x6128) and the start and end (+0x612C-0x6138), and the control word
    // (+0x6104; its bits 0-1, the depth, 2 for 32 bits). The CPU's numbers. False until
    // D1GRPH_ENABLE (+0x6100) bit 0.
    // The display path after it (AVIVO's layout; the values the 1888 kernel writes): the CRTC's
    // active area from its blank start and end (+0x6004 horizontal, +0x6014 vertical: start in
    // bits 16-28, end in 0-12), the output; the viewport into the surface's window (+0x6580 start,
    // +0x6584 size: x or width in bits 16-28, y or height in 0-12); and the scaler (+0x6590 bit 0
    // enables it), its ratios source pixels per output pixel in 2.24 fixed point (+0x65B4
    // horizontal, +0x65C4 vertical: 0x01800000, 1.5, for the dashboard's 960x720 on 640x480).
    // The borders round the picture inside the active area (black), inferred from Ridge Racer 6's
    // letterbox: with its 1280x720 at 2.0 on 640x480 it writes 60 to +0x6044 and +0x6048 (60 lines
    // above and below a 360-line picture) and 0 to +0x604C and +0x6050; with the dashboard's 1.5
    // crop, all four 0. Which of the first two is the top is not seen (both alike); the last two as
    // left and right is the pattern's guess (zero in all seen). AVIVO's own (D1MODE_EXT_OVERSCAN at
    // +0x6588, +0x658C) are not written.
    struct surface {
        u32 address, pitch, x, y, width, height, control;
        u32 out_width, out_height;
        u32 view_x, view_y, view_width, view_height;
        bool scaled;
        u32 h_ratio, v_ratio;
        u32 border_left, border_right, border_top, border_bottom;
    };
    [[nodiscard]] bool scanout(surface &s) const;
    // A display register (+0x6000-0x65FF) as the CPU wrote it: false where never written.
    bool display_value(u32 offset, u32 &value) const {
        const u32 i = (offset - DISPLAY_BASE) / 4;
        value = display_written[i] ? std::byteswap(display[i]) : 0u;
        return display_written[i];
    }
    // The machine's time at the latest access or tick: for the command processor's reads of the
    // display's line counter.
    std::atomic<u64> clock{};
    // The display block's own lock (a leaf: nothing is called out of it): its registers, its events'
    // state and the scan-out's reads. The CPUs reach the block without the GPU's lock (the kernel's
    // vertical blank handler acknowledges it while the device thread runs the ring and waits for the
    // renderer under that lock); the CP's writes to it (board_register) and the device thread's
    // events take this one inside the GPU's.
    mutable std::atomic<bool> display_busy{false};
    struct display_hold {
        const core &g;
        explicit display_hold(const core &k) : g(k) {
            while (g.display_busy.exchange(true, std::memory_order_acquire)) emu_cpu_relax();
        }
        ~display_hold() { g.display_busy.store(false, std::memory_order_release); }
        display_hold(const display_hold &) = delete;
        display_hold &operator=(const display_hold &) = delete;
    };
    // Whether a BAR0 offset is the display block's: reached under its own lock only.
    static bool is_display(u32 offset) { return offset >= DISPLAY_BASE && offset < DISPLAY_END; }

    void reset();
    // now: the machine's cycle count, for the display's line counter.
    bool read(u32 offset, u32 &value, u64 now, char *why, size_t why_size);
    bool write(u32 offset, u32 value, char *why, size_t why_size);

private:
    bool command(int ch, u32 value, char *why, size_t why_size);
    // The display block's registers, under its lock (read and write come here first).
    bool display_read(u32 offset, u32 &value, u64 now, char *why, size_t why_size);
    bool display_write(u32 offset, u32 value, char *why, size_t why_size);
    // A display register by the command processor (its value the CPU's number): `handled` false
    // where the index is not the display block's.
    bool display_access(u32 index, bool writing, u32 &value, bool &handled, char *why, size_t why_size);
};

} // namespace XBOX360::GPU
