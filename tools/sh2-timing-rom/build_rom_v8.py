#!/usr/bin/env python3
"""Build sh2timing_v8.32x: bus-domain + 68K-contention probe.

Follow-up to v7 (which established: contention is FLAT per ownership change --
near/+2K/+128K slave hammers cost the peer identically; writes hammer harder
than reads; comm polling alone costs +1.6 cyc/iter). v8 answers what v7
couldn't:

  * cross-device: does slave ROM traffic contend with master SDRAM access?
    (v7's p5 accidentally tested a cached read -- missing +UNCACHED -- and
    duplicated the cache-hit control exactly, on hardware and emulator both)
  * bus domains: is the framebuffer a separate arbitration domain from SDRAM?
    Probed BOTH directions: FB-probe vs SDRAM-hammer and SDRAM-probe vs
    FB-hammer, plus FB-vs-FB for the maximum-contention reference.
  * comm sizing: tight comm-read and comm-write hammers (v7's poll was diluted
    by dispatch overhead).
  * 68K as third master: the 68K parks in WORK RAM here (unlike v5-v7, which
    parked it in a cart-ROM bra-self loop -- its fetch traffic was background
    noise in every prior ROM-probe measurement). Two phases wake it to hammer
    comm ports and cart ROM while an SH2 probes.

Phase table (probe = what the master times, 1024 iters of the same body shape;
activity = what runs underneath):

   #  probe   activity                    isolates
   0  SDRAM   slave polls only            poll baseline (v7 p4 re-anchor)
   1  SDRAM   slave uncached-ROM reads    cross-device ROM->SDRAM
   2  SDRAM   slave FB writes             FB->SDRAM domain leak
   3  SDRAM   slave FB reads              FB->SDRAM, read flavor
   4  SDRAM   slave comm reads (tight)    COMM_OCC read sizing
   5  SDRAM   slave comm writes (tight)   COMM_OCC write sizing
   6  FB      slave polls only            FB-probe poll baseline
   7  FB      slave SDRAM reads           SDRAM->FB domain leak (reverse)
   8  FB      slave FB writes             FB-vs-FB max contention
   9  ROM     slave polls only            ROM-probe poll baseline
  10  ROM     slave uncached-ROM reads    ROM-vs-ROM
  11  ROM     slave SDRAM reads           SDRAM->ROM cross-device (reverse)
  12  SDRAM   slave TERMINAL PARK         true quiet baseline
  13  FB      (slave parked)              FB quiet baseline
  14  ROM     (slave parked)              ROM quiet baseline
  15  SDRAM   68K comm-read bursts        68K->SH2 comm-side contention
  16  ROM     68K cart-ROM bursts         68K->SH2 ROM contention (jsgroth's
                                          8->18 cyc/word claim, measured)

Reading: 1 vs 12 = cross-device (should be ~12-level if ROM is a separate
bus); 2/3 vs 12 and 7 vs 13 = FB-domain separation both directions; 8 vs 13 =
FB self-contention scale; 15 vs 12 and 16 vs 14 = the 68K's reach into each
bus. Phases 0-11 carry the slave's poll traffic; 12-16 are poll-free (slave
parks for good at phase 12; the 68K polls with a ~800-iteration delay loop
between reads, negligible duty until its own phases).

Harness identical to v7 (BIOS boot block, FRT/8 timing, COMM6 phase signal,
COMM7 ready token, slave assembled for SDRAM 0x1010 and placed at ROM 0x850,
isolated literal lines, IMASK=15 both cores). 68K bootstrap: copies its
poll/hammer program from cart 0x7C00 to work RAM $FF0000 and jumps there, so
the cart bus is quiet during all non-68K phases.
"""
import struct, sys, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from build_rom import (Asm, font_pixel_bytes, emit_read_frc, emit_timed_test,
                        ROM_BASE, SDRAM, STACK_TOP, FRT_BASE, CCR_ADDR,
                        SYSREG, VDP_MODE, VDP_FBCTL, PALETTE, FRAMEBUF)

MASTER_OFF = 0x1000
RESULTS    = SDRAM + 0x2000
N_PHASES   = 17
PHASE_PORT = SYSREG + 0x2C              # COMM6 (BIOSes use only COMM0/2/4)
READY_PORT = SYSREG + 0x2E              # COMM7
READY_TOK  = 0x5A5A
UNCACHED   = 0x20000000

