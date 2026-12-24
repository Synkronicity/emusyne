#pragma once

#include <algorithm>
#include <bit>

#include "helpers/int.h"

namespace XBOX360 {

// Which display field each flip's picture belongs to and when it is to be seen, as the Xbox's scanout catcher has it
// (system/xbox/gpu/timing.cpp). Times in machine cycles.
//
// A field's soft deadline is active scanout's start, plus `buffer`; its hard deadline is halfway through that scanout.
//  - Up to the soft deadline a flip is the field's picture, seen at the soft deadline: of several, the last.
//  - From there to the hard one, a field without a picture takes the flip and shows it at once; one that has its picture
//    leaves the flip to the next field.
//  - After the hard deadline a flip is the next field's (field_at names that one).
// A game whose flips come from its vertical blank's handler, and late, twice within 60 fields, has the soft deadline moved
// back a millisecond, to the hard one at most; it returns to scanout's start once its flips stop coming mostly from there.
struct flip_catcher {
    struct field {
        u64 start{}, half{}, next{}; // active scanout's start, halfway through it, the next field's start
    };
    static constexpr u64 MILLISECOND = 3'200'000;

    u64 buffer{}, taken{}, late_handler_field{}, resets{};
    u64 followed_field{}; // the last field with a picture shown off the blank (it takes no field from a handler's flip)
    u64 handler_bits{};
    u32 handler_seen{};
    // Flips by their soft deadline, those of them after another for the same field, after it for a field with nothing (seen at
    // once), left to the next field, the handler's late ones, and off the vertical blank on a variable refresh display.
    u64 by_soft{}, superseded{}, late{}, next_field{}, handler_late{}, followed{};

    [[nodiscard]] u64 soft(const field &f) const { return std::min(f.start + buffer, f.half); }

    // Whether the game flips from its vertical blank's handler: over three quarters of its last flips.
    [[nodiscard]] bool from_handler() const { return handler_seen >= 32 && 4 * static_cast<u32>(std::popcount(handler_bits)) > 3 * handler_seen; }

    // Whether a field has its picture already (its own flip's, or one left to it).
    [[nodiscard]] bool has_picture(const field &f) const {
        return (taken >= f.start && taken <= f.next) || (followed_field >= f.start && followed_field <= f.next);
    }

    // When the picture of a flip at `now` is to be seen. `f`: the field whose hard deadline is the next to come. `handler`: the
    // game's vertical blank handler made it. `follow`: the display's refresh follows the pictures.
    u64 flip(u64 now, const field &f, bool handler, bool follow) {
        handler_bits = handler_bits << 1 | (handler ? 1 : 0);
        if (handler_seen < 64) ++handler_seen;
        // Under half of the last 64 to return, over three quarters to move back: a game near either does not go to and fro.
        const u32 by_handler = static_cast<u32>(std::popcount(handler_bits));
        if (buffer && handler_seen >= 32 && 2 * by_handler < handler_seen) buffer = 0, ++resets;
        if (follow && !handler) {
            ++followed;
            followed_field = std::max(followed_field, f.start);
            return now;
        }
        const u64 at = soft(f);
        if (now <= at) {
            ++by_soft;
            if (taken >= f.start) ++superseded;
            taken = std::max(taken, f.start);
            return at;
        }
        if (taken >= f.start) {
            ++next_field;
            taken = std::max(taken, f.next);
            return f.next + (at - f.start);
        }
        taken = f.start;
        ++late;
        if (handler && handler_seen >= 32 && 4 * by_handler > 3 * handler_seen) {
            ++handler_late;
            if (late_handler_field && f.start - late_handler_field <= 60 * (f.next - f.start)) buffer = std::min(buffer + MILLISECOND, f.half - f.start);
            late_handler_field = f.start;
        }
        return now;
    }
};

// Direct3D shows a finished picture from its vertical blank's handler: one done just after a blank waits for the next, though
// the field has until its hard deadline. So a blank whose turn it is for a picture waits for one not done yet, up to that
// deadline (Rise of the Tomb Raider, every second blank: its pictures come 34 +/- 4 ms apart, and 1 in 6 took one blank or
// three). Which blanks: by the last flips' distances. Two waits in vain, and none until a flip comes. Times in machine cycles.
struct blank_wait {
    static constexpr u32 HISTORY = 16;
    static constexpr u64 HANDLED = 320'000; // from the picture's interrupt to its callback done, 0.1 ms

    u8 apart[HISTORY]{};
    u32 seen{}, vain{};
    u64 last_blank{}, done_at{}, waiting_for{};
    bool done{}; // a picture finished and not flipped to yet
    u64 waits{}, met{}, cycles{};

    // A picture finished (Direct3D's swap callback, its argument one of the display's surfaces).
    void finished(u64 now) { done = true, done_at = now; }

    // The game flipped, in blank number `blank`.
    void flip(u64 blank) {
        if (last_blank && blank > last_blank) apart[seen++ % HISTORY] = static_cast<u8>(std::min<u64>(blank - last_blank, 255));
        last_blank = blank;
        done = false, vain = 0;
    }

    // Every how many blanks the game shows a picture: the middle one of its last flips' distances. 0: not known yet.
    [[nodiscard]] u32 turn() const {
        if (seen < HISTORY) return 0;
        u8 a[HISTORY];
        std::copy(std::begin(apart), std::end(apart), a);
        std::nth_element(a, a + HISTORY / 2, a + HISTORY);
        return a[HISTORY / 2];
    }

    // Whether blank number `blank`, due at `due`, waits on at `now`; `limit`: the last moment it may come.
    bool wait(u64 blank, u64 due, u64 now, u64 limit) {
        const u32 every = turn();
        bool on = every && every < 5 && vain < 2 && last_blank && blank >= last_blank + every && now < limit;
        if (on && done) on = now < done_at + HANDLED;
        if (on && waiting_for != blank) waiting_for = blank, ++waits;
        if (!on && waiting_for == blank) {
            cycles += now - due;
            if (done) ++met;
            else ++vain;
            waiting_for = 0;
        }
        return on;
    }
};

} // namespace XBOX360
