"""Run the canonical Deus Ex recording in an isolated Windows WHP profile."""
import argparse
import configparser
import csv
import os
from pathlib import Path
import subprocess
import time

def validate_deus_ex_frames(frame_csv, recording_name):
    """Reject completed input playback that stopped rendering before gameplay."""
    if not frame_csv.is_file():
        return "full Deus Ex run produced no frame evidence"
    with frame_csv.open(newline="", encoding="utf-8") as frames:
        rows = list(csv.DictReader(frames))
    if not any(int(row["glide_swaps"]) > 0 for row in rows):
        return "full Deus Ex run produced no Glide frames"
    if recording_name == "deus-ex-gameplay":
        # Intro rendering can precede a guest crash during level loading.
        # The canonical gameplay interval is [7300,10950).
        gameplay = [row for row in rows if 7300 <= int(row["frame"]) < 10950]
        if ([int(row["frame"]) for row in gameplay] != list(range(7300, 10950)) or
                int(gameplay[-1]["glide_swaps"]) <= int(gameplay[0]["glide_swaps"])):
            return "canonical gameplay produced no new Glide frames or is incomplete"
    return None

def main():
    root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--recording", type=Path, default=Path("C:/dev/deus-ex-intro.zip"))
    parser.add_argument("--kit", type=Path, default=Path("C:/dev/emusyne-notes/pc-host-kit"))
    parser.add_argument("--exe", type=Path, default=root / "cmake-build-windows-clang-mingw-release/emusyne-gui/emusyne-gui.exe")
    parser.add_argument("--run-dir", type=Path, default=root / "cmake-build-whp-benchmark")
    parser.add_argument("--tier", choices=("ci", "native"), default="ci")
    parser.add_argument("--native-backend", choices=("mir", "hybrid"), default="mir")
    parser.add_argument("--native-pipeline", choices=("async", "sync"), default="async")
    parser.add_argument("--native-threshold", type=int, help="Override the native compile threshold.")
    parser.add_argument("--cpu", choices=("pentium_2", "pentium_3"), default="pentium_3", help="Guest CPU (default: Pentium III).")
    parser.add_argument("--cpu-mhz", type=int, default=200, help="Guest CPU clock (default: 200 MHz).")
    parser.add_argument("--ram-mb", type=int, default=64, help="Guest RAM (default: 64 MB).")
    parser.add_argument("--x87-mode", type=int, choices=(3,), default=3,
                        help="x87 mode for the complete recording: 3, Direct hardware (the only one on Windows).")
    parser.add_argument("--frames", type=int, help="Diagnostic prefix only; omit for the full benchmark.")
    parser.add_argument("--preflight", action="store_true", help="Stop immediately after the first resident frame.")
    parser.add_argument("--timeout", type=int, default=1800)
    parser.add_argument("--gui-arg", action="append", default=[],
                        help="Extra emusyne-gui argument (repeatable), e.g. --gui-arg=--pc-disk-model --gui-arg=instant.")
    args = parser.parse_args()
    if args.frames is not None and args.frames < 1:
        parser.error("--frames must be positive")
    if args.timeout < 1:
        parser.error("--timeout must be positive")
    exe, recording, kit, run = [p.resolve() for p in (args.exe, args.recording, args.kit, args.run_dir)]
    cd = kit / "aux-media/turok-demo.iso"
    bios = kit / "firmware/pc"
    for path in (exe, recording, cd, bios / "BIOS-bochs-latest", bios / "VGABIOS-lgpl-latest.bin"):
        if not path.is_file():
            parser.error(f"Required file is missing: {path}")
    run.mkdir(parents=True, exist_ok=True)
    scratch = run / "scratch"
    scratch.mkdir(exist_ok=True)
    ini = run / "emusyne-emu.ini"
    config = configparser.ConfigParser(interpolation=None)
    config.read(ini, encoding="utf-8")
    for section in ("bios.pc", "development_modes", "systems", "system.pc.lle", "core_opts.pc.lle"):
        if not config.has_section(section):
            config.add_section(section)
    config["bios.pc"]["dir"] = bios.as_posix()
    config["development_modes"]["pc.lle"] = "1"
    config["systems"]["pc"] = "1"
    # A reused run directory can retain an 8x play window (over 5,000 pixels
    # wide). Keep automated replays at native size across guest mode changes.
    config["system.pc.lle"]["play_window_zoom"] = "1.000"
    config["core_opts.pc.lle"]["lock_1to1"] = "1"
    with ini.open("w", encoding="utf-8") as output:
        config.write(output)
    env = os.environ.copy()
    env["PATH"] = ";".join([
        "C:/llvm-mingw/bin", "C:/llvm-mingw/x86_64-w64-mingw32/bin",
        "C:/dev/deps/SDL3-3.4.12/x86_64-w64-mingw32/bin", env["PATH"]])
    env["TEMP"] = env["TMP"] = str(scratch)
    env["PC_HOST_MMU"] = "1"
    env.setdefault("PC_BENCH_PROGRESS_EVERY", "1000")
    env["PC_BENCH_CPU"] = args.cpu
    env["PC_BENCH_CPU_MHZ"] = str(args.cpu_mhz)
    env["PC_BENCH_RAM_MB"] = str(args.ram_mb)
    # Execution tier, pipeline, threshold and x87 mode are explicit GUI controls;
    # the emulator no longer reads them from the environment.
    controls = ["--pc-x87-mode", "direct_hardware"]
    controls += ["--pc-execution", "ci" if args.tier != "native" else
                 "jit-async" if args.native_pipeline == "async" else "jit-sync"]
    env["PC_CI_PARA"] = "1" if args.native_backend == "hybrid" else "0"
    if args.native_threshold is not None:
        if args.native_threshold < 0:
            parser.error("--native-threshold must be nonnegative")
        controls += ["--pc-jit-threshold", str(args.native_threshold)]
    for key in ("PC_BENCH_MAX_FRAMES", "EL1_PREFLIGHT_ONLY"):
        env.pop(key, None)
    if args.frames:
        env["PC_BENCH_MAX_FRAMES"] = str(args.frames)
    if args.preflight:
        env["EL1_PREFLIGHT_ONLY"] = "1"
    stamp = time.strftime("%Y%m%d-%H%M%S")
    stdout = run / f"{stamp}.stdout.log"
    stderr = run / f"{stamp}.stderr.log"
    frame_csv = Path(env.get("PC_BENCH_FRAME_CSV", str(run / f"{stamp}.frames.csv"))).resolve()
    env["PC_BENCH_FRAME_CSV"] = str(frame_csv)
    command = [str(exe), "--whp", *controls, *args.gui_arg, "--benchmark", str(recording), "--resource", f"cdrom={cd.as_posix()}"]
    print(f"stdout={stdout}\nstderr={stderr}", flush=True)
    with stdout.open("w", encoding="utf-8") as out, stderr.open("w", encoding="utf-8") as err:
        process = subprocess.Popen(command, cwd=run, env=env, stdout=out, stderr=err,
                                   creationflags=subprocess.CREATE_NO_WINDOW)
        print(f"pid={process.pid}", flush=True)
        try:
            code = process.wait(timeout=args.timeout)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
            print(f"Timed out after {args.timeout}s; child terminated.", flush=True)
            return 124
    print(f"exit={code}", flush=True)
    # Running all scheduled input frames is not proof that the game booted.
    # Reject the observed blank-desktop failure instead of publishing its speed
    # as a successful Deus Ex run. Prefix probes can legitimately precede Glide.
    if code == 0 and not args.frames and not args.preflight and recording.stem.startswith("deus-ex"):
        error = validate_deus_ex_frames(frame_csv, recording.stem)
        if error:
            print(f"FAIL: {error}; discard its performance result.", flush=True)
            return 2
        # The recording's stored option is not the effective CPU policy. Check
        # the emitted report so performance claims use the requested semantics.
        report_lines = [line for line in stdout.read_text(encoding="utf-8", errors="replace").splitlines()
                        if line.startswith("[benchmark] wrote ")]
        report = Path(report_lines[-1].removeprefix("[benchmark] wrote ")) if report_lines else None
        expected = f"  effective x87 mode = {args.x87_mode}"
        if report is None or not report.is_file() or expected not in report.read_text(encoding="utf-8").splitlines():
            print(f"FAIL: report did not confirm x87 mode {args.x87_mode}; discard its performance result.", flush=True)
            return 2
        if args.x87_mode == 3 and args.tier == "native":
            if "  hardware x87 bank = on" not in report.read_text(encoding="utf-8").splitlines():
                print("FAIL: Direct hardware did not activate the hardware x87 bank.", flush=True)
                return 2
    return code

if __name__ == "__main__":
    raise SystemExit(main())
