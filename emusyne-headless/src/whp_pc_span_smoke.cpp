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
#include <chrono>

namespace X86 {
template<variants V> struct x86_region_test_access {
    static u32 code_version(core<V> &cpu,u32 physical) {
        return cpu.code_page_version?cpu.code_page_version[physical>>12]:0;
    }
};
}

namespace {
constexpr u32 pd=0x1000, pt=0x2000, top_pt=0x3000, gdt=0x4000, idt=0x5000;
constexpr u32 tss=0x7000, kernel_stack=0x1a000;
constexpr u32 handler=0x11000, data=0x12000, suffix=0x15000, stack=0x18000;
struct state { PC::core *pc; u32 address; bool write; bool premap; bool async_probe; bool premap_supervisor; };
void put32(PC::core &pc,u32 a,u32 v) { std::memcpy(pc.ram_at(a),&v,4); }
u32 get32(PC::core &pc,u32 a) { u32 v; std::memcpy(&v,pc.ram_at(a),4); return v; }

// Run to `cycles` from now. The WHP CPU's clock follows host time, so a run can overshoot its
// budget; run_for_cycles carries that as debt and skips the later short runs. A tagged
// deadline event runs to an absolute time instead.
void run_cycles(PC::core &pc,u64 cycles) {
    pc.scheduler.only_add_abs_w_tag(pc.clock.master_cycles+cycles,0,nullptr,
        [](void *,u64,u64,u32) {},nullptr,9);
    pc.scheduler.run_til_tag<false,scheduler_execution::bus_cpu_split>(9);
}

int payload(void *arg) {
    auto &s=*static_cast<state *>(arg); auto &pc=*s.pc;
    // Establish the real guest translation metadata before installing the
    // prefix alias. Code protection may later revoke that alias and consult
    // its retained permissions. The suffix still faults independently.
    if (s.premap) {
        const auto saved_regs=pc.cpu.regs();
        const auto saved_cpl=pc.cpu.visit([](auto &cpu) {return cpu.segd[X86::SEG_CS].pl;});
        if(s.premap_supervisor)pc.cpu.visit([](auto &cpu) {
            cpu.regs.CS &= ~3u;cpu.segd[X86::SEG_CS].pl=0;
            cpu.regs.CR0 &= ~0x10000u;cpu.native_mask_refresh();
        });
        u32 physical{};
        if (!pc.cpu.visit([&](auto &cpu) {
                return cpu.template host_mmu_translate<false>(s.address,s.write,physical);
            }) || physical != data+(s.address&4095)) return 2;
        if (!X86::host_mmu::map_page(s.address, data, false) ||
            (s.write && !X86::host_mmu::map_page(s.address, data, true))) return 2;
        if(s.premap_supervisor)pc.cpu.visit([&](auto &cpu) {
            cpu.regs=saved_regs;cpu.segd[X86::SEG_CS].pl=saved_cpl;cpu.native_mask_refresh();
        });
    }
    const auto initial = pc.cpu.regs();
    run_cycles(pc,20'000);
    if (s.async_probe) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (pc.cpu.visit([](auto &cpu) { return cpu.native_debug().entries_native; }) == 0 &&
               std::chrono::steady_clock::now() < deadline)
            run_cycles(pc,20'000);
        const bool adopted = pc.cpu.visit([](auto &cpu) {
            const auto counts = cpu.native_debug();
            // One owner can hold the whole routine; a second may still be compiling.
            return cpu.native_compile_debug().async && counts.submitted > 0 &&
                counts.completed > 0 && counts.adopted > 0 && counts.entries_native > 0;
        });
        if (!adopted) return 5;
        // Re-enter the real warmed routine after asynchronous publication and
        // revoke its aliases so the native body must demand-map them again.
        pc.cpu.regs() = initial;
        pc.cpu.visit([](auto &cpu) { cpu.native_mask_refresh(); });
        X86::host_mmu::flush();
        run_cycles(pc,20'000);
    }
    return 0;
}
}

int run_case(int argc,char **argv) {
    if (argc!=3 && argc!=4 && argc!=5) return 2;
    // A trailing "kernel" runs the same fixture at CPL0 with CR0.WP set.
    const bool kernel=argc==5 && std::string_view(argv[4])=="kernel";
    if (argc==5 && !kernel) return 2;
    const bool ci=argc>=4 && std::string_view(argv[3])=="ci";
    const bool async_probe=argc>=4 && std::string_view(argv[3])=="async-probe";
    if (argc>=4 && !ci && !async_probe && std::string_view(argv[3])!="native") return 2;
    if (async_probe && (std::string_view(argv[1])!="read" || std::string_view(argv[2])!="repair")) return 2;
    const std::string_view requested_operation=argv[1], fault=argv[2];
    const auto option=[](const char *name) {const char *v=std::getenv(name);return v && std::strcmp(v,"1")==0;};
    // Para compiles on the emulation thread: it has no asynchronous adoption to probe.
    if (async_probe && option("PC_CI_PARA")) return 2;
    const bool supervisor=kernel || option("PC_SPAN_SUPERVISOR");
    const bool write_protect=kernel || option("PC_SPAN_WP");
    const bool supervisor_page=option("PC_SPAN_SUPERVISOR_PAGE");
    const bool premap_supervisor=option("PC_SPAN_PREMAP_SUPERVISOR");
    const bool host_x87=requested_operation.ends_with("-x87");
    const auto operation=host_x87?requested_operation.substr(0,requested_operation.size()-4):requested_operation;
    const bool counted_loop=operation=="read-counted-loop";
    const bool scalar_read=operation=="scalar-read";
    const bool device_read=operation=="device-read" || scalar_read;
    const bool imul=operation=="imul";
    const bool mul_one=operation=="mul" || operation=="imul-one";
    const bool divide=operation.starts_with("div") || operation.starts_with("idiv");
    const bool divide_signed=operation.starts_with("idiv");
    const bool divide_high_operand=divide && operation.ends_with("-high");
    const bool divide_reg=divide && (operation.ends_with("-reg") || divide_high_operand);
    const unsigned divide_width=operation.find("16")!=std::string_view::npos?16:operation.find("8")!=std::string_view::npos?8:32;
    const bool divide_zero=divide && fault=="divide-zero";
    const bool divide_overflow=divide && fault=="divide-overflow";
    const bool divide_fault=divide_zero || divide_overflow;
    const bool selfloop_read=operation=="read-loop" || counted_loop;
    const bool x87_carrier=host_x87 && (operation=="read" || selfloop_read || device_read);
    if(selfloop_read && fault!="repair")return 2;
    const bool a16=fault.starts_with("a16-");
    const u32 code=a16?0x20000:0x10000, warm_address=a16?0x6000:0x14000;
    const u8 operand_rm=a16?7:3;
    const bool push=operation=="push", writeimm=operation=="writeimm";
    const bool repzero=operation=="repzero";
    const bool maskmovq=operation=="maskmovq";
    const char *mask_option=std::getenv("PC_SPAN_MASKMOVQ_MASK");
    const u32 mask_bits=mask_option?std::strtoul(mask_option,nullptr,0)&255u:0xaau;
    u64 mask_value=0;
    for(unsigned byte=0;byte<8;++byte)if(mask_bits&(1u<<byte))mask_value|=u64{0x80}<<(byte*8);
    const bool mmxntstore=operation=="mmxntstore";
    const bool alignment_check=mmxntstore && fault=="alignment-check";
    const bool mmxload=operation=="mmxload", mmxstore=operation=="mmxstore" || mmxntstore;
    const bool mmxunpack=operation=="mmxunpackb" || operation=="mmxunpackw" || operation=="mmxunpackd";
    const unsigned unpack_bits=operation=="mmxunpackb"?8:operation=="mmxunpackw"?16:32;
    const bool xmm_and=operation=="xmmand";
    const bool aligned_sse=operation=="xmmalignedload" || operation=="xmmalignedstore" || operation=="xmmntstore" || xmm_and;
    const bool alignment_fault=aligned_sse && fault.starts_with("misaligned-");
    const bool xmmload=operation=="xmmload" || operation=="xmmalignedload" || xmm_and,
               xmmstore=operation=="xmmstore" || operation=="xmmalignedstore" || operation=="xmmntstore";
    const bool xmm=xmmload || xmmstore;
    const bool cmps=operation=="cmps" || operation=="rep-cmps" || operation=="rep-cmps-read";
    const bool scas=operation=="scas" || operation=="rep-scas";
    const bool comparison=cmps || scas;
    const bool rep_compare=comparison && operation.starts_with("rep-");
    const bool repne_compare=rep_compare && option("PC_SPAN_COMPARE_REPNE");
    const bool rep_lods=operation=="rep-lods";
    const bool rep_string=operation=="rep-stos" || operation=="rep-movs" || operation=="rep-read" || rep_lods || rep_compare;
    const bool rep_read=operation=="rep-read" || operation=="rep-cmps-read";
    const bool rep_underflow=rep_string && fault=="underflow";
    const bool lods=operation=="lods" || rep_lods, stos=operation=="stos" || operation=="rep-stos",
               movs=operation=="movs" || operation=="rep-movs" || (rep_read && !cmps);
    const bool farith64=operation=="fadd64";
    const bool fldcw=operation=="fldcw", fnstcw=operation=="fnstcw", fnstsw=operation=="fnstsw";
    const bool fcontrol=fldcw || fnstcw || fnstsw;
    const bool fload64=operation=="fload64" || farith64, fload80=operation=="fload80";
    const bool fstore64=operation=="fstore64", fstore80=operation=="fstore80";
    const bool fload=fload64 || fload80, fstore=operation=="fstore" || fstore64 || fstore80;
    const bool lock_rmw=operation=="lock-rmw";
    const bool read=comparison || operation=="read" || device_read || rep_read || imul || mul_one || divide || selfloop_read || x87_carrier || repzero || mmxload || mmxunpack || xmmload || lods || fload || fldcw, rmw=operation=="rmw" || lock_rmw;
    const u32 width=fcontrol?2:divide?divide_width/8:xmm ? 16 : fstore80 || fload80 ? 10 : fstore64 || fload64 || mmxload || mmxstore || maskmovq ? 8 : 4;
    if (!read && !rmw && !fstore && !fcontrol && !mmxstore && !maskmovq && !xmmstore && !stos && !movs && !push && !writeimm && operation!="write") return 2;
    const bool code_prefix=fault=="code-prefix" || fault=="code-both";
    const bool code_suffix=fault=="code-suffix" || fault=="code-both";
    const bool wrap=fault=="wrap" || fault=="wrap-unmapped" ||
                    fault=="wrap-absent" || fault=="wrap-readonly";
    const bool top=fault=="top-inpage" || fault=="top-inpage-absent" ||
                   fault=="top-inpage-readonly";
    if (fault!="repair" && fault!="absent" && fault!="readonly" && !wrap && !top && !rep_underflow &&
        !code_prefix && !code_suffix && !divide_fault && !alignment_fault && !alignment_check &&
        fault!="a16-repair" && fault!="a16-absent" && fault!="a16-readonly") return 2;
    // An aligned SSE operand ends at its page's end (see address): it never reaches the suffix.
    if (aligned_sse && !alignment_fault && code_suffix) return 2;
    const bool absent=fault=="absent" || fault.ends_with("-absent");
    const bool readonly=fault=="readonly" || fault.ends_with("-readonly");
    const bool privilege_fault=supervisor_page && !supervisor;
    const bool end_page=wrap || top;
    const bool premap=!aligned_sse && !alignment_check && (!end_page || fault=="wrap" || (top && premap_supervisor && !absent)) &&
                      (!privilege_fault || premap_supervisor);
    const bool expect_fault=(alignment_check && !supervisor) || alignment_fault || divide_fault || wrap || absent || privilege_fault ||
                            (readonly && !read && (!supervisor || write_protect));
    const u32 address=aligned_sse && !alignment_fault ? data+4096-width :
        rep_underflow?0:wrap ? 0u-width/2 : top ? 0u-width : a16 ? 0x10000-width/2 : data+4096-width/2;
    const u32 first_bytes=std::min(width,4096u-(address&4095));
    system_config config{};
    config.pc_cpu=static_cast<i32>(xmm || divide || mmxntstore || maskmovq || device_read || comparison?PC::cpu_kind::pentium3:PC::cpu_kind::pentium2);
    config.pc_bios=1; config.pc_ram_mb=16; config.pc_cpu_mhz=200;
    // Compile at the first entry, on this thread (asynchronously only for the async probe): the
    // native checks need fixed adoption points.
    config.pc_execution.native=!ci; config.pc_execution.asynchronous=async_probe;
    config.pc_execution.hot_threshold=0;
    // Keep the PC and all registered backing alive through VM shutdown.
    auto *machine=new PC::core(config); auto &pc=*machine;
    pc.reset(); pc.scheduler.run.func[1]=pc.scheduler.run.func[0];
    if (!pc.host_mmu_enabled || !el1::install_pc_memory()) return 4;
    put32(pc,pd,pt|7); put32(pc,pd+1023*4,top_pt|7);
    for (u32 a : {gdt,idt,code,handler,stack,warm_address,tss,kernel_stack}) put32(pc,pt+((a>>12)&1023)*4,a|0x67);
    const u32 table=end_page?top_pt:pt;
    const u32 first_pte=aligned_sse && !alignment_fault ? (absent?0u:data|(readonly?5u:7u)) :
        alignment_fault ? data|7u : end_page && (!premap || top) ? (absent?0u:data|(readonly?5u:7u)) : data|0x67;
    put32(pc,table+((address>>12)&1023)*4,first_pte);
    if (!end_page) put32(pc,pt+(((address>>12)+1)&1023)*4,
                    absent ? 0 : suffix|(readonly?0x25u:0x67u));
    if(rep_underflow)put32(pc,top_pt+1023*4,suffix|0x67);
    if(supervisor_page) {
        const u32 pte=table+((address>>12)&1023)*4;
        put32(pc,pte,get32(pc,pte)&~4u);
        if(!end_page) {const u32 next=pt+(((address>>12)+1)&1023)*4;put32(pc,next,get32(pc,next)&~4u);}
    }
    // Ring-3 fault gates keep exception delivery on the existing user stack.
    const u64 desc=0x00cffa000000ffffull;
    std::memcpy(pc.ram_at(gdt+3*8),&desc,8);
    if (push || scalar_read || supervisor) {
        // A faulting user stack must deliver through a separate privilege stack.
        const u64 kernel_code=0x00cf9a000000ffffull, kernel_data=0x00cf92000000ffffull;
        const u64 tss_desc=0x0000890000000067ull | (u64{tss}<<16);
        std::memcpy(pc.ram_at(gdt+8),&kernel_code,8);
        std::memcpy(pc.ram_at(gdt+16),&kernel_data,8);
        std::memcpy(pc.ram_at(gdt+40),&tss_desc,8);
        put32(pc,tss+4,kernel_stack+4096); put32(pc,tss+8,0x10);
    }
    for (u32 vector : {0u,12u,13u,14u,17u}) {
        const u32 target=alignment_check && vector!=17?handler+64:handler;
        const u64 gate=(target&0xffffu)|(u64{push || scalar_read || supervisor?0x08u:0x1bu}<<16)|(u64{0xef}<<40)|
                       (u64{target>>16}<<48);
        std::memcpy(pc.ram_at(idt+vector*8),&gate,8);
    }
    // Handler marks fault delivery, leaving the hardware-created frame intact.
    const u8 handler_code[]={0xba,2,0,0,0,0xeb,0xfe};
    std::memcpy(pc.ram_at(handler),handler_code,sizeof handler_code);
    if(alignment_check) {
        const u8 wrong_vector[]{0xba,3,0,0,0,0xeb,0xfe};
        std::memcpy(pc.ram_at(handler+64),wrong_vector,sizeof wrong_vector);
    }
    if(divide) {
        const u8 capture[]{0x89,0xc6,0x89,0xd7,0x0f,0x31,0x89,0xc1,0x89,0xd3,0xba,2,0,0,0,0xeb,0xfe};
        std::memcpy(pc.ram_at(handler),capture,sizeof capture);
    }
    if(fcontrol || mmxntstore || maskmovq || lock_rmw || device_read) {
        const u8 capture[]{0x0f,0x31,0x89,0xc1,0x89,0xd3,0xba,2,0,0,0,0xeb,0xfe};
        std::memcpy(pc.ram_at(handler),capture,sizeof capture);
    }
    if(aligned_sse) {
        const u8 capture[]{0x89,0xc6,0x0f,0x31,0x89,0xc1,0x89,0xd3,0xba,2,0,0,0,0xeb,0xfe};
        std::memcpy(pc.ram_at(handler),capture,sizeof capture);
    }
    if(rep_string) {
        const u8 capture[]{0x89,0xcd,0x0f,0x31,0x89,0xc1,0x89,0xd3,0xba,2,0,0,0,0xeb,0xfe};
        std::memcpy(pc.ram_at(handler),capture,sizeof capture);
    }
    if(rep_lods) {
        const u8 capture[]{0x89,0xc7,0x89,0xcd,0x0f,0x31,0x89,0xc1,0x89,0xd3,0xba,2,0,0,0,0xeb,0xfe};
        std::memcpy(pc.ram_at(handler),capture,sizeof capture);
    }
    std::memset(pc.ram_at(data),0x3c,4096); std::memset(pc.ram_at(suffix),0x3c,4096);
    // INC EAX; RET in each half lets the SMC cases decode exactly the bytes
    // later overwritten by the spanning store, on one or both physical pages.
    const u64 old=divide_zero?0:divide_overflow?(divide_signed?0xffffffffull:1ull):
        (code_prefix || code_suffix) ? 0xc340c340c340c340ull :
        fldcw ? 0x0f7full : fload80 ? 0x8000000000000000ull : fload64 ? 0x3ff0000000000000ull :
        width >= 8 ? 0x1122334455667788ull : 0x11223344ull;
    const u64 value=fnstcw ? 0x037f : fnstsw ? 0 : push || writeimm ? 0xf1 : fstore80 ? 0x8000000000000000ull :
        fstore ? (fstore64 ? 0x3ff0000000000000ull : 0x3f800000ull) :
        mmxstore || maskmovq ? 0xa5a55a5a5a5aa5a5ull : 0xa5a55a5aull;
    std::array<u8,16> old_bytes{}, value_bytes{}, observed_bytes{};
    std::memcpy(old_bytes.data(),&old,std::min(width,8u));
    std::memcpy(value_bytes.data(),&value,std::min(width,8u));
    if(xmm) {
        const u64 old_hi=(code_prefix || code_suffix)?old:0x8877665544332211ull;
        const u64 value_hi=0x5aa596963cc36969ull;
        std::memcpy(old_bytes.data()+8,&old_hi,8);std::memcpy(value_bytes.data()+8,&value_hi,8);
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
    const u64 warm=fldcw ? 0x037f : fload80 ? 0x8000000000000000ull : fload64 ? 0x3ff0000000000000ull :
                   comparison ? 0x3c3c3c3cull : movs ? value : 0x76543210ull;
    if(xmm)std::memset(pc.ram_at(warm_address),0,16);
    std::memcpy(pc.ram_at(warm_address),&warm,8);
    if(rep_string)for(unsigned i=0;i<3;++i) {
        const u32 initial=comparison?0x3c3c3c3c:static_cast<u32>(value);
        const u32 lhs=repne_compare?0x3d3d3d3d:initial;
        std::memcpy(pc.ram_at(warm_address+i*width),&lhs,width);
        if(comparison) {
            std::memcpy(pc.ram_at(warm_address+64+i*width),&initial,width);
            std::memcpy(pc.ram_at(warm_address+0x100-8+i*width),rep_read?&lhs:&initial,width);
            if(repne_compare && rep_read && i<2)
                std::memcpy(pc.ram_at(address-8+i*width),&lhs,width);
        }
    }
    if(fload80) { const u16 hi=0x3fff;std::memcpy(pc.ram_at(warm_address+8),&hi,2); }
    imm(0xbb,warm_address+(rep_string?0x100:0)); imm(0xb9,static_cast<u32>(value)); imm(0xb8,0x76543210); imm(0xba,0);
    const size_t loop=program.size();
    program.insert(program.end(),{0x42,0x83,0xfa,8,0x75,7}); // inc edx; cmp edx,8; jne operand
    imm(0xbb,address); // switch to the crossing operand after native adoption
    program.insert(program.end(),{0xeb,0}); // enter the SAME warmed operand owner
    // Change live x87 in a separate para owner immediately before the integer
    // fault owner. A reflected fault must publish the eighth doubling (256),
    // not a stale canonical value from an earlier scheduler/MIR transition.
    if(x87_carrier)program.insert(program.end(),{0xd8,0xc0,0xeb,0});
    if (fstore || farith64) program.insert(program.end(),{0xd9,0xe8}); // FLD1 each iteration
    if(lods) program.insert(program.end(),{0x89,0xde}); // ESI = EBX
    if(stos || movs || comparison) program.insert(program.end(),{0x89,0xdf}); // EDI = EBX
    if(maskmovq) {
        // Keep a recognizable upper EDI in the 16-bit-address case. The native
        // implicit RDI must be reconstructed without losing those guest bits.
        program.insert(program.end(),{0x8d,0xbb,0,0,u8(a16?0x34:0),u8(a16?0x12:0)});
    }
    if(stos) imm(0xb8,static_cast<u32>(value));
    if(movs || cmps) imm(0xbe,warm_address);
    if(scas)imm(0xb8,repne_compare?0x3d3d3d3d:0x3c3c3c3c);
    if(rep_string) {
        if(rep_lods)program.insert(program.end(),{0x8d,0x73,0xf8});
        else if(rep_read) {program.insert(program.end(),{0x8d,0x73,0xf8});imm(0xbf,warm_address+64);}
        else program.insert(program.end(),{0x8d,0x7b,0xf8}); // two completed elements before the spanning one
        imm(0xb9,3);
    }
    // The following load uses EBX after the zero-count REP arm. Its fault
    // recipe must not initialize otherwise untouched GPRs only inside the loop.
    if(repzero) program.insert(program.end(),{0x31,0xc9,0xf3,0xa4});
    if(push) program.insert(program.end(),{0x8d,0x63,4}); // ESP = target + 4
    if(mul_one) {program.insert(program.end(),{0x89,0xd7});imm(0xb8,1);} // retain loop count in EDI
    if(aligned_sse || maskmovq)program.push_back(0xf9); // carry must survive a hardware alignment fault
    if(scalar_read)program.insert(program.end(),{0x8d,0x63,0xfc}); // ESP+4 = scalar argument
    // Give the incoming REP flags a value different from its successful
    // comparisons. Compare the reflected frame with an independent host oracle.
    if(comparison && option("PC_SPAN_COMPARE_FAULT_FLAGS"))program.push_back(0xf9); // STC
    if(maskmovq) {
        if(const char *top_option=std::getenv("PC_SPAN_MASKMOVQ_TOP"))
            for(unsigned n=0,top=std::strtoul(top_option,nullptr,0)&7;n<((8-top)&7);++n)
                program.insert(program.end(),{0xd9,0xf6}); // FDECSTP: physical MMX payloads unchanged
    }
    u32 fault_eip=code+program.size();
    if(a16) program.push_back(0x67);
    if(rep_string)program.push_back(repne_compare?0xf2:0xf3);
    if(push) { program.push_back(0x68); const u32 immediate=0xf1;
        const auto *bytes=reinterpret_cast<const u8 *>(&immediate); program.insert(program.end(),bytes,bytes+4); }
    else if(writeimm) { program.insert(program.end(),{0xc7,operand_rm}); const u32 immediate=0xf1;
        const auto *bytes=reinterpret_cast<const u8 *>(&immediate); program.insert(program.end(),bytes,bytes+4); }
    else if(maskmovq) program.insert(program.end(),{0x0f,0xf7,0xc1});
    else if(mmxload) program.insert(program.end(),{0x0f,0x6f,operand_rm});
    else if(mmxstore) program.insert(program.end(),{0x0f,u8(mmxntstore?0xe7:0x7f),operand_rm});
    else if(mmxunpack)program.insert(program.end(),{0x0f,u8(unpack_bits==8?0x60:unpack_bits==16?0x61:0x62),operand_rm});
    else if(xmmload) program.insert(program.end(),{0x0f,u8(xmm_and?0x54:aligned_sse?0x28:0x10),operand_rm});
    else if(xmmstore) program.insert(program.end(),{0x0f,u8(operation=="xmmntstore"?0x2b:aligned_sse?0x29:0x11),operand_rm});
    else if(fcontrol) program.insert(program.end(),{u8(fnstsw?0xdd:0xd9),u8((fldcw?0x28:0x38)|operand_rm)});
    else if(fload) {
        program.insert(program.end(),{static_cast<u8>(farith64 ? 0xdc : fload80 ? 0xdb : 0xdd),static_cast<u8>((fload80 ? 0x28 : 0) | operand_rm)});
        program.insert(program.end(),{0xdd,0xd8}); // discard successful load, keep TOP stable
    }
    else if(cmps) program.push_back(0xa7);
    else if(scas) program.push_back(0xaf);
    else if(lods) program.push_back(0xad);
    else if(stos) program.push_back(0xab);
    else if(movs) program.push_back(0xa5);
    else if(imul) program.insert(program.end(),{0x6b,operand_rm,1}); // same value as load, precise IMUL fault
    else if(mul_one) {
        program.insert(program.end(),{0xf7,static_cast<u8>((operation=="mul"?0x20:0x28)|operand_rm)});
        program.insert(program.end(),{0x89,0xd6,0x89,0xfa}); // capture high product; restore loop count
    }
    else if(device_read)program.insert(program.end(),{0x0f,0xff,0x5a});
    else if(read) program.insert(program.end(),{0x8b,operand_rm});
    else if(rmw) {
        if(lock_rmw)program.push_back(0xf0);
        program.insert(program.end(),{0xff,operand_rm});
    }
    else if(fstore) program.insert(program.end(),{static_cast<u8>(fstore80 ? 0xdb : fstore64 ? 0xdd : 0xd9),static_cast<u8>((fstore80 ? 0x38 : 0x18) | operand_rm)});
    else program.insert(program.end(),{0x89,static_cast<u8>(8 | operand_rm)});
    program.insert(program.end(),{0x83,0xfa,8,0x75,0});
    program.back()=static_cast<u8>(static_cast<int>(loop)-static_cast<int>(program.size()));
    if(selfloop_read) {
        // A repaired load follows a retired prefix on a direct local backedge.
        // RDTSC observes the exact completed cost before the terminal idle loop.
        program.clear();imm(0xbb,address);imm(0xba,0);
        if(counted_loop)imm(0xb9,8);
        program.insert(program.end(),{0xeb,0});
        const auto local=program.size();
        program.push_back(0x42);
        if(x87_carrier)program.insert(program.end(),{0xd8,0xc0});
        program.insert(program.end(),{0x8b,0x03});
        if(counted_loop)program.insert(program.end(),{0xe2,0});
        else program.insert(program.end(),{0x83,0xfa,8,0x75,0});
        program.back()=static_cast<u8>(local-program.size());
        program.insert(program.end(),{0x89,0xc7,0x0f,0x31,0x89,0xc6,0x89,0xf8});
    }
    if(rep_lods)program.insert(program.end(),{0x89,0xc7});
    if(rep_string)program.insert(program.end(),{0x89,0xcd,0x0f,0x31,0x89,0xc1,0x89,0xd3});
    imm(0xba,1); program.insert(program.end(),{0xeb,0xfe});
    const u32 divide_low=divide_overflow?
        (divide_width==8?(divide_signed?0xff80:0x100):divide_width==16 && divide_signed?0x8000:0):
        (divide_width==8?0x78:divide_width==16?0x7788:0x55667788);
    const u32 divide_high=divide_overflow && divide_width>8?
        (divide_signed?(divide_width==16?0xffff:0x80000000):1):0;
    if(divide) {
        program.clear();
        imm(0xb8,divide_low);imm(0xba,divide_high);
        imm(0xbb,divide_reg?static_cast<u32>(old):address);imm(0xbd,0x7fffffff);
        program.insert(program.end(),{0xeb,0,0x45}); // new direct owner, then a retired prefix
        if(host_x87)program.insert(program.end(),{0xd9,0xe8,0xd8,0xc0}); // live ST0=2
        fault_eip=code+program.size();
        if(a16)program.push_back(0x67);
        if(divide_width==16)program.push_back(0x66);
        const u8 source=divide_high_operand?(divide_width==8?0xc4:0xc2):divide_reg?0xc3:operand_rm;
        program.insert(program.end(),{static_cast<u8>(divide_width==8?0xf6:0xf7),static_cast<u8>((divide_signed?0x38:0x30)|source)});
        program.insert(program.end(),{0x89,0xc6,0x89,0xd7}); // retain both halves before terminal marker
        imm(0xba,1);program.insert(program.end(),{0xeb,0xfe});
    }
    if(rep_underflow) {
        program.clear();imm(0xb8,static_cast<u32>(value));imm(0xb9,3);
        imm(0xbe,rep_read || rep_lods?0:warm_address+64);imm(0xbf,rep_read?warm_address+64:0);
        imm(0xbd,17);program.insert(program.end(),{0xeb,0,0x8d,0x6d,1});
        fault_eip=code+program.size();program.insert(program.end(),{0xf3,u8(rep_lods?0xad:stos?0xab:0xa5)});
        if(rep_lods)program.insert(program.end(),{0x89,0xc7});
        program.insert(program.end(),{0x89,0xcd,0x0f,0x31,0x89,0xc1,0x89,0xd3});
        imm(0xba,1);program.insert(program.end(),{0xeb,0xfe});
        for(unsigned n=0;n<3;++n)std::memcpy(pc.ram_at(warm_address+64-n*width),&value,width);
    }
    std::memcpy(pc.ram_at(code),program.data(),program.size());
    pc.cpu.visit([&](auto &cpu) {
        cpu.regs=X86::REGS{}; cpu.regs.F.unpack(2|(rep_underflow?0x400:0)); cpu.regs.EIP=code;
        cpu.regs.ESP=stack+4096; cpu.regs.CS=supervisor?0x08:0x1b;
        cpu.regs.SS=cpu.regs.DS=cpu.regs.ES=cpu.regs.FS=cpu.regs.GS=supervisor?0x10:0x23;
        cpu.regs.CR3=pd; cpu.regs.CR0=0x80000001|(write_protect?0x10000:0);
        if(alignment_check) {cpu.regs.CR0|=0x40000;cpu.regs.F.AC=1;cpu.regs.CR2=0x13579bdf;}
        if(aligned_sse)cpu.regs.CR2=0x13579bdf;
        if(push || scalar_read) {cpu.regs.TR.sel=0x28;cpu.regs.TR.base=tss;cpu.regs.TR.limit=0x67;}
        cpu.regs.GDTR.base=gdt; cpu.regs.GDTR.limit=0x3f;
        cpu.regs.IDTR.base=idt; cpu.regs.IDTR.limit=0x7ff;
        for(u32 seg=0;seg<6;++seg) {
            cpu.segd[seg].base=0; cpu.segd[seg].limit=0xffffffff;
            cpu.segd[seg].db=true; cpu.segd[seg].wr=true; cpu.segd[seg].pl=supervisor?0:3;
            cpu.segd[seg].valid=true; cpu.segd[seg].flat=true; cpu.segd[seg].flat_write=true;
        }
        cpu.set_x87_mode(X87::core::DIRECT_HARDWARE);cpu.fpu.init();
        if(x87_carrier)cpu.fpu.set(0,X87::core::xv(X87::core::from_dbl(1.0)));
        if(fcontrol) {
            cpu.fpu.ins_off=0xabcdef;cpu.fpu.ins_sel=0x1b;cpu.fpu.opcode=0x321;
            cpu.fpu.data_off=0x123456;cpu.fpu.data_sel=0x23;
        }
        if(mmxload || mmxstore || mmxunpack) cpu.fpu.mmx_set(0,value);
        if(maskmovq) {cpu.fpu.mmx_set(0,value);cpu.fpu.mmx_set(1,mask_value);}
        if(xmm) {
            cpu.regs.CR4|=(1u<<9)|(1u<<10);
            std::memcpy(&cpu.xmm[0],value_bytes.data(),16);
        }
        if(device_read) {
            cpu.set_native_hypercall_planner(+[](u8 fn,X86::native_hypercall_plan &plan) {
                plan={};plan.host_service=true;return fn==0x5a;
            });
            if(scalar_read)cpu.set_native_hypercall_planner(+[](u8 fn,X86::native_hypercall_plan &plan) {
                plan={};plan.stores=1;plan.store[0]={32,0,X86::native_hypercall_store_kind::u32_value};
                plan.eax_area_offset=32;return fn==0x5a;
            });
            auto *h=reinterpret_cast<X86::native_hypercall_header *>(cpu.hypercall_acceleration.bytes.data());
            h->registered=true;h->image_base=code;h->image_size=4096;
            using CPU=std::remove_reference_t<decltype(cpu)>;
            cpu.hyper_ctx=&cpu;
            cpu.hypercall=+[](void *opaque,u8 fn) {
                auto &c=*static_cast<CPU *>(opaque);
                X86::native_hypercall_plan plan{};
                const bool scalar=c.native_hypercall_planner(fn,plan) && !plan.host_service;
                if(scalar) {
                    auto &h=*reinterpret_cast<X86::native_hypercall_header *>(c.hypercall_acceleration.bytes.data());
                    ++h.calls;h.last_call=fn;
                }
                u32 value=0;
                for(unsigned byte=0;byte<4;++byte) {
                    u32 physical=0;
                    if(!c.template host_mmu_translate<false>(c.regs.EBX+byte,false,physical))return false;
                    value|=u32{c.read8(c.bus_ptr,physical)}<<(byte*8);
                }
                if(scalar)std::memcpy(c.hypercall_acceleration.bytes.data()+32,&value,4);
                c.regs.EAX=value;
                return fn==0x5a;
            };
        }
        cpu.native_mask_refresh();
    });
    X86::host_mmu::flush();
    state s{&pc,address,!read,premap,async_probe,premap_supervisor}; const int result=el1::enter(payload,&s);
    std::memcpy(observed_bytes.data(),pc.ram_at(data+(address&4095)),first_bytes);
    std::memcpy(observed_bytes.data()+first_bytes,pc.ram_at(suffix),width-first_bytes);
    auto expected_bytes=expect_fault || read ? old_bytes : value_bytes;
    if(maskmovq && !expect_fault)
        for(unsigned byte=0;byte<8;++byte)if(!(mask_bits&(1u<<byte)))expected_bytes[byte]=old_bytes[byte];
    if(rmw && !expect_fault) {const u32 incremented=static_cast<u32>(old)+1;std::memcpy(expected_bytes.data(),&incremented,4);}
    u64 observed{}, expected{};
    std::memcpy(&observed,observed_bytes.data(),std::min(width,8u));
    std::memcpy(&expected,expected_bytes.data(),std::min(width,8u));
    bool ok=result==0 && observed_bytes==expected_bytes && pc.cpu.regs().EDX==(expect_fault?2u:1u);
    if(maskmovq) {
        ok &= pc.cpu.regs().EDI==address+(a16?0x12340000u:0);
        ok &= pc.cpu.visit([&](auto &cpu) {
            return cpu.fpu.top==0 && cpu.fpu.mmx_peek(0)==value && cpu.fpu.mmx_peek(1)==mask_value;
        });
        if(expect_fault)ok &= (get32(pc,pc.cpu.regs().ESP+12)&0x8d5)==0x45;
        std::printf("maskmovq mask=%02x edi=%08x clock=%llu saved-flags=%08x\n",mask_bits,pc.cpu.regs().EDI,
            static_cast<unsigned long long>((u64{pc.cpu.regs().EBX}<<32)|pc.cpu.regs().ECX),
            expect_fault?get32(pc,pc.cpu.regs().ESP+12):0);
    }
    if(rep_string) {
        const auto &r=pc.cpu.regs();
        ok &= r.EBP==(expect_fault?1u:0u);
        ok &= (rep_read || rep_lods?r.ESI:r.EDI)==(rep_underflow?0u-3*width:expect_fault?address:address+width);
        if(rep_lods)ok &= r.EDI==(rep_underflow || expect_fault?0x3c3c3c3c:static_cast<u32>(old));
        if(movs || cmps)ok &= (rep_read?r.EDI:r.ESI)==(rep_underflow?warm_address+64-3*width:
            warm_address+(rep_read?64:0)+(expect_fault?2u:3u)*width);
        if(rep_underflow && !rep_read && !rep_lods)for(unsigned n=1;n<=2;++n)
            ok &= get32(pc,suffix+4096-n*width)==static_cast<u32>(value);
        if(rep_underflow && rep_read) {
            ok &= get32(pc,warm_address+64)==static_cast<u32>(old);
            ok &= get32(pc,warm_address+60)==0x3c3c3c3c && get32(pc,warm_address+56)==0x3c3c3c3c;
        }
        std::printf("rep-state count=%u si=%08x di=%08x rep-clock=%llu\n",r.EBP,r.ESI,r.EDI,
            static_cast<unsigned long long>((u64{r.EBX}<<32)|r.ECX));
    }
    if(fcontrol)ok &= pc.cpu.visit([&](auto &cpu) {
        return cpu.fpu.cw==(fldcw && !expect_fault?0x0f7f:0x037f) && cpu.fpu.top==0 &&
            cpu.fpu.ins_off==0xabcdef && cpu.fpu.ins_sel==0x1b && cpu.fpu.opcode==0x321 &&
            cpu.fpu.data_off==0x123456 && cpu.fpu.data_sel==0x23;
    });
    if(mul_one) {
        const u32 high=operation=="imul-one" && static_cast<i32>(old)<0?~0u:0;
        // A faulting multiply must not publish either half of its result.
        ok &= pc.cpu.regs().EAX==(expect_fault?1u:static_cast<u32>(old));
        ok &= pc.cpu.regs().ESI==(expect_fault?0u:high);
    }
    if(divide) {
        u32 expected_ax=divide_low,expected_dx=divide_high;
        if(!expect_fault) {
            const u32 divisor=static_cast<u32>(old)&(divide_width==8?255:divide_width==16?65535:~0u);
            const u32 quotient=divide_low/divisor,remainder=divide_low%divisor;
            expected_ax=divide_width==8?(remainder<<8)|quotient:quotient;
            if(divide_width!=8)expected_dx=remainder;
        }
        ok &= pc.cpu.regs().ESI==expected_ax && pc.cpu.regs().EDI==expected_dx;
        ok &= pc.cpu.regs().EBP==0x80000000; // the prefix retired before #PF/#DE
        if(host_x87)ok &= pc.cpu.visit([](auto &cpu) {
            return cpu.fpu.top==7 && X87::core::to_dbl(cpu.fpu.raw_physical(7))==2.0;
        });
    }
    if(push) ok &= expect_fault
        ? pc.cpu.regs().SS==0x10 && get32(pc,pc.cpu.regs().ESP+16)==address+4
        : pc.cpu.regs().ESP==address;
    if(fstore) ok &= pc.cpu.visit([&](auto &cpu) {
        return cpu.fpu.top == (expect_fault ? 7 : 0);
    });
    if((operation=="read" || device_read || selfloop_read || x87_carrier || repzero || (lods && !rep_lods)) && !(device_read && expect_fault)) ok &= pc.cpu.regs().EAX==(expect_fault?0x76543210u:static_cast<u32>(old));
    if(selfloop_read)std::printf("loop-clock=%u\n",pc.cpu.regs().ESI);
    if(x87_carrier)ok &= pc.cpu.visit([](auto &cpu) {
        const auto actual=cpu.fpu.raw(0),expected=X87::core::from_dbl(256.0);
        std::printf("x87-carrier top=%u value=%04x:%016llx expected=%04x:%016llx\n",
            cpu.fpu.top,actual.high,(unsigned long long)actual.low,
            expected.high,(unsigned long long)expected.low);
        return cpu.fpu.top==0 && actual.high==expected.high && actual.low==expected.low;
    });
    if(fload) ok &= pc.cpu.visit([&](auto &cpu) {
        if(!farith64)return cpu.fpu.top==0;
        const auto actual=cpu.fpu.raw_physical(7);
        const auto expected=X87::core::from_dbl(expect_fault?1.0:2.0);
        return cpu.fpu.top==(expect_fault?7:0) &&
               actual.high==expected.high && actual.low==expected.low;
    });
    if(mmxload) ok &= pc.cpu.visit([&](auto &cpu) {return cpu.fpu.mmx_peek(0)==(expect_fault?warm:old);});
    if(mmxunpack)ok &= pc.cpu.visit([&](auto &cpu) {
        u64 expected_mmx=value;
        const u64 mask=(u64{1}<<unpack_bits)-1;
        for(unsigned iteration=0;iteration<(expect_fault?7u:8u);++iteration) {
            const u64 source=iteration==7?old:warm;
            u64 result=0;
            for(unsigned lane=0;lane<32/unpack_bits;++lane) {
                result|=((expected_mmx>>(lane*unpack_bits))&mask)<<(lane*unpack_bits*2);
                result|=((source>>(lane*unpack_bits))&mask)<<((lane*2+1)*unpack_bits);
            }
            expected_mmx=result;
        }
        const auto actual=cpu.fpu.mmx_peek(0);
        if(actual!=expected_mmx)std::printf("unpack expected=%016llx actual=%016llx\n",
            (unsigned long long)expected_mmx,(unsigned long long)actual);
        return actual==expected_mmx;
    });
    if(xmmload) ok &= pc.cpu.visit([&](auto &cpu) {
        std::array<u8,16> expected_xmm=old_bytes;
        if(expect_fault) {expected_xmm.fill(0);std::memcpy(expected_xmm.data(),&warm,8);}
        if(xmm_and) {
            std::array<u8,16> warm_bytes{};
            std::memcpy(warm_bytes.data(),&warm,8);
            for(unsigned i=0;i<16;++i)expected_xmm[i] &= value_bytes[i]&warm_bytes[i];
        }
        return std::memcmp(&cpu.xmm[0],expected_xmm.data(),16)==0;
    });
    u32 error{}, saved_eip{};
    if(pc.cpu.regs().EDX==2) {
        if(divide_fault) saved_eip=get32(pc,pc.cpu.regs().ESP);
        else {error=get32(pc,pc.cpu.regs().ESP); saved_eip=get32(pc,pc.cpu.regs().ESP+4);}
    }
    if(expect_fault) {
        ok &= saved_eip==fault_eip && error==(alignment_check || alignment_fault || wrap || divide_fault?0u:(supervisor?0u:4u)+(read?0u:2u)+(!absent && (readonly || privilege_fault)?1u:0u));
        if(!alignment_check && !alignment_fault && !wrap && !divide_fault) ok &= pc.cpu.regs().CR2==(aligned_sse || end_page || privilege_fault?address:(address & ~4095u)+4096);
    }
    if(comparison && expect_fault) {
        // This Ryzen leaves the last completed comparison flags on a partial
        // REP fault. Keep the expected flags overridable when checking another
        // host's architectural policy.
        const u32 saved_flags=get32(pc,pc.cpu.regs().ESP+12);
        const char *override_flags=std::getenv("PC_SPAN_COMPARE_EXPECT_FLAGS");
        const u32 expected_flags=override_flags?std::strtoul(override_flags,nullptr,0):
            rep_compare?(repne_compare?0u:0x44u):option("PC_SPAN_COMPARE_FAULT_FLAGS")?0x45u:0x44u;
        ok &= (saved_flags&0x8d5)==expected_flags;
        std::printf("compare-fault-flags=%08x\n",saved_flags);
    }
    if(aligned_sse && expect_fault) {
        ok &= pc.cpu.regs().ESI==0x76543210;
        ok &= (get32(pc,pc.cpu.regs().ESP+12)&0x8d5)==0x45; // carry, zero and parity
        std::printf("alignment-clock=%llu saved-flags=%08x\n",
            static_cast<unsigned long long>((u64{pc.cpu.regs().EBX}<<32)|pc.cpu.regs().ECX),
            get32(pc,pc.cpu.regs().ESP+12));
    }
    if(aligned_sse && xmmstore)ok &= pc.cpu.visit([&](auto &cpu) {
        return std::memcmp(&cpu.xmm[0],value_bytes.data(),16)==0;
    });
    if(alignment_fault) {
        // Hardware #GP precedes guest page walking, even with an absent suffix.
        ok &= pc.cpu.regs().CR2==0x13579bdf;
        ok &= get32(pc,table+((address>>12)&1023)*4)==first_pte;
        ok &= get32(pc,pt+(((address>>12)+1)&1023)*4)==(absent?0u:suffix|(readonly?0x25u:0x67u));
    }
    if(alignment_check)ok &= pc.cpu.regs().CR2==0x13579bdf;
    if(wrap && !premap) {
        // Segment failure precedes paging: neither the PDE nor the PTE may
        // gain A/D bits merely because the first host page also faulted.
        ok &= get32(pc,pd+1023*4)==(top_pt|7u);
        ok &= get32(pc,table+((address>>12)&1023)*4)==(supervisor_page?first_pte&~4u:first_pte);
    }
    const auto stats=el1::get_resident_memory_stats();
    if(divide && expect_fault)std::printf("divide-clock=%llu\n",
        static_cast<unsigned long long>((u64{pc.cpu.regs().EBX}<<32)|pc.cpu.regs().ECX));
    if(fcontrol && expect_fault)std::printf("control-clock=%llu\n",
        static_cast<unsigned long long>((u64{pc.cpu.regs().EBX}<<32)|pc.cpu.regs().ECX));
    if(mmxntstore && expect_fault)std::printf("mmx-clock=%llu\n",
        static_cast<unsigned long long>((u64{pc.cpu.regs().EBX}<<32)|pc.cpu.regs().ECX));
    if(lock_rmw && expect_fault) {
        const u32 flags=get32(pc,pc.cpu.regs().ESP+12);
        ok &= (flags&0x8d5)==0x44; // CMP EDX,8 was equal: ZF/PF set, CF clear.
        std::printf("lock-clock=%llu saved-flags=%08x\n",
            static_cast<unsigned long long>((u64{pc.cpu.regs().EBX}<<32)|pc.cpu.regs().ECX),flags);
    }
    if(scalar_read)pc.cpu.visit([](auto &cpu) {
        const auto &h=*reinterpret_cast<const X86::native_hypercall_header *>(cpu.hypercall_acceleration.bytes.data());
        std::printf("scalar-calls=%llu\n",static_cast<unsigned long long>(h.calls));
    });
    if(device_read && expect_fault)std::printf("device-clock=%llu saved-flags=%08x\n",
        static_cast<unsigned long long>((u64{pc.cpu.regs().EBX}<<32)|pc.cpu.regs().ECX),
        get32(pc,pc.cpu.regs().ESP+12));
    if(!ok) std::printf("fault-debug cr2=%08x esp=%08x pde=%08x pte=%08x suffix-pte=%08x\n",
        pc.cpu.regs().CR2,pc.cpu.regs().ESP,get32(pc,pd+(end_page?1023u:0u)*4),
        get32(pc,table+((address>>12)&1023)*4),get32(pc,pt+(((address>>12)+1)&1023)*4));
    pc.cpu.visit([&](auto &cpu) {
        const auto counts=cpu.native_debug();
        // One owner may cover the setup, the warm loop and the crossing access (shared CFG,
        // para regions): native means compiled and entered, not a count of owners.
        ok &= ci ? counts.compiles==0 && counts.entries_native==0
                 : counts.compiles>0 && counts.entries_native>0;
#if defined(_WIN32) && defined(__x86_64__)
        if(((xmm || mmxunpack || mmxntstore || fcontrol) && host_x87 || supervisor || rep_string || stos || movs || lods || comparison || lock_rmw || device_read) && !ci && std::getenv("PC_CI_PARA") &&
           std::strcmp(std::getenv("PC_CI_PARA"),"1")==0)
            ok &= counts.para_compiles>0 && counts.para_cells>counts.para_entries;
        // This fixture contains only ordinary integer/compare/string/RDTSC code.
        // Every compiled owner must be direct: unrelated native loop entries must
        // not hide a CMPS/SCAS owner silently falling back to MIR.
        if((comparison || maskmovq) && !ci && option("PC_CI_PARA")) {
            ok &= counts.para_compiles==counts.compiles;
            std::printf("compare-direct owners=%llu total=%llu\n",
                static_cast<unsigned long long>(counts.para_compiles),
                static_cast<unsigned long long>(counts.compiles));
        }
        if(supervisor && !ci) {
            ok &= cpu.native_host_dispatch_seen_keys>0 &&
                  (cpu.native_host_dispatch_seen_mode[0]&0x1fu)==3;
            std::printf("kernel-hot first-mode=%02x banks=%u active=%u\n",
                cpu.native_host_dispatch_seen_mode[0],cpu.native_host_dispatch_seen_keys,
                cpu.native_host_dispatch_active_bank);
        }
#endif
        // MIR's 80-bit operands use a checked helper, with no raw access to recover. Para's
        // hardware x87, including 80-bit operands, must recover the exact raw owner.
#if X86_CI_RAW_SITES
        if(wrap && (ci || width!=10 || option("PC_CI_PARA")))
            ok &= ci ? cpu.native_checked_memory_owner_active>0
                     : cpu.native_checked_memory_owner_exact>0;
        // MIR's FNSTSW m16 and spanning FSTP m80 use checked escapes,
        // which invalidates code through the bus without a raw-store fault.
        // CI and the hardware emitter do use raw stores here.
        const bool mir_checked_store=(fnstsw || fstore80 || maskmovq) && !ci &&
            (!std::getenv("PC_CI_PARA") || std::strcmp(std::getenv("PC_CI_PARA"),"1")!=0);
        if(!read && (code_prefix || code_suffix)) {
            // Verify actual invalidation even when a MIR checked store reaches
            // the bus without taking the raw code-write bailout counter path.
            const auto versions=[]<X86::variants V>(X86::core<V> &c) {
                return std::pair{X86::x86_region_test_access<V>::code_version(c,data),
                                 X86::x86_region_test_access<V>::code_version(c,suffix)};
            }(cpu);
            const auto [prefix_version,suffix_version]=versions;
            const bool writes_prefix=!maskmovq || (mask_bits&((1u<<first_bytes)-1));
            const bool writes_suffix=!maskmovq || (mask_bits>>first_bytes);
            ok &= (!code_prefix || !writes_prefix || prefix_version>1) &&
                  (!code_suffix || !writes_suffix || suffix_version>1);
            std::printf("code-write-versions prefix=%u suffix=%u\n",prefix_version,suffix_version);
            // The store overwrites another owner's decoded INC/RET bytes. The x64 contract
            // decides at the fault, as EL1 does: a store over an inactive owner commits without
            // a hand-off to the CI and releases that code page (the owner re-decodes if called
            // again), rather than bailing.
            ok &= cpu.native_checked_write_bails==0;
            // CI stores which reach the bus invalidate through it (the versions above) and leave
            // protection: a LOCK cell has no raw form, and a MASKMOVQ whose prefix byte released
            // its page is promoted to checked writes, so its suffix bytes take the bus.
            const bool ci_bus_suffix=ci && maskmovq && code_prefix && writes_prefix;
            if(!mir_checked_store && !(ci && lock_rmw) && (!maskmovq || mask_bits)) {
                if(code_prefix && writes_prefix) ok &= !cpu.host_mmu_physical_is_code(data);
                if(code_suffix && writes_suffix && !ci_bus_suffix)
                    ok &= !cpu.host_mmu_physical_is_code(suffix);
            }
        }
#endif // Raw-memory recovery counters supplement the architectural checks.
        std::printf("tier=%s compiles=%llu adopted=%llu entries=%llu\n",ci?"ci":async_probe?"async-probe":"native",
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

#if defined(_WIN32)
static int setenv(const char *name, const char *value, int) { return _putenv_s(name, value); }
#endif
int main(int argc,char **argv) {
    // Configure before starting the worker. Environment storage must remain
    // stable from VM creation through owner-thread shutdown.
    if(!std::getenv("PC_CI_PARA_STATS"))setenv("PC_CI_PARA_STATS","1",1); // fixture default
    setenv("PC_HOST_MMU","1",1);
    if (!el1::prepare_pc_memory()) return 3;
    int result=1;
    // Match GUI ownership: runtime preparation precedes creation of the sole
    // emulation worker, including its Darwin TLS and stack allocations.
    std::thread worker([&] { result=run_case(argc,argv); });
    worker.join();
    return result;
}
