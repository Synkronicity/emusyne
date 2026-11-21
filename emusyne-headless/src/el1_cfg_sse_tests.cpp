// Real EL1 CFGs: SSE across diamonds with live x87/MMX state and exact fault exits.
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace X86 {
template<variants V> struct x86_region_test_access {
    static bool installed(core<V> &cpu,u32 entry,u32 site,bool native) {
        for(const auto &[key,owner]:cpu.persistent_current)
            if(owner->start_linear==entry && owner->region_data() &&
               owner->region_data()->graph.blocks.size()>=3 &&
               (!native || (owner->native_live && owner->native)))
                for(const auto &node:owner->region_data()->graph.nodes)
                    if(node.insn.pc==site)return true;
        return false;
    }

    static bool admitted(core<V> &cpu,u32 entry) {
        // The fixture maps code linear==physical; snapshots start at the entry's page.
        const auto pages=cpu.snapshot_cached_region(entry&~4095u,entry&~4095u);
        const auto graph=cpu.discover_cached_region(entry,region::snapshot(pages),{4096,64,181818});
        return cpu.native_region_supported(graph);
    }
};
template<variants V> bool cfg_sse_installed(core<V> &cpu,u32 entry,u32 site,bool native) {
    return x86_region_test_access<V>::installed(cpu,entry,site,native);
}

template<variants V> bool cfg_sse_admitted(core<V> &cpu,u32 entry) {
    return x86_region_test_access<V>::admitted(cpu,entry);
}
}

