// Run the upstream architectural MMU contracts through the production Windows PC backend.
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <thread>

namespace {
void put32(PC::core &pc,u32 a,u32 v) { std::memcpy(pc.ram_at(a),&v,4); }

// Run to `cycles` from now. The WHP CPU's clock follows host time, so a run can overshoot its
// budget (the first entry's setup charges ~14M cycles); run_for_cycles carries that as debt and
// skips the later short runs. A tagged deadline event runs to an absolute time instead.
void run_cycles(PC::core &pc,u64 cycles) {
    pc.scheduler.only_add_abs_w_tag(pc.clock.master_cycles+cycles,0,nullptr,
        [](void *,u64,u64,u32) {},nullptr,9);
    pc.scheduler.run_til_tag<false,scheduler_execution::bus_cpu_split>(9);
}
#include "whp_pc_mtrr_tests.inc"
#include "whp_pc_pse_tests.inc"

int run(bool pse,bool native) {
    system_config config{};
    // Compile at the first entry, on this thread: the native checks need fixed adoption points.
    config.pc_execution.native=native;config.pc_execution.asynchronous=false;
    config.pc_execution.hot_threshold=0;
    config.pc_cpu=static_cast<i32>(PC::cpu_kind::pentium3);
    config.pc_bios=1;config.pc_ram_mb=16;config.pc_cpu_mhz=200;
    auto *machine=new PC::core(config);auto &pc=*machine;auto &cpu=pc.cpu.pentium.cpu_p3;
    pc.reset();pc.scheduler.run.func[1]=pc.scheduler.run.func[0];
    if(!pc.host_mmu_enabled || !el1::install_pc_memory())return 4;
    // Identity-map the first 4 MiB for code, exception delivery and page tables.
    put32(pc,0x1000,0x2007);
    for(u32 n=0;n<1024;++n)put32(pc,0x2000+n*4,(n<<12)|0x67);
    cpu.regs=X86::REGS{};cpu.regs.F.unpack(2);
    cpu.regs.ESP=0x18000;cpu.regs.CR3=0x1000;cpu.regs.CR0=0x80000001;
    cpu.regs.CR4=0x600;cpu.regs.CS=8;
    cpu.regs.SS=cpu.regs.DS=cpu.regs.ES=cpu.regs.FS=cpu.regs.GS=0x10;
    for(auto &d:cpu.segd) {
        d.base=0;d.limit=0xffffffff;d.db=d.wr=d.valid=d.flat=d.flat_write=true;d.pl=0;
    }
    cpu.set_x87_mode(X87::core::DIRECT_HARDWARE);cpu.native_mask_refresh();
    if(pse)prepare_pse(pc);else prepare_mtrr(pc);
    X86::host_mmu::flush();
    int result;u32 checks,failures;
    if(pse) {
        pse_context context{&pc,native};result=el1::enter(pse_payload,&context);
        checks=context.checks;failures=context.failures;
    } else {
        mtrr_context context{&pc,native};result=el1::enter(mtrr_payload,&context);
        checks=context.checks;failures=context.failures;
    }
    const auto counts=cpu.native_debug();
    std::printf("WHP %s tier=%s checks=%u failures=%u native=%llu result=%d %s\n",
        pse?"PSE":"MTRR/PAT",native?"native":"ci",checks,failures,
        static_cast<unsigned long long>(counts.entries_native),result,
        !result && !failures?"PASS":"FAIL");
    if(!el1::shutdown())result=1;
    el1::remove_pc_memory();delete machine;
    return result || failures?1:0;
}
}

int main(int argc,char **argv) {
    if(argc!=3 || (std::string_view(argv[1])!="pse" && std::string_view(argv[1])!="mtrr") ||
       (std::string_view(argv[2])!="ci" && std::string_view(argv[2])!="native"))return 2;
    const bool pse=std::string_view(argv[1])=="pse",native=std::string_view(argv[2])=="native";
    _putenv_s("PC_CI_PARA_STATS","1");
    _putenv_s("PC_HOST_MMU","1");
    if(!el1::prepare_pc_memory())return 3;
    int result=1;std::thread worker([&]{result=run(pse,native);});worker.join();return result;
}
