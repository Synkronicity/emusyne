#!/opt/homebrew/bin/python3.14
"""Xbox 360 draw-dump corpus: Xenos dumps replayed headless and compared with their baselines.

  x360_corpus.py add NAME DUMP [--bin BIN]     copy DUMP in as NAME, replay it, keep that as its baseline
  x360_corpus.py check [--bin BIN] [--only SUBSTR] [--pngs]
                                                replay each dump; report what differs from its baseline
  x360_corpus.py accept NAME [NAME...]          the last check's results become the baseline
  x360_corpus.py trim IN OUT --from FRAME [--to FRAME]
                                                a dump cut to those frames: the first event kept
                                                carries every register as it stood, and only the
                                                blobs the events kept read stay
  x360_corpus.py list

A dump is what XBOX360_DUMP=path[,first frame[,frames]] writes from a run (xenos_dump.h): each draw
packet's register changes, shaders and the RAM it read. emusyne-headless's xenos-replay draws it
again from those alone, writing results.txt (an event a line, a resolve with the hash of its
destination afterwards) and each frame's front buffer as a PNG. The same build replays a dump the
same every time, so any line that differs from the baseline is a change in what the capture or the
renderer makes of the guest's draws: a regression, or an improvement to accept.

The corpus: CORPUS/NAME.x3d (and NAME.x3d.seeds, EDRAM as the dump began, where it has them), its baseline CORPUS/NAME/results.txt and front-buffer PNGs, and the
last check's under CORPUS/NAME/check/. CORPUS is X360_CORPUS or ~/Documents/emu/corpus/x360.
"""
import argparse, os, shutil, struct, subprocess, sys
from pathlib import Path

CORPUS = Path(os.environ.get("X360_CORPUS", str(Path.home() / "Documents/emu/corpus/x360")))
DEFAULT_BIN = Path.home() / "dev/emusyne-x360/cmake-build-xbox360/emusyne-headless/emusyne-headless"


def replay(binary, dump, out, pngs=True):
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True)
    run = subprocess.run(["nice", "-n", "5", str(binary), "xenos-replay", str(dump), str(out), "all" if pngs else "none"],
                         capture_output=True, text=True, timeout=1800)
    (out / "replay.log").write_text(run.stdout + run.stderr)
    return run.returncode, out / "results.txt"


def lines(path):
    return path.read_text().splitlines() if path.exists() else []


def compare(base, now):
    """The lines that differ (by event index, the line's first field), in order."""
    b = {l.split(" ", 1)[0]: l for l in base}
    n = {l.split(" ", 1)[0]: l for l in now}
    out = []
    for key in sorted(set(b) | set(n), key=lambda k: (int(k.rstrip(":")) if k.rstrip(":").isdigit() else 1 << 40, k)):
        if b.get(key) != n.get(key):
            out.append((b.get(key, "(none)"), n.get(key, "(none)")))
    return out


def cmd_add(args):
    CORPUS.mkdir(parents=True, exist_ok=True)
    dump = CORPUS / f"{args.name}.x3d"
    shutil.copyfile(args.dump, dump)
    # Its seeds (EDRAM as it began), which the replay starts from, travel with it.
    if Path(f"{args.dump}.seeds").exists():
        shutil.copyfile(f"{args.dump}.seeds", f"{dump}.seeds")
    rc, results = replay(args.bin, dump, CORPUS / args.name / "base")
    for f in (CORPUS / args.name / "base").iterdir():
        shutil.move(str(f), CORPUS / args.name / f.name)
    shutil.rmtree(CORPUS / args.name / "base")
    print(f"{args.name}: replayed (exit {rc}), {len(lines(CORPUS / args.name / 'results.txt'))} events; baseline kept")
    return 0


def cmd_check(args):
    failed = 0
    for dump in sorted(CORPUS.glob("*.x3d")):
        name = dump.stem
        if args.only and args.only not in name:
            continue
        rc, results = replay(args.bin, dump, CORPUS / name / "check", args.pngs)
        diffs = compare(lines(CORPUS / name / "results.txt"), lines(results))
        if not diffs:
            print(f"{name}: same ({len(lines(results))} events)")
            continue
        failed += 1
        print(f"{name}: {len(diffs)} lines differ (exit {rc}); the first:")
        for b, n in diffs[:8]:
            print(f"  was: {b}\n  now: {n}")
        print(f"  PNGs: baseline {CORPUS / name}, now {CORPUS / name / 'check'}")
    return 1 if failed else 0


