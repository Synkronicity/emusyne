#pragma once

#include "helpers/int.h"

namespace SH4 {
struct ins_t;
struct core;

#if !defined(__clang__) || defined(__apple_build_version__) || (__clang_major__ < 21)
  #if !defined(EMUSYNE_ALLOW_SLOW_COMPILER)
    #error "emusyne requires upstream Clang >= 21 for the SH4/SH2 cached dispatch. Apple clang and clang<21 are REJECTED: they silently lose preserve_none and run ~4x slower. macOS: `brew install llvm` and configure with /opt/homebrew/opt/llvm/bin/clang++. (Or `-DEMUSYNE_ALLOW_SLOW_COMPILER=ON` to build slow anyway -- see interpreter/decode.h / CMakeLists.txt.)"
  #endif
  #define SH4_USE_PRESERVE_NONE 0
  #define SH4_PRESERVE_NONE
#else
  #define SH4_USE_PRESERVE_NONE 1
  #define SH4_PRESERVE_NONE [[clang::preserve_none]]
#endif

#if defined(__has_cpp_attribute) && __has_cpp_attribute(clang::musttail)
  #define SH4_TAILCALL 1
#else
  #define SH4_TAILCALL 0
#endif

typedef void (*ins_func)(core *cpu, ins_t *ins) SH4_PRESERVE_NONE;
struct alignas(16) ins_t {
    ins_func exec{};
    u16 opcode{};
    u8 Rm{};
    u8 Rn{};
    i16 disp{};
    u16 imm{};
};

struct ins_t_encoding {
    u16 mask{};
    u32 sz{};
    u32 pr{};
};

#define SH4_SZPR(sz,pr) (((sz) << 1) | (pr))

void do_sh4_decode();
struct sh4_str_ret
{
    u32 n_max{}, m_max{}, d_max{}, i_max{};
    u32 n_shift{}, m_shift{}, d_shift{}, i_shift{};
    u32 n_mask{}, m_mask{}, d_mask{}, i_mask{};
    u32 mask{};
};

// based on PR bit
// SZ << 1 | PR
#define SH4_decoded_index ((regs.FPSCR.SZ << 1) | regs.FPSCR.PR)
extern ins_t decoded[2][2][4][65536];
extern ins_t decoded_chain[4][65536];
extern ins_t decoded_mmu[2][2][4][65536];
extern ins_t decoded_chain_mmu[4][65536];
extern char disassembled[4][65536][30];
extern char mnemonic[4][65536][30];

bool hw_undef_map_enabled();

}
