#!/usr/bin/env python3
"""Build sh2timing_v7.32x: bus-arbitration MECHANISM probe (not calibration).

v5/v6 measured THAT cross-CPU contention exists and roughly how big it is
under one fixed slave-hammer pattern (uncached longword reads, far address).
That left the mechanism unknown: is the extra cost SDRAM row-state (depends
on the peer's target ADDRESS), a per-request-type BSC wait-state (depends on
the peer's access KIND: read/write/fill), or a fixed SH7604 bus-ownership
HANDOFF latency (constant, independent of both)? The SH7604 manual (7.10,
Bus Arbitration) documents the last one exactly -- master/slave mode BREQ/
BACK handoff has a fixed ~1.5-cycle protocol turnaround -- but doesn't say
whether 32X's board wiring adds address- or type-dependent cost on top.

This ROM settles it directly: the SAME master cold-miss probe (rows 12/13's
body, stride-16 cached loads, 1024 iters) runs once per phase while the
slave's hammer target/kind changes underneath it. Master signals the phase
via COMM0; slave polls COMM0 and dispatches. Because every phase drives the
IDENTICAL master probe, any difference between phases isolates ONE variable:

  phase 0  near     uncached READ  at this phase's own probe region (0x0)
  phase 1  near+2K  uncached READ  at probe region + 0x800 (same region,
                     offset far enough that a small/medium DRAM row would
                     already be a different row than phase 0's word)
  phase 2  far      uncached READ  at probe region + 0x20000 (128KB away --
                     unambiguously a different row/bank than phases 0/1)
  phase 3  near     uncached WRITE at the SAME address as phase 0 (isolates
                     read-vs-write cost at fixed, near address)
  phase 4  near     CACHED read, same address, repeated -- after the first
                     access this is a slave CACHE HIT: near-zero real
                     external-bus traffic. Sanity control: if the model is
                     genuinely bus-traffic-driven, master's contention here
                     should collapse back toward the zero-contention (v5)
                     baseline. If it does NOT collapse, something other than
                     bus traffic is at play (refresh coupling, wrong wiring
                     assumption, etc).
  phase 5  cross-dev uncached READ  from ROM instead of SDRAM (tests whether
                     contention crosses chip-select/device boundaries or is
                     scoped to the specific bus the master is using)
  phase 6  parked   slave does nothing at all (true zero-traffic baseline,
                     in the SAME photo as the other 6 -- no cross-photo
                     calibration needed to read it as a reference row)

Reading the result: phase0 vs phase2 isolates address-dependence (H2, row
state) with phase1 as a same-region/different-word midpoint; phase0 vs
phase3 isolates read/write-type dependence (H3); phase0 vs phase4 validates
the bus-traffic premise itself; phase0 vs phase5 tests device/bus scope;
phase6 is the zero baseline all others are read relative to. If phases
0/1/2/3/5 all read the SAME emu-independent HW value (within noise) and only
phase4/6 differ, that's a clean confirmation of H1: a fixed, address- and
type-independent bus-ownership handoff cost -- exactly what the manual's
BREQ/BACK protocol describes, and the model can be simplified to match it
(drop the address-conditioned SDRAM_RAS heuristic entirely, charge a flat
per-ownership-change constant instead).

Boot skeleton, assembler, and helpers are lifted from build_rom.py (v5/v6)
so the harness (FRT timing, BIOS security block, framebuffer hex display,
version banner) is identical and already hardware-validated; only the master
test body and the slave program are new.
"""
import struct, sys, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from build_rom import (Asm, font_pixel_bytes, emit_read_frc, emit_timed_test,
                        ROM_BASE, SDRAM, STACK_TOP, FRT_BASE, CCR_ADDR,
                        SYSREG, VDP_MODE, VDP_FBCTL, PALETTE, FRAMEBUF)

