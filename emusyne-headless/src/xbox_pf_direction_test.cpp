// A guest #PF's error code through the host windows: in the process on arm64, under KVM on x86-64 ("mir"
// there is para, whose FXSAVE reports the hardware's CR2, the operand's last byte on Zen 2).
// An instruction that writes reports W=1 however its tier reaches the page, a load first (the CI's
// load_for_write, MIR's old-value store, a copied RMW) or the store itself; one that only reads reports
// W=0. Each site meets its target first, after RAM (raw), after a device (checked), or with a read of
// it mapped already. Faults restart: EIP, ESP, flags, registers, x87 TOP and the kept value are the
// instruction's and the target has written nothing. An access that succeeds leaves A, D and the bytes as
// the hardware does.
// usage: xbox-pf-direction-test ci|mir|copied|tiered
#include "system/xbox/xbox_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#if defined(__x86_64__) // x86-64's fault path is the resident runtime's: under KVM here
#include "resident/el1_host.h"
#include "boards/pc_el1.h"
#include <functional>
#endif
#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace {
constexpr u32 ram_page=0x102000,device=0xfd700100,absent=0x100000,read_only=0x101000,split=0xffffe; // device: instance memory
constexpr u32 clean=0x103000,supervisor=0x104000;
constexpr u32 err_at=0x50000,cr2_at=0x50004,count_at=0x50008,eip_at=0x5000c,sw_at=0x50010,st0_at=0x50014,eax_at=0x50018;
constexpr u32 stack=0x80000,kernel_stack=0x7f000,to_ring3=0x12000,tss=0x6000;
constexpr u32 seed=0x5a5a5a5a;

