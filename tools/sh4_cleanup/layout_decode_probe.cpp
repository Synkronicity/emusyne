// Standalone cleanup verification; not linked into the emulator.
// Use the same compiler/definitions as the library under test (see the SH4 cleanup
// notes: design-docs/SH4_SOURCE_CLEANUP.md).
#include <cstdio>
#include <map>
#include <memory>
#include "component/cpu/sh4/sh4.h"
#include "component/cpu/sh4/jit/compiler.h"

static u64 mix(u64 hash, u64 value) {
    for (unsigned i = 0; i < 8; ++i) {
        hash = (hash ^ (value & 255)) * 1099511628211ULL;
        value >>= 8;
    }
    return hash;
}

int main() {
    static_assert(sizeof(SH4::ins_t) == 16 && alignof(SH4::ins_t) == 16);
    u64 cycles = 0;
    scheduler_t scheduler(&cycles);
    auto cpu = std::make_unique<SH4::core>(&scheduler, &cycles);
    cpu->set_mmu_enabled(true); // Instantiate the lazy MMU decode tables as well.
    SH4::mir_emit_table_init();
    SH4::sh4_mir::assert_emit_coverage();
    printf("sizes ins=%zu/%zu regs=%zu core=%zu block=%zu/%zu layout=%zu dispatch=%zu emit=%zu jit=%zu\n",
           sizeof(SH4::ins_t), alignof(SH4::ins_t), sizeof(SH4::REGS), sizeof(SH4::core),
           sizeof(SH4::sh4_block_t), alignof(SH4::sh4_block_t), sizeof(SH4::sh4_mir_layout),
           sizeof(SH4::sh4_mir_dispatch), sizeof(SH4::sh4_emit_ctx), sizeof(SH4::sh4_mir));
#define CORE_OFFSET(field) printf("offset core.%s=%td\n", #field, \
    reinterpret_cast<const char *>(&cpu->field) - reinterpret_cast<const char *>(cpu.get()))
    CORE_OFFSET(regs.R); CORE_OFFSET(regs.PC); CORE_OFFSET(regs.SR.u);
    CORE_OFFSET(regs.FPSCR.u); CORE_OFFSET(regs.fb); CORE_OFFSET(regs.R_);
    CORE_OFFSET(block_store); CORE_OFFSET(jit_ctx); CORE_OFFSET(cur_block);
    CORE_OFFSET(cur_base_pc); CORE_OFFSET(tmu.master_cycles); CORE_OFFSET(ram_base);
    CORE_OFFSET(mmu_win_base); CORE_OFFSET(mmu_fault_pc);
    CORE_OFFSET(decoded_slice); CORE_OFFSET(scheduler); CORE_OFFSET(clk_acc);
    CORE_OFFSET(retired_instr);
#undef CORE_OFFSET
#define BLOCK_OFFSET(field) printf("offset block.%s=%zu\n", #field, offsetof(SH4::sh4_block_t, field))
    BLOCK_OFFSET(start_off); BLOCK_OFFSET(ins); BLOCK_OFFSET(native);
    BLOCK_OFFSET(native_fi); BLOCK_OFFSET(async_state); BLOCK_OFFSET(edge_block);
    BLOCK_OFFSET(native_gen);
#undef BLOCK_OFFSET
    // Canonical IDs preserve pointer-equality relationships without hashing ASLR addresses.
    std::map<SH4::ins_func, u32> ids;
    unsigned missing = 0;
    auto table = [&](const SH4::ins_t *entries, unsigned mmu, unsigned variant, unsigned slice) {
        u64 hash = 14695981039346656037ULL;
        for (u32 op = 0; op < 65536; ++op) {
            const auto &ins = entries[op];
            missing += !ins.exec;
            auto [id, fresh] = ids.emplace(ins.exec, static_cast<u32>(ids.size()));
            (void)fresh;
            hash = mix(hash, id->second);
            hash = mix(hash, ins.opcode);
            hash = mix(hash, ins.Rm);
            hash = mix(hash, ins.Rn);
            hash = mix(hash, static_cast<u16>(ins.disp));
            hash = mix(hash, ins.imm);
        }
        printf("decode mmu=%u variant=%u slice=%u hash=%016llx\n",
               mmu, variant, slice, static_cast<unsigned long long>(hash));
    };
    for (unsigned mmu = 0; mmu < 2; ++mmu) {
        auto &decoded = mmu ? SH4::decoded_mmu : SH4::decoded;
        auto &chain = mmu ? SH4::decoded_chain_mmu : SH4::decoded_chain;
        for (unsigned c = 0; c < 2; ++c)
            for (unsigned d = 0; d < 2; ++d)
                for (unsigned s = 0; s < 4; ++s) table(decoded[c][d][s], mmu, c * 2 + d, s);
        for (unsigned s = 0; s < 4; ++s) table(chain[s], mmu, 4, s);
    }
    for (u8 s = 0; s < 4; ++s) {
        u64 hash = 14695981039346656037ULL;
        unsigned supported = 0;
        for (u32 op = 0; op < 65536; ++op) {
            bool yes = SH4::sh4_mir::supported(static_cast<u16>(op), s);
            supported += yes;
            hash = mix(hash, yes);
            hash = mix(hash, SH4::sh4_timing_attr[s][op]);
        }
        printf("mir/timing slice=%u supported=%u hash=%016llx\n",
               s, supported, static_cast<unsigned long long>(hash));
    }
    printf("handlers=%zu missing=%u\n", ids.size(), missing);
    return missing ? 1 : 0;
}
