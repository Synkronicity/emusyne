#!/usr/bin/env python3
"""Build sh2timing.32x: SH-2 pipeline-timing test ROM for real-32X validation.

Measures cycles/iteration of paired loops that differ only in a data
dependency, isolating: load-use interlock, store-data/address-use exemptions,
multiplier busy, and DIVU latency. Methodology: master SH2 times 1024
iterations of each loop with the FRT at /8, stores raw cycle counts to SDRAM,
then draws them as hex rows on the 32X framebuffer. Photograph the screen and
diff paired rows.

Boot skeleton follows the layout the 32X BIOS expects (studied from the
Mars Check Program header contract): "MARS CHECK MODE" module name, BIOS
copies the slave stub to SDRAM, master starts XIP from cached ROM, 68K parks.

Rows (top to bottom), cycles per 1024 iterations, loop overhead dt+bf included:
   0 nop;nop                    baseline
   1 mov.l @r1,r2 ; add #1,r3   load + independent
   2 mov.l @r1,r2 ; add #1,r2   load + use            (row2-row1 = interlock)
   3 mov.l @r1,r2 ; mov.l r2,@r4  load + store-data   (exempt?)
   4 mov.l @r1,r2 ; mov.l @r2,r3  load + address-use  (exempt?)
   5 muls.w r5,r6 ; add #1,r3   mul + independent
   6 muls.w r5,r6 ; sts macl,r2 mul + result read     (row6-row5 = MAC wait)
   7 muls.w r5,r6 ; muls.w      back-to-back word mul (multiplier busy)
   8 mul.l r5,r6 ; sts macl,r2  long mul + result read
   9 mul.l r5,r6 ; mul.l        back-to-back long mul
  10 dmuls.l r5,r6 ; dmuls.l    back-to-back 64-bit mul
  11 div32 start ; read DVDNTL  DIVU latency (~39 + overhead)
  12 cold-miss load + independent  (stride 16 through untouched SDRAM)
  13 cold-miss load + use          (row13-row12 = miss consumer penalty)
  14 ifetch-miss chain, 8 passes of 512 cold lines: discriminates
     critical-word-last (~15 cyc/line, missed word arrives last so the
     fetch waits the whole burst) from early restart (~9 cyc/line)
  15 mac.w pair (hot line)       16 mac.w isolated  (15-16 = chained MAC)
  17 mac.l pair                  18 mac.l isolated
  19 mac.w ; sts macl            (result read after MAC)
  20 load ; store to loaded addr (store address interlock?)
  21 sparse SDRAM write, stride 16
  22 uncached-SDRAM execution (jsr to nops+rts stub, every fetch uncached)
  23 64 VRAM writes gated into vblank
  24 64 VRAM writes gated into active display (23 vs 24 = scan contention)
  25 copy replica: mov.l @r1+ ; store to FB ; advance
  26 VDP autofill, 1 word: trigger + FEN-poll overhead baseline (64 iters)
  27 VDP autofill, 256 words (64 iters). Per-word slope
     (row27-row26)/255/64 disambiguates the manual's ambiguous fill
     timing: (7+3L) Mclk = 1.29 Sclk/word, (7/3)L Sclk = 2.33, or
     (7+3L) Sclk = 3.0 (emusyne's current model).
  28 FEN refresh duty: 4096 idle polls, raw count of FEN=1 reads.
     Sega doc claims ~40 Sclk refresh per scanline -> expect ~0x70.
  29 FEN refresh period: FRT-timed 64 rising edges; per-scanline
     refresh reads ~64 lines (~0x16E00). NOT a paired row.
  30 32xspd cached-read loop replica (bf/s+cmp/eq control, 256 iters):
     harness/loop-control validation, expect ~11.2 cyc/iter.
  31 32xspd SDRAM->VRAM copy loop replica (4 interleaved load/store
     pairs, 256 iters): calibrates the fill-tail/FB-FIFO overlap that
     drives the benchmark's 1.11x residual.
  32 cold miss + hit word1 of the same line (arrives FIRST in the
     +4-start wrap burst)      33 same but word3 (arrives THIRD).
     33-32 = 2x the per-word arrival spacing; 0 if the line lands
     as a unit (emusyne's current model).
  34 load -> store at distance 2   35 distance 3 (distance 1 = row 3):
     maps the store-after-load overlap curve.

Display: two columns of 18 at 11px pitch, inset 24px/16px for CRT
overscan; column A = rows 0-17, column B = rows 18-35.

v3: the master claims FM at entry -- real hardware (and BlastEm) stall
SH2 VDP/framebuffer access without FM ownership, which blanked v2
before any test ran; permissive emulators didn't catch it. The
vblank/active gates also carry timeouts so no misread can hang the ROM.

Boot: cart 0x400-0x7FF must hold the security/startup block the master
BIOS word-compares against its own 0x36C-0x76C (SQER in COMM0 on
mismatch); extracted from the user's BIOS at build time. The block also
performs the 68K-side 32X startup and exits to cart 0x800.

v1 hardware results (Sony CRT photo, 2026-07-13, rows 0-14): 1870 18D0
1CC0 2120 20C0 18C0 20C8 20C8 30C0 30C8 30C0 B968 4588 49B8 D7B0.
v4 hardware results (Sony CRT photo, 2026-07-14, all 30 rows):
  A: 18C0 18C0 1CC8 2120 20D0 18C0 20C8 20C0 30C8 30C0 30C0 B968 45A8
     49C8 D7A0
  B: 3120 2910 3910 2920 3120 2130 1920 E490 0248 01F0 2FC8 0CF0 CCB0
     008D E458
Findings applied to emusyne from the v4 photo: chained MAC.L +2 and
STS-after-MAC +2 (HZ_MAC_L/HZ_MAC_W), store-after-load +2 with stores
otherwise free (HZ_STORE + posted SDRAM write queue), uncached ifetch =
32-bit/parity-gated, autofill busy (7+3L) Sclk confirmed exact +
intercept latency, FEN refresh = free-running ~913-Sclk period with
~31-Sclk pulse (per-scanline doc claim refuted).
v5/v6 pair (built together; each draws its version digit twice at
top-center so photos cannot be confused): v5 = slave PARKED (cached
self-loop, zero bus traffic); v6 = IDENTICAL master rows but the slave
hammers SDRAM with uncached longword reads forever. Row-by-row
photo deltas v6-v5 = pure cross-CPU bus arbitration cost, which
emusyne does not model at all (its v5 and v6 read identical).

emusyne v5==v6 reference rows (post-7d3cb60; column A = rows 0-17,
column B = rows 18-35):
  A: 18A0 18E0 1CE0 20E0 20E0 18C0 20C0 20C0 30B8 30B8 30C0 B898 4490
     4890 D2C0 3098 2898 3898
  B: 28A0 3098 20A0 18A0 E090 0210 01C8 31C0 0C18 CB48 008C E388 0BB8
     2DE8 4470 4470 20A0 2080
Rows 0-29 match the v4 photo (every single-mechanism row within 0.15
cyc/iter); rows 30-35 are the overlap probes awaiting the v5 photo.
Note row31 vs the 32xspd copy row inside emusyne: 45.9 vs 43.0 cyc/iter
for the same loop shape -- the HW value for row31 disambiguates.
"""
import struct, sys, os

