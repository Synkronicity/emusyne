#pragma once
#include "helpers/int.h"
#include "x86_backend_policy.h"

namespace X86 {

#if defined(__aarch64__) && defined(PC_CI_NATIVE_GPR_PIN)
#define X86_FLAGS_NZCV 1
#else
#define X86_FLAGS_NZCV 0
#endif

struct FLAGS_t {
#if X86_FLAGS_NZCV
    // AArch64 NZCV is N:31 Z:30 C:29 V:28
    union {
        u32 NZCV{};
        struct {
            u32 nzcv_low : 28;
            u32 OF : 1;
            u32 CF : 1;
            u32 ZF : 1;
            u32 SF : 1;
        };
    };
    union {
        u16 PA{1};
        struct {
            u8 PF;
            bool AF;
        };
    };
#else
    bool CF{};
    // PF is the even parity of this byte; architectural reset value PF=0.
    u8 PF{1};
    bool AF{};
    bool ZF{};
    bool SF{};
#endif
    bool TF{};
    bool IF{};
    bool DF{};
#if !X86_FLAGS_NZCV
    bool OF{};
#endif
    u8 IOPL{}; // 8086: reads 11; 286 real mode: 0; 386: live
    bool NT{};
    bool RF{}; // 386+
    bool VM{}; // 386+
    bool AC{}; // 486+: with CR0.AM, enables the CPL-3 alignment check (#AC)
    bool VIF{}; // 586+, VME/PVI
    bool VIP{}; // 586+
    bool ID{}; // 486+, SL-enhanced: toggleable iff CPUID exists; that is the CPUID probe
    u32 reserved{};

    [[nodiscard]] bool get_PF() const {
        u8 v = PF;
        v ^= v >> 4;
        return ((0x9669u >> (v & 0x0Fu)) & 1u) != 0;
    }

    // Reserved bit 1 always reads high.
    [[nodiscard]] u32 pack() const {
        return reserved |
               static_cast<u32>(CF) |
               0x00000002u |
               (static_cast<u32>(get_PF()) << 2) |
               (static_cast<u32>(AF) << 4) |
               (static_cast<u32>(ZF) << 6) |
               (static_cast<u32>(SF) << 7) |
               (static_cast<u32>(TF) << 8) |
               (static_cast<u32>(IF) << 9) |
               (static_cast<u32>(DF) << 10) |
               (static_cast<u32>(OF) << 11) |
               ((static_cast<u32>(IOPL) & 3u) << 12) |
               (static_cast<u32>(NT) << 14) |
               (static_cast<u32>(RF) << 16) |
               (static_cast<u32>(VM) << 17) |
               (static_cast<u32>(AC) << 18) |
               (static_cast<u32>(VIF) << 19) |
               (static_cast<u32>(VIP) << 20) |
               (static_cast<u32>(ID) << 21);
    }

    void unpack(u32 value) {
        reserved = value & 0xFFC08028u;
        CF = (value & 0x00000001u) != 0;
        PF = (value & 0x00000004u) ? 0 : 1;
        AF = value & 0x00000010u;
        ZF = (value & 0x00000040u) != 0;
        SF = (value & 0x00000080u) != 0;
        TF = value & 0x00000100u;
        IF = value & 0x00000200u;
        DF = value & 0x00000400u;
        OF = (value & 0x00000800u) != 0;
        IOPL = static_cast<u8>((value >> 12) & 3u);
        NT = value & 0x00004000u;
        RF = value & 0x00010000u;
        VM = value & 0x00020000u;
        AC = value & 0x00040000u;
        VIF = value & 0x00080000u;
        VIP = value & 0x00100000u;
        ID = value & 0x00200000u;
    }

    void update(u32 value, u32 mask) { unpack((pack() & ~mask) | (value & mask)); }

    // low-16 flags image: settable bits 0x0FD5 for 8086/286, no IOPL/NT; 0x7FD5 for 386 where
    // IOPL/NT are live. Bit1 always high; bits 12-15 high on 8086.
    [[nodiscard]] u16 getword(u16 mask, u16 fixed) const { return (pack() & mask) | fixed; }
    void setword(u16 val, u16 mask, u16 fixed) {
        unpack((pack() & 0xFFFF0000u) | (val & mask) | fixed);
    }
};

struct REGS {
    union {
        struct { u8 AL, AH; };
        u16 AX;
        u32 EAX{};
    };
    union {
        struct { u8 CL, CH; };
        u16 CX;
        u32 ECX{};
    };
    union {
        struct { u8 DL, DH; };
        u16 DX;
        u32 EDX{};
    };
    union {
        struct { u8 BL, BH; };
        u16 BX;
        u32 EBX{};
    };
    union { u16 SP; u32 ESP{}; };
    union { u16 BP; u32 EBP{}; };
    union { u16 SI; u32 ESI{}; };
    union { u16 DI; u32 EDI{}; };
    u16 CS{}, DS{}, SS{}, ES{}, FS{}, GS{};
    union { u16 IP; u32 EIP{}; };
    FLAGS_t F{};
    u32 CR0{}, CR2{}, CR3{}, CR4{}; // P5: TSD; P6: PCE; PII: OSFXSR; PIII: OSXMMEXCPT
    u32 DR0{}, DR1{}, DR2{}, DR3{}, DR6{}, DR7{}; // CR0 low word = 286 MSW
    struct { u32 base{}; u16 limit{}; } GDTR{}, IDTR{};
    struct { u16 sel{}; u32 base{}; u32 limit{}; } LDTR{}, TR{}; // system segment caches (LLDT/LTR)
};

// segment-register indexes, matches prefix-override numbering
enum segs { SEG_ES, SEG_CS, SEG_SS, SEG_DS, SEG_FS, SEG_GS };

} // namespace X86
