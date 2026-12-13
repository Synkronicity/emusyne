#!/usr/bin/env python3
"""Analyze frame-aligned x86 CPU/JIT Time Profiler samples.

The emulator writes the manifest selected by --pc-native-map.  This tool accepts either
an Instruments .trace bundle (exported with xctrace on demand), an already-exported XML file, or a
small text file containing ``[weight] address`` pairs for debugger/manual investigations.

The manifest is optional for CI-only runs.  Without it the tool reports ordinary host symbols and
can write folded stacks, while retaining the same exact emulated-frame alignment used by JIT runs.
"""

from __future__ import annotations

from collections.abc import Callable, Iterator
import argparse
import bisect
import collections
import dataclasses
import datetime
import io
import pathlib
import re
import sys
import struct
import subprocess
import sys
import zlib
import tempfile
from typing import BinaryIO
import xml.etree.ElementTree as ET


@dataclasses.dataclass
class Marker:
    offset: int
    kind: int
    index: int
    name: str


@dataclasses.dataclass
class Cell:
    guest_eip: int
    opcode: int
    opcode2: int
    modrm: int
    length: int


@dataclasses.dataclass
class Record:
    sequence: int
    generation: int
    context: int
    record_type: str
    start: int
    end: int
    guest_eip: int
    physical: int
    icount: int
    byte_span: int
    mode: int
    fp_variant: int
    memory_tier: int
    code_hash: int
    required_mask: int
    markers: list[Marker] = dataclasses.field(default_factory=list)
    cells: dict[int, Cell] = dataclasses.field(default_factory=dict)
    born_unix_ns: int = 0
    retired_unix_ns: int = 0
    guest_code: bytes = b""
    cfg_blocks: int | None = None  # None: old map without topology; 0: linear


@dataclasses.dataclass(frozen=True)
class BinaryImage:
    path: str
    load_address: int
    arch: str = ""


@dataclasses.dataclass
class TraceMetadata:
    binaries: set[BinaryImage] = dataclasses.field(default_factory=set)


@dataclasses.dataclass
class Sample:
    time_ns: int
    weight_ns: int
    addresses: tuple[int, ...]
    symbols: tuple[str, ...] = dataclasses.field(default_factory=tuple)
    thread: str = ""
    images: tuple[BinaryImage | None, ...] = dataclasses.field(default_factory=tuple)
    wall_time_ns: int | None = None


CANONICAL_FRAME_SEGMENTS = (
    ("firmware", 0, 1200),
    ("windows_boot", 1200, 4000),
    ("deus_load", 4000, 6149),
    ("late_load_transition", 6149, 7300),
    ("steady_gameplay", 7300, 10950),
)


# xctrace can copy literal control bytes from symbol metadata into an otherwise valid XML 1.0
# export. They are never valid UTF-8 continuation bytes, so deleting precisely the bytes XML 1.0
# forbids is safe and keeps the parser streaming instead of materializing a sanitized export.
_XML10_FORBIDDEN_BYTES = bytes((*range(0x00, 0x09), 0x0B, 0x0C, *range(0x0E, 0x20)))
_RAW_PC_SYMBOL = re.compile(r"0x[0-9a-fA-F]+")


class Xml10ControlFilter:
    def __init__(self, source: BinaryIO):
        self.source = source
        self.removed = 0

    def read(self, size: int = -1) -> bytes:
        data = self.source.read(size)
        filtered = data.translate(None, _XML10_FORBIDDEN_BYTES)
        self.removed += len(data) - len(filtered)
        return filtered


_SAME_OFFSET_MARKER_PRIORITY = {
    # With runtime statistics disabled the L2 miss counter emits no code, so the end-of-L2
    # marker and the following host-dispatch begin marker can have the same final offset. The
    # latter owns the following instructions; keep the former as the preceding zero-width span.
    "driver-l2-miss": -1,
    "driver-host-dispatch": 1,
}


def marker_sort_key(marker: Marker) -> tuple[int, int, int, int]:
    return (marker.offset, _SAME_OFFSET_MARKER_PRIORITY.get(marker.name, 0),
            marker.kind, marker.index)


def _crc32c_table() -> tuple[int, ...]:
    result = []
    for value in range(256):
        for _ in range(8):
            value = (value >> 1) ^ (0x82F63B78 if value & 1 else 0)
        result.append(value)
    return tuple(result)


_CRC32C_TABLE = _crc32c_table()


def matches_code_hash(code: bytes, expected: int) -> bool:
    # Current paired raw CRC states; historic profile captures used FNV-64.
    # Supporting both here preserves old offline reports without changing their files.
    crc = 0xFFFFFFFF
    for byte in code:
        crc = (crc >> 8) ^ _CRC32C_TABLE[(crc ^ byte) & 255]
    paired = (crc << 32) | (zlib.crc32(code) ^ 0xFFFFFFFF)
    if paired == expected:
        return True
    legacy = 14695981039346656037
    for byte in code:
        legacy = ((legacy ^ byte) * 1099511628211) & ((1 << 64) - 1)
    return legacy == expected


def load_manifest(path: pathlib.Path) -> list[Record]:
    records: dict[int, Record] = {}
    code_hash_algorithm = "fnv64"
    # A block that compiles a callee in hashes and snapshots the callee's bytes too, past its own cells.
    longer_snapshots = 0
    mismatched_snapshots: list[int] = []
    with path.open(encoding="utf-8") as source:
        for line_number, raw in enumerate(source, 1):
            if raw.startswith("# code-hash="):
                code_hash_algorithm = raw.strip().split("=", 1)[1]
                if code_hash_algorithm not in ("fnv64", "xxh3-64"):
                    raise SystemExit(f"{path}:{line_number}: unsupported code hash {code_hash_algorithm!r}")
            if not raw.strip() or raw.startswith("#"):
                continue
            fields = raw.rstrip("\n").split("\t")
            try:
                if fields[0] == "R":
                    if len(fields) != 16:
                        raise ValueError(f"expected 16 fields, got {len(fields)}")
                    seq = int(fields[1])
                    records[seq] = Record(
                        sequence=seq,
                        generation=int(fields[2]),
                        context=int(fields[3]),
                        record_type=fields[4],
                        start=int(fields[5], 16),
                        end=int(fields[6], 16),
                        guest_eip=int(fields[7], 16),
                        physical=int(fields[8], 16),
                        icount=int(fields[9]),
                        byte_span=int(fields[10]),
                        mode=int(fields[11], 16),
                        fp_variant=int(fields[12]),
                        memory_tier=int(fields[13]),
                        code_hash=int(fields[14], 16),
                        required_mask=int(fields[15], 16),
                    )
                elif fields[0] == "T":
                    if len(fields) != 4:
                        raise ValueError("expected four lifetime fields")
                    record = records[int(fields[1])]
                    record.born_unix_ns, record.retired_unix_ns = map(int, fields[2:])
                    if record.born_unix_ns < 0 or (record.retired_unix_ns and
                            record.retired_unix_ns < record.born_unix_ns):
                        raise ValueError("invalid code lifetime")
                elif fields[0] == "Q":
                    if len(fields) != 3:
                        raise ValueError("expected three CFG topology fields")
                    record = records[int(fields[1])]
                    count = int(fields[2])
                    if record.record_type != "block" or record.cfg_blocks is not None or not 0 <= count <= record.icount:
                        raise ValueError("invalid CFG topology")
                    record.cfg_blocks = count
                elif fields[0] == "M":
                    seq = int(fields[1])
                    records[seq].markers.append(
                        Marker(int(fields[2]), int(fields[3]), int(fields[4]), fields[5])
                    )
                elif fields[0] == "C":
                    seq, index = int(fields[1]), int(fields[2])
                    records[seq].cells[index] = Cell(
                        int(fields[3], 16), int(fields[4], 16), int(fields[5], 16),
                        int(fields[6], 16), int(fields[7]),
                    )
                elif fields[0] == "G":
                    record = records[int(fields[1])]
                    code = bytes.fromhex(fields[2])
                    # CFG hashes concatenate instruction source bytes in guest-PC
                    # order. byte_span is their bounding extent, including holes.
                    expected = record.byte_span
                    if record.cells:
                        cells = sorted(record.cells.values(), key=lambda c: c.guest_eip)
                        expected = sum(cell.length for cell in cells)
                        if (len(cells) != record.icount or cells[0].guest_eip != record.guest_eip or
                                cells[-1].guest_eip + cells[-1].length - record.guest_eip != record.byte_span or
                                any(cell.length <= 0 for cell in cells) or
                                any(a.guest_eip + a.length > b.guest_eip for a, b in zip(cells, cells[1:]))):
                            raise ValueError("invalid guest snapshot source layout")
                    if code_hash_algorithm == "xxh3-64":
                        # Historic Windows P6 captures used XXH3-64.
                        try:
                            import xxhash
                        except ImportError as error:
                            raise ValueError("XXH3 snapshots require Python package xxhash (pip install xxhash)") from error
                        hash_ok = xxhash.xxh3_64_intdigest(code) == record.code_hash
                    else:
                        hash_ok = matches_code_hash(code, record.code_hash)
                    if not hash_ok or len(code) < expected:
                        mismatched_snapshots.append(record.sequence)
                        continue
                    if len(code) > expected:
                        longer_snapshots += 1
                    record.guest_code = code
                else:
                    raise ValueError(f"unknown record {fields[0]!r}")
            except (KeyError, ValueError, IndexError) as error:
                raise SystemExit(f"{path}:{line_number}: {error}") from error
    if longer_snapshots:
        print(f"{path}: {longer_snapshots} guest snapshots run past their cells (a compiled-in callee's bytes); "
              "kept", file=sys.stderr)
    if mismatched_snapshots:
        shown = ", ".join(str(sequence) for sequence in mismatched_snapshots[:20])
        more = f" and {len(mismatched_snapshots) - 20} more" if len(mismatched_snapshots) > 20 else ""
        print(f"{path}: {len(mismatched_snapshots)} guest snapshots do not match their record's length or hash; "
              f"left out: {shown}{more}", file=sys.stderr)
    result = list(records.values())
    for record in result:
        record.markers.sort(key=marker_sort_key)
    return result