# SDRAM-probe phases each get a fresh 16KB cold-miss region
SDRAM_PHASES = {0: 0, 1: 1, 2: 2, 3: 3, 4: 4, 5: 5, 12: 6, 15: 7}
def region(k): return SDRAM + 0x10000 + k * 0x4000
# FB-probe phases write 2KB each, spaced 4KB, past the visible area (0x11A00)
FB_PHASES = {6: 0, 7: 1, 8: 2, 13: 3}
def fb_probe(j): return FRAMEBUF + 0x14000 + j * 0x1000
ROM_PROBE  = (ROM_BASE + 0x6800) | UNCACHED   # fixed address; uncached = every read real

# slave hammer targets
SLAVE_ROM   = (ROM_BASE + 0x6000) | UNCACHED
SLAVE_FBW   = FRAMEBUF + 0x1E000
SLAVE_FBR   = FRAMEBUF + 0x1E800
SLAVE_COMMR = SYSREG + 0x20               # COMM0 (read-only use; holds BIOS leftovers)
SLAVE_COMMW = SYSREG + 0x2A               # COMM5 (no BIOS use, not our signals)
SLAVE_SDRAM = (SDRAM + 0x3C000) | UNCACHED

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
    a.movl_pc('L_phase', 6)                   # r6 = PHASE_PORT for all phases

    # wait (bounded) for the slave's READY token before measuring anything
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
    a.label('phases')

    def signal_and_settle(i):
        a.movi(i, 5)
        a.movws(5, 6)                         # PHASE_PORT = i
        if i >= 15:
            # 68K polls with a ~800-iteration delay loop between comm reads;
            # give it several full poll periods to notice the phase change
            a.movi(0x40, 0); a.shll8(0)       # 0x4000 iterations
        else:
            a.movi(96, 0)
        a.label(f'settle{i}')
        a.dt(0)
        a.bf(f'settle{i}')

    sdram_body = lambda s: (s.movll(1, 2), s.add(12, 1))   # cold-miss stride via r12=16
    rom_body   = sdram_body                                # same shape, r12=0 (fixed addr)
    fb_body    = lambda s: (s.movws(5, 2), s.addi(2, 2))   # r5=data, r2=FB ptr

    def run_phase(i):
        signal_and_settle(i)
        if i in SDRAM_PHASES:
            a.movl_pc(f'L_pp{i}', 1)
            a.movi(16, 12)
            emit_timed_test(a, i, sdram_body, iters=1024)
        elif i in FB_PHASES:
            a.movl_pc(f'L_pp{i}', 2)
            a.movi(0x11, 5)                   # r5 was the phase index; reload data
            emit_timed_test(a, i, fb_body, iters=1024)
        else:                                 # ROM probe
            a.movl_pc(f'L_pp{i}', 1)
            a.movi(0, 12)
            emit_timed_test(a, i, rom_body, iters=1024)

    def pool(tag, phases):
        # movl_pc is forward-only (~1KB reach): each group's literal pool sits
        # AFTER the group's code, referenced forward from within it
        a.bra(f'pp_{tag}'); a.nop()
        a.align_data(4)
        for i in phases:
            if i in SDRAM_PHASES: a.label(f'L_pp{i}'); a.w32(region(SDRAM_PHASES[i]))
            elif i in FB_PHASES:  a.label(f'L_pp{i}'); a.w32(fb_probe(FB_PHASES[i]))
            else:                 a.label(f'L_pp{i}'); a.w32(ROM_PROBE)
        a.label(f'pp_{tag}')

    for i in range(0, 6): run_phase(i)
    pool('g1', [0, 1, 2, 3, 4, 5])
    for i in range(6, 12): run_phase(i)
    pool('g2', [6, 7, 8, 9, 10, 11])
    for i in range(12, 17): run_phase(i)
    pool('g3', [12, 13, 14, 15, 16])

    # ---- display: two columns (rows 0-8, rows 9-16) ----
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
    for col, cnt, suffix in [(0, 9, 'A'), (1, 8, 'B')]:
        a.movl_pc('L_col0' if col == 0 else 'L_col1', 11)
        a.movi(cnt, 10)
        a.label(f'rowloop{suffix}')
        a.movll(12, 4); a.addi(4, 12)
        a.movi(8, 3)
        a.mov(11, 7)
        a.label(f'nibloop{suffix}')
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
        a.label(f'glyphrow{suffix}')
        a.movwp(5, 0); a.movws(0, 6); a.addi(2, 6)
        a.movwp(5, 0); a.movws(0, 6); a.addi(2, 6)
        a.movwp(5, 0); a.movws(0, 6); a.addi(2, 6)
        a.movwp(5, 0); a.movws(0, 6)
        a.movl_pc('L_stride', 0)
        a.add(0, 6)
        a.dt(2); a.bf(f'glyphrow{suffix}')
        a.addi(8, 7)
        a.dt(3); a.bf(f'nibloop{suffix}')
        a.movl_pc('L_rowstride', 0)
        a.add(0, 11)
        a.dt(10); a.bf(f'rowloop{suffix}')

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
    a.label('L_col0');     a.w32(FRAMEBUF + 0x200 + 30 * 320 + 24)
    a.label('L_col1');     a.w32(FRAMEBUF + 0x200 + 30 * 320 + 24 + 152)
    a.label('L_stride');   a.w32(320 - 6)
    a.label('L_rowstride');a.w32(320 * 18)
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
    a.movws(0, 2)                             # READY_PORT = READY_TOK
    a.movl_pc('L_sphase', 1)                  # r1 = PHASE_PORT
    a.label('poll')
    a.movwl(1, 0)                             # r0 = phase
    # phase -> hammer handler (shared handlers; >=13 falls through to re-poll,
    # unreachable anyway -- the slave parks for good at 12)
    dispatch = {0: 'hnone', 1: 'hrom', 2: 'hfbw', 3: 'hfbr', 4: 'hcommr',
                5: 'hcommw', 6: 'hnone', 7: 'hsdram', 8: 'hfbw', 9: 'hnone',
                10: 'hrom', 11: 'hsdram', 12: 'hpark'}
    for i in range(13):
        a.cmpeq_i_r0(i)
        a.bt(dispatch[i])
    a.label('hnone')
    a.bra('poll'); a.nop()

    a.align(16)
    a.label('L_ssr');    a.w32(0x000000F0)
    a.label('L_sready'); a.w32(READY_PORT)
    a.label('L_srtok');  a.w32(READY_TOK)
    a.label('L_sphase'); a.w32(PHASE_PORT)
    a.align(16)

    a.label('hrom')
    a.movl_pc('L_hrom', 2); a.movll(2, 3)
    a.bra('poll'); a.nop()
    a.align(16)
    a.label('L_hrom'); a.w32(SLAVE_ROM)
    a.align(16)

    a.label('hfbw')
    a.movl_pc('L_hfbw', 2); a.movi(0x11, 4); a.movws(4, 2)
    a.bra('poll'); a.nop()
    a.align(16)
    a.label('L_hfbw'); a.w32(SLAVE_FBW)
    a.align(16)

    a.label('hfbr')
    a.movl_pc('L_hfbr', 2); a.movll(2, 3)
    a.bra('poll'); a.nop()
    a.align(16)
    a.label('L_hfbr'); a.w32(SLAVE_FBR)
    a.align(16)

    a.label('hcommr')
    a.movl_pc('L_hcommr', 2); a.movwl(2, 3)
    a.bra('poll'); a.nop()
    a.align(16)
    a.label('L_hcommr'); a.w32(SLAVE_COMMR)
    a.align(16)

    a.label('hcommw')
    a.movl_pc('L_hcommw', 2); a.movi(0x22, 4); a.movws(4, 2)
    a.bra('poll'); a.nop()
    a.align(16)
    a.label('L_hcommw'); a.w32(SLAVE_COMMW)
    a.align(16)

    a.label('hsdram')
    a.movl_pc('L_hsdram', 2); a.movll(2, 3)
    a.bra('poll'); a.nop()
    a.align(16)
    a.label('L_hsdram'); a.w32(SLAVE_SDRAM)
    a.align(16)

    a.label('hpark')
    a.bra('hpark'); a.nop()

    a.resolve()
    return bytes(a.buf)