MASTER_OFF = 0x1000
RESULTS    = SDRAM + 0x2000
N_PHASES   = 7
# COMM0/COMM1 carry the BIOS master<->slave "M_OK" (0x4D5F4F4B) release
# handshake, COMM2 the slave BIOS's ack, COMM4 the master BIOS -- verified by
# disassembling both BIOSes (only offsets 0x20/0x24/0x28 are touched). Writing
# phase indices to COMM0 (the original v7 bug) clobbered "M_OK" and hung the
# slave forever in its BIOS wait loop at 0x1C4. Use the highest ports, which no
# BIOS touches, for our own signaling instead.
PHASE_PORT = SYSREG + 0x2C              # COMM6: master writes phase index, slave polls
READY_PORT = SYSREG + 0x2E              # COMM7: slave signals it's running our program
READY_TOK  = 0x5A5A

# each phase gets its own 16KB cold-miss region so no phase's cache lines
# bleed warm into the next; probe body strides 16 bytes * 1024 iters = 16KB
def region(i): return SDRAM + 0x10000 + i * 0x4000
UNCACHED = 0x20000000                   # SH2 P1->P2 non-cacheable alias offset
ROM_TARGET = ROM_BASE + 0x6000          # unrelated to any SDRAM region

def build_master(version):
    a = Asm(ROM_BASE + MASTER_OFF)
    a.label('entry')
    a.movl_pc('L_stack', 15)
    a.movl_pc('L_sr', 1)
    a.ldc_sr(1)                               # IMASK=15

    a.movl_pc('L_frt', 13)
    a.movi(0, 0)
    a.movbs4_r0(13, 0); a.movbs4_r0(13, 1); a.movbs4_r0(13, 6)

    a.movl_pc('L_ccr', 1)
    a.movi(0x11, 2)
    a.movbs(2, 1)

    a.movl_pc('L_sysreg0', 1)
    a.movi(0x40, 2); a.shll8(2); a.shll(2)
    a.movws(2, 1)                             # FM=1

    a.movl_pc('L_results', 14)
    a.movl_pc('L_phase', 6)                   # r6 = PHASE_PORT, held for all phases
    a.movi(16, 12)                            # r12 = stride, held for all phases
    a.movl_pc('L_ph0', 1)                     # r1 = region(0), incremented per phase

    # wait for the slave to signal (READY_TOK on READY_PORT) that it has cleared
    # the BIOS release handshake and is running our poll loop -- otherwise phase 0
    # could be measured before the slave is even hammering. Bounded by a timeout
    # so a slave that never shows up can't hang the ROM (it just runs anyway).
    a.movl_pc('L_ready', 10)                  # r10 = READY_PORT
    a.movl_pc('L_rtok', 9)                    # r9 = READY_TOK
    a.movl_pc('L_wtimeout', 8)                # r8 = timeout counter
    a.label('waitslave')
    a.movwl(10, 0)                            # r0 = READY_PORT (word)
    a.extuw(0, 0)
    a.cmpeq(9, 0)                             # T = (r0 == READY_TOK)
    a.bt('slaveready')
    a.dt(8)                                   # T = (--r8 == 0)
    a.bf('waitslave')
    a.label('slaveready')

    a.bra('phases'); a.nop()
    a.align_data(4)
    a.label('L_stack');    a.w32(STACK_TOP)
    a.label('L_sr');       a.w32(0x000000F0)
    a.label('L_frt');      a.w32(FRT_BASE)
    a.label('L_ccr');      a.w32(CCR_ADDR)
    a.label('L_sysreg0');  a.w32(SYSREG)
    a.label('L_results');  a.w32(RESULTS)
    a.label('L_phase');    a.w32(PHASE_PORT)
    a.label('L_ready');    a.w32(READY_PORT)
    a.label('L_rtok');     a.w32(READY_TOK)
    a.label('L_wtimeout'); a.w32(0x100000)
    a.label('L_ph0');      a.w32(region(0))
    a.label('phases')

    for i in range(N_PHASES):
        # NOTE: no manual r1 bump here -- the timed body below already walks
        # r1 forward by 16 bytes * 1024 iters = 0x4000 over the course of
        # the phase, landing it exactly on region(i+1) by the time this loop
        # comes back around. Adding another +=0x4000 here double-advances it.
        a.movi(i, 5)
        a.movws(5, 6)                         # PHASE_PORT = phase index
        # settle: let the slave observe the new phase and start its access
        # pattern before the timed window opens, so no sample straddles the
        # transition
        a.movi(96, 0)
        a.label(f'settle{i}')
        a.dt(0)
        a.bf(f'settle{i}')
        emit_timed_test(a, i, lambda s: (s.movll(1, 2), s.add(12, 1)), iters=1024)

    # ---- display: single column of 7, reusing the v5/v6 draw routine shape ----
    a.label('display')
    a.movl_pc('L_sysreg', 1)
    a.movi(0x40, 2); a.shll8(2); a.shll(2)
    a.movws(2, 1)
    a.movl_pc('L_vdpmode', 1)
    a.movi(0x81, 2); a.extub(2, 2)
    a.movws(2, 1)

    a.movl_pc('L_fbctl', 3)
    a.label('penwait')
    a.movwl(3, 0)
    a.movl_pc('L_pen', 2)
    a.and_(2, 0)
    a.cmpeq_i_r0(0)
    a.bt('penwait')
    a.movl_pc('L_pal', 1)
    a.movi(0, 0)
    a.movws4_r0(1, 0)
    a.movl_pc('L_white', 2)
    a.mov(2, 0)
    a.movws4_r0(1, 1)

    a.movl_pc('L_fb', 1)
    a.movi(1, 2); a.shll8(2)
    a.movi(0x50, 4); a.shll(4)
    a.movi(0xE0, 7); a.extub(7, 7)
    a.label('ltloop')
    a.movws(2, 1); a.addi(2, 1); a.add(4, 2)
    a.dt(7); a.bf('ltloop')

    a.movl_pc('L_fbpix', 1)
    a.movi(0x46, 7); a.shll8(7); a.shll(7)
    a.movi(0, 2)
    a.label('clrloop')
    a.movws(2, 1); a.addi(2, 1)
    a.dt(7); a.bf('clrloop')

    for rep in range(2):
        a.movl_pc('L_vfont', 5)
        a.movl_pc(f'L_vdst{rep}', 6)
        a.movi(8, 2)
        a.label(f'vgl{rep}')
        for _ in range(4):
            a.movwp(5, 0); a.movws(0, 6); a.addi(2, 6)
        a.movl_pc('L_vstride', 0)
        a.add(0, 6)
        a.dt(2); a.bf(f'vgl{rep}')

    a.movl_pc('L_results2', 12)
    a.movl_pc('L_col0', 11)
    a.movi(N_PHASES, 10)
    a.label('rowloop')
    a.movll(12, 4); a.addi(4, 12)
    a.movi(8, 3)
    a.mov(11, 7)
    a.label('nibloop')
    a.mov(4, 0)
    a.shlr16(0); a.shlr8(0); a.shlr2(0); a.shlr2(0)
    a.andi_r0(15)
    a.shll2(0); a.shll2(0); a.shll2(0)
    a.movl_pc('L_font', 5)
    a.add(5, 0)
    a.mov(0, 5)
    a.shll2(4); a.shll2(4)
    a.movi(8, 2)
    a.mov(7, 6)
    a.label('glyphrow')
    a.movwp(5, 0); a.movws(0, 6); a.addi(2, 6)
    a.movwp(5, 0); a.movws(0, 6); a.addi(2, 6)
    a.movwp(5, 0); a.movws(0, 6); a.addi(2, 6)
    a.movwp(5, 0); a.movws(0, 6)
    a.movl_pc('L_stride', 0)
    a.add(0, 6)
    a.dt(2); a.bf('glyphrow')
    a.addi(8, 7)
    a.dt(3); a.bf('nibloop')
    a.movl_pc('L_rowstride', 0)
    a.add(0, 11)
    a.dt(10); a.bf('rowloop')

    a.movl_pc('L_fbctl', 3)
    a.movwl(3, 0)
    a.xori_r0(1)
    a.andi_r0(1)
    a.movws4_r0(3, 0)
    a.label('park')
    a.bra('park'); a.nop()

    a.align_data(4)
    a.label('L_results2'); a.w32(RESULTS)
    a.label('L_sysreg');   a.w32(SYSREG)
    a.label('L_vdpmode');  a.w32(VDP_MODE)
    a.label('L_fbctl');    a.w32(VDP_FBCTL)
    a.label('L_pen');      a.w32(0x2000)
    a.label('L_pal');      a.w32(PALETTE)
    a.label('L_white');    a.w32(0x7FFF)
    a.label('L_fb');       a.w32(FRAMEBUF)
    a.label('L_fbpix');    a.w32(FRAMEBUF + 0x200)
    a.label('L_col0');     a.w32(FRAMEBUF + 0x200 + 60 * 320 + 100)
    a.label('L_stride');   a.w32(320 - 6)
    a.label('L_rowstride');a.w32(320 * 16)
    a.label('L_vdst0');    a.w32(FRAMEBUF + 0x200 + 3 * 320 + 150)
    a.label('L_vdst1');    a.w32(FRAMEBUF + 0x200 + 3 * 320 + 162)
    a.label('L_vstride');  a.w32(320 - 8)
    a.label('L_vfont');    a.w32(a.here() + 8 + version * 64)
    a.label('L_font');     a.w32(a.here() + 4)
    a.resolve()
    return bytes(a.buf) + font_pixel_bytes()

