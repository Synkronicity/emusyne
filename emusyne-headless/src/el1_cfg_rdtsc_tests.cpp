// Native EL1 RDTSC region barriers: path clocks, backedges, and precise TSD exits.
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
    static bool installed(core<V> &cpu,u32 entry,const std::array<u32,2> &sites,bool loop) {
        for(const auto &[key,owner]:cpu.persistent_current) {
            if(owner->start_linear!=entry || owner->mode!=cpu.cached_block_mode() || !owner->region_data() ||
               !owner->native_live || !owner->native)continue;
            const auto &g=owner->region_data()->graph;
            if(g.blocks.size()<3)continue;
            unsigned found=0;bool backedge=!loop;
            for(const auto &n:g.nodes)for(u32 site:sites)if(n.insn.pc==entry+site)++found;
            for(const auto &b:g.blocks)for(const auto &e:b.successors)
                if(e.pc==entry && e.block!=region::no_index && e.reason==region::stop::none &&
                   e.checkpoint)backedge=true;
            if(found==2 && backedge)return true;
        }
        return false;
    }
};
template<variants V> bool rdtsc_graph_installed(core<V> &cpu,u32 entry,
        const std::array<u32,2> &sites,bool loop) {
    return x86_region_test_access<V>::installed(cpu,entry,sites,loop);
}
}

namespace {
u32 test_scale=1, test_divisor=1;
constexpr u32 pd=0x1000,pt=0x2000,code=0x10000,fpdata=0x40000;
constexpr u32 output=0x50000,done=0x52000,stack=0x60000,handler=0x8000;
constexpr u64 master_epoch=0x123450000ull;
constexpr u32 initial_eax=0x12345678,initial_edx=0x87654321;
struct epoch {u64 cpu,offset;};
constexpr epoch epochs[]={{0x100000010ull,0},{0xffffffdfull,0x11},
    {0xfedcba98fffffff0ull,0x1020304000000040ull}};
void put32(PC::core &pc,u32 address,u32 value){std::memcpy(pc.ram_at(address),&value,4);}
u32 get32(PC::core &pc,u32 address){u32 value;std::memcpy(&value,pc.ram_at(address),4);return value;}
void deadline(void *,u64,u64,u32) {}
struct program {
    std::vector<u8> bytes;std::array<u32,2> sites{};
    void emit(std::initializer_list<u8> b){bytes.insert(bytes.end(),b);}
    void imm(u32 v){for(u32 n=0;n<4;++n)bytes.push_back(v>>(8*n));}
    u32 branch(u8 cond){if(cond==0xff)emit({0xe9});else emit({0x0f,u8(0x80|cond)});
        u32 p=bytes.size();imm(0);return p;}

