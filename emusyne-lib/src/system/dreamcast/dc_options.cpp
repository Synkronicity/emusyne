#include "dc_bus.h"
#include "fastmem/dc_fastmem.h"
#include <cstring>

namespace DREAMCAST {

void core::option_changed(const char *key, i32 value) {
    if (sh4_execution_option_changed(key, value)) return;
    if (sh4_jit_option_changed(key, value)) return;
    if (sh4_mmu_option_changed(key, value)) return;
    if (aica_option_changed(key, value)) return;
    device_option_changed(key, value);
}

bool core::sh4_execution_option_changed(const char *key, i32 value) {
    if (strcmp(key, "sh4_clock_pct") == 0) {
        i32 pct = value > 0 ? value : 100;
        u32 inv = static_cast<u32>((6553600u + static_cast<u32>(pct) / 2u) / static_cast<u32>(pct));
        if (cpu.clk_inv_q16 != inv) {
            cpu.drop_block_cache();
            cpu.clk_inv_q16 = inv;
            cpu.clk_acc = 0;
        }
    }
    else if (strcmp(key, "sh4_interp_mode") == 0 || strcmp(key, "sh4_cached_interp") == 0) {
        bool want_cached = (value >= 1);
        bool want_jit = (value == 2);
        if (cpu.cached_mode != want_cached || cpu.jit_enable != want_jit) {
            cpu.cached_mode = want_cached;
            cpu.jit_enable = want_jit;
            cpu.drop_block_cache();
        }
        if (want_jit) {
            host_memory.bring_up_fastmem();
            cpu.jit_async = true;
            if (cpu.mmu_on && host_memory.want_hostmem && !cpu.mmu_win_base) cpu.mmu_reset_pending = true;
        }
        else if (cpu.jit_mmu) cpu.jit_mmu = false;
    }
    else if (strcmp(key, "sh4_timing") == 0) {
        u8 want = (value != 0) ? 1u : 0u;
        if (cpu.timing_model != want) {
            cpu.drop_block_cache();
            cpu.timing_model = want;
        }
    }
    else if (strcmp(key, "sh4_icount") == 0) {
        bool want = (value != 0);
        if (cpu.jit_icount != want) {
            cpu.drop_block_cache();
            cpu.jit_icount = want;
        }
    }
    else if (strcmp(key, "sh4_hw_undefined_map") == 0) {
        cpu.set_hw_undef_map(value != 0); // undefined->NOP + 273 structured illegals + rts/rte aliases
    }
    else if (strcmp(key, "sh4_fp_pr_pin") == 0) {
        cpu.fp_pr_pin = (value != 0);
        cpu.drop_block_cache();
    }
    else if (strcmp(key, "sh4_hw_fastmem") == 0) {
        bool want = (value == 1);
        if (want) host_memory.bring_up_fastmem();
        else if (cpu.hw_fastmem) {
            cpu.hw_fastmem = false;
            cpu.drop_block_cache();
        }
    }
    else return false;
    return true;
}

bool core::sh4_jit_option_changed(const char *key, i32 value) {
    if (strcmp(key, "sh4_jit_async") == 0) {
        bool want = (value == 1);
        if (cpu.jit_async != want) {
            cpu.drop_block_cache();
            cpu.jit_async = want;
            fprintf(stderr, "[jit-async] async compile %s (sh4_jit_async)\n", want ? "on" : "off");
        }
    }
    else if (strcmp(key, "sh4_jit_async_workers") == 0) {
        cpu.set_async_workers(static_cast<i32>(value));
    }
    else if (strcmp(key, "sh4_jit_regpin") == 0) {
        u8 want = static_cast<u8>(value);
        if (cpu.jit_regpin != want) {
            cpu.drop_block_cache();
            cpu.jit_regpin = want;
        }
    }
    else if (strcmp(key, "sh4_jit_regpin_base") == 0) { // 0 = R0.., banked
        u8 want = static_cast<u8>(value > 8 ? 8 : value); // 8 = R8.., SH4-ABI callee-saved, unbanked
        if (cpu.jit_rpin_base != want) {
            cpu.drop_block_cache();
            cpu.jit_rpin_base = want;
        }
    }
    else if (strcmp(key, "sh4_jit_hardlink") == 0) {
        cpu.jit_hardlink = (value != 0);
        cpu.drop_block_cache();
    }
    else if (strcmp(key, "sh4_jit_bakelink") == 0) {
        cpu.jit_bakelink = static_cast<u8>(value);
        cpu.drop_block_cache();
    }
    else if (strcmp(key, "sh4_jit_litpage") == 0) {
        cpu.jit_lit_fullpage = (value != 0);
        cpu.drop_block_cache();
    }
    else if (strcmp(key, "sh4_jit_bake") == 0) {
        dc_fastmem::bake_set_enabled(value != 0);
        cpu.drop_block_cache();
    }
    else if (strcmp(key, "sh4_jit_xpage_link") == 0) {
        cpu.jit_xpage_link = (value != 0);
    }
    else return false;
    return true;
}

bool core::sh4_mmu_option_changed(const char *key, i32 value) {
    if (strcmp(key, "sh4_jit_mmu") == 0) {
        if (value == 1) {
            host_memory.want_hostmem = true;
            if (cpu.mmu_on && !cpu.mmu_win_base) cpu.mmu_reset_pending = true;
            else if (cpu.mmu_hostmem) {
                bool want = cpu.jit_enable && host_memory.want_hostmem;
                if (cpu.jit_mmu != want) {
                    cpu.jit_mmu = want;
                    cpu.drop_block_cache();
                }
            }
        } else {
            host_memory.want_hostmem = false;
            if (cpu.jit_mmu) {
                cpu.jit_mmu = false;
                cpu.drop_block_cache();
            }
        }
    }
    else if (strcmp(key, "sh4_jit_mmu_hostmem") == 0) {
        bool want = (value != 0);
        host_memory.want_hostmem = want;
        if (cpu.mmu_win_base) {
            bool new_jit_mmu = cpu.jit_enable && cpu.mmu_hostmem && host_memory.want_hostmem;
            if (cpu.jit_mmu != new_jit_mmu) {
                cpu.jit_mmu = new_jit_mmu;
                cpu.drop_block_cache();
            }
        } else if (want && cpu.mmu_on) {
            cpu.mmu_reset_pending = true;
        } else if (!want && cpu.jit_mmu) {
            cpu.jit_mmu = false;
            cpu.drop_block_cache();
        }
    }
    else if (strcmp(key, "sh4_jit_mmu_premap") == 0) {
        bool want = (value != 0);
        host_memory.want_premap = want;
        if (cpu.mmu_hostmem) {
            cpu.mmu_premap = want;
            if (!want) cpu.premap_clear();
        }
    }
    else if (strcmp(key, "sh4_mmu_sq_pref_burst") == 0) {
        bool want = (value != 0);
        host_memory.want_sq_burst = want;
        if (cpu.sq_flush_phys_enable != want) {
            cpu.sq_flush_phys_enable = want;
            cpu.drop_block_cache();
        }
    }
    else if (strcmp(key, "sh4_mmu_ti_lazy") == 0) {
        host_memory.ti_lazy_mode = (value < 0 || value > 2) ? 0u : static_cast<u8>(value);
        if (cpu.mmu_hostmem) host_memory.relayout_mmu();
    }
    else if (strcmp(key, "sh4_wince_tlb_hack") == 0) {
        host_memory.wince_tlb_mode = (value < 0 || value > 2) ? 0u : static_cast<u8>(value);
        cpu.wince_tlb_hack = (host_memory.wince_tlb_mode == 1) ? 2u : (host_memory.wince_tlb_mode == 2 && host_memory.disc_wince_approved) ? 2u : 0u;
#if DC_DIAG || DC_HOSTMMU_DIAG
        cpu.dbg_wince_tlb_fill = cpu.dbg_wince_tlb_data_fill = cpu.dbg_wince_tlb_instr_fill = 0;
        cpu.dbg_wince_tlb_fail = cpu.dbg_wince_tlb_cycles = 0;
#endif
    }
    else if (strcmp(key, "sh4_ci_hostmem") == 0) {
        cpu.ci_hostmem = (value != 0);
        cpu.ci_win = cpu.ci_hostmem && cpu.mmu_hostmem;
        cpu.drop_block_cache();
    }
    else if (strcmp(key, "dc_sh4_mmu") == 0) {
        if (value == 1) cpu.set_mmu_enabled(true);
    }
    else return false;
    return true;
}

bool core::aica_option_changed(const char *key, i32 value) {
    if (strcmp(key, "aica_arm_jit") == 0) {
        aica.arm_jit_on = (value != 0);
        aica.arm_cache_flush();
    }
#if ARM32_LOCKSTEP
    else if (strcmp(key, "aica_arm_lockstep") == 0) {
        if (value != 0) {
            aica.arm_jit_on = true;
            aica.arm_lockstep_enable();
        }
    }
#endif
    else if (strcmp(key, "aica_arm_hardlink") == 0) {
        aica.arm_jit.hardlink = (value != 0);
        aica.arm_cache_flush();
    }
    else if (strcmp(key, "aica_arm_cached") == 0) {
        aica.arm_cached = (value != 0);
        aica.arm_block_cache.reset();
    }
    else if (strcmp(key, "aica_arm_fold") == 0) {
        aica.arm_fold = (value != 0) ? 1u : 0u;
    }
    else if (strcmp(key, "aica_audio_batch") == 0) {
        aica.audio_batch = value < 1 ? 1u : static_cast<u32>(value);
    }
    else if (strcmp(key, "aica_dsp_off") == 0) {
        aica.dsp_off = (value != 0);
    }
    else return false;
    return true;
}

bool core::device_option_changed(const char *key, i32 value) {
    if (strcmp(key, "dc_ta_async") == 0) {
        holly.set_ta_async(value != 0);
    }
    else if (strcmp(key, "dc_cable") == 0) { // PDTRA cable bits[9:8]: 1=VGA, 2=RGB, 3=composite
        cpu.cable_type = (value >= 1 && value <= 3) ? static_cast<u32>(value) : 1;
    }
    else if (strcmp(key, "gdrom_read_mode") == 0) {
        gdrom.gdrom_fast_read = (value == 1);
    }
    else return false;
    return true;
}


} // namespace DREAMCAST
