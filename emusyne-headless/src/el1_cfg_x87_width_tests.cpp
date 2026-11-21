// Real EL1 CI/JIT differential execution of width joins, operand diamonds and loops.
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

namespace X86 {
template<variants V> struct x86_region_test_access {
    static bool installed(core<V> &cpu,u32 entry) {
        for(const auto &[key,owner]:cpu.persistent_current)
            if(owner->start_linear==entry && owner->region_data() &&
               owner->region_data()->graph.blocks.size()>=3 && owner->native_live && owner->native)return true;
        return false;
    }
};
template<variants V> bool width_graph_installed(core<V> &cpu,u32 entry) { return x86_region_test_access<V>::installed(cpu,entry); }
}

namespace {
constexpr u32 pd=0x1000,pt=0x2000,code=0x10000,source=0x40000,done=0x44000;
struct operation { u8 op,modrm; };
struct snapshot {
    std::array<u32,8> gpr{},narrow{};
    std::array<u64,8> wide{},mmx{},ext_low{};
    std::array<u16,8> ext_high{};
    std::array<u8,8> tags{};
    std::array<u8,32> output{};
    u64 mask{};
    u32 flags{},eip{},fip{},fdp{},cr2{},done_value{};
    u16 sw{},cw{},fop{},fis{},fds{};
    u8 top{},width{},raw{};
    bool operator==(const snapshot &) const = default;
};
struct context {
    PC::core *pc; u32 rc; bool native{}; std::vector<operation> operations;
    std::vector<snapshot> reference; u32 cases{},failures{},compiled{};
};
void put32(PC::core &pc,u32 addr,u32 n){std::memcpy(pc.ram_at(addr),&n,4);}
u32 get32(PC::core &pc,u32 addr){u32 n;std::memcpy(&n,pc.ram_at(addr),4);return n;}

std::vector<u8> program(operation op,u32 shape) {
    // Shape 0 keeps unknown entry operands; shape 1 joins F32/F64 loads;
    // shape 2 proves F64 on both arms; shape 3 carries widths around a backedge.
    std::vector<u8> b{0x85,0xd2,0x74,0x04};
    if(shape==0)b.insert(b.end(),{0xd9,0xe0}); // fchs
    else b.insert(b.end(),{0xdd,0x06}); // fld m64
    b.insert(b.end(),{0xeb,0x02});
    if(shape==0)b.insert(b.end(),{0xd9,0xe1}); // fabs
    else b.insert(b.end(),{u8(shape==2?0xdd:0xd9),0x06});
    b.insert(b.end(),{op.op,op.modrm});
    // Publish a result through a faultable memory operation as well as the graph exit.
    b.insert(b.end(),{0xdd,0x56,0x10}); // fst m64 [esi+16]
    if(shape==3){
        b.insert(b.end(),{0xdd,0xd8,0x49,0x75,0}); // fstp st0; dec ecx; jnz entry
        b.back()=u8(-i32(b.size()));
    }
    b.insert(b.end(),{0xc7,0x07,1,0,0,0,0xeb,0xfe});
    return b;
}

// Constant-evaluated (round-to-nearest). Computing these at run time would inherit the
// guest rounding mode the previous fixture left in the host FPCR.
constexpr std::array<u64,8> initial_wide=[]{
    std::array<u64,8> values{};
    for(u32 n=0;n<8;++n)values[n]=std::bit_cast<u64>(n+1.2500000000000004);
    return values;
}();
int payload(void *ptr) {
    auto &c=*static_cast<context*>(ptr);auto &pc=*c.pc;size_t record=0;
    for(u32 shape=0;shape<4;++shape)for(u32 op_index=0;op_index<c.operations.size();++op_index)
    for(u32 top=0;top<8;++top)for(u32 mask:{0u,1u,2u,3u,0x48u})
    for(u32 condition:{0u,1u})for(u32 value=0;value<4;++value){
        const u32 entry=code+(shape*c.operations.size()+op_index)*128;
        const auto op=c.operations[op_index];
        const unsigned repeats=c.native?2:1;
        for(unsigned repeat=0;repeat<repeats;++repeat){
            std::memset(pc.ram_at(source),0xa5,32);put32(pc,done,0);
            const u64 input=value==2?0x7ff800007fc00042ull:value==3?1ull:
                value==1?0x8000000080000000ull:0x3ff400003fa00000ull;
            std::memcpy(pc.ram_at(source),&input,8);
            pc.cpu.visit([&](auto &cpu){
                cpu.regs.EIP=entry;cpu.regs.EAX=0x12345678;cpu.regs.ECX=2;cpu.regs.EDX=condition;
                cpu.regs.EBX=0x87654321;cpu.regs.ESP=0x61000;cpu.regs.EBP=0xfeedface;
                cpu.regs.ESI=source;cpu.regs.EDI=done;cpu.regs.CR2=0;cpu.regs.F.unpack(2);
                auto &f=cpu.fpu;f.set_cw(0x37f|(c.rc<<10));f.top=top;f.sw=0x4300;
                f.native_wide_mask=u8((mask<<top)|(mask>>(8-top)));f.mmx_raw_mask=0;
                f.ins_off=0x13579bdf;f.data_off=0x2468ace0;f.opcode=0x123;f.ins_sel=0x12;f.data_sel=0x34;
                for(u32 n=0;n<8;++n){
                    const u32 p=(top+n)&7;
                    u32 narrow=std::bit_cast<u32>(float(n+1.25));
                    u64 wide=initial_wide[n];
                    if(n==1){
                        if(value==1){narrow=0x80000000u;wide=0x8000000000000000ull;}
                        if(value==2){narrow=0x7fc00042u;wide=0x7ff8000000000042ull;}
                        if(value==3){narrow=1;wide=1;}
                    }
                    std::memcpy(f.st_f+p,&narrow,4);std::memcpy(f.st_d+p,&wide,8);
                    f.mmx[p]=0x123456789abcdef0ull^n;f.st[p].low=0x8765432112345678ull^n;f.st[p].high=0x3fff;
                    f.tag[p]=n==7?X87::TAG_empty:n==1&&value>=2?X87::TAG_special:
                        n==1&&value==1?X87::TAG_zero:X87::TAG_valid;
                }
                cpu.native_mask_refresh();
            });
            // Cached execution stops at real scheduler events, not run_for_cycles' soft budget.
            // Give each fixture its own deadline so one case's overshoot cannot starve the next.
            pc.scheduler.only_add_abs_w_tag(pc.clock.master_cycles+20000,0,nullptr,[](void *,u64,u64,u32){},nullptr,9);
            pc.scheduler.run_til_tag<false,scheduler_execution::bus_cpu_split>(9);
            snapshot actual{};bool graph=false,valid=false;
            pc.cpu.visit([&](auto &cpu){
                const auto &r=cpu.regs;const auto &f=cpu.fpu;
                actual.gpr={r.EAX,r.ECX,r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI};
                actual.flags=r.F.pack();actual.eip=r.EIP;actual.cr2=r.CR2;
                actual.mask=cpu.native_state_mask;actual.sw=f.sw;actual.cw=f.cw;
                actual.fip=f.ins_off;actual.fdp=f.data_off;actual.fop=f.opcode;actual.fis=f.ins_sel;actual.fds=f.data_sel;
                actual.top=f.top;actual.width=f.native_wide_mask;actual.raw=f.mmx_raw_mask;
                std::memcpy(actual.narrow.data(),f.st_f,32);std::memcpy(actual.wide.data(),f.st_d,64);
                std::memcpy(actual.mmx.data(),f.mmx,64);std::memcpy(actual.tags.data(),f.tag,8);
                for(u32 n=0;n<8;++n){actual.ext_low[n]=f.st[n].low;actual.ext_high[n]=f.st[n].high;}
                const auto debug=cpu.native_debug();
                graph=X86::width_graph_installed(cpu,entry);
                valid=cpu.native_state_mask==cpu.native_mask_expected() &&
                    // A cold first entry may execute CI while synchronous JIT installs it.
                    (c.native?(!repeat || debug.entries_native>0) && debug.ccall_cells==0:debug.entries_native==0);
            });
            std::memcpy(actual.output.data(),pc.ram_at(source),32);actual.done_value=get32(pc,done);
            if(!c.native)c.reference.push_back(actual);
            const bool equal=!c.native || actual==c.reference[record];
            const bool ok=valid && actual.done_value==1 && equal && (!c.native||!repeat||graph);
            ++c.cases;if(c.native&&repeat&&graph)++c.compiled;
            if(!ok && c.failures++<12){
                const auto &expected=c.reference[record];
                std::printf("FAIL native=%u shape=%u op=%02x/%02x top=%u mask=%x cond=%u value=%u repeat=%u graph=%u valid=%u done=%u widths=%x/%x topout=%u/%u sw=%x/%x banks=%u/%u notes=%x/%x flags=%x/%x\n",
                    c.native,shape,op.op,op.modrm,top,mask,condition,value,repeat,graph,valid,actual.done_value,
                    actual.width,expected.width,actual.top,expected.top,actual.sw,expected.sw,
                    actual.narrow==expected.narrow,actual.wide==expected.wide,actual.fip,expected.fip,actual.flags,expected.flags);
                std::printf("  tags=%u raw=%x/%x gpr=%u output=%u mmx=%u ext=%u/%u eip=%x/%x mask=%llx/%llx cw=%x/%x fdp=%x/%x fop=%x/%x selectors=%x,%x/%x,%x cr2=%x/%x\n",
                    actual.tags==expected.tags,actual.raw,expected.raw,actual.gpr==expected.gpr,
                    actual.output==expected.output,actual.mmx==expected.mmx,
                    actual.ext_low==expected.ext_low,actual.ext_high==expected.ext_high,
                    actual.eip,expected.eip,(unsigned long long)actual.mask,(unsigned long long)expected.mask,
                    actual.cw,expected.cw,actual.fdp,expected.fdp,actual.fop,expected.fop,
                    actual.fis,actual.fds,expected.fis,expected.fds,actual.cr2,expected.cr2);
                for(u32 n=0;n<8;++n)if(actual.gpr[n]!=expected.gpr[n])
                    std::printf("  gpr[%u]=%x/%x\n",n,actual.gpr[n],expected.gpr[n]);
            }
        }
        ++record;
    }
    return c.failures?1:0;
}

int run(u32 rc){
    X87::core::default_native_precision=X87::core::NATIVE_FP32;
    X87::core::default_note_publication=X87::core::NOTE_PACKED;
    system_config cfg{};
    cfg.pc_execution.native = false;
    cfg.pc_execution.asynchronous = false;
    cfg.pc_execution.hot_threshold = 0;
    cfg.pc_execution.duration_divisor = 2200;
    cfg.pc_cpu=i32(PC::cpu_kind::pentium3);cfg.pc_bios=1;cfg.pc_ram_mb=16;cfg.pc_cpu_mhz=400;
    auto *machine=new PC::core(cfg);auto &pc=*machine;pc.reset();pc.scheduler.run.func[1]=pc.scheduler.run.func[0];
    if(!pc.host_mmu_enabled||!el1::install_pc_memory())return 4;
    put32(pc,pd,pt|7);for(u32 n=0;n<1024;++n)put32(pc,pt+n*4,(n<<12)|0x67);
    context c{&pc,rc};
    for(u8 op:{u8(0xd8),u8(0xdc),u8(0xde)})for(u8 rf=0;rf<8;++rf){
        if(op==0xde&&(rf==2||rf==3))continue;
        for(u8 sti:{u8(0),u8(1),u8(3),u8(6)})c.operations.push_back({op,u8(0xc0|(rf<<3)|sti)});
    }
    c.operations.push_back({0xde,0xd9});c.operations.push_back({0xd9,0xfa});
    for(u32 shape=0;shape<4;++shape)for(u32 op=0;op<c.operations.size();++op){
        const auto bytes=program(c.operations[op],shape);
        std::memcpy(pc.ram_at(code+(shape*c.operations.size()+op)*128),bytes.data(),bytes.size());
    }
    pc.cpu.visit([&](auto &cpu){
        cpu.set_native_enabled(false);cpu.set_x87_mode(2);
        cpu.regs=X86::REGS{};cpu.regs.CR3=pd;cpu.regs.CR0=0x80000001;cpu.regs.CR4=0x600;
        cpu.regs.CS=0x1b;cpu.regs.SS=cpu.regs.DS=cpu.regs.ES=cpu.regs.FS=cpu.regs.GS=0x23;
        for(u32 n=0;n<6;++n){auto &d=cpu.segd[n];d.base=0;d.limit=0xffffffff;d.db=d.wr=d.valid=d.flat=d.flat_write=true;d.pl=3;}
        cpu.native_mask_refresh();
    });
    X86::host_mmu::flush();int status=el1::enter(payload,&c);
    if(!status){
        c.native=true;pc.cpu.visit([](auto &cpu){cpu.set_native_enabled(true);});
        status=el1::enter(payload,&c);
    }
    std::printf("CFG width matrix rc=%u cases=%u native-compiled=%u failures=%u\n",rc,c.cases,c.compiled,c.failures);
    const bool shutdown=el1::shutdown();el1::remove_pc_memory();delete machine;return status||!shutdown?1:0;
}
}

int main(int argc,char **argv){
    if(argc!=2)return 2;const u32 rc=std::atoi(argv[1]);if(rc>3)return 2;
    if(!el1::prepare_pc_memory())return 3;int result=1;
    std::thread worker([&]{result=run(rc);});worker.join();return result;
}
