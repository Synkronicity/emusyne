#pragma once

#include <cassert>

#include "helpers/int.h"
#include "helpers/debug.h"
#include "helpers/scheduler.h"
#include "helpers/debugger/debuggerdefs.h"
#include "helpers/debugger/debugger.h"

#include "sh2_opcodes.h"

struct serialized_state;


namespace SH7604 {

// data misses are non-blocking, SH-1/SH-2 programming manual 7.4-7.5: the fill burst runs
// behind the CPU, while code fetches wait for the burst; the missed word arrives last.
enum bus_access : u8 { BUS_FILL = 0, BUS_READ = 1, BUS_WRITE = 2, BUS_IFILL = 3, BUS_IFETCH = 4 };

// SH2 = 3/7 MCLK
static constexpr u64 BUS_U = 7;
static constexpr u64 BUS_MCLK = 3;
static constexpr u32 BUS_POSTED = 0x80000000u;

struct memaccess_t {
    void *ptr{};
    u64 (*read8)(void *, u32 addr, bool *success){};
    u64 (*read16)(void *, u32 addr, bool *success){};
    u64 (*read32)(void *, u32 addr, bool *success){};
    void (*write8)(void *, u32 addr, u64 val, bool *success){};
    void (*write16)(void *, u32 addr, u64 val, bool *success){};
    void (*write32)(void *, u32 addr, u64 val, bool *success){};
    u64 (*read8_debug)(void *, u32 addr, bool *success){};
    u64 (*read16_debug)(void *, u32 addr, bool *success){};
    u64 (*read32_debug)(void *, u32 addr, bool *success){};
    void (*write8_debug)(void *, u32 addr, u64 val, bool *success){};
    void (*write16_debug)(void *, u32 addr, u64 val, bool *success){};
    void (*write32_debug)(void *, u32 addr, u64 val, bool *success){};
    u32 (*access_cost)(void *, u32 phys, u8 kind, u8 sz){};
};

union regs_SR {
    struct {
        u32 T : 1;
        u32 S : 1;
        u32 _ : 2;
        u32 IMASK : 4;
        u32 Q : 1;
        u32 M : 1;
        u32 _2 : 22;
    };
    u32 u{};
};

struct REGS {
    void SR_set(u32 val);
    [[nodiscard]] u32 SR_get() const;

    u32 R[16]{};
    u32 GBR{};
    u32 VBR{};
    regs_SR SR{};
    u32 MACL{};
    u32 MACH{};
    u32 PR{};
    u32 PC{};

    u16 ICR{};
    u16 IPRA{};
    u16 IPRB{};
    u16 VCRA{};
    u16 VCRB{};
    u16 VCRC{};
    u16 VCRD{};
    u16 VCRWDT{};
    u32 VCRDIV{};
    u16 VCRDMA0{};
    u16 VCRDMA1{};
};

#define SH2I_NUM 16

enum IRQ_SOURCES {
    IRQ_nmi = 0,
    IRQ_irl,
    IRQ_divu_ovfi,
    IRQ_wdt_iti,
    IRQ_ref_rcmi,
    IRQ_ref_rovi,
    IRQ_sci_eri,
    IRQ_sci_rxi,
    IRQ_sci_txi,
    IRQ_sci_tei,
    IRQ_frt_ici,
    IRQ_frt_ocia,
    IRQ_frt_ocib,
    IRQ_frt_ovi,
    IRQ_dmac_dmte0,
    IRQ_dmac_dmte1,
};

static constexpr char IRQ_NAMES[SH2I_NUM][40] = {
    "00 NMI", "01 IRL", "02 DIVU ovfi", "03 WDT iti",
    "04 REF rcmi", "05 REF rovi", "06 SCI eri", "07 SCI rxi",
    "08 SCI txi", "09 SCI tei", "10 FRT ici", "11 FRT ocia",
    "12 FRT ocib", "13 FRT ovi", "14 DMAC dmte0", "15 DMAC dmte1",
};

struct IRQ_SOURCE {
    IRQ_SOURCES source{};
    u32 priority{};
    u32 sub_priority{};
    u32 raised{};
    u32 intevt{};
};

void init_interrupt_struct(IRQ_SOURCE interrupt_sources[], IRQ_SOURCE *interrupt_map[]);

struct alignas(64) line_block {
    ins_t op[8]{};
    u8 cyc[8]{};
    u16 hz[8]{};
    u8 ra[8]{};
    u8 valid{};
};
static_assert(sizeof(ins_t) == 16, "ins_t must stay 16 bytes (two per cache line pair)");
static_assert(sizeof(line_block) == 192, "line_block metadata must fit existing padding");

struct core;

}
