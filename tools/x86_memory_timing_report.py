#!/usr/bin/env python3
"""Summarize bounded live CI profiles; never call these counts calibrated cycles."""
import argparse
import collections
import json
from pathlib import Path


def read_profile(path, start=0, end=2**64-1):
    configuration = None
    coverage = None
    totals = {}
    selected = collections.defaultdict(collections.Counter)
    observed = collections.defaultdict(collections.Counter)
    frames = collections.defaultdict(list)
    frame_ports = collections.defaultdict(collections.Counter)
    site_ports = collections.defaultdict(collections.Counter)
    pressure_frames = collections.Counter()
    pressure_flushes = collections.Counter()
    reference_flushes = collections.Counter()
    with Path(path).open() as stream:
        for line in stream:
            row = json.loads(line)
            kind = row["type"]
            if kind == "configuration":
                if configuration is not None:
                    raise ValueError("duplicate configuration")
                configuration = row
            elif kind == "frame":
                model = row["model"]
                if frames[model] and row["frame"] <= frames[model][-1]:
                    raise ValueError("non-monotonic frames")
                if any(not isinstance(v, int) or v < 0 for v in row["counts"].values()):
                    raise ValueError("invalid counter")
                frames[model].append(row["frame"])
                observed[model].update(row["counts"])
                if model == "p2":
                    reference_flushes[row["frame"]] = row["counts"].get("cr3_reloads", 0)
                    frame_ports[row["frame"]].update({k: row["counts"].get(k, 0)
                        for k in ("port_reads", "port_writes")})
                # Frame rows are interval END boundaries: [start,end) execution
                # corresponds to the rows start < frame <= end.
                if start < row["frame"] <= end:
                    selected[model].update(row["counts"])
            elif kind == "total":
                if row["model"] in totals:
                    raise ValueError("duplicate totals")
                totals[row["model"]] = row["counts"]
            elif kind == "coverage":
                if coverage is not None:
                    raise ValueError("duplicate coverage footer")
                coverage = row
            elif kind == "port_site":
                if (not 0 <= row["port"] <= 65535 or row["width"] not in (1, 2, 4)
                        or type(row["write"]) is not bool or type(row["count"]) is not int
                        or row["count"] <= 0 or not 0 <= row["linear_pc"] <= 2**32-1
                        or not 0 <= row["cr3"] <= 2**32-1):
                    raise ValueError("invalid port site")
                site_ports[row["frame"]]["port_writes" if row["write"] else "port_reads"] += row["count"]
            elif kind == "port_overflow":
                raise ValueError("port-site histogram overflow: incomplete attribution")
            elif kind == "pressure":
                if type(row["after_cr3"]) is not bool:
                    raise ValueError("invalid pressure reason")
                for group in ("tables", "projection", "reference"):
                    if any(type(v) is not int or v < 0 for v in row[group].values()):
                        raise ValueError("invalid pressure counter")
                if row["after_cr3"]:
                    pressure_flushes[row["frame"]] += 1
                else:
                    pressure_frames[row["frame"]] += 1
            else:
                raise ValueError(f"unknown record {kind}")
    if not configuration or not coverage or not coverage["interval_complete"]:
        raise ValueError("missing or incomplete profile footer")
    expected = {"p2", "p3-katmai", "p3-coppermine"}
    if set(totals) != expected or set(frames) != expected:
        raise ValueError("missing model or no observed frames")
    for model in expected:
        if observed[model] != collections.Counter(totals[model]):
            raise ValueError(f"frame totals disagree for {model}")
        if frames[model] != frames["p2"]:
            raise ValueError("model frame intervals disagree")
    if not selected:
        raise ValueError("selection contains no frames")
    if coverage["unsupported_descriptions"]:
        raise ValueError(f"unsupported access descriptions: {coverage['unsupported_descriptions']}")
    if configuration.get("version", 1) >= 2:
        if coverage.get("port_site_overflow", 0):
            raise ValueError("port-site histogram overflow")
        if set(site_ports) - set(frame_ports):
            raise ValueError("port sites outside captured frames")
        for frame, counts in frame_ports.items():
            if counts != site_ports[frame]:
                raise ValueError(f"port-site totals disagree at frame {frame}")
        if "capture_intervals" in configuration:
            ranges = configuration["capture_intervals"]
            expected_frames = []
            previous_end = -1
            for begin, finish in ranges:
                if begin < previous_end or finish <= begin:
                    raise ValueError("invalid declared capture intervals")
                # Validate bounded observed rows without expanding a corrupt
                # UINT64_MAX interval into an enormous Python list.
                if finish - begin > len(frames["p2"]):
                    raise ValueError("missing declared capture frames")
                expected_frames.extend(range(begin + 1, finish + 1))
                previous_end = finish
            if frames["p2"] != expected_frames:
                raise ValueError("captured frames disagree with declared intervals")
        if configuration.get("pressure_snapshots"):
            if pressure_frames != collections.Counter(frames["p2"]):
                raise ValueError("missing or duplicate frame pressure snapshot")
            if pressure_flushes != reference_flushes:
                raise ValueError("pressure CR3 snapshots disagree with reference")
    return configuration, coverage, selected