def load_code_record(path: pathlib.Path, wanted_sequence: int) -> tuple[int, bytes]:
    with path.open("rb") as source:
        magic = source.read(16)
        if magic != b"X86JITCODE1\0\0\0\0\0":
            raise SystemExit(f"{path}: invalid JIT code sidecar")
        count_data = source.read(8)
        if len(count_data) != 8:
            raise SystemExit(f"{path}: truncated JIT code sidecar")
        count, = struct.unpack("<Q", count_data)
        for _ in range(count):
            header = source.read(24)
            if len(header) != 24:
                raise SystemExit(f"{path}: truncated JIT code record")
            sequence, base, length = struct.unpack("<QQQ", header)
            if sequence == wanted_sequence:
                code = source.read(length)
                if len(code) != length:
                    raise SystemExit(f"{path}: truncated code for record {sequence}")
                return base, code
            source.seek(length, 1)
    raise SystemExit(f"{path}: no code for record {wanted_sequence}")


def disassemble_record(record: Record, code_path: pathlib.Path, offset: int | None,
                       radius: int) -> int:
    base, code = load_code_record(code_path, record.sequence)
    if base != record.start or len(code) != record.end - record.start:
        raise SystemExit("manifest/code-sidecar range mismatch")
    if offset is None:
        first, last = 0, len(code)
    else:
        if not 0 <= offset < len(code):
            raise SystemExit(f"offset 0x{offset:x} is outside record length 0x{len(code):x}")
        first = max(0, (offset - radius) & ~3)
        last = min(len(code), (offset + radius + 3) & ~3)
    sliced = code[first:last]
    with tempfile.TemporaryDirectory(prefix="x86-jit-disasm-") as directory:
        source_path = pathlib.Path(directory) / "jit.s"
        object_path = pathlib.Path(directory) / "jit.o"
        with source_path.open("w", encoding="ascii") as output:
            output.write(".section __TEXT,__text,regular,pure_instructions\n.globl _jit\n_jit:\n")
            for start in range(0, len(sliced), 32):
                output.write(".byte " + ",".join(f"0x{byte:02x}" for byte in sliced[start:start + 32]) + "\n")
        subprocess.check_call(["xcrun", "clang", "-c", "-arch", "arm64", "-o",
                               str(object_path), str(source_path)])
        command = ["xcrun", "llvm-objdump", "-d", "--no-show-raw-insn",
                   f"--adjust-vma={base + first}", str(object_path)]
        subprocess.check_call(command)
    print("\nmarkers in selected range:")
    for marker in record.markers:
        if first <= marker.offset < last:
            print(f"  0x{record.start + marker.offset:x}  +0x{marker.offset:x} "
                  f"{marker.name} index={marker.index}")
    return 0


def export_trace(path: pathlib.Path) -> bytes:
    xpath = '/trace-toc/run[@number="1"]/data/table[@schema="time-profile"]'
    command = ["xcrun", "xctrace", "export", "--input", str(path), "--xpath", xpath]
    try:
        return subprocess.check_output(command)
    except (OSError, subprocess.CalledProcessError) as error:
        raise SystemExit(f"xctrace export failed: {error}") from error


def export_toc(path: pathlib.Path) -> bytes:
    command = ["xcrun", "xctrace", "export", "--input", str(path), "--toc"]
    try:
        return subprocess.check_output(command)
    except (OSError, subprocess.CalledProcessError) as error:
        raise SystemExit(f"xctrace TOC export failed: {error}") from error


def load_trace_samples(path: pathlib.Path, thread_filter: str,
                       consumer: Callable[[Sample], None] | None = None,
                       metadata: TraceMetadata | None = None) -> list[Sample]:
    """Stream one xctrace export into compact samples instead of buffering its XML tree."""
    origin_ns = trace_start_unix_ns(export_toc(path))
    retained: list[Sample] = []
    def consume_timed(sample: Sample) -> None:
        sample.wall_time_ns = origin_ns + sample.time_ns
        if consumer is None:
            retained.append(sample)
        else:
            consumer(sample)
    xpath = '/trace-toc/run[@number="1"]/data/table[@schema="time-profile"]'
    command = ["xcrun", "xctrace", "export", "--input", str(path), "--xpath", xpath]
    try:
        process = subprocess.Popen(command, stdout=subprocess.PIPE)
    except OSError as error:
        raise SystemExit(f"xctrace export failed: {error}") from error
    assert process.stdout is not None
    try:
        load_xml_sample_stream(process.stdout, thread_filter, consume_timed, metadata)
    except BaseException:
        process.stdout.close()
        process.kill()
        process.wait()
        raise
    process.stdout.close()
    status = process.wait()
    if status:
        raise SystemExit(f"xctrace export failed with exit status {status}")
    return retained


def trace_start_unix_ns(data: bytes) -> int:
    root = ET.fromstring(data.translate(None, _XML10_FORBIDDEN_BYTES))
    start = root.find(".//start-date")
    if start is None or not start.text:
        raise SystemExit("xctrace TOC has no start-date")
    return int(datetime.datetime.fromisoformat(start.text).timestamp() * 1e9)


def timeline_window(path: pathlib.Path, frame_start: int, frame_end: int,
                    trace_start_ns: int) -> tuple[int, int]:
    boundaries: dict[int, int] = {}
    run_start = 0
    with path.open(encoding="utf-8") as source:
        header = next(source, "").strip()
        if header != "frame_completed,wall_unix_ns,run_elapsed_ns":
            raise SystemExit(f"{path}: unsupported frame timeline header")
        for line_number, raw in enumerate(source, 2):
            try:
                frame_text, wall_text, elapsed_text = raw.strip().split(",")
                frame, wall, elapsed = int(frame_text), int(wall_text), int(elapsed_text)
            except ValueError as error:
                raise SystemExit(f"{path}:{line_number}: {error}") from error
            boundaries[frame] = wall
            if not run_start:
                run_start = wall - elapsed
    def boundary(frame: int) -> int:
        if frame == 0:
            return run_start
        if frame not in boundaries:
            raise SystemExit(f"{path}: frame boundary {frame} is absent")
        return boundaries[frame]
    return boundary(frame_start) - trace_start_ns, boundary(frame_end) - trace_start_ns


