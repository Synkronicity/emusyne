#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
template<variants V>
void core<V>::close_state_trace() {
    for (FILE **file : {&trace_hash_file, &fault_log_file, &interrupt_log_file}) {
        if (*file) fclose(*file);
        *file = nullptr;
    }
}

template<variants V>
void core<V>::configure_state_trace(const state_trace_config &options) {
    close_state_trace();
    const auto open = [](const std::string &path) -> FILE * {
        if (path.empty()) return nullptr;
        FILE *file = fopen(path.c_str(), "w");
        if (!file) {
            fprintf(stderr, "[x86-trace] cannot open %s: %s\n", path.c_str(), strerror(errno));
            std::abort();
        }
        return file;
    };
    trace_hash = 1469598103934665603ull;
    trace_blocks = fault_log_count = interrupt_log_count = 0;
    trace_hash_file = open(options.block_path);
    fault_log_file = open(options.fault_path);
    interrupt_log_file = open(options.interrupt_path);
}

template<variants V>
void core<V>::trace_note(u64 master_cycles, i64 next_event, u64 fallback_deadline) {
    const auto mix = [&](u64 v) {
        trace_hash ^= v;
        trace_hash *= 1099511628211ull;
    };
    u32 x87_tags = 0;
    u64 x87_hash = 1469598103934665603ull;
    for (u32 n = 0; n < 8; n++) {
        x87_tags |= static_cast<u32>(fpu.tag[n]) << (n * 2);
        const u64 bits = std::bit_cast<u64>(fpu.native_bank_get(n));
        x87_hash = (x87_hash ^ bits) * 1099511628211ull;
    }
    mix(regs.EAX); mix(regs.ECX); mix(regs.EDX); mix(regs.EBX);
    mix(regs.ESP); mix(regs.EBP); mix(regs.ESI); mix(regs.EDI);
    mix(regs.EIP); mix(regs.F.pack()); mix(cycles); mix(master_cycles);
    mix(static_cast<u64>(fpu.cw) | (static_cast<u64>(fpu.sw) << 16) |
        (static_cast<u64>(fpu.top) << 32) | (static_cast<u64>(x87_tags) << 40));
    mix(x87_hash);
    const u64 n = trace_blocks++;
    const auto &options = execution_options.state_trace;
    const bool windowed = options.cycles ? options.cycles->contains(master_cycles)
                                         : options.blocks.contains(n);
    if (windowed) {
        fprintf(trace_hash_file,
                "b=%llu eip=%08x a=%08x c=%08x d=%08x b2=%08x sp=%08x bp=%08x si=%08x di=%08x "
                "fl=%08x cyc=%llu mcyc=%llu next=%lld fallback=%llu "
                "xcw=%04x xsw=%04x xt=%u tags=%04x xh=%016llx "
                "h=%016llx native_prev=%08x nexit=%u neip=%08x nta=%d nx=%u xready=%u xdepth=%u",
                static_cast<unsigned long long>(n), regs.EIP, regs.EAX, regs.ECX, regs.EDX,
                regs.EBX, regs.ESP, regs.EBP, regs.ESI, regs.EDI, regs.F.pack(),
                static_cast<unsigned long long>(cycles),
                static_cast<unsigned long long>(master_cycles),
                static_cast<long long>(next_event),
                static_cast<unsigned long long>(fallback_deadline),
                fpu.cw, fpu.sw, fpu.top, x87_tags,
                static_cast<unsigned long long>(x87_hash),
                static_cast<unsigned long long>(trace_hash), native_burst_prev_eip,
                native_burst_exit_reason, native_burst_exit_eip,
                static_cast<i32>(native_top_adjust), native_executing ? 1u : 0u,
                0u, 0u);
        native_trace_prev_artifact(trace_hash_file);
        fprintf(trace_hash_file, " xwide=%02x xv=", fpu.native_wide_mask);
        for (u32 slot = 0; slot < 8; slot++) {
            fprintf(trace_hash_file, "%016llx%s",
                    static_cast<unsigned long long>(
                        std::bit_cast<u64>(fpu.native_bank_get(slot))),
                    slot == 7 ? "" : ",");
        }
        if (active_cached_block &&
            active_cached_block->cells.size() >= active_cached_block->instruction_count) {
            fprintf(trace_hash_file, " ciart=%08x ciic=%u cicells=",
                    active_cached_block->start_linear,
                    static_cast<u32>(active_cached_block->instruction_count));
            for (u32 cell_index = 0; cell_index < active_cached_block->instruction_count;
                 cell_index++) {
                const auto &cell = active_cached_block->instruction(cell_index);
                fprintf(trace_hash_file, "%02x%02x%02x%02x",
                        cell.opcode, cell.opcode2, cell.modrm, cell.rep);
                if (cell_index + 1 != active_cached_block->instruction_count)
                    fputc(',', trace_hash_file);
            }
        } else {
            fputs(" ciart=none", trace_hash_file);
        }
        if (!options.physical_ranges.empty()) {
            fputs(options.hash_memory ? " pmh=" : " pm=", trace_hash_file);
            for (const auto &[address, length] : options.physical_ranges) {
                if (options.hash_memory) {
                    u64 hash = 1469598103934665603ull;
                    bool mapped = true;
                    for (u32 offset = 0; offset < length;) {
                        const u32 physical = address + offset;
                        const u32 count = std::min<u32>(length - offset, 4096 - (physical & 4095));
                        const u8 *bytes = ram_at(physical, count);
                        if (!bytes) { mapped = false; break; }
                        u32 n = 0;
                        for (; n + sizeof(u64) <= count; n += sizeof(u64)) {
                            u64 word;
                            memcpy(&word, bytes + n, sizeof word);
                            hash = (hash ^ word) * 1099511628211ull;
                        }
                        for (; n < count; ++n) hash = (hash ^ bytes[n]) * 1099511628211ull;
                        offset += count;
                    }
                    if (mapped) fprintf(trace_hash_file, "%08x:%08x:%016llx,", address, length,
                        static_cast<unsigned long long>(hash));
                    else fprintf(trace_hash_file, "%08x:%08x:unmapped,", address, length);
                } else for (u32 offset = 0; offset < length; offset++) {
                        const u32 physical = address + offset;
                        if (const u8 *ram = ram_at(physical, 1)) fprintf(trace_hash_file, "%02x", *ram);
                        else fputs("??", trace_hash_file);
                }
            }
        }
        fputc('\n', trace_hash_file);
    } else if (n % options.checkpoint_period == 0) {
        fprintf(trace_hash_file,
                "ck=%llu h=%016llx eip=%08x cyc=%llu mcyc=%llu next=%lld fallback=%llu "
                "xsw=%04x xt=%u tags=%04x xh=%016llx\n",
                static_cast<unsigned long long>(n),
                static_cast<unsigned long long>(trace_hash), regs.EIP,
                static_cast<unsigned long long>(cycles),
                static_cast<unsigned long long>(master_cycles),
                static_cast<long long>(next_event),
                static_cast<unsigned long long>(fallback_deadline),
                fpu.sw, fpu.top, x87_tags,
                static_cast<unsigned long long>(x87_hash));
        fflush(trace_hash_file);
    }
}