# ---------------------------------------------------------------- assembler
class Asm:
    def __init__(self, org):
        self.org = org
        self.buf = bytearray()
        self.labels = {}
        self.fix = []  # (pos, kind, label)

    def here(self): return self.org + len(self.buf)
    def label(self, name): self.labels[name] = self.here()
    def w16(self, v): self.buf += struct.pack('>H', v & 0xFFFF)
    def w32(self, v): self.buf += struct.pack('>I', v & 0xFFFFFFFF)
    def align(self, n):
        while self.here() % n: self.w16(0x0009)  # nop padding
    def align_data(self, n):
        while self.here() % n: self.buf += b'\x00'

    # register-form ops
    def nop(self):            self.w16(0x0009)
    def mov(self, m, n):      self.w16(0x6003 | n << 8 | m << 4)
    def movi(self, imm, n):   self.w16(0xE000 | n << 8 | (imm & 0xFF))
    def movll(self, m, n):    self.w16(0x6002 | n << 8 | m << 4)   # mov.l @Rm,Rn
    def movls(self, m, n):    self.w16(0x2002 | n << 8 | m << 4)   # mov.l Rm,@Rn
    def movlp(self, m, n):    self.w16(0x6006 | n << 8 | m << 4)   # mov.l @Rm+,Rn
    def movbl(self, m, n):    self.w16(0x6000 | n << 8 | m << 4)   # mov.b @Rm,Rn
    def movws(self, m, n):    self.w16(0x2001 | n << 8 | m << 4)   # mov.w Rm,@Rn
    def movbs(self, m, n):    self.w16(0x2000 | n << 8 | m << 4)   # mov.b Rm,@Rn
    def movwp(self, m, n):    self.w16(0x6005 | n << 8 | m << 4)   # mov.w @Rm+,Rn
    def movll4(self, m, d, n): self.w16(0x5000 | n << 8 | m << 4 | (d & 15))  # mov.l @(d*4,Rm),Rn
    def movls4(self, m, d, n): self.w16(0x1000 | n << 8 | m << 4 | (d & 15))  # mov.l Rm,@(d*4,Rn)
    def movbl4_r0(self, m, d): self.w16(0x8400 | m << 4 | (d & 15))  # mov.b @(d,Rm),R0
    def movbs4_r0(self, n, d): self.w16(0x8000 | n << 4 | (d & 15))  # mov.b R0,@(d,Rn)
    def movws4_r0(self, n, d): self.w16(0x8100 | n << 4 | (d & 15))  # mov.w R0,@(d*2,Rn)
    def movwl(self, m, n):    self.w16(0x6001 | n << 8 | m << 4)   # mov.w @Rm,Rn
    def add(self, m, n):      self.w16(0x300C | n << 8 | m << 4)
    def addi(self, imm, n):   self.w16(0x7000 | n << 8 | (imm & 0xFF))
    def sub(self, m, n):      self.w16(0x3008 | n << 8 | m << 4)
    def dt(self, n):          self.w16(0x4010 | n << 8)
    def shll(self, n):        self.w16(0x4000 | n << 8)
    def shll2(self, n):       self.w16(0x4008 | n << 8)
    def shll8(self, n):       self.w16(0x4018 | n << 8)
    def shlr(self, n):        self.w16(0x4001 | n << 8)
    def shlr2(self, n):       self.w16(0x4009 | n << 8)
    def shlr8(self, n):       self.w16(0x4019 | n << 8)
    def shlr16(self, n):      self.w16(0x4029 | n << 8)
    def and_(self, m, n):     self.w16(0x2009 | n << 8 | m << 4)
    def andi_r0(self, imm):   self.w16(0xC900 | (imm & 0xFF))
    def or_(self, m, n):      self.w16(0x200B | n << 8 | m << 4)
    def xori_r0(self, imm):   self.w16(0xCA00 | (imm & 0xFF))
    def extub(self, m, n):    self.w16(0x600C | n << 8 | m << 4)
    def extuw(self, m, n):    self.w16(0x600D | n << 8 | m << 4)
    def muls(self, m, n):     self.w16(0x200F | n << 8 | m << 4)
    def mull(self, m, n):     self.w16(0x0007 | n << 8 | m << 4)
    def dmuls(self, m, n):    self.w16(0x300D | n << 8 | m << 4)
    def sts_macl(self, n):    self.w16(0x001A | n << 8)
    def ldc_sr(self, m):      self.w16(0x400E | m << 8)
    def jsr(self, m):         self.w16(0x400B | m << 8)
    def jmp(self, m):         self.w16(0x402B | m << 8)
    def rts(self):            self.w16(0x000B)
    def cmpeq_i_r0(self, imm): self.w16(0x8800 | (imm & 0xFF))
    def cmpeq(self, m, n):    self.w16(0x3000 | n << 8 | m << 4)  # cmp/eq Rm,Rn
    def tst_i_r0(self, imm):  self.w16(0xC800 | (imm & 0xFF))
    def cmppz(self, n):       self.w16(0x4011 | n << 8)
    def macw(self, m, n):     self.w16(0x400F | n << 8 | m << 4)
    def macl_(self, m, n):    self.w16(0x000F | n << 8 | m << 4)
    def clrmac(self):         self.w16(0x0028)

    # label-relative ops
    def movl_pc(self, lbl, n):
        self.fix.append((len(self.buf), 'movl_pc', lbl, n)); self.w16(0)
    def bf(self, lbl):  self.fix.append((len(self.buf), 'bf', lbl, 0)); self.w16(0)
    def bt(self, lbl):  self.fix.append((len(self.buf), 'bt', lbl, 0)); self.w16(0)
    def bfs(self, lbl): self.fix.append((len(self.buf), 'bfs', lbl, 0)); self.w16(0)
    def bra(self, lbl): self.fix.append((len(self.buf), 'bra', lbl, 0)); self.w16(0)

    def resolve(self):
        for pos, kind, lbl, n in self.fix:
            pc = self.org + pos
            tgt = self.labels[lbl]
            if kind == 'movl_pc':
                d = (tgt - ((pc & ~3) + 4)) // 4
                assert 0 <= d <= 255, f'movl_pc disp {d} for {lbl}'
                op = 0xD000 | n << 8 | d
            elif kind in ('bf', 'bt', 'bfs'):
                d = (tgt - (pc + 4)) // 2
                assert -128 <= d <= 127, f'{kind} disp {d} for {lbl}'
                op = {'bf': 0x8B00, 'bt': 0x8900, 'bfs': 0x8F00}[kind] | (d & 0xFF)
            elif kind == 'bra':
                d = (tgt - (pc + 4)) // 2
                assert -2048 <= d <= 2047, f'bra disp {d} for {lbl}'
                op = 0xA000 | (d & 0xFFF)
            self.buf[pos:pos+2] = struct.pack('>H', op)

