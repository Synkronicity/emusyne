#pragma once
#include "helpers/int.h"
#include <algorithm>
#include <atomic>

namespace DYNAMIC {
struct clock {
    u64 counter_hz{}, board_hz{}, board_frame{}, period_q32{}, base_period_q32{};
    u32 rate_percent{100};
    const std::atomic<u64> *display_refresh{}, *display_period{};
    i64 display_offset{};
    u64 anchor_counter{}, anchor_board{}, target_counter{}, target_board{}, segment_end_board{};
    bool anchored{};
    u64 epoch_counter{}, epoch_board{};
    u64 slice_end_counter{}, stall_limit{};
    bool between_slices{};
    bool fresh{};
    static constexpr u64 max_rate = 4;
    u64 compile_allowance{}, compile_budget{}, compile_left{}, frame_counter{};
    u64 slips{}, slipped_board{}, short_frames{}, dropped_board{}, boundaries{};
    u64 compile_slips{}, compile_slipped_board{};
    u64 charges{}, charged_counter{};
    u64 wait_slips{}, wait_slipped_board{};

    void configure(u64 host_hz, u64 board_ticks_hz, u64 frame_board_ticks, u64 frame_hz_num, u64 frame_hz_den) {
        counter_hz = host_hz;
        board_hz = board_ticks_hz;
        board_frame = frame_board_ticks;
        period_q32 = base_period_q32 =
            static_cast<u64>((static_cast<unsigned __int128>(host_hz) * frame_hz_den << 32) / frame_hz_num);
        rate_percent = 100;
        stall_limit = host_hz / 1000;
        compile_allowance = host_hz / 4000;
        compile_budget = host_hz / 250;
    }

    [[nodiscard]] u64 nominal_counter(u64 b) const {
        return static_cast<u64>((static_cast<unsigned __int128>(b) * period_q32 >> 32) / board_frame);
    }

    [[nodiscard]] u64 nominal_board(u64 c) const {
        return static_cast<u64>((static_cast<unsigned __int128>(c) * board_frame << 32) / period_q32);
    }

    // Fast forward: from now on, a frame comes due every 100 / percent of the nominal period, the clock anchored
    // afresh at board (the board time now). A frame shorter than the display's no longer meets its refreshes
    // (boundary_counter keeps to the nominal times then).
    void set_rate(u64 now, u64 board, u32 percent) {
        if (!percent || percent == rate_percent) return;
        rate_percent = percent;
        period_q32 = std::max<u64>(1, static_cast<u64>(static_cast<unsigned __int128>(base_period_q32) * 100 / percent));
        if (anchored) anchor(now, board);
    }

    [[nodiscard]] u64 due_counter(u64 b) const { return epoch_counter + nominal_counter(b - epoch_board); }
    void anchor(u64 now, u64 board) {
        anchor_counter = epoch_counter = now;
        anchor_board = epoch_board = board;
        target_board = segment_end_board = (board / board_frame + 1) * board_frame;
        target_counter = boundary_counter(now, due_counter(target_board));
        anchored = true;
        slice_end_counter = now;
        between_slices = true;
        fresh = true;
        frame_counter = now;
        compile_left = compile_budget;
    }

    [[nodiscard]] u64 board_at(u64 c) const {
        if (!between_slices || c <= slice_end_counter) return mapped(c);
        const u64 stopped = std::min(mapped(c), mapped(slice_end_counter) + nominal_board(stall_limit));
        if (fresh || c < target_counter) return stopped;
        return std::max(stopped, boundary_before(c).board);
    }

    [[nodiscard]] u64 mapped(u64 c) const {
        if (c <= anchor_counter) return anchor_board;
        if (c < target_counter)
            return anchor_board + static_cast<u64>(static_cast<unsigned __int128>(c - anchor_counter) *
                                                   (segment_end_board - anchor_board) / (target_counter - anchor_counter));
        return target_board + nominal_board(c - target_counter);
    }

