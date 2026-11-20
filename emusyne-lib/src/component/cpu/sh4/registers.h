#pragma once
#include "helpers/int.h"

namespace SH4 {

struct FV_t {
    f32 a{}, b{}, c{}, d{};
};

struct mtx {
    f32 xf0{}, xf1{}, xf2{}, xf3{};
    f32 xf4{}, xf5{}, xf6{}, xf7{};
    f32 xf8{}, xf9{}, xf10{}, xf11{};
    f32 xf12{}, xf13{}, xf14{}, xf15{};
};

union regs_SR {
    struct {
        u32 T : 1; // 0. True/false or carry/borrow flag
        u32 S : 1; // 1. Saturation for MAC instruction
        u32 _ : 2; // 2-3
        u32 IMASK : 4; // 4-7 interrupt mask bits
        u32 Q : 1; // 8 Used in DIV instructions
        u32 M : 1; // 9 Used in DIV instructions
        u32 _2 : 5; // 10-14
        u32 FD : 1; // 15. FPU disab le
        u32 _3 : 12; // 16-27
        u32 BL : 1; // 28. Exception/interrupt
        u32 RB : 1; // 29. Register bank select!
        u32 MD : 1; // 30. 1= privileged mode
        u32 _4 : 1;
    };
    u32 u;
};
union regs_FPSCR {
    struct {
        u32 RM : 2; // 0-1. Rounding mode. 0=Nearest{}, 1=Zero{}, 2=Reserved{}, 3=Reserved
        u32 Flag : 5; // 2-6. exception flag              None{}, Invalid Op(V){}, /0(Z){}, Overflow(O){}, Underflow(U){}, Inexact(I)
        u32 Enable : 5; // 7-11. exception enable
        u32 Cause : 6; // 12-17. exception cause
        u32 DN : 1; // 18. Denormalization mode. 0 = do it{}, 1 = treat it as 0
        u32 PR : 1; // 19. Precision mode. 0 = single precision{}, 1 = double
        u32 SZ : 1; // 20. Size-transfer mode. 0=FMOV is 32-bit{}, 1=FMOV is 64-bit
        u32 FR : 1; // 21. Register bank select
        u32 _ : 10;
    };
    u32 u{};
};

struct REGS {
    void SR_set(u32 val);
    u32 SR_get();
    void FPSCR_set(u32 val);
    void FPSCR_bankswitch();
    void FPSCR_update(u32 old_RM, u32 old_DN);
    [[nodiscard]] u32 FPSCR_get() const;
    u32 R[16]{};
    u32 R_[8]{};

    u32 GBR{};
    regs_SR SR{};

    u32 SSR{};
    u32 SPC{};
    u32 VBR{};
    u32 SGR{};
    u32 DBR{};

    u32 MACL{};
    u32 MACH{};
    u32 PR{};
    u32 PC{};
    regs_FPSCR FPSCR{};
    union {
        f32 f;
        u32 u{};
    } FPUL{};

    union {
        u32 U32[16];
        u64 U64[8]{};
        f32 FP32[16];
        f64 FP64[8];
        FV_t FV[4];
        mtx MTX;
    } fb[3]{};

    u32 QACR[2]{}; // 0xFF000038 + 3C