# ------------------------------------------------------------- master program
ROM_BASE   = 0x02000000
MASTER_OFF = 0x1000
SDRAM      = 0x06000000
RESULTS    = SDRAM + 0x2000
SCRATCH    = SDRAM + 0x3000
STACK_TOP  = SDRAM + 0x40000
FRT_BASE   = 0xFFFFFE10
CCR_ADDR   = 0xFFFFFE92
DIVU_BASE  = 0xFFFFFF00
SYSREG     = 0x20004000
VDP_MODE   = 0x20004100
VDP_FBCTL  = 0x2000410A
PALETTE    = 0x20004200
FRAMEBUF   = 0x24000000
N_TESTS    = 36
ITERS_LOG2 = 10  # 1024

# 8x8 hex font, 1 bit per pixel, rows top-down
FONT = {
 '0':[0x3C,0x66,0x6E,0x76,0x66,0x66,0x3C,0], '1':[0x18,0x38,0x18,0x18,0x18,0x18,0x7E,0],
 '2':[0x3C,0x66,0x06,0x1C,0x30,0x60,0x7E,0], '3':[0x3C,0x66,0x06,0x1C,0x06,0x66,0x3C,0],
 '4':[0x0C,0x1C,0x3C,0x6C,0x7E,0x0C,0x0C,0], '5':[0x7E,0x60,0x7C,0x06,0x06,0x66,0x3C,0],
 '6':[0x1C,0x30,0x60,0x7C,0x66,0x66,0x3C,0], '7':[0x7E,0x06,0x0C,0x18,0x30,0x30,0x30,0],
 '8':[0x3C,0x66,0x66,0x3C,0x66,0x66,0x3C,0], '9':[0x3C,0x66,0x66,0x3E,0x06,0x0C,0x38,0],
 'A':[0x18,0x3C,0x66,0x66,0x7E,0x66,0x66,0], 'B':[0x7C,0x66,0x66,0x7C,0x66,0x66,0x7C,0],
 'C':[0x3C,0x66,0x60,0x60,0x60,0x66,0x3C,0], 'D':[0x78,0x6C,0x66,0x66,0x66,0x6C,0x78,0],
 'E':[0x7E,0x60,0x60,0x78,0x60,0x60,0x7E,0], 'F':[0x7E,0x60,0x60,0x78,0x60,0x60,0x60,0],
}