def resolve_ref(element: ET.Element | None, ids: dict[str, ET.Element]) -> ET.Element | None:
    seen: set[str] = set()
    while element is not None and "ref" in element.attrib:
        ref = element.attrib["ref"]
        if ref in seen:
            return None
        seen.add(ref)
        element = ids.get(ref)
    return element


def load_xml_sample_stream(source: BinaryIO, thread_filter: str,
                           consumer: Callable[[Sample], None] | None = None,
                           metadata: TraceMetadata | None = None) -> list[Sample]:
    """Load xctrace rows while retaining only compact values needed by later ``ref`` nodes.

    Instruments emits definitions before their references.  Keeping decoded scalar, frame, and
    backtrace values preserves that dictionary encoding without retaining the multi-gigabyte XML
    byte string and ElementTree at the same time.
    """
    filtered_source = Xml10ControlFilter(source)
    scalar_ids: dict[int, int] = {}
    thread_ids: dict[int, str] = {}
    binary_ids: dict[int, BinaryImage] = {}
    frame_ids: dict[int, tuple[int, str, BinaryImage | None]] = {}
    backtrace_ids: dict[
        int, tuple[tuple[int, ...], tuple[str, ...], tuple[BinaryImage | None, ...]]
    ] = {}
    samples: list[Sample] = []
    filter_lower = thread_filter.lower()

    def key(element: ET.Element, attribute: str) -> int | None:
        value = element.attrib.get(attribute)
        if value is None:
            return None
        try:
            return int(value)
        except ValueError:
            return None

    def scalar(element: ET.Element | None, default: int | None = None) -> int | None:
        if element is None:
            return default
        reference = key(element, "ref")
        if reference is not None:
            return scalar_ids.get(reference, default)
        try:
            value = int(element.text or "")
        except ValueError:
            return default
        identifier = key(element, "id")
        if identifier is not None:
            scalar_ids[identifier] = value
        return value

    def thread_name(element: ET.Element | None) -> str:
        if element is None:
            return ""
        reference = key(element, "ref")
        if reference is not None:
            return thread_ids.get(reference, "")
        value = element.attrib.get("fmt", "")
        identifier = key(element, "id")
        if identifier is not None:
            thread_ids[identifier] = value
        return value

    def binary_value(element: ET.Element | None) -> BinaryImage | None:
        if element is None:
            return None
        reference = key(element, "ref")
        if reference is not None:
            return binary_ids.get(reference)
        path = element.attrib.get("path", "")
        load_text = element.attrib.get("load-addr")
        if not path or load_text is None:
            return None
        try:
            value = BinaryImage(path, int(load_text, 0), element.attrib.get("arch", ""))
        except ValueError:
            return None
        identifier = key(element, "id")
        if identifier is not None:
            binary_ids[identifier] = value
        if metadata is not None:
            metadata.binaries.add(value)
        return value

    def frame_value(element: ET.Element) -> tuple[int, str, BinaryImage | None] | None:
        reference = key(element, "ref")
        if reference is not None:
            return frame_ids.get(reference)
        address_text = element.attrib.get("addr")
        if address_text is None:
            return None
        try:
            value = (int(address_text, 0), element.attrib.get("name", "<unknown>"),
                     binary_value(element.find("binary")))
        except ValueError:
            return None
        identifier = key(element, "id")
        if identifier is not None:
            frame_ids[identifier] = value
        return value

    def backtrace_value(
        element: ET.Element | None,
    ) -> tuple[tuple[int, ...], tuple[str, ...], tuple[BinaryImage | None, ...]] | None:
        if element is None:
            return None
        reference = key(element, "ref")
        if reference is not None:
            return backtrace_ids.get(reference)
        if element.tag == "tagged-backtrace":
            # New Instruments exports wrap the stack and may refer to either the wrapper
            # or its nested backtrace later. Both identities must retain the decoded stack.
            value = backtrace_value(element.find("backtrace"))
            identifier = key(element, "id")
            if identifier is not None and value is not None:
                backtrace_ids[identifier] = value
            return value
        addresses: list[int] = []
        symbols: list[str] = []
        images: list[BinaryImage | None] = []
        for frame_element in element.findall("frame"):
            frame = frame_value(frame_element)
            if frame is not None:
                addresses.append(frame[0])
                symbols.append(frame[1])
                images.append(frame[2])
        value = tuple(addresses), tuple(symbols), tuple(images)
        identifier = key(element, "id")
        if identifier is not None:
            backtrace_ids[identifier] = value
        return value

    element_stack: list[ET.Element] = []
    for event, element in ET.iterparse(filtered_source, events=("start", "end")):
        if event == "start":
            element_stack.append(element)
            continue
        if element.tag != "row":
            element_stack.pop()
            continue

        time = scalar(element.find("sample-time"))
        weight = scalar(element.find("weight"), 1_000_000)
        stack_element = element.find("backtrace")
        if stack_element is None:
            stack_element = element.find("tagged-backtrace")
        backtrace = backtrace_value(stack_element)
        name = thread_name(element.find("thread"))
        # Decode every row before filtering: a later selected row can refer to a frame or
        # backtrace first defined by a different thread.
        if filter_lower and filter_lower not in name.lower():
            pass
        elif time is not None and backtrace is not None:
            sample = Sample(time, weight if weight is not None else 1_000_000,
                            backtrace[0], backtrace[1], name, backtrace[2])
            if consumer is None:
                samples.append(sample)
            else:
                consumer(sample)

        # ``clear`` alone leaves one empty row object in its parent.  Removing it keeps the live
        # ElementTree bounded to the schema plus the row currently being decoded.
        if len(element_stack) >= 2:
            element_stack[-2].remove(element)
        element.clear()
        element_stack.pop()

    if filtered_source.removed:
        print(f"warning: removed {filtered_source.removed:,} XML 1.0 control byte(s) from "
              "xctrace export", file=sys.stderr)
    return samples


def load_xml_samples(data: bytes, thread_filter: str) -> list[Sample]:
    return load_xml_sample_stream(io.BytesIO(data), thread_filter)


def load_pc_samples(path: pathlib.Path) -> list[Sample]:
    samples: list[Sample] = []
    with path.open(encoding="utf-8") as source:
        for line_number, raw in enumerate(source, 1):
            text = raw.split("#", 1)[0].strip()
            if not text:
                continue
            fields = text.split()
            try:
                if len(fields) == 1:
                    weight, address = 1_000_000, int(fields[0], 0)
                else:
                    weight, address = int(fields[0], 0), int(fields[1], 0)
            except ValueError as error:
                raise SystemExit(f"{path}:{line_number}: {error}") from error
            samples.append(Sample(0, weight, (address,), (), "pc-list"))
    return samples


class RangeMap:
    def __init__(self, records: list[Record]):
        self.records = sorted(records, key=lambda record: (record.start, record.end, record.generation))
        self.starts = [record.start for record in self.records]
        overlaps = 0
        for previous, current in zip(self.records, self.records[1:]):
            overlaps += current.start < previous.end
        self.overlaps = overlaps
        self.prefix_end: list[int] = []
        maximum = 0
        for record in self.records:
            maximum = max(maximum, record.end)
            self.prefix_end.append(maximum)

    def lookup(self, address: int, wall_time_ns: int | None = None) -> Record | None:
        return self.resolve(address, wall_time_ns)[0]

    def resolve(self, address: int, wall_time_ns: int | None = None) -> tuple[Record | None, str]:
        index = bisect.bisect_right(self.starts, address)
        candidates: list[Record] = []
        address_found = False
        # No arbitrary lookback limit: a large enclosing range may precede many short ones.
        for position in range(index - 1, -1, -1):
            if self.prefix_end[position] <= address:
                break
            record = self.records[position]
            if record.start <= address < record.end:
                address_found = True
                if wall_time_ns is not None and record.born_unix_ns:
                    if wall_time_ns < record.born_unix_ns or (record.retired_unix_ns and
                            wall_time_ns >= record.retired_unix_ns):
                        continue
                candidates.append(record)
        # Missing timestamps and overlapping legacy ranges are ambiguous, not newest-wins.
        if len(candidates) == 1:
            return candidates[0], "mapped"
        return None, "ambiguous" if candidates else "outside-lifetime" if address_found else "no-range"