def build_slave():
    # Literals are kept on their own 16-byte-aligned lines (align(16) either
    # side of each w32) purely as clean authoring -- not a bug fix. The real
    # cause of the earlier "slave runs once then hangs at BIOS 0x1C4" was the
    # COMM0 collision documented at the top of this file, not cache-line
    # content; literal isolation was tested and changed nothing.
    a = Asm(SDRAM + 0x1010)
    a.label('sentry')
    # mask interrupts (matches the master's own IMASK=15 at entry) -- harmless
    # precaution for a slave that now runs a long-lived poll loop.
    a.movl_pc('L_ssr', 6)
    a.ldc_sr(6)                               # IMASK=15
    # tell the master we've cleared the BIOS handshake and are about to poll
    a.movl_pc('L_sready', 2)
    a.movl_pc('L_srtok', 0)
    a.movws(0, 2)                             # READY_PORT = READY_TOK
    a.movl_pc('L_sphase', 1)                  # r1 = PHASE_PORT
    a.label('poll')
    a.movwl(1, 0)                             # r0 = phase
    for i in range(N_PHASES):
        a.cmpeq_i_r0(i)
        a.bt(f'p{i}')
    a.bra('poll'); a.nop()

    a.align(16)
    a.label('L_ssr');    a.w32(0x000000F0)
    a.label('L_sready');  a.w32(READY_PORT)
    a.label('L_srtok');   a.w32(READY_TOK)
    a.label('L_sphase');  a.w32(PHASE_PORT)
    a.align(16)

    # phase 0: near, uncached READ at region(0)+0 (== master's own phase-0 base)
    a.label('p0')
    a.movl_pc('L_s0', 2); a.movll(2, 3)
    a.bra('poll'); a.nop()
    a.align(16)
    a.label('L_s0'); a.w32(region(0) + UNCACHED)
    a.align(16)

    # phase 1: near+2K, uncached READ (same region as master's phase-1 base,
    # offset far enough to plausibly land in a different DRAM row than word 0)
    a.label('p1')
    a.movl_pc('L_s1', 2); a.movll(2, 3)
    a.bra('poll'); a.nop()
    a.align(16)
    a.label('L_s1'); a.w32(region(1) + 0x800 + UNCACHED)
    a.align(16)

    # phase 2: far (+128KB), uncached READ -- unambiguously different row/bank
    a.label('p2')
    a.movl_pc('L_s2', 2); a.movll(2, 3)
    a.bra('poll'); a.nop()
    a.align(16)
    a.label('L_s2'); a.w32(region(2) + 0x20000 + UNCACHED)
    a.align(16)

    # phase 3: near, uncached WRITE at the SAME address phase 0 read
    a.label('p3')
    a.movl_pc('L_s3', 2); a.movi(0x11, 4); a.movls(4, 2)
    a.bra('poll'); a.nop()
    a.align(16)
    a.label('L_s3'); a.w32(region(3) + UNCACHED)
    a.align(16)

    # phase 4: near, CACHED read of a fixed address -- 1st access fills, every
    # access after is a cache HIT (near-zero real external-bus traffic)
    a.label('p4')
    a.movl_pc('L_s4', 2); a.movll(2, 3)
    a.bra('poll'); a.nop()
    a.align(16)
    a.label('L_s4'); a.w32(region(4))          # P1 cached alias, no offset
    a.align(16)

    # phase 5: cross-device -- uncached READ from ROM instead of SDRAM
    a.label('p5')
    a.movl_pc('L_s5', 2); a.movll(2, 3)
    a.bra('poll'); a.nop()
    a.align(16)
    a.label('L_s5'); a.w32(ROM_TARGET)
    a.align(16)

    # phase 6: parked -- true zero-traffic baseline, never returns to poll
    a.label('p6')
    a.label('sparked')
    a.bra('sparked'); a.nop()

    a.resolve()
    return bytes(a.buf)

