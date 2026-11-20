#!/usr/bin/env python3
"""Build sh2timing_v9.32x: write-contention shape + register-read pipelining
+ FIFO-depth probes.

v7/v8 established the architecture (one shared SH2-side bus, flat 4-MCLK
handoff, posting decouples writers, 68K isolated) but left two quantitative
holes that current data cannot disambiguate:

  * v7 p3: a slave WRITE hammer costs the master +8.16 cyc/iter, ~4x what the
    model produces -- and it is ONE data point (uncached longword, fixed
    address, one write per ~20-cycle poll loop). Any mechanism tuned against
    a single point is a curve-fit. Rows 6-9 turn it into a CURVE: write width
    (long/word), address pattern (fixed/walking), and rate (tight timed burst
    with NO poll traffic vs spaced writes), all against the same fixed master
    probe.
  * back-to-back register reads: does the adapter pipeline same-core
    consecutive comm reads (model now says yes; v8 p4's residual is
    ambiguous)? Rows 0-2 measure 2-per-loop and 4-per-loop against spaced,
    single-CPU, no slave noise.
  * FB write FIFO depth: inferred 4 from v4-era notes + v8 behavior. Row 3
    (burst-8 + drain gap) vs row 4 (burst-2 + same gap) reads the depth
    boundary directly; row 5 is the same probe against SDRAM's depth-1
    buffer as a control.

Row map (all drawn as one column):
   0  2 back-to-back comm reads /iter          (1024 iters)
   1  4 back-to-back comm reads /iter          (1024)
   2  1 comm read + 8-nop gap /iter            (1024)
   3  8-write FB burst + long gap /iter        (256)
   4  2-write FB burst + same gap /iter        (256)
   5  4-write SDRAM burst + gap /iter          (256)
   6  SDRAM probe / slave TIGHT LONG writes, fixed addr   (timed 4096-write
   7  SDRAM probe / slave TIGHT WORD writes, fixed addr    bursts, NO poll
   8  SDRAM probe / slave TIGHT LONG writes, walking +16   inside the burst)
   9  SDRAM probe / slave SPACED long writes (~16-cyc gaps)
  10  SDRAM probe / slave poll-only baseline
  11  SDRAM probe / slave TERMINAL PARK (quiet baseline)

Sequencing: rows 0-5 need a SILENT slave (no poll traffic), but the slave
must come back for 6-11. Phase 0 sends the slave into a ~128K-cycle timed
silent countdown; when it resumes polling it posts READY2 (0xA5A5) on COMM7
and the master (which ran rows 0-5 inside the window) waits for that token
before driving phases 6-11 normally. Harness otherwise = v8 (COMM6 phase
signal, COMM7 ready, slave at ROM 0x850 for the 0x1010 vector, IMASK, 68K
parked in work RAM, isolated literal lines).
"""
import struct, sys, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from build_rom import (Asm, font_pixel_bytes, emit_read_frc, emit_timed_test,
                        ROM_BASE, SDRAM, STACK_TOP, FRT_BASE, CCR_ADDR,
                        SYSREG, VDP_MODE, VDP_FBCTL, PALETTE, FRAMEBUF)

MASTER_OFF = 0x1000
RESULTS    = SDRAM + 0x2000
PHASE_PORT = SYSREG + 0x2C              # COMM6
READY_PORT = SYSREG + 0x2E              # COMM7
READY_TOK  = 0x5A5A
READY2_TOK = 0xA5A5
UNCACHED   = 0x20000000

COMM_TGT   = SYSREG + 0x20              # COMM0, read-only use
FB_TGT     = FRAMEBUF + 0x1E000
SD_TGT     = (SDRAM + 0x3C000) | UNCACHED       # master row-5 burst target
SLAVE_FIX  = (SDRAM + 0x3A000) | UNCACHED       # slave fixed-address writes
SLAVE_WALK = (SDRAM + 0x28000) | UNCACHED       # slave walking writes, 64KB span
def region(k): return SDRAM + 0x10000 + k * 0x4000   # probe regions, phases 6-11

