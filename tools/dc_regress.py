#!/opt/homebrew/bin/python3.14
"""Dreamcast library regression sweep: run every disc through the headless host renderer, then compare.

  dc_regress.py run OUT LABEL BIN [--tier el1|legacy] [--full-fb 0|1] [--option K=V]... [--jobs N]
                    [--only SUBSTR] [--entries FILE] [--boot-frames N] [--rec-cap N]
  dc_regress.py compare OUT A B [--noise A2] [--sheets]
  dc_regress.py list

Entries: every recording (the gallery's, then notes_recipes' as notes-*), and every disc that has none,
booted with a pinned RTC. A recording runs to its end (at most --rec-cap frames) with eight shots
spread over it; a boot runs --boot-frames with a shot every 600 frames. Each shot is the host
renderer's display (_hw_) and the VRAM scanout (_sw_); with --option sw_renderer=1 only the scanout
of the software rasterizer.

Results land in OUT/LABEL/<entry>/result.json (rc, seconds, shot md5s, the renderer counters at
each shot). Identical PNGs across runs are hard links into OUT/store, so a run costs disk only for
images no earlier run produced. A run whose result.json exists is skipped: rerunning resumes.

compare reports, per entry, the shots that differ between labels A and B, crashes and missing
shots, and the renderer counters that differ. With --noise A2 (a second run of A), a shot that also
differs between A and A2 is the baseline's own run-to-run variance, not a regression. --sheets
writes A|B|difference images for each differing shot under OUT/diffs-A-B/.
"""
import argparse, concurrent.futures as cf, hashlib, json, os, re, subprocess, sys, time
from pathlib import Path

ROMS = Path.home() / "Documents/emu/rom/dreamcast"
# DC_REGRESS_NOTES: the notes recordings from another directory (a build that predates a recording format
# gets converted copies under the same names).
RECDIRS = [(Path.home() / "dev/emusyne-gallery/recordings/dreamcast", ""),
           (Path(os.environ.get("DC_REGRESS_NOTES",
                                str(Path.home() / "dev/jocasta-emu-notes_recipes/recordings/gameplay"))), "notes-")]
BOOT_RTC = "1735732800"
SHOT_RE = re.compile(r"^\[shot f(\d+)\] frame (\d+)\s+(.*)$")


def discs():
    out = []
    for p in sorted(ROMS.iterdir()):
        if p.is_file() and p.suffix.lower() in (".chd", ".cdi", ".gdi"):
            out.append(p)
        elif p.is_dir():
            out += sorted(q for q in p.iterdir() if q.suffix.lower() in (".gdi", ".cdi"))
    return out


def recording_info(path):
    rom, frames, body = None, 0, False
    for ln in path.read_text(errors="ignore").splitlines():
        if not body:
            if ln.startswith("rom "):
                rom = ln[4:].strip()
            elif not ln.strip():
                body = True
            continue
        parts = ln.split()
        if len(parts) >= 2 and parts[1].isdigit():
            frames += int(parts[1])
    return rom, frames


def slug(text):
    return re.sub(r"[^a-z0-9]+", "-", text.lower()).strip("-")[:60]