struct instruction {
    const char *name;
    std::vector<u8> bytes;
    u32 fault_at; // the access's offset in bytes
    u32 size;
    bool writes;
    u32 pushed{};  // bytes on the stack when it faults
    bool kept{};   // 1.0 stays in ST(0) when it faults
    bool same{};   // its store leaves the seed's bytes
    u32 ecx{1},eax{},edx{}; // when it faults
};
// A zero-count shift. x86-64's tiers keep P6's rule, as Zen 2's hardware does: it faults as a write, and
// sets D, storing what was there. arm64's tiers only read.
#if defined(EMUSYNE_X64_PARA)
constexpr bool zero_shift_writes=true;
#else
constexpr bool zero_shift_writes=false;
#endif
const std::vector<instruction> instructions={
    {"add m,1",{0x83,0x03,0x01},0,4,true},
    {"lock add m,1",{0xf0,0x83,0x03,0x01},0,4,true},
    {"inc m",{0xff,0x03},0,4,true},
    {"neg m",{0xf7,0x1b},0,4,true},
    {"not m",{0xf7,0x13},0,4,true},
    {"adc m,1",{0x83,0x13,0x01},0,4,true}, // these read CF: a retry after a changed one goes wrong
    {"sbb m,1",{0x83,0x1b,0x01},0,4,true},
    {"rcl m,1",{0xd1,0x13},0,4,true},
    {"rcr m,cl",{0xd3,0x1b},0,4,true},
    {"shl m,1",{0xd1,0x23},0,4,true},
    {"shl m,cl",{0xd3,0x23},0,4,true},
    {"shld m,eax,1",{0x0f,0xa4,0x03,0x01},0,4,true},
    {"shrd m,eax,cl",{0x0f,0xad,0x03},0,4,true},
    {"xchg m,eax",{0x87,0x03},0,4,true},
    {"xadd m,eax",{0x0f,0xc1,0x03},0,4,true,0,false,true},
    {"cmpxchg m,edx",{0xb8,0x5a,0x5a,0x5a,0x5a,0x0f,0xb1,0x13},5,4,true,0,false,false,1,seed},
    {"cmpxchg fails",{0xb8,0x01,0x00,0x00,0x00,0x0f,0xb1,0x13},5,4,true,0,false,true,1,1},
    {"cmpxchg8b m",{0xb8,0x5a,0x5a,0x5a,0x5a,0xba,0x5a,0x5a,0x5a,0x5a,0x0f,0xc7,0x0b},10,8,true,0,false,false,1,seed,seed},
    {"cmpxchg8b fails",{0xb8,0x01,0x00,0x00,0x00,0x0f,0xc7,0x0b},5,8,true,0,false,true,1,1},
    {"bts m,eax",{0x0f,0xab,0x03},0,4,true},
    {"btr m,eax",{0x0f,0xb3,0x03},0,4,true,0,false,true},
    {"bts m,0",{0x0f,0xba,0x2b,0x00},0,4,true},
    {"mov m,eax",{0x89,0x03},0,4,true},
    {"setz m",{0x0f,0x94,0x03},0,1,true},
    {"stosd",{0x89,0xdf,0xab},2,4,true},
    {"pop m",{0x50,0x8f,0x03},1,4,true,4},
    {"fstp m32",{0xd9,0xe8,0xd9,0x1b},2,4,true,0,true},
    {"fistp m32",{0xd9,0xe8,0xdb,0x1b},2,4,true,0,true},
    {"fnstcw m",{0xd9,0x3b},0,2,true},
    {"movss m,xmm0",{0xf3,0x0f,0x11,0x03},0,4,true},
    {"movups m,xmm0",{0x0f,0x11,0x03},0,16,true},
    {"movlps m,xmm0",{0x0f,0x13,0x03},0,8,true},
    {"movq m,mm0",{0x0f,0x7f,0x03},0,8,true},
    // Stores the copied tier leaves to its exact services.
    {"movd m,mm0",{0x0f,0x7e,0x03},0,4,true},
    {"movntq m,mm0",{0x0f,0xe7,0x03},0,8,true},
    {"movhps m,xmm0",{0x0f,0x17,0x03},0,8,true},
    {"movntps m,xmm0",{0x0f,0x2b,0x03},0,16,true},
    {"fxsave m",{0x0f,0xae,0x03},0,512,true},
    {"fstp m80",{0xd9,0xe8,0xdb,0x3b},2,10,true,0,true},
    {"fnstenv m",{0xd9,0x33},0,28,true},
    {"lock xadd m,eax",{0xf0,0x0f,0xc1,0x03},0,4,true,0,false,true},
    {"lock cmpxchg m",{0xb8,0x5a,0x5a,0x5a,0x5a,0xf0,0x0f,0xb1,0x13},5,4,true,0,false,false,1,seed},
    {"lock cmpxchg8b",{0xb8,0x01,0x00,0x00,0x00,0xf0,0x0f,0xc7,0x0b},5,8,true,0,false,true,1,1},
    {"lock bts m,eax",{0xf0,0x0f,0xab,0x03},0,4,true},
    {"mov eax,m",{0x8b,0x03},0,4,false},
    {"shl m,0",{0xc1,0x23,0x00},0,4,zero_shift_writes,0,false,zero_shift_writes},
    {"shl m,cl=0",{0x51,0x31,0xc9,0xd3,0x23,0x59},3,4,zero_shift_writes,4,false,zero_shift_writes,0},
#if defined(EMUSYNE_X64_PARA)
    {"shld m,eax,0",{0x0f,0xa4,0x03,0x00},0,4,true,0,false,true},
    {"shrd m,eax,0",{0x0f,0xac,0x03,0x00},0,4,true,0,false,true},
#endif
    {"add eax,m",{0x03,0x03},0,4,false},
    {"cmp m,1",{0x83,0x3b,0x01},0,4,false},
    {"push m",{0xff,0x33,0x58},0,4,false},
    {"fld m32",{0xd9,0x03,0xdd,0xd8},0,4,false},
    {"movss xmm1,m",{0xf3,0x0f,0x10,0x0b},0,4,false},
    {"movq mm1,m",{0x0f,0x6f,0x0b},0,8,false},
};
struct target_kind {
    const char *name;
    u32 target,cr2,cr0;
    u32 present;    // the error code's P bit
    bool read_faults,write_faults;
    u32 pte;        // its PTE, A and D clear; 0: nothing to check
    bool ring3;
};
constexpr u32 wp=0x80010001,no_wp=0x80000001;
const std::array<target_kind,8> targets{{
    {"absent",absent,absent,wp,0,true,true,0,false},
    {"read-only",read_only,read_only,wp,1,false,true,read_only|5,false},
    {"split",split,absent,wp,0,true,true,0,false},
    {"clean",clean,0,wp,0,false,false,clean|7,false},
    {"no-wp",read_only,0,no_wp,0,false,false,read_only|5,false},
    {"supervisor",supervisor,supervisor,wp,1,true,true,supervisor|3,true},
    {"absent r3",absent,absent,wp,0,true,true,0,true},
    {"read-only r3",read_only,read_only,no_wp,1,false,true,read_only|5,true},
}};
struct flavor { const char *name; u32 first,passes; bool mapped; };
const std::array<flavor,4> flavors{{{"first",0,1,false},{"raw",ram_page,64,false},{"checked",device,64,false},
                                    {"mapped",0,1,true}}};
}