def font_pixel_bytes():
    # expand to 8bpp: 64 bytes/glyph, palette index 1 for set bits
    out = bytearray()
    for ch in '0123456789ABCDEF':
        for row in FONT[ch]:
            for b in range(8):
                out.append(1 if row & (0x80 >> b) else 0)
    return bytes(out)

def emit_read_frc(a, dst):
    # FRC (H then L) -> dst, uses r0
    a.movbl4_r0(13, 2)          # mov.b @(2,r13),r0  FRCH
    a.extub(0, dst)
    a.shll8(dst)
    a.movbl4_r0(13, 3)          # mov.b @(3,r13),r0  FRCL
    a.extub(0, 0)
    a.or_(0, dst)

def emit_timed_test(a, idx, body, iters=1024):
    # r13=FRT, r14=results cursor; uses r7 counter, r8/r9 frc, r0 scratch
    emit_read_frc(a, 8)
    # mov #imm,Rn is an 8-bit SIGN-EXTENDED load: >127 either goes negative or
    # truncates, and dt then never reaches zero -- an infinite loop, not a bad
    # count. Anything not encodable here is a build error, never a silent hang.
    if iters == 1024:
        a.movi(1, 7); a.shll8(7); a.shll2(7)
    elif iters == 256:
        a.movi(1, 7); a.shll8(7)
    elif iters <= 127:
        a.movi(iters, 7)
    else:
        raise ValueError(f'emit_timed_test: iters={iters} needs an explicit load sequence '
                         f'(mov #imm only encodes 1..127)')
    a.align(16)
    a.label(f'loop{idx}')
    body(a)                                   # exactly 2 instructions
    a.dt(7)
    a.bf(f'loop{idx}')
    emit_read_frc(a, 9)
    a.sub(8, 9)
    a.extuw(9, 9)
    a.shll2(9); a.shll(9)                     # FRT/8 ticks -> cycles
    a.movls(9, 14)                            # store result
    a.addi(4, 14)

def emit_timed_test_bfs(a, idx, body):
    # 32xspd-style loop control: cmp/eq #1,r0 + bf/s + add #-1,r0 slot,
    # 256 iterations. Body must not touch r0/r8/r9/r13/r14.
    emit_read_frc(a, 8)
    a.movi(1, 0); a.shll8(0); a.addi(1, 0)    # r0 = 257 -> 256 iterations
    a.align(16)
    a.label(f'loop{idx}')
    body(a)
    a.cmpeq_i_r0(1)
    a.bfs(f'loop{idx}')
    a.addi(0xFF, 0)                           # add #-1,r0 (delay slot)
    emit_read_frc(a, 9)
    a.sub(8, 9)
    a.extuw(9, 9)
    a.shll2(9); a.shll(9)
    a.movls(9, 14)
    a.addi(4, 14)

def emit_gate(a, tag, want_vblank):
    # wait for a fresh edge into the wanted display phase; r3 = FBCTL, VBLK =
    # bit 15 (sign bit of the word read). Timeout so a misread can never hang.
    for phase in (0, 1):
        a.movi(1, 2); a.shll8(2); a.shll8(2)
        a.label(f'g{phase}{tag}')
        a.movwl(3, 0)
        a.cmppz(0)
        leave = (phase == 0)
        if want_vblank == leave: a.bt(f'gx{phase}{tag}')
        else:                    a.bf(f'gx{phase}{tag}')
        a.dt(2)
        a.bf(f'g{phase}{tag}')
        a.label(f'gx{phase}{tag}')

