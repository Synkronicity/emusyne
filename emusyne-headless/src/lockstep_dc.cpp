#include "headless.h"

namespace headless {
namespace {

// The DC BIOS derives persistent state from the RTC at boot.
static void apply_rtc_epoch(emulation_session &session, i64 epoch)
{
    if (epoch < 0) return;
    std::vector<physical_io_device *> rtc_devices = session.physical_io_devices(HID_RTC);
    physical_io_device *r = rtc_devices.empty() ? nullptr : rtc_devices.front();
    if (!r) { printf("--rtc: this core exposes no RTC pio\n"); return; }
    time_t t = static_cast<time_t>(epoch);
    struct tm lt = *localtime(&t);
    rtc_datetime &dt = r->rtc.user;
    dt.year = static_cast<u16>(lt.tm_year + 1900); dt.month = static_cast<u8>(lt.tm_mon + 1); dt.day = static_cast<u8>(lt.tm_mday);
    dt.hour = static_cast<u8>(lt.tm_hour); dt.minute = static_cast<u8>(lt.tm_min); dt.second = static_cast<u8>(lt.tm_sec);
    dt.weekday = static_cast<u8>(lt.tm_wday);
    if (int64_t offset{}; local_utc_offset(t, offset)) r->rtc.utc_offset = offset;
    r->rtc.source = RTC_SOURCE_USER;
    r->rtc.wall_valid = true;
}

static jsm_system *lockstep_make(const run_config &cfg, i32 interp_mode, audio_output_ring &ring, multi_file_set &rom,
    debugger_interface &dbgr, bool apply_opts, std::unique_ptr<machine_instance> &owner) {
    configuration_error construction_error;
    if (!cfg.has_construction_request) {
        printf("[lockstep] catalog construction request missing\n");
        return nullptr;
    }
    owner = construct_machine(cfg.construction_request, construction_error);
    jsm_system *sys = owner ? owner->system.get() : nullptr;
    if (!sys) { printf("[lockstep] new_system failed\n"); return nullptr; }
    ring.init(1 << 15);
    std::vector<physical_io_device *> audio_channels = owner->devices->physical_io_devices(HID_AUDIO_CHANNEL);
    if (!audio_channels.empty()) audio_channels.front()->audio_channel.ring = &ring;
    if (sys->has.set_audio_ring) sys->set_audio_ring(&ring);
    sys->audio_rings_ready();
    sys->setup_debugger_interface(dbgr);
    std::vector<firmware_file_description> need = bios_files(cfg);
    if (!need.empty() && !cfg.bios_dir.empty()) {
        multi_file_set bios;
        for (const firmware_file_description &file : need) {
            const std::string filename(file.filename);
            const std::filesystem::path path = std::filesystem::path(cfg.bios_dir) / filename;
            if (!std::filesystem::is_regular_file(path)) {
                printf("[lockstep] missing BIOS %s\n", path.string().c_str());
                return nullptr;
            }
            bios.add(filename.c_str(), cfg.bios_dir.c_str());
        }
        sys->load_BIOS(bios);
    }
    const resource_reference_description *reference = launch_resource_for_path(cfg, cfg.rom_path);
    const resource_description *resource = reference ? launch_resource_description(cfg, reference->id.value) : nullptr;
    if (!reference || !resource) {
        printf("[lockstep] no unambiguous catalog launch resource\n");
        return nullptr;
    }
    rom.chd_mode = cfg.chd_mode;
    rom.prefer_mmap = cfg.chd_mode != CHD_TO_RAM;
    if (!build_rom_mfs(&rom, cfg.rom_path)) {
        printf("[lockstep] rom load failed\n");
        return nullptr;
    }
    if (!attach_headless_resource(*owner, cfg, reference->id.value, cfg.rom_path, CAP_power_on, rom)) {
        printf("[lockstep] catalog resource bind failed\n");
        return nullptr;
    }
    apply_rtc_epoch(*owner->devices, cfg.rtc_epoch);
    session_error power_error;
    if (!owner->devices->power_on(power_error)) {
        printf("[lockstep] power on failed: %s\n", power_error.message.c_str());
        return nullptr;
    }
    sys->option_changed("sh4_cached_interp", 1);
    sys->option_changed("sh4_interp_mode", interp_mode == 3 ? 2 : interp_mode);
    sys->option_changed("sh4_jit_mmu_hostmem", interp_mode == 2 ? 1 : 0);
    sys->option_changed("sh4_jit_async", 0);
    sys->option_changed("dc_ta_async", 0);
    sys->option_changed("dc_cable", 1);
    if (apply_opts) {
        for (auto &o : cfg.options) {
            const core_option_description *description = run_option_description(cfg.kind, o.first);
            if (!description || description->consumer == COC_core)
                sys->option_changed(o.first.c_str(), o.second);
        }
    }
    return sys;
}

} // namespace

i32 dc_lockstep(const run_config &cfg) {
#if !DC_LOCKSTEP_DIAG
    printf("--jit-lockstep needs the capture instrumentation, which is compiled out by default\n"
           "(it costs hot-path checks). Rebuild with -DDC_LOCKSTEP_DIAG=1 and re-run.\n");
    return 1;
#else
    if (cfg.frames && cfg.lockstep_start >= cfg.frames) {
        printf("[lockstep] start frame must be less than the exclusive end frame\n");
        return 1;
    }
    audio_output_ring ringA, ringB;
    multi_file_set romA, romB;
    debugger_interface dbgrA, dbgrB;
    std::unique_ptr<machine_instance> machineA, machineB;
    const bool null_check = cfg.dc_lockstep_null;
    const i32 reference_mode = cfg.dc_lockstep_reference;
    const i32 candidate_mode = null_check ? reference_mode : 2;
    jsm_system *B = lockstep_make(cfg, candidate_mode, ringB, romB, dbgrB, true, machineB);
    jsm_system *A = lockstep_make(cfg, reference_mode, ringA, romA, dbgrA, null_check, machineA);
    if (!A || !B) return 1;
    printf("[lockstep] modes A=%d B=%d null=%d; CLI options apply to %s; B owns process fastmem\n",
           reference_mode, candidate_mode, null_check, null_check ? "both" : "B only");
    auto *dcA = static_cast<DREAMCAST::core *>(A);
    auto *dcB = static_cast<DREAMCAST::core *>(B);
    if (null_check) {
        for (jsm_system *sys : {A, B}) {
            sys->option_changed("sh4_hw_fastmem", 0);
            sys->option_changed("sh4_jit_bake", 0);
            sys->option_changed("sh4_jit_mmu_hostmem", 0);
        }
        printf("[lockstep] null control forces portable accesses, literal baking off, host-MMU off on both cores\n");
    }
    dcA->cpu.stop_async_jit(); dcB->cpu.stop_async_jit();
    dcB->cpu.ci_hostmem = false;
    dcA->cpu.tlb_diag = fopen("tlbA.log", "wb"); dcB->cpu.tlb_diag = fopen("tlbB.log", "wb");
    dcA->cpu.wince_tlb_hack = dcB->cpu.wince_tlb_hack = 2u;
    auto &ra = dcA->cpu.regs; auto &rb = dcB->cpu.regs;
    dcB->aica.rtc.counter = dcA->aica.rtc.counter;
    ::dbg.suppress_break = true;

    static const i32 NREG = 71;
    auto snap = [](SH4::core &c, u32 *o) {
        i32 k = 0;
        for (i32 i = 0; i < 16; i++) o[k++] = c.regs.R[i];
        for (i32 i = 0; i < 8; i++) o[k++] = c.regs.R_[i];
        o[k++] = c.regs.PC; o[k++] = c.regs.SR_get(); o[k++] = c.regs.SSR; o[k++] = c.regs.SPC;
        o[k++] = c.regs.GBR; o[k++] = c.regs.VBR; o[k++] = c.regs.SGR; o[k++] = c.regs.DBR;
        o[k++] = c.regs.MACL; o[k++] = c.regs.MACH; o[k++] = c.regs.PR;
        o[k++] = c.regs.FPSCR_get(); o[k++] = c.regs.FPUL.u;
        for (i32 i = 0; i < 16; i++) o[k++] = c.regs.fb[0].U32[i];
        for (i32 i = 0; i < 16; i++) o[k++] = c.regs.fb[1].U32[i];
        o[k++] = c.regs.MMUCR.u; o[k++] = c.regs.PTEH.u; // URC lives in MMUCR
    };
    auto nm = [](i32 i) -> const char * {
        static char buf[16];
        static const char *names[37] = {"R0", "R1", "R2", "R3", "R4", "R5", "R6", "R7", "R8", "R9", "R10", "R11", "R12", "R13", "R14", "R15",
            "R0_", "R1_", "R2_", "R3_", "R4_", "R5_", "R6_", "R7_", "PC", "SR", "SSR", "SPC", "GBR", "VBR", "SGR", "DBR", "MACL", "MACH", "PR", "FPSCR", "FPUL"};
        if (i < 37) return names[i];
        if (i == 69) return "MMUCR"; if (i == 70) return "PTEH";
        snprintf(buf, sizeof buf, i < 53 ? "FR0_%d" : "FR1_%d", i < 53 ? i - 37 : i - 53);
        return buf;
    };
    auto report = [&](const char *why, u32 block_pc, u32 *a, u32 *b) {
        printf("\n==== LOCKSTEP DIVERGENCE (%s) ====\nblock PC = %08x   (modes reported at startup)\n", why, block_pc);
        for (i32 i = 0; i < NREG; i++) if (a[i] != b[i]) printf("  %-6s A=%08x  B=%08x   <-- DIFF\n", nm(i), a[i], b[i]);
        printf("  cyc A=%llu B=%llu\n", (unsigned long long)*dcA->cpu.tmu.master_cycles, (unsigned long long)*dcB->cpu.tmu.master_cycles);
    };

    const size_t RAMSZ = 0x100'0000;
    u32 a[NREG], b[NREG];
    auto ramfound = [&](const char *what, u64 cyc) {
        printf("\n==== LOCKSTEP DIVERGENCE (%s) ====  cyc=%llu\n", what, (unsigned long long)cyc);
        snap(dcA->cpu, a); snap(dcB->cpu, b);
        printf("  -- register diffs --\n"); report("state", ra.PC, a, b);
        const auto *wa = reinterpret_cast<const u32 *>(dcA->cpu.ram_base);
        const auto *wb = reinterpret_cast<const u32 *>(dcB->cpu.ram_base);
        u32 shown = 0, total = 0;
        for (u32 i = 0; i < RAMSZ / 4; i++) if (wa[i] != wb[i]) {
            total++;
            if (shown++ < 24) printf("    RAM 0x%08x: A=%08x B=%08x\n", 0x8c000000u + i * 4, wa[i], wb[i]);
        }
        printf("    (%u diverging 32-bit words total)\n", total);
        auto show_pc = [&](const char *label, SH4::core &cpu) {
            const u32 pa = cpu.regs.PC & 0x1fffffffu;
            printf("  %s base_pc=%08x next_event=%lld\n", label, cpu.cur_base_pc,
                   static_cast<long long>(cpu.scheduler->next_event_tc));
            if (cpu.regs.MMUCR.at || pa < 0x0c000010u || pa >= 0x0cffffe0u) return;
            const u32 pc = cpu.regs.PC;
            const u8 slice = static_cast<u8>((cpu.regs.FPSCR.SZ << 1) | cpu.regs.FPSCR.PR);
            for (u32 address = pc - 16; address <= pc + 16; address += 2) {
                const u32 offset = address & 0x00ffffffu;
                u16 op; memcpy(&op, static_cast<const u8 *>(cpu.ram_base) + offset, sizeof(op));
                printf("    %s %08x %04x %s\n", address == pc ? "->" : "  ", address,
                       op, SH4::disassembled[slice][op]);
            }
        };
        show_pc("A", dcA->cpu); show_pc("B", dcB->cpu);
    };
    auto regs_agree = [&]() { snap(dcA->cpu, a); snap(dcB->cpu, b); return memcmp(a, b, (null_check ? NREG : 69) * sizeof(u32)) == 0; };
    auto ram_diffcount = [&](u32 cap) -> u32 {
        const auto *wa = reinterpret_cast<const u32 *>(dcA->cpu.ram_base);
        const auto *wb = reinterpret_cast<const u32 *>(dcB->cpu.ram_base);
        u32 n = 0;
        for (u32 i = 0; i < RAMSZ / 4; i++) if (wa[i] != wb[i] && ++n >= cap) return n;
        return n;
    };
    auto agree = [&]() { if (!regs_agree()) return false; return ram_diffcount(1) == 0; };

    const u64 maxf = cfg.frames ? cfg.frames : 1200;
    std::vector<physical_io_device *> padsA = machineA->devices->physical_io_devices(HID_CONTROLLER);
    std::vector<physical_io_device *> padsB = machineB->devices->physical_io_devices(HID_CONTROLLER);
    printf("[lockstep] per-frame full-state diff, frame %llu..%llu (finish_frame driving; %zu input windows).\n", (unsigned long long)cfg.lockstep_start, (unsigned long long)maxf, cfg.inputs.size());
    for (u64 f = 0; f < cfg.lockstep_start; f++) {
        apply_inputs(padsA, cfg, f); apply_inputs(padsB, cfg, f);
        dcB->rtc.base = dcA->rtc.base; dcB->rtc.seeded = dcA->rtc.seeded;
        DREAMCAST::AICA::rtc_fifo_record(); dcA->cpu.regs.FPSCR_set(dcA->cpu.regs.FPSCR_get()); A->finish_frame();
        DREAMCAST::AICA::rtc_fifo_replay(); dcB->cpu.regs.FPSCR_set(dcB->cpu.regs.FPSCR_get()); B->finish_frame();
    }
    if (cfg.lockstep_start && !agree()) {
        printf("[lockstep] state ALREADY differs after unchecked fast-forward; rerun from frame 0 to find the first observed divergence\n");
        ramfound("before capture", *dcA->cpu.tmu.master_cycles);
        return 1;
    }
    dcB->cpu.jit_no_fastmem = true; dcB->cpu.block_store.reset();
    if (reference_mode == 3) dcA->cpu.jit_no_fastmem = true;
    dcA->cpu.block_store.reset();
    std::vector<SH4::core::jit_wrec> wA, wB;
    std::vector<SH4::core::jit_wrec> rA, rB;
    auto vmask = [](u8 sz) -> u64 { return sz >= 8 ? ~0ull : ((1ull << (8 * sz)) - 1); };
    u32 diverging_frames = 0;
    for (u64 f = cfg.lockstep_start; f < maxf; f++) {
        apply_inputs(padsA, cfg, f); apply_inputs(padsB, cfg, f);
        dcB->rtc.base = dcA->rtc.base; dcB->rtc.seeded = dcA->rtc.seeded;
        u64 c0 = *dcA->cpu.tmu.master_cycles;
        wA.clear(); wB.clear(); rA.clear(); rB.clear();
        dcA->cpu.jit_wcap = &wA; dcB->cpu.jit_wcap = &wB;
        dcA->cpu.jit_rcap = &rA; dcB->cpu.jit_rcap = &rB;
        DREAMCAST::AICA::rtc_fifo_record(); dcA->cpu.regs.FPSCR_set(dcA->cpu.regs.FPSCR_get()); A->finish_frame();
        DREAMCAST::AICA::rtc_fifo_replay(); dcB->cpu.regs.FPSCR_set(dcB->cpu.regs.FPSCR_get()); B->finish_frame();
        dcA->cpu.jit_wcap = nullptr; dcB->cpu.jit_wcap = nullptr;
        dcA->cpu.jit_rcap = nullptr; dcB->cpu.jit_rcap = nullptr;
        {
            static u64 pmA = 0, pxA = 0, pmB = 0, pxB = 0, piA = 0, pdA = 0, piB = 0, pdB = 0;
            u64 mA = dcA->cpu.mmu_miss_count - pmA, xA = dcA->cpu.mmu_xlat_count - pxA;
            u64 mB = dcB->cpu.mmu_miss_count - pmB, xB = dcB->cpu.mmu_xlat_count - pxB;
            u64 iA = dcA->cpu.mmu_xlat_i_count - piA, dA = dcA->cpu.mmu_xlat_d_count - pdA;
            u64 iB = dcB->cpu.mmu_xlat_i_count - piB, dB = dcB->cpu.mmu_xlat_d_count - pdB;
            pmA = dcA->cpu.mmu_miss_count; pxA = dcA->cpu.mmu_xlat_count;
            pmB = dcB->cpu.mmu_miss_count; pxB = dcB->cpu.mmu_xlat_count;
            piA = dcA->cpu.mmu_xlat_i_count; pdA = dcA->cpu.mmu_xlat_d_count;
            piB = dcB->cpu.mmu_xlat_i_count; pdB = dcB->cpu.mmu_xlat_d_count;
            u32 mmucrA = dcA->cpu.regs.MMUCR.u, mmucrB = dcB->cpu.regs.MMUCR.u;
            if (mA != mB || iA != iB || dA != dB || mmucrA != mmucrB || (f % 25) == 0)
                printf("[lockstep-tlb] f=%llu missA=%llu missB=%llu (xlatA=%llu xlatB=%llu) ifetch A=%llu B=%llu data A=%llu B=%llu MMUCR A=%08x B=%08x | rcc A=%llu B=%llu link A=%llu B=%llu%s\n",
                       (unsigned long long)f, (unsigned long long)mA, (unsigned long long)mB,
                       (unsigned long long)xA, (unsigned long long)xB,
                       (unsigned long long)iA, (unsigned long long)iB, (unsigned long long)dA, (unsigned long long)dB,
                       mmucrA, mmucrB,
                       (unsigned long long)dcA->cpu.mmu_xlat_rcc, (unsigned long long)dcB->cpu.mmu_xlat_rcc,
                       (unsigned long long)dcA->cpu.mmu_xlat_link, (unsigned long long)dcB->cpu.mmu_xlat_link,
                       mA != mB ? "  <-- MISS-PATTERN DIVERGES" : mmucrA != mmucrB ? "  <-- MMUCR (urc/lrui) DRIFT" : (iA != iB || dA != dB)                                ? "  (xlat-call count differs)" : "");
            dcA->cpu.mmu_xlat_rcc = dcB->cpu.mmu_xlat_rcc = dcA->cpu.mmu_xlat_link = dcB->cpu.mmu_xlat_link = 0;
        }
        u64 mcA = *dcA->cpu.tmu.master_cycles, mcB = *dcB->cpu.tmu.master_cycles;
        if (mcA != mcB) printf("[lockstep] !! virtual-time DRIFT after frame %llu: master_cycles A=%llu B=%llu (delta %lld) -- store compare below may be misaligned\n",
                               (unsigned long long)f, (unsigned long long)mcA, (unsigned long long)mcB, (long long)(mcB - mcA));
        if (!agree()) {
            diverging_frames++;
            printf("[lockstep] observed diverging FRAME %llu (cyc %llu..%llu):\n", (unsigned long long)f, (unsigned long long)c0, (unsigned long long)*dcA->cpu.tmu.master_cycles);
            auto split8 = [](std::vector<SH4::core::jit_wrec> &w) { std::vector<SH4::core::jit_wrec> o; o.reserve(w.size());
                for (auto &r : w) { if (r.sz == 8) { auto lo = r, hi = r; lo.sz = hi.sz = 4; lo.val = r.val & 0xFFFFFFFFull; hi.val = r.val >> 32; hi.addr = r.addr + 4; o.push_back(lo); o.push_back(hi); } else o.push_back(r); } w.swap(o); };
            { auto urcscan = [&](std::vector<SH4::core::jit_wrec> &a, std::vector<SH4::core::jit_wrec> &b, const char *what) {
                  size_t n = a.size() < b.size() ? a.size() : b.size();
                  bool cycdone = false, mmudone = false;
                  for (size_t i = 0; i < n && !(cycdone && mmudone); i++) {
                      if (a[i].addr != b[i].addr || a[i].sz != b[i].sz || (a[i].val & vmask(a[i].sz)) != (b[i].val & vmask(b[i].sz))) return;
                      if (!cycdone && a[i].cyc != b[i].cyc) {
                          for (size_t k = (i >= 2 ? i - 2 : 0); k < i; k++)
                              printf("      ok  %s #%zu pc=%08x cyc=%llu\n", what, k, a[k].pc, (unsigned long long)a[k].cyc);
                          printf("  >>> FIRST CYC SKEW at %s #%zu: pc A=%08x B=%08x cyc A=%llu B=%llu (delta %lld) addr=%08x\n",
                                 what, i, a[i].pc, b[i].pc, (unsigned long long)a[i].cyc, (unsigned long long)b[i].cyc,
                                 (long long)(b[i].cyc - a[i].cyc), a[i].addr);
                          cycdone = true;
                      }
                      if (!mmudone && a[i].mmucr != b[i].mmucr) {
                          printf("  >>> FIRST MMUCR DRIFT at %s #%zu: pc A=%08x B=%08x cyc A=%llu B=%llu MMUCR A=%08x B=%08x (addr=%08x val match)\n",
                                 what, i, a[i].pc, b[i].pc, (unsigned long long)a[i].cyc, (unsigned long long)b[i].cyc, a[i].mmucr, b[i].mmucr, a[i].addr);
                          mmudone = true;
                      }
                  }
              };
              urcscan(rA, rB, "LD"); urcscan(wA, wB, "ST"); }
            split8(rA); split8(rB);
            { size_t rn = rA.size() < rB.size() ? rA.size() : rB.size(); bool rfound = false;
              for (size_t i = 0; i < rn; i++) {
                  if (rA[i].addr != rB[i].addr || (rA[i].val & vmask(rA[i].sz)) != (rB[i].val & vmask(rB[i].sz)) || rA[i].sz != rB[i].sz) {
                      for (size_t k = (i >= 5 ? i - 5 : 0); k < i; k++)
                          printf("      ok  LD #%zu A: addr=%08x val=%0*llx sz=%u pc=%08x cyc=%llu\n", k, rA[k].addr, rA[k].sz * 2, (unsigned long long)(rA[k].val & vmask(rA[k].sz)), rA[k].sz, rA[k].pc, (unsigned long long)rA[k].cyc);
                      printf("  >>> FIRST DIVERGING LOAD #%zu (interp=A, JIT=B):\n", i);
                      printf("        A: addr=%08x val=%0*llx sz=%u pc=%08x cyc=%llu\n", rA[i].addr, rA[i].sz * 2, (unsigned long long)(rA[i].val & vmask(rA[i].sz)), rA[i].sz, rA[i].pc, (unsigned long long)rA[i].cyc);
                      printf("        B: addr=%08x val=%0*llx sz=%u pc=%08x cyc=%llu\n", rB[i].addr, rB[i].sz * 2, (unsigned long long)(rB[i].val & vmask(rB[i].sz)), rB[i].sz, rB[i].pc, (unsigned long long)rB[i].cyc);
                      printf("        [align] pc %s, cyc %s, addr %s, val %s\n", rA[i].pc == rB[i].pc ? "MATCH" : "DIFFER", rA[i].cyc == rB[i].cyc ? "MATCH" : "DIFFER",
                             rA[i].addr == rB[i].addr ? "MATCH" : "DIFFER", (rA[i].val & vmask(rA[i].sz)) == (rB[i].val & vmask(rB[i].sz)) ? "MATCH" : "DIFFER");
                      rfound = true; break;
                  }
              }
              if (!rfound) printf("  (no diverging LOAD in the common captured prefix; load COUNT A=%zu B=%zu; inspect alignment and uncaptured paths before attributing a cause)\n", rA.size(), rB.size());
            }
            split8(wA); split8(wB);
            size_t n = wA.size() < wB.size() ? wA.size() : wB.size();
            bool found = false;
            for (size_t i = 0; i < n; i++) {
                if (wA[i].addr != wB[i].addr || (wA[i].val & vmask(wA[i].sz)) != (wB[i].val & vmask(wB[i].sz)) || wA[i].sz != wB[i].sz) {
                    for (size_t k = (i >= 5 ? i - 5 : 0); k < i; k++)
                        printf("      ok  #%zu A: addr=%08x val=%0*llx sz=%u pc=%08x cyc=%llu\n", k, wA[k].addr, wA[k].sz * 2, (unsigned long long)(wA[k].val & vmask(wA[k].sz)), wA[k].sz, wA[k].pc, (unsigned long long)wA[k].cyc);
                    printf("  >>> FIRST DIVERGING STORE #%zu (interp=A, JIT=B):\n", i);
                    printf("        A: addr=%08x val=%0*llx sz=%u pc=%08x cyc=%llu\n", wA[i].addr, wA[i].sz * 2, (unsigned long long)(wA[i].val & vmask(wA[i].sz)), wA[i].sz, wA[i].pc, (unsigned long long)wA[i].cyc);
                    printf("        B: addr=%08x val=%0*llx sz=%u pc=%08x cyc=%llu\n", wB[i].addr, wB[i].sz * 2, (unsigned long long)(wB[i].val & vmask(wB[i].sz)), wB[i].sz, wB[i].pc, (unsigned long long)wB[i].cyc);
                    printf("        [align] pc %s, cyc %s  (%s)\n", wA[i].pc == wB[i].pc ? "MATCH" : "DIFFER", wA[i].cyc == wB[i].cyc ? "MATCH" : "DIFFER",
                           (wA[i].pc == wB[i].pc && wA[i].cyc == wB[i].cyc) ? "site/time match; inspect prior state" : "MISALIGNED -- cause not established");
                    found = true; break;
                }
            }
            if (!found) printf("  (no value/addr diff in the common store prefix; store COUNT A=%zu B=%zu -> a missing/extra store or a non-store-visible state diff)\n", wA.size(), wB.size());
            else if (wA.size() != wB.size()) printf("  (note: store COUNT also differs A=%zu B=%zu)\n", wA.size(), wB.size());
            ramfound("frame-boundary", *dcA->cpu.tmu.master_cycles);
            return 1;
        }
        if ((f % 25) == 0) printf("[lockstep] frame %llu OK (cyc=%llu pcA=%08x storesA=%zu storesB=%zu)\n", (unsigned long long)f, (unsigned long long)*dcA->cpu.tmu.master_cycles, ra.PC, wA.size(), wB.size());
    }
    printf("[lockstep] frames [%llu,%llu): %u diverging; registers and RAM compared\n",
           (unsigned long long)cfg.lockstep_start, (unsigned long long)maxf, diverging_frames);
    return diverging_frames ? 1 : 0;
#endif // DC_LOCKSTEP_DIAG
}
} // namespace headless
