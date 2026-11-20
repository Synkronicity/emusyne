#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "pc_whp.h"
#include "whp_runtime.h"
#include "whp_heap_memory.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include <cstdio>
#include <cstring>

namespace {
PC::core *machine;
int payload(void *) {
    if (!whp::resident()) return 1;
    machine->scheduler.run_for_cycles(10000);
    return 0;
}

bool add_export(const wchar_t *module_name, const char *name) {
    HMODULE module = GetModuleHandleW(module_name);
    return module && whp::add_module(reinterpret_cast<void *>(GetProcAddress(module, name)));
}
}

int main() {
    _putenv_s("PC_HOST_MMU", "1");
    if (!whp::heap_memory::initialize() || !whp::prepare_pc_memory()) return 2;
    system_config config{};
    config.pc_cpu = static_cast<i32>(PC::cpu_kind::pentium2);
    config.pc_bios = 1; config.pc_ram_mb = 16; config.pc_cpu_mhz = 200;
    config.pc_execution.native = false;
    config.pc_execution.asynchronous = false;
    config.pc_execution.hot_threshold = 0;
    machine = new PC::core(config);
    machine->reset();
    machine->scheduler.run.func[1] = machine->scheduler.run.func[0];
    std::fprintf(stderr, "[whp-pc-smoke] constructed pc=%p host-mmu=%u\n", machine, machine->host_mmu_enabled);
    if (!machine->host_mmu_enabled || !whp::install_pc_memory()) return 3;
    // Real-mode program: MOV AX,1234h; INC AX; JMP $.
    const unsigned char program[] = {0xb8, 0x34, 0x12, 0x40, 0xeb, 0xfe};
    std::memcpy(machine->ram_at(0x10000), program, sizeof(program));
    machine->cpu.visit([](auto &cpu) {
        cpu.regs.CS = 0x1000; cpu.regs.EIP = 0;
        cpu.segd[1].base = 0x10000;
    });
    if (!whp::heap_memory::register_allocations() ||
        !add_export(L"ucrtbase.dll", "memcpy") ||
        !add_export(L"kernel32.dll", "QueryPerformanceCounter") ||
        !whp::add_memory(reinterpret_cast<void *>(0x7ffe0000), 4096, false)) return 4;
    const int result = whp::enter(payload, nullptr);
    const auto eax = machine->cpu.regs().EAX;
    std::fprintf(stderr, "[whp-pc-smoke] result=%d eax=%08x expected=00001235\n", result, eax);
    const bool stopped = whp::shutdown();
    whp::remove_pc_memory();
    if (stopped) delete machine;
    return result == 0 && eax == 0x1235 && stopped ? 0 : 1;
}
