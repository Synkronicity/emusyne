#!/usr/bin/env python3
"""Analyze a KVM resident sampling profile (KVM_PROFILE=<csv>, emusyne-host/kvm/kvm_runtime.cpp).

usage: analyze-kvm-profile.py <samples.csv> [--map <XBOX_NATIVE_MAP manifest>] [--top N]
                              [--from-ns T] [--to-ns T]

Each sample is the vCPU's RIP at a kick, plus the C frames above it up to the first return address
in the generated-code pool. Code-pool addresses resolve through the block manifest by time (pool
addresses are reused), as tools/windows/analyze-whp-jit-profile.py does; C addresses resolve through
the modules' symbol tables (the <csv>.maps snapshot and nm). Reports:
  1. where the vCPU's time goes: guest code (by manifest record type), C (by function), idle halts
  2. the hottest guest blocks (guest EIP, record type, share)
  3. the hottest C functions (self), and the guest blocks that called into them
"""
import argparse, bisect, collections, os, pathlib, subprocess, sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))
from x86_jit_profile import RangeMap, load_manifest, marker_for, marker_label  # noqa: E402

# Resident functions where the vCPU waits: their samples are idle time, not work.
IDLE = ("resident_wait_until", "resident_halt_until_event", "resident_nap", "host_wait",
        "kvm_spurious_interrupt")


class Symbols:
    """Module ranges from the maps snapshot, and each module's symbols from nm."""
    def __init__(self, maps_path):
        self.modules = []  # (lo, hi, base, path)
        bases = {}
        for line in open(maps_path):
            fields = line.split()
            if len(fields) < 6 or not fields[5].startswith("/"):
                continue
            lo, hi = (int(x, 16) for x in fields[0].split("-"))
            offset, path = int(fields[2], 16), fields[5]
            bases.setdefault(path, lo - offset)
            if "x" in fields[1]:
                self.modules.append((lo, hi, bases[path], path))
        self.modules.sort()
        self.starts = [m[0] for m in self.modules]
        self.tables = {}

    def table(self, path):
        if path not in self.tables:
            entries = []
            for flags in (["--defined-only"], ["-D", "--defined-only"]):
                out = ""
                for tool in ("nm", "llvm-nm"):  # binutils or LLVM, whichever the box has
                    try:
                        out = subprocess.run([tool, "-C", "-n", *flags, path], capture_output=True, text=True).stdout
                        break
                    except FileNotFoundError:
                        continue
                for line in out.splitlines():
                    parts = line.split(" ", 2)
                    if len(parts) == 3 and parts[1] in "tTwWiI":
                        try:
                            entries.append((int(parts[0], 16), parts[2]))
                        except ValueError:
                            pass
                if entries:
                    break
            entries.sort()
            self.tables[path] = ([e[0] for e in entries], [e[1] for e in entries])
        return self.tables[path]

    def name(self, pc):
        i = bisect.bisect_right(self.starts, pc) - 1
        if i < 0 or pc >= self.modules[i][1]:
            return None
        lo, hi, base, path = self.modules[i]
        addrs, names = self.table(path)
        j = bisect.bisect_right(addrs, pc - base) - 1
        module = os.path.basename(path)
        return f"{names[j]} [{module}]" if j >= 0 else f"? [{module}]"


def short(name, width=110):
    return name if len(name) <= width else name[:width - 3] + "..."


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("samples")
    ap.add_argument("--map")
    ap.add_argument("--top", type=int, default=25)
    ap.add_argument("--from-ns", type=int, default=0)
    ap.add_argument("--to-ns", type=int, default=0)
    args = ap.parse_args()
    symbols = Symbols(args.samples + ".maps")
    ranges = RangeMap(load_manifest(pathlib.Path(args.map))) if args.map else None

    total = 0
    where = collections.Counter()        # top-level classification
    blocks = collections.Counter()       # guest blocks (guest code samples, or C called from them)
    self_c = collections.Counter()       # C functions, self time
    callers = collections.defaultdict(collections.Counter)  # C function -> calling guest block
    markers = collections.Counter()
    unresolved = collections.Counter()
    for line in open(args.samples):
        if line.startswith("#") or line.startswith("unix_ns"):
            continue
        fields = line.strip().split(",")
        if len(fields) < 2:
            continue
        ns, rip = int(fields[0]), int(fields[1], 16)
        if args.from_ns and ns < args.from_ns or args.to_ns and ns > args.to_ns:
            continue
        frames = [int(f, 16) for f in fields[2:]]
        total += 1

        def guest(pc):
            if not ranges:
                return None, "no map"
            record, why = ranges.resolve(pc, ns)
            if not record:
                return None, why
            return record, "mapped"

        c_name = symbols.name(rip)
        if c_name is None:  # generated code (the pool is anonymous memory)
            record, why = guest(rip)
            if record:
                label = f"{record.record_type} {record.guest_eip:08x}"
                blocks[label] += 1
                where[f"guest code: {record.record_type}"] += 1
                markers[marker_label(marker_for(record, rip), record.record_type)] += 1
            else:
                where["guest code (unresolved)"] += 1
                unresolved[why] += 1
            continue
        if any(idle in c_name for idle in IDLE):
            where["idle (resident halt/wait)"] += 1
            continue
        self_c[c_name] += 1
        where["C (emulator)"] += 1
        # The guest block that called into C: the walk's last frame, inside the pool.
        caller = "?"
        if frames and symbols.name(frames[-1]) is None:
            record, _ = guest(frames[-1])
            caller = f"{record.record_type} {record.guest_eip:08x}" if record else "unresolved"
        callers[c_name][caller] += 1

    if not total:
        sys.exit("no samples in the window")
    print(f"{total} samples")
    print("\n== where the vCPU's time goes")
    for key, n in where.most_common():
        print(f"{100 * n / total:6.1f}%  {key}")
    if unresolved:
        print("   unresolved guest code: " + ", ".join(f"{k}={v}" for k, v in unresolved.items()))
    print(f"\n== hottest guest blocks (guest code samples)")
    for key, n in blocks.most_common(args.top):
        print(f"{100 * n / total:6.2f}%  {key}")
    if markers:
        print(f"\n== guest code by marker")
        for key, n in markers.most_common(12):
            print(f"{100 * n / total:6.2f}%  {key}")
    print(f"\n== hottest C functions (self) and their guest callers")
    for name, n in self_c.most_common(args.top):
        top_callers = ", ".join(f"{c}:{v}" for c, v in callers[name].most_common(3))
        print(f"{100 * n / total:6.2f}%  {short(name)}\n          from {top_callers}")


if __name__ == "__main__":
    main()
