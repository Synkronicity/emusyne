template<variants V>
bool core<V>::para_check_ram(u32 a, u32 n) const {
    const u32 limit = para_check->fast_ram_limit;
    return a < limit && n <= limit - a && !(a < fast_ram_hole_end && a + n > fast_ram_hole_begin);
}

template<variants V>
void core<V>::para_check_problem(const char *format, ...) {
    char text[256];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    auto &pc = *para_check;
    if (pc.problems.size() < 4096) { pc.problems += "  "; pc.problems += text; pc.problems += '\n'; }
}

template<variants V>
[[noreturn]] void core<V>::para_check_leave(const char *why) {
    para_check->left = why;
    X86_FAULT_LONGJMP(para_check_fault_jmp);
}

template<variants V>
u32 core<V>::para_check_read(u32 a, u8 size) {
    auto &pc = *para_check;
    const bool ram = para_check_ram(a, size);
    const auto real = [&] {
        return size == 1 ? pc.read8(pc.bus, a) : size == 2 ? pc.read16(pc.bus, a) : pc.read32(pc.bus, a);
    };
    if (pc.consuming) {
        if (ram) return real();
        if (pc.next < pc.reads.size()) {
            const auto &e = pc.reads[pc.next];
            if (!e.port && e.address == a && e.size == size) {
                if (++pc.next == pc.reads.size()) { pc.consuming = false; para_check_bus(false); }
                return e.value;
            }
            para_check_problem("para read device %08x/%u where the interpreter's next read was %s %08x/%u",
                               a, size, e.port ? "port" : "device", e.address, e.size);
        }
        pc.consuming = false;
        para_check_bus(false);
        return real();
    }
    if (!ram && !(regs.CR0 & 0x80000000u)) para_check_leave("a device read before paging");
    u32 v = real();
    if (!ram) { pc.reads.push_back({a, v, size, false}); return v; }
    for (u32 k = 0; k < size; k++)
        if (const auto it = pc.overlay.find(a + k); it != pc.overlay.end())
            v = (v & ~(0xFFu << (8 * k))) | (u32{it->second} << (8 * k));
    return v;
}

template<variants V>
void core<V>::para_check_write(u32 a, u8 size, u32 v) {
    auto &pc = *para_check;
    if (pc.consuming) {
        if (size == 1) pc.write8(pc.bus, a, static_cast<u8>(v));
        else if (size == 2) pc.write16(pc.bus, a, static_cast<u16>(v));
        else pc.write32(pc.bus, a, v);
        return;
    }
    if (!para_check_ram(a, size)) para_check_leave("a device write");
    // A page walk's accessed/dirty update: only bits 5-6.
    bool page_bits = false;
    if (size == 1) {
        const u8 old = static_cast<u8>(para_check_read(a, 1));
        page_bits = old != static_cast<u8>(v) && ((old ^ v) & ~0x60u & 0xFFu) == 0;
    }
    for (u32 k = 0; k < size; k++) {
        pc.overlay[a + k] = static_cast<u8>(v >> (8 * k));
        pc.store_eip[a + k] = d.start_IP;
    }
    if (page_bits) pc.page_bits[a] = true;
}

template<variants V>
u32 core<V>::para_check_in(u16 port, u8 size) {
    auto &pc = *para_check;
    if (pc.consuming) {
        if (pc.next < pc.reads.size()) {
            const auto &e = pc.reads[pc.next];
            if (e.port && e.address == port && e.size == size) {
                if (++pc.next == pc.reads.size()) { pc.consuming = false; para_check_bus(false); }
                return e.value;
            }
            para_check_problem("para read port %04x/%u where the interpreter's next read was %s %08x/%u",
                               port, size, e.port ? "port" : "device", e.address, e.size);
        }
        pc.consuming = false;
        para_check_bus(false);
    }
    const u32 v = size == 1 ? pc.in8(pc.bus, port) : size == 2 ? pc.in16(pc.bus, port) : pc.in32(pc.bus, port);
    pc.reads.push_back({port, v, size, true});
    return v;
}

template<variants V>
void core<V>::para_check_out(u16 port, u8 size, u32 v) {
    auto &pc = *para_check;
    if (!pc.consuming) para_check_leave("a port write");
    if (size == 1) pc.out8(pc.bus, port, static_cast<u8>(v));
    else if (size == 2) pc.out16(pc.bus, port, static_cast<u16>(v));
    else pc.out32(pc.bus, port, v);
}