def build_master(version):
    a = Asm(ROM_BASE + MASTER_OFF)
    a.label('entry')
    a.movl_pc('L_stack', 15)
    a.movl_pc('L_sr', 1)
    a.ldc_sr(1)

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
    a.movl_pc('L_phase', 6)                   # r6 = PHASE_PORT

    # wait for slave READY, then send it into its silent window (phase 0)
    a.movl_pc('L_ready', 10)
    a.movl_pc('L_rtok', 9)
    a.movl_pc('L_wtimeout', 8)
    a.label('waitslave')
    a.movwl(10, 0)
    a.extuw(0, 0)
    a.cmpeq(9, 0)
    a.bt('slaveready')
    a.dt(8)
    a.bf('waitslave')
    a.label('slaveready')
    a.movi(0, 5)
    a.movws(5, 6)                             # phase 0: go silent
    a.movi(96, 0)
    a.label('sil')
    a.dt(0)
    a.bf('sil')

    a.bra('rows'); a.nop()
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
    a.label('L_rtok2');    a.w32(READY2_TOK)
    a.label('L_wtimeout'); a.w32(0x100000)
    a.label('rows')

    # ---- rows 0-2: register-read pipelining (slave silent) ----
    a.movl_pc('L_comm', 1)
    emit_timed_test(a, 0, lambda s: (s.movwl(1, 2), s.movwl(1, 3)), iters=1024)
    emit_timed_test(a, 1, lambda s: (s.movwl(1, 2), s.movwl(1, 3),
                                     s.movwl(1, 10), s.movwl(1, 11)), iters=1024)
    def spaced_body(s):
        s.movwl(1, 2)
        for _ in range(8): s.nop()
    emit_timed_test(a, 2, spaced_body, iters=1024)

    # ---- rows 3-4: FB FIFO depth (burst + drain gap) ----
    a.movl_pc('L_fbt', 2)
    a.movi(0x11, 5)
    def fb_burst(n, idx):
        def body(s):
            for _ in range(n):
                s.movws(5, 2); s.addi(2, 2)
            s.movi(32, 3)
            s.label(f'g{idx}')
            s.dt(3)
            s.bf(f'g{idx}')
        return body
    emit_timed_test(a, 3, fb_burst(8, 3), iters=256)
    a.movl_pc('L_fbt', 2)
    emit_timed_test(a, 4, fb_burst(2, 4), iters=256)

    # ---- row 5: SDRAM burst-4 + gap (depth-1 buffer control) ----
    a.movl_pc('L_sdt', 2)
    def sd_burst(s):
        for _ in range(4):
            s.movws(5, 2); s.addi(2, 2)
        s.movi(16, 3)
        s.label('g5')
        s.dt(3)
        s.bf('g5')
    emit_timed_test(a, 5, sd_burst, iters=256)

    a.bra('w2'); a.nop()
    a.align_data(4)
    a.label('L_comm');     a.w32(COMM_TGT)
    a.label('L_fbt');      a.w32(FB_TGT)
    a.label('L_sdt');      a.w32(SD_TGT)
    a.label('w2')

    # wait for the slave to come back from its silent window
    a.movl_pc('L_readyb', 10)
    a.movl_pc('L_rtok2b', 9)
    a.movl_pc('L_wtimeb', 8)
    a.label('wait2')
    a.movwl(10, 0)
    a.extuw(0, 0)
    a.cmpeq(9, 0)
    a.bt('resumed')
    a.dt(8)
    a.bf('wait2')
    a.label('resumed')

    a.bra('cont'); a.nop()
    a.align_data(4)
    a.label('L_readyb');  a.w32(READY_PORT)
    a.label('L_rtok2b');  a.w32(READY2_TOK)
    a.label('L_wtimeb');  a.w32(0x100000)
    a.label('cont')

    # ---- phases 6-11: SDRAM probe vs slave write patterns ----
    a.movi(16, 12)
    for i in range(6, 12):
        a.movi(i, 5)
        a.movws(5, 6)
        a.movi(96, 0)
        a.label(f'settle{i}')
        a.dt(0)
        a.bf(f'settle{i}')
        a.movl_pc(f'L_pq{i}', 1)
        emit_timed_test(a, i, lambda s: (s.movll(1, 2), s.add(12, 1)), iters=1024)

    a.bra('display'); a.nop()
    a.align_data(4)
    for i in range(6, 12):
        a.label(f'L_pq{i}'); a.w32(region(i - 6))
    # NOTE: L_pp* pool above is unused (kept for reach margin); L_pq* is live.

    # ---- display: single column of 12 ----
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
    a.movi(12, 10)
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
    a.label('L_col0');     a.w32(FRAMEBUF + 0x200 + 20 * 320 + 100)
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
    a = Asm(SDRAM + 0x1010)
    a.label('sentry')
    a.movl_pc('L_ssr', 6)
    a.ldc_sr(6)                               # IMASK=15
    a.movl_pc('L_sready', 2)
    a.movl_pc('L_srtok', 0)
    a.movws(0, 2)                             # READY
    a.movl_pc('L_sphase', 1)
    # Entry poll: ONLY phase 0 (go silent) is live here. The master holds phase
    # 0 for the whole rows-0-5 window, so the silent handler must NOT come back
    # to this loop -- it would re-read 0 and re-enter the countdown forever,
    # sampling the phase only once per window and staying silent through
    # phases 6-11 (observed: rows 6-11 all read the parked baseline).
    a.label('poll1')
    a.movwl(1, 0)
    a.cmpeq_i_r0(0)
    a.bt('hsilent')
    a.bra('poll1'); a.nop()

    # Post-silence poll: phase 0 is dead here; 10 (poll-only) falls through to
    # the loop, which IS its intended behavior.
    a.label('poll')
    a.movwl(1, 0)
    dispatch = {6: 'hwl', 7: 'hww', 8: 'hwalk', 9: 'hspace', 11: 'tpark'}
    for i in (6, 7, 8, 9, 11):
        a.cmpeq_i_r0(i)
        a.bt(dispatch[i])   # bt is +-127 words; 11 goes via a nearby trampoline
    a.bra('poll'); a.nop()
    a.label('tpark')
    a.bra('hpark'); a.nop()

    a.align(16)
    a.label('L_ssr');    a.w32(0x000000F0)
    a.label('L_sready'); a.w32(READY_PORT)
    a.label('L_srtok');  a.w32(READY_TOK)
    a.label('L_srtok2'); a.w32(READY2_TOK)
    a.label('L_sphase'); a.w32(PHASE_PORT)
    a.align(16)

    # phase 0: ~128K-cycle silent countdown, then post READY2 and resume
    a.label('hsilent')
    a.movi(1, 5); a.shll8(5); a.shll8(5)      # 65536 iterations
    a.label('sw')
    a.dt(5)
    a.bf('sw')
    a.movl_pc('L_sready2', 2)
    a.movl_pc('L_srtok2b', 0)
    a.movws(0, 2)                             # READY2
    a.bra('poll'); a.nop()
    a.align(16)
    a.label('L_sready2');  a.w32(READY_PORT)
    a.label('L_srtok2b');  a.w32(READY2_TOK)
    a.align(16)

    # timed write bursts: 4096 writes with no poll inside, then re-poll.
    # 4096 x (2-4 cyc) comfortably covers the master's ~25K-cycle window.
    def burst(name, tgt_lbl, body_ops, extra=None):
        a.label(name)
        a.movl_pc(tgt_lbl, 2)
        a.movi(0x11, 4)
        # Burst length must be << the master's row window (1024 iters ~= 17K
        # cyc) or the slave runs one phase's burst straight through the NEXT
        # rows: at 4096 the spaced burst (~100K cyc) contaminated rows 10-11
        # (parked read 17520 instead of the known-good 16528). 1024 tight
        # writes ~= 2-3K cyc -> re-polls ~5x per row, phase tracking is tight,
        # and one poll per 1024 writes is negligible traffic.
        a.movi(4, 5); a.shll8(5)              # 1024
        a.label(f'{name}l')
        body_ops()
        a.dt(5)
        a.bf(f'{name}l')
        a.bra('poll'); a.nop()

    burst('hwl', 'L_hfix', lambda: a.movls(4, 2))
    a.align(16)
    a.label('L_hfix'); a.w32(SLAVE_FIX)
    a.align(16)

    burst('hww', 'L_hfixw', lambda: a.movws(4, 2))
    a.align(16)
    a.label('L_hfixw'); a.w32(SLAVE_FIX)
    a.align(16)

    burst('hwalk', 'L_hwalk', lambda: (a.movls(4, 2), a.addi(16, 2)))
    a.align(16)
    a.label('L_hwalk'); a.w32(SLAVE_WALK)
    a.align(16)

    # spaced writes: one write + ~16-cycle delay per iteration
    a.label('hspace')
    a.movl_pc('L_hfix2', 2)
    a.movi(0x11, 4)
    a.movi(64, 5)                             # 64 x (write + ~24-cyc gap) ~= 1.5K cyc
    a.label('hsl')
    a.movls(4, 2)
    a.movi(8, 3)
    a.label('hsd')
    a.dt(3)
    a.bf('hsd')
    a.dt(5)
    a.bf('hsl')
    a.bra('poll'); a.nop()
    a.align(16)
    a.label('L_hfix2'); a.w32(SLAVE_FIX)
    a.align(16)

    a.label('hpark')
    a.bra('hpark'); a.nop()

    a.resolve()
    return bytes(a.buf)

