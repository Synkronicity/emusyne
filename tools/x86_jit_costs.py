"""Conservative instruction attribution; not a causal speedup estimate or dynamic counts."""
import collections
import re

REG = re.compile(r"\b([xwqds][0-9]+|sp|fp)\b")
MEM = re.compile(r"\[([^]]+)\]")
IMM = re.compile(r"#(-?(?:0x[0-9a-f]+|[0-9]+))")
ARITH = {"add", "adds", "sub", "subs", "and", "orr", "eor", "lsl", "lsr", "asr",
         "ubfx", "ubfiz", "sbfiz", "sbfx", "uxtw", "sxtw", "mov", "movk", "madd"}
GUEST = {"x0", "x1", "x2", "x3", "x4", "x5", "x7", "x21"}


def reg(name):
    return "x29" if name == "fp" else "x"+name[1:] if name.startswith("w") else name


def tags_for(insns, record, layout):
    tags = collections.defaultdict(set)
    saved = set()
    entry_end = min((m.offset for m in record.markers), default=0)
    for offset, insn in sorted(insns.items()):
        registers = REG.findall(insn.operands.split("[")[0])
        slot = re.sub(r"^(?:sp|x29|fp)", "frame", insn.frame_access or "")
        if insn.frame_access and offset < entry_end and insn.category == "store":
            saved.add((tuple(registers), slot))
            tags[offset].add("abi-save")
        if insn.frame_access and insn.category == "load" and (tuple(registers), slot) in saved:
            tags[offset].add("abi-restore")
        if insn.frame_access:
            tags[offset].add("frame-memory")
        if re.match(r"^(?:sp|x29|fp), (?:sp|x29|fp)(?:,|$)", insn.operands) and insn.mnemonic in ARITH:
            tags[offset].add("frame-setup-teardown")
        mem = MEM.search(insn.operands)
        if mem and re.match(r"x19(?:,|$)", mem[1]) and insn.category in ("load", "store"):
            immed = IMM.search(mem[1])
            displacement = int(immed[1], 0) if immed else 0
            if registers and reg(registers[0]) in GUEST and 0 <= displacement < 32:
                tags[offset].add("guest-gpr-"+("publish" if insn.category == "store" else "reload"))

    # Track only within straight-line basic-block pieces. Guest arithmetic is a root, never
    # claimed as removable window calculation. Folded addressing stays in the memory instruction.
    provenance = {}  # register -> (root categories, scratch arithmetic offsets)
    roots = {layout.get("raw_read", -1): "raw-window", layout.get("raw_write", -2): "raw-window",
             layout.get("aperture", -3): "dispatch-aperture"}
    targets = set()
    for insn in insns.values():
        if insn.mnemonic == "b" or insn.mnemonic.startswith(("b.", "cb", "tb")):
            immediate = re.search(r"#(0x[0-9a-f]+)$", insn.operands)
            if immediate:
                targets.add(int(immediate[1], 16)-record.start)
    previous = -4
    for offset, insn in sorted(insns.items()):
        if offset in targets or offset != previous + 4:
            provenance.clear()
        previous = offset
        operands, mnemonic = insn.operands, insn.mnemonic
        registers = [reg(r) for r in REG.findall(operands)]
        mem = MEM.search(operands)
        if mem:
            address_regs = [reg(r) for r in REG.findall(mem[1])]
            kinds, arithmetic = set(), set()
            for r in address_regs:
                k, a = provenance.get(r, (set(), set()))
                kinds.update(k); arithmetic.update(a)
            for kind in kinds:
                tags[offset].add(kind+"-access-instruction")
                for source in arithmetic:
                    tags[source].add(kind+"-address-math")
            if insn.category == "load" and registers:
                for r in REG.findall(operands.split("[")[0]):
                    provenance.pop(reg(r), None)
                if address_regs and address_regs[0] == "x19":
                    immediate = IMM.search(mem[1])
                    displacement = int(immediate[1], 0) if immediate else 0
                    if displacement in roots:
                        kind = roots[displacement]
                        provenance[registers[0]] = ({kind}, set())
                        tags[offset].add(kind+"-base-load")
        elif mnemonic in ARITH and registers:
            dest = registers[0]
            kinds, arithmetic = set(), set()
            for r in registers[1:]:
                k, a = provenance.get(r, (set(), set()))
                kinds.update(k); arithmetic.update(a)
            if dest in GUEST or dest in ("x19", "sp", "x29"):
                provenance.pop(dest, None)
            else:
                arithmetic.add(offset)
                provenance[dest] = kinds, arithmetic
        elif mnemonic not in ("cmp", "cmn", "tst", "nop") and registers:
            provenance.pop(registers[0], None)
        if mnemonic in ("b", "br", "blr", "bl", "ret") or mnemonic.startswith(("b.", "cb", "tb")):
            provenance.clear()
    return tags


def x86_disassembly(record):
    if not record.guest_code:
        return []
    import capstone
    decoder = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32 if record.mode & 1 else capstone.CS_MODE_16)
    result = []
    cursor = 0
    # Bound decode by known CI cell lengths. Our controlled three-byte hypercall isn't an
    # ordinary ISA opcode; represent it explicitly instead of desynchronizing the remaining bytes.
    for index, cell in sorted(record.cells.items()):
        data = record.guest_code[cursor:cursor+cell.length]
        if cell.opcode == 15 and cell.opcode2 == 255:
            text = "emusyne hypercall / guest probe (0f ff custom encoding)"
        else:
            decoded = list(decoder.disasm(data, cell.guest_eip))
            text = "; ".join(f"{i.mnemonic} {i.op_str}".rstrip() for i in decoded)
            if sum(i.size for i in decoded) != len(data):
                text += " [incomplete decode; retain exact bytes]"
        result.append(dict(index=index, eip=cell.guest_eip, bytes=data.hex(), text=text))
        cursor += cell.length
    if cursor != len(record.guest_code):
        raise ValueError("guest cell lengths differ from verified snapshot")
    return result