template<variants V>
void core<V>::trace_frame_boundary(u64 frame, u64 master_cycles, u64 ram_hash,
                                   bool have_ram_hash) {
    if (!trace_hash_file) return;
    if (fault_log_file) fflush(fault_log_file);
    if (interrupt_log_file) fflush(interrupt_log_file);
    u64 state_hash = 1469598103934665603ull;
    const auto mix = [&](u64 value) {
        state_hash = (state_hash ^ value) * 1099511628211ull;
    };
    mix(regs.EAX); mix(regs.ECX); mix(regs.EDX); mix(regs.EBX);
    mix(regs.ESP); mix(regs.EBP); mix(regs.ESI); mix(regs.EDI);
    mix(regs.EIP); mix(regs.F.pack()); mix(cycles); mix(master_cycles);
    u32 x87_tags = 0;
    u64 x87_hash = 1469598103934665603ull;
    for (u32 n = 0; n < 8; n++) {
        x87_tags |= static_cast<u32>(fpu.tag[n]) << (n * 2);
        x87_hash = (x87_hash ^ std::bit_cast<u64>(fpu.native_bank_get(n))) *
                   1099511628211ull;
    }
    mix(static_cast<u64>(fpu.cw) | (static_cast<u64>(fpu.sw) << 16) |
        (static_cast<u64>(fpu.top) << 32) | (static_cast<u64>(x87_tags) << 40));
    mix(x87_hash);
    fprintf(trace_hash_file,
            "@frame frame=%llu blocks=%llu h=%016llx "
            "eip=%08x cyc=%llu a=%08x c=%08x d=%08x b2=%08x sp=%08x bp=%08x "
            "si=%08x di=%08x fl=%08x xsw=%04x xt=%u tags=%04x xh=%016llx "
            "s=%016llx mcyc=%llu",
            static_cast<unsigned long long>(frame),
            static_cast<unsigned long long>(trace_blocks),
            static_cast<unsigned long long>(trace_hash),
            regs.EIP, static_cast<unsigned long long>(cycles), regs.EAX, regs.ECX,
            regs.EDX, regs.EBX, regs.ESP, regs.EBP, regs.ESI, regs.EDI, regs.F.pack(),
            fpu.sw, fpu.top, x87_tags, static_cast<unsigned long long>(x87_hash),
            static_cast<unsigned long long>(state_hash),
            static_cast<unsigned long long>(master_cycles));
    if (have_ram_hash)
        fprintf(trace_hash_file, " ram=%016llx",
                static_cast<unsigned long long>(ram_hash));
    fputc('\n', trace_hash_file);
    fflush(trace_hash_file);
}