int main(int argc,char **argv) {
    std::setvbuf(stdout,nullptr,_IOLBF,0); // a hang shows its case
    const std::string mode=argc>1?argv[1]:"";
    system_config config{};
    config.pc_execution.native=mode!="ci";
    config.pc_execution.asynchronous=false;
    config.pc_execution.hot_threshold=0;
    if(mode=="copied") {
        // As --pc-execution jit-copied: copied bodies at first entry, MIR never.
        config.pc_execution.asynchronous=true;
        config.pc_execution.hot_threshold=UINT32_MAX;
        config.pc_execution.tiered_compilation=true;
        config.pc_execution.mir_upgrades=false;
        config.pc_execution.baseline_threshold=1;
    } else if(mode=="tiered") {
        // As --pc-execution jit-tiered, the Quest's default, hot at once: a raw MIR body's reflected
        // access continues in the copied body.
        config.pc_execution.asynchronous=true;
        config.pc_execution.hot_threshold=1;
        config.pc_execution.tiered_compilation=true;
        config.pc_execution.baseline_threshold=1;
    } else if(mode!="ci"&&mode!="mir") {
        std::fprintf(stderr,"usage: xbox-pf-direction-test ci|mir|copied|tiered\n");
        return 2;
    }
#if defined(__x86_64__)
    if(!el1::prepare_pc_memory()) { std::fprintf(stderr,"could not prepare resident memory\n"); return 3; }
#endif
    auto b=std::make_unique<XBOX::core>(config);
    std::vector<u8> flash(256*1024,0xff);
    std::array<u8,512> rom{};
    rom.fill(0xf4);
    if(!b->load_firmware(flash,rom)||!b->install_aperture()) {
        std::fprintf(stderr,"could not install the aperture\n");
        return 3;
    }
#if defined(__x86_64__)
    if(!el1::install_pc_memory()) { std::fprintf(stderr,"could not install resident memory\n"); return 3; }
    const std::function<int()> body=[&]()->int {
#endif
    u8 *const ram=b->ram_data();
    const auto put=[&](u32 a,u32 v){std::memcpy(ram+a,&v,4);};
    const auto get=[&](u32 a){u32 v;std::memcpy(&v,ram+a,4);return v;};
    put(0x1000,0x2007);put(0x1000+(device>>22)*4,0x3007);
    for(u32 n=0;n<1024;++n){put(0x2000+n*4,(n<<12)|7);put(0x3000+n*4,((device&0xffc00000u)+(n<<12))|7);}
    put(0x2000+(absent>>12)*4,0);
    put(0x2000+(read_only>>12)*4,read_only|5);
    // Ring 3 comes from here, with EDI the site: the #PF then takes the TSS's stack.
    const u8 ring3_code[]={
        0xdb,0xe3,                   // fninit
        0x0f,0x20,0xd8,0x0f,0x22,0xd8, // mov eax,cr3; mov cr3,eax
        0x66,0xb8,0x28,0x00,0x0f,0x00,0xd8, // mov ax,28h; ltr ax
        0x6a,0x23,0x1f,0x6a,0x23,0x07, // push 23h; pop ds; push 23h; pop es
        0x31,0xc0,                   // xor eax,eax
        0x6a,0x23,0x68,u8(stack),u8(stack>>8),u8(stack>>16),u8(stack>>24), // push 23h; push the user stack
        0x9c,0x6a,0x1b,0x57,0xcf};   // pushfd; push 1bh; push edi; iret
    std::memcpy(ram+to_ring3,ring3_code,sizeof ring3_code);
    put(tss+4,kernel_stack);put(tss+8,0x10);
    const auto pci=[&](u32 offset,u32 data){b->write_io(0xcf8,0x80000000|offset,4);b->write_io(0xcfc,data,4);};
    pci(0xf018,0x10100);pci(0xf020,0xfdf0fd00);pci(0x10010,0xfd000000); // the NV2A's registers at FD000000h
    pci(0xf004,2);pci(0x10004,2);
    // Flat code and data, and a #PF gate. The handler keeps what the CPU reported.
    put(0x4008,0x0000ffff);put(0x400c,0x00cf9a00);put(0x4010,0x0000ffff);put(0x4014,0x00cf9200);
    put(0x4018,0x0000ffff);put(0x401c,0x00cffa00);put(0x4020,0x0000ffff);put(0x4024,0x00cff200); // ring 3
    put(0x4028,(tss<<16)|0x67);
    constexpr u32 handler=0x11000;
    put(0x5000+14*8,(8u<<16)|(handler&0xffff));put(0x5000+14*8+4,(handler&0xffff0000u)|0x8e00);
    const u8 handler_code[]={
        0xa3,0x18,0x00,0x05,0x00,    // mov [eax_at],eax
        0x58,                        // pop eax: the error code
        0xa3,0x00,0x00,0x05,0x00,    // mov [err_at],eax
        0x58,                        // pop eax: EIP
        0xa3,0x0c,0x00,0x05,0x00,    // mov [eip_at],eax
        0x0f,0x20,0xd0,              // mov eax,cr2
        0xa3,0x04,0x00,0x05,0x00,    // mov [cr2_at],eax
        0xff,0x05,0x08,0x00,0x05,0x00, // inc dword [count_at]
        0xdd,0x3d,0x10,0x00,0x05,0x00, // fnstsw [sw_at]
        0xd9,0x15,0x14,0x00,0x05,0x00, // fst dword [st0_at]
        0xeb,0xfe};                  // jmp $
    std::memcpy(ram+handler,handler_code,sizeof handler_code);
    auto &cpu=b->cpu;
    u32 at=0x200000,cases=0,failed=0;
    for(const auto &t:targets)for(const auto &f:flavors)for(const auto &i:instructions) {
        if(t.target==split&&i.size<3)continue; // fits the first page
        if(t.target==split&&(i.size==512||std::string(i.name).rfind("movntps",0)==0))continue; // these need their alignment
        if(f.mapped&&(t.read_faults||t.ring3))continue; // the read that maps it would fault
        // TLB and A/D start clean, then each pass meets its target once it comes round to it.
        std::vector<u8> code{0xdb,0xe3,0x0f,0x20,0xd8,0x0f,0x22,0xd8};           // fninit; mov eax,cr3; mov cr3,eax
        if(f.mapped)code.insert(code.end(),{0x83,0x3e,0x00});                    // cmp dword [esi],0
        code.insert(code.end(),{0x31,0xc0,0x31,0xd2,0x6a,0x46,0x9d});            // xor eax,eax; xor edx,edx; push 46h; popfd
        const u32 site=at+code.size();
        code.insert(code.end(),i.bytes.begin(),i.bytes.end());
        code.push_back(0x49);code.push_back(0x75);code.push_back(u8(site-(at+code.size()+1))); // dec ecx; jnz site
        code.insert(code.end(),{0x39,0xf3,0x74,0x10});                                         // cmp ebx,esi; je done
        code.insert(code.end(),{0x89,0xf3,0xb9,0x01,0x00,0x00,0x00});                          // mov ebx,esi; mov ecx,1
        code.insert(code.end(),{0x31,0xc0,0x31,0xd2,0x6a,0x46,0x9d});                          // the same registers and flags
        code.push_back(0xeb);code.push_back(u8(site-(at+code.size()+1)));                      // jmp site
        code.insert(code.end(),{0xeb,0xfe});                                                   // done: jmp $
        if(code.size()>0x40)std::abort();
        std::memcpy(ram+at,code.data(),code.size());
        for(u32 a:{err_at,cr2_at,count_at,eip_at,sw_at,st0_at,eax_at})put(a,0);
        ram[split]=ram[split+1]=0xa5;
        put(0x402c,(tss&0xff000000u)|0x8900|((tss>>16)&0xff)); // an available TSS again
        if(t.pte) {
            put(0x2000+(t.target>>12)*4,t.pte);
            for(u32 n=0;n<4;++n)put(t.target+n*4,seed);
        }
        cpu.regs=X86::REGS{};
        cpu.regs.CR0=t.cr0;cpu.regs.CR3=0x1000;cpu.regs.CR4=0x600;
        cpu.regs.GDTR.base=0x4000;cpu.regs.GDTR.limit=0x2f;cpu.regs.IDTR.base=0x5000;cpu.regs.IDTR.limit=0x1ff;
        cpu.regs.EIP=t.ring3?to_ring3:at;cpu.regs.CS=8;cpu.regs.SS=cpu.regs.DS=cpu.regs.ES=0x10;
        cpu.regs.ESP=t.ring3?kernel_stack:stack;cpu.regs.EDI=site;
        cpu.regs.EBX=f.first?f.first:t.target;cpu.regs.ESI=t.target;cpu.regs.ECX=f.passes;
        for(auto &d:cpu.segd){d.base=0;d.limit=0xffffffff;d.db=d.wr=d.valid=d.flat=d.flat_write=true;d.pl=0;}
        cpu.native_mask_refresh();X86::host_mmu::flush();
        b->run_cycles(1'000'000);
        const bool expect_fault=i.writes?t.write_faults:t.read_faults;
        const u32 err=get(err_at),cr2=get(cr2_at),count=get(count_at),eip=get(eip_at);
        const u32 want_err=t.present|(t.ring3?4u:0u)|(i.writes?2u:0u);
        bool good=count==(expect_fault?1u:0u)&&!b->stopped.valid;
        // The frame the handler's two pops leave, and what the instruction left of the stack and x87.
        const u32 want_esp=t.ring3?kernel_stack-16:stack-i.pushed-8;
        const u32 esp=cpu.regs.ESP,top=(get(sw_at)>>11)&7,st0=get(st0_at);
        if(expect_fault) {
            bool right_cr2=cr2==t.cr2;
#if defined(EMUSYNE_X64_PARA)
            // Para runs FXSAVE as it is: Zen 2 reports the operand's last byte.
            right_cr2=right_cr2||(mode=="mir"&&!std::strcmp(i.name,"fxsave m")&&cr2==t.cr2+511);
#endif
            good=good&&err==want_err&&right_cr2&&eip==site+i.fault_at&&esp==want_esp;
            if(t.ring3)good=good&&get(kernel_stack-8)==stack-i.pushed;
            good=good&&(get(esp+4)&0x8d5)==0x44; // the frame's EFLAGS: as POPFD left them
            good=good&&get(eax_at)==i.eax&&cpu.regs.EDX==i.edx&&cpu.regs.ECX==i.ecx&&
                 cpu.regs.EBX==t.target&&cpu.regs.ESI==t.target;
            good=good&&top==(i.kept?7u:0u);
            if(i.kept)good=good&&st0==0x3f800000;
        }
        if(t.target==split)good=good&&ram[split]==0xa5&&ram[split+1]==0xa5;
        // The page's own state. A fault wrote nothing and set no D; one that went through set A, D
        // if it writes, and stored.
        u32 pte=0;
        bool changed=false;
        if(t.pte) {
            pte=get(0x2000+(t.target>>12)*4);
            for(u32 n=0;n<4;++n)changed=changed||get(t.target+n*4)!=seed;
            const bool wrote=!expect_fault&&i.writes;
            good=good&&((pte&0x40)!=0)==wrote;
            if(!expect_fault)good=good&&(pte&0x20);
            good=good&&changed==(wrote&&!i.same);
        }
        ++cases;
        failed+=!good;
        std::printf("%-6s %-12s %-7s %-15s err=%x cr2=%08x eip=+%x count=%u esp=%08x fl=%03x eax=%08x edx=%08x ecx=%x top=%u st0=%08x pte=%03x %s %s\n",
                    mode.c_str(),t.name,f.name,i.name,err,cr2,eip?eip-site:0,count,esp,expect_fault?get(esp+4)&0x8d5:0,
                    get(eax_at),cpu.regs.EDX,cpu.regs.ECX,top,st0,pte&0xfff,changed?"changed":"same",good?"PASS":"FAIL");
        if(b->stopped.valid) {
            std::printf("the machine stopped: address %08x value %08x width %u eip %08x\n",b->stopped.address,
                        b->stopped.value,b->stopped.width,b->stopped.eip);
            b->stopped={};
        }
        at+=0x40;
    }
    // A REP MOVS running into the absent page, by either operand. They overlap, so a retry from
    // anywhere but the faulting iteration changes the bytes; a whole-page run takes any bulk path.
    struct rep_case { const char *name; u32 source,destination,unit,count; };
    constexpr u32 low=0xfe000;
    const rep_case reps[]={
        {"movsb source",0xffff0,0xfffec,1,0x40},
        {"movsb dest",0xffff0,0xffff4,1,0x40},
        {"movsd source",0xffff0,0xfffec,4,0x10},
        {"movsd dest",0xffff0,0xffff4,4,0x10},
        {"movsb at once",absent,0xff000,1,0x10},
        {"movsb long source",0xff800,0xff7f0,1,0x1000},
        {"movsb long dest",0xff7f0,0xff800,1,0x1000},
        {"movsd long source",0xff800,0xff7f0,4,0x400},
        {"movsd long dest",0xff7f0,0xff800,4,0x400},
    };
    for(const auto &r:reps) {
        const u8 code[]={0xf3,u8(r.unit==1?0xa4:0xa5),0xeb,0xfe}; // rep movs; jmp $
        std::memcpy(ram+at,code,sizeof code);
        for(u32 a:{err_at,cr2_at,count_at,eip_at,eax_at})put(a,0);
        for(u32 a=low;a<absent;++a)ram[a]=u8(a*7+3);
        // What the architecture leaves: each iteration loads, then stores, and stops at its fault.
        std::vector<u8> want(ram+low,ram+absent);
        u32 s=r.source,d=r.destination,n=r.count,want_err=0,want_cr2=0;
        const auto hits=[&](u32 a){return a+r.unit>absent&&a<absent+0x1000;};
        while(n) {
            if(hits(s)){want_err=0;want_cr2=s>absent?s:absent;break;}
            if(hits(d)){want_err=2;want_cr2=d>absent?d:absent;break;}
            for(u32 b=0;b<r.unit;++b)want[d+b-low]=want[s+b-low];
            s+=r.unit;d+=r.unit;--n;
        }
        cpu.regs=X86::REGS{};
        cpu.regs.CR0=0x80000001;cpu.regs.CR3=0x1000;cpu.regs.CR4=0x600;
        cpu.regs.GDTR.base=0x4000;cpu.regs.GDTR.limit=0x2f;cpu.regs.IDTR.base=0x5000;cpu.regs.IDTR.limit=0x1ff;
        cpu.regs.EIP=at;cpu.regs.CS=8;cpu.regs.SS=cpu.regs.DS=cpu.regs.ES=0x10;cpu.regs.ESP=stack;
        cpu.regs.ESI=r.source;cpu.regs.EDI=r.destination;cpu.regs.ECX=r.count;
        for(auto &seg:cpu.segd){seg.base=0;seg.limit=0xffffffff;seg.db=seg.wr=seg.valid=seg.flat=seg.flat_write=true;seg.pl=0;}
        cpu.native_mask_refresh();X86::host_mmu::flush();
        b->run_cycles(1'000'000);
        const u32 err=get(err_at),cr2=get(cr2_at),count=get(count_at),eip=get(eip_at);
        const bool good=count==1&&err==want_err&&cr2==want_cr2&&eip==at&&cpu.regs.ESI==s&&cpu.regs.EDI==d&&
                        cpu.regs.ECX==n&&!std::memcmp(want.data(),ram+low,want.size())&&!b->stopped.valid;
        ++cases;
        failed+=!good;
        std::printf("%-6s rep %-18s err=%x cr2=%08x eip=+%x esi=%08x/%08x edi=%08x/%08x ecx=%x/%x bytes=%s count=%u %s\n",
                    mode.c_str(),r.name,err,cr2,eip?eip-at:0,cpu.regs.ESI,s,cpu.regs.EDI,d,cpu.regs.ECX,n,
                    !std::memcmp(want.data(),ram+low,want.size())?"same":"DIFFER",count,good?"PASS":"FAIL");
        if(b->stopped.valid) {
            std::printf("the machine stopped: address %08x value %08x width %u eip %08x\n",b->stopped.address,
                        b->stopped.value,b->stopped.width,b->stopped.eip);
            b->stopped={};
        }
        at+=0x40;
    }
    const auto debug=cpu.native_debug();
    // A tier that never ran passes as the CI: an invalid template library leaves no copied bodies.
    if((mode!="ci"&&!debug.entries_native)||((mode=="copied"||mode=="tiered")&&!debug.baseline_compiles)) {
        std::printf("%s: the tier did not run\n",mode.c_str());
        ++failed;
    }
    std::printf("%s: %u cases, %u failed, native entries %llu, copied compiles %llu\n",mode.c_str(),cases,failed,
                (unsigned long long)debug.entries_native,(unsigned long long)debug.baseline_compiles);
    std::fflush(stdout);
    return failed?1:0;
#if defined(__x86_64__)
    };
    const int status=el1::enter(+[](void *p){ return (*static_cast<const std::function<int()> *>(p))(); },
                                const_cast<std::function<int()> *>(&body));
    (void)el1::shutdown();el1::remove_pc_memory();
    return status;
#endif
}
