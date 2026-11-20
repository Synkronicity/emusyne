#include "component/cpu/x86/x86_disassembler.h"
#include "helpers/jsm_string.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

static uint64_t checks{}, failures{};

namespace {

// Sparse guest memory, keyed by linear address; unwritten bytes read as zero.
struct guest_memory {
    std::map<u32, u8> bytes;

    void put(u32 linear, const char *hex)
    {
        for (const char *p = hex; *p;) {
            if (*p == ' ') {
                p++;
                continue;
            }
            const char pair[3] = {p[0], p[1], 0};
            bytes[linear++] = static_cast<u8>(strtoul(pair, nullptr, 16));
            p += 2;
        }
    }
};

u32 read_byte(void *ptr, u32 linear)
{
    const auto &memory = static_cast<guest_memory *>(ptr)->bytes;
    const auto it = memory.find(linear);
    return it == memory.end() ? 0 : it->second;
}

std::string collapse_spaces(const char *s)
{
    std::string out;
    for (; *s; s++)
        if (*s != ' ' || (!out.empty() && out.back() != ' ')) out += *s;
    return out;
}

u32 hex_length(const char *hex)
{
    u32 digits = 0;
    for (; *hex; hex++) digits += *hex != ' ';
    return digits / 2;
}

// Disassembles hex at CS:EIP and checks the text (runs of spaces collapsed) and the length, which
// defaults to every byte given.
void expect(const X86::dasm_mode &mode, u32 eip, const char *hex, const char *text, u32 length = 0)
{
    guest_memory memory;
    memory.put(mode.cs_base + eip, hex);
    jsm_debug_read_trace rt{};
    rt.ptr = &memory;
    rt.read_trace = &read_byte;
    jsm_string out(128);
    u32 next = eip;
    const u32 got = X86::disassemble(next, mode, rt, out);
    const std::string actual = collapse_spaces(out.ptr);
    if (!length) length = hex_length(hex);
    const u32 wrapped = mode.code32 ? eip + length : static_cast<u16>(eip + length);
    ++checks;
    if (actual != text || got != length || next != wrapped) {
        if (failures++ < 40)
            std::fprintf(stderr, "%s: got \"%s\" (%u bytes), want \"%s\" (%u bytes)\n",
                         hex, actual.c_str(), got, text, length);
    }
}

void protected_mode_32()
{
    X86::dasm_mode m{};
    // integer core, ModR/M and SIB addressing
    expect(m, 0, "55", "push ebp");
    expect(m, 0, "83 ec 10", "sub esp, 0x10");
    expect(m, 0, "83 e4 f0", "and esp, 0xfffffff0");
    expect(m, 0, "8b 45 08", "mov eax, dword ptr [ebp+0x8]");
    expect(m, 0, "8b 45 f8", "mov eax, dword ptr [ebp-0x8]");
    expect(m, 0, "8b 4c 8d 10", "mov ecx, dword ptr [ebp+ecx*4+0x10]");
    expect(m, 0, "8b 04 85 00 10 40 00", "mov eax, dword ptr [eax*4+0x401000]");
    expect(m, 0, "8b 04 25 00 10 40 00", "mov eax, dword ptr [0x00401000]");
    expect(m, 0, "8b 0d 00 10 40 00", "mov ecx, dword ptr [0x00401000]");
    expect(m, 0, "8d 04 09", "lea eax, [ecx+ecx]");
    expect(m, 0, "64 a1 18 00 00 00", "mov eax, dword ptr fs:[0x00000018]");
    expect(m, 0, "c7 05 00 10 40 00 01 00 00 00", "mov dword ptr [0x00401000], 0x1");
    expect(m, 0, "66 c7 00 34 12", "mov word ptr [eax], 0x1234");
    expect(m, 0, "69 c1 00 01 00 00", "imul eax, ecx, 0x100");
    expect(m, 0, "0f b6 c0", "movzx eax, al");
    expect(m, 0, "0f bf 06", "movsx eax, word ptr [esi]");
    expect(m, 0, "0f a4 c2 04", "shld edx, eax, 0x4");
    expect(m, 0, "0f ba e0 1f", "bt eax, 0x1f");
    expect(m, 0, "0f c8", "bswap eax");
    expect(m, 0, "0f 44 c1", "cmove eax, ecx");
    expect(m, 0, "0f 95 c0", "setne al");
    expect(m, 0, "f0 0f b1 0a", "lock cmpxchg dword ptr [edx], ecx");
    expect(m, 0, "f0 0f c7 0e", "lock cmpxchg8b qword ptr [esi]");
    expect(m, 0, "86 e0", "xchg al, ah");
    expect(m, 0, "91", "xchg ecx, eax");
    expect(m, 0, "d1 e0", "shl eax, 1");
    expect(m, 0, "c1 f8 1f", "sar eax, 0x1f");
    expect(m, 0, "f7 f1", "div ecx");
    expect(m, 0, "d4 0a", "aam");
    expect(m, 0, "d5 07", "aad 0x7");

    // control transfers: targets are EIP-relative and absolute in the output
    expect(m, 0x401000, "e8 fb ff ff ff", "call 0x00401000");
    expect(m, 0x401000, "eb fe", "jmp 0x00401000");
    expect(m, 0x401000, "0f 84 00 00 00 00", "je 0x00401006");
    expect(m, 0x401000, "e3 fe", "jecxz 0x00401000");
    expect(m, 0x401000, "66 e8 00 00", "call 0x1004");
    expect(m, 0, "ff 15 00 10 40 00", "call dword ptr [0x00401000]");
    expect(m, 0, "ff e0", "jmp eax");
    expect(m, 0, "ff 2d 00 10 00 00", "jmp far fword ptr [0x00001000]");
    expect(m, 0, "ea 00 10 40 00 08 00", "jmp far 0x0008:0x00401000");
    expect(m, 0, "9a 00 10 40 00 08 00", "call far 0x0008:0x00401000");
    expect(m, 0, "c2 08 00", "ret 0x8");
    expect(m, 0, "cb", "retf");
    expect(m, 0, "cf", "iretd");
    expect(m, 0, "cc", "int3");
    expect(m, 0, "cd 21", "int 0x21");
    expect(m, 0, "f1", "int1");

    // string instructions: short forms unless an override needs the operands
    expect(m, 0, "f3 a5", "rep movsd");
    expect(m, 0, "f3 a6", "repe cmpsb");
    expect(m, 0, "f2 ae", "repne scasb");
    expect(m, 0, "66 ad", "lodsw");
    expect(m, 0, "2e a5", "movs dword ptr es:[edi], dword ptr cs:[esi]");
    expect(m, 0, "67 a4", "movs byte ptr es:[di], byte ptr [si]");
    expect(m, 0, "f3 67 ab", "rep stos dword ptr es:[di], eax");
    expect(m, 0, "64 aa", "fs stosb");
    expect(m, 0, "d7", "xlatb");
    expect(m, 0, "26 d7", "xlat byte ptr es:[ebx]");

    // system
    expect(m, 0, "0f 20 c0", "mov eax, cr0");
    expect(m, 0, "0f 22 d8", "mov cr3, eax");
    expect(m, 0, "0f 20 00", "mov eax, cr0"); // mod is ignored
    expect(m, 0, "0f 23 f8", "mov dr7, eax");
    expect(m, 0, "0f 26 f0", "mov tr6, eax");
    expect(m, 0, "0f 01 10", "lgdt fword ptr [eax]");
    expect(m, 0, "0f 01 3f", "invlpg byte ptr [edi]");
    expect(m, 0, "0f 01 e0", "smsw eax");
    expect(m, 0, "0f 00 d8", "ltr ax");
    expect(m, 0, "0f 02 c1", "lar eax, ecx");
    expect(m, 0, "8c d8", "mov eax, ds");
    expect(m, 0, "8c 18", "mov word ptr [eax], ds");
    expect(m, 0, "8e d8", "mov ds, eax");
    expect(m, 0, "66 8e d8", "mov ds, ax");
    expect(m, 0, "0f 31", "rdtsc");
    expect(m, 0, "0f a2", "cpuid");
    expect(m, 0, "0f 34", "sysenter");
    expect(m, 0, "0f 01 c8", "monitor");

    // x87
    expect(m, 0, "d9 e8", "fld1");
    expect(m, 0, "dd 1c 24", "fstp qword ptr [esp]");
    expect(m, 0, "db 2d 00 10 40 00", "fld tbyte ptr [0x00401000]");
    expect(m, 0, "df 2e", "fild qword ptr [esi]");
    expect(m, 0, "d9 7d fe", "fnstcw word ptr [ebp-0x2]");
    expect(m, 0, "d9 30", "fnstenv [eax]");
    expect(m, 0, "d8 c1", "fadd st(0), st(1)");
    expect(m, 0, "dc c1", "fadd st(1), st(0)");
    expect(m, 0, "dc e9", "fsub st(1), st(0)");
    expect(m, 0, "dc e1", "fsubr st(1), st(0)");
    expect(m, 0, "de c1", "faddp st(1), st(0)");
    expect(m, 0, "de f9", "fdivp st(1), st(0)");
    expect(m, 0, "d9 c9", "fxch st(1)");
    expect(m, 0, "df e0", "fnstsw ax");
    expect(m, 0, "da e9", "fucompp");
    expect(m, 0, "db f1", "fcomi st(0), st(1)");
    expect(m, 0, "da c1", "fcmovb st(0), st(1)");
    expect(m, 0, "db e3", "fninit");
    expect(m, 0, "9b", "fwait");
    expect(m, 0, "d9 d9", "fstp st(1)"); // undocumented duplicate encoding
    expect(m, 0, "df 0e", "fisttp word ptr [esi]");

    // MMX, SSE, SSE2, SSE3
    expect(m, 0, "0f 6f c1", "movq mm0, mm1");
    expect(m, 0, "0f fc 07", "paddb mm0, qword ptr [edi]");
    expect(m, 0, "0f 60 01", "punpcklbw mm0, dword ptr [ecx]");
    expect(m, 0, "0f 7e c0", "movd eax, mm0");
    expect(m, 0, "0f 71 d0 02", "psrlw mm0, 0x2");
    expect(m, 0, "0f 77", "emms");
    expect(m, 0, "0f 28 c1", "movaps xmm0, xmm1");
    expect(m, 0, "f3 0f 10 01", "movss xmm0, dword ptr [ecx]");
    expect(m, 0, "0f 12 c1", "movhlps xmm0, xmm1");
    expect(m, 0, "0f 12 01", "movlps xmm0, qword ptr [ecx]");
    expect(m, 0, "0f c2 c1 01", "cmpltps xmm0, xmm1");
    expect(m, 0, "0f c2 c1 09", "cmpps xmm0, xmm1, 0x9");
    expect(m, 0, "0f c6 c1 1b", "shufps xmm0, xmm1, 0x1b");
    expect(m, 0, "f3 0f 2d c1", "cvtss2si eax, xmm1");
    expect(m, 0, "0f c4 c0 01", "pinsrw mm0, eax, 0x1");
    expect(m, 0, "0f ae f8", "sfence");
    expect(m, 0, "0f ae 1c 24", "stmxcsr dword ptr [esp]");
    expect(m, 0, "0f 18 06", "prefetchnta byte ptr [esi]");
    expect(m, 0, "66 0f 6f c1", "movdqa xmm0, xmm1");
    expect(m, 0, "f2 0f 58 c1", "addsd xmm0, xmm1");
    expect(m, 0, "66 0f 73 d8 08", "psrldq xmm0, 0x8");
    expect(m, 0, "f2 0f 7c c1", "haddps xmm0, xmm1");

    // hints, prefixes the text would otherwise hide, and emusyne's host call
    expect(m, 0, "90", "nop");
    expect(m, 0, "f3 90", "pause");
    expect(m, 0, "0f 1f 40 00", "nop dword ptr [eax]");
    expect(m, 0, "66 90", "o16 nop");
    expect(m, 0, "66 c3", "o16 ret");
    expect(m, 0, "66 6a 01", "o16 push 0x1");
    expect(m, 0, "67 e2 fe", "a16 loop 0x00000001");
    expect(m, 0, "2e 74 fe", "cs je 0x00000001");
    expect(m, 0, "f3 c3", "rep ret");
    expect(m, 0, "0f ff 80", "hypercall 0x80");

    // undocumented duplicates that IA-32 parts execute
    expect(m, 0, "d0 f0", "sal al, 1");
    expect(m, 0, "f6 c8 01", "test al, 0x1");
    expect(m, 0, "82 c0 01", "add al, 0x1");
    expect(m, 0, "d6", "salc");

    // no instruction; the length covers what was read
    expect(m, 0, "0f 0b", "ud2");
    expect(m, 0, "c4 c0", "(bad)");
    expect(m, 0, "8d c0", "(bad)");
    expect(m, 0, "ff ff", "(bad)");
    expect(m, 0, "0f 04", "(bad)");
    expect(m, 0, "66 0f 77", "(bad)");
    expect(m, 0, "26 26 26 26 26 26 26 26 26 26 26 26 26 26 26", "(bad)");
    expect(m, 0, "26 26 26 26 26 26 26 26 26 26 26 26 26 81 05 00 00 00 00 00 00 00 00", "(bad)");
}

void real_mode_16()
{
    X86::dasm_mode m{};
    m.code32 = false;
    m.cs_base = 0xF0000;
    expect(m, 0x100, "b8 34 12", "mov ax, 0x1234");
    expect(m, 0x100, "8b 47 02", "mov ax, word ptr [bx+0x2]");
    expect(m, 0x100, "8b 46 fe", "mov ax, word ptr [bp-0x2]");
    expect(m, 0x100, "8b 0e 34 12", "mov cx, word ptr [0x1234]");
    expect(m, 0x100, "26 8b 00", "mov ax, word ptr es:[bx+si]");
    expect(m, 0x100, "66 b8 78 56 34 12", "mov eax, 0x12345678");
    expect(m, 0x100, "67 8b 03", "mov ax, word ptr [ebx]");
    expect(m, 0x100, "e9 fd ff", "jmp 0x0100");
    expect(m, 0x100, "ff 1e 34 12", "call far dword ptr [0x1234]");
    expect(m, 0x100, "ea 5b e0 00 f0", "jmp far 0xf000:0xe05b");
    expect(m, 0x100, "60", "pusha");
    expect(m, 0x100, "66 60", "pushad");
    expect(m, 0x100, "98", "cbw");
    expect(m, 0x100, "66 98", "cwde");
    expect(m, 0x100, "e3 fe", "jcxz 0x0100");
    expect(m, 0x100, "67 e3 fe", "jecxz 0x0101");
    expect(m, 0x100, "66 0f 58 c1", "addpd xmm0, xmm1");
    // offsets wrap inside the segment: this MOV's immediate is read from CS:0000
    guest_memory memory;
    memory.put(m.cs_base + 0xFFFF, "b8");
    memory.put(m.cs_base, "34 12");
    jsm_debug_read_trace rt{};
    rt.ptr = &memory;
    rt.read_trace = &read_byte;
    jsm_string out(128);
    u32 eip = 0xFFFF;
    const u32 length = X86::disassemble(eip, m, rt, out);
    ++checks;
    if (length != 3 || eip != 2 || collapse_spaces(out.ptr) != "mov ax, 0x1234") {
        ++failures;
        std::fprintf(stderr, "segment wrap: got \"%s\" (%u bytes), EIP %04x\n", out.ptr, length, eip);
    }
    // the debugger view's entry takes a linear address
    disassembly_entry entry;
    entry.addr = m.cs_base + 0xFFFF;
    X86::disassemble_entry(m, rt, entry);
    ++checks;
    if (entry.ins_size_bytes != 3 || collapse_spaces(entry.dasm.ptr) != "mov ax, 0x1234") {
        ++failures;
        std::fprintf(stderr, "disassemble_entry: got \"%s\" (%u bytes)\n", entry.dasm.ptr, entry.ins_size_bytes);
    }
}

void earlier_generations()
{
    X86::dasm_mode m{};
    m.code32 = false;
    m.cpu = X86::v8086;
    expect(m, 0, "0f", "pop cs");
    expect(m, 0, "60 05", "jo 0x0007");
    expect(m, 0, "66 05", "jbe 0x0007");
    expect(m, 0, "c1", "ret");
    expect(m, 0, "c8 10 00", "retf 0x10");
    expect(m, 0, "f1 90", "lock nop");
    expect(m, 0, "8c e0", "mov ax, es");
    expect(m, 0, "ff 3f", "push word ptr [bx]"); // group 5 /7 repeats PUSH
    m.cpu = X86::v80286;
    expect(m, 0, "60", "pusha");
    expect(m, 0, "63 c0", "arpl ax, ax");
    expect(m, 0, "ff 3f", "(bad)");
    expect(m, 0, "64", "(bad)");
    expect(m, 0, "0f 05", "loadall");
    expect(m, 0, "0f 07", "(bad)");
    m.cpu = X86::v80386;
    expect(m, 0, "0f 07", "loadall");
    expect(m, 0, "0f 05", "(bad)");
}

}

int main()
{
    protected_mode_32();
    real_mode_16();
    earlier_generations();
    std::printf("x86 disassembler: %llu checks, %llu failures\n",
                static_cast<unsigned long long>(checks), static_cast<unsigned long long>(failures));
    return failures ? 1 : 0;
}
