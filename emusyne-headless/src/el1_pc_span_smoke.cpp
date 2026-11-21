// End-to-end raw x86 memory tests through the production PC scheduler and EL1
// mapping backend. Run one case per process so backing/VM lifetimes stay exact.
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <vector>
#include <thread>

namespace {
constexpr u32 pd=0x1000, pt=0x2000, top_pt=0x3000, gdt=0x4000, idt=0x5000;
constexpr u32 handler=0x11000, data=0x12000, suffix=0x15000, stack=0x18000;
struct state { PC::core *pc; u32 address, warm_address; bool write; bool premap; bool base_displacement; u64 native_before{}, test_fault_before{}, test_fault_after{}; };
void put32(PC::core &pc,u32 a,u32 v) { std::memcpy(pc.ram_at(a),&v,4); }
u32 get32(PC::core &pc,u32 a) { u32 v; std::memcpy(&v,pc.ram_at(a),4); return v; }

void run_phase(PC::core &pc) {
    // Cached execution stops at real scheduler events, not run_for_cycles' soft
    // budget. Give each warm/test phase its own actual deadline; otherwise the
    // first phase can run to a device event and its overshoot skips the second.
    pc.scheduler.only_add_abs_w_tag(pc.clock.master_cycles + 20'000, 0, nullptr,
        [](void *, u64, u64, u32) {}, nullptr, 9);
    pc.scheduler.run_til_tag<false, scheduler_execution::bus_cpu_split>(9);
}

int payload(void *arg) {
    auto &s=*static_cast<state *>(arg); auto &pc=*s.pc;
    // Establish the real guest translation metadata before installing the
    // prefix alias. Code protection may later revoke that alias and consult
    // its retained permissions. The suffix still faults independently.
    if (s.premap) {
        u32 physical{};
        if (!pc.cpu.visit([&](auto &cpu) {
                return cpu.template host_mmu_translate<false>(s.address,s.write,physical);
            }) || physical != data+(s.address&4095)) return 2;
        if (!X86::host_mmu::map_page(s.address, data, false) ||
            (s.write && !X86::host_mmu::map_page(s.address, data, true))) return 2;
    }
    // A complete short loop can execute inside one CI graph before its native
    // owner is adopted. Warm the identical instruction bytes with an in-page
    // operand, then re-enter with the real span; fault-owner checks below must
    // still prove that a native memory instruction caused the tested fault.
    const auto initial=pc.cpu.regs();
    pc.cpu.regs().EBP=s.warm_address-(s.base_displacement?4u:0u);
    run_phase(pc);
    if(pc.cpu.regs().EDX!=1)return 3;
    s.native_before = pc.cpu.visit([](auto &cpu) { return cpu.native_debug().entries_native; });
    pc.cpu.regs()=initial;
    pc.cpu.visit([](auto &cpu){cpu.native_mask_refresh();});
    s.test_fault_before=el1::get_resident_memory_stats().faults;
    run_phase(pc);
    s.test_fault_after=el1::get_resident_memory_stats().faults;
    return 0;
}
}