template<variants V>
void core<V>::para_check_bus(bool checking) {
    auto &pc = *para_check;
    if (checking) {
        bus_ptr = this;
        read8 = &core::para_check_read8; read16 = &core::para_check_read16; read32 = &core::para_check_read32;
        write8 = &core::para_check_write8; write16 = &core::para_check_write16; write32 = &core::para_check_write32;
        in8 = &core::para_check_in8; in16 = &core::para_check_in16; in32 = &core::para_check_in32;
        out8 = &core::para_check_out8; out16 = &core::para_check_out16; out32 = &core::para_check_out32;
    } else {
        bus_ptr = pc.bus;
        read8 = pc.read8; read16 = pc.read16; read32 = pc.read32;
        write8 = pc.write8; write16 = pc.write16; write32 = pc.write32;
        in8 = pc.in8; in16 = pc.in16; in32 = pc.in32;
        out8 = pc.out8; out16 = pc.out16; out32 = pc.out32;
    }
}

template<variants V>
void core<V>::para_check_interpret(u32 instructions) {
    auto &pc = *para_check;
    fast_ram_limit = 0; software_mmu_enabled = false; stack_cache_enabled = false;
    cached_chain_host_mmu = false;
    u8 *const window = host_mmu_window, *const write_window = host_mmu_write_window;
    host_mmu_window = host_mmu_write_window = nullptr;
    invalidate_tlb_host_pages();
    invalidate_stack_cache();
    const bool active = cached_chain_active;
    cached_chain_active = false;
    executing_cell = nullptr;
    pc.interpreting = true;
    const u64 master0 = cached_chain_master_cycles ? *cached_chain_master_cycles : 0;
    const u64 cycles0 = cycles;
    for (u32 n = 0; n < instructions; n++) {
        if (cached_chain_master_cycles) *cached_chain_master_cycles = master0 + (cycles - cycles0);
        if (X86_FAULT_SETJMP(para_check_fault_jmp)) {
            if (!pc.left) pc.left = "a fault";
            break;
        }
        step_unchecked_impl(false, true);
        pc.eips.push_back(regs.EIP);
    }
    pc.interpreting = false;
    host_mmu_window = window; host_mmu_write_window = write_window;
    cached_chain_active = active;
    fast_ram_limit = pc.fast_ram_limit; fast_ram_no_debug_limit = pc.fast_ram_no_debug_limit;
    software_mmu_enabled = pc.software_mmu; stack_cache_enabled = pc.stack_cache;
    cached_chain_host_mmu = pc.host_mmu;
    invalidate_stack_cache();
}