def marker_for(record: Record, address: int) -> Marker | None:
    if not record.markers:
        return None
    offsets = [marker.offset for marker in record.markers]
    index = bisect.bisect_right(offsets, address - record.start) - 1
    return record.markers[index] if index >= 0 else None


def marker_label(marker: Marker | None, record_type: str) -> str:
    if marker is None:
        return f"{record_type}-machine-prologue"
    if marker.name in {"driver-l2-way", "driver-l2-refill"}:
        return f"{marker.name}[{marker.index}]"
    return marker.name


def marker_spans(record: Record) -> Iterator[tuple[Marker | None, int, int]]:
    """Yield (marker, first, last) intervals, retaining equal-offset zero-width markers."""
    length = record.end - record.start
    if not record.markers:
        yield None, 0, length
        return
    if record.markers[0].offset > 0:
        yield None, 0, record.markers[0].offset
    for index, marker in enumerate(record.markers):
        last = record.markers[index + 1].offset if index + 1 < len(record.markers) else length
        yield marker, marker.offset, last


def record_footprint(record: Record, by_region: collections.Counter,
                     by_opcode: collections.Counter) -> None:
    """Attribute every emitted byte to the marker which owns its final-code interval."""
    for marker, first, last in marker_spans(record):
        region = marker_label(marker, record.record_type)
        by_region[region] += last - first
        if marker is not None and marker.kind == 3 and marker.index in record.cells:
            cell = record.cells[marker.index]
            by_opcode[(cell.opcode, cell.opcode2 if cell.opcode == 0x0F else 0)] += last - first


def percent(value: int, total: int) -> str:
    return f"{100.0 * value / total:6.2f}%" if total else "  0.00%"


def print_rank(title: str, counter: collections.Counter, total: int, limit: int, formatter,
               overall: int = 0) -> None:
    print(f"\n{title}")
    for key, weight in counter.most_common(limit):
        whole = f"  {percent(weight, overall)} total" if overall else ""
        print(f"  {weight / 1e6:10.3f} ms  {percent(weight, total)} mapped{whole}  "
              f"{formatter(key)}")


def print_size_rank(title: str, counter: collections.Counter, total: int, limit: int,
                    formatter) -> None:
    print(f"\n{title}")
    for key, size in counter.most_common(limit):
        print(f"  {size / (1024 * 1024):10.3f} MiB {percent(size, total)}  {formatter(key)}")


def select_time_window(samples: list[Sample], start_ns: int, end_ns: int) -> list[Sample]:
    return [sample for sample in samples
            if sample.time_ns == 0 or (sample.time_ns >= start_ns and
                                       (end_ns <= 0 or sample.time_ns < end_ns))]


def write_folded_stacks(path: pathlib.Path, samples: list[Sample]) -> None:
    """Write FlameGraph-compatible root-to-leaf stacks with nanoseconds as weights."""
    folded: collections.Counter = collections.Counter()
    for sample in samples:
        if not sample.symbols:
            continue
        # Instruments exports leaf first. Drop adjacent duplicates introduced by inlining/ref
        # expansion and protect the folded-stack separator from C++ symbol text.
        stack: list[str] = []
        for symbol in reversed(sample.symbols):
            clean = symbol.replace(";", ":").replace("\n", " ") or "<unknown>"
            if not stack or stack[-1] != clean:
                stack.append(clean)
        folded[";".join(stack)] += sample.weight_ns
    with path.open("w", encoding="utf-8") as output:
        for stack, weight in sorted(folded.items()):
            output.write(f"{stack} {weight}\n")
    print(f"folded stacks: {path} ({len(folded):,} unique stacks)")


def ci_leaf_family(symbol: str) -> str:
    if "cached_dispatch<" in symbol:
        return "CI instruction dispatch/body"
    if any(name in symbol for name in ("cached_block_end", "link_cached_block",
                                        "note_cached_block_entry", "cached_block_current",
                                        "follow_cached_direct_link", "cached_region_edge")):
        return "CI block boundary/cache"
    if any(name in symbol for name in ("compile_cached_block", "decode_cached_instruction",
                                        "resolve_cell_exec", "decoded_cell_ends_block",
                                        "compile_pending_cached_block")):
        return "decode/cache construction"
    if ("span_chk" in symbol or "::xlate(" in symbol or "peek_translate" in symbol or
            "mem_read" in symbol or "mem_write" in symbol or
            any(f"::rd{width}" in symbol or f"::wr{width}" in symbol
                for width in (8, 16, 32))):
        return "memory/MMU helpers"
    if "X87::" in symbol or "fpu_" in symbol or "x87_" in symbol:
        return "x87 helpers"
    if "glide_" in symbol or "decode_texture" in symbol:
        return "Glide"
    return "other"


def is_anonymous_pc_symbol(symbol: str) -> bool:
    return symbol == "<unknown>" or _RAW_PC_SYMBOL.fullmatch(symbol) is not None


def _normalize_atos_symbol(symbol: str, original: str) -> str:
    symbol = symbol.strip()
    if not symbol or _RAW_PC_SYMBOL.fullmatch(symbol):
        return original
    # Without a dSYM atos reports ``function (in image) + offset``.  Keeping only the function
    # makes samples at different offsets aggregate like Instruments' ordinary named frames.
    return symbol.split(" (in ", 1)[0]


def mach_o_text_size(binary: pathlib.Path) -> int:
    try:
        output = subprocess.check_output(["otool", "-l", str(binary)], text=True)
    except (OSError, subprocess.CalledProcessError) as error:
        raise SystemExit(f"could not read Mach-O segments for symbolication: {error}") from error
    in_text = False
    for raw in output.splitlines():
        fields = raw.split()
        if len(fields) == 2 and fields[0] == "segname":
            in_text = fields[1] == "__TEXT"
        elif in_text and len(fields) == 2 and fields[0] == "vmsize":
            try:
                return int(fields[1], 0)
            except ValueError:
                break
    raise SystemExit(f"{binary}: Mach-O __TEXT segment is absent")


def symbolicate_binary_samples(
    samples: list[Sample], binary: pathlib.Path,
    captured_binaries: set[BinaryImage] | None = None,
    chunk_size: int = 400,
) -> tuple[list[Sample], int]:
    """Resolve raw frames belonging to one captured Mach-O image with batched ``atos`` calls."""
    wanted = binary.resolve()
    candidates = {
        image for image in (captured_binaries or set())
        if pathlib.Path(image.path).resolve() == wanted
    }
    for sample in samples:
        candidates.update(
            image for image in sample.images
            if image is not None and pathlib.Path(image.path).resolve() == wanted
        )
    if not candidates:
        raise SystemExit(f"trace has no captured image matching {binary}")
    text_size = mach_o_text_size(binary)

    def image_for(symbol: str, image: BinaryImage | None) -> BinaryImage | None:
        if image is not None and pathlib.Path(image.path).resolve() == wanted:
            return image
        address = int(symbol, 16)
        matches = [candidate for candidate in candidates
                   if candidate.load_address <= address < candidate.load_address + text_size]
        return matches[0] if len(matches) == 1 else None

    groups: dict[tuple[int, str], set[int]] = collections.defaultdict(set)
    for sample in samples:
        for _address, symbol, image in zip(sample.addresses, sample.symbols, sample.images):
            if not _RAW_PC_SYMBOL.fullmatch(symbol):
                continue
            image = image_for(symbol, image)
            if image is None:
                continue
            # Instruments sometimes prints a return PC minus one in the raw name while retaining
            # the architectural address in ``addr``.  The displayed PC selects the intended
            # instruction and matches the address users see in an exported folded stack.
            groups[(image.load_address, image.arch)].add(int(symbol, 16))

    resolved: dict[tuple[int, str, int], str] = {}
    for (load_address, arch), addresses in groups.items():
        ordered = sorted(addresses)
        for first in range(0, len(ordered), chunk_size):
            chunk = ordered[first:first + chunk_size]
            command = ["atos", "-o", str(binary)]
            if arch:
                command.extend(("-arch", arch))
            command.extend(("-l", hex(load_address)))
            command.extend(hex(address) for address in chunk)
            try:
                lines = subprocess.check_output(command, text=True).splitlines()
            except (OSError, subprocess.CalledProcessError) as error:
                raise SystemExit(f"atos symbolication failed: {error}") from error
            if len(lines) != len(chunk):
                raise SystemExit("atos returned a different number of symbols than addresses")
            for address, line in zip(chunk, lines):
                original = f"0x{address:x}"
                resolved[(load_address, arch, address)] = _normalize_atos_symbol(line, original)

    changed = 0
    result: list[Sample] = []
    for sample in samples:
        symbols = list(sample.symbols)
        for index, (symbol, image) in enumerate(zip(symbols, sample.images)):
            if not _RAW_PC_SYMBOL.fullmatch(symbol):
                continue
            image = image_for(symbol, image)
            if image is None:
                continue
            replacement = resolved.get((image.load_address, image.arch, int(symbol, 16)))
            if replacement is not None and replacement != symbol:
                symbols[index] = replacement
                changed += 1
        result.append(dataclasses.replace(sample, symbols=tuple(symbols)))
    return result, changed