        union {
            struct {
                u32 asid : 8;
                u32 : 2;
                u32 vpn : 22;
            };
            u32 u{};
        } PTEH;
        union { // PTEL
            struct {
                u32 wt : 1;
                u32 sh : 1;
                u32 d : 1;
                u32 c : 1;
                u32 sz_a : 1;
                u32 pr : 2;
                u32 sz_b : 1;
                u32 v : 1;
                u32 : 1;
                u32 ppn : 19;
            };
            u32 u{};
        } PTEL;
        u32 TTB{}; // 0xFF000008
        u32 TEA{}; // 0xFF00000C
        union {
            struct {
                u32 at : 1;
                u32 : 1;
                u32 ti : 1;
                u32 : 5;
                u32 sv : 1;
                u32 sqmd : 1;
                u32 urc : 6;
                u32 : 2;
                u32 urb : 6;
                u32 : 2;
                u32 lrui : 6;
            };
            u32 u{};
        } MMUCR; // 0xFF000010
        u32 CCN_BASRA{}; // 0xFF000014
        u32 CCN_BASRB{}; // 0xFF000018
        union {
            struct {
                u32 OCE : 1;
                u32 WT : 1;
                u32 CB : 1;
                u32 OCI : 1;
                u32 : 1;
                u32 ORA : 1;
                u32 : 1;
                u32 OIX : 1;
                u32 ICE : 1;
                u32 : 2;
                u32 ICI : 1;
                u32 : 3;
                u32 IIX : 1;
            };
            u32 u{};
        } CCR; // 0xFF00001C
        u32 EXPEVT{}; // 0xFF000020
        u32 TRAPA{}; // 0xFF000024
        u32 INTEVT{}; // 0xFF000028
        union {
            struct {
                u32 sa : 3;
                u32 tc : 1;
            };
            u32 u{};
        } PTEA; // 0xFF000034
        u32 PMCTR1_CTRL{}; // 0xFF000084
        u32 PMCTR2_CTRL{}; // 0xFF000088
        u64 pmctr_base[2]{};
        u32 PMCTR1H{}; // 0xFF100004
        u32 PMCTR1L{}; // 0xFF100008
        u32 PMCTR2H{}; // 0xFF10000C
        u32 PMCTR2L{}; // 0xFF100010
        u32 UBC_BARA{}; // 0xFF200000
        u32 UBC_BAMRA{}; // 0xFF200004
        u32 UBC_BBRA{}; // 0xFF200008
        u32 UBC_BARB{}; // 0xFF20000C
        u32 UBC_BAMRB{}; // 0xFF200010
        u32 UBC_BBRB{}; // 0xFF200014
        u32 UBC_BRCR{}; // 0xFF200020
        u32 BSCR{}; // 0xFF800000
        u32 BCR2{}; // 0xFF800004
        u32 WCR1{}; // 0xFF800008
        u32 WCR2{}; // 0xFF80000C
        u32 WCR3{}; // 0xFF800010
        u32 MCR{}; // 0xFF800014
        u32 PCR{}; // 0xFF800018
        u32 RTCSR{}; // 0xFF80001C
        u32 RTCOR{}; // 0xFF800024
        u32 RFCR{}; // 0xFF800028
        u32 PCTRA{}; // 0xFF80002C
        u32 PDTRA{}; // 0xFF800030
        u32 PCTRB{}; // 0xFF800040
        u32 PDTRB{}; // 0xFF800044
        u32 GPIOIC{}; // 0xFF800048
        u32 SDMR{}; // 0xFF940190
        u32 CPG_FRQCR{0x08}; // 0xFFC00000
        u32 STBCR{}; // 0xFFC00004
        u32 CPG_WTCNT{}; // 0xFFC00008
        union {
            struct {
                u32 CKS : 3;
                u32 IOVF : 1;
                u32 WOVF : 1;
                u32 RSTS : 1;
                u32 WT_IT : 1;
                u32 TME : 1;
            };
            u32 u{};
        } CPG_WTCSR; // 0xFFC0000C
        u32 CPG_STBCR2{}; // 0xFFC00010
        u32 RDAYAR{}; // 0xFFC80030
        u32 RMONAR{}; // 0xFFC80034
        union {
            struct {
                u32 AF : 1;
                u32 : 6;
                u32 CF : 1;
            };
            u32 u{};
        } RCR1; // 0xFFC80038
        union {
            struct {
                u32 : 7;
                u32 PEF : 1;
            };
            u32 u{};
        } RCR2; // 0xFFC80040
        union {
            struct {
                u16 : 7;
                u16 IRLM : 1;
                u16 NMIE : 1;
                u16 NMIB : 1;
                u16 : 4;
                u16 MAI : 1;
                u16 NMIL : 1;
            };
            u16 u{};
        } ICR; // 0xFFD00000
        union {
            struct {
                u16 RTC : 4;
                u16 TMU2 : 4;
                u16 TMU1 : 4;
                u16 TMU0 : 4;
            };
            u16 u{};
        } IPRA; // 0xFFD00004
        union {
            struct {
                u16 : 4;
                u16 SCI1 : 4;
                u16 REF : 4;
                u16 WDT : 4;
            };
            u16 u{};
        } IPRB; // 0xFFD00008
        union {
            struct {
                u32 UDI : 4;
                u32 SCIF : 4;
                u32 DMAC : 4;
                u32 GPIO : 4;
            };
            u32 u{};
        } IPRC; // 0xFFD0000C
        u32 SCIF_SCSMR2{}; // 0xFFE80000
        u32 SCIF_SCBRR2{}; // 0xFFE80004
        u32 SCIF_SCSCR2{}; // 0xFFE80008
        u32 SCIF_SCFTDR2{}; // 0xFFE8000C
        u32 SCIF_SCFSR2{}; // 0xFFE80010
        u32 SCIF_SCFRDR2{}; // 0xFFE80014
        u32 SCIF_SCFCR2{}; // 0xFFE80018
        u32 SCIF_SCFDR2{}; // 0xFFE8001C
        u32 SCIF_SCSPTR2{}; // 0xFFE80020
        u32 SCIF_SCLSR2{}; // 0xFFE80024
private:
    void swap_register_banks();
};



} // namespace SH4