def asm68k():
    """Two-pass mini-assembler for the 68K poll/hammer program (runs at
    $FF0000). Word-form branches only; disp is relative to opcode addr + 2."""
    COMM6 = 0xA1512C
    COMM0 = 0xA15120
    CART  = 0x880100
    words = []       # (kind, payload): 'w' literal word, 'b' (opcode, label)
    labels = {}
    def w(v): words.append(('w', v))
    def branch(op, lbl): words.append(('b', (op, lbl)))
    def label(n): labels[n] = len(words) * 2

    label('poll')
    w(0x3039); w(COMM6 >> 16); w(COMM6 & 0xFFFF)   # move.w COMM6.l,d0
    w(0x0C40); w(15)                                # cmpi.w #15,d0
    branch(0x6700, 'hamC'); w(0)                    # beq.w hamC
    w(0x0C40); w(16)                                # cmpi.w #16,d0
    branch(0x6700, 'hamR'); w(0)                    # beq.w hamR
    w(0x343C); w(800)                               # move.w #800,d2
    label('dly')
    branch(0x51CA, 'dly'); w(0)                     # dbra d2,dly
    branch(0x6000, 'poll'); w(0)                    # bra.w poll
    label('hamC')
    w(0x343C); w(63)                                # move.w #63,d2
    label('hc1')
    w(0x3239); w(COMM0 >> 16); w(COMM0 & 0xFFFF)    # move.w COMM0.l,d1
    branch(0x51CA, 'hc1'); w(0)                     # dbra d2,hc1
    branch(0x6000, 'poll'); w(0)                    # bra.w poll
    label('hamR')
    w(0x343C); w(63)
    label('hr1')
    w(0x3239); w(CART >> 16); w(CART & 0xFFFF)      # move.w $880100.l,d1
    branch(0x51CA, 'hr1'); w(0)                     # dbra d2,hr1
    branch(0x6000, 'poll'); w(0)                    # bra.w poll

    out = bytearray()
    for i, (kind, payload) in enumerate(words):
        if kind == 'w':
            out += struct.pack('>H', payload & 0xFFFF)
        else:
            op, lbl = payload
            if lbl is None:                          # disp slot, patched below
                out += struct.pack('>H', 0)
            else:
                out += struct.pack('>H', op)
    # second pass: fill each branch's disp word (target - (opcode_addr + 2))
    for i, (kind, payload) in enumerate(words):
        if kind == 'b':
            op, lbl = payload
            disp = labels[lbl] - (i * 2 + 2)
            struct.pack_into('>h', out, (i + 1) * 2, disp)
    return bytes(out)