    [[nodiscard]] u64 counter_at(u64 b) const {
        if (b <= anchor_board) return anchor_counter;
        if (b < segment_end_board)
            return anchor_counter + static_cast<u64>((static_cast<unsigned __int128>(b - anchor_board) *
                                                      (target_counter - anchor_counter) + (segment_end_board - anchor_board) - 1) /
                                                     (segment_end_board - anchor_board));
        if (b <= target_board) return target_counter;
        return target_counter + static_cast<u64>(((static_cast<unsigned __int128>(b - target_board) * period_q32 >> 32) +
                                                  board_frame - 1) / board_frame);
    }

    [[nodiscard]] bool contracted() const {
        return nominal_counter(segment_end_board - anchor_board) > target_counter - anchor_counter + 1;
    }

    bool slice_begins(u64 now) {
        if (anchored && fresh) {
            anchor(now, std::min(board_at(now), anchor_board + nominal_board(stall_limit)));
            between_slices = fresh = false;
            return true;
        }
        const bool stalled = anchored && between_slices;
        const u64 seen = board_at(now);
        if (stalled && now >= target_counter && slice_end_counter < target_counter)
            segment_end_board = std::min(segment_end_board, mapped(slice_end_counter) + nominal_board(stall_limit));
        between_slices = false;
        if (!stalled) return false;
        const bool crossed = advance(now);
        const u64 before = mapped(now);
        if (seen == before) return crossed;
        if (seen < before) {
            slips++;
            slipped_board += before - seen;
        }
        restart(now, seen);
        return true;
    }

    void slice_ends(u64 now) {
        slice_end_counter = now;
        between_slices = true;
    }

    bool charge(u64 began, u64 now) {
        if (!anchored || fresh || !between_slices || now <= began) return false;
        slice_end_counter = std::min(now, slice_end_counter + (now - std::max(began, slice_end_counter)));
        charges++;
        charged_counter += now - began;
        return true;
    }

    bool advance(u64 now) {
        if (now < target_counter) return false;
        do {
            if (segment_end_board < target_board) {
                short_frames++;
                dropped_board += target_board - segment_end_board;
            }
            anchor_counter = frame_counter = target_counter;
            anchor_board = target_board;
            target_board += board_frame;
            segment_end_board = target_board;
            target_counter = boundary_counter(anchor_counter, due_counter(target_board));
            compile_left = compile_budget;
            boundaries++;
        } while (now >= target_counter);
        return true;
    }

    bool host_work(u64 began, u64 now) {
        if (!anchored || fresh || between_slices) return false;
        const bool crossed = advance(now);
        const u64 from = std::max(began + compile_allowance, frame_counter);
        const u64 excess = now > from ? std::min(now - from, compile_left) : 0;
        if (!excess) return crossed;
        const u64 seen = mapped(now - excess), before = mapped(now);
        if (seen >= before) return crossed;
        compile_left -= excess;
        compile_slips++;
        compile_slipped_board += before - seen;
        restart(now, seen);
        return true;
    }

    bool slip(u64 from, u64 now) {
        if (!anchored || fresh || between_slices) return false;
        const bool crossed = advance(now);
        from = std::max(from, frame_counter);
        if (now <= from) return crossed;
        const u64 seen = mapped(from), before = mapped(now);
        if (seen >= before) return crossed;
        wait_slips++;
        wait_slipped_board += before - seen;
        restart(now, seen);
        return true;
    }