template<variants V>
void core<V>::para_check_begin(u32 instructions, u32 byte_span, const void *host_code, size_t host_code_len,
                               bool undefined_flags, bool imul) {
    if (!para_check) {
        para_check = std::make_unique<para_check_state>();
        if (tlb) para_check->tlb_before = std::make_unique<tlb_entry[]>(2048);
        fprintf(stderr, "[para-check] on: each para block's first run checked against the interpreter\n");
    }
    auto &pc = *para_check;
    if (pc.active) para_check_finish();
    if (pc.consuming) { pc.consuming = false; para_check_bus(false); }
    pc.overlay.clear(); pc.store_eip.clear(); pc.page_bits.clear(); pc.eips.clear(); pc.problems.clear();
    pc.reads.clear(); pc.next = 0; pc.consuming = false;
    pc.left = nullptr; pc.code_store = false;
    pc.instructions = instructions; pc.block_eip = regs.EIP; pc.undefined_flags = undefined_flags; pc.imul = imul;
    pc.host_code = host_code; pc.host_code_len = host_code_len;
    pc.bus = bus_ptr;
    pc.read8 = read8; pc.read16 = read16; pc.read32 = read32;
    pc.write8 = write8; pc.write16 = write16; pc.write32 = write32;
    pc.in8 = in8; pc.in16 = in16; pc.in32 = in32;
    pc.out8 = out8; pc.out16 = out16; pc.out32 = out32;
    pc.fast_ram_limit = fast_ram_limit; pc.fast_ram_no_debug_limit = fast_ram_no_debug_limit;
    pc.software_mmu = software_mmu_enabled; pc.stack_cache = stack_cache_enabled;
    pc.host_mmu = cached_chain_host_mmu;
    pc.code_linear = segd[SEG_CS].base + regs.EIP;
    pc.code.assign(byte_span, 0);
    for (u32 n = 0; n < byte_span; n++) {
        u32 physical = pc.code_linear + n;
        if ((regs.CR0 & 0x80000000u) && !peek_translate(pc.code_linear + n, physical)) break;
        const u8 *r = ram_at(physical, 1);
        pc.code[n] = r ? *r : pc.read8(pc.bus, physical);
    }
    const u64 master_before = cached_chain_master_cycles ? *cached_chain_master_cycles : 0;
    native_lockstep_save(pc.before);
    if (tlb) memcpy(pc.tlb_before.get(), tlb.get(), sizeof(tlb_entry) * 2048);
    pc.guest_exception = guest_exception;
    guest_exception = nullptr;
    para_check_bus(true);
    para_check_interpret(instructions);
    para_check_bus(false);
    if (!pc.reads.empty()) { pc.consuming = true; para_check_bus(true); }
    static const bool trace = std::getenv("PARA_CHECK_TRACE") != nullptr;
    if (trace)
        fprintf(stderr, "[para-check-trace] begin %08x: %zu instructions run, %zu device reads, left=%s code=%d\n",
                pc.block_eip, pc.eips.size(), pc.reads.size(), pc.left ? pc.left : "-", pc.code_store);
    guest_exception = pc.guest_exception;
    native_lockstep_save(pc.interp);
    native_lockstep_load(pc.before);
    if (tlb) memcpy(tlb.get(), pc.tlb_before.get(), sizeof(tlb_entry) * 2048);
    if (cached_chain_master_cycles) *cached_chain_master_cycles = master_before;
    const auto &x = pc.before.regs, &y = pc.interp.regs;
    const bool system = x.CR0 != y.CR0 || x.CR3 != y.CR3 || x.CR4 != y.CR4 ||
        x.GDTR.base != y.GDTR.base || x.GDTR.limit != y.GDTR.limit ||
        x.IDTR.base != y.IDTR.base || x.IDTR.limit != y.IDTR.limit ||
        x.LDTR.sel != y.LDTR.sel || x.TR.sel != y.TR.sel ||
        pc.before.native_state_mask != pc.interp.native_state_mask;
    pc.compare = !pc.left && !pc.code_store && !system && pc.eips.size() == instructions;
    const char *why = nullptr;
    if (pc.left) {
        why = pc.left;
        if (!std::strcmp(pc.left, "a fault")) ++pc.left_fault;
        else if (std::strstr(pc.left, "port")) ++pc.left_port;
        else ++pc.left_device;
    } else if (pc.code_store) { why = "a code store"; ++pc.skip_code; }
    else if (system) { why = "a system change"; ++pc.skip_system; }
    if (why && imul && pc.imul_notes < 12) {
        ++pc.imul_notes;
        fprintf(stderr, "[para-check] IMUL block %08x not compared: %s\n", pc.block_eip, why);
    }
    pc.active = true;
    pc.deadline_saved = cached_chain_deadline;
    pc.deadline_trick = cached_chain_master_cycles ? *cached_chain_master_cycles : cached_chain_deadline;
    cached_chain_deadline = pc.deadline_trick;
    if (++pc.checked % 500 == 0) para_check_summary();
}

template<variants V>
void core<V>::para_check_skip(bool x87, bool rep, u32 eip, bool imul) {
    if (!para_check) {
        para_check = std::make_unique<para_check_state>();
        if (tlb) para_check->tlb_before = std::make_unique<tlb_entry[]>(2048);
    }
    auto &pc = *para_check;
    if (x87) ++pc.skip_x87;
    if (rep) ++pc.skip_rep;
    if (imul && pc.imul_notes < 12) {
        ++pc.imul_notes;
        fprintf(stderr, "[para-check] IMUL block %08x not compared: %s\n", eip, x87 ? "x87" : "REP");
    }
}

template<variants V>
void core<V>::para_check_summary() {
    auto &pc = *para_check;
    fprintf(stderr, "[para-check] %llu blocks seen, %llu compared, %llu reports; not compared: x87 %llu, REP %llu, "
            "device %llu, port %llu, fault %llu, system %llu, code store %llu, para short %llu, ran past %llu\n",
            static_cast<unsigned long long>(pc.checked), static_cast<unsigned long long>(pc.compared),
            static_cast<unsigned long long>(pc.reports), static_cast<unsigned long long>(pc.skip_x87),
            static_cast<unsigned long long>(pc.skip_rep), static_cast<unsigned long long>(pc.left_device),
            static_cast<unsigned long long>(pc.left_port), static_cast<unsigned long long>(pc.left_fault),
            static_cast<unsigned long long>(pc.skip_system), static_cast<unsigned long long>(pc.skip_code),
            static_cast<unsigned long long>(pc.short_run), static_cast<unsigned long long>(pc.ran_past));
}

