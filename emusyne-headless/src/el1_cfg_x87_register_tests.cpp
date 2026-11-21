// Real EL1 execution: joined FP32/FP64 carriers and reused compiled CFG owners.
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include <array>
#include <bit>
#include <cfenv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <thread>
#include <vector>

namespace X86 {
template<variants V> struct x86_region_test_access {
    static bool installed(core<V> &cpu,u32 entry,bool native) {
        for(const auto &[key,owner]:cpu.persistent_current)
            if(owner->start_linear==entry && owner->region_data() &&
               owner->region_data()->graph.blocks.size()>=3 &&
               (!native || (owner->native_live && owner->native)))return true;
        return false;
    }
};
template<variants V> bool cfg_register_test_installed(core<V> &cpu,u32 entry,bool native) { return x86_region_test_access<V>::installed(cpu,entry,native); }
}

namespace {
constexpr u32 pd=0x1000,pt=0x2000,code=0x10000,source=0x20000,done=0x24000;
struct state {
    std::array<u32,8> narrow{};
    std::array<u64,8> wide{},mmx{};
    std::array<u8,8> tag{};
    u8 top{},mask{},raw{};
    u16 sw{0x4300};
};
struct context { PC::core *pc; bool ci; std::string_view op; u32 rc; bool fault,rare,packed,skip_load; u32 cases{},failures{}; };
void put32(PC::core &pc,u32 addr,u32 n){std::memcpy(pc.ram_at(addr),&n,4);}
u32 get32(PC::core &pc,u32 addr){u32 n;std::memcpy(&n,pc.ram_at(addr),4);return n;}

// A binary64 as forced FP32 narrows it under the guest RC.
u32 narrow(u64 wide,u32 rc){
    static constexpr int modes[4]={FE_TONEAREST,FE_DOWNWARD,FE_UPWARD,FE_TOWARDZERO};
    const int saved=std::fegetround();std::fesetround(modes[rc]);
    const volatile double d=std::bit_cast<double>(wide);const volatile float f=static_cast<float>(d);
    std::fesetround(saved);return std::bit_cast<u32>(static_cast<float>(f));
}

void copy_slot(state &s,u32 dst,u32 src){
    if(s.mask&(1u<<src)){s.wide[dst]=s.wide[src];s.mask|=1u<<dst;}
    else {s.narrow[dst]=s.narrow[src];s.mask&=~(1u<<dst);}
    s.raw&=~(1u<<dst);s.tag[dst]=s.tag[src];
}

int payload(void *ptr){
    auto &c=*static_cast<context*>(ptr);auto &pc=*c.pc;
    for(u32 index=0;index<(c.op=="chs"||c.op=="abs"?1u:7u);++index)
    for(u32 top=0;top<8;++top)for(u32 condition:{0u,1u})
    for(u32 mask:{0u,0x15u,0x65u})for(bool zero:{false,true})for(u32 repeat=0;repeat<2;++repeat){
        const u32 entry=code+index*256;
        state initial;initial.top=top;
        for(u32 n=0;n<8;++n){
            const u32 p=(top+n)&7;
            initial.narrow[p]=std::bit_cast<u32>(n==2?-0.0f:float(n+1.25));
            initial.wide[p]=std::bit_cast<u64>(n==3?0.0:-(n+2.5000000000000004));
            initial.mmx[p]=0x123456789abcdef0ull^n;
            if(mask&(1u<<n))initial.mask|=1u<<p;
            const bool iszero=mask&(1u<<n)?(initial.wide[p]<<1)==0:(initial.narrow[p]<<1)==0;
            initial.tag[p]=n<(c.skip_load&&condition?7u:6u)?(iszero?X87::TAG_zero:X87::TAG_valid):X87::TAG_empty;
        }
        const u64 input=c.rare?(zero?0xfff80000ffc00042ull:0x7ff800007fc00042ull):
            zero?0x8000000000000000ull:0x3ff400003fa00000ull;
        std::memcpy(pc.ram_at(source),&input,8);put32(pc,done,0);
        pc.cpu.visit([&](auto &cpu){
            cpu.regs.EIP=entry;cpu.regs.ESP=0x31000;cpu.regs.EAX=0x12345678;
            cpu.regs.EBX=c.fault?0x800000:0x87654321;cpu.regs.ECX=0xabcdef01;cpu.regs.EDX=condition;
            cpu.regs.ESI=source;cpu.regs.EDI=done;cpu.regs.EBP=0xfeedface;cpu.regs.F.unpack(2);
            auto &f=cpu.fpu;f.set_cw(0x37f|(c.rc<<10));f.top=initial.top;f.sw=initial.sw;
            f.native_wide_mask=initial.mask;f.mmx_raw_mask=initial.raw;
            f.ins_off=0x13579bdf;f.data_off=0x2468ace0;f.opcode=0x123;f.ins_sel=0x12;f.data_sel=0x34;
            std::memcpy(f.tag,initial.tag.data(),8);
            std::memcpy(f.st_f,initial.narrow.data(),32);std::memcpy(f.st_d,initial.wide.data(),64);
            std::memcpy(f.mmx,initial.mmx.data(),64);cpu.native_mask_refresh();
        });
        const bool loaded=!(c.skip_load&&condition);
        state expected=initial;const u32 pushed=loaded?(top+7)&7:top;
        if(loaded){
            expected.top=pushed;
            if(condition){expected.wide[pushed]=input;expected.mask|=1u<<pushed;}
            else {expected.narrow[pushed]=u32(input);expected.mask&=~(1u<<pushed);}
            expected.tag[pushed]=c.rare?X87::TAG_special:zero?X87::TAG_zero:X87::TAG_valid;
            expected.raw&=~(1u<<pushed);
        }
        const u32 other=(pushed+index)&7;
        if(c.op=="fld"){
            const u32 dst=(pushed+7)&7;copy_slot(expected,dst,other);expected.top=dst;
        }else if(c.op=="fst"||c.op=="fstp"){
            copy_slot(expected,other,pushed);
            if(c.op=="fstp"){
                // The popped register keeps its value: a wide one narrows into the float bank.
                if(expected.mask&(1u<<pushed))expected.narrow[pushed]=narrow(expected.wide[pushed],c.rc);
                expected.tag[pushed]=X87::TAG_empty;expected.mask&=~(1u<<pushed);expected.top=(pushed+1)&7;
            }
        }else if(c.op=="fxch"){
            state before=expected;
            copy_slot(expected,pushed,other);
            if(before.mask&(1u<<pushed)){expected.wide[other]=before.wide[pushed];expected.mask|=1u<<other;}
            else {expected.narrow[other]=before.narrow[pushed];expected.mask&=~(1u<<other);}
            expected.tag[other]=before.tag[pushed];
            std::swap(expected.mmx[pushed],expected.mmx[other]);
        }else if(expected.mask&(1u<<pushed)){
            if(c.op=="chs")expected.wide[pushed]^=0x8000000000000000ull;
            else expected.wide[pushed]&=0x7fffffffffffffffull;
        }else {
            if(c.op=="chs")expected.narrow[pushed]^=0x80000000u;
            else expected.narrow[pushed]&=0x7fffffffu;
        }
        // Every operation here clears C1: the SDM has FLD, FST/FSTP ST(i), FXCH, FCHS and FABS set it
        // to 0 without a stack fault (64709760, 35341321).
        expected.sw&=~X87::SW_C1;
        // Cached execution stops at real scheduler events, not run_for_cycles' soft budget.
        // Give each fixture its own deadline so one case's overshoot cannot starve the next.
        u64 resumes_before=0;pc.cpu.visit([&](auto &cpu){resumes_before=cpu.native_debug().indexed_ci_resumes;});
        pc.scheduler.only_add_abs_w_tag(pc.clock.master_cycles+200000,0,nullptr,[](void *,u64,u64,u32){},nullptr,9);
        pc.scheduler.run_til_tag<false,scheduler_execution::bus_cpu_split>(9);
        pc.cpu.visit([&](auto &cpu){
            const auto &f=cpu.fpu;const auto d=cpu.native_debug();
            const bool graph=X86::cfg_register_test_installed(cpu,entry,!c.ci);
            const u8 opcode=c.op=="fst"||c.op=="fstp"?0xdd:0xd9;
            const u8 modrm=c.op=="fld"?0xc0+index:c.op=="fst"?0xd0+index:c.op=="fstp"?0xd8+index:c.op=="fxch"?0xc8+index:c.op=="chs"?0xe0:0xe1;
            const bool notes=f.ins_off==(c.packed?entry+13:0x13579bdfu) &&
                f.data_off==(c.packed&&loaded?source:0x2468ace0u) &&
                f.opcode==(c.packed?u16(((opcode&7)<<8)|modrm):0x123) &&
                f.ins_sel==(c.packed?0x1b:0x12) && f.data_sel==(c.packed&&loaded?0x23:0x34);
            const bool ok=notes && get32(pc,done)==(c.fault?2u:1u) && (!repeat || graph) && f.top==expected.top && f.sw==expected.sw &&
                f.cw==(0x37f|(c.rc<<10)) && f.native_wide_mask==expected.mask && f.mmx_raw_mask==expected.raw &&
                !std::memcmp(f.tag,expected.tag.data(),8) && !std::memcmp(f.st_f,expected.narrow.data(),32) &&
                !std::memcmp(f.st_d,expected.wide.data(),64) && !std::memcmp(f.mmx,expected.mmx.data(),64) &&
                cpu.regs.EAX==0x12345678 && cpu.regs.EBX==(c.fault?0x800000u:0x87654321u) && cpu.regs.ECX==0xabcdef01 &&
                cpu.regs.EDX==condition && cpu.regs.ESI==source && cpu.regs.EDI==done &&
                cpu.regs.EBP==0xfeedface && cpu.regs.ESP==(c.fault?0x30ff0u:0x31000u) && (cpu.regs.F.pack()&0xffff)==0x47 &&
                (!c.fault || (cpu.regs.CR2==0x800000 && get32(pc,0x30ff4)==entry+15)) &&
                cpu.native_state_mask==cpu.native_mask_expected() &&
                // A cold first entry may execute CI while synchronous JIT installs it. Of the rare
                // cases' NaNs, an m32 one stays native (FP32 holds it); an m64 one leaves for the CI.
                (c.ci?d.entries_native==0:(!repeat || d.entries_native>0) && d.ccall_cells==0 &&
                    (c.rare && loaded && condition?(!repeat || d.indexed_ci_resumes>resumes_before):
                                                   d.indexed_ci_resumes==resumes_before));
            ++c.cases;
            if(!ok && c.failures++<12)std::printf("FAIL op=%.*s index=%u top=%u condition=%u mask=%x zero=%u graph=%u done=%u top=%u/%u sw=%x/%x mask=%x/%x banks=%d/%d mmx=%d flags=%x resumes=%llu notes=%u fip=%x fdp=%x fop=%x\n",
                int(c.op.size()),c.op.data(),index,top,condition,mask,zero,graph,get32(pc,done),f.top,expected.top,f.sw,expected.sw,
                f.native_wide_mask,expected.mask,std::memcmp(f.st_f,expected.narrow.data(),32),std::memcmp(f.st_d,expected.wide.data(),64),
                std::memcmp(f.mmx,expected.mmx.data(),64),cpu.regs.F.pack(),(unsigned long long)d.indexed_ci_resumes,notes,f.ins_off,f.data_off,f.opcode);
        });
    }
    return c.failures?1:0;
}

int run(bool ci,std::string_view op,u32 rc,bool packed,u32 stack_width,bool skip_load){
    const bool fault=op.ends_with("-fault"),rare=op.ends_with("-rare");
    if(fault)op.remove_suffix(6);else if(rare)op.remove_suffix(5);
    X87::core::default_native_precision=X87::core::NATIVE_FP32;
    X87::core::default_note_publication=packed?X87::core::NOTE_PACKED:X87::core::NOTE_NONE;
    system_config cfg{};
    cfg.pc_execution.native = !ci;
    cfg.pc_execution.asynchronous = false;
    cfg.pc_execution.hot_threshold = 0;
    cfg.pc_execution.duration_divisor = 2200;
    cfg.pc_cpu=i32(PC::cpu_kind::pentium3);cfg.pc_bios=1;cfg.pc_ram_mb=16;cfg.pc_cpu_mhz=400;
    auto *machine=new PC::core(cfg);auto &pc=*machine;pc.reset();pc.scheduler.run.func[1]=pc.scheduler.run.func[0];
    if(!pc.host_mmu_enabled||!el1::install_pc_memory())return 4;
    put32(pc,pd,pt|7);for(u32 n=0;n<1024;++n)put32(pc,pt+n*4,(n<<12)|0x67);
    const u64 descriptor=0x00cffa000000ffffull;
    std::memcpy(pc.ram_at(0x4000+24),&descriptor,8);
    const u64 gate=u64{0x8000}|(u64{0x1b}<<16)|(u64{0xef}<<40);
    std::memcpy(pc.ram_at(0x5000+14*8),&gate,8);
    const std::array<u8,12> handler={0xc7,0x05,0,0x40,2,0,2,0,0,0,0xeb,0xfe};
    std::memcpy(pc.ram_at(0x8000),handler.data(),handler.size());
    for(u32 index=0;index<7;++index){
        std::vector<u8> bytes{0x85,0xd2,0x74,0x04,0xdd,0x06,0xeb,0x02,0xd9,0x06,0x39,0xff,0xf9};
        if(skip_load){bytes[4]=0x90;bytes[5]=0x90;}
        bytes.push_back(op=="fst"||op=="fstp"?0xdd:0xd9);
        bytes.push_back(op=="fld"?0xc0+index:op=="fst"?0xd0+index:op=="fstp"?0xd8+index:op=="fxch"?0xc8+index:op=="chs"?0xe0:0xe1);
        if(stack_width){
            if(stack_width==16)bytes.push_back(0x66);
            bytes.push_back(0x60);
            if(stack_width==16)bytes.insert(bytes.end(),{0x66,0x31,0xc0,0x66,0x31,0xc9,0x66,0x31,0xd2});
            else bytes.insert(bytes.end(),{0x31,0xc0,0x31,0xc9,0x31,0xd2});
            if(stack_width==16)bytes.push_back(0x66);
            bytes.push_back(0x61);
            // Restore the flags expected by the enclosing x87 fixture.
            bytes.insert(bytes.end(),{0x39,0xff,0xf9});
        }
        if(fault)bytes.insert(bytes.end(),{0x8b,0x03}); // fault after the register operation
        bytes.insert(bytes.end(),{0xc7,0x07,1,0,0,0,0xeb,0xfe});
        std::memcpy(pc.ram_at(code+index*256),bytes.data(),bytes.size());
    }
    pc.cpu.visit([&](auto &cpu){
        cpu.set_x87_mode(2);
        cpu.regs=X86::REGS{};cpu.regs.CR3=pd;cpu.regs.CR0=0x80000001;cpu.regs.CR4=0x600;
        cpu.regs.GDTR.base=0x4000;cpu.regs.GDTR.limit=0x3f;cpu.regs.IDTR.base=0x5000;cpu.regs.IDTR.limit=0x7ff;
        cpu.regs.CS=0x1b;cpu.regs.SS=cpu.regs.DS=cpu.regs.ES=cpu.regs.FS=cpu.regs.GS=0x23;
        for(u32 n=0;n<6;++n){auto &d=cpu.segd[n];d.base=0;d.limit=0xffffffff;d.db=d.wr=d.valid=d.flat=d.flat_write=true;d.pl=3;}
        cpu.native_mask_refresh();
    });
    context c{&pc,ci,op,rc,fault,rare,packed,skip_load};X86::host_mmu::flush();const int status=el1::enter(payload,&c);
    std::printf("CFG registers tier=%s op=%.*s rc=%u fault=%u rare=%u cases=%u failures=%u\n",ci?"ci":"native",int(op.size()),op.data(),rc,fault,rare,c.cases,c.failures);
    const bool shutdown=el1::shutdown();el1::remove_pc_memory();delete machine;return status||!shutdown?1:0;
}
}

int main(int argc,char **argv){
    if(argc!=4&&argc!=5)return 2;const std::string_view policy=argc==5?argv[4]:"none";const bool packed=policy.starts_with("packed");
    const u32 stack_width=policy=="packed-stack16"?16:policy=="packed-stack32"?32:0;const bool ci=std::string_view(argv[1])=="ci";
    if(!el1::prepare_pc_memory())return 3;int result=1;
    std::thread worker([&]{result=run(ci,argv[2],std::atoi(argv[3]),packed,stack_width,policy=="packed-skip");});worker.join();return result;
}