    void tsc_parameters(u64 now, u64 tsc_hz, u64 carry, u64 &start, u64 &base, u64 &per_tick) const {
        const auto tsc = [&](u64 b) { return static_cast<u64>(static_cast<unsigned __int128>(b) * tsc_hz / board_hz); };
        start = now;
        const u64 board_tsc = tsc(board_at(now));
        if (carry <= board_tsc || now >= target_counter) {
            base = std::max(board_tsc, carry);
            per_tick = static_cast<u64>((static_cast<unsigned __int128>(segment_end_board - anchor_board) * tsc_hz << 32) /
                                        (static_cast<unsigned __int128>(board_hz) * (target_counter - anchor_counter)));
            return;
        }
        base = carry;
        const u64 meet = tsc(segment_end_board);
        per_tick = meet > carry ? static_cast<u64>((static_cast<unsigned __int128>(meet - carry) << 32) / (target_counter - now)) : 0;
        if (tsc_floor_shift && counter_hz)
            per_tick = std::max(per_tick, static_cast<u64>((static_cast<unsigned __int128>(tsc_hz) << 32) / counter_hz) >>
                                              tsc_floor_shift);
    }
    u32 tsc_floor_shift{};

private:
    struct boundary { u64 counter, board; };
    [[nodiscard]] boundary boundary_before(u64 c) const {
        boundary at{target_counter, target_board};
        for (;;) {
            const u64 next = boundary_counter(at.counter, due_counter(at.board + board_frame));
            if (next > c) return at;
            at = {next, at.board + board_frame};
        }
    }

    [[nodiscard]] u64 boundary_counter(u64 previous, u64 nominal) const {
        if (!display_refresh || !display_period) return nominal;
        const u64 last = display_refresh->load(std::memory_order_acquire);
        const u64 period = display_period->load(std::memory_order_acquire);
        if (!last || !period) return nominal;
        const u64 frame = period_q32 >> 32;
        const u64 step = std::max<u64>(1, (frame + period / 2) / period) * period;
        if (step * 100 < frame * 95 || step * 100 > frame * 105) return nominal;
        const i64 refresh = static_cast<i64>(last) + display_offset, p = static_cast<i64>(step);
        const i64 wanted = static_cast<i64>(nominal);
        i64 k = (wanted - refresh) / p;
        if (wanted - refresh - k * p < 0) --k;
        if (2 * (wanted - refresh - k * p) >= p) ++k;
        const i64 at = refresh + k * p;
        return at > static_cast<i64>(previous) ? static_cast<u64>(at) : nominal;
    }

    void restart(u64 now, u64 seen) {
        anchor_counter = now;
        anchor_board = seen;
        if (seen >= target_board) {
            target_board = (seen / board_frame + 1) * board_frame;
            target_counter = std::max(boundary_counter(now, due_counter(target_board)), now + 1);
        }
        segment_end_board = std::min(target_board, seen + max_rate * nominal_board(target_counter - now));
    }
};

struct pacer {
    u64 nominal_hz{};
    u64 frame_key{}, frame_board{}, frame_cycles{};
    u64 holds{}, hold_ticks{}, event_holds{}, frames{}, unused_cycles{};
    u64 forgiven{}, forgiven_cycles{};
    [[nodiscard]] u64 allowed(const clock &c, u64 b) const {
        return static_cast<u64>(static_cast<unsigned __int128>(b - frame_board) * nominal_hz / c.board_hz);
    }

    void begin(const clock &c, u64 now_board, u64 cycles) {
        const u64 start = now_board / c.board_frame * c.board_frame;
        if (frames && start == frame_key) return;
        u64 base = cycles;
        if (frames) {
            const u64 end = frame_cycles + allowed(c, frame_key + c.board_frame);
            if (end > cycles) unused_cycles += end - cycles;
            else base = end;
        }
        frame_board = frames ? start : now_board;
        frame_key = start;
        frame_cycles = base;
        frames++;
    }

    u64 forgive(const clock &c, u64 now_board, u64 cycles, u64 waited) {
        const u64 used = cycles - frame_cycles, now = allowed(c, now_board);
        if (!waited || used <= now) return 0;
        const u64 lead = std::min(used - now, waited);
        forgiven++;
        forgiven_cycles += lead;
        return lead;
    }

    [[nodiscard]] u64 resume_board(const clock &c, u64 now_board, u64 cycles) const {
        const u64 used = cycles - frame_cycles;
        if (used <= allowed(c, now_board)) return 0;
        return frame_board + static_cast<u64>((static_cast<unsigned __int128>(used) * c.board_hz + nominal_hz - 1) / nominal_hz);
    }

    [[nodiscard]] u64 deadline(const clock &c, u64 until_board) const {
        return frame_cycles + allowed(c, until_board);
    }
};
}
