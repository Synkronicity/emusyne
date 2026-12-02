// PC machines in turn in one process, as the GUI goes from game to game: each one sets up the x86
// host MMU, installs its memory in the resident VM and runs there, then is shut down, its memory
// removed and the machine deleted, in the frontends' order. The process's address space must come
// back each time: every later machine ends within a GiB of where the first ended (one machine's
// windows and dispatch hold well over a hundred GiB).
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include <cstdio>
#include <mach/mach.h>

namespace {
u64 virtual_bytes() {
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    return task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS
        ? info.virtual_size : 0;
}

int payload(void *) { return 0; }

int one_machine(u64 &held) {
    system_config cfg{};
    cfg.pc_execution.native = true;
    cfg.pc_execution.asynchronous = false;
    cfg.pc_execution.hot_threshold = 0;
    cfg.pc_execution.duration_divisor = 2200;
    cfg.pc_cpu = i32(PC::cpu_kind::pentium3); cfg.pc_bios = 1; cfg.pc_ram_mb = 16; cfg.pc_cpu_mhz = 400;
    auto *machine = new PC::core(cfg);
    machine->reset();
    if (!machine->host_mmu_enabled || !el1::install_pc_memory()) {
        delete machine;
        return 4;
    }
    held = virtual_bytes();
    X86::host_mmu::flush();
    const int status = el1::enter(payload, machine);
    const bool shutdown = el1::shutdown();
    el1::remove_pc_memory();
    delete machine;
    return status || !shutdown ? 1 : 0;
}
}

int main() {
    if (!el1::prepare_pc_memory()) {
        std::fprintf(stderr, "machines in turn: cannot prepare the process's memory\n");
        return 3;
    }
    el1::mark_process_layout();
    u64 first = 0;
    int failed = 0;
    for (unsigned n = 1; n <= 3; ++n) {
        u64 held = 0;
        const int rc = one_machine(held);
        const u64 after = virtual_bytes();
        std::printf("machine %u: rc=%d, address space %.1f GiB while it ran, %.1f GiB after\n", n, rc,
                    held / 1073741824.0, after / 1073741824.0);
        failed += rc != 0;
        if (n == 1) first = after;
        else if (after > first + (u64{1} << 30)) {
            std::printf("  %.1f GiB more than after the first machine\n", (after - first) / 1073741824.0);
            ++failed;
        }
    }
    std::printf("machines in turn %s\n", failed ? "FAIL" : "PASS");
    return failed ? 1 : 0;
}