def build_rom(out, version=9):
    rom = bytearray(0x8000)
    rom[0:4] = struct.pack('>I', 0x01000000)
    rom[4:8] = struct.pack('>I', 0x3F0)
    for v in range(2, 64):
        rom[v*4:v*4+4] = struct.pack('>I', 0x3F0)

    rom[0x100:0x110] = b'SEGA GENESIS    '
    rom[0x110:0x120] = b'(C)EMUS 2026.JUL'
    rom[0x120:0x150] = b'SH2 WRITE SHAPE'.ljust(0x30)
    rom[0x150:0x180] = b'SH2 WRITE SHAPE'.ljust(0x30)
    rom[0x180:0x18E] = b'GM 00000000-00'
    rom[0x190:0x1A0] = b'J               '
    rom[0x1A0:0x1A8] = struct.pack('>II', 0, 0x7FFF)
    rom[0x1A8:0x1B0] = struct.pack('>II', 0xFF0000, 0xFFFFFF)
    rom[0x1F0:0x1F3] = b'JUE'

    rom[0x3C0:0x3D0] = b'MARS CHECK MODE '[:16]
    rom[0x3D0:0x3D4] = struct.pack('>I', 0)
    rom[0x3D4:0x3D8] = struct.pack('>I', 0x840)
    rom[0x3D8:0x3DC] = struct.pack('>I', 0x1000)
    rom[0x3DC:0x3E0] = struct.pack('>I', 0x800)
    rom[0x3E0:0x3E4] = struct.pack('>I', ROM_BASE + MASTER_OFF)
    rom[0x3E4:0x3E8] = struct.pack('>I', SDRAM + 0x1010)
    rom[0x3E8:0x3F0] = struct.pack('>II', 0, 0)

    mbios = open(os.path.expanduser(
        '~/Documents/emu/bios/32x/32X - Master BIOS.bin'), 'rb').read()
    rom[0x400:0x800] = mbios[0x36C:0x76C]
    rom[0x3F0:0x400] = bytes.fromhex(
        '287CFFFFFFC0'
        '23FC0000000000A15128')

    # 68K parks in work RAM (v8 bootstrap, no poll/hammer program needed here)
    boot68 = bytearray()
    boot68 += bytes.fromhex('41F900FF0000')                  # lea $FF0000.l,a0
    boot68 += struct.pack('>HH', 0x30BC, 0x60FE)             # move.w #$60FE,(a0)
    boot68 += bytes.fromhex('4ED0')                          # jmp (a0)
    rom[0x800:0x800+len(boot68)] = boot68

    slave = build_slave()
    assert len(slave) <= 0x800 - 0x10, f'slave program {len(slave)}B exceeds budget'
    rom[0x850:0x850+len(slave)] = slave

    master = build_master(version)
    rom[MASTER_OFF:MASTER_OFF+len(master)] = master

    open(out, 'wb').write(rom)
    print(f'wrote {out}: {len(rom)} bytes, master {len(master)}B, slave {len(slave)}B')

if __name__ == '__main__':
    out = sys.argv[1] if len(sys.argv) > 1 else 'sh2timing_v9.32x'
    build_rom(out)