int run_case(int argc,char **argv) {
    if (argc!=3 && argc!=4 && argc!=5) return 2;
    const std::string_view mode=argc==5?std::string_view(argv[4]):std::string_view{};
    const bool kernel=mode=="kernel";
    const bool ed_ds=mode=="ed-ds", ed_ss=mode=="ed-ss", ed_override=mode=="ed-override";
    const bool ed_mode=ed_ds || ed_ss || ed_override;
    const bool base_alias_read=ed_ds && std::string_view(argv[1])=="read";
    const bool base_alias_write=ed_ss && std::string_view(argv[1])=="write";
    if (argc==5 && !kernel && !ed_mode) return 2;
    const bool ci=argc>=4 && std::string_view(argv[3])=="ci";
    if (argc>=4 && !ci && std::string_view(argv[3])!="native") return 2;
    const std::string_view operation=argv[1], fault=argv[2];
    const bool a16=fault.starts_with("a16-");
    const u32 code=a16?0x20000:0x10000, warm_address=a16?0x6000:0x14000;
    const u8 operand_rm=ed_ss?5:a16?7:3;
    const bool mmxload=operation=="mmxload", mmxstore=operation=="mmxstore";
    const bool lods=operation=="lods", stos=operation=="stos", movs=operation=="movs";
    const bool pusha=operation=="pusha";
    const bool fload64=operation=="fload64", fload80=operation=="fload80";
    const bool fstore64=operation=="fstore64", fstore80=operation=="fstore80";
    const bool fload=fload64 || fload80, fstore=operation=="fstore" || fstore64 || fstore80;
    const bool read=operation=="read" || mmxload || lods || fload, rmw=operation=="rmw";
    const u32 width=pusha ? 32 : fstore80 || fload80 ? 10 : fstore64 || fload64 || mmxload || mmxstore ? 8 : 4;
    if (!read && !rmw && !fstore && !mmxstore && !stos && !movs && !pusha && operation!="write") return 2;
    const bool code_prefix=fault=="code-prefix" || fault=="code-both";
    const bool code_suffix=fault=="code-suffix" || fault=="code-both";
    if (pusha && !code_prefix && !code_suffix) return 2;
    const bool wrap=fault=="wrap" || fault=="wrap-unmapped" ||
                    fault=="wrap-absent" || fault=="wrap-readonly";
    const bool top=fault=="top-inpage" || fault=="top-inpage-absent" ||
                   fault=="top-inpage-readonly";
    const bool ed_limit=fault=="ed-limit";
    if (ed_mode && operation!="read" && operation!="write") return 2;
    if (ed_limit && !ed_mode) return 2;
    if (fault!="repair" && fault!="absent" && fault!="readonly" && !ed_limit && !wrap && !top &&
        !code_prefix && !code_suffix &&
        fault!="a16-repair" && fault!="a16-absent" && fault!="a16-readonly") return 2;
    const bool absent=fault=="absent" || fault.ends_with("-absent");
    const bool readonly=fault=="readonly" || fault.ends_with("-readonly");
    const bool end_page=wrap || top, premap=(!end_page && !ed_mode) || fault=="wrap";
    const bool expect_fault=ed_limit || wrap || absent || (readonly && !read);
    const u32 address=wrap ? 0u-width/2 : top ? 0u-width : a16 ? 0x10000-width/2 :
                      ed_mode ? data+0x100 : data+4096-width/2;
    const u32 first_bytes=std::min(width,4096u-(address&4095));
    system_config config{};
    config.pc_execution.native = !ci;
    config.pc_execution.asynchronous = false;
    config.pc_execution.hot_threshold = 0;

    config.pc_cpu=static_cast<i32>(PC::cpu_kind::pentium2);
    config.pc_bios=1; config.pc_ram_mb=16; config.pc_cpu_mhz=200;
    // Keep the PC and all registered backing alive through VM shutdown.
    auto *machine=new PC::core(config); auto &pc=*machine;
    pc.reset(); pc.scheduler.run.func[1]=pc.scheduler.run.func[0];
    if (!pc.host_mmu_enabled || !el1::install_pc_memory()) return 4;
    put32(pc,pd,pt|7); put32(pc,pd+1023*4,top_pt|7);
    for (u32 a : {gdt,idt,code,handler,stack,warm_address}) put32(pc,pt+((a>>12)&1023)*4,a|0x67);
    const u32 table=end_page?top_pt:pt;
    const u32 first_pte=end_page && !premap ? (absent?0u:data|(readonly?5u:7u)) : data|0x67;
    put32(pc,table+((address>>12)&1023)*4,first_pte);
    if (!end_page) put32(pc,pt+(((address>>12)+1)&1023)*4,
                    absent ? 0 : suffix|(readonly?0x25u:0x67u));
    // Same-privilege gates retain the existing stack in both test modes.
    const u64 desc=kernel?0x00cf9a000000ffffull:0x00cffa000000ffffull;
    const u16 cs=kernel?8:0x1b;
    std::memcpy(pc.ram_at(gdt+(cs&~7)),&desc,8);
    for (u32 vector : {13u,14u}) {
        const u64 gate=(handler&0xffffu)|(u64{cs}<<16)|(u64{kernel?0x8fu:0xefu}<<40)|
                       (u64{handler>>16}<<48);
        std::memcpy(pc.ram_at(idt+vector*8),&gate,8);
    }
    // Handler marks fault delivery, leaving the hardware-created frame intact.
    const u8 handler_code[]={0xba,2,0,0,0,0xeb,0xfe};
    std::memcpy(pc.ram_at(handler),handler_code,sizeof handler_code);
    std::memset(pc.ram_at(data),0x3c,4096); std::memset(pc.ram_at(suffix),0x3c,4096);
    // INC EAX; RET in each half lets the SMC cases decode exactly the bytes
    // later overwritten by the spanning store, on one or both physical pages.
    const u64 old=(code_prefix || code_suffix) ? 0xc340c340c340c340ull :
        fload80 ? 0x8000000000000000ull : fload64 ? 0x3ff0000000000000ull :
        width >= 8 ? 0x1122334455667788ull : 0x11223344ull;
    const u64 value=fstore80 ? 0x8000000000000000ull :
        fstore ? (fstore64 ? 0x3ff0000000000000ull : 0x3f800000ull) :
        mmxstore ? 0xa5a55a5a5a5aa5a5ull : 0xa5a55a5aull;
    std::array<u8,32> old_bytes{}, value_bytes{}, observed_bytes{};
    std::memcpy(old_bytes.data(),&old,std::min(width,8u));
    std::memcpy(value_bytes.data(),&value,std::min(width,8u));
    if(pusha) {
        for(u32 i=0;i<width;i+=8) std::memcpy(old_bytes.data()+i,&old,8);
        const u32 expected_pushes[]={0,0,address,address+32,address,8,static_cast<u32>(value),0x76543210};
        std::memcpy(value_bytes.data(),expected_pushes,sizeof expected_pushes);
    }
    if(width==10) {
        const u16 old_hi=fload80 ? 0x3fff : 0x1122, value_hi=0x3fff;
        std::memcpy(old_bytes.data()+8,&old_hi,2);std::memcpy(value_bytes.data()+8,&value_hi,2);
    }
    std::memcpy(pc.ram_at(data+(address&4095)),old_bytes.data(),first_bytes);
    std::memcpy(pc.ram_at(suffix),old_bytes.data()+first_bytes,width-first_bytes);
    std::vector<u8> program;
    auto imm=[&](u8 op,u32 v) { program.push_back(op); for(u32 i=0;i<4;++i)program.push_back(v>>(i*8)); };
    if(code_prefix) imm(0xe8,data+4096-width/2-(code+program.size()+5));
    if(code_suffix) imm(0xe8,data+4096-(code+program.size()+5));
    const u64 warm=fload80 ? 0x8000000000000000ull : fload64 ? 0x3ff0000000000000ull :
                   movs ? value : 0x76543210ull;
    std::memcpy(pc.ram_at(warm_address),&warm,8);
    if(fload80) { const u16 hi=0x3fff;std::memcpy(pc.ram_at(warm_address+8),&hi,2); }
    imm(0xbb,warm_address); imm(0xb9,static_cast<u32>(value)); imm(0xb8,0x76543210); imm(0xba,0);
    const size_t loop=program.size();
    program.insert(program.end(),{0x42,0x83,0xfa,8,0x75,4}); // inc edx; cmp edx,8; jne operand
    program.insert(program.end(),{0x89,0xeb}); // MOV EBX,EBP: crossing operand after warmup
    program.insert(program.end(),{0xeb,0}); // enter the SAME warmed operand owner
    if (fstore) program.insert(program.end(),{0xd9,0xe8}); // FLD1 each iteration
    if(lods) program.insert(program.end(),{0x89,0xde}); // ESI = EBX
    if(stos || movs) program.insert(program.end(),{0x89,0xdf}); // EDI = EBX
    if(stos) imm(0xb8,static_cast<u32>(value));
    if(movs) imm(0xbe,warm_address);
    if(ed_mode) program.insert(program.end(),{0x89,0xeb}); // MOV EBX,EBP before every operand.
    const u32 fault_eip=code+program.size();
    if(a16) program.push_back(0x67);
    if(ed_override) program.push_back(0x26); // ES overrides EBX's default DS.
    if(pusha) {
        program.insert(program.end(),{0x8d,0x63,0x20,0x60}); // LEA ESP,[EBX+32]; PUSHAD
        imm(0xbc,stack+4096); // restore harness stack after the multi-store instruction
    }
    else if(mmxload) program.insert(program.end(),{0x0f,0x6f,operand_rm});
    else if(mmxstore) program.insert(program.end(),{0x0f,0x7f,operand_rm});
    else if(fload) {
        program.insert(program.end(),{static_cast<u8>(fload80 ? 0xdb : 0xdd),static_cast<u8>((fload80 ? 0x28 : 0) | operand_rm)});
        program.insert(program.end(),{0xdd,0xd8}); // discard successful load, keep TOP stable
    }
    else if(lods) program.push_back(0xad);
    else if(stos) program.push_back(0xab);
    else if(movs) program.push_back(0xa5);
    else if(read) {
        program.insert(program.end(),{0x8b,static_cast<u8>(operand_rm | (ed_mode ? 0x40 : 0) |
                                                     (base_alias_read ? 0x18 : 0))});
        if(ed_mode) program.push_back(4); // [EBX/EBP+4] reads the live base GPR.
    }
    else if(rmw) program.insert(program.end(),{0xff,operand_rm});
    else if(fstore) program.insert(program.end(),{static_cast<u8>(fstore80 ? 0xdb : fstore64 ? 0xdd : 0xd9),static_cast<u8>((fstore80 ? 0x38 : 0x18) | operand_rm)});
    else {
        program.insert(program.end(),{0x89,static_cast<u8>(8 | operand_rm | (ed_mode ? 0x40 : 0) |
                                                    (base_alias_write ? 0x20 : 0))});
        if(ed_mode) program.push_back(4);
    }
    program.insert(program.end(),{0x83,0xfa,8,0x75,0});
    program.back()=static_cast<u8>(static_cast<int>(loop)-static_cast<int>(program.size()));
    imm(0xba,1); program.insert(program.end(),{0xeb,0xfe});
    std::memcpy(pc.ram_at(code),program.data(),program.size());
    X86::cached_mov_leaf_observer_state selected{};
    pc.cpu.visit([&](auto &cpu) {
        cpu.set_cached_mov_leaf_observer(&selected);
        cpu.regs=X86::REGS{}; cpu.regs.F.unpack(2); cpu.regs.EIP=code;
        cpu.regs.ESP=stack+4096; cpu.regs.EBP=address-(ed_mode?4u:0u); cpu.regs.CS=cs;
        cpu.regs.SS=cpu.regs.DS=cpu.regs.ES=cpu.regs.FS=cpu.regs.GS=kernel?0x10:0x23;
        cpu.regs.CR3=pd; cpu.regs.CR0=kernel?0x80010001:0x80000001;
        cpu.regs.GDTR.base=gdt; cpu.regs.GDTR.limit=0x3f;
        cpu.regs.IDTR.base=idt; cpu.regs.IDTR.limit=0x7ff;
        for(u32 seg=0;seg<6;++seg) {
            cpu.segd[seg].base=0; cpu.segd[seg].limit=0xffffffff;
            cpu.segd[seg].db=true; cpu.segd[seg].wr=true; cpu.segd[seg].pl=kernel?0:3;
            cpu.segd[seg].valid=true; cpu.segd[seg].flat=true; cpu.segd[seg].flat_write=true;
        }
        if(ed_mode) {
            auto &seg=cpu.segd[ed_ss?X86::SEG_SS:ed_override?X86::SEG_ES:X86::SEG_DS];
            seg.ed=true; seg.flat=seg.flat_write=false;
            seg.limit=ed_limit?address:address-1;
        }
        if(mmxload || mmxstore) cpu.fpu.mmx_set(0,value);
        cpu.native_mask_refresh();
    });
    X86::host_mmu::flush();
    state s{&pc,address,warm_address,!read,premap,ed_mode}; const int result=el1::enter(payload,&s);
    std::memcpy(observed_bytes.data(),pc.ram_at(data+(address&4095)),first_bytes);
    std::memcpy(observed_bytes.data()+first_bytes,pc.ram_at(suffix),width-first_bytes);
    auto expected_bytes=expect_fault || read ? old_bytes : value_bytes;
    if(base_alias_write && !expect_fault) {
        const u32 source=address-4;
        std::memcpy(expected_bytes.data(),&source,4);
    }
    if(rmw && !expect_fault) {const u32 incremented=static_cast<u32>(old)+1;std::memcpy(expected_bytes.data(),&incremented,4);}
    u64 observed{}, expected{};
    std::memcpy(&observed,observed_bytes.data(),std::min(width,8u));
    std::memcpy(&expected,expected_bytes.data(),std::min(width,8u));
    bool ok=result==0 && observed_bytes==expected_bytes && pc.cpu.regs().EDX==(expect_fault?2u:1u);
    if(fstore) ok &= pc.cpu.visit([&](auto &cpu) {
        return cpu.fpu.top == (expect_fault ? 7 : 0);
    });
    if(base_alias_read) {
        ok &= pc.cpu.regs().EAX==0x76543210u &&
              pc.cpu.regs().EBX==(expect_fault?address-4:static_cast<u32>(old));
    } else if(operation=="read" || lods)
        ok &= pc.cpu.regs().EAX==(expect_fault?0x76543210u:static_cast<u32>(old));
    if(fload) ok &= pc.cpu.visit([](auto &cpu) {return cpu.fpu.top==0;});
    if(mmxload) ok &= pc.cpu.visit([&](auto &cpu) {return cpu.fpu.mmx_peek(0)==(expect_fault?warm:old);});
    u32 error{}, saved_eip{};
    if(pc.cpu.regs().EDX==2) {
        error=get32(pc,pc.cpu.regs().ESP); saved_eip=get32(pc,pc.cpu.regs().ESP+4);
    }
    if(expect_fault) {
        ok &= saved_eip==fault_eip && error==(ed_limit?0u:wrap?0u:(read?0u:2u)+(kernel?0u:4u)+(readonly?1u:0u));
        if(!wrap && !ed_limit) ok &= pc.cpu.regs().CR2==(end_page?address:(address & ~4095u)+4096);
    }
    if(wrap && !premap) {
        // Segment failure precedes paging: neither the PDE nor the PTE may
        // gain A/D bits merely because the first host page also faulted.
        ok &= get32(pc,pd+1023*4)==(top_pt|7u);
        ok &= get32(pc,table+((address>>12)&1023)*4)==first_pte;
    }
    const auto stats=el1::get_resident_memory_stats();
    if(ed_mode && ci) {
        ok &= selected.base_only[read][1] != 0;
        if(!ed_limit) ok &= s.test_fault_after>s.test_fault_before;
    }
    if(ci && !ed_mode && fault=="repair" && (operation=="read" || operation=="write"))
        ok &= selected.base_only[read][0] != 0;
    if(!ok) std::printf("fault-debug cr2=%08x esp=%08x pde=%08x pte=%08x suffix-pte=%08x\n",
        pc.cpu.regs().CR2,pc.cpu.regs().ESP,get32(pc,pd+(end_page?1023u:0u)*4),
        get32(pc,table+((address>>12)&1023)*4),get32(pc,pt+(((address>>12)+1)&1023)*4));
    pc.cpu.visit([&](auto &cpu) {
        const auto counts=cpu.native_debug();
        ok &= ci ? counts.compiles==0 && counts.entries_native==0
                 : counts.compiles>0 && counts.entries_native>s.native_before;
        // Require native execution in the tested phase, not an arbitrary
        // compilation count: a single CFG owner can cover this whole program.
        // The native 80-bit format uses a checked semantic helper. All other
        // tested formats must reach the raw aperture and recover its owner.
        if(wrap && (ci || width!=10)) ok &= ci ? cpu.native_checked_memory_owner_active>0
                         : cpu.native_checked_memory_owner_exact>0;
        // The store overwrites another owner's decoded INC/RET bytes. A store over an inactive
        // owner commits without a hand-off to the CI and releases that code page (the owner
        // re-decodes if called again). The native 80-bit format stores through its checked
        // helper, which leaves page protection to the CI path.
        if(!read && (code_prefix || code_suffix)) {
            ok &= cpu.native_checked_write_bails==0;
            if(ci || width!=10) {
                if(code_prefix) ok &= !cpu.host_mmu_physical_is_code(data);
                if(code_suffix) ok &= !cpu.host_mmu_physical_is_code(suffix);
            }
        }
        std::printf("tier=%s cpl=%u compiles=%llu adopted=%llu entries=%llu\n",ci?"ci":"native",kernel?0u:3u,
                    static_cast<unsigned long long>(counts.compiles),
                    static_cast<unsigned long long>(counts.adopted),
                    static_cast<unsigned long long>(counts.entries_native));
        std::printf("span operation=%s second=%s result=%d observed=%016llx expected=%016llx "
                    "edx=%u error=%u saved-eip=%08x faults=%llu exact-native-bails=%llu code-bails=%llu %s\n",
                    argv[1],argv[2],result,static_cast<unsigned long long>(observed),
                    static_cast<unsigned long long>(expected),cpu.regs.EDX,error,saved_eip,
                    static_cast<unsigned long long>(stats.faults),
                    static_cast<unsigned long long>(cpu.native_checked_memory_owner_exact),
                    static_cast<unsigned long long>(cpu.native_checked_write_bails),ok?"PASS":"FAIL");
    });
    if (!el1::shutdown()) ok=false;
    el1::remove_pc_memory();
    // Release JIT artifacts only after the VM and resident callbacks are gone.
    // This also exports an explicitly requested native profile map for code QA.
    delete machine;
    return ok?0:1;
}

int main(int argc,char **argv) {
    if (!el1::prepare_pc_memory()) return 3;
    int result=1;
    // Match GUI ownership: runtime preparation precedes creation of the sole
    // emulation worker, including its Darwin TLS and stack allocations.
    std::thread worker([&] { result=run_case(argc,argv); });
    worker.join();
    return result;
}