def build_rom(out, version=7):
    rom = bytearray(0x8000)
    rom[0:4] = struct.pack('>I', 0x01000000)
    rom[4:8] = struct.pack('>I', 0x3F0)
    for v in range(2, 64):
        rom[v*4:v*4+4] = struct.pack('>I', 0x3F0)

    rom[0x100:0x110] = b'SEGA GENESIS    '
    rom[0x110:0x120] = b'(C)EMUS 2026.JUL'
    rom[0x120:0x150] = b'SH2 ARBIT PROBE'.ljust(0x30)
    rom[0x150:0x180] = b'SH2 ARBIT PROBE'.ljust(0x30)
    rom[0x180:0x18E] = b'GM 00000000-00'
    rom[0x190:0x1A0] = b'J               '
    rom[0x1A0:0x1A8] = struct.pack('>II', 0, 0x7FFF)
    rom[0x1A8:0x1B0] = struct.pack('>II', 0xFF0000, 0xFFFFFF)
    rom[0x1F0:0x1F3] = b'JUE'

    rom[0x3C0:0x3D0] = b'MARS CHECK MODE '[:16]
    rom[0x3D0:0x3D4] = struct.pack('>I', 0)
    rom[0x3D4:0x3D8] = struct.pack('>I', 0x840)
    rom[0x3D8:0x3DC] = struct.pack('>I', 0x1000)
    rom[0x3DC:0x3E0] = struct.pack('>I', 0x800)   # slave program is bigger than v5/v6's stub
    rom[0x3E0:0x3E4] = struct.pack('>I', ROM_BASE + MASTER_OFF)
    rom[0x3E4:0x3E8] = struct.pack('>I', SDRAM + 0x1010)
    rom[0x3E8:0x3F0] = struct.pack('>II', 0, 0)

    mbios = open(os.path.expanduser(
        '~/Documents/emu/bios/32x/32X - Master BIOS.bin'), 'rb').read()
    rom[0x400:0x800] = mbios[0x36C:0x76C]
    rom[0x3F0:0x400] = bytes.fromhex(
        '287CFFFFFFC0'
        '23FC0000000000A15128')
    rom[0x800:0x802] = bytes.fromhex('60FE')

    # The BIOS copies from ROM 0x840 -> SDRAM 0x1000 and the slave VECTOR is
    # SDRAM 0x1010, so the entry must physically land at 0x1010 = ROM 0x850
    # (0x840 + 0x10). build_slave() is assembled with org SDRAM+0x1010, so its
    # byte 0 (sentry) must go at ROM 0x850, NOT 0x840 -- placing it at 0x840
    # shifts everything down 0x10 and the CPU starts executing 8 instructions
    # into the code (confirmed by trace: it landed on `bt p0` instead of the
    # entry). ROM 0x840-0x850 (-> SDRAM 0x1000-0x1010) is reserved filler,
    # never executed, matching the v5/v6 stub layout.
    slave = build_slave()
    assert len(slave) <= 0x800 - 0x10, f'slave program {len(slave)}B exceeds budget'
    rom[0x850:0x850+len(slave)] = slave

    master = build_master(version)
    rom[MASTER_OFF:MASTER_OFF+len(master)] = master

    open(out, 'wb').write(rom)
    print(f'wrote {out}: {len(rom)} bytes, master {len(master)}B, slave {len(slave)}B')

if __name__ == '__main__':
    out = sys.argv[1] if len(sys.argv) > 1 else 'sh2timing_v7.32x'
    build_rom(out)