def compiler_phase(symbols: tuple[str, ...]) -> str:
    """Return one mutually exclusive phase for a sample beneath native ``compile_in``."""
    joined = "\n".join(symbols)
    if any(name in joined for name in
           ("record_profile_block", "note_code", "MIR_remove_module")):
        return "finalize/profile map"
    if any(name in joined for name in
           ("make_live_from_mem", "reg_alloc", "live_info", "build_live",
            "assign_hard_reg")):
        return "MIR liveness/register allocation"
    if any(name in joined for name in
           ("build_ssa", "build_cfg", "ssa_", "dominator", "::gvn", "rename_ssa",
            "get_new_ssa")):
        return "MIR CFG/SSA/optimization"
    if any(name in joined for name in
           ("generate_func_code", "MIR_insn_op_mode", "target_translate", "machinize",
            "prolog_epilog", "output_code")):
        return "MIR lowering/code generation"
    if "MIR_link" in joined:
        return "MIR link remainder"
    return "native frontend/emitter"


@dataclasses.dataclass
class CompilerReport:
    sample_count: int = 0
    total: int = 0
    by_thread: collections.Counter = dataclasses.field(default_factory=collections.Counter)
    by_phase: collections.Counter = dataclasses.field(default_factory=collections.Counter)
    by_leaf: collections.Counter = dataclasses.field(default_factory=collections.Counter)
    by_inclusive: collections.Counter = dataclasses.field(default_factory=collections.Counter)


def is_native_compile_sample(sample: Sample) -> bool:
    return any("::compile_in(" in symbol for symbol in sample.symbols)


def add_compiler_sample(result: CompilerReport, sample: Sample) -> bool:
    if not is_native_compile_sample(sample):
        return False
    result.sample_count += 1
    result.total += sample.weight_ns
    result.by_thread[sample.thread] += sample.weight_ns
    result.by_phase[compiler_phase(sample.symbols)] += sample.weight_ns
    result.by_leaf[sample.symbols[0] if sample.symbols else "<unknown>"] += sample.weight_ns
    for symbol in set(sample.symbols):
        result.by_inclusive[symbol] += sample.weight_ns
    return True


def print_compiler_rank(title: str, counter: collections.Counter, total: int,
                        limit: int, formatter=str) -> None:
    print(f"\n{title}")
    for key, weight in counter.most_common(limit):
        print(f"  {weight / 1e6:10.3f} ms  {percent(weight, total)} compiler  "
              f"{formatter(key)}")


def print_compiler_report(result: CompilerReport, window_ns: int, limit: int) -> None:
    print("\n======================== all-thread native compiler ========================")
    print(f"samples beneath compile_in: {result.sample_count:,}; compiler CPU: "
          f"{result.total / 1e6:.3f} ms; one-core-equivalent window load: "
          f"{percent(result.total, window_ns).strip()}; threads: {len(result.by_thread):,}")
    print_compiler_rank("Compiler CPU by thread", result.by_thread, result.total, limit)
    print_compiler_rank("Compiler phase (mutually exclusive)", result.by_phase,
                        result.total, limit)
    print_compiler_rank("Compiler leaf symbol", result.by_leaf, result.total, limit)
    print_compiler_rank("Compiler inclusive symbol", result.by_inclusive,
                        result.total, limit)


@dataclasses.dataclass
class SymbolReport:
    sample_count: int = 0
    total: int = 0
    by_leaf: collections.Counter = dataclasses.field(default_factory=collections.Counter)
    by_inclusive: collections.Counter = dataclasses.field(default_factory=collections.Counter)
    by_execution_path: collections.Counter = dataclasses.field(default_factory=collections.Counter)
    by_step_driver: collections.Counter = dataclasses.field(default_factory=collections.Counter)
    by_cached_family: collections.Counter = dataclasses.field(default_factory=collections.Counter)


def add_symbol_sample(result: SymbolReport, sample: Sample) -> None:
    result.sample_count += 1
    result.total += sample.weight_ns
    leaf = sample.symbols[0] if sample.symbols else "<unknown>"
    result.by_leaf[leaf] += sample.weight_ns
    for symbol in set(sample.symbols):
        result.by_inclusive[symbol] += sample.weight_ns
    if any(name in symbol for symbol in sample.symbols
           for name in ("::run_cached_ci(", "::run_cached_chain(", "::run_cached_tier(")):
        result.by_execution_path["cached CI chain"] += sample.weight_ns
        result.by_cached_family[ci_leaf_family(leaf)] += sample.weight_ns
    elif any("step_unchecked_impl" in symbol for symbol in sample.symbols):
        # This frame includes cold block creation followed by cached-cell execution. It is not
        # synonymous with the generic opcode interpreter; instruction-path counters are required
        # to split those two cases exactly.
        result.by_execution_path["cold/generic step driver"] += sample.weight_ns
        if any(name in symbol for symbol in sample.symbols for name in
               ("compile_pending_cached_block", "compile_cached_block",
                "decode_cached_instruction", "resolve_cell_exec",
                "decoded_cell_ends_block")):
            result.by_step_driver["decode/cache construction"] += sample.weight_ns
        elif any("glide_" in symbol or "decode_texture" in symbol
                 for symbol in sample.symbols):
            result.by_step_driver["Glide work beneath step driver"] += sample.weight_ns
        elif any("cached_dispatch<" in symbol for symbol in sample.symbols):
            result.by_step_driver["cached-cell execution through step driver"] += sample.weight_ns
        elif any("fetch8" in symbol or "decode_modrm" in symbol
                 for symbol in sample.symbols):
            result.by_step_driver["visible ordinary decode/fetch"] += sample.weight_ns
        else:
            result.by_step_driver["driver/handler remainder"] += sample.weight_ns
    else:
        result.by_execution_path["device/scheduler/other"] += sample.weight_ns


def print_symbol_report(result: SymbolReport, limit: int) -> None:
    print(f"samples: {result.sample_count:,}; weighted time: {result.total / 1e6:.3f} ms")
    print_rank("Execution path", result.by_execution_path, result.total, limit, str)
    print_rank("Step-driver composition", result.by_step_driver,
               result.by_execution_path["cold/generic step driver"], limit, str, result.total)
    cached_total = result.by_execution_path["cached CI chain"]
    print_rank("Cached-CI leaf cost family", result.by_cached_family, cached_total, limit, str,
               result.total)
    print_rank("Host leaf symbol", result.by_leaf, result.total, limit, str)
    print_rank("Host inclusive symbol", result.by_inclusive, result.total, limit, str)


def report_symbols(samples: list[Sample], start_ns: int, end_ns: int, limit: int,
                   folded_path: pathlib.Path | None) -> int:
    selected = select_time_window(samples, start_ns, end_ns)
    result = SymbolReport()
    for sample in selected:
        add_symbol_sample(result, sample)
    print_symbol_report(result, limit)
    if folded_path is not None:
        write_folded_stacks(folded_path, selected)
    return 0