def build_master(version):
    a = Asm(ROM_BASE + MASTER_OFF)
    a.label('entry')
    a.movl_pc('L_stack', 15)
    a.movl_pc('L_sr', 1)
    a.ldc_sr(1)                               # IMASK=15

    # FRT: TIER=0, FTCSR=0, TCR=0 (/8)
    a.movl_pc('L_frt', 13)
    a.movi(0, 0)
    a.movbs4_r0(13, 0)                        # TIER
    a.movbs4_r0(13, 1)                        # FTCSR
    a.movbs4_r0(13, 6)                        # TCR

    # cache: purge + enable
    a.movl_pc('L_ccr', 1)
    a.movi(0x11, 2)
    a.movbs(2, 1)

    # claim the framebuffer (FM=1) before any test touches VDP state;
    # without FM, real hardware stalls SH2 VDP/FB accesses indefinitely
    a.movl_pc('L_sysreg0', 1)
    a.movi(0x40, 2); a.shll8(2); a.shll(2)
    a.movws(2, 1)

    # operands
    a.movl_pc('L_scratch', 1)                 # r1 -> scratch (self-pointer)
    a.movls(1, 1)                             # @r1 = r1
    a.mov(1, 4); a.addi(0x10, 4)              # r4 = scratch+16 (store target)
    a.movi(100, 5)
    a.movi(73, 6)
    a.movl_pc('L_divu', 11)                   # r11 = DIVU base
    a.movi(7, 2)
    a.movls(2, 11)                            # DVSR = 7
    a.movl_pc('L_dividend', 10)               # r10 = dividend
    a.movl_pc('L_results', 14)

    # entry literal pool (mov.l pc-relative is forward-only, ~1KB reach)
    a.bra('t0'); a.nop()
    a.align_data(4)
    a.label('L_stack');    a.w32(STACK_TOP)
    a.label('L_sr');       a.w32(0x000000F0)
    a.label('L_frt');      a.w32(FRT_BASE)
    a.label('L_ccr');      a.w32(CCR_ADDR)
    a.label('L_scratch');  a.w32(SCRATCH)
    a.label('L_divu');     a.w32(DIVU_BASE)
    a.label('L_dividend'); a.w32(0x40000000)
    a.label('L_results');  a.w32(RESULTS)
    a.label('L_sysreg0');  a.w32(SYSREG)
    a.label('t0')

    # warm the data line, then run every test
    a.movll(1, 2)
    emit_timed_test(a, 0,  lambda s: (s.nop(), s.nop()))
    emit_timed_test(a, 1,  lambda s: (s.movll(1, 2), s.addi(1, 3)))
    emit_timed_test(a, 2,  lambda s: (s.movll(1, 2), s.addi(1, 2)))
    emit_timed_test(a, 3,  lambda s: (s.movll(1, 2), s.movls(2, 4)))
    emit_timed_test(a, 4,  lambda s: (s.movll(1, 2), s.movll(2, 3)))
    emit_timed_test(a, 5,  lambda s: (s.muls(5, 6), s.addi(1, 3)))
    emit_timed_test(a, 6,  lambda s: (s.muls(5, 6), s.sts_macl(2)))
    emit_timed_test(a, 7,  lambda s: (s.muls(5, 6), s.muls(5, 6)))
    emit_timed_test(a, 8,  lambda s: (s.mull(5, 6), s.sts_macl(2)))
    emit_timed_test(a, 9,  lambda s: (s.mull(5, 6), s.mull(5, 6)))
    emit_timed_test(a, 10, lambda s: (s.dmuls(5, 6), s.dmuls(5, 6)))
    emit_timed_test(a, 11, lambda s: (s.movls4(10, 1, 11), s.movll4(11, 5, 12)))

    # cold-miss rows: stride 16 through untouched SDRAM so every load misses
    a.movi(16, 12)
    a.movl_pc('L_span1', 1)
    emit_timed_test(a, 12, lambda s: (s.movll(1, 2), s.add(6, 3), s.add(12, 1)))
    a.movl_pc('L_span2', 1)
    emit_timed_test(a, 13, lambda s: (s.movll(1, 2), s.add(2, 3), s.add(12, 1)))

    # ifetch-miss chain: 8KB of branch-per-line code in SDRAM, run 8x
    a.movl_pc('L_chainsrc', 1)
    a.movl_pc('L_chain', 2)
    a.movi(2, 7); a.shll8(7); a.shll2(7)      # 2048 longs
    a.label('chaincopy')
    a.movlp(1, 0)
    a.movls(0, 2)
    a.addi(4, 2)
    a.dt(7)
    a.bf('chaincopy')
    a.movl_pc('L_chain', 10)
    emit_timed_test(a, 14, lambda s: (s.jsr(10), s.nop()), iters=8)

    a.bra('t15'); a.nop()
    a.align_data(4)
    a.label('L_span1');    a.w32(SDRAM + 0x10000)
    a.label('L_span2');    a.w32(SDRAM + 0x14000)
    a.label('L_chain');    a.w32(SDRAM + 0x18000)
    a.label('L_chainsrc'); a.w32(ROM_BASE + 0x2000)
    a.label('t15')

    # MAC rows: hot-line pointers reset each iteration
    a.clrmac()
    a.movl_pc('L_macb1', 10)
    a.movl_pc('L_macb2', 11)
    emit_timed_test(a, 15, lambda s: (s.mov(10, 1), s.mov(11, 2), s.macw(1, 2), s.macw(1, 2)))
    emit_timed_test(a, 16, lambda s: (s.mov(10, 1), s.mov(11, 2), s.macw(1, 2), s.nop()))
    emit_timed_test(a, 17, lambda s: (s.mov(10, 1), s.mov(11, 2), s.macl_(1, 2), s.macl_(1, 2)))
    emit_timed_test(a, 18, lambda s: (s.mov(10, 1), s.mov(11, 2), s.macl_(1, 2), s.nop()))
    emit_timed_test(a, 19, lambda s: (s.mov(10, 1), s.mov(11, 2), s.macw(1, 2), s.sts_macl(3)))

    # store-address interlock: loaded value used as store address next
    a.movl_pc('L_scratchc', 1)
    a.movl_pc('L_scratchc', 3)
    emit_timed_test(a, 20, lambda s: (s.movll(1, 2), s.movls(3, 2)))

    # sparse SDRAM write, stride 16
    a.movl_pc('L_span1c', 1)
    emit_timed_test(a, 21, lambda s: (s.movls(3, 1), s.add(12, 1)))

    # uncached execution: stub of nops+rts in uncached SDRAM
    a.movl_pc('L_ucsrc', 1)
    a.movl_pc('L_ucdst', 2)
    a.movi(4, 7)
    a.label('uccopy')
    a.movlp(1, 0)
    a.movls(0, 2)
    a.addi(4, 2)
    a.dt(7)
    a.bf('uccopy')
    a.movl_pc('L_ucstub', 10)
    emit_timed_test(a, 22, lambda s: (s.jsr(10), s.nop()))

    # VRAM writes gated into vblank vs active display
    a.movl_pc('L_fbctl2', 3)
    a.movi(0x11, 5)
    a.movl_pc('L_fbdst', 6)
    emit_gate(a, 'v', True)
    emit_timed_test(a, 23, lambda s: (s.movws(5, 6), s.addi(2, 6)), iters=64)
    a.movl_pc('L_fbdst', 6)
    emit_gate(a, 'a', False)
    emit_timed_test(a, 24, lambda s: (s.movws(5, 6), s.addi(2, 6)), iters=64)

    # copy-loop replica: cold SDRAM line reads streamed to the framebuffer
    a.movl_pc('L_span3', 1)
    a.movl_pc('L_fbdst2', 4)
    emit_timed_test(a, 25, lambda s: (s.movlp(1, 2), s.movls(2, 4), s.addi(4, 4)))

    a.bra('af0'); a.nop()
    a.align_data(4)
    a.label('L_macb1');    a.w32(SDRAM + 0x20000)
    a.label('L_macb2');    a.w32(SDRAM + 0x20020)
    a.label('L_scratchc'); a.w32(SCRATCH)
    a.label('L_span1c');   a.w32(SDRAM + 0x10000)
    a.label('L_ucsrc');    a.w32(ROM_BASE + 0x4000)
    a.label('L_ucdst');    a.w32(SDRAM + 0x1C000)
    a.label('L_ucstub');   a.w32(0x26000000 + 0x1C000)
    a.label('L_fbctl2');   a.w32(VDP_FBCTL)
    a.label('L_fbdst');    a.w32(FRAMEBUF + 0x18000)
    a.label('L_span3');    a.w32(SDRAM + 0x28000)
    a.label('L_fbdst2');   a.w32(FRAMEBUF + 0x1A000)
    a.label('af0')

    # VDP autofill busy window: re-arm the fill address (it advances), write
    # the data register to trigger, then spin on FEN with a timeout so an
    # emulator that never asserts FEN can't hang the ROM. Fill target is FB
    # word 0xF800 (byte 0x1F000), clear of the line table and visible pixels.
    a.movl_pc('L_afregs', 4)                  # r4 -> AFLR/AFAR/AFDR
    a.movl_pc('L_fbctl3', 3)                  # r3 -> status, FEN = bit 1
    a.movi(0x11, 5)                           # fill data
    a.movi(0xF8, 6); a.shll8(6)               # fill word address 0xF800
    def af_body(idx):
        def body(s):
            s.mov(6, 0); s.movws4_r0(4, 1)    # AFAR = 0xF800
            s.mov(5, 0); s.movws4_r0(4, 2)    # AFDR write starts the fill
            s.movi(0x40, 2); s.shll8(2)       # poll timeout
            s.label(f'afp{idx}')
            s.movwl(3, 0)
            s.tst_i_r0(2)
            s.bt(f'afx{idx}')                 # FEN clear -> done
            s.dt(2)
            s.bf(f'afp{idx}')
            s.label(f'afx{idx}')
        return body
    a.movi(0, 0); a.movws4_r0(4, 0)           # AFLR = 0 -> 1-word fills
    emit_timed_test(a, 26, af_body(26), iters=64)
    a.movi(0xFF, 0); a.extub(0, 0)
    a.movws4_r0(4, 0)                         # AFLR = 255 -> 256-word fills
    emit_timed_test(a, 27, af_body(27), iters=64)

    # FEN refresh duty: with no fill running, 4096 polls counting FEN=1 reads.
    # Sega's doc (via jsgroth) says ~40 Sclk per scanline -> expect ~112.
    a.movi(0, 9)
    a.movi(1, 7); a.shll8(7); a.shll2(7); a.shll2(7)
    a.label('fdty')
    a.movwl(3, 0)
    a.tst_i_r0(2)
    a.bt('fdts')
    a.addi(1, 9)
    a.label('fdts')
    a.dt(7)
    a.bf('fdty')
    a.movls(9, 14)                            # row 28 = FEN=1 count
    a.addi(4, 14)

    # FEN refresh period: FRT-time 64 rising edges (drain pulse, await next).
    # Per-scanline refresh reads ~64 lines; timeouts keep a FEN-less emulator alive.
    def fen_edge(s):
        s.movi(0x40, 2); s.shll8(2)
        s.label('fpd')
        s.movwl(3, 0)
        s.tst_i_r0(2)
        s.bt('fpdx')                          # FEN clear -> pulse drained
        s.dt(2)
        s.bf('fpd')
        s.label('fpdx')
        s.movi(0x40, 2); s.shll8(2)
        s.label('fpw')
        s.movwl(3, 0)
        s.tst_i_r0(2)
        s.bf('fpwx')                          # FEN set -> rising edge seen
        s.dt(2)
        s.bf('fpw')
        s.label('fpwx')
    emit_timed_test(a, 29, fen_edge, iters=64)

    # exact 32xspd loop replicas (bf/s + cmp/eq control, 256 iters):
    # row30 = its cached-read loop (4 loads, one hot line) -- harness control;
    # row31 = its SDRAM->VRAM copy loop (4 interleaved load/store pairs)
    a.movl_pc('L_scr30', 1)
    a.movll(1, 2)                             # warm the line
    emit_timed_test_bfs(a, 30, lambda s: (
        s.movll(1, 2), s.movll4(1, 1, 2), s.movll4(1, 2, 2), s.movll4(1, 3, 2),
        s.addi(0, 1)))
    a.movl_pc('L_cpysrc', 1)
    a.movl_pc('L_cpydst', 3)
    emit_timed_test_bfs(a, 31, lambda s: (
        s.movlp(1, 2), s.movls(2, 3),
        s.movlp(1, 2), s.movls4(2, 1, 3),
        s.movlp(1, 2), s.movls4(2, 2, 3),
        s.movlp(1, 2), s.movls4(2, 3, 3),
        s.addi(16, 3)))

    # per-word burst arrival: cold miss, then hit word1 (arrives first in the
    # +4-start wrap burst) vs word3 (arrives third); rows equal if the line
    # turns up all at once
    a.movi(16, 12)
    a.movl_pc('L_pw1', 1)
    emit_timed_test(a, 32, lambda s: (s.movll(1, 2), s.movll4(1, 1, 3), s.add(12, 1)))
    a.movl_pc('L_pw3', 1)
    emit_timed_test(a, 33, lambda s: (s.movll(1, 2), s.movll4(1, 3, 3), s.add(12, 1)))

    # load->store distance 2 and 3 (distance 1 = row 3)
    a.movl_pc('L_scr30', 1)
    a.movll(1, 2)
    a.mov(1, 4); a.addi(0x10, 4)
    emit_timed_test(a, 34, lambda s: (s.movll(1, 2), s.nop(), s.movls(2, 4)))
    emit_timed_test(a, 35, lambda s: (s.movll(1, 2), s.nop(), s.nop(), s.movls(2, 4)))

    a.bra('disp0'); a.nop()
    a.align_data(4)
    a.label('L_afregs');   a.w32(VDP_MODE + 4)
    a.label('L_fbctl3');   a.w32(VDP_FBCTL)
    a.label('L_scr30');    a.w32(SCRATCH)
    a.label('L_cpysrc');   a.w32(SDRAM + 0x2C000)
    a.label('L_cpydst');   a.w32(FRAMEBUF + 0x14000)
    a.label('L_pw1');      a.w32(SDRAM + 0x30000)
    a.label('L_pw3');      a.w32(SDRAM + 0x34000)
    a.label('disp0')

    # ---- display ----
    a.label('display')
    a.movl_pc('L_sysreg', 1)                  # FM=1
    a.movi(0x40, 2); a.shll8(2); a.shll(2)    # 0x8000
    a.movws(2, 1)
    a.movl_pc('L_vdpmode', 1)
    a.movi(0x81, 2); a.extub(2, 2)            # priority + packed pixel
    a.movws(2, 1)

    # palette: wait PEN, then [0]=black [1]=white
    a.movl_pc('L_fbctl', 3)
    a.label('penwait')
    a.movwl(3, 0)                             # mov.w @r3,r0
    a.movl_pc('L_pen', 2)
    a.and_(2, 0)
    a.cmpeq_i_r0(0)
    a.bt('penwait')
    a.movl_pc('L_pal', 1)
    a.movi(0, 0)
    a.movws4_r0(1, 0)                         # pal[0] = 0
    a.movl_pc('L_white', 2)
    a.mov(2, 0)
    a.movws4_r0(1, 1)                         # pal[1] = 0x7FFF

    # line table: word offset 0x100 + i*160 for 224 lines
    a.movl_pc('L_fb', 1)
    a.movi(1, 2); a.shll8(2)                  # r2 = 0x100
    a.movi(0x50, 4); a.shll(4)                # r4 = 160
    a.movi(0xE0, 7); a.extub(7, 7)            # r7 = 224
    a.label('ltloop')
    a.movws(2, 1)
    a.addi(2, 1)
    a.add(4, 2)
    a.dt(7)
    a.bf('ltloop')

    # clear pixels: 320*224/2 words from FB+0x200
    a.movl_pc('L_fbpix', 1)
    a.movi(0x46, 7); a.shll8(7); a.shll(7)    # 0x8C00 = 35840
    a.movi(0, 2)
    a.label('clrloop')
    a.movws(2, 1)
    a.addi(2, 1)
    a.dt(7)
    a.bf('clrloop')

    # version banner: the ROM's version digit drawn twice at top-center, so
    # photos of different ROM versions can never be mixed up
    for rep in range(2):
        a.movl_pc('L_vfont', 5)
        a.movl_pc(f'L_vdst{rep}', 6)
        a.movi(8, 2)
        a.label(f'vgl{rep}')
        for _ in range(4):
            a.movwp(5, 0)
            a.movws(0, 6)
            a.addi(2, 6)
        a.movl_pc('L_vstride', 0)
        a.add(0, 6)
        a.dt(2)
        a.bf(f'vgl{rep}')

    # draw 36 rows as two columns of 18 at 11px pitch, inset for CRT overscan
    a.movl_pc('L_results2', 12)               # r12 = results cursor
    for col, suffix in [(0, 'A'), (1, 'B')]:
        a.movl_pc('L_col0' if col == 0 else 'L_col1', 11)
        a.movi(18, 10)                        # rows this column
        a.label(f'rowloop{suffix}')
        a.movll(12, 4); a.addi(4, 12)         # r4 = value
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
        a.dt(2)
        a.bf(f'glyphrow{suffix}')
        a.addi(8, 7)
        a.dt(3)
        a.bf(f'nibloop{suffix}')
        a.movl_pc('L_rowstride', 0)
        a.add(0, 11)
        a.dt(10)
        a.bf(f'rowloop{suffix}')

    # flip FS so the drawn buffer displays
    a.movl_pc('L_fbctl', 3)
    a.movwl(3, 0)
    a.xori_r0(1)
    a.andi_r0(1)
    a.movws4_r0(3, 0)                         # mov.w r0,@(0,r3)
    a.label('park')
    a.bra('park')
    a.nop()

    # literal pool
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
    a.label('L_col0');     a.w32(FRAMEBUF + 0x200 + 16 * 320 + 24)
    a.label('L_col1');     a.w32(FRAMEBUF + 0x200 + 16 * 320 + 24 + 152)
    a.label('L_stride');   a.w32(320 - 6)
    a.label('L_rowstride');a.w32(320 * 11)
    a.label('L_vdst0');    a.w32(FRAMEBUF + 0x200 + 3 * 320 + 150)
    a.label('L_vdst1');    a.w32(FRAMEBUF + 0x200 + 3 * 320 + 162)
    a.label('L_vstride');  a.w32(320 - 8)
    a.label('L_vfont');    a.w32(a.here() + 8 + version * 64)
    a.label('L_font');     a.w32(a.here() + 4)  # font follows this slot
    a.resolve()
    return bytes(a.buf) + font_pixel_bytes()