template<variants V>
void core<V>::fault_note(u8 vector, u32 err, u32 cr2, bool have_cr2) {
    if (++fault_log_count > 4'000'000) return;
    const u32 linear = segd[SEG_CS].base + regs.EIP;
    char opcode[17]{};
    for (u32 index = 0; index < 8; index++) {
        u32 physical{};
        if (!peek_translate(linear + index, physical) || !bus_access[1].read8) break;
        std::snprintf(opcode + index * 2, sizeof(opcode) - index * 2, "%02x",
                      bus_access[1].read8(bus_ptr, physical));
    }
    if (have_cr2)
        fprintf(fault_log_file, "n=%llu v=%u err=%04x cr2=%08x eip=%08x lin=%08x "
                "cs=%04x esp=%08x eax=%08x ecx=%08x edx=%08x cr0=%08x cr4=%08x "
                "cyc=%llu op=%s\n",
                static_cast<unsigned long long>(fault_log_count), vector, err, cr2, regs.EIP,
                linear, regs.CS, regs.ESP, regs.EAX, regs.ECX, regs.EDX, regs.CR0, regs.CR4,
                static_cast<unsigned long long>(cycles), opcode);
    else
        fprintf(fault_log_file, "n=%llu v=%u err=%04x eip=%08x lin=%08x "
                "cs=%04x esp=%08x eax=%08x ecx=%08x edx=%08x cr0=%08x cr4=%08x "
                "cyc=%llu op=%s\n",
                static_cast<unsigned long long>(fault_log_count), vector, err, regs.EIP,
                linear, regs.CS, regs.ESP, regs.EAX, regs.ECX, regs.EDX, regs.CR0, regs.CR4,
                static_cast<unsigned long long>(cycles), opcode);
}

template<variants V>
void core<V>::interrupt_note(u8 vector, bool nmi) {
    const u64 sched = lockstep_master_cycles ? *lockstep_master_cycles :
                      rep_master_cycles ? *rep_master_cycles : cycles;
    fprintf(interrupt_log_file,
            "n=%llu v=%u nmi=%u sched=%llu cyc=%llu cs=%04x eip=%08x "
            "eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x "
            "esi=%08x edi=%08x fl=%08x xt=%u nta=%d nx=%u xready=%u xdepth=%u\n",
            static_cast<unsigned long long>(interrupt_log_count++), vector, nmi ? 1u : 0u,
            static_cast<unsigned long long>(sched), static_cast<unsigned long long>(cycles),
            regs.CS, regs.EIP, regs.EAX, regs.ECX, regs.EDX, regs.EBX, regs.ESP, regs.EBP,
            regs.ESI, regs.EDI, regs.F.pack(), fpu.top,
            static_cast<i32>(native_top_adjust), native_executing ? 1u : 0u,
            0u, 0u);
    if (!(interrupt_log_count & 1023)) fflush(interrupt_log_file);
}

#endif