template<variants V>
void core<V>::para_check_finish() {
    if (!para_check || !para_check->active) return;
    auto &pc = *para_check;
    pc.active = false;
    if (cached_chain_deadline == pc.deadline_trick) cached_chain_deadline = pc.deadline_saved;
    static const bool trace = std::getenv("PARA_CHECK_TRACE") != nullptr;
    if (trace)
        fprintf(stderr, "[para-check-trace] finish %08x: para at %08x, reads consumed %zu of %zu, consuming=%d\n",
                pc.block_eip, regs.EIP, pc.next, pc.reads.size(), pc.consuming);
    if (!pc.compare) return;
    bool on_path = regs.EIP == pc.before.regs.EIP;
    for (const u32 eip : pc.eips) on_path |= eip == regs.EIP;
    if (!on_path) {
        if (pc.consuming) { pc.consuming = false; para_check_bus(false); }
        ++pc.ran_past;
        return;
    }
    if (on_path && regs.EIP != pc.eips.back()) {
        ++pc.short_run;
        if (pc.imul && pc.imul_notes < 12) {
            ++pc.imul_notes;
            fprintf(stderr, "[para-check] IMUL block %08x not compared: para stopped at %08x, short of the end\n",
                    pc.block_eip, regs.EIP);
        }
        return;
    }
    ++pc.compared;
    if (!on_path)
        para_check_problem("para left the block at EIP %08x, off the interpreter's path (it ended at %08x)",
                           regs.EIP, pc.eips.back());
    if (pc.consuming && pc.next < pc.reads.size())
        para_check_problem("para left %zu of the interpreter's %zu device reads unmade",
                           pc.reads.size() - pc.next, pc.reads.size());
    native_lockstep_snapshot para_after{};
    native_lockstep_save(para_after);
    auto &a = para_after.regs;
    auto &b = pc.interp.regs;
    const bool gpr = a.EAX != b.EAX || a.ECX != b.ECX || a.EDX != b.EDX || a.EBX != b.EBX ||
                     a.ESP != b.ESP || a.EBP != b.EBP || a.ESI != b.ESI || a.EDI != b.EDI ||
                     a.EIP != b.EIP || a.F.pack() != b.F.pack();
    std::string other_text;
    const auto field = [&](const char *name, u32 p, u32 i) {
        if (p == i) return;
        char t[80]; std::snprintf(t, sizeof t, " %s para=%08x interpreter=%08x;", name, p, i); other_text += t;
    };
    field("cs", a.CS, b.CS); field("ds", a.DS, b.DS); field("ss", a.SS, b.SS);
    field("es", a.ES, b.ES); field("fs", a.FS, b.FS); field("gs", a.GS, b.GS);
    field("cr2", a.CR2, b.CR2); field("dr6", a.DR6, b.DR6); field("dr7", a.DR7, b.DR7);
    for (u32 s = 0; s < 6; s++) {
        static constexpr const char *names[6]{"es", "cs", "ss", "ds", "fs", "gs"};
        char n[24];
        std::snprintf(n, sizeof n, "%s.base", names[s]); field(n, para_after.segd[s].base, pc.interp.segd[s].base);
        std::snprintf(n, sizeof n, "%s.limit", names[s]); field(n, para_after.segd[s].limit, pc.interp.segd[s].limit);
    }
    const bool simd = para_after.mxcsr != pc.interp.mxcsr || memcmp(para_after.xmm, pc.interp.xmm, sizeof para_after.xmm) != 0;
    std::vector<u32> addresses;
    addresses.reserve(pc.overlay.size());
    for (const auto &[address, byte] : pc.overlay)
        if (!pc.page_bits.count(address)) addresses.push_back(address);
    std::sort(addresses.begin(), addresses.end());
    u32 ram_diffs = 0;
    std::string ram_text;
    std::vector<u32> store_eips;
    for (const u32 address : addresses) {
        const u8 now = static_cast<u8>(pc.read8(pc.bus, address)), want = pc.overlay[address];
        if (now == want) continue;
        const u32 eip = pc.store_eip[address];
        if (std::find(store_eips.begin(), store_eips.end(), eip) == store_eips.end() && store_eips.size() < 4)
            store_eips.push_back(eip);
        if (++ram_diffs <= 16) {
            char line[112];
            std::snprintf(line, sizeof line, "  RAM %08x: para %02x, interpreter %02x (stored at EIP %08x)\n",
                          address, now, want, eip);
            ram_text += line;
        }
    }
    if (!gpr && other_text.empty() && !simd && !ram_diffs && pc.problems.empty()) return;
    // Only status flags differ
    const bool flags_only = a.EAX == b.EAX && a.ECX == b.ECX && a.EDX == b.EDX && a.EBX == b.EBX &&
        a.ESP == b.ESP && a.EBP == b.EBP && a.ESI == b.ESI && a.EDI == b.EDI && a.EIP == b.EIP &&
        ((a.F.pack() ^ b.F.pack()) & ~0x8D5u) == 0;
    if (flags_only && other_text.empty() && !simd && !ram_diffs && pc.problems.empty() && pc.undefined_flags) {
        if (++pc.flag_notes <= 64)
            fprintf(stderr, "[para-check] undefined flags differ at block %08x: para efl=%08x interpreter efl=%08x\n",
                    pc.block_eip, a.F.pack(), b.F.pack());
        return;
    }
    if (flags_only && other_text.empty() && !simd && !ram_diffs && pc.problems.empty() && a.EIP == pc.block_eip) {
        if (++pc.flag_notes <= 64)
            fprintf(stderr, "[para-check] loop-head flags differ at block %08x: para efl=%08x interpreter efl=%08x\n",
                    pc.block_eip, a.F.pack(), b.F.pack());
        return;
    }
    if (++pc.reports > 32) return;
    fprintf(stderr, "\n==== PARA CHECK DIVERGENCE %llu: block %08x (%zu instructions) ====\n",
            static_cast<unsigned long long>(pc.reports), pc.block_eip, pc.eips.size());
    fputs(pc.problems.c_str(), stderr);
    const auto line = [&](const char *who, REGS r) {
        fprintf(stderr, "  %-11s eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x eip=%08x efl=%08x\n",
                who, r.EAX, r.ECX, r.EDX, r.EBX, r.ESP, r.EBP, r.ESI, r.EDI, r.EIP, r.F.pack());
    };
    line("entry", pc.before.regs);
    line("para", a);
    line("interpreter", b);
    if (!other_text.empty()) fprintf(stderr, "  other state:%s\n", other_text.c_str());
    if (simd) {
        fprintf(stderr, "  mxcsr para=%08x interpreter=%08x\n", para_after.mxcsr, pc.interp.mxcsr);
        for (u32 k = 0; k < 8; k++)
            if (memcmp(&para_after.xmm[k], &pc.interp.xmm[k], sizeof para_after.xmm[k])) {
                u32 x[4], y[4];
                memcpy(x, &para_after.xmm[k], 16); memcpy(y, &pc.interp.xmm[k], 16);
                fprintf(stderr, "  xmm%u para=%08x%08x%08x%08x interpreter=%08x%08x%08x%08x\n", k,
                        x[3], x[2], x[1], x[0], y[3], y[2], y[1], y[0]);
            }
    }
    if (ram_diffs) fprintf(stderr, "%s  (%u bytes differ)\n", ram_text.c_str(), ram_diffs);
    fprintf(stderr, "[para-check] code linear=%08x span=%zu bytes:", pc.code_linear, pc.code.size());
    for (size_t i = 0; i < pc.code.size() && i < 1024; i++) fprintf(stderr, "%s%02x", (i % 16) ? " " : "\n  ", pc.code[i]);
    const auto guest_code = [&](const char *what, u32 eip) {
        const u32 linear = segd[SEG_CS].base + eip - 16;
        fprintf(stderr, "\n[para-check] guest code before and at %s %08x (from %08x):", what, eip, eip - 16);
        for (u32 n = 0; n < 64; n++) {
            u32 physical = linear + n;
            if ((regs.CR0 & 0x80000000u) && !peek_translate(linear + n, physical)) break;
            const u8 *r = ram_at(physical, 1);
            fprintf(stderr, "%s%02x", (n % 16) ? " " : "\n  ", r ? *r : 0xffu);
        }
    };
    for (const u32 eip : store_eips) guest_code("the store", eip);
    if (a.EIP != pc.block_eip + pc.code.size()) guest_code("para's stop", a.EIP);
    fprintf(stderr, "\n[para-check] host code at %p, %zu bytes:", pc.host_code, pc.host_code_len);
    for (size_t i = 0; pc.host_code && i < pc.host_code_len && i < 16384; i++)
        fprintf(stderr, "%s%02x", (i % 32) ? " " : "\n  ", static_cast<const u8 *>(pc.host_code)[i]);
    fprintf(stderr, "\n[para-check] %llu blocks seen, %llu compared, %llu reports\n",
            static_cast<unsigned long long>(pc.checked), static_cast<unsigned long long>(pc.compared),
            static_cast<unsigned long long>(pc.reports));
}
