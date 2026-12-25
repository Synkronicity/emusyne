#pragma once

#include <array>
#include <memory>

#include "component/cpu/ppc/ppc.h"
#include "helpers/int.h"

namespace XBOX360 {

// A waiting loop's park (core::wait_call): hostcall WAIT_CALL_BASE + n over an instruction of a loop that a look found a
// thread could only wait in, put there at run time, its displaced word kept with it. (Beside xbox360_patches.h's numbers.)
constexpr u32 WAIT_CALL_BASE = 0x120000;
constexpr u32 WAIT_SITES = 64;

// Whether a guest thread, where it stands, is in a loop it can only wait in: one round leaves its registers and memory as they
// were, so it goes round until a word it read changes or an interrupt comes. Found by running the code on a copy of the
// registers, its stores held back, and coming to the same state again; nothing of the machine changes.
//
// Integer instructions, branches and accesses to RAM only. Anything else could be the way out of the loop or an effect of it
// (a device, the time base, a reservation, a system call, the vector and floating-point units, whose registers are not
// compared), and the thread is taken to be at work.
struct wait_loop {
    // Bytes of RAM the rounds read, and those they stored (another thread may wait for the loop to store them again): the loop
    // stays one while each still holds `value`.
    struct word {
        u32 physical{}, bytes{};
        u64 value{};
    };
    static constexpr u32 MOST_WORDS = 64, MOST_STORES = 48, MOST_STEPS = 1200;
    std::array<word, MOST_WORDS> words{};
    u32 count{};
    // The loop's lowest address, in the title where it has any there (for the counts by loop), and the instructions run.
    u64 at{};
    u32 steps{};
    // A place on the round for a park's host call: an instruction of the loop's own function (none of one it calls: those may
    // be anyone's), with no access to memory and no branch, that may run twice with one effect (a compare, an addi into
    // another register). `sited`: the round has such a call already (its number + 1).
    struct place {
        u64 ea{};
        u32 physical{}, op{};
        bool found{};
    } site{};
    u32 sited{};
    // Where it is not one: the instruction that says so, or 0 (it did not come round, or a word it stored holds something else).
    u64 refused_at{};
    u32 refused_op{};

    // Where the machine's RAM is and how an address leads to it: false for anything that is not plain RAM the access may touch
    // now. A page is asked for once a look.
    struct memory {
        void *self{};
        const u8 *ram{};
        bool (*page)(void *self, u64 ea, bool write, bool fetch, u32 &physical){};
        // A host call's word met in the code: the instruction it displaced and its number, where it is a waiting loop's park
        // (0 for any other: the look ends there).
        u32 (*displaced)(void *self, u32 word, u32 &number){};
    };
    bool look(const PPC::core &c, const memory &m, u32 most = MOST_STEPS);

    [[nodiscard]] static u64 value_at(const u8 *ram, u32 physical, u32 bytes) {
        u64 v = 0;
        for (u32 k = 0; k < bytes; ++k) v = v << 8 | __atomic_load_n(ram + physical + k, __ATOMIC_ACQUIRE);
        return v;
    }
    [[nodiscard]] bool holds(const u8 *ram) const {
        for (u32 n = 0; n < count; ++n)
            if (value_at(ram, words[n].physical, words[n].bytes) != words[n].value) return false;
        return true;
    }
    // A bit for each doubleword of `words`, by its place in its page, for a store's quick look: where its bit is clear, no word
    // is there.
    u64 lines{};
    [[nodiscard]] static u64 line_bit(u64 address) { return u64{1} << ((static_cast<u32>(address & 0xff8) >> 3) * 0x9E3779B1u >> 26); }

private:
    struct runner;
    std::unique_ptr<PPC::core> copy; // the registers it runs on (made at the first look)
};

} // namespace XBOX360