def report(records: list[Record], samples: list[Sample], start_ns: int, end_ns: int,
           limit: int, inclusive: bool, folded_path: pathlib.Path | None = None) -> int:
    ranges = RangeMap(records)
    selected = select_time_window(samples, start_ns, end_ns)
    total = sum(sample.weight_ns for sample in selected)
    mapped = 0
    by_type: collections.Counter = collections.Counter()
    by_fp_variant: collections.Counter = collections.Counter()
    by_memory_tier: collections.Counter = collections.Counter()
    by_memory_tier_region: collections.Counter = collections.Counter()
    by_fp_region: collections.Counter = collections.Counter()
    by_region: collections.Counter = collections.Counter()
    by_block: collections.Counter = collections.Counter()
    by_cell: collections.Counter = collections.Counter()
    by_opcode: collections.Counter = collections.Counter()
    by_shape: collections.Counter = collections.Counter()
    by_offset: collections.Counter = collections.Counter()
    footprint_region: collections.Counter = collections.Counter()
    footprint_opcode: collections.Counter = collections.Counter()
    by_leaf_symbol: collections.Counter = collections.Counter()
    by_unmapped_leaf_symbol: collections.Counter = collections.Counter()
    by_unmapped_anonymous_pc: collections.Counter = collections.Counter()
    for record in records:
        record_footprint(record, footprint_region, footprint_opcode)
    for sample in selected:
        leaf_symbol = sample.symbols[0] if sample.symbols else "<unknown>"
        by_leaf_symbol[leaf_symbol] += sample.weight_ns
        match: tuple[Record, int] | None = None
        addresses = sample.addresses if inclusive else sample.addresses[:1]
        for address in addresses:
            record = ranges.lookup(address, sample.wall_time_ns)
            if record is not None:
                match = record, address
                break
        if match is None:
            by_unmapped_leaf_symbol[leaf_symbol] += sample.weight_ns
            if is_anonymous_pc_symbol(leaf_symbol):
                address = sample.addresses[0] if sample.addresses else 0
                by_unmapped_anonymous_pc[address] += sample.weight_ns
            continue
        record, address = match
        marker = marker_for(record, address)
        mapped += sample.weight_ns
        by_type[record.record_type] += sample.weight_ns
        if record.record_type == "block":
            by_fp_variant[record.fp_variant] += sample.weight_ns
            by_memory_tier[record.memory_tier] += sample.weight_ns
        region = marker_label(marker, record.record_type)
        by_region[region] += sample.weight_ns
        if record.record_type == "block":
            by_memory_tier_region[(record.memory_tier, region)] += sample.weight_ns
            by_fp_region[(record.fp_variant, region)] += sample.weight_ns
            by_block[(record.guest_eip, record.sequence, record.icount,
                      record.end - record.start, record.fp_variant)] += sample.weight_ns
            bucket = "1" if record.icount == 1 else "2-3" if record.icount <= 3 else \
                     "4-7" if record.icount <= 7 else "8-15" if record.icount <= 15 else \
                     "16-31" if record.icount <= 31 else "32-63" if record.icount <= 63 else "64+"
            by_shape[bucket] += sample.weight_ns
        if marker is not None and marker.kind == 3 and marker.index in record.cells:
            cell = record.cells[marker.index]
            by_cell[(cell.guest_eip, cell.opcode, cell.opcode2, cell.modrm)] += sample.weight_ns
            by_opcode[(cell.opcode, cell.opcode2 if cell.opcode == 0x0F else 0)] += sample.weight_ns
        by_offset[(record.sequence, address - record.start, record.guest_eip)] += sample.weight_ns

    view = "inclusive generated callsite" if inclusive else "generated leaf/self"
    print(f"\n======================== {view} ========================")
    print(f"samples: {len(selected):,}; weighted time: {total / 1e6:.3f} ms")
    print(f"mapped JIT: {mapped / 1e6:.3f} ms ({percent(mapped, total).strip()}); "
          f"ranges: {len(records):,}; overlapping/reused neighbors: {ranges.overlaps:,}")
    unmapped = total - mapped
    anonymous = sum(by_unmapped_anonymous_pc.values())
    named = unmapped - anonymous
    print(f"unmapped leaf split: named host {named / 1e6:.3f} ms "
          f"({percent(named, total).strip()} total, {percent(named, unmapped).strip()} unmapped); "
          f"anonymous executable PC {anonymous / 1e6:.3f} ms "
          f"({percent(anonymous, total).strip()} total, "
          f"{percent(anonymous, unmapped).strip()} unmapped, "
          f"{len(by_unmapped_anonymous_pc):,} unique PCs)")
    block_records = [record for record in records if record.record_type == "block"]
    block_bytes = sum(record.end - record.start for record in block_records)
    guest_insns = sum(record.icount for record in block_records)
    print(f"emitted block footprint: {block_bytes / (1024 * 1024):.3f} MiB; "
          f"guest cells: {guest_insns:,}; "
          f"{block_bytes / guest_insns if guest_insns else 0:.1f} native bytes/guest cell")
    print_rank("JIT record type", by_type, mapped, limit, str, total)
    print_rank("JIT x87 precision artifact", by_fp_variant, mapped, limit,
               lambda variant: {0: "FP32", 1: "FP64", 2: "precision-agnostic"}.get(
                   variant, f"variant-{variant}"), total)
    tier_name = lambda tier: {
        0: "raw reads + raw writes",
        1: "raw reads + checked writes",
        2: "checked reads + checked writes",
    }.get(tier, f"memory-tier-{tier}")
    print_rank("JIT memory tier", by_memory_tier, sum(by_memory_tier.values()), limit,
               tier_name, total)
    print_rank("JIT region", by_region, mapped, limit, str, total)
    print_rank("JIT memory tier by region", by_memory_tier_region,
               sum(by_memory_tier_region.values()), limit,
               lambda key: f"{tier_name(key[0])} / {key[1]}", total)
    print_rank("JIT x87 precision artifact by region", by_fp_region, mapped, limit,
               lambda key: {0: "FP32", 1: "FP64", 2: "precision-agnostic"}.get(
                   key[0], f"variant-{key[0]}") + f" / {key[1]}", total)
    print_rank("Host/non-JIT leaf symbol", by_unmapped_leaf_symbol, total - mapped, limit, str,
               total)
    print_rank("Unmapped anonymous executable leaf PC (thunk/landing proxy)",
               by_unmapped_anonymous_pc, anonymous, limit,
               lambda address: f"0x{address:x}", total)
    print_rank("All leaf symbols", by_leaf_symbol, total, limit, str)
    print_rank("Executing block size", by_shape, mapped, limit, str)
    opcode_view = "inclusive callsite time" if inclusive else "sampled cell self time"
    print_rank(f"Guest opcode ({opcode_view})", by_opcode, mapped, limit,
               lambda key: f"op={key[0]:02x}" + (f" op2={key[1]:02x}" if key[0] == 0x0F else ""))
    print_rank("Hottest guest blocks", by_block, mapped, limit,
               lambda key: f"eip={key[0]:08x} record={key[1]} guest-insns={key[2]} "
                           f"native-bytes={key[3]} fp=" +
                           {0: "FP32", 1: "FP64", 2: "agnostic"}.get(
                               key[4], f"variant-{key[4]}"))
    print_rank("Hottest guest cells", by_cell, mapped, limit,
               lambda key: f"eip={key[0]:08x} op={key[1]:02x} op2={key[2]:02x} modrm={key[3]:02x}")
    print_rank("Hottest native offsets", by_offset, mapped, limit,
               lambda key: f"record={key[0]} +0x{key[1]:x} block-eip={key[2]:08x}")
    footprint_total = sum(footprint_region.values())
    print_size_rank("Emitted footprint by region", footprint_region, footprint_total, limit,
                    lambda key: str(key))
    print_size_rank("Emitted cell footprint by guest opcode", footprint_opcode, footprint_total,
                    limit, lambda key: f"op={key[0]:02x}" +
                    (f" op2={key[1]:02x}" if key[0] == 0x0F else ""))
    if by_block:
        hot_eips = ",".join(f"{key[0]:x}" for key, _ in by_block.most_common(limit))
        print(f"\nCompile-diagnostic PCs (configure_compile_diagnostics): {hot_eips}")
    if folded_path is not None:
        write_folded_stacks(folded_path, selected)
    return 0


