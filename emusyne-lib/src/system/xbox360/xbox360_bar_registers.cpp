#include <cstdio>

#include "helpers/report_unmodelled.h"
#include "xbox360_bar_registers.h"

namespace XBOX360::BAR {

void block::reset() {
    values.assign(registers.size(), 0);
    written.assign(registers.size(), false);
}

int block::index(u32 offset) const {
    for (size_t i = 0; i < registers.size(); ++i)
        if (registers[i].offset == offset) return static_cast<int>(i);
    return -1;
}

bool block::peek(u32 offset, u32 &value) const {
    const int i = index(offset);
    if (i < 0 || !written[i]) return false;
    value = values[i];
    return true;
}

bool block::read(u32 offset, u32 &value, char *why, size_t why_size) {
    const int i = index(offset);
    if (i < 0) {
        std::snprintf(why, why_size, "%s +0x%x: no register is known there", name, offset);
        return false;
    }
    if (!written[i]) {
        switch (registers[i].before_write) {
            case unwritten::stop:
                std::snprintf(why, why_size, "%s +0x%x: read before it is written, and its reset value has no source",
                              name, offset);
                return false;
            case unwritten::flush: report_unmodelled(flush_area, registers[i].what); break;
            case unwritten::scratch: report_unmodelled(scratch_area, registers[i].what); break;
            case unwritten::rmw: report_unmodelled(rmw_area, registers[i].what); break;
        }
        value = 0;
        return true;
    }
    report_unmodelled(read_area, registers[i].what);
    value = values[i];
    return true;
}

bool block::write(u32 offset, u32 value, char *why, size_t why_size) {
    const int i = index(offset);
    if (i < 0) {
        std::snprintf(why, why_size, "%s +0x%x: no register is known there (writing %08x)", name, offset, value);
        return false;
    }
    report_unmodelled(written_area, registers[i].what, value);
    values[i] = value;
    written[i] = true;
    return true;
}

// The offsets CB 8192's script touches, in address order, from its listing (tools/x360_cb_script.py).
// Steps 0-27 write 0xE0020000/4, 0xE1020004, 0xE1010000 and 0xE1018020 and read each block back
// before a sync. 0xE1016000 takes commands for an indirect access whose result is at 0xE1016200;
// 0xE1040024 and 0xE1060034 are read-modify-written.
static constexpr declared bridge_registers[] = {
    {0x20000, "+0x20000", unwritten::stop},
    {0x20004, "+0x20004", unwritten::stop},
    {0x1003000, "+0x1003000", unwritten::stop},
    {0x1003100, "+0x1003100", unwritten::stop},
    {0x1003200, "+0x1003200", unwritten::stop},
    {0x1003300, "+0x1003300", unwritten::stop},
    {0x1010000, "+0x1010000", unwritten::stop},
    {0x1010010, "+0x1010010", unwritten::flush},
    {0x1013000, "+0x1013000", unwritten::stop},
    {0x1013100, "+0x1013100", unwritten::stop},
    {0x1013200, "+0x1013200", unwritten::stop},
    {0x1013300, "+0x1013300", unwritten::stop},
    {0x1016000, "+0x1016000", unwritten::stop},
    {0x1016100, "+0x1016100", unwritten::stop},
    {0x1016200, "+0x1016200", unwritten::stop},
    {0x1018000, "+0x1018000", unwritten::flush},
    {0x1018020, "+0x1018020", unwritten::stop},
    {0x1020000, "+0x1020000", unwritten::stop},
    {0x1020004, "+0x1020004", unwritten::stop},
    {0x1020008, "+0x1020008", unwritten::stop},
    // The 4532 kernel's interrupt set-up (0x80063F24, again at 0x801073F0, through its mapping at
    // 0x7FD20000) writes all ones here, then 0xFFFFFFF0 to +0x20 (0 on its other path): by the
    // pattern a status cleared by writing ones and a mask; neither is named in Linux's port or the
    // Xenon emulator, and whether a write of ones clears anything is not modelled (it is kept).
    {0x1020020, "+0x1020020", unwritten::stop},
    {0x1020028, "+0x1020028", unwritten::stop},
    {0x1040000, "+0x1040000", unwritten::stop},
    // The same routines' other pair: 0 to +0x2C (0x80063F6C), all ones to +0x34 (0x80107470).
    {0x104002c, "+0x104002C", unwritten::stop},
    {0x1040034, "+0x1040034", unwritten::stop},
    // Routing of the chip's own interrupt sources, as the PCI bridge's slots route its devices: the
    // kernel's connect routine (0x80065A94) writes code c's at +0x1040044 + 4 (c - 0x40), byte-
    // reversed, by its table at 0x800407FC: 0x40 the BIU (vector 0x64), 0x42 graphics (0x58), 0x44
    // the IOC (0x68), 0x45 + n thread n's XPS (0x54). Its first, 0x80000199: bit 31 on, thread 0,
    // vector 0x64. None of these sources is modelled, so none fires.
    {0x1040044, "+0x1040044 (BIU interrupt routing)", unwritten::stop},
    {0x1040048, "+0x1040048 (routing, code 0x41)", unwritten::stop},
    {0x104004c, "+0x104004C (graphics interrupt routing)", unwritten::stop},
    {0x1040050, "+0x1040050 (routing, code 0x43)", unwritten::stop},
    {0x1040054, "+0x1040054 (IOC interrupt routing)", unwritten::stop},
    {0x1040058, "+0x1040058 (thread 0's XPS interrupt routing)", unwritten::stop},
    {0x104005c, "+0x104005C (thread 1's XPS interrupt routing)", unwritten::stop},
    {0x1040060, "+0x1040060 (thread 2's XPS interrupt routing)", unwritten::stop},
    {0x1040064, "+0x1040064 (thread 3's XPS interrupt routing)", unwritten::stop},
    {0x1040068, "+0x1040068 (thread 4's XPS interrupt routing)", unwritten::stop},
    {0x104006c, "+0x104006C (thread 5's XPS interrupt routing)", unwritten::stop},
    {0x1040024, "+0x1040024", unwritten::rmw}, // sets bit 27 (step 5750)
    // The bus interface unit's pair the 4532 kernel (0x80107200) and Linux's xenon_iic_init_IRQ
    // write as they set up the PCI bridge's interrupts: 0x40000000, and 0xEA000050, an address in
    // the PCI bridge's registers.
    {0x1040074, "+0x1040074", unwritten::stop},
    {0x1040078, "+0x1040078", unwritten::stop},
    {0x1060030, "+0x1060030", unwritten::stop},
    {0x1060034, "+0x1060034", unwritten::rmw}, // sets bits 10-12 to 100b (step 5742)
};

// Before RAM is trained the script keeps its state in GPU registers. 0xE4000010-0x2C are written
// before they are read (0x2C takes byte 4 of the SMC's version reply, whose bits 4-6 choose one of
// eight values for +0x210 and +0x284). 0x15E0-0x15EC are SCRATCH_REG0-3 (Xenos register 0x578 and
// on; Xenia's register table, and where ATI's Radeons put them): +0x15E0 saves V0 across a
// subroutine, +0x15E8's bits 0-4 and +0x15EC's nibbles hold flags, read-modify-written from the
// start. The script's paired stores write 0x2000-0x20FF and the same at +0x100.
static constexpr declared gpu_registers[] = {
    {0x10, "+0x10", unwritten::stop},
    {0x14, "+0x14", unwritten::stop},
    {0x18, "+0x18", unwritten::stop},
    {0x1c, "+0x1c", unwritten::stop},
    {0x20, "+0x20", unwritten::stop},
    {0x24, "+0x24", unwritten::stop},
    {0x28, "+0x28", unwritten::stop},
    {0x2c, "+0x2c", unwritten::stop},
    {0xf0, "+0xf0", unwritten::stop},
    {0x1a8, "+0x1a8", unwritten::stop},
    {0x200, "+0x200", unwritten::stop},
    {0x210, "+0x210", unwritten::stop},
    {0x244, "+0x244", unwritten::stop},
    {0x248, "+0x248", unwritten::stop},
    {0x284, "+0x284", unwritten::stop},
    {0x288, "+0x288", unwritten::flush},
    {0x28c, "+0x28c", unwritten::stop},
    {0x2a0, "+0x2a0", unwritten::stop},
    {0x2a4, "+0x2a4", unwritten::stop},
    {0x2a8, "+0x2a8", unwritten::stop},
    {0x15e0, "+0x15e0 (SCRATCH_REG0)", unwritten::scratch},
    {0x15e4, "+0x15e4 (SCRATCH_REG1)", unwritten::scratch},
    {0x15e8, "+0x15e8 (SCRATCH_REG2)", unwritten::scratch},
    {0x15ec, "+0x15ec (SCRATCH_REG3)", unwritten::scratch},
    // Training results per bank (steps 3779-3781 and 4004-4006 store them at +0x1600 and +0x1610 plus
    // four times the bank); not in Xenia's register table.
    {0x1600, "+0x1600", unwritten::stop},
    {0x1604, "+0x1604", unwritten::stop},
    {0x1608, "+0x1608", unwritten::stop},
    {0x160c, "+0x160c", unwritten::stop},
    {0x1610, "+0x1610", unwritten::stop},
    {0x1614, "+0x1614", unwritten::stop},
    {0x1618, "+0x1618", unwritten::stop},
    {0x161c, "+0x161c", unwritten::stop},
    {0x2000, "+0x2000", unwritten::stop},
    {0x2004, "+0x2004", unwritten::stop},
    {0x2008, "+0x2008", unwritten::stop},
    {0x200c, "+0x200c", unwritten::stop},
    {0x2010, "+0x2010", unwritten::stop},
    {0x2014, "+0x2014", unwritten::stop},
    {0x2018, "+0x2018", unwritten::stop},
    {0x201c, "+0x201c", unwritten::stop},
    {0x2020, "+0x2020", unwritten::stop},
    {0x2024, "+0x2024", unwritten::stop},
    {0x2028, "+0x2028", unwritten::stop},
    {0x202c, "+0x202c", unwritten::stop},
    {0x2030, "+0x2030", unwritten::stop},
    {0x2034, "+0x2034", unwritten::stop},
    {0x203c, "+0x203c", unwritten::flush},
    {0x206c, "+0x206c", unwritten::stop},
    {0x2080, "+0x2080", unwritten::stop},
    {0x2084, "+0x2084", unwritten::stop},
    {0x2088, "+0x2088", unwritten::stop},
    {0x208c, "+0x208c", unwritten::stop},
    {0x2090, "+0x2090", unwritten::stop},
    {0x2094, "+0x2094", unwritten::stop},
    {0x209c, "+0x209c", unwritten::stop},
    {0x20a0, "+0x20a0", unwritten::stop},
    {0x20a4, "+0x20a4", unwritten::stop},
    {0x20a8, "+0x20a8", unwritten::stop},
    {0x20c0, "+0x20c0", unwritten::stop},
    {0x20c4, "+0x20c4", unwritten::stop},
    {0x20c8, "+0x20c8", unwritten::stop},
    {0x2100, "+0x2100", unwritten::stop},
    {0x2104, "+0x2104", unwritten::stop},
    {0x2108, "+0x2108", unwritten::stop},
    {0x210c, "+0x210c", unwritten::stop},
    {0x2110, "+0x2110", unwritten::stop},
    {0x2114, "+0x2114", unwritten::stop},
    {0x2118, "+0x2118", unwritten::stop},
    {0x211c, "+0x211c", unwritten::stop},
    {0x2120, "+0x2120", unwritten::stop},
    {0x2124, "+0x2124", unwritten::stop},
    {0x2128, "+0x2128", unwritten::stop},
    {0x212c, "+0x212c", unwritten::stop},
    {0x2130, "+0x2130", unwritten::stop},
    {0x2134, "+0x2134", unwritten::stop},
    {0x213c, "+0x213c", unwritten::flush},
    {0x216c, "+0x216c", unwritten::stop},
    {0x2180, "+0x2180", unwritten::stop},
    {0x2184, "+0x2184", unwritten::stop},
    {0x2188, "+0x2188", unwritten::stop},
    {0x218c, "+0x218c", unwritten::stop},
    {0x2190, "+0x2190", unwritten::stop},
    {0x2194, "+0x2194", unwritten::stop},
    {0x219c, "+0x219c", unwritten::stop},
    {0x21a0, "+0x21a0", unwritten::stop},
    {0x21a4, "+0x21a4", unwritten::stop},
    {0x21a8, "+0x21a8", unwritten::stop},
    {0x21c0, "+0x21c0", unwritten::stop},
    {0x21c4, "+0x21c4", unwritten::stop},
    {0x21c8, "+0x21c8", unwritten::stop},
    {0x2800, "+0x2800", unwritten::stop},
    {0x2804, "+0x2804", unwritten::stop},
    // The 4532 kernel's GPU set-up (0x80109240), the sequence libxenon's xenos_init_phase0 repeats:
    // +0xEC all ones in its low half, +0x1724 0, then 0 to 22 registers in each of eight blocks
    // 0x1000 apart from +0x8000. Written only; their roles have no source. Then (0x80109370) +0x218
    // 0, +0x3C04 14 and +0xF4 4.
    {0xec, "+0xec", unwritten::stop},
    {0x1724, "+0x1724", unwritten::stop},
    {0x218, "+0x218", unwritten::stop},
    {0x3c04, "+0x3c04", unwritten::stop},
    {0xf4, "+0xf4", unwritten::stop},
    {0x8000, "+0x8000", unwritten::stop},
    {0x8004, "+0x8004", unwritten::stop},
    {0x8008, "+0x8008", unwritten::stop},
    {0x800c, "+0x800c", unwritten::stop},
    {0x8010, "+0x8010", unwritten::stop},
    {0x8014, "+0x8014", unwritten::stop},
    {0x8414, "+0x8414", unwritten::stop},
    {0x8418, "+0x8418", unwritten::stop},
    {0x841c, "+0x841c", unwritten::stop},
    {0x8420, "+0x8420", unwritten::stop},
    {0x8434, "+0x8434", unwritten::stop},
    {0x8800, "+0x8800", unwritten::stop},
    {0x8804, "+0x8804", unwritten::stop},
    {0x880c, "+0x880c", unwritten::stop},
    {0x8820, "+0x8820", unwritten::stop},
    {0x8824, "+0x8824", unwritten::stop},
    {0x8828, "+0x8828", unwritten::stop},
    {0x882c, "+0x882c", unwritten::stop},
    {0x8c60, "+0x8c60", unwritten::stop},
    {0x8c74, "+0x8c74", unwritten::stop},
    {0x8c78, "+0x8c78", unwritten::stop},
    {0x8c7c, "+0x8c7c", unwritten::stop},
    {0x9000, "+0x9000", unwritten::stop},
    {0x9004, "+0x9004", unwritten::stop},
    {0x9008, "+0x9008", unwritten::stop},
    {0x900c, "+0x900c", unwritten::stop},
    {0x9010, "+0x9010", unwritten::stop},
    {0x9014, "+0x9014", unwritten::stop},
    {0x9414, "+0x9414", unwritten::stop},
    {0x9418, "+0x9418", unwritten::stop},
    {0x941c, "+0x941c", unwritten::stop},
    {0x9420, "+0x9420", unwritten::stop},
    {0x9434, "+0x9434", unwritten::stop},
    {0x9800, "+0x9800", unwritten::stop},
    {0x9804, "+0x9804", unwritten::stop},
    {0x980c, "+0x980c", unwritten::stop},
    {0x9820, "+0x9820", unwritten::stop},
    {0x9824, "+0x9824", unwritten::stop},
    {0x9828, "+0x9828", unwritten::stop},
    {0x982c, "+0x982c", unwritten::stop},
    {0x9c60, "+0x9c60", unwritten::stop},
    {0x9c74, "+0x9c74", unwritten::stop},
    {0x9c78, "+0x9c78", unwritten::stop},
    {0x9c7c, "+0x9c7c", unwritten::stop},
    {0xa000, "+0xa000", unwritten::stop},
    {0xa004, "+0xa004", unwritten::stop},
    {0xa008, "+0xa008", unwritten::stop},
    {0xa00c, "+0xa00c", unwritten::stop},
    {0xa010, "+0xa010", unwritten::stop},
    {0xa014, "+0xa014", unwritten::stop},
    {0xa414, "+0xa414", unwritten::stop},
    {0xa418, "+0xa418", unwritten::stop},
    {0xa41c, "+0xa41c", unwritten::stop},
    {0xa420, "+0xa420", unwritten::stop},
    {0xa434, "+0xa434", unwritten::stop},
    {0xa800, "+0xa800", unwritten::stop},
    {0xa804, "+0xa804", unwritten::stop},
    {0xa80c, "+0xa80c", unwritten::stop},
    {0xa820, "+0xa820", unwritten::stop},
    {0xa824, "+0xa824", unwritten::stop},
    {0xa828, "+0xa828", unwritten::stop},
    {0xa82c, "+0xa82c", unwritten::stop},
    {0xac60, "+0xac60", unwritten::stop},
    {0xac74, "+0xac74", unwritten::stop},
    {0xac78, "+0xac78", unwritten::stop},
    {0xac7c, "+0xac7c", unwritten::stop},
    {0xb000, "+0xb000", unwritten::stop},
    {0xb004, "+0xb004", unwritten::stop},
    {0xb008, "+0xb008", unwritten::stop},
    {0xb00c, "+0xb00c", unwritten::stop},
    {0xb010, "+0xb010", unwritten::stop},
    {0xb014, "+0xb014", unwritten::stop},
    {0xb414, "+0xb414", unwritten::stop},
    {0xb418, "+0xb418", unwritten::stop},
    {0xb41c, "+0xb41c", unwritten::stop},
    {0xb420, "+0xb420", unwritten::stop},
    {0xb434, "+0xb434", unwritten::stop},
    {0xb800, "+0xb800", unwritten::stop},
    {0xb804, "+0xb804", unwritten::stop},
    {0xb80c, "+0xb80c", unwritten::stop},
    {0xb820, "+0xb820", unwritten::stop},
    {0xb824, "+0xb824", unwritten::stop},
    {0xb828, "+0xb828", unwritten::stop},
    {0xb82c, "+0xb82c", unwritten::stop},
    {0xbc60, "+0xbc60", unwritten::stop},
    {0xbc74, "+0xbc74", unwritten::stop},
    {0xbc78, "+0xbc78", unwritten::stop},
    {0xbc7c, "+0xbc7c", unwritten::stop},
    {0xc000, "+0xc000", unwritten::stop},
    {0xc004, "+0xc004", unwritten::stop},
    {0xc008, "+0xc008", unwritten::stop},
    {0xc00c, "+0xc00c", unwritten::stop},
    {0xc010, "+0xc010", unwritten::stop},
    {0xc014, "+0xc014", unwritten::stop},
    {0xc414, "+0xc414", unwritten::stop},
    {0xc418, "+0xc418", unwritten::stop},
    {0xc41c, "+0xc41c", unwritten::stop},
    {0xc420, "+0xc420", unwritten::stop},
    {0xc434, "+0xc434", unwritten::stop},
    {0xc800, "+0xc800", unwritten::stop},
    {0xc804, "+0xc804", unwritten::stop},
    {0xc80c, "+0xc80c", unwritten::stop},
    {0xc820, "+0xc820", unwritten::stop},
    {0xc824, "+0xc824", unwritten::stop},
    {0xc828, "+0xc828", unwritten::stop},
    {0xc82c, "+0xc82c", unwritten::stop},
    {0xcc60, "+0xcc60", unwritten::stop},
    {0xcc74, "+0xcc74", unwritten::stop},
    {0xcc78, "+0xcc78", unwritten::stop},
    {0xcc7c, "+0xcc7c", unwritten::stop},
    {0xd000, "+0xd000", unwritten::stop},
    {0xd004, "+0xd004", unwritten::stop},
    {0xd008, "+0xd008", unwritten::stop},
    {0xd00c, "+0xd00c", unwritten::stop},
    {0xd010, "+0xd010", unwritten::stop},
    {0xd014, "+0xd014", unwritten::stop},
    {0xd414, "+0xd414", unwritten::stop},
    {0xd418, "+0xd418", unwritten::stop},
    {0xd41c, "+0xd41c", unwritten::stop},
    {0xd420, "+0xd420", unwritten::stop},
    {0xd434, "+0xd434", unwritten::stop},
    {0xd800, "+0xd800", unwritten::stop},
    {0xd804, "+0xd804", unwritten::stop},
    {0xd80c, "+0xd80c", unwritten::stop},
    {0xd820, "+0xd820", unwritten::stop},
    {0xd824, "+0xd824", unwritten::stop},
    {0xd828, "+0xd828", unwritten::stop},
    {0xd82c, "+0xd82c", unwritten::stop},
    {0xdc60, "+0xdc60", unwritten::stop},
    {0xdc74, "+0xdc74", unwritten::stop},
    {0xdc78, "+0xdc78", unwritten::stop},
    {0xdc7c, "+0xdc7c", unwritten::stop},
    {0xe000, "+0xe000", unwritten::stop},
    {0xe004, "+0xe004", unwritten::stop},
    {0xe008, "+0xe008", unwritten::stop},
    {0xe00c, "+0xe00c", unwritten::stop},
    {0xe010, "+0xe010", unwritten::stop},
    {0xe014, "+0xe014", unwritten::stop},
    {0xe414, "+0xe414", unwritten::stop},
    {0xe418, "+0xe418", unwritten::stop},
    {0xe41c, "+0xe41c", unwritten::stop},
    {0xe420, "+0xe420", unwritten::stop},
    {0xe434, "+0xe434", unwritten::stop},
    {0xe800, "+0xe800", unwritten::stop},
    {0xe804, "+0xe804", unwritten::stop},
    {0xe80c, "+0xe80c", unwritten::stop},
    {0xe820, "+0xe820", unwritten::stop},
    {0xe824, "+0xe824", unwritten::stop},
    {0xe828, "+0xe828", unwritten::stop},
    {0xe82c, "+0xe82c", unwritten::stop},
    {0xec60, "+0xec60", unwritten::stop},
    {0xec74, "+0xec74", unwritten::stop},
    {0xec78, "+0xec78", unwritten::stop},
    {0xec7c, "+0xec7c", unwritten::stop},
    {0xf000, "+0xf000", unwritten::stop},
    {0xf004, "+0xf004", unwritten::stop},
    {0xf008, "+0xf008", unwritten::stop},
    {0xf00c, "+0xf00c", unwritten::stop},
    {0xf010, "+0xf010", unwritten::stop},
    {0xf014, "+0xf014", unwritten::stop},
    {0xf414, "+0xf414", unwritten::stop},
    {0xf418, "+0xf418", unwritten::stop},
    {0xf41c, "+0xf41c", unwritten::stop},
    {0xf420, "+0xf420", unwritten::stop},
    {0xf434, "+0xf434", unwritten::stop},
    {0xf800, "+0xf800", unwritten::stop},
    {0xf804, "+0xf804", unwritten::stop},
    {0xf80c, "+0xf80c", unwritten::stop},
    {0xf820, "+0xf820", unwritten::stop},
    {0xf824, "+0xf824", unwritten::stop},
    {0xf828, "+0xf828", unwritten::stop},
    {0xf82c, "+0xf82c", unwritten::stop},
    {0xfc60, "+0xfc60", unwritten::stop},
    {0xfc74, "+0xfc74", unwritten::stop},
    {0xfc78, "+0xfc78", unwritten::stop},
    {0xfc7c, "+0xfc7c", unwritten::stop},
    // 0x800AB628: +0x204 0x04000300 below a 5821 (else 0x04400380; libxenon's xenos.c alike), or all
    // ones; then +0x208 0x00180002. Written only.
    {0x204, "+0x204", unwritten::stop},
    {0x208, "+0x208", unwritten::stop},
    // 0x800AF9F0: +0x1A8 0, +0xE6C, +0x3400 (twice, 1 ms apart), +0x3300, +0x340C, +0xF4. Written only.
    {0xe6c, "+0xe6c", unwritten::stop},
    {0x3400, "+0x3400", unwritten::stop},
    {0x3300, "+0x3300", unwritten::stop},
    {0x340c, "+0x340c", unwritten::stop},
    // 0x8010963C: +0x2800-+0x2814, +0x6584 written. 0x800AA1D8 (libxenon's Xe_pReset): +0xF0, the
    // soft reset (RBBM_SOFT_RESET, the Xenon emulator's names), pulsed 0x8064 then 0x11800 and read
    // back after each. Written, and read after written.
    {0x2808, "+0x2808", unwritten::stop},
    {0x280c, "+0x280c", unwritten::stop},
    {0x2810, "+0x2810", unwritten::stop},
    {0x2814, "+0x2814", unwritten::stop},
    {0x6584, "+0x6584", unwritten::stop},
    // 0x801096E0 (as libxenon's xenos.c): +0x4F0 read, bits changed, written back.
    {0x4f0, "+0x4f0", unwritten::rmw},
    // The command processor's reset (0x800ABAE8, libxenon's Xe_pResetCP): +0x7D8, +0x7D0, +0x7F0,
    // +0x774, +0x770, +0x3214, +0x3294, +0x3408, +0x71C, +0x714, +0x700, +0x718, +0x7EC. Written only.
    {0x7d8, "+0x7d8", unwritten::stop},
    {0x7d0, "+0x7d0", unwritten::stop},
    {0x7f0, "+0x7f0", unwritten::stop},
    {0x774, "+0x774", unwritten::stop},
    {0x770, "+0x770", unwritten::stop},
    {0x3214, "+0x3214", unwritten::stop},
    {0x3294, "+0x3294", unwritten::stop},
    {0x3408, "+0x3408", unwritten::stop},
    {0x71c, "+0x71c", unwritten::stop},
    {0x714, "+0x714", unwritten::stop},
    {0x700, "+0x700", unwritten::stop},
    {0x718, "+0x718", unwritten::stop},
    {0x7ec, "+0x7ec", unwritten::stop},
    // 0x800AB860: +0x704 read, bit 31 set and cleared around a reset, the rest passed on.
    {0x704, "+0x704", unwritten::rmw},
    // The 4532 kernel's video driver (0x800A0000-0x800C0000, and its set-up at 0x80109240): every
    // register it writes, found by reading its code (stores through the GPU's mapping, 0x7FC80000).
    // Written; kept, read back as written; their roles are not modelled.
    {0x1170, "+0x1170", unwritten::stop},
    {0x1178, "+0x1178", unwritten::stop},
    {0x117c, "+0x117c", unwritten::stop},
    {0x1180, "+0x1180", unwritten::stop},
    {0x214, "+0x214", unwritten::stop},
    {0x2840, "+0x2840", unwritten::stop},
    {0x2844, "+0x2844", unwritten::stop},
    {0x2848, "+0x2848", unwritten::stop},
    {0x3c00, "+0x3c00", unwritten::stop},
    {0x3c40, "+0x3c40", unwritten::stop},
    {0x3c44, "+0x3c44", unwritten::stop},
    {0x3c48, "+0x3c48", unwritten::stop},
    {0x3c54, "+0x3c54", unwritten::stop},
    {0x3c58, "+0x3c58", unwritten::stop},
    {0x3c5c, "+0x3c5c", unwritten::stop},
    {0x3c60, "+0x3c60", unwritten::stop},
    {0x3c6c, "+0x3c6c", unwritten::stop},
    {0x3c70, "+0x3c70", unwritten::stop},
    {0x3c74, "+0x3c74", unwritten::stop},
    {0x3c78, "+0x3c78", unwritten::stop},
    {0x3c7c, "+0x3c7c", unwritten::stop},
    {0x3c80, "+0x3c80", unwritten::stop},
    {0x3c84, "+0x3c84", unwritten::stop},
    {0x3c88, "+0x3c88", unwritten::stop},
    {0x3c8c, "+0x3c8c", unwritten::stop},
    {0x3c90, "+0x3c90", unwritten::stop},
    {0x3c94, "+0x3c94", unwritten::stop},
    {0x3cb4, "+0x3cb4", unwritten::stop},
    {0x4a0, "+0x4a0", unwritten::stop},
    {0x6000, "+0x6000", unwritten::stop},
    {0x6004, "+0x6004", unwritten::stop},
    {0x6008, "+0x6008", unwritten::stop},
    {0x600c, "+0x600c", unwritten::stop},
    {0x6010, "+0x6010", unwritten::stop},
    {0x6014, "+0x6014", unwritten::stop},
    {0x6018, "+0x6018", unwritten::stop},
    {0x601c, "+0x601c", unwritten::stop},
    {0x6020, "+0x6020", unwritten::stop},
    {0x6028, "+0x6028", unwritten::rmw}, // read-modify-written before written (0x800B9974 sets bit 0)
    {0x6030, "+0x6030", unwritten::stop},
    {0x6038, "+0x6038", unwritten::stop},
    {0x603c, "+0x603c", unwritten::stop},
    {0x6040, "+0x6040", unwritten::stop},
    {0x6044, "+0x6044", unwritten::stop},
    {0x6048, "+0x6048", unwritten::stop},
    {0x604c, "+0x604c", unwritten::stop},
    {0x6050, "+0x6050", unwritten::stop},
    {0x60e0, "+0x60e0", unwritten::stop},
    {0x60e8, "+0x60e8", unwritten::stop},
    {0x60ec, "+0x60ec", unwritten::stop},
    {0x6100, "+0x6100", unwritten::stop},
    {0x6104, "+0x6104", unwritten::stop},
    {0x6108, "+0x6108", unwritten::stop},
    {0x610c, "+0x610c", unwritten::stop},
    {0x6110, "+0x6110", unwritten::stop},
    {0x6120, "+0x6120", unwritten::stop},
    {0x6124, "+0x6124", unwritten::stop},
    {0x6128, "+0x6128", unwritten::stop},
    {0x612c, "+0x612c", unwritten::stop},
    {0x6130, "+0x6130", unwritten::stop},
    {0x6134, "+0x6134", unwritten::stop},
    {0x6138, "+0x6138", unwritten::stop},
    {0x6144, "+0x6144", unwritten::stop},
    {0x6148, "+0x6148", unwritten::stop},
    {0x6380, "+0x6380", unwritten::stop},
    {0x6384, "+0x6384", unwritten::stop},
    {0x6484, "+0x6484", unwritten::stop},
    {0x6488, "+0x6488", unwritten::stop},
    {0x6490, "+0x6490", unwritten::stop},
    {0x6494, "+0x6494", unwritten::stop},
    {0x649c, "+0x649c", unwritten::stop},
    {0x64a0, "+0x64a0", unwritten::stop},
    {0x64c0, "+0x64c0", unwritten::stop},
    {0x6524, "+0x6524", unwritten::stop},
    {0x6528, "+0x6528", unwritten::stop},
    {0x652c, "+0x652c", unwritten::stop},
    {0x6534, "+0x6534", unwritten::stop},
    {0x6538, "+0x6538", unwritten::stop},
    {0x653c, "+0x653c", unwritten::stop},
    {0x6540, "+0x6540", unwritten::stop},
    {0x6550, "+0x6550", unwritten::stop},
    {0x6578, "+0x6578", unwritten::stop},
    {0x657c, "+0x657c", unwritten::stop},
    {0x6580, "+0x6580", unwritten::stop},
    {0x6590, "+0x6590", unwritten::stop},
    {0x6594, "+0x6594", unwritten::stop},
    {0x65a0, "+0x65a0", unwritten::stop},
    {0x65b0, "+0x65b0", unwritten::stop},
    {0x65b4, "+0x65b4", unwritten::stop},
    {0x65b8, "+0x65b8", unwritten::stop},
    {0x65c0, "+0x65c0", unwritten::stop},
    {0x65c4, "+0x65c4", unwritten::stop},
    {0x65c8, "+0x65c8", unwritten::stop},
    {0x65cc, "+0x65cc", unwritten::stop},
    {0x65d0, "+0x65d0", unwritten::stop},
    {0x65dc, "+0x65dc", unwritten::stop},
    {0x65e8, "+0x65e8", unwritten::stop},
    {0x6cbc, "+0x6cbc", unwritten::stop},
    {0x70c, "+0x70c", unwritten::stop},
    {0x7900, "+0x7900", unwritten::stop},
    {0x7910, "+0x7910", unwritten::stop},
    {0x7938, "+0x7938", unwritten::stop},
    {0x793c, "+0x793c", unwritten::stop},
    {0x7950, "+0x7950", unwritten::stop},
    {0x7954, "+0x7954", unwritten::stop},
    {0x7e0, "+0x7e0", unwritten::stop},
    {0x7e4, "+0x7e4", unwritten::stop},
    {0x7e8, "+0x7e8", unwritten::stop},
    {0xe0, "+0xe0", unwritten::stop},
    {0xed0, "+0xed0", unwritten::stop},
    {0xed8, "+0xed8", unwritten::stop},
};

block xenos_bridge() {
    return {"PCI Xenos bridge BAR0", bridge_registers,
            "xbox360 Xenos bridge register written: kept, no effect modelled",
            "xbox360 Xenos bridge register read back as last written",
            "xbox360 Xenos bridge register read before written (a flush read): 0",
            "xbox360 Xenos bridge scratch register read before written: power-on value unknown, 0",
            "xbox360 Xenos bridge register read-modify-written before written: power-on value unknown, 0"};
}

// The PCI bridge's own registers (0:0.0 BAR0, 0xEA000000), as the 4532 kernel (0x80107200) and
// Linux's xenon_iic_init_IRQ set them up: +0x0 written 0 then 3, +0x4 0x40000000, +0xC (Linux: the
// interrupt mask; the kernel writes all ones, Linux 0). Then sixteen interrupt routing slots from
// +0x10, one per source (Linux's xenon_pci_irq_map: 0 the clock, 1 the DVD drive's SATA, 2 the hard
// disk's, 3 the SMC, 4-7 USB, 10 Ethernet, 11 XMA, 12 audio, 13 the flash controller): bit 23
// enables, bit 21 latched, bits 8-13 the target threads, bit 7 level-sensitive, bits 0-5 the vector
// divided by 4. core::pci_interrupt reads them.
static constexpr declared pci_bridge_registers[] = {
    {0x00, "+0x0", unwritten::stop},
    {0x04, "+0x4", unwritten::stop},
    {0x0c, "+0xC", unwritten::stop},
    {0x10, "slot 0 (clock)", unwritten::stop},
    {0x14, "slot 1 (DVD SATA)", unwritten::stop},
    {0x18, "slot 2 (hard disk SATA)", unwritten::stop},
    {0x1c, "slot 3 (SMC)", unwritten::stop},
    {0x20, "slot 4 (OHCI 0)", unwritten::stop},
    {0x24, "slot 5 (EHCI 0)", unwritten::stop},
    {0x28, "slot 6 (OHCI 1)", unwritten::stop},
    {0x2c, "slot 7 (EHCI 1)", unwritten::stop},
    {0x30, "slot 8", unwritten::stop},
    {0x34, "slot 9", unwritten::stop},
    {0x38, "slot 10 (Ethernet)", unwritten::stop},
    {0x3c, "slot 11 (XMA)", unwritten::stop},
    {0x40, "slot 12 (audio)", unwritten::stop},
    {0x44, "slot 13 (flash controller)", unwritten::stop},
    {0x48, "slot 14", unwritten::stop},
    {0x4c, "slot 15", unwritten::stop},
};

block pci_bridge() {
    return {"PCI bridge BAR0", pci_bridge_registers, "xbox360 PCI bridge register written: kept",
            "xbox360 PCI bridge register read back as last written",
            "xbox360 PCI bridge register read before written (a flush read): 0",
            "xbox360 PCI bridge scratch register read before written: power-on value unknown, 0",
            "xbox360 PCI bridge register read-modify-written before written: power-on value unknown, 0"};
}

block xenos_gpu() {
    return {"PCI Xenos GPU BAR0", gpu_registers, "xbox360 Xenos GPU register written: kept, no effect modelled",
            "xbox360 Xenos GPU register read back as last written",
            "xbox360 Xenos GPU register read before written (a flush read): 0",
            "xbox360 Xenos GPU scratch register read before written: power-on value unknown, 0",
            "xbox360 Xenos GPU register read-modify-written before written: power-on value unknown, 0"};
}

// PCI 1:9.0's BAR0 (0xEA001600), the audio controller: four registers in libxenon's driver
// (drivers/xenon_sound/sound.c, documentation only): +0x0 the descriptor list's physical address,
// +0x4 the last valid descriptor (bits 8-12; read: the read descriptor in bits 0-4 and the current
// one's remaining length in 16-31), +0x8 control (0, 0x2000000, 0x1D08001C, then bit 24 to run),
// +0xC a setting (0x1C). The 4532 kernel (0x80107770), after the DAC's GPIO reset, read-modify-
// writes +0xC, setting bits 4-5 to 01 and passing the rest on; its start (0x800EF908) read-modify-
// writes +0x8 first, setting bit 25. The Xenon emulator (documentation only, not checked on a
// console) gives the BAR 0x40 bytes. The kernel's driver (0x800EF700-
// 0x800F0488) drives a second engine at +0x10-+0x1C the same way (+0x10 its descriptor list,
// +0x18 its control: bit 25 set, the list, bits 26-28, bit 24 to run; to stop, bit 24 cleared and
// bit 0 awaited), with bit 12 of +0xC its own as bit 11 is the first's. Its set-up (0x800F03D0)
// writes +0x1C 0x02009900, and the start ORs in bit 1 from a flag: an IEC 60958 channel status's
// first word would read linear PCM (or not, bit 1) at 48 kHz (byte 3), so the second engine is the
// digital (S/PDIF) output (inferred). Nothing gives the rest of the BAR.
static constexpr declared audio_registers[] = {
    {0x0, "+0x0 (descriptor list address)", unwritten::stop},
    {0x4, "+0x4 (descriptor positions)", unwritten::stop},
    {0x8, "+0x8 (control)", unwritten::rmw},
    {0xc, "+0xC (setting)", unwritten::rmw},
    {0x10, "+0x10 (second engine: descriptor list address)", unwritten::stop},
    {0x14, "+0x14 (second engine: descriptor positions)", unwritten::stop},
    {0x18, "+0x18 (second engine: control)", unwritten::rmw},
    {0x1c, "+0x1C (second engine: channel status, inferred)", unwritten::stop},
};

block audio() {
    return {"PCI audio controller BAR0", audio_registers,
            "xbox360 audio controller register written: kept, no playback modelled",
            "xbox360 audio controller register read back as last written",
            "xbox360 audio controller register read before written (a flush read): 0",
            "xbox360 audio controller scratch register read before written: power-on value unknown, 0",
            "xbox360 audio controller register read-modify-written before written: power-on value unknown, 0"};
}

// PCI 1:0.0's BAR0 (0xEA001800), the XMA decoder. The 4532 kernel's driver (set-up 0x800EE000,
// interrupt 0x800EDEF0, the context exports 0x800ED900-0x800EDEEC) and Xenia's register table
// (xma_register_table.inc, documentation only: its word index 0x600 + n is +4n here) name them.
// Set-up: +0x4 read-modify-written (bit 1 cleared, later bits 1 then 0 set; the exports take
// bits 0-1 both set as "running"), +0x208 written 1, 2, 4, +0x0 the physical address of 320
// 64-byte contexts, +0x10C written 1, 2, 4, every context locked (+0x240, ten words of 32 bits)
// and cleared (+0x280), +0x20 written 0 then bits 6, 7 and 5 set, +0x110 written 1 on one path.
// The interrupt reads its status at +0x8 (bits 0-2) and acknowledges each bit at +0x208 (bit 0
// also writes 2 to +0x210). Xenia: +0x18 the context being decoded, +0x1C the next; the exports
// read it (low 9 bits) to wait for a context to finish, and read +0x40 (ten words, a bit per
// context: running, inferred) before locking one. No decoding is modelled: a kick (+0x140,
// ten words) and those status reads stay undeclared and stop the machine.
static constexpr declared xma_registers[] = {
    {0x000, "+0x0 (context array address)", unwritten::stop},
    {0x004, "+0x4 (control)", unwritten::rmw},
    {0x008, "+0x8 (interrupt status)", unwritten::stop},
    {0x018, "+0x18 (current context)", unwritten::stop},
    {0x020, "+0x20", unwritten::stop},
    {0x10c, "+0x10C", unwritten::stop},
    {0x110, "+0x110", unwritten::stop},
    {0x208, "+0x208 (interrupt acknowledge)", unwritten::stop},
    {0x210, "+0x210", unwritten::stop},
    {0x240, "+0x240 (lock, contexts 0-31)", unwritten::stop},
    {0x244, "+0x244 (lock, contexts 32-63)", unwritten::stop},
    {0x248, "+0x248 (lock, contexts 64-95)", unwritten::stop},
    {0x24c, "+0x24C (lock, contexts 96-127)", unwritten::stop},
    {0x250, "+0x250 (lock, contexts 128-159)", unwritten::stop},
    {0x254, "+0x254 (lock, contexts 160-191)", unwritten::stop},
    {0x258, "+0x258 (lock, contexts 192-223)", unwritten::stop},
    {0x25c, "+0x25C (lock, contexts 224-255)", unwritten::stop},
    {0x260, "+0x260 (lock, contexts 256-287)", unwritten::stop},
    {0x264, "+0x264 (lock, contexts 288-319)", unwritten::stop},
    {0x280, "+0x280 (clear, contexts 0-31)", unwritten::stop},
    {0x284, "+0x284 (clear, contexts 32-63)", unwritten::stop},
    {0x288, "+0x288 (clear, contexts 64-95)", unwritten::stop},
    {0x28c, "+0x28C (clear, contexts 96-127)", unwritten::stop},
    {0x290, "+0x290 (clear, contexts 128-159)", unwritten::stop},
    {0x294, "+0x294 (clear, contexts 160-191)", unwritten::stop},
    {0x298, "+0x298 (clear, contexts 192-223)", unwritten::stop},
    {0x29c, "+0x29C (clear, contexts 224-255)", unwritten::stop},
    {0x2a0, "+0x2A0 (clear, contexts 256-287)", unwritten::stop},
    {0x2a4, "+0x2A4 (clear, contexts 288-319)", unwritten::stop},
};

block xma() {
    return {"PCI XMA decoder BAR0", xma_registers,
            "xbox360 XMA decoder register written: kept, no decoding modelled",
            "xbox360 XMA decoder register read back as last written",
            "xbox360 XMA decoder register read before written (a flush read): 0",
            "xbox360 XMA decoder scratch register read before written: power-on value unknown, 0",
            "xbox360 XMA decoder register read-modify-written before written: power-on value unknown, 0"};
}

} // namespace XBOX360::BAR