namespace {
using vec=std::array<u32,4>;
constexpr u32 pd=0x1000,pt=0x2000,code=0x10000,input=0x40000,fpdata=0x41000;
constexpr u32 output=0x50000,done=0x52000,stack=0x60000;
constexpr vec lhs={0x3f800000,0x40800000,0x41100000,0x41800000}; // 1,4,9,16
constexpr vec rhs={0x40800000,0x41800000,0x42800000,0x43800000}; // 4,16,64,256
constexpr vec sentinel={0xa5a5a5a5,0xa5a5a5a5,0xa5a5a5a5,0xa5a5a5a5};
void put32(PC::core &pc,u32 address,u32 value){std::memcpy(pc.ram_at(address),&value,4);}
u32 get32(PC::core &pc,u32 address){u32 value;std::memcpy(&value,pc.ram_at(address),4);return value;}
struct program {
    std::vector<u8> bytes;
    void emit(std::initializer_list<u8> b){bytes.insert(bytes.end(),b);}
    void imm(u32 v){for(u32 n=0;n<4;++n)bytes.push_back(v>>(8*n));}
    u32 branch(u8 cond){if(cond==0xff)emit({0xe9});else emit({0x0f,u8(0x80|cond)});u32 p=bytes.size();imm(0);return p;}
    void bind(u32 p){const i32 d=i32(bytes.size())-i32(p+4);std::memcpy(bytes.data()+p,&d,4);}
    void marker(u32 value){emit({0xc7,0x05});imm(done);imm(value);}
};
struct spec {u8 op;bool scalar,memory;u8 immediate{};bool tie{},control{},self{};};
std::vector<spec> specifications(const std::string &scenario){
    if(scenario.starts_with("convert")) {
        std::vector<spec> forms;
        for(u8 op:{0x2a,0x2c,0x2d})for(bool mem:{false,true}) {
            if(scenario=="convert-load-fault" && !mem)continue;
            if(scenario=="convert-rare" && op==0x2a)continue;
            forms.push_back({op,false,mem});
        }
        return forms;
    }
    if(scenario=="load-fault")return {{0x10,false,true},{0x58,false,true},{0x59,false,true},
        {0x5c,false,true},{0x5e,false,true},{0x51,false,true},{0x52,false,true},{0x53,false,true}};
    if(scenario=="store-fault")return {{0x11,false,true}};
    // A register-form result still only in its host register when the next instruction's load
    // faults: the guest's handler finds it in XMM0 (the raw access's recovery recipe).
    if(scenario=="dirty-fault")return {{0x10,false,false},{0x10,true,false},{0x58,false,false},
        {0x58,true,false},{0x59,false,false},{0x5e,true,false},{0x51,false,false},{0x14,false,false},
        {0x57,false,false},{0xc6,false,false,0x1b}};
    if(scenario=="align")return {{0x28,false,true},{0x58,false,true},{0x59,false,true},
        {0x5c,false,true},{0x5e,false,true},{0x51,false,true},{0x52,false,true},{0x53,false,true}};
    if(scenario=="rare") {
        std::vector<spec> forms={{0x58,true,true}};
        for(u8 op:{0x58,0x59,0x5c,0x5e,0x51,0x52,0x53})for(bool memory:{false,true})for(u8 lane=0;lane<4;++lane)
            forms.push_back({op,false,memory,lane});
        return forms;
    }
    if(scenario=="xm") {
        std::vector<spec> forms;
        for(u8 op:{0x58,0x59,0x5c,0x5e,0x51})for(bool scalar:{false,true})
            for(bool memory:{false,true})forms.push_back({op,scalar,memory,0,true});
        return forms;
    }
    if(scenario=="mxcsr")return {{0xae,false,true,2}};
    std::vector<spec> result;
    for(u8 op:{0x10,0x11,0x12,0x14,0x15,0x16,0x28,0x29,0x54,0x55,0x56,0x57,0x2e,0x2f})
        for(bool mem:{false,true})result.push_back({op,false,mem});
    for(u8 op:{0x10,0x11,0x2a,0x2c,0x2d})for(bool mem:{false,true})result.push_back({op,true,mem});
    for(u8 op:{0x51,0x52,0x53,0x58,0x59,0x5c,0x5d,0x5e,0x5f})
        for(bool scalar:{false,true})for(bool mem:{false,true})result.push_back({op,scalar,mem});
    for(u8 op:{0x13,0x17,0x2b})result.push_back({op,false,true});
    result.push_back({0x50,false,false});
    for(u8 order:{0x00,0xff,0xe4,0x1b})for(bool mem:{false,true})result.push_back({0xc6,false,mem,order});
    // SHUFPS x, x: the broadcasts (one lane to all four) and one ordinary permutation
    for(u8 order:{0x00,0x55,0xaa,0xff,0x1b})result.push_back({0xc6,false,false,order,false,false,true});
    for(u8 predicate=0;predicate<8;++predicate)for(bool scalar:{false,true})
        for(bool mem:{false,true})result.push_back({0xc2,scalar,mem,predicate});
    for(u8 sub:{2,3})result.push_back({0xae,false,true,sub});
    result.push_back({0xae,false,true,2,false,true}); // LDMXCSR followed by rounding-sensitive ADDSS
    result.push_back({0xae,false,false,7});
    for(u8 hint=0;hint<4;++hint)result.push_back({0x18,false,true,hint});
    for(u8 op:{0x58,0x59,0x5c,0x5e,0x51,0x52,0x53})for(bool scalar:{false,true})
        for(bool mem:{false,true})result.push_back({op,scalar,mem,0,true});
    return result;
}

void operation(program &p,const spec &s){
    if(s.scalar)p.emit({0xf3});
    u8 modrm=s.memory?0x06:0xc1;
    if(s.op==0x11 || s.op==0x13 || s.op==0x17 || s.op==0x29 || s.op==0x2b)
        modrm=s.memory?0x07:0xc1;
    if(s.op==0x2a && !s.memory)modrm=s.scalar?0xc0:0xc2;
    if(s.self)modrm=0xc0;
    if((s.op==0x2c||s.op==0x2d) && !s.scalar)modrm=s.memory?0x16:0xd1;
    if(s.op==0xae)modrm=s.memory?u8((s.immediate<<3)|(s.immediate==3?7:6)):0xf8;
    if(s.op==0x18)modrm=(s.immediate<<3)|6;
    p.emit({0x0f,s.op,modrm});
    if(s.op==0xc2 || s.op==0xc6)p.emit({s.immediate});
    if(s.control)p.emit({0xf3,0x0f,0x58,0xc1});
}

struct fp_state {std::array<u32,8> narrow;std::array<u64,8> wide,mmx;std::array<u8,8>tag;u8 top,mask,raw;u16 sw,cw;};
struct context {PC::core *pc;bool ci;std::string bank,scenario;u32 rc;std::vector<spec> specs;std::vector<u32> offsets,fault_offsets;u32 cases{},failures{},graphs{},rejected{};};

// Expectations use fixed exact binary values and integer bit operations. Host SSE helpers
// and the guest CI implementation do not participate in this model.
void expected_sse(const spec &s,vec &a,vec &b,vec &memory,u32 &eax,u32 &flags,u32 &csr,u32 rc){
    const vec original=a;
    const u8 op=s.op;
    if(op==0x10 || op==0x28){a=b;if(s.scalar){if(s.memory)a={b[0],0,0,0};else {a=original;a[0]=b[0];}}}
    else if(op==0x11 || op==0x29 || op==0x2b){
        if(s.memory){memory=a;if(s.scalar)memory={a[0],sentinel[1],sentinel[2],sentinel[3]};}
        else {if(s.scalar)b[0]=a[0];else b=a;}
    }else if(op==0x12 || op==0x16){const u32 from=op==0x12&&!s.memory?2:0,to=op==0x12?0:2;a[to]=b[from];a[to+1]=b[from+1];}
    else if(op==0x13 || op==0x17){const u32 n=op==0x13?0:2;memory={a[n],a[n+1],sentinel[2],sentinel[3]};}
    else if(op==0x14)a={a[0],b[0],a[1],b[1]};
    else if(op==0x15)a={a[2],b[2],a[3],b[3]};
    else if(op>=0x54 && op<=0x57)for(u32 n=0;n<4;++n)a[n]=op==0x54?a[n]&b[n]:op==0x55?~a[n]&b[n]:op==0x56?a[n]|b[n]:a[n]^b[n];
    else if(op==0xc6){const vec &src=s.self?original:b;
        a={a[s.immediate&3],a[(s.immediate>>2)&3],src[(s.immediate>>4)&3],src[(s.immediate>>6)&3]};}
    else if(op==0x50){eax=0;for(u32 n=0;n<4;++n)eax|=(b[n]>>31)<<n;}
    else if(op==0x2e || op==0x2f)flags=3;
    else if(op==0x2a){a[0]=rc==2?0x4b800001:0x4b800000;csr|=32;}
    else if(op==0x2c || op==0x2d){eax=op==0x2c?1:rc==0||rc==2?2:1;csr|=32;}
    else if(op==0xae){
        if(s.memory && s.immediate==3)memory[0]=csr;
        else if(s.memory){csr=0x1f80|((s.control?(rc^3):rc)<<13);if(s.control){a[0]=(rc^3)==2?0x3f800001:0x3f800000;csr|=32;}}
    }else if(op!=0x18){
        vec result{};
        if(s.tie){
            const u32 rounded=op==0x58?(rc==2?0x3f800001:0x3f800000):
                op==0x59?(rc==2?0x3f800003:0x3f800002):
                op==0x5c?(rc==1||rc==3?0x3f7fffff:0x3f800000):
                op==0x5e?(rc==0||rc==2?0x3eaaaaab:0x3eaaaaaa):
                op==0x52?0x3f3504f3:op==0x53?0x3eaaaaab:
                rc==2?0x3fb504f4:0x3fb504f3;
            result.fill(rounded);if(op!=0x52 && op!=0x53)csr|=32;
        }
        else switch(op){
            case 0x58:result={0x40a00000,0x41a00000,0x42920000,0x43880000};break;
            case 0x59:result={0x40800000,0x42800000,0x44100000,0x45800000};break;
            case 0x5c:result={0xc0400000,0xc1400000,0xc25c0000,0xc3700000};break;
            case 0x5e:result={0x3e800000,0x3e800000,0x3e100000,0x3d800000};break;
            case 0x51:result={0x40000000,0x40800000,0x41000000,0x41800000};break;
            case 0x52:result={0x3f000000,0x3e800000,0x3e000000,0x3d800000};break;
            case 0x53:result={0x3e800000,0x3d800000,0x3c800000,0x3b800000};break;
            case 0x5d:result=a;break;
            case 0x5f:result=b;break;
            case 0xc2:result.fill((s.immediate==1||s.immediate==2||s.immediate==4||s.immediate==7)?0xffffffff:0);break;
            default:std::abort();
        }
        a=result;if(s.scalar)for(u32 n=1;n<4;++n)a[n]=original[n];
    }
}

u64 physical_significand(const fp_state &f,u32 p) {
    if(f.raw&(1u<<p))return f.mmx[p];
    // Fixture inputs are finite normal values; derive their exact x87 low significand.
    if(f.mask&(1u<<p))return (0x10000000000000ull|(f.wide[p]&0xfffffffffffffull))<<11;
    return (u64(0x800000|(f.narrow[p]&0x7fffff)))<<40;
}

void enter_mmx_expected(fp_state &f) {
    for(u32 p=0;p<8;++p)f.mmx[p]=physical_significand(f,p);
    f.raw=0xff;f.mask=0;f.top=0;f.tag.fill(X87::TAG_valid);
}

u32 integer_float_bits(u32 bits,u32 rc,u32 &csr) {
    const bool negative=bits>>31;
    const u32 magnitude=negative?0u-bits:bits;
    if(!magnitude)return 0;
    u32 exponent=std::bit_width(magnitude)-1;
    u32 mantissa;
    if(exponent<=23)mantissa=magnitude<<(23-exponent);
    else {
        const u32 shift=exponent-23,tail=magnitude&((1u<<shift)-1),half=1u<<(shift-1);
        mantissa=magnitude>>shift;
        if(tail){csr|=32;
            if((rc==0&&(tail>half||(tail==half&&(mantissa&1)))) ||
               (rc==1&&negative)||(rc==2&&!negative))++mantissa;
            if(mantissa==(1u<<24)){mantissa>>=1;++exponent;}
        }
    }
    return (u32(negative)<<31)|((127+exponent)<<23)|(mantissa&0x7fffff);
}

void expected_conversion(const spec &s,vec &a,fp_state &f,u32 &csr,u32 rc,bool rare) {
    if(s.op==0x2a){
        const u64 value=s.memory?0xfeffffff01000001ull:physical_significand(f,2);
        a[0]=integer_float_bits(u32(value),rc,csr);a[1]=integer_float_bits(u32(value>>32),rc,csr);
        if(!s.memory)enter_mmx_expected(f);
    }else {
        const bool truncate=s.op==0x2c||rc==3;
        const u32 low=rare?0x80000000u:truncate||rc==1?1u:2u;
        const u32 high=rc==1&&!truncate?u32(-3):u32(-2);
        csr|=32|(rare?1:0);enter_mmx_expected(f);f.mmx[2]=(u64(high)<<32)|low;
    }
}

int payload(void *ptr){
    auto &c=*static_cast<context*>(ptr);auto &pc=*c.pc;
    const bool conversion=c.scenario.starts_with("convert");
    const std::string scenario=conversion?(c.scenario=="convert"?"normal":c.scenario.substr(8)):c.scenario;
    for(u32 n=0;n<c.rejected;++n)pc.cpu.visit([&](auto &cpu){
        const bool admitted=X86::cfg_sse_admitted(cpu,0x20000+n*256);
        if(admitted){++c.failures;std::printf("FAIL unexpectedly admitted encoding=%u\n",n);}
    });
    // The promotion count at the previous case's start (see cold below).
    u64 previous_promotions=0;
    for(u32 which=0;which<c.specs.size();++which)
    for(u32 top=0;top<(c.bank=="x87"||conversion?8u:1u);++top)for(u32 edge=0;edge<2;++edge)
    for(u32 raw_case=0;raw_case<(conversion?3u:1u);++raw_case)
    for(u32 repeat=0;repeat<(scenario=="normal"?2u:conversion&&scenario=="rare"?8u:3u);++repeat){
        // With a governor, reuse the same CFG across both effective clock extremes.
        // Its construction budget remains sized for the target MHz.
        if(pc.clock.dynamic_cpu)
            pc.clock.set_effective_cpu_hz(repeat&1?pc.clock.dynamic_max_hz:pc.clock.dynamic_min_hz);
        const auto &s=c.specs[which];const u32 entry=code+which*256;
        const bool trigger=repeat>=2,rare=trigger&&scenario=="rare";
        const bool fault=trigger&&!rare;
        const u32 vector=!fault?0:scenario=="xm"?19:scenario=="align"||scenario=="mxcsr"?13:14;
        vec a=lhs,b=rhs,memory=sentinel;
        if(s.tie){
            a.fill(s.op==0x59?0x3f800001:0x3f800000);
            b.fill(s.op==0x58?0x33800000:s.op==0x59?0x3f800001:
                s.op==0x5c?0x33000000:(s.op==0x5e||s.op==0x53)?0x40400000:0x40000000);
        }
        if(s.control)b[0]=0x33800000;
        if(s.op==0x2c||s.op==0x2d){b[0]=0x3fc00000;if(conversion)b[1]=0xc0200000;}
        if(s.op==0x50)b={0x80000000,0,0xff800000,0xbf800000};
        if(rare){
            constexpr u32 invalid[]={0x7fc12345,0xff812345,0x7f800000,0xff800000,0x4f000000,0xcf000001};
            b[conversion?0:s.immediate]=conversion?invalid[repeat-2]:0x7fc12345;
        }
        std::memcpy(pc.ram_at(input),b.data(),16);
        if(s.op==0x2a){put32(pc,input,16777217);if(conversion)put32(pc,input+4,u32(-16777217));}
        if(s.op==0xae && s.memory && s.immediate==2)
            put32(pc,input,(0x1f80|((s.control?(c.rc^3):c.rc)<<13))|(fault?0x40:0));
        std::memcpy(pc.ram_at(output),sentinel.data(),16);
        std::memset(pc.ram_at(0x80ff8),0xa5,8);put32(pc,done,0);put32(pc,done+4,0);
        fp_state f{};f.top=top;f.sw=0x4000;f.cw=0x37f|((c.rc^3)<<10);
        f.raw=conversion?(raw_case==0?0:raw_case==1?0x55:0xff):c.bank=="mmx"?0xff:0;
        for(u32 n=0;n<8;++n){
            const u32 p=(top+n)&7;f.narrow[p]=std::bit_cast<u32>(float(n+1.25));
            f.wide[p]=std::bit_cast<u64>(-(n+2.5));f.mmx[p]=conversion?0xfeffffff01000001ull+n:0x1234567811223344ull+n;
            if((c.bank!="mmx"||conversion) && (0x15&(1u<<n)))f.mask|=1u<<p;
            f.tag[p]=c.bank=="mmx"||n<6?X87::TAG_valid:X87::TAG_empty;
        }
        if(conversion && scenario=="xm" && s.op==0x2a && !s.memory) {
            // Inexact register-source conversion faults before publishing XMM,
            // but after the architectural MMX transition. Cover MM2 itself
            // and both incoming MMX diamond arms with signed rounding ties.
            for(u32 p:{2u,3u,5u}){f.raw|=1u<<p;f.mmx[p]=0xfeffffff01000001ull;}
        }
        const bool dirty=scenario=="dirty-fault";
        const u32 source=fault&&dirty?0x81000:fault&&vector==14&&scenario=="load-fault"?(conversion?0x80ffc:s.op!=0x10?0x81000:0x80ff8):
            fault&&scenario=="align"?input+1:s.op==0x18?0x800000:input;
        const u32 destination=fault&&scenario=="store-fault"?0x80ff8:output;
        u32 eax=16777217,flags=0x47,csr=(fault&&scenario=="xm"?0x0f80:0x1f80)|(c.rc<<13);
        // Inexact estimates ignore rounding mode, preserve all sticky flags,
        // and do not fault even when every SIMD exception is unmasked and FTZ set.
        if(s.tie && (s.op==0x52||s.op==0x53))csr=0x8025|(c.rc<<13);
        u64 resumes_before=0,entries_before=0,cold_before=0,promotions_before=0;
        pc.cpu.visit([&](auto &cpu){
            cpu.regs.EIP=entry;cpu.regs.ESP=stack+4096;cpu.regs.EAX=eax;cpu.regs.EBX=fpdata;
            cpu.regs.ECX=0x12345678;cpu.regs.EDX=edge;cpu.regs.ESI=source;cpu.regs.EDI=destination;
            cpu.regs.EBP=0xfeedface;cpu.regs.F.unpack(2);cpu.mxcsr=csr;
            for(u32 n=0;n<8;++n)for(u32 lane=0;lane<4;++lane)
                cpu.xmm[n].lane[lane]=n==0?a[lane]:n==1?b[lane]:0xabc00000+n*16+lane;
            auto &live=cpu.fpu;live.set_cw(f.cw);live.sw=f.sw;live.top=f.top;
            live.native_wide_mask=f.mask;live.mmx_raw_mask=f.raw;
            std::memcpy(live.tag,f.tag.data(),8);std::memcpy(live.st_f,f.narrow.data(),32);
            std::memcpy(live.st_d,f.wide.data(),64);std::memcpy(live.mmx,f.mmx.data(),64);
            cpu.native_mask_refresh();resumes_before=cpu.native_debug().indexed_ci_resumes;
            cold_before=cpu.native_debug().sse_cold_exits;
            promotions_before=cpu.native_debug().sse_exact_promotions;
            entries_before=cpu.native_debug().entries_native;
        });
        if(c.bank=="x87"){
            const u32 p=(top+7)&7;f.top=p;f.tag[p]=X87::TAG_valid;
            if(edge){f.wide[p]=0x3ff0000000000000ull;f.mask|=1u<<p;}
            else {f.narrow[p]=0x3f800000;f.mask&=~(1u<<p);}
            // FADD m32 under forced FP32 rounds to float even after FLD m64: 1 + 2^-24 is a tie,
            // so only up rounds it away from 1.
            if(!fault){f.narrow[p]=(c.rc^3)==2?0x3f800001:0x3f800000;f.mask&=~(1u<<p);}
        }else if(c.bank=="mmx"){
            if(conversion)enter_mmx_expected(f);
            f.mmx[2]=f.mmx[edge?3:5];
            if(edge)f.tag.fill(X87::TAG_empty);
        }
        if(dirty){
            // The operation retires either way; the load after it faults or loads EAX.
            expected_sse(s,a,b,memory,eax,flags,csr,c.rc);
            if(!fault)eax=b[0];
            // ECX-3 before the load is an earlier instruction's flag result still pending there
            // (its borrow inverted on the host): ECX is 1 or 2, so CF SF AF, and PF for
            // 0xffffffff. The handler sees it in EFLAGS (the load's recovery recipe).
            flags=edge?0x93u:0x97u;
        }else if(!fault){
            if(conversion)expected_conversion(s,a,f,csr,c.rc,rare);
            else if(rare) {
                expected_sse(s,a,b,memory,eax,flags,csr,c.rc);
                a[s.immediate]=0x7fc12345;
            }
            else expected_sse(s,a,b,memory,eax,flags,csr,c.rc);
        }else if(scenario=="xm") {
            csr|=32;
            // Intel 1999 SDM Vol.2, CVTPI2PS comments (3-122): for a register
            // source the x87->MMX transition precedes the SIMD numeric fault.
            // Memory-source CVTPI2PS never makes that transition.
            if(conversion && s.op==0x2a && !s.memory)enter_mmx_expected(f);
        }
        if(c.bank=="mmx"&&!fault){if(conversion)enter_mmx_expected(f);f.mmx[4]=f.mmx[2];f.tag.fill(X87::TAG_valid);}
        // Each independent instruction fixture needs its own event deadline.
        // Do not depend on a 44.1 kHz audio event or carry the prior fixture's
        // instruction overshoot into this freshly seeded architectural state.
        pc.scheduler.clear();
        pc.scheduler.cycles_left_to_run = 0;
        pc.scheduler.only_add_abs(pc.clock.master_cycles + 200000, 0, nullptr,
            [](void *, u64, u64, u32) {}, nullptr);
        pc.scheduler.run_for_cycles<false, scheduler_execution::bus_cpu_split>(200000);
        pc.cpu.visit([&](auto &cpu){
            const auto d=cpu.native_debug();const auto &live=cpu.fpu;
            const bool graph=X86::cfg_sse_installed(cpu,entry,entry+c.offsets[which],!c.ci);c.graphs+=repeat!=0&&graph;
            bool xmm=true;for(u32 n=0;n<8;++n)for(u32 lane=0;lane<4;++lane)
                xmm&=cpu.xmm[n].lane[lane]==(n==0?a[lane]:n==1?b[lane]:0xabc00000+n*16+lane);
            const bool fp=live.top==f.top && live.sw==f.sw && live.cw==f.cw &&
                live.native_wide_mask==f.mask && live.mmx_raw_mask==f.raw &&
                !std::memcmp(live.tag,f.tag.data(),8) && !std::memcmp(live.st_f,f.narrow.data(),32) &&
                !std::memcmp(live.st_d,f.wide.data(),64) && !std::memcmp(live.mmx,f.mmx.data(),64);
            const bool state=fp && xmm && cpu.mxcsr==csr && cpu.regs.EAX==eax &&
                cpu.regs.EBX==fpdata && cpu.regs.ECX==(edge?1u:2u) && cpu.regs.EDX==edge &&
                cpu.regs.ESI==source && cpu.regs.EDI==destination &&
                (cpu.regs.F.pack()&0xffff)==flags &&
                cpu.regs.ESP==stack+4096-(fault?(vector==19?12:16):0) &&
                cpu.regs.EBP==(fault?0xfeedfaceu:flags) &&
                (!fault || (get32(pc,stack+0xff4)==entry+c.fault_offsets[which] &&
                    (vector!=14 || (cpu.regs.CR2==0x81000 &&
                        get32(pc,stack+0xff0)==(scenario=="store-fault"?6u:4u))) &&
                    (vector!=13 || get32(pc,stack+0xff0)==0))) &&
                get32(pc,done)==(fault?3u:(flags&0x40)?2u:1u) && get32(pc,done+4)==vector &&
                !std::memcmp(pc.ram_at(output),memory.data(),16) &&
                (!fault || scenario!="store-fault" || !std::memcmp(pc.ram_at(0x80ff8),sentinel.data(),8)) &&
                cpu.native_state_mask==cpu.native_mask_expected();
            // The previous case promoted a cell that kept exiting: its family's artifact retired,
            // and this case's cold rebind compiles it again with the cell's exact arm, so this
            // case runs as a first compile's does (exactly, but not yet as the installed graph).
            const bool cold=promotions_before>previous_promotions;
            previous_promotions=promotions_before;
            const bool native=(!repeat||graph||cold) && (c.ci?d.compiles==0&&d.entries_native==0:
                // Cold CI may install code without re-entering before the
                // deadline. Every warmed fixture must actually execute native.
                (!repeat || cold || d.entries_native>entries_before) && d.ccall_cells==0 && d.p6_helper_cells==0 &&
                // Architectural EL1 #PF recovery goes directly to the guest handler. Otherwise
                // only a cell outside its fast path's contract resumes in CI (its cold exit).
                (cold || (trigger && vector!=14 ? d.indexed_ci_resumes>resumes_before :
                    d.indexed_ci_resumes-resumes_before==d.sse_cold_exits-cold_before)));
            ++c.cases;
            if(!(state&&native) && c.failures++<12) {
                std::printf("DETAIL rawcase=%u gr=%x/%x/%x/%x/%x/%x/%x/%x out=%08x nsm=%llx/%llx\n",raw_case,
                    cpu.regs.EAX,cpu.regs.EBX,cpu.regs.ECX,cpu.regs.EDX,cpu.regs.ESI,cpu.regs.EDI,cpu.regs.EBP,cpu.regs.ESP,get32(pc,output),
                    (unsigned long long)cpu.native_state_mask,(unsigned long long)cpu.native_mask_expected());
                std::printf("FAIL bank=%s scenario=%s op=%02x scalar=%u mem=%u imm=%u top=%u edge=%u repeat=%u state=%u graph=%u xmm=%u fp=%u csr=%x/%x eax=%x/%x flags=%x/%x done=%u vec=%u fault-ip=%x/%x resumes=%llu/%llu\n",
                    c.bank.c_str(),c.scenario.c_str(),s.op,s.scalar,s.memory,s.immediate,top,edge,repeat,state,graph,xmm,fp,cpu.mxcsr,csr,cpu.regs.EAX,eax,cpu.regs.F.pack(),flags,get32(pc,done),get32(pc,done+4),get32(pc,stack+0xff4),entry+c.fault_offsets[which],
                    (unsigned long long)resumes_before,(unsigned long long)d.indexed_ci_resumes);
            }
        });
    }
    return c.failures?1:0;
}

int run(bool ci,const std::string &bank,const std::string &scenario,u32 rc,bool dynamic){
    X87::core::default_native_precision=X87::core::NATIVE_FP32;
    X87::core::default_note_publication=X87::core::NOTE_NONE;
    system_config cfg{};
    if(dynamic)cfg.pc_realtime_clock={100,500};
    cfg.pc_execution.native = !ci;
    cfg.pc_execution.asynchronous = false;
    cfg.pc_execution.hot_threshold = 0;
    cfg.pc_execution.duration_divisor = 2200;
    cfg.pc_cpu=i32(PC::cpu_kind::pentium3);cfg.pc_bios=1;cfg.pc_ram_mb=16;cfg.pc_cpu_mhz=400;
    auto *machine=new PC::core(cfg);auto &pc=*machine;pc.reset();pc.scheduler.run.func[1]=pc.scheduler.run.func[0];
    if(!pc.host_mmu_enabled||!el1::install_pc_memory())return 4;
    put32(pc,pd,pt|7);for(u32 n=0;n<1024;++n)put32(pc,pt+n*4,(n<<12)|0x67);
    put32(pc,pt+0x81*4,0);
    const u64 descriptor=0x00cffa000000ffffull;std::memcpy(pc.ram_at(0x4000+24),&descriptor,8);
    for(u32 vector:{6u,7u,13u,14u,19u}){
        const u32 handler=0x8000+vector*32;
        const u64 gate=u64(handler)|(u64{0x1b}<<16)|(u64{0xef}<<40);
        std::memcpy(pc.ram_at(0x5000+vector*8),&gate,8);
        program p;p.marker(3);p.emit({0xc7,0x05});p.imm(done+4);p.imm(vector);p.emit({0xeb,0xfe});
        std::memcpy(pc.ram_at(handler),p.bytes.data(),p.bytes.size());
    }
    const u64 one=0x3ff0000000000000ull;std::memcpy(pc.ram_at(fpdata),&one,8);
    put32(pc,fpdata+8,0x3f800000);put32(pc,fpdata+12,0x33800000);
    context c{&pc,ci,bank,scenario,rc,specifications(scenario)};
    for(u32 which=0;which<c.specs.size();++which){
        program p;p.emit({0x85,0xd2});auto arm=p.branch(4);
        p.emit({0xb9});p.imm(1);
        if(bank=="x87")p.emit({0xdd,0x03});
        if(bank=="mmx")p.emit({0x0f,0x6f,0xd3,0x0f,0x77});
        auto join=p.branch(0xff);p.bind(arm);p.emit({0xb9});p.imm(2);
        if(bank=="x87")p.emit({0xd9,0x43,0x08});
        if(bank=="mmx")p.emit({0x0f,0x6f,0xd5});
        p.bind(join);p.emit({0x39,0xc9,0xf9});
        // The faulting load's flags are an earlier instruction's result: CMP's is still pending in
        // PSTATE there; SUB to memory read its own out at its faultable store and committed it.
        if(scenario=="dirty-fault"&&!(which&1))p.emit({0x83,0xf9,0x03}); // CMP ECX, 3
        if(scenario=="dirty-fault"&&(which&1))
            p.emit({0x51,0x83,0x2c,0x24,0x03,0x8d,0x64,0x24,0x04}); // PUSH ECX; SUB [ESP],3; LEA ESP,[ESP+4]
        c.offsets.push_back(p.bytes.size());
        operation(p,c.specs[which]);
        c.fault_offsets.push_back(scenario=="dirty-fault"?u32(p.bytes.size()):c.offsets.back());
        if(scenario=="dirty-fault")p.emit({0x8b,0x06}); // MOV EAX, [ESI]
        if(bank=="x87")p.emit({0xd8,0x43,0x0c});
        if(bank=="mmx")p.emit({0x0f,0x6f,0xe2});
        p.emit({0x9c,0x5d});auto unequal=p.branch(5);p.marker(2);auto end=p.branch(0xff);
        p.bind(unequal);p.marker(1);p.bind(end);p.emit({0xeb,0xfe});
        if(p.bytes.size()>256)std::abort();
        std::memcpy(pc.ram_at(code+which*256),p.bytes.data(),p.bytes.size());
    }
    const std::vector<std::vector<u8>> rejected={
        {0xf2,0x0f,0x58,0xc1},{0x66,0x0f,0x58,0xc1},{0xf3,0x0f,0x2e,0xc1},
        {0xf3,0x0f,0x54,0xc1},{0xf3,0x0f,0x28,0xc1},{0x67,0x0f,0x10,0x00},
        {0x0f,0xae,0x06},{0x0f,0xae,0x0e}, // FX images
        {0xf0,0x0f,0x58,0xc1},{0x0f,0x50,0x06},{0x0f,0x2b,0xc1},
        {0x0f,0x13,0xc1},{0x0f,0x18,0xc0},{0xf3,0x0f,0xae,0xf8}};
    c.rejected=rejected.size();
    for(u32 n=0;n<rejected.size();++n){
        program p;p.emit({0x85,0xd2,0x74,0x07,0xb9,1,0,0,0,0xeb,5,0xb9,2,0,0,0});
        p.bytes.insert(p.bytes.end(),rejected[n].begin(),rejected[n].end());p.marker(1);p.emit({0xeb,0xfe});
        std::memcpy(pc.ram_at(0x20000+n*256),p.bytes.data(),p.bytes.size());
    }
    pc.cpu.visit([&](auto &cpu){
        cpu.set_x87_mode(2);cpu.regs=X86::REGS{};cpu.regs.CR3=pd;cpu.regs.CR0=0x80000001;cpu.regs.CR4=0x600;
        cpu.regs.GDTR.base=0x4000;cpu.regs.GDTR.limit=0x3f;cpu.regs.IDTR.base=0x5000;cpu.regs.IDTR.limit=0x7ff;
        cpu.regs.CS=0x1b;cpu.regs.SS=cpu.regs.DS=cpu.regs.ES=cpu.regs.FS=cpu.regs.GS=0x23;
        for(u32 n=0;n<6;++n){auto &d=cpu.segd[n];d.base=0;d.limit=0xffffffff;d.db=d.wr=d.valid=d.flat=d.flat_write=true;d.pl=3;}
        cpu.native_mask_refresh();
    });
    X86::host_mmu::flush();const int status=el1::enter(payload,&c);
    std::printf("CFG SSE tier=%s bank=%s scenario=%s rc=%u forms=%zu cases=%u graphs=%u failures=%u\n",ci?"ci":"native",bank.c_str(),scenario.c_str(),rc,c.specs.size(),c.cases,c.graphs,c.failures);
    const bool shutdown=el1::shutdown();el1::remove_pc_memory();delete machine;return status||!shutdown?1:0;
}
}

int main(int argc,char **argv){
    const bool dynamic=argc==6&&std::string_view(argv[5])=="--dynamic";
    if(argc!=5&&!dynamic)return 2;const std::string tier=argv[1],bank=argv[2],scenario=argv[3];const u32 rc=std::atoi(argv[4]);
    if((tier!="ci"&&tier!="native")||(bank!="pure"&&bank!="x87"&&bank!="mmx")||rc>3)return 2;
    if(!scenario.starts_with("convert")&&scenario!="normal"&&scenario!="rare"&&scenario!="xm"&&scenario!="mxcsr"&&scenario!="align"&&scenario!="load-fault"&&scenario!="store-fault"&&scenario!="dirty-fault")return 2;
    if(!el1::prepare_pc_memory())return 3;int result=1;
    std::thread worker([&]{result=run(tier=="ci",bank,scenario,rc,dynamic);});worker.join();return result;
}