def choose_auto_thread(by_thread: collections.Counter) -> str:
    if not by_thread:
        raise SystemExit("trace has no samples for the requested analysis")
    emu_threads = [(thread, weight) for thread, weight in by_thread.items()
                   if "emuthread" in thread.lower()]
    worker_threads = [(thread, weight) for thread, weight in by_thread.items()
                      if "main thread" not in thread.lower()]
    return (max(emu_threads, key=lambda item: item[1])[0] if emu_threads else
            max(worker_threads, key=lambda item: item[1])[0] if worker_threads else
            by_thread.most_common(1)[0][0])


def choose_jit_thread(records: list[Record], samples: list[Sample]) -> str:
    """Select by actual generated-code self samples, not OS-provided thread names."""
    ranges = RangeMap(records)
    weights: collections.Counter = collections.Counter()
    for sample in samples:
        if sample.addresses and ranges.lookup(sample.addresses[0], sample.wall_time_ns):
            weights[sample.thread] += sample.weight_ns
    if not weights:
        raise SystemExit("No sampled thread executes mapped JIT code; inspect trace/map coverage")
    return weights.most_common(1)[0][0]


def leaf_caller_costs(samples: list[Sample], leaves: set[str], depth: int = 6):
    """Exclusive leaf time grouped by its nearest named callers, not inclusive call counts."""
    costs: collections.Counter = collections.Counter()
    for sample in samples:
        if not sample.symbols or sample.symbols[0] not in leaves:
            continue
        callers = tuple(name for name in sample.symbols[1:] if not is_anonymous_pc_symbol(name))
        costs[(sample.symbols[0], callers[:depth])] += sample.weight_ns
    return costs


