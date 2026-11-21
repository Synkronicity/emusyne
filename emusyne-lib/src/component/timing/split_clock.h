#pragma once
#include "helpers/int.h"
#include <algorithm>

namespace TIMING {
struct split_clock {
    static constexpr u64 board_hz = 1'000'000'000;
    u64 cpu_hz{};
    u64 epoch_board{};
    u64 epoch_cpu{};

    [[nodiscard]] u64 cpu_at(u64 board) const {
        if (board <= epoch_board) return epoch_cpu;
        return epoch_cpu + static_cast<u64>(static_cast<unsigned __int128>(board - epoch_board) * cpu_hz /
                                            board_hz);
    }

    [[nodiscard]] u64 board_at(u64 cpu) const {
        if (cpu <= epoch_cpu) return epoch_board;
        return epoch_board + static_cast<u64>((static_cast<unsigned __int128>(cpu - epoch_cpu) * board_hz +
                                               cpu_hz - 1) / cpu_hz);
    }

    [[nodiscard]] u64 board_duration(u64 ticks) const {
        return std::max<u64>(1, static_cast<u64>((static_cast<unsigned __int128>(ticks) * board_hz + cpu_hz - 1) /
                                                  cpu_hz));
    }

    [[nodiscard]] u64 cpu_duration(u64 board) const {
        return static_cast<u64>(static_cast<unsigned __int128>(board) * cpu_hz / board_hz);
    }

    void rebase(u64 board, u64 cpu) {
        epoch_board = board;
        epoch_cpu = cpu;
    }

    void set_rate(u64 hz, u64 board, u64 cpu) {
        if (!hz || hz == cpu_hz) return;
        const u64 ideal = cpu_at(board);
        if (cpu > ideal || epoch_board > board) rebase(board_at(cpu), cpu);
        else rebase(board, ideal);
        cpu_hz = hz;
    }
};

struct cpu_slice {
    bool active{};
    i64 deadline{-1};
    u64 board_start{}, board_end{}, cpu_start{};

    void begin(const split_clock &c, u64 board, u64 end, u64 cpu) {
        active = true;
        board_start = board;
        board_end = end;
        cpu_start = cpu;
        deadline = static_cast<i64>(c.cpu_at(end));
    }

    void shorten(const split_clock &c, u64 board_deadline) {
        if (!active) return;
        board_end = std::clamp(board_deadline, board_start, board_end);
        deadline = static_cast<i64>(c.cpu_at(board_end));
    }

    void stop(const split_clock &c, u64 cpu) {
        if (!active) return;
        deadline = static_cast<i64>(cpu);
        board_end = std::clamp(c.board_at(cpu), board_start, board_end);
    }

    [[nodiscard]] u64 now(const split_clock &c, u64 board, u64 cpu) const {
        if (!active || cpu <= cpu_start) return board;
        return std::max(c.board_at(cpu), board_start);
    }

    u64 end(const split_clock &c, u64 cpu) {
        const u64 elapsed = std::max(board_start, c.board_at(cpu));
        const u64 reached = cpu >= static_cast<u64>(deadline) ? std::max(board_end, elapsed) : elapsed;
        active = false;
        deadline = -1;
        return reached;
    }
};
}