def entries(boot_frames, rec_cap):
    by_name = {d.name: d for d in discs()}
    out, covered = [], set()
    for d, prefix in RECDIRS:
        for rec in sorted(d.glob("*.einp")):
            rom, n = recording_info(rec)
            if rom not in by_name or n < 60:
                continue
            n = min(n, rec_cap)
            shots = sorted({max(1, n * k // 8 - 1) for k in range(1, 9)})
            out.append(dict(name=prefix + rec.stem, disc=str(by_name[rom]), replay=str(rec), frames=n, shots=shots))
            covered.add(rom)
    for name, d in by_name.items():
        if name in covered:
            continue
        shots = list(range(599, boot_frames, 600))
        out.append(dict(name="boot-" + slug(d.stem), disc=str(d), replay=None, frames=boot_frames, shots=shots))
    return out


def md5(path):
    h = hashlib.md5()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def store_png(store, png):
    """Replace png with a hard link to the store's copy of its content; returns the md5."""
    digest = md5(png)
    kept = store / f"{digest}.png"
    if kept.exists():
        png.unlink()
        os.link(kept, png)
    else:
        os.link(png, kept)
    return digest


def run_one(e, a, out):
    rundir = out / a.label / e["name"]
    result = rundir / "result.json"
    if result.exists():
        return json.loads(result.read_text())
    rundir.mkdir(parents=True, exist_ok=True)
    cmd = [a.bin, "--hw-render", "--legacy" if a.tier == "legacy" else "--el1", e["disc"]]
    cmd += ["--replay", e["replay"]] if e["replay"] else ["--rtc", BOOT_RTC]
    cmd += ["--frames", str(e["frames"])]
    for s in e["shots"]:
        cmd += ["--shot", str(s)]
    cmd += ["--option", "chd_mode=2", "--option", f"full_fb={a.full_fb}"]
    for kv in a.option:
        cmd += ["--option", kv]
    cmd += ["--out", str(rundir / "shot")]
    t0 = time.time()
    timed_out = False
    with open(rundir / "log.txt", "w") as log:
        try:
            rc = subprocess.run(cmd, cwd=rundir, stdout=log, stderr=subprocess.STDOUT, timeout=a.timeout).returncode
        except subprocess.TimeoutExpired:
            rc, timed_out = -9, True
    secs = round(time.time() - t0, 1)
    store = out / "store"
    shots, counters, execution = {}, {}, ""
    for png in sorted(rundir.glob("shot_*_f*.png")):
        shots[png.name[len("shot_"):]] = store_png(store, png)
    for ln in (rundir / "log.txt").read_text(errors="ignore").splitlines():
        if ln.startswith("execution: "):
            execution = ln[len("execution: "):]
        m = SHOT_RE.match(ln.strip())
        if m:
            counters[m.group(1)] = dict(kv.split("=") for kv in m.group(3).split() if "=" in kv)
            counters[m.group(1)]["frame"] = m.group(2)
    res = dict(name=e["name"], rc=rc, timeout=timed_out, secs=secs, execution=execution,
               expected=len(e["shots"]), shots=shots, counters=counters, cmd=cmd)
    result.write_text(json.dumps(res, indent=1))
    return res


def cmd_run(a):
    a.bin = str(Path(a.bin).resolve())  # each run starts in its own directory
    out = Path(a.out)
    (out / "store").mkdir(parents=True, exist_ok=True)
    es = entries(a.boot_frames, a.rec_cap)
    if a.only:
        es = [e for e in es if a.only.lower() in e["name"].lower()]
    if a.entries:
        wanted = set(Path(a.entries).read_text().split())
        es = [e for e in es if e["name"] in wanted]
    (out / a.label).mkdir(parents=True, exist_ok=True)
    (out / a.label / "config.json").write_text(json.dumps(vars(a), indent=1))
    # Longest first, so the slowest runs do not finish alone at the end.
    es.sort(key=lambda e: -e["frames"])
    print(f"{a.label}: {len(es)} entries, jobs={a.jobs}, tier={a.tier}, full_fb={a.full_fb}", flush=True)
    done = 0
    with cf.ThreadPoolExecutor(max_workers=a.jobs) as ex:
        futs = {ex.submit(run_one, e, a, out): e for e in es}
        for f in cf.as_completed(futs):
            r = f.result()
            done += 1
            flag = "TIMEOUT" if r["timeout"] else f"rc={r['rc']}"
            short = "" if len(r["shots"]) == 2 * r["expected"] or len(r["shots"]) == r["expected"] else \
                f" shots={len(r['shots'])}/{r['expected']}"
            print(f"[{done:3d}/{len(es)}] {flag:7s} {r['secs']:7.1f}s {r['name']}{short}", flush=True)


def load_label(out, label):
    res = {}
    for p in (out / label).glob("*/result.json"):
        r = json.loads(p.read_text())
        res[r["name"]] = r
    return res


def sheet(a_png, b_png, out_png):
    import numpy as np
    from PIL import Image
    a = np.asarray(Image.open(a_png).convert("RGB")).astype(np.int16)
    b = np.asarray(Image.open(b_png).convert("RGB")).astype(np.int16)
    if a.shape != b.shape:
        return f"size {a.shape[1]}x{a.shape[0]} vs {b.shape[1]}x{b.shape[0]}"
    d = np.abs(a - b).max(axis=2)
    big = d > 8
    h, w = d.shape
    vis = np.zeros((h, w, 3), np.uint8)
    vis[big] = (255, 0, 255)
    vis[(d > 0) & ~big] = (90, 90, 90)
    img = Image.new("RGB", (w * 3, h))
    img.paste(Image.fromarray(a.astype(np.uint8)), (0, 0))
    img.paste(Image.fromarray(b.astype(np.uint8)), (w, 0))
    img.paste(Image.fromarray(vis), (w * 2, 0))
    img.save(out_png)
    if not big.any():
        return f"{int((d > 0).sum())} px off by at most {int(d.max())}"
    ys, xs = big.nonzero()
    return f"{int(big.sum())} px off by > 8 (worst {int(d.max())}), x {xs.min()}-{xs.max()} y {ys.min()}-{ys.max()}"


def cmd_compare(a):
    out = Path(a.out)
    A, B = load_label(out, a.a), load_label(out, a.b)
    N = load_label(out, a.noise) if a.noise else {}
    lines, tsv = [], ["entry\tshot\tverdict\tdetail"]
    totals = dict(same=0, differ=0, noise=0, missing=0)
    crashes, counter_diffs = [], []
    for name in sorted(set(A) | set(B)):
        ra, rb = A.get(name), B.get(name)
        if not ra or not rb:
            lines.append(f"{name}: only in {a.a if ra else a.b}")
            continue
        for r, lab in ((ra, a.a), (rb, a.b)):
            if r["rc"] != 0 or r["timeout"]:
                crashes.append(f"{name} [{lab}]: {'timeout' if r['timeout'] else 'rc=' + str(r['rc'])} after {r['secs']}s")
        rn = N.get(name)
        for shot in sorted(set(ra["shots"]) | set(rb["shots"])):
            ha, hb = ra["shots"].get(shot), rb["shots"].get(shot)
            if ha == hb:
                totals["same"] += 1
                continue
            if not ha or not hb:
                totals["missing"] += 1
                verdict, detail = "missing", f"missing in {a.a if not ha else a.b}"
            elif rn and rn["shots"].get(shot) not in (None, ha):
                totals["noise"] += 1
                verdict, detail = "noise", f"{a.a} differs from itself"
            else:
                totals["differ"] += 1
                verdict, detail = "DIFFER", ""
                if a.sheets:
                    dd = out / f"diffs-{a.a}-{a.b}"
                    dd.mkdir(exist_ok=True)
                    detail = sheet(out / "store" / f"{ha}.png", out / "store" / f"{hb}.png",
                                   dd / f"{name}__{shot}")
            tsv.append(f"{name}\t{shot}\t{verdict}\t{detail}")
            lines.append(f"{name} {shot}: {verdict} {detail}".rstrip())
        for f in sorted(set(ra["counters"]) & set(rb["counters"]), key=int):
            ca, cb = ra["counters"][f], rb["counters"][f]
            keys = [k for k in sorted(set(ca) | set(cb)) if ca.get(k) != cb.get(k)]
            if keys:
                counter_diffs.append(f"{name} f{f}: " + " ".join(f"{k} {ca.get(k)}->{cb.get(k)}" for k in keys))
    secs_a = sum(r["secs"] for r in A.values())
    secs_b = sum(r["secs"] for r in B.values())
    head = [f"{a.a} vs {a.b}" + (f" (noise: {a.noise})" if a.noise else ""),
            f"entries: {len(A)} / {len(B)}; shots same {totals['same']}, differ {totals['differ']}, "
            f"baseline noise {totals['noise']}, missing {totals['missing']}",
            f"run time total: {secs_a:.0f}s / {secs_b:.0f}s (parallel runs; not a benchmark)",
            f"crashes/timeouts: {len(crashes)}"] + ["  " + c for c in crashes]
    report = "\n".join(head + ["", "== shots =="] + lines + ["", "== renderer counters that differ =="] + counter_diffs)
    (out / f"compare-{a.a}-{a.b}.txt").write_text(report + "\n")
    (out / f"compare-{a.a}-{a.b}.tsv").write_text("\n".join(tsv) + "\n")
    print("\n".join(head))
    print(f"report: {out / f'compare-{a.a}-{a.b}.txt'}")


def cmd_list(a):
    for e in entries(a.boot_frames, a.rec_cap):
        print(f"{e['name']}\t{e['frames']}\t{'rec' if e['replay'] else 'boot'}\t{Path(e['disc']).name}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run")
    r.add_argument("out"); r.add_argument("label"); r.add_argument("bin")
    r.add_argument("--tier", choices=("el1", "legacy"), default="el1")
    r.add_argument("--full-fb", type=int, default=0)
    r.add_argument("--option", action="append", default=[])
    r.add_argument("--jobs", type=int, default=4)
    r.add_argument("--only", default="")
    r.add_argument("--entries", default="")
    r.add_argument("--timeout", type=int, default=1800)
    c = sub.add_parser("compare")
    c.add_argument("out"); c.add_argument("a"); c.add_argument("b")
    c.add_argument("--noise", default="")
    c.add_argument("--sheets", action="store_true")
    l = sub.add_parser("list")
    for p in (r, l):
        p.add_argument("--boot-frames", type=int, default=3600)
        p.add_argument("--rec-cap", type=int, default=12000)
    a = ap.parse_args()
    {"run": cmd_run, "compare": cmd_compare, "list": cmd_list}[a.cmd](a)


if __name__ == "__main__":
    main()