def report_symbol_segments(trace: pathlib.Path, timeline: pathlib.Path, thread_filter: str,
                           limit: int) -> int:
    """Aggregate every canonical CI segment during one streamed xctrace export."""
    trace_start_ns = trace_start_unix_ns(export_toc(trace))
    windows = [timeline_window(timeline, first, last, trace_start_ns)
               for _, first, last in CANONICAL_FRAME_SEGMENTS]
    auto = thread_filter == "auto"
    by_thread: collections.Counter = collections.Counter()
    reports: dict[str, list[SymbolReport]] = {}
    combined = [SymbolReport() for _ in windows]

    def consume(sample: Sample) -> None:
        if auto:
            by_thread[sample.thread] += sample.weight_ns
            selected_reports = reports.get(sample.thread)
            if selected_reports is None:
                selected_reports = [SymbolReport() for _ in windows]
                reports[sample.thread] = selected_reports
        else:
            selected_reports = combined
        for result, (start_ns, end_ns) in zip(selected_reports, windows):
            if sample.time_ns >= start_ns and sample.time_ns < end_ns:
                add_symbol_sample(result, sample)
                break

    load_trace_samples(trace, "" if auto else thread_filter, consume)
    if auto:
        selected_thread = choose_auto_thread(by_thread)
        print(f"auto thread: {selected_thread}")
        selected_reports = reports[selected_thread]
    else:
        selected_reports = combined
    for (name, frame_start, frame_end), (start_ns, end_ns), result in zip(
            CANONICAL_FRAME_SEGMENTS, windows, selected_reports):
        print(f"\n{'=' * 24} {name} [{frame_start},{frame_end}) {'=' * 24}")
        print(f"frame window {frame_start}:{frame_end} -> trace {start_ns / 1e9:.6f}:"
              f"{end_ns / 1e9:.6f} s")
        print_symbol_report(result, limit)
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=pathlib.Path, nargs="?",
                        help="--pc-native-map manifest; omit for CI/symbol-only analysis")
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--trace", type=pathlib.Path, help="Instruments .trace bundle")
    source.add_argument("--xml", type=pathlib.Path, help="xctrace-exported time-profile XML")
    source.add_argument("--pcs", type=pathlib.Path, help="text file of [weight-ns] address pairs")
    parser.add_argument("--thread", default="auto", help="case-insensitive thread filter; default "
                        "selects the strongest JIT thread or the emulation worker")
    parser.add_argument("--list-threads", action="store_true",
                        help="print sampled thread names and exit")
    parser.add_argument("--start", type=float, default=0.0, help="start time in trace seconds")
    parser.add_argument("--end", type=float, default=0.0, help="exclusive end time in trace seconds")
    parser.add_argument("--timeline", type=pathlib.Path,
                        help="PC_BENCH_FRAME_TIMELINE CSV for exact frame alignment")
    alignment = parser.add_mutually_exclusive_group()
    alignment.add_argument("--frames",
                           help="frame window START:END (requires --timeline and --trace)")
    alignment.add_argument("--segments", action="store_true",
                           help="report all canonical 0:1200, 1200:4000, 4000:6149, "
                           "6149:7300, and 7300:10950 frame segments from one trace export")
    parser.add_argument("--inclusive", action="store_true",
                        help="attribute a sample to the first JIT ancestor, not only its leaf PC")
    parser.add_argument("--full-jit-report", action="store_true",
                        help="stream once and report JIT self/inclusive, runtime host symbols, "
                        "and all-thread native compiler CPU (requires manifest, trace, timeline, "
                        "frames, and an explicit runtime thread)")
    parser.add_argument("--symbolicate-binary", type=pathlib.Path,
                        help="batch-symbolicate raw frames from this captured Mach-O image with "
                        "atos before a full JIT report")
    parser.add_argument("--exclude-runtime-compiler", action="store_true",
                        help="remove samples beneath native compile_in from full-report runtime "
                        "hotspots while retaining them in the compiler report")
    parser.add_argument("--compiler-timer-ms", type=float,
                        help="independent native compiler timer for comparing the sampled "
                        "runtime-compiler exclusion")
    parser.add_argument("--leaf-callers", help="comma-separated exact leaf names: rank their "
                        "self time by nearest named caller chains (full JIT report)")
    parser.add_argument("--folded", type=pathlib.Path,
                        help="write frame-filtered FlameGraph-compatible folded stacks")
    parser.add_argument("--limit", type=int, default=20)
    parser.add_argument("--code", type=pathlib.Path,
                        help="native-code sidecar (default: MANIFEST.code)")
    parser.add_argument("--disassemble", type=int, metavar="RECORD",
                        help="disassemble a manifest record and exit")
    parser.add_argument("--offset", type=lambda value: int(value, 0),
                        help="native offset around which to disassemble")
    parser.add_argument("--radius", type=lambda value: int(value, 0), default=128)
    args = parser.parse_args()

    if ((args.symbolicate_binary or args.exclude_runtime_compiler
         or args.compiler_timer_ms is not None) and not args.full_jit_report):
        parser.error("--symbolicate-binary, --exclude-runtime-compiler, and "
                     "--compiler-timer-ms require --full-jit-report")
    if args.compiler_timer_ms is not None and args.compiler_timer_ms < 0:
        parser.error("--compiler-timer-ms must be nonnegative")

    records = load_manifest(args.manifest) if args.manifest else []
    if args.disassemble is not None:
        if not args.manifest:
            raise SystemExit("--disassemble requires a manifest")
        selected = next((record for record in records if record.sequence == args.disassemble), None)
        if selected is None:
            raise SystemExit(f"manifest has no record {args.disassemble}")
        return disassemble_record(selected, args.code or pathlib.Path(str(args.manifest) + ".code"),
                                  args.offset, args.radius)
    if not args.trace and not args.xml and not args.pcs:
        parser.error("one of --trace, --xml, --pcs, or --disassemble is required")
    if args.full_jit_report:
        if not records or not args.trace or not args.timeline or not args.frames:
            raise SystemExit("--full-jit-report requires a manifest, --trace, --timeline, and "
                             "--frames")
        if not args.thread:
            raise SystemExit("--full-jit-report requires an explicit nonempty runtime --thread "
                             "filter; use --list-threads first")
        if args.list_threads or args.segments or args.inclusive:
            raise SystemExit("--full-jit-report cannot be combined with --list-threads, "
                             "--segments, or --inclusive")
        try:
            frame_start, frame_end = (int(value) for value in args.frames.split(":", 1))
        except ValueError as error:
            raise SystemExit("--frames must be START:END") from error
        start_ns, end_ns = timeline_window(
            args.timeline, frame_start, frame_end, trace_start_unix_ns(export_toc(args.trace)))
        auto_runtime = args.thread == "auto"
        runtime_filter = "" if auto_runtime else args.thread.lower()
        runtime_samples: list[Sample] = []
        runtime_threads: collections.Counter = collections.Counter()
        compiler = CompilerReport()
        trace_metadata = TraceMetadata()

        def consume_full(sample: Sample) -> None:
            if sample.time_ns < start_ns or sample.time_ns >= end_ns:
                return
            if runtime_filter in sample.thread.lower():
                runtime_samples.append(sample)
                runtime_threads[sample.thread] += sample.weight_ns
            else:
                add_compiler_sample(compiler, sample)

        load_trace_samples(args.trace, "", consume_full, trace_metadata)
        if auto_runtime:
            chosen = choose_jit_thread(records, runtime_samples)
            print(f"auto runtime thread (mapped JIT self time): {chosen}")
            for sample in runtime_samples:
                if sample.thread != chosen:
                    add_compiler_sample(compiler, sample)
            runtime_samples = [sample for sample in runtime_samples if sample.thread == chosen]
            runtime_threads = collections.Counter({chosen: runtime_threads[chosen]})
        if not runtime_samples:
            raise SystemExit(f"trace has no samples matching runtime thread {runtime_filter!r} "
                             "in the requested frame window")
        if args.symbolicate_binary:
            runtime_samples, changed = symbolicate_binary_samples(
                runtime_samples, args.symbolicate_binary, trace_metadata.binaries)
            print(f"symbolicated binary frames: {changed:,} frame occurrence(s) via "
                  f"{args.symbolicate_binary}")
        runtime_compiler_samples: list[Sample] = []
        retained_runtime_samples: list[Sample] = []
        for sample in runtime_samples:
            if is_native_compile_sample(sample):
                runtime_compiler_samples.append(sample)
                add_compiler_sample(compiler, sample)
            else:
                retained_runtime_samples.append(sample)
        runtime_compiler_ns = sum(sample.weight_ns for sample in runtime_compiler_samples)
        original_runtime_ns = sum(sample.weight_ns for sample in runtime_samples)
        if args.exclude_runtime_compiler:
            runtime_samples = retained_runtime_samples
        print(f"frame window {frame_start}:{frame_end} -> trace {start_ns / 1e9:.6f}:"
              f"{end_ns / 1e9:.6f} s; wall {(end_ns - start_ns) / 1e9:.6f} s")
        print("runtime thread(s): " + ", ".join(
            f"{thread} ({weight / 1e6:.3f} ms)"
            for thread, weight in runtime_threads.most_common()))
        if args.exclude_runtime_compiler:
            print(f"runtime compiler exclusion: {runtime_compiler_ns / 1e6:.3f} ms "
                  f"({percent(runtime_compiler_ns, original_runtime_ns).strip()} original "
                  f"runtime CPU); retained "
                  f"{sum(sample.weight_ns for sample in runtime_samples) / 1e6:.3f} ms")
        if args.compiler_timer_ms is not None:
            timer_ns = int(round(args.compiler_timer_ms * 1e6))
            print(f"independent compiler timer: {args.compiler_timer_ms:.3f} ms; sampled "
                  f"coverage {percent(runtime_compiler_ns, timer_ns).strip()}; delta "
                  f"{(runtime_compiler_ns - timer_ns) / 1e6:+.3f} ms")
        if args.leaf_callers:
            caller_costs = leaf_caller_costs(runtime_samples, set(args.leaf_callers.split(",")))
            print_rank("Selected leaf self time by nearest named callers", caller_costs,
                       sum(s.weight_ns for s in runtime_samples), args.limit,
                       lambda item: item[0] + " <- " + " <- ".join(item[1]))
            sites: collections.Counter = collections.Counter()
            for sample in runtime_samples:
                if len(sample.symbols) < 2 or sample.symbols[0] not in args.leaf_callers.split(","):
                    continue
                image = sample.images[1] if len(sample.images) > 1 else None
                sites[(sample.symbols[0], sample.symbols[1], sample.addresses[1],
                       image.load_address if image else 0)] += sample.weight_ns
            print_rank("Selected leaf immediate caller PCs (for exact disassembly)", sites,
                       sum(s.weight_ns for s in runtime_samples), args.limit,
                       lambda item: f"{item[0]} <- {item[1]} pc=0x{item[2]:x} image-base=0x{item[3]:x}")
        report(records, runtime_samples, start_ns, end_ns, args.limit, False, args.folded)
        report(records, runtime_samples, start_ns, end_ns, args.limit, True)
        print("\n======================== runtime host symbols ========================")
        report_symbols(runtime_samples, start_ns, end_ns, args.limit, None)
        print_compiler_report(compiler, end_ns - start_ns, args.limit)
        return 0
    if args.segments and not records and not args.list_threads:
        if not args.timeline or not args.trace:
            raise SystemExit("--segments requires both --timeline and --trace")
        if args.folded:
            raise SystemExit("--segments does not support a single --folded output path")
        return report_symbol_segments(args.trace, args.timeline, args.thread, args.limit)
    if args.pcs:
        samples = load_pc_samples(args.pcs)
    else:
        load_filter = "" if args.list_threads or args.thread == "auto" else args.thread
        if args.trace:
            samples = load_trace_samples(args.trace, load_filter)
        else:
            with args.xml.open("rb") as xml_source:
                samples = load_xml_sample_stream(xml_source, load_filter)
    if args.list_threads:
        for thread, count in collections.Counter(sample.thread for sample in samples).most_common():
            print(f"{count:8d}  {thread}")
        return 0
    if args.thread == "auto":
        by_thread: collections.Counter = collections.Counter()
        if records:
            ranges = RangeMap(records)
            for sample in samples:
                if sample.addresses and ranges.lookup(sample.addresses[0], sample.wall_time_ns) is not None:
                    by_thread[sample.thread] += sample.weight_ns
        else:
            for sample in samples:
                by_thread[sample.thread] += sample.weight_ns
        selected_thread = choose_auto_thread(by_thread)
        print(f"auto thread: {selected_thread}")
        samples = [sample for sample in samples if sample.thread == selected_thread]
    start_ns, end_ns = int(args.start * 1e9), int(args.end * 1e9)
    if args.segments:
        if not args.timeline or not args.trace:
            raise SystemExit("--segments requires both --timeline and --trace")
        if args.folded:
            raise SystemExit("--segments does not support a single --folded output path")
        trace_start_ns = trace_start_unix_ns(export_toc(args.trace))
        for name, frame_start, frame_end in CANONICAL_FRAME_SEGMENTS:
            start_ns, end_ns = timeline_window(
                args.timeline, frame_start, frame_end, trace_start_ns)
            print(f"\n{'=' * 24} {name} [{frame_start},{frame_end}) {'=' * 24}")
            print(f"frame window {frame_start}:{frame_end} -> trace {start_ns / 1e9:.6f}:"
                  f"{end_ns / 1e9:.6f} s")
            if records:
                report(records, samples, start_ns, end_ns, args.limit, args.inclusive)
            else:
                report_symbols(samples, start_ns, end_ns, args.limit, None)
        return 0
    if args.frames:
        if not args.timeline or not args.trace:
            raise SystemExit("--frames requires both --timeline and --trace")
        try:
            frame_start, frame_end = (int(value) for value in args.frames.split(":", 1))
        except ValueError as error:
            raise SystemExit("--frames must be START:END") from error
        start_ns, end_ns = timeline_window(
            args.timeline, frame_start, frame_end, trace_start_unix_ns(export_toc(args.trace)))
        print(f"frame window {frame_start}:{frame_end} -> trace {start_ns / 1e9:.6f}:"
              f"{end_ns / 1e9:.6f} s")
    if not records:
        return report_symbols(samples, start_ns, end_ns, args.limit, args.folded)
    return report(records, samples, start_ns, end_ns, args.limit, args.inclusive, args.folded)


if __name__ == "__main__":
    sys.exit(main())