def read_port_sites(path, start=0, end=2**64-1):
    """Call read_profile first to validate coverage and aggregate agreement."""
    ports, sites = collections.Counter(), collections.Counter()
    with Path(path).open() as stream:
        for line in stream:
            row = json.loads(line)
            if row["type"] == "port_site" and start < row["frame"] <= end:
                key = (row["port"], row["width"], row["write"])
                ports[key] += row["count"]
                sites[key + (row["linear_pc"], row["cr3"])] += row["count"]
    return ports, sites


def ratio(n, d):
    return f"{100*n/d:.3f}%" if d else "n/a"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile", type=Path)
    parser.add_argument("--from-frame", type=int, default=0)
    parser.add_argument("--to-frame", type=int, default=2**64-1)
    args = parser.parse_args()
    config, coverage, models = read_profile(args.profile, args.from_frame, args.to_frame)
    print("Observed CI accesses; uncalibrated P6 shadow cache/TLB models.")
    print("True-LRU/inclusive-L2 assumptions; no speculation, DMA snoops, MTRR/PAT or overlap model.")
    print("Non-RAM includes ROM. Faulting demands excluded; no guest timing feedback.\n")
    print("| Event | P2 | P3 Katmai | P3 Coppermine |")
    print("|---|---:|---:|---:|")
    keys = [("fetches", "Instruction fetch spans"), ("loads", "Data reads"),
            ("stores", "Data writes"), ("itlb_misses", "ITLB misses"),
            ("dtlb_misses", "DTLB misses"), ("page_walks", "Page walks"),
            ("directory_cache_hits", "PDE-cache hits"), ("l1i_misses", "L1I line misses"),
            ("l1d_misses", "L1D line misses (includes walker/A-D)"),
            ("l2_misses", "L2 line misses"), ("walker_l2_misses", "Walker L2 misses"),
            ("memory_line_reads", "RAM line reads"),
            ("memory_line_writebacks", "RAM line writebacks"),
            ("observed_a_sets", "Actual observed A-bit sets"),
            ("observed_d_sets", "Actual observed D-bit sets"),
            ("uncacheable_accesses", "Uncacheable transactions"),
            ("uncacheable_bytes", "Uncacheable bytes"),
            ("mmio_reads", "Non-RAM reads"), ("mmio_writes", "Non-RAM writes"),
            ("port_reads", "Port reads"), ("port_writes", "Port writes")]
    ordered = [models[m] for m in ("p2", "p3-katmai", "p3-coppermine")]
    for key, label in keys:
        print("| " + label + " | " + " | ".join(f"{m[key]:,}" for m in ordered) + " |")
    for lookup in ("itlb", "dtlb"):
        print("| " + lookup.upper() + " miss rate | " + " | ".join(
            ratio(m[lookup+"_misses"], m[lookup+"_lookups"]) for m in ordered) + " |")
    print(f"\nCapture interval [{config['from_frame']}, {config['to_frame']}); "
          f"{coverage['frames']} frames, {coverage['faulted_scopes']} abandoned access scopes.")
    if "capture_intervals" in config:
        print(f"Sampled ranges: {config['capture_intervals']} (gaps are not observed).")
    print(f"Requested selection [{args.from_frame}, {args.to_frame}); frame rows are end boundaries.")
    print("P2/Katmai share modeled geometry, not a claimed equality of hardware latency.")
    ports, sites = read_port_sites(args.profile, args.from_frame, args.to_frame)
    if ports:
        print("\n| Port | Width | Direction | Transactions |")
        print("|---|---:|---|---:|")
        for (port, width, write), count in ports.most_common(20):
            print(f"| 0x{port:04X} | {width} | {'write' if write else 'read'} | {count:,} |")
        print("\nTop port instruction sites (linear PC / CR3):")
        for (port, width, write, pc, cr3), count in sites.most_common(15):
            print(f"  {'OUT' if write else 'IN '} {port:04X}/{width} at {pc:08X} / "
                  f"{cr3:08X}: {count:,}")


if __name__ == "__main__":
    main()
