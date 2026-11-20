#include "pc_bus.h"
#include "component/cpu/x86/x86_disassembler.h"
#include "helpers/debugger/debugger.h"
#include "helpers/debugger/gdbstub.h"
#include <cstdio>

namespace PC {

static void debugger_read_memory(void *ptr, u32 addr, void *dest)
{
    auto *th = static_cast<core *>(ptr);
    auto *out = static_cast<u8 *>(dest);
    for (u32 i = 0; i < 16; i++) out[i] = th->mem_read8(addr + i);
}

static u32 debugger_translate(void *ptr, u32 va)
{
    auto *th = static_cast<core *>(ptr);
    auto &r = th->cpu.regs();
    if (!(r.CR0 & 0x80000000u)) return va;
    auto rd32 = [th](u32 addr) {
        return static_cast<u32>(th->mem_read8(addr)) |
               (static_cast<u32>(th->mem_read8(addr + 1)) << 8) |
               (static_cast<u32>(th->mem_read8(addr + 2)) << 16) |
               (static_cast<u32>(th->mem_read8(addr + 3)) << 24);
    };
    const u32 pde = rd32((r.CR3 & 0xFFFFF000u) + ((va >> 20) & 0xFFCu));
    if (!(pde & 1)) return va;
    const u32 pte = rd32((pde & 0xFFFFF000u) + ((va >> 10) & 0xFFCu));
    if (!(pte & 1)) return va;
    return (pte & 0xFFFFF000u) | (va & 0xFFFu);
}

static void debugger_fill_cpu(void *ptr, disassembly_view &dv)
{
    auto *th = static_cast<core *>(ptr);
    const auto &r = th->cpu.regs();
    const u32 values[] = {
        r.EAX, r.ECX, r.EDX, r.EBX, r.ESP, r.EBP, r.ESI, r.EDI,
        r.EIP, r.F.pack(), r.CS, r.SS, r.DS, r.ES, r.FS, r.GS
    };
    for (u32 i = 0; i < sizeof(values) / sizeof(values[0]); i++)
        dv.cpu.regs[i].int32_data = values[i];
}

// VGA window: a CPU read there reloads the plane latches.
static u32 debugger_read_code(void *ptr, u32 linear)
{
    auto *th = static_cast<core *>(ptr);
    u32 physical;
    if (!th->cpu.peek_translate(linear, physical)) return 0xFF;
    if (physical >= 0xA0000 && physical < 0xC0000) return 0xFF;
    return th->mem_read8_debug(physical);
}

static void debugger_disassemble(void *ptr, disassembly_view &, disassembly_entry &entry)
{
    auto *th = static_cast<core *>(ptr);
    X86::dasm_mode mode{};
    th->cpu.visit([&mode](auto &cpu) {
        mode.cs_base = cpu.segd[X86::SEG_CS].base;
        mode.code32 = cpu.segd[X86::SEG_CS].db;
        mode.cpu = cpu.variant;
    });
    jsm_debug_read_trace rt{};
    rt.ptr = th;
    rt.read_trace = &debugger_read_code;
    X86::disassemble_entry(mode, rt, entry);
}

static disassembly_vars debugger_cpu_vars(void *ptr, disassembly_view &)
{
    auto *th = static_cast<core *>(ptr);
    disassembly_vars vars{};
    vars.current_clock_cycle = th->clock.master_cycles;
    vars.address_of_executing_instruction =
        th->cpu.visit([](auto &cpu) { return cpu.segd[X86::SEG_CS].base + cpu.regs.EIP; });
    return vars;
}

void core::setup_debugger_interface(debugger_interface &intf)
{
    intf.supported_by_core = true;
    intf.smallest_step = 1;
    intf.views.reserve(2);

    auto disassembly = intf.make_view(dview_disassembly);
    auto &dv = disassembly.get().disassembly;
    dv.mem_end = 0xFFFFFFFFu;
    dv.addr_column_size = 8;
    dv.processor_name.sprintf("i386");
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    dv.gdb_arch = "i386";
    dv.gdb_feature = "org.gnu.gdb.i386.core";
#endif
    static const char *names[] = {
        "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi",
        "eip", "eflags", "cs", "ss", "ds", "es", "fs", "gs"
    };
    for (u32 i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        auto &reg = dv.cpu.regs.emplace_back();
        snprintf(reg.name, sizeof(reg.name), "%s", names[i]);
        reg.kind = RK_int32;
        reg.index = i;
    }
    dv.fill_view = {this, &debugger_fill_cpu};
    dv.get_disassembly_vars = {this, &debugger_cpu_vars};
    dv.get_disassembly = {this, &debugger_disassemble};
    dv.breakpoints.bind(&cpu_breakpoints);

    auto memory = intf.make_view(dview_memory);
    memory.get().memory.add_module("PC physical memory", 0, 8, 0, 0xFFFFFFFFu,
                                   this, &debugger_read_memory);
    gdb_va_translate = &debugger_translate;
    gdb_va_translate_ctx = this;
}

} // namespace PC
