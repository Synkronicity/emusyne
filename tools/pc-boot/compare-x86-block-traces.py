#!/usr/bin/env python3
"""Align PC x86 architectural traces while ignoring resolver-only boundaries."""

import argparse
import sys


def load(path: str) -> list[tuple[str, str]]:
    rows: list[tuple[str, str]] = []
    with open(path, encoding="utf-8") as stream:
        for line in stream:
            if not line.startswith("b="):
                continue
            row = line.rstrip().split(" ", 1)[1]
            # `h` is cumulative over the tier's boundary stream, so it is intentionally not an
            # architectural convergence key. Native/CI ownership provenance is appended after it
            # and likewise differs by construction. Older rows ended at `h`; newer rows carry the
            # provenance fields, so strip from the hash marker onward rather than treating `h` as
            # a line suffix.
            hash_marker = row.find(" h=")
            rows.append((row if hash_marker < 0 else row[:hash_marker], line.rstrip()))
    return rows


def next_convergence(
    left: list[tuple[str, str]], li: int, right: list[tuple[str, str]], ri: int, lookahead: int
) -> tuple[int, int] | None:
    """Find the nearest shared future state, allowing unique rows on both sides."""
    left_stop = min(len(left), li + lookahead + 1)
    right_stop = min(len(right), ri + lookahead + 1)
    right_first: dict[str, int] = {}
    for index in range(ri, right_stop):
        right_first.setdefault(right[index][0], index)

    best: tuple[int, int, int, int] | None = None
    for index in range(li, left_stop):
        other = right_first.get(left[index][0])
        if other is None:
            continue
        left_skip = index - li
        right_skip = other - ri
        if not left_skip and not right_skip:
            continue
        # Minimize the farthest scan first, then total discarded boundaries. This avoids
        # matching a common hot-loop state much later when an earlier convergence exists.
        candidate = (
            max(left_skip, right_skip), left_skip + right_skip, left_skip, right_skip
        )
        if best is None or candidate < best:
            best = candidate
    return None if best is None else (best[2], best[3])


def main() -> int:
    parser = argparse.ArgumentParser(
        description=(
            "Compare CPU state-trace window rows. Extra rows which rejoin an identical "
            "architectural state/cycle point are classified as resolver/link-cache boundaries."
        )
    )
    parser.add_argument("left")
    parser.add_argument("right")
    parser.add_argument("--lookahead", type=int, default=64)
    parser.add_argument(
        "--context", type=int, default=0,
        help="print this many aligned/skipped rows before an architectural mismatch",
    )
    args = parser.parse_args()

    left = load(args.left)
    right = load(args.right)
    li = ri = inserted_left = inserted_right = 0
    history: list[tuple[str, int, int, str, str]] = []
    while li < len(left) and ri < len(right):
        if left[li][0] == right[ri][0]:
            if args.context:
                history.append(("match", li, ri, left[li][1], right[ri][1]))
                history = history[-args.context :]
            li += 1
            ri += 1
            continue
        convergence = next_convergence(left, li, right, ri, args.lookahead)
        if convergence is not None:
            left_skip, right_skip = convergence
            inserted_left += left_skip
            inserted_right += right_skip
            if args.context:
                for offset in range(left_skip):
                    history.append(("left-only", li + offset, ri, left[li + offset][1], ""))
                for offset in range(right_skip):
                    history.append(("right-only", li, ri + offset, "", right[ri + offset][1]))
                history = history[-args.context :]
            li += left_skip
            ri += right_skip
            continue
        print(f"architectural mismatch: left row {li}, right row {ri}")
        if args.context:
            print("alignment context:")
            for kind, old_li, old_ri, left_full, right_full in history:
                print(f"  {kind} left={old_li} right={old_ri}")
                if left_full:
                    print(f"    L {left_full}")
                if right_full:
                    print(f"    R {right_full}")
        print(f"left:  {left[li][1]}")
        print(f"right: {right[ri][1]}")
        return 1

    print(
        f"aligned {li} left / {ri} right rows; resolver-only insertions: "
        f"left={inserted_left}, right={inserted_right}; tails: "
        f"left={len(left) - li}, right={len(right) - ri}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
