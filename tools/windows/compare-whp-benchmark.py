"""Compare deterministic WHP replay evidence, independently of host timing."""
import argparse
import csv
import hashlib
import json
from pathlib import Path


def read_frames(path):
    with path.open(newline="", encoding="utf-8") as source:
        rows = list(csv.DictReader(source))
    if not rows:
        raise ValueError(f"No frames in {path}")
    for index, row in enumerate(rows):
        if int(row["frame"]) != index:
            raise ValueError(f"Nonsequential frame {index} in {path}")
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reference-csv", type=Path, required=True)
    parser.add_argument("--actual-csv", type=Path, required=True)
    parser.add_argument("--reference-report", type=Path)
    parser.add_argument("--actual-report", type=Path)
    parser.add_argument("--prefix", action="store_true",
                        help="Allow a shorter diagnostic run; final images are not compared.")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if bool(args.reference_report) != bool(args.actual_report):
        parser.error("Both report paths are required to compare final images")
    if args.prefix and args.actual_report:
        parser.error("Prefix runs cannot compare final images from a full reference")
    try:
        reference, actual = map(read_frames, (args.reference_csv, args.actual_csv))
        length_equal = len(actual) == len(reference)
        valid_length = 0 < len(actual) <= len(reference) if args.prefix else length_equal
        differences = {}
        for key in ("master_cycles", "glide_swaps", "glide_triangles", "submits"):
            mismatches = [(index, expected[key], observed[key])
                          for index, (expected, observed) in enumerate(zip(reference, actual))
                          if int(expected[key]) != int(observed[key])]
            if mismatches:
                index, expected, observed = mismatches[0]
                differences[key] = {"frame": index, "reference": expected,
                                    "actual": observed, "different_frames": len(mismatches)}
        images = {}
        if args.actual_report:
            for suffix in (".png", "-glide.png"):
                paths = [p.with_name(p.stem + suffix)
                         for p in (args.reference_report, args.actual_report)]
                digests = [hashlib.sha256(path.read_bytes()).hexdigest() for path in paths]
                images[suffix] = {"reference": digests[0], "actual": digests[1],
                                  "equal": digests[0] == digests[1]}
        counters_equal = valid_length and not differences
        passed = counters_equal and all(item["equal"] for item in images.values())
        result = {"status": "PASS" if passed else "FAIL", "prefix": args.prefix,
                  "frames": len(actual), "reference_frames": len(reference),
                  "valid_frame_count": valid_length,
                  "first_differences": differences,
                  "all_frame_counters_equal": counters_equal,
                  "images_compared": bool(images), "images": images,
                  "reference_csv": str(args.reference_csv.resolve()),
                  "actual_csv": str(args.actual_csv.resolve())}
        if args.actual_report:
            result["report"] = str(args.actual_report.resolve())
            result["gameplay_line"] = next((line for line in
                args.actual_report.read_text(encoding="utf-8").splitlines()
                if line.startswith("steady_gameplay")), None)
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
        print(json.dumps(result, indent=2))
        return 0 if passed else 1
    except (OSError, ValueError, KeyError) as error:
        parser.exit(2, f"Invalid replay evidence: {error}\n")


if __name__ == "__main__":
    raise SystemExit(main())
