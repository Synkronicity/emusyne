#pragma once
#include <cstddef>

#include "helpers/int.h"

// The audio controller (PCI 1:9.0, BAR0 0xEA001600): two DMA engines that play a ring of 32
// descriptors each, the first to the analogue outputs and the second (+0x10) to the digital one
// (its +0x1C reads as an IEC 60958 channel status, inferred). Sources, documentation only:
// libxenon's drivers/xenon_sound/sound.c, and the 4532 kernel's driver (start 0x800EF908 and
// 0x800EFAD8, stop 0x800EF700 and 0x800EF7D0, submit 0x800EFD30, its interrupt 0x800F0038).
//
// Each engine (registers at +0x0 and +0x10):
//   +0x0 the descriptor ring's physical address. A descriptor is two little-endian words: the
//        buffer's physical address, then 0x80000000 | its length in bytes (libxenon and the kernel
//        both write that bit; what it means is not known, and one without it is reported).
//   +0x4 read: the descriptor being played (bits 0-4), the last valid one (8-12) and the bytes
//        left in the one being played (16-31). Written: the last valid descriptor (bits 8-12).
//   +0x8 control: bit 24 runs the engine; bits 0, 2, 3, 4 are status, cleared by writing 1 (the
//        kernel's interrupt writes back what it read; libxenon writes 0x1D08001C): bit 3 a
//        descriptor finished, bit 2 the engine reached the last valid descriptor and waits, bit 0
//        the engine stopped (the kernel's stop routine clears bit 24 and waits for it). Bits 26-28
//        enable the interrupt for status bits 2-4 (the kernel sets them, libxenon sets them).
//        Every meaning here is inferred from those two drivers.
// +0xC a setting both engines share (libxenon writes 0x1C; the kernel read-modify-writes several
//      bits for each engine as it starts and stops it): kept, its fields not modelled.
//
// Playback: 48 kHz, 16-bit stereo (libxenon's "xenon assumes a 48kHz sample rate"), 192,000 bytes
// a second of machine time, the samples not heard. An engine starts at descriptor 0 when it is
// set running (the kernel's bookkeeping starts there), plays each descriptor's length, and stops at
// the last valid descriptor until a write of +0x4 moves it on.
//
// Not the hardware's: an engine whose "descriptor finished" interrupt is enabled and has gone
// unanswered (bit 3 still set) through HOLD_AFTER more descriptors holds, playing nothing, until
// bit 3 is written back (reported). The 17559 kernel's interrupt keeps the last valid descriptor
// one behind the one it read (31 ahead) and writes back the status it read last; on the hardware it
// runs within microseconds. A host stall of the thread running it (its lock waits, the host's
// scheduling) lets machine time run on: 31 descriptors (165 ms of 1 KB ones) between its +0x4 write
// and its write-back, and the write-back clears the "finished" the engine set on reaching the last
// valid one, leaving "waiting" alone; the next interrupt, seeing no "finished", only clears that,
// and the driver's submit spins for ever on an engine that waits (BioShock Infinite's loading
// screens, about one run in three).
namespace XBOX360::AUDIO {

struct memory {
    void *context{};
    // A little-endian word of physical RAM; false where none is there.
    bool (*read32)(void *context, u32 physical, u32 &value){};
    // Each 32-bit frame an engine plays, as read from its buffer (little-endian), in order.
    void (*frame)(void *context, u32 engine, u32 value){};
};

struct engine {
    u32 list{}, control{}, last_valid{}, index{}, remaining{};
    // The descriptor being played: its buffer's physical address and length in bytes.
    u32 buffer{}, length{};
    bool list_written{}, control_written{};
    bool waiting{}; // at the last valid descriptor, its bytes played
    u32 unanswered{}; // descriptors finished since "finished" (bit 3) was set and not written back
    u32 holds{};      // times it held for an unanswered interrupt
    u32 dry{};        // times it played its last valid descriptor out: the game had queued no more (the sound's underrun)
    u64 at{};       // machine time played up to
    u64 fraction{}; // bytes owed, in units of 1/50000
};

struct core {
    // Descriptors an engine plays past an unanswered "finished" interrupt before it holds.
    static constexpr u32 HOLD_AFTER = 16;
    engine engines[2]{};
    // An engine's +0x4 as a read returns it: the descriptor played, the last valid one, the bytes left.
    u32 position(u32 e) const { return engines[e].index | (engines[e].last_valid << 8) | (engines[e].remaining << 16); }
    u32 setting{};
    bool setting_written{};
    u32 channel_status{};
    bool channel_status_written{};

    void reset();
    // A 32-bit register's value at `offset`; false with `why` set where the machine stops.
    bool read(u32 offset, u32 &value, u64 now, const memory &m, char *why, size_t why_size);
    bool write(u32 offset, u32 value, u64 now, const memory &m, char *why, size_t why_size);
    // Plays both engines up to machine time `now` (3.2 GHz cycles).
    void advance(u64 now, const memory &m);
    bool irq() const;

private:
    void play(engine &e, u64 now, const memory &m);
    static bool held(const engine &e);
    void load(engine &e, const memory &m);
};

} // namespace XBOX360::AUDIO