def build_rom(out, version=8):
    rom = bytearray(0x8000)
    rom[0:4] = struct.pack('>I', 0x01000000)
    rom[4:8] = struct.pack('>I', 0x3F0)
    for v in range(2, 64):
        rom[v*4:v*4+4] = struct.pack('>I', 0x3F0)

    rom[0x100:0x110] = b'SEGA GENESIS    '
    rom[0x110:0x120] = b'(C)EMUS 2026.JUL'
    rom[0x120:0x150] = b'SH2 BUS DOMAINS'.ljust(0x30)
    rom[0x150:0x180] = b'SH2 BUS DOMAINS'.ljust(0x30)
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

    # 68K: copy the poll/hammer program from cart 0x7C00 to $FF0000 and jump
    # there, leaving the cart bus quiet outside its own phases
    prog68 = asm68k()
    assert len(prog68) <= 0x200, f'68K program {len(prog68)}B too big'
    assert len(prog68) // 2 - 1 <= 127, '68K copy count exceeds moveq range'
    rom[0x7C00:0x7C00+len(prog68)] = prog68
    boot68 = bytearray()
    boot68 += bytes.fromhex('41F900FF0000')                  # lea $FF0000.l,a0
    boot68 += struct.pack('>HH', 0x43FA, 0x7C00 - 0x808)     # lea (prog,pc),a1
    boot68 += struct.pack('>H', 0x7000 | (len(prog68)//2 - 1))  # moveq #n-1,d0
    boot68 += bytes.fromhex('30D9')                          # move.w (a1)+,(a0)+
    boot68 += struct.pack('>Hh', 0x51C8, -4)                 # dbra d0,cpy
    boot68 += bytes.fromhex('4EF900FF0000')                  # jmp $FF0000.l
    rom[0x800:0x800+len(boot68)] = boot68

    # slave: assembled for SDRAM 0x1010; BIOS copies ROM 0x840 -> SDRAM 0x1000,
    # so byte 0 must sit at ROM 0x850 (see v7's org-skid bug)
    slave = build_slave()
    assert len(slave) <= 0x800 - 0x10, f'slave program {len(slave)}B exceeds budget'
    rom[0x850:0x850+len(slave)] = slave

    master = build_master(version)
    rom[MASTER_OFF:MASTER_OFF+len(master)] = master

    open(out, 'wb').write(rom)
    print(f'wrote {out}: {len(rom)} bytes, master {len(master)}B, slave {len(slave)}B, 68K {len(prog68)}B')

if __name__ == '__main__':
    out = sys.argv[1] if len(sys.argv) > 1 else 'sh2timing_v8.32x'
    build_rom(out)