    void bind(u32 p,u32 target){const i32 d=i32(target)-i32(p+4);std::memcpy(bytes.data()+p,&d,4);}
    void bind(u32 p){bind(p,bytes.size());}
    void marker(u32 value){emit({0xc7,0x05});imm(done);imm(value);}
};
bool has_fp(u32 shape){return shape==1 || shape==3 || shape==4;}
bool loops_pair(u32 shape){return shape==2 || shape==3;}

program make_program(u32 shape) {
    program p;
    // Unequal arms, with the condition in EBP so RDTSC cannot change later iterations.
    p.emit({0x83,0xfd,0});auto narrow=p.branch(4);
    if(has_fp(shape))p.emit({0xdd,0x03}); // FLD m64 [ebx]
    p.emit({0xbe});p.imm(0x11111111);p.emit({0x83,0xc6,7});auto join=p.branch(0xff);
    p.bind(narrow);if(has_fp(shape))p.emit({0xd9,0x43,8}); // FLD m32 [ebx+8]
    p.emit({0xbe});p.imm(0x22222222);p.bind(join);p.emit({0x83,0xc6,3});
    if(shape==4) {
        // Two complete graph iterations before the first RDTSC, including its fault arm.
        p.emit({0xdd,0x5b,16,0x49});auto back=p.branch(5);p.bind(back,0);
    }
    p.sites[0]=p.bytes.size();p.emit({0x0f,0x31,0x89,0x07,0x89,0x57,4});
    p.sites[1]=p.bytes.size();p.emit({0x0f,0x31,0x89,0x47,8,0x89,0x57,12});
    if(has_fp(shape)&&shape!=4)p.emit({0xdd,0x5b,16}); // FSTP m64
    p.emit({0x83,0xc7,16});
    if(loops_pair(shape)){p.emit({0x49});auto back=p.branch(5);p.bind(back,0);}
    p.marker(1);p.emit({0xeb,0xfe});return p;
}

struct snapshot {
    std::array<u32,8> gpr{},narrow{};
    std::array<u64,8> wide{},mmx{},ext_low{};
    std::array<u16,8> ext_high{};
    std::array<u8,8> tags{};
    std::array<u8,64> output{};
    std::array<u8,16> fault_stack{};
    std::array<u32,32> xmm{};
    u64 mask{},cpu_cycles{},master_cycles{},fp_result{};
    u32 flags{},eip{},fip{},fdp{},cr2{},done_value{},vector{},mxcsr{};
    u16 sw{},cw{},fop{},fis{},fds{},cs{},ss{};
    u8 top{},width{},raw{};
    bool operator==(const snapshot &) const = default;
};
struct context {
    PC::core *pc;bool native{};std::array<program,5> programs;
    std::vector<snapshot> reference;u32 cases{},failures{},graphs{},faults{};
    std::array<std::array<u32, 2>, 5> invalid{}, wrong_model{}, unequal{};
};
// Independent expected values for this directed program under the existing P3 model:
// simple integer/load/store =1, Jcc=2, JMP=1, FLD=1, FSTP m64=2, RDTSC=31.
u64 first_base_cycles(u32 shape,u32 edge,u32 iteration) {
    const u64 prefix=(edge?7:5)+(has_fp(shape)?1:0);
    const u64 before=shape==4?2*(prefix+2+1+2):
        prefix+iteration*(prefix+66+(has_fp(shape)?2:0)+1+1+2);
    return before;
}

bool test_dynamic_rate{};
u32 test_rate_denominator{1};
u64 test_timestamp_epoch{}, test_timestamp_base{};
u64 expected_timestamp(u64 ticks) {
    if (!test_dynamic_rate) return ticks / test_divisor;
    return test_timestamp_base + static_cast<u64>(
        static_cast<unsigned __int128>(ticks - test_timestamp_epoch) * 500 / test_rate_denominator);
}

u64 first_timestamp(u32 shape,u32 edge,epoch e,u32 iteration) {
    return expected_timestamp(e.cpu+first_base_cycles(shape,edge,iteration)*test_scale)+e.offset;
}

// End at the first checkpoint after the program completes, before a separate
// spin-loop owner can contribute a native-entry count or obscure clock errors.
u64 completed_program_cycles(u32 shape,u32 edge) {
    const u64 prefix=(edge?7:5)+(has_fp(shape)?1:0);
    if(shape==4)return 2*(prefix+2+1+2)+66+1+1+1;
    const u64 iteration=prefix+66+(has_fp(shape)?2:0)+1;
    return loops_pair(shape)?2*(iteration+1+2)+1+1:iteration+1+1;
}

int payload(void *ptr) {
    auto &c=*static_cast<context*>(ptr);auto &pc=*c.pc;size_t record=0;
    // Reattaching decoded owners may update resident stage-1 tables. Mode
    // changes after an earlier payload therefore belong inside EL1 too.
    if(c.native)pc.cpu.visit([](auto &cpu){cpu.set_native_enabled(true);});
    for(u32 shape=0;shape<c.programs.size();++shape)for(u32 cpl:{0u,3u})
    for(u32 tsd:{0u,1u})for(u32 top=0;top<(has_fp(shape)?8u:1u);++top)
    for(u32 width:{0u,0x15u})for(u32 edge:{0u,1u})for(u32 epoch_index=0;epoch_index<3;++epoch_index)
    for(u32 repeat=0;repeat<4;++repeat) {
        const auto &p=c.programs[shape];const u32 entry=code+shape*256;
        // A new width class can first reject the old aperture landing, then
        // compile/install its alternative. Keep two warmups before assertions.
        const bool warmed=repeat>=2;
        const bool restricted=tsd && warmed,fault=restricted && cpl!=0;
        const epoch e=epochs[epoch_index];
        test_rate_denominator = std::array<u32,4>{75,150,275,500}[repeat];
        test_timestamp_epoch = e.cpu - (epoch_index ? 0x123456789ull : 7);
        test_timestamp_base = epoch_index == 2 ? ~u64{15} : 0x987654321ull;
        const u64 prefix=first_base_cycles(shape,edge,0)*test_scale;
        // Stop a fault case at its escape, before handler code can run a busy loop
        // and hide a prefix-accounting error by consuming up to a later deadline.
        const u64 completed=completed_program_cycles(shape,edge)*test_scale;
        const u64 budget=fault?prefix+1:completed-1;
        std::memset(pc.ram_at(output),0xa5,64);std::memset(pc.ram_at(stack),0xa5,4096);
        std::memset(pc.ram_at(fpdata+16),0xa5,8);put32(pc,done,0);put32(pc,done+4,0);
        // Use the production scheduler/recovery entry with one exact event deadline.
        // Reset its leftover slice budget too; prior overshoot must not bias the next case.
        pc.scheduler.clear();pc.scheduler.cycles_left_to_run=0;
        *pc.scheduler.clock=master_epoch;
        pc.scheduler.only_add_abs(master_epoch+budget,0,nullptr,&deadline,nullptr);
        const u16 cs=cpl?0x1b:8,ss=cpl?0x23:0x10;
        const u64 gate=u64(handler)|(u64(cs)<<16)|(u64{0xef}<<40);
        std::memcpy(pc.ram_at(0x5000+13*8),&gate,8);
        u64 before_resumes=0,before_entries=0,before_compiles=0;
        pc.cpu.visit([&](auto &cpu){
            cpu.regs.EIP=entry;cpu.regs.EAX=initial_eax;cpu.regs.EDX=initial_edx;
            cpu.regs.ECX=2;cpu.regs.EBX=fpdata;cpu.regs.ESP=stack+4096;
            cpu.regs.EBP=edge;cpu.regs.ESI=0x31415926;cpu.regs.EDI=output;
            cpu.regs.CS=cs;cpu.regs.SS=cpu.regs.DS=cpu.regs.ES=cpu.regs.FS=cpu.regs.GS=ss;
            for(auto &d:cpu.segd)d.pl=cpl;
            // The #GP gate reloads an ordinary read-only code descriptor. Start
            // every case with that same legal CS, including the first CI case.
            cpu.segd[X86::SEG_CS].wr=cpu.segd[X86::SEG_CS].flat_write=false;
            cpu.regs.CR2=0;cpu.regs.CR4=0x600|(restricted?4:0);cpu.regs.F.unpack(2);
            cpu.cycles=e.cpu;cpu.tsc_offset=e.offset;cpu.mxcsr=0x5f80;
            cpu.timestamp_rate_denominator = test_rate_denominator;
            cpu.timestamp_epoch_cycles = test_timestamp_epoch;
            cpu.timestamp_epoch_value = test_timestamp_base;
            for(u32 n=0;n<8;++n)for(u32 lane=0;lane<4;++lane)cpu.xmm[n].lane[lane]=0xabc00000+n*16+lane;
            auto &f=cpu.fpu;f.set_cw(0x77f);f.top=top;f.sw=0x4300;
            f.native_wide_mask=u8((width<<top)|(width>>(8-top)));f.mmx_raw_mask=0;
            f.ins_off=0x13579bdf;f.data_off=0x2468ace0;f.opcode=0x123;f.ins_sel=0x12;f.data_sel=0x34;
            for(u32 n=0;n<8;++n) {
                const u32 physical=(top+n)&7;
                const u32 narrow=std::bit_cast<u32>(float(n+1.25));
                const u64 wide=std::bit_cast<u64>(n+1.2500000000000004);
                std::memcpy(f.st_f+physical,&narrow,4);std::memcpy(f.st_d+physical,&wide,8);
                f.mmx[physical]=0x123456789abcdef0ull^n;
                f.st[physical].low=0x8765432112345678ull^n;f.st[physical].high=0x3fff;
                f.tag[physical]=n>=6?X87::TAG_empty:X87::TAG_valid;
            }
            cpu.native_mask_refresh();
            const auto d=cpu.native_debug();before_resumes=d.indexed_ci_resumes;before_entries=d.entries_native;before_compiles=d.compiles;
        });
        pc.scheduler.run_for_cycles(budget);
        snapshot actual{};bool graph=false,valid=false;
        pc.cpu.visit([&](auto &cpu){
            const auto &r=cpu.regs;const auto &f=cpu.fpu;
            actual.gpr={r.EAX,r.ECX,r.EDX,r.EBX,r.ESP,r.EBP,r.ESI,r.EDI};
            actual.flags=r.F.pack();actual.eip=r.EIP;actual.cr2=r.CR2;actual.cs=r.CS;actual.ss=r.SS;
            actual.mask=cpu.native_state_mask;actual.sw=f.sw;actual.cw=f.cw;
            actual.fip=f.ins_off;actual.fdp=f.data_off;actual.fop=f.opcode;actual.fis=f.ins_sel;actual.fds=f.data_sel;
            actual.top=f.top;actual.width=f.native_wide_mask;actual.raw=f.mmx_raw_mask;
            actual.cpu_cycles=cpu.cycles;actual.master_cycles=*pc.scheduler.clock;actual.mxcsr=cpu.mxcsr;
            std::memcpy(actual.narrow.data(),f.st_f,32);std::memcpy(actual.wide.data(),f.st_d,64);
            std::memcpy(actual.mmx.data(),f.mmx,64);std::memcpy(actual.tags.data(),f.tag,8);
            std::memcpy(actual.xmm.data(),cpu.xmm,128);
            for(u32 n=0;n<8;++n){actual.ext_low[n]=f.st[n].low;actual.ext_high[n]=f.st[n].high;}
            const auto d=cpu.native_debug();
            graph=X86::rdtsc_graph_installed(cpu,entry,p.sites,shape>=2);
            valid=cpu.native_state_mask==cpu.native_mask_expected() &&
                cpu.cycles-e.cpu==*pc.scheduler.clock-master_epoch && !cpu.ci_clock_source &&
                (c.native?(!warmed || d.entries_native>before_entries) && d.ccall_cells==0 && d.p6_helper_cells==0:
                          d.entries_native==0 && d.compiles==0);
            // The existing policy admits memory-bearing CFGs at CPL3 only.
            // CPL0 is a linear-native regression, not proof of graph execution.
            // A cold first entry may execute CI while synchronous JIT installs it.
            // RDTSC-containing regions remain linear. Keep all
            // timestamp, cycle, state, fault and native-execution assertions.
            if(c.native && warmed && cpl==3)valid&=!graph && d.compiles==before_compiles &&
                d.indexed_ci_resumes==before_resumes;
        });
        std::memcpy(actual.output.data(),pc.ram_at(output),64);
        std::memcpy(actual.fault_stack.data(),pc.ram_at(stack+0xff0),16);
        std::memcpy(&actual.fp_result,pc.ram_at(fpdata+16),8);
        actual.done_value=get32(pc,done);actual.vector=get32(pc,done+4);
        bool model=actual.done_value==(fault?0u:1u) && actual.vector==0;
        if(fault) {
            // Same-privilege protected-mode gate entry costs 71 in this model;
            // the faulting RDTSC has not retired and must not add its 31 cycles.
            model&=actual.eip==handler && actual.cpu_cycles==e.cpu+prefix+71*test_scale &&
                actual.master_cycles==master_epoch+prefix+71*test_scale && actual.gpr[0]==initial_eax && actual.gpr[2]==initial_edx &&
                actual.gpr[4]==stack+0xff0 && get32(pc,stack+0xff0)==0 &&
                get32(pc,stack+0xff4)==entry+p.sites[0];
            for(u8 byte:actual.output)model&=byte==0xa5;
        } else {
            model&=actual.eip==entry+p.bytes.size()-2 && actual.cpu_cycles==e.cpu+completed &&
                actual.master_cycles==master_epoch+completed;
            for(u32 iteration=0;iteration<(loops_pair(shape)?2u:1u);++iteration) {
                u64 first,second;std::memcpy(&first,actual.output.data()+iteration*16,8);
                std::memcpy(&second,actual.output.data()+iteration*16+8,8);
                model&=first==first_timestamp(shape,edge,e,iteration) && second==expected_timestamp(e.cpu+(first_base_cycles(shape,edge,iteration)+33)*test_scale)+e.offset;
            }
        }
        if(!c.native)c.reference.push_back(actual);
        const bool equal=!c.native || actual==c.reference[record];
        ++c.cases;if(c.native&&warmed&&graph)++c.graphs;if(c.native&&warmed&&fault)++c.faults;
        c.invalid[shape][cpl!=0]+=!valid;c.wrong_model[shape][cpl!=0]+=!model;
        c.unequal[shape][cpl!=0]+=!equal;
        if(!(valid&&model&&equal) && (c.failures++<12 || (cpl && c.unequal[shape][1]==1))) {
            const auto &expected=c.reference[record];
            std::printf("FAIL native=%u shape=%u cpl=%u tsd=%u top=%u width=%x edge=%u epoch=%u repeat=%u valid=%u model=%u equal=%u graph=%u done=%u vector=%u eip=%x/%x cycles=%llx/%llx master=%llx/%llx output=%u fp=%u/%u notes=%x/%x\n",
                c.native,shape,cpl,tsd,top,width,edge,epoch_index,repeat,valid,model,equal,graph,
                actual.done_value,actual.vector,actual.eip,expected.eip,
                (unsigned long long)actual.cpu_cycles,(unsigned long long)expected.cpu_cycles,
                (unsigned long long)actual.master_cycles,(unsigned long long)expected.master_cycles,
                actual.output==expected.output,actual.narrow==expected.narrow,actual.wide==expected.wide,
                actual.fip,expected.fip);
            std::printf(" details flags=%x/%x mask=%llx/%llx gpr=%u xmm=%u mmx=%u tags=%u ext=%u/%u stack=%u fpres=%llx/%llx sw=%x/%x cw=%x/%x fdp=%x/%x fop=%x/%x fsel=%x,%x/%x,%x top=%u/%u width=%x/%x raw=%x/%x\n",
                actual.flags,expected.flags,(unsigned long long)actual.mask,(unsigned long long)expected.mask,
                actual.gpr==expected.gpr,actual.xmm==expected.xmm,actual.mmx==expected.mmx,actual.tags==expected.tags,
                actual.ext_low==expected.ext_low,actual.ext_high==expected.ext_high,actual.fault_stack==expected.fault_stack,
                (unsigned long long)actual.fp_result,(unsigned long long)expected.fp_result,actual.sw,expected.sw,
                actual.cw,expected.cw,actual.fdp,expected.fdp,actual.fop,expected.fop,actual.fis,actual.fds,
                expected.fis,expected.fds,actual.top,expected.top,actual.width,expected.width,actual.raw,expected.raw);
        }
        ++record;
    }
    // CPUID board identity must also be baked into native code, with no C cell.
    const std::array<u8,28> identity={0xb8,2,0,0,0,0x0f,0xa2,0x89,0x15,0x40,0,5,0,
        0xb8,1,0,0,0,0x0f,0xa2,0x89,0x1d,0x44,0,5,0,0xeb,0xe4};
    std::memcpy(pc.ram_at(0x18000),identity.data(),identity.size());
    pc.cpu.visit([&](auto &cpu) {
        cpu.regs.EIP=0x18000;cpu.regs.CS=0x1b;cpu.regs.SS=cpu.regs.DS=cpu.regs.ES=0x23;
        for(auto &d:cpu.segd)d.pl=3;
        cpu.regs.CR4=0x600;cpu.native_mask_refresh();
    });
    pc.scheduler.clear();pc.scheduler.cycles_left_to_run=0;
    pc.scheduler.only_add_abs(*pc.scheduler.clock+20000*test_scale,0,nullptr,&deadline,nullptr);
    const auto entries_before=pc.cpu.visit([](auto &cpu){return cpu.native_debug().entries_native;});
    pc.scheduler.run_for_cycles(20000*test_scale);
    const auto entries_after=pc.cpu.visit([](auto &cpu){return cpu.native_debug().entries_native;});
    const bool identity_ok=get32(pc,output+64)==(test_divisor==100?0x0c040841u:0x0c040882u) &&
        get32(pc,output+68)==(test_divisor==100?0u:2u) && (!c.native || entries_after>entries_before);
    if(!identity_ok){++c.failures;std::printf("CPUID identity FAIL native=%u l2=%08x ebx=%08x entries=%llu\n",
        c.native,get32(pc,output+64),get32(pc,output+68),(unsigned long long)(entries_after-entries_before));}
    // REP must preserve completed iterations AND their fractional-cycle charge
    // when the second page faults. Warm exactly the same owner before the fault.
    const std::array<u8,19> rep_code={0x89,0xdf,0xb9,8,0,0,0,0xb8,0xef,0xbe,0xad,0xde,
        0xf3,0xab,0xba,1,0,0,0};
    std::memcpy(pc.ram_at(0x19000),rep_code.data(),rep_code.size());
    pc.ram_at(0x19000)[rep_code.size()]=0xeb;pc.ram_at(0x19000)[rep_code.size()+1]=0xfe;
    const u64 pf_gate=u64(handler)|(u64{0x1b}<<16)|(u64{0xef}<<40);
    std::memcpy(pc.ram_at(0x5000+14*8),&pf_gate,8);
    put32(pc,pt+(0x121000>>12)*4,0);
    X86::host_mmu::flush();
    std::memset(pc.ram_at(0x120ff0),0,32);
    for(u32 repeat=0;repeat<4;++repeat) {
        const bool fault=repeat==3;
        pc.cpu.visit([&](auto &cpu) {
            cpu.regs.EIP=0x19000;cpu.regs.EBX=fault?0x120ff0:0x122000;
            cpu.regs.ESP=stack+4096;cpu.regs.EDX=0;cpu.regs.F.unpack(2);
            cpu.cycles=0;cpu.native_mask_refresh();
        });
        pc.scheduler.clear();pc.scheduler.cycles_left_to_run=0;*pc.scheduler.clock=0;
        const u64 budget=(fault?8:1000)*test_scale;
        pc.scheduler.only_add_abs(budget,0,nullptr,&deadline,nullptr);
        const auto entries=pc.cpu.visit([](auto &cpu){return cpu.native_debug().entries_native;});
        pc.scheduler.run_for_cycles(budget);
        if(fault) {
            bool good=pc.cpu.visit([&](auto &cpu) {
                return cpu.regs.EIP==handler && cpu.regs.ECX==4 && cpu.regs.EDI==0x121000 &&
                    cpu.cycles==u64(78)*test_scale && *pc.scheduler.clock==u64(78)*test_scale &&
                    (!c.native || cpu.native_debug().entries_native>entries);
            });
            for(u32 n=0;n<4;++n)good&=get32(pc,0x120ff0+n*4)==0xdeadbeef;
            if(!good){++c.failures;pc.cpu.visit([&](auto &cpu) {
                std::printf("REP clock FAIL native=%u eip=%08x ecx=%u edi=%08x cpu=%llu master=%llu expected=%u\n",
                    c.native,cpu.regs.EIP,cpu.regs.ECX,cpu.regs.EDI,(unsigned long long)cpu.cycles,
                    (unsigned long long)*pc.scheduler.clock,78*test_scale);
                std::printf("REP bytes=%08x %08x %08x %08x eax=%08x\n",get32(pc,0x120ff0),get32(pc,0x120ff4),get32(pc,0x120ff8),get32(pc,0x120ffc),cpu.regs.EAX);
            });}
        }
    }
    return c.failures?1:0;
}

int run() {
    X87::core::default_native_precision=X87::core::NATIVE_FP32;
    X87::core::default_note_publication=X87::core::NOTE_PACKED;
    system_config cfg{};
    cfg.pc_execution.native = false;
    cfg.pc_execution.asynchronous = false;
    cfg.pc_execution.hot_threshold = 0;
    cfg.pc_execution.duration_divisor = 2200;
    cfg.pc_cpu=i32(PC::cpu_kind::pentium3);cfg.pc_bios=1;cfg.pc_ram_mb=16;cfg.pc_cpu_mhz=400;
    auto *machine=new PC::core(cfg);auto &pc=*machine;
    // The CPU's model is under test here: board time is its cycles (the identity clock), so a
    // case sets both and checks they move together.
    pc.clock.use_cpu_cycles_as_board_time();
    pc.scheduler.max_block_size=static_cast<i64>(pc.clock.master_duration_for_cpu(2000));
    pc.reset();
    pc.scheduler.run.func[1]=pc.scheduler.run.func[0];pc.scheduler.clear();
    if(!pc.host_mmu_enabled||!el1::install_pc_memory())return 4;
    put32(pc,pd,pt|7);for(u32 n=0;n<1024;++n)put32(pc,pt+n*4,(n<<12)|0x67);
    const u64 kernel_code=0x00cf9a000000ffffull,user_code=0x00cffa000000ffffull;
    std::memcpy(pc.ram_at(0x4000+8),&kernel_code,8);std::memcpy(pc.ram_at(0x4000+24),&user_code,8);
    program h;h.marker(3);h.emit({0xc7,0x05});h.imm(done+4);h.imm(13);h.emit({0xeb,0xfe});
    std::memcpy(pc.ram_at(handler),h.bytes.data(),h.bytes.size());
    const u64 wide=0x3ff4000000000001ull;std::memcpy(pc.ram_at(fpdata),&wide,8);put32(pc,fpdata+8,0x3fc00000);
    context c{&pc};for(u32 shape=0;shape<c.programs.size();++shape) {
        c.programs[shape]=make_program(shape);const auto &p=c.programs[shape];
        if(p.bytes.size()>256)std::abort();std::memcpy(pc.ram_at(code+shape*256),p.bytes.data(),p.bytes.size());
    }
    pc.cpu.visit([&](auto &cpu){
        cpu.set_native_enabled(false);
        cpu.instruction_tick_scale=test_scale;cpu.timestamp_tick_divisor=test_divisor;
        cpu.timestamp_rate_numerator=test_dynamic_rate?500:0;
        cpu.xbox_cpuid=test_divisor==100;
        cpu.set_x87_mode(2);cpu.regs=X86::REGS{};
        cpu.regs.CR3=pd;cpu.regs.CR0=0x80000001;cpu.regs.CR4=0x600;
        cpu.regs.GDTR.base=0x4000;cpu.regs.GDTR.limit=0x3f;cpu.regs.IDTR.base=0x5000;cpu.regs.IDTR.limit=0x7ff;
        for(auto &d:cpu.segd){d.base=0;d.limit=0xffffffff;d.db=d.wr=d.valid=d.flat=d.flat_write=true;}
        cpu.native_mask_refresh();
    });
    X86::host_mmu::flush();int status=el1::enter(payload,&c);
    if(!status){c.native=true;status=el1::enter(payload,&c);}
    std::printf("CFG RDTSC cases=%u warmed-graphs=%u native-TSD-faults=%u failures=%u\n",c.cases,c.graphs,c.faults,c.failures);
    for(u32 shape=0;shape<5;++shape)for(u32 pl=0;pl<2;++pl)
        if(c.invalid[shape][pl] || c.wrong_model[shape][pl] || c.unequal[shape][pl])std::printf("FAIL-COUNTS shape=%u cpl=%u invalid=%u model=%u unequal=%u\n",shape,pl*3,
            c.invalid[shape][pl],c.wrong_model[shape][pl],c.unequal[shape][pl]);
    const bool shutdown=el1::shutdown();el1::remove_pc_memory();delete machine;return status||!shutdown?1:0;
}
}

int main(int argc,char **argv) {
    if(argc==3 && !std::strcmp(argv[1],"--xbox-clock")) {
        char *end=nullptr;const long percent=std::strtol(argv[2],&end,10);
        if(!end || *end || percent<0 || percent>100)return 2;
        test_scale=100+percent;test_divisor=100;
    } else if(argc==2 && !std::strcmp(argv[1],"--dynamic-rate"))test_dynamic_rate=true;
    else if(argc!=1)return 2;
    if(!el1::prepare_pc_memory())return 3;int result=1;
    std::thread worker([&]{result=run();});worker.join();return result;
}