def build_rom(out, version):
    rom = bytearray(0x8000)

    # 68K vectors: SP, entry
    rom[0:4] = struct.pack('>I', 0x01000000)
    rom[4:8] = struct.pack('>I', 0x3F0)
    for v in range(2, 64):
        rom[v*4:v*4+4] = struct.pack('>I', 0x3F0)

    # Genesis header
    rom[0x100:0x110] = b'SEGA GENESIS    '
    rom[0x110:0x120] = b'(C)EMUS 2026.JUL'
    rom[0x120:0x150] = b'SH2 TIMING TEST'.ljust(0x30)
    rom[0x150:0x180] = b'SH2 TIMING TEST'.ljust(0x30)
    rom[0x180:0x18E] = b'GM 00000000-00'
    rom[0x190:0x1A0] = b'J               '
    rom[0x1A0:0x1A8] = struct.pack('>II', 0, 0x7FFF)          # ROM range
    rom[0x1A8:0x1B0] = struct.pack('>II', 0xFF0000, 0xFFFFFF) # RAM range
    rom[0x1F0:0x1F3] = b'JUE'

    # 32X header
    rom[0x3C0:0x3D0] = b'MARS CHECK MODE '[:16]
    rom[0x3D0:0x3D4] = struct.pack('>I', 0)
    rom[0x3D4:0x3D8] = struct.pack('>I', 0x840)    # slave stub source in ROM
    rom[0x3D8:0x3DC] = struct.pack('>I', 0x1000)   # dest (SDRAM offset)
    rom[0x3DC:0x3E0] = struct.pack('>I', 0x40)     # size
    rom[0x3E0:0x3E4] = struct.pack('>I', ROM_BASE + MASTER_OFF)  # master vector
    rom[0x3E4:0x3E8] = struct.pack('>I', SDRAM + 0x1010)         # slave vector
    rom[0x3E8:0x3F0] = struct.pack('>II', 0, 0)    # VBRs

    # 32X security block: the master SH2 BIOS verifies cart 0x400-0x7FF against
    # its own copy (word-compare, SQER on mismatch). The block doubles as the
    # standard 68K startup (ADEN, Z80 silence, comm handshake) and exits to cart
    # 0x800. Extracted from the user's own BIOS at build time.
    mbios = open(os.path.expanduser(
        '~/Documents/emu/bios/32x/32X - Master BIOS.bin'), 'rb').read()
    rom[0x400:0x800] = mbios[0x36C:0x76C]
    # entry shim ahead of the block (a4 = saved-regs area the block tail restores)
    rom[0x3F0:0x400] = bytes.fromhex(
        '287CFFFFFFC0'          # movea.l #$FFFFFFC0,a4
        '23FC0000000000A15128'  # move.l  #0,$A15128
    )
    # 68K lands here after the startup block: park
    rom[0x800:0x802] = bytes.fromhex('60FE')

    # slave stub, entry at +0x10 per header slave vector (SDRAM 0x1010).
    # v5: park (nop; bra self). v6: hammer SDRAM with uncached longword reads
    # forever, so every master row runs under cross-CPU bus contention.
    stub = struct.pack('>HHHHHHHH', 0x0009, 0xAFFD, 0x0009, 0x0009, 0x0009, 0x0009, 0x0009, 0x0009)
    rom[0x840:0x840+0x10] = stub
    if version >= 6:
        rom[0x850:0x850+0x10] = struct.pack('>HHHHHHHH',
            0xD103,   # mov.l @(0x1020),r1  = uncached SDRAM address below
            0x6212,   # loop: mov.l @r1,r2
            0xAFFD,   # bra loop
            0x0009,   # (slot) nop
            0x0009, 0x0009, 0x0009, 0x0009)
        rom[0x860:0x864] = struct.pack('>I', 0x2603C000)  # clear of all master spans
    else:
        rom[0x850:0x850+0x10] = stub

    chain = bytearray()
    for i in range(511):
        chain += struct.pack('>HHHHHHHH', 0xA006, 0x0009, 0x0009, 0x0009,
                             0x0009, 0x0009, 0x0009, 0x0009)  # bra +16; slot nop
    chain += struct.pack('>HHHHHHHH', 0x000B, 0x0009, 0x0009, 0x0009,
                         0x0009, 0x0009, 0x0009, 0x0009)      # rts; slot nop
    rom[0x2000:0x2000+len(chain)] = chain

    rom[0x4000:0x4010] = struct.pack('>HHHHHHHH', 0x0009, 0x0009, 0x0009, 0x0009,
                                     0x0009, 0x0009, 0x000B, 0x0009)

    master = build_master(version)
    rom[MASTER_OFF:MASTER_OFF+len(master)] = master

    open(out, 'wb').write(rom)
    print(f'wrote {out}: {len(rom)} bytes, master {len(master)} bytes, v{version}')

if __name__ == '__main__':
    prefix = sys.argv[1] if len(sys.argv) > 1 else 'sh2timing'
    build_rom(f'{prefix}_v5.32x', 5)
    build_rom(f'{prefix}_v6.32x', 6)
