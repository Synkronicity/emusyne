// Exercise complete FX images through real guest execution and fault delivery.
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <thread>
#include <vector>
namespace {
#if defined(_WIN32)
int setenv(const char *name,const char *value,int overwrite) {
    return !overwrite && std::getenv(name) ? 0 : _putenv_s(name,value);
}
#endif
constexpr u32 pd=0x1000,pt=0x2000,gdt=0x4000,idt=0x5000,code=0x10000;
constexpr u32 source=0x20000,destination=0x24000,done=0x26000,stack=0x30000;
struct program {
    std::vector<u8> bytes;
    void emit(std::initializer_list<u8> b){bytes.insert(bytes.end(),b);}
    void imm(u32 n){for(u32 i=0;i<4;++i)bytes.push_back(n>>(i*8));}
};
void put32(PC::core &p,u32 a,u32 v){std::memcpy(p.ram_at(a),&v,4);}
u32 get32(PC::core &p,u32 a){u32 v;std::memcpy(&v,p.ram_at(a),4);return v;}
using image=std::array<u8,512>;
void put(image &v,u32 at,u64 n,u32 size){for(u32 i=0;i<size;++i)v[at+i]=n>>(i*8);}
u64 get(const image &v,u32 at,u32 size){u64 r=0;for(u32 i=0;i<size;++i)r|=u64(v[at+i])<<(i*8);return r;}

u64 rounded(u64 n,u32 shift,bool negative,u32 rc){
    const u64 discarded=n&((u64{1}<<shift)-1),half=u64{1}<<(shift-1),q=n>>shift;
    const bool increment=rc==0?(discarded>half || (discarded==half && (q&1))):
        rc==1?(negative && discarded):rc==2?(!negative && discarded):false;
    return q+increment;
}

image expected_image(const image &original,u32 precision,bool software,bool sse){
    image v=original;
    put(v,0,(get(v,0,2)&0x1f3f)|0x40,2);
    const u32 rc=(get(v,0,2)>>10)&3;
    if(!software)for(u32 n=0;n<8;++n){
        u64 lo=get(v,32+n*16,8);u32 hi=get(v,40+n*16,2),exp=hi&0x7fff;
        if(hi==0xffff || exp==0)continue;
        lo=rounded(lo,11,sizeof(long double)==sizeof(double)?false:bool(hi&0x8000),rc);
        if(lo>>53){lo>>=1;++exp;}
        if(precision==X87::core::NATIVE_FP32){
            lo=rounded(lo,29,hi&0x8000,rc);
            if(lo>>24){lo>>=1;++exp;}
            lo<<=40;
        }else lo<<=11;
        put(v,32+n*16,lo,8);put(v,40+n*16,(hi&0x8000)|exp,2);
    }
    if(sse)put(v,28,0xffbf,4);
    else {put(v,24,0,8);for(u32 i=160;i<288;++i)v[i]=0;}
    for(u32 i=464;i<512;++i)v[i]=0xa5;
    return v;
}

struct deadline_observer {
    PC::core *pc; u32 loop; bool ok=true; u32 count=0;
};
void observe_deadline(void *ptr,u64,u64 cycle,u32) {
    auto &o=*static_cast<deadline_observer*>(ptr);
    const auto &regs=o.pc->cpu.regs();
    // The loop's JNE is the shared owner boundary. Restoring the same CW class
    // must not invent an interior scheduler checkpoint in either execution tier.
    if(regs.EIP!=o.loop) {
        std::printf("interior FX deadline: cycle=%llu eip=%x loop=%x ecx=%u\n",
                    (unsigned long long)cycle,regs.EIP,o.loop,regs.ECX);
        o.ok=false;
    }
    ++o.count;
}

u8 target_mode=2;
int payload(void *p){
    auto &pc=*static_cast<PC::core*>(p);
    pc.cpu.visit([](auto &cpu){cpu.set_x87_mode(target_mode);});
    pc.scheduler.run_for_cycles(2'000'000);return 0;
}

int run(bool ci,std::string_view scenario,u32 rc){
    const bool software=scenario=="soft",sse=scenario!="nosse",rare=scenario=="rare";
    const bool slow_save=scenario.starts_with("slow-save");
    const bool host_width=scenario.starts_with("slow-save-host");
    const u8 saved_ftw=scenario.ends_with("empty")?0:0xad;
    const bool save_fault=scenario=="save-fault",load_fault=scenario=="restore-fault";
    const bool invalid=scenario=="mxcsr",align=scenario=="align";
    const bool fault=save_fault||load_fault||invalid||align;
    const u32 precision=scenario=="fp64"?X87::core::NATIVE_FP64:
        scenario=="mixed" || host_width?X87::core::NATIVE_MIXED:X87::core::NATIVE_FP32;
    X87::core::default_native_precision=precision;target_mode=software?0:host_width?1:2;
    system_config cfg{};
    cfg.pc_execution.native = !ci;
    cfg.pc_execution.asynchronous = false;
    cfg.pc_execution.hot_threshold = 0;
    cfg.pc_execution.shared_cfg = !slow_save;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    cfg.pc_execution.native_diagnostics.slow_rep_blocks = slow_save;
    cfg.pc_execution.native_diagnostics.checked_writes = scenario == "slow-save-checked";
#endif
    cfg.pc_cpu=i32(PC::cpu_kind::pentium3);cfg.pc_bios=1;
    cfg.pc_ram_mb=16;cfg.pc_cpu_mhz=400;
    auto *machine=new PC::core(cfg);auto &pc=*machine;pc.reset();pc.scheduler.run.func[1]=pc.scheduler.run.func[0];
    if(!pc.host_mmu_enabled || !el1::install_pc_memory())return 4;
    put32(pc,pd,pt|7);for(u32 n=0;n<1024;++n)put32(pc,pt+n*4,(n<<12)|0x67);
    const u64 descriptor=0x00cffa000000ffffull;std::memcpy(pc.ram_at(gdt+24),&descriptor,8);
    for(u32 vector:{6u,7u,13u,14u}){
        const u32 handler=0x8000+vector*32;
        const u64 gate=(handler&0xffffu)|(u64{0x1b}<<16)|(u64{0xef}<<40)|(u64{handler>>16}<<48);
        std::memcpy(pc.ram_at(idt+vector*8),&gate,8);
        program h;h.emit({0xc7,0x05});h.imm(done+4);h.imm(vector);
        h.emit({0x8b,0x44,0x24,u8(vector==13||vector==14?4:0),0xa3});h.imm(done+8);h.emit({0xeb,0xfe});
        std::memcpy(pc.ram_at(handler),h.bytes.data(),h.bytes.size());
    }
    const u16 restored_cw=(scenario=="class-change"?0x37e:0x37f)|(rc<<10);
    image initial{};put(initial,0,restored_cw,2);put(initial,2,0x5900,2); // TOP=3, C0/C3
    put(initial,4,saved_ftw,1);put(initial,6,0x567,2);put(initial,8,0x12345678,4);
    put(initial,12,0x23,2);put(initial,16,0x87654321,4);put(initial,20,0x2b,2);
    put(initial,24,0x1f80|(rc<<13),4);
    const std::array<u64,8> lows={0x8000000000000000ull,0xc000000000000000ull,0,0,
        0x8000008000000001ull,0xffffffffffffffffull,0x87654321abcdef01ull,0xabcdefabcdefabcdull};
    const std::array<u16,8> highs={0x3fff,0xc000,0,0x8000,0x3fff,0xbfff,0xffff,0x3ffe};
    for(u32 n=0;n<8;++n){put(initial,32+n*16,lows[n],8);put(initial,40+n*16,highs[n],2);}
    if(rare){put(initial,32,0xc000000000000000ull,8);put(initial,40,0x7fff,2);}
    for(u32 n=0;n<32;++n)put(initial,160+n*4,0x12345678u+n*0x11111111u,4);
    std::memcpy(pc.ram_at(source),initial.data(),512);std::memset(pc.ram_at(destination),0xa5,512);
    auto invalid_image=initial;put(invalid_image,24,0x1fc0,4);
    put(invalid_image,0,0x77f,2);put(invalid_image,2,0x100,2);
    put(invalid_image,8,0xfedcba98,4);put(invalid_image,32,0,8);
    put(invalid_image,40,0,2);put(invalid_image,160,0xdeadbeef,4);
    std::memcpy(pc.ram_at(source+0x2000),invalid_image.data(),512);
    std::memset(pc.ram_at(0x40f00),0xa5,512);
    std::memcpy(pc.ram_at(0x40f00),invalid_image.data(),save_fault?0:512);
    if(save_fault||load_fault)put32(pc,pt+0x41*4,0);
    put32(pc,done,0);put32(pc,done+4,0);
    program p;p.emit({0xb9});p.imm(64);p.emit({0xbe});p.imm(source);p.emit({0xbf});p.imm(destination);
    const u32 loop=p.bytes.size();
    if(!software && !fault && scenario!="class-change") {
        put32(pc,source+0x1000,0x3f800000);
        p.emit({0x0f,0x77,0xd9,0x05});p.imm(source+0x1000); // dirty x87 cache before restore
    }
    p.emit({0x39,0xff,0xf9}); // CMP EDI,EDI; STC: ZF/PF/CF must survive both FX instructions
    const u32 restore_ip=code+p.bytes.size();
    p.emit({0x0f,0xae,0x0e}); // FXRSTOR [ESI]
    if(slow_save) {
        // Poison the high half on every iteration, including after native adoption.
        // The initial CI execution must not pre-fill bytes that a truncated JIT
        // write later leaves untouched (FTW, reserved byte, and FOP here).
        p.emit({0xc7,0x47,4});p.imm(0xa5a5a5a5);
    }
    const u32 save_ip=code+p.bytes.size();p.emit({0x0f,0xae,0x07}); // FXSAVE [EDI]
    if(slow_save) {
        // A zero-count REP keeps the existing compiler diagnostic's forced checked
        // memory route in this owner without adding any guest memory accesses.
        // FXSAVE must overwrite every byte even when all its 8-byte stores go cold.
        p.emit({0x51,0xb9});p.imm(0);p.emit({0xf3,0xa4,0x59});
    }
    p.emit({0x9f,0x88,0x25});p.imm(done+12); // LAHF; MOV [flags],AH
    p.emit({0x49,0x0f,0x85});p.imm(u32(i32(loop)-i32(p.bytes.size()+4)));
    if(fault){
        p.emit({save_fault?u8(0xbf):u8(0xbe)});p.imm(save_fault||load_fault?0x40f00:source+0x2000+(align?1:0));
        p.emit({0xb9});p.imm(1);p.emit({0xe9});p.imm(u32(i32(loop)-i32(p.bytes.size()+4)));
    }else {p.emit({0xc7,0x05});p.imm(done);p.imm(1);p.emit({0xeb,0xfe});}
    std::memcpy(pc.ram_at(code),p.bytes.data(),p.bytes.size());
    pc.cpu.visit([&](auto &cpu){
        cpu.set_x87_mode(2);
        cpu.regs=X86::REGS{};cpu.regs.F.unpack(2);cpu.regs.EIP=code;cpu.regs.ESP=stack+4096;
        cpu.regs.CS=0x1b;cpu.regs.SS=cpu.regs.DS=cpu.regs.ES=cpu.regs.FS=cpu.regs.GS=0x23;
        cpu.regs.CR3=pd;cpu.regs.CR0=0x80000001;cpu.regs.CR4=sse?0x600:0;
        cpu.regs.GDTR.base=gdt;cpu.regs.GDTR.limit=0x3f;cpu.regs.IDTR.base=idt;cpu.regs.IDTR.limit=0x7ff;
        for(u32 s=0;s<6;++s){auto &d=cpu.segd[s];d.base=0;d.limit=0xffffffff;d.db=d.wr=d.valid=d.flat=d.flat_write=true;d.pl=3;}
        cpu.native_mask_refresh();
    });
    deadline_observer observer{&pc,code+loop};
    if(scenario=="timing")for(u32 n=0;n<24;++n)
        pc.scheduler.only_add_abs(1001+n*137,0,&observer,&observe_deadline,nullptr);
    X86::host_mmu::flush();const int result=el1::enter(payload,&pc);
    bool ok=result==0 && get32(pc,done)==u32(!fault) && get32(pc,done+4)==(fault?(invalid||align?13u:14u):0u);
    if(fault)ok &= get32(pc,done+8)==(save_fault?save_ip:restore_ip);
    ok &= *pc.ram_at(done+12)==0x47;
    if(scenario=="timing")ok &= observer.ok && observer.count==24;
    image expected=expected_image(initial,precision,software || host_width,sse);
    if(rare){put(expected,32,0xc000000000000000ull,8);put(expected,40,0xffff,2);}
    for(u32 n=0;n<512;++n)if(*pc.ram_at(destination+n)!=expected[n]){
        std::printf("image[%u]=%02x expected=%02x\n",n,*pc.ram_at(destination+n),expected[n]);ok=false;
    }
    if(save_fault)for(u32 n=0;n<256;++n)ok &= *pc.ram_at(0x40f00+n)==0xa5;
    pc.cpu.visit([&](auto &cpu){
        ok &= cpu.fpu.top==3 && cpu.fpu.cw==restored_cw && cpu.fpu.status()==0x5900;
        ok &= cpu.fpu.opcode==0x567 && cpu.fpu.ins_off==0x12345678 && cpu.fpu.data_off==0x87654321;
        ok &= cpu.mxcsr==(sse?(0x1f80|(rc<<13)):0x1f80);
        for(u32 n=0;n<32;++n)ok &= cpu.xmm[n/4].lane[n%4]==(sse?u32(get(initial,160+n*4,4)):0u);
        for(u32 i=0;i<8;++i){
            const u32 physical=(3+i)&7,exp=highs[i]&0x7fff;
            const u8 tag=!(saved_ftw&(1u<<physical))?X87::TAG_empty:exp==0?(lows[i]?X87::TAG_special:X87::TAG_zero):
                exp==0x7fff || !(lows[i]>>63)?X87::TAG_special:X87::TAG_valid;
            if(!rare)ok &= cpu.fpu.tag[physical]==tag;
        }
        ok &= cpu.native_state_mask==cpu.native_mask_expected();
        const auto d=cpu.native_debug();
        ok &= ci?d.compiles==0 && d.entries_native==0:d.compiles>0 && d.entries_native>0 &&
            d.p6simd_cells>=2 && d.p6_helper_cells==0 && d.ccall_cells==0 &&
            (rare?d.indexed_ci_resumes>0:fault?true:d.indexed_ci_resumes==0);
        std::printf("FX tier=%s case=%.*s rc=%u compiles=%llu entries=%llu helpers=%llu/%llu resumes=%llu fault=%u ip=%x %s\n",
            ci?"ci":"native",int(scenario.size()),scenario.data(),rc,(unsigned long long)d.compiles,
            (unsigned long long)d.entries_native,(unsigned long long)d.p6_helper_cells,(unsigned long long)d.ccall_cells,
            (unsigned long long)d.indexed_ci_resumes,get32(pc,done+4),get32(pc,done+8),ok?"PASS":"FAIL");
    });
    if(!el1::shutdown())ok=false;el1::remove_pc_memory();delete machine;return ok?0:1;
}
}

int main(int argc,char **argv){
    if(argc!=4)return 2;const bool ci=std::string_view(argv[1])=="ci";
#if !defined(PC_LOCKSTEP_DIAG) || !PC_LOCKSTEP_DIAG
    if(std::string_view(argv[2]).starts_with("slow-save")) {
        std::fprintf(stderr,"slow-save requires a PC_LOCKSTEP_DIAG build\n");return 2;
    }
#endif
    if(!el1::prepare_pc_memory())return 3;int result=1;
    std::thread worker([&]{result=run(ci,argv[2],std::atoi(argv[3]));});worker.join();return result;
}