def cmd_accept(args):
    for name in args.names:
        check = CORPUS / name / "check"
        if not (check / "results.txt").exists():
            print(f"{name}: no check to accept")
            continue
        for f in (CORPUS / name).iterdir():
            if f.is_file():
                f.unlink()
        for f in check.iterdir():
            shutil.move(str(f), CORPUS / name / f.name)
        shutil.rmtree(check)
        print(f"{name}: the last check is the baseline now")
    return 0


def records(data):
    """A dump's records after its header: (tag, payload)."""
    at = 16
    while at + 8 <= len(data):
        tag, size = struct.unpack_from("<II", data, at)
        at += 8
        if at + size > len(data):
            return
        yield tag, data[at:at + size]
        at += size


def cmd_trim(args):
    data = Path(args.input).read_bytes()
    if data[:8] != b"XDUMP360":
        print(f"{args.input}: not a dump")
        return 1
    count = struct.unpack_from("<I", data, 12)[0]
    regs = [0] * count
    blobs, kept, first = {}, [], True
    for tag, p in records(data):
        if tag == 1:
            blobs[struct.unpack_from("<Q", p, 0)[0]] = p
            continue
        frame = struct.unpack_from("<Q", p, 0)[0]
        q = 8 + 16 + 16
        n = struct.unpack_from("<I", p, q)[0]
        changed = [struct.unpack_from("<II", p, q + 4 + 8 * i) for i in range(n)]
        for index, value in changed:
            if index < count:
                regs[index] = value
        rest = p[q + 4 + 8 * n:]
        if frame < args.frm or (args.to is not None and frame > args.to):
            continue
        if first:
            # Every register as it stood, not only those this event changed.
            changed = [(i, v) for i, v in enumerate(regs) if v]
            first = False
        body = p[:q] + struct.pack("<I", len(changed)) + b"".join(struct.pack("<II", i, v) for i, v in changed) + rest
        m = struct.unpack_from("<I", rest, 0)[0]
        reads = [struct.unpack_from("<Q", rest, 4 + 16 * i + 8)[0] for i in range(m)]
        shaders = struct.unpack_from("<QQ", p, 24)
        kept.append((body, [h for h in list(shaders) + reads if h]))
    with open(args.output, "wb") as out:
        out.write(data[:16])
        written = set()
        for body, needs in kept:
            for h in needs:
                if h not in written and h in blobs:
                    out.write(struct.pack("<II", 1, len(blobs[h])) + blobs[h])
                    written.add(h)
            out.write(struct.pack("<II", 2, len(body)) + body)
    print(f"{args.output}: {len(kept)} events, {Path(args.output).stat().st_size / 1e6:.1f} MB")
    return 0


def cmd_list(args):
    for dump in sorted(CORPUS.glob("*.x3d")):
        base = lines(CORPUS / dump.stem / "results.txt")
        print(f"{dump.stem}: {dump.stat().st_size / 1e6:.1f} MB, {len(base)} events in its baseline")
    return 0


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    a = sub.add_parser("add"); a.add_argument("name"); a.add_argument("dump"); a.add_argument("--bin", type=Path, default=DEFAULT_BIN)
    c = sub.add_parser("check"); c.add_argument("--bin", type=Path, default=DEFAULT_BIN); c.add_argument("--only"); c.add_argument("--pngs", action="store_true")
    r = sub.add_parser("accept"); r.add_argument("names", nargs="+")
    t = sub.add_parser("trim"); t.add_argument("input"); t.add_argument("output")
    t.add_argument("--from", dest="frm", type=int, required=True); t.add_argument("--to", type=int)
    sub.add_parser("list")
    args = p.parse_args()
    return {"add": cmd_add, "check": cmd_check, "accept": cmd_accept, "list": cmd_list, "trim": cmd_trim}[args.cmd](args)


if __name__ == "__main__":
    sys.exit(main())
