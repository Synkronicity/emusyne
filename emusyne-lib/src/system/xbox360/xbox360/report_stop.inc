// Where the CPU stopped and why: its registers, the last POST code and the instruction it stopped at.
// The guest kernel's threads, by its own lists: each hardware thread's KPCR (r13) names its current KTHREAD (+0x100), a
// KTHREAD its process (+0x84), a process its threads' list (+4), which runs through each KTHREAD at the offset found here.
// (The layouts as Xenia's kernel headers have them.)
void core::print_guest_threads() {
    const auto word = [&](u32 ea) -> u32 {
        translation t = translate(ea, access::read);
        if (t.what == translation::kind::fault) {
            // Not in this thread's translations now (another thread's stack, where its wait blocks lie): the page walk.
            PPC::core::segment seg;
            PPC::core::tlb_hit hit;
            if (!cpu().segment_lookup(ea, false, seg) || !cpu().tlb_translate(seg.vsid, ea, seg.shift, false, hit) || hit.physical + 4 > RAM_SIZE) return 0;
            const u8 *p = ram + hit.physical;
            return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
        }
        const u8 *p = bytes_at(t, 4, false);
        return p ? (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3] : 0;
    };
    std::vector<u32> seen;
    const auto was = tls_cpu;
    for (u32 t = 0; t < THREADS; ++t) {
        tls_cpu = &threads[t];
        const u32 current = word(static_cast<u32>(threads[t].regs.gpr[13]) + 0x100), process = word(current + 0x84);
        std::fprintf(stderr, "[xbox360 guest thread] hardware thread %u runs %08x of process %08x\n", t, current, process);
        const u32 head = process + 4, first = word(head);
        if (!process || !first || first == head) continue;
        u32 offset = 0;
        for (u32 o = 0x60; o < 0x120 && !offset; o += 4)
            if ((word(first - o) >> 24) == 6 && word(first - o + 0x84) == process) offset = o;
        if (!offset) continue;
        for (u32 e = first, n = 0; e && e != head && n < 300; e = word(e), ++n) {
            const u32 k = e - offset;
            if (std::find(seen.begin(), seen.end(), k) != seen.end()) continue;
            seen.push_back(k);
            std::fprintf(stderr, "[xbox360 guest thread] %08x id %x state %u priority %u start %08x on %u, waits:", k, word(k + 0x14c), word(k + 0x6c) >> 24,
                         word(k + 0x70) >> 24, word(k + 0x150), word(k + 0x8c) >> 24);
            // Its stack (where its wait blocks lie) as the hardware thread it last ran on translates it.
            const u32 its = word(k + 0xbc);
            if (its < THREADS) tls_cpu = &threads[its];
            for (u32 b = word(k + 0xa8), i = 0; b && i < 8; ++i) {
                const u32 object = word(b + 0xc);
                std::fprintf(stderr, " %08x (type %x signal %x)", object, word(object) >> 24, word(object + 4));
                const u32 next = word(b + 0x10);
                if (next == word(k + 0xa8) || next == b) break;
                b = next;
            }
            std::fprintf(stderr, "\n[xbox360 guest thread]   words:");
            for (u32 o = 0; o < 0x180; o += 4) std::fprintf(stderr, " %x", word(k + o));
            std::fprintf(stderr, "\n");
            print_back_chain(word(k + 0x64));
            tls_cpu = &threads[t];
        }
    }
    tls_cpu = was;
}

// The stack's back chain: each frame's first word is the caller's r1, and the 360's compiler saves
// the return address 8 bytes below that (stw r12,-8(r1) before stwu). Read through the running
// thread's translation.
void core::print_back_chain(u64 frame) {
    auto word = [&](u64 ea, u32 &value) {
        const translation t = translate(ea, access::read);
        const u8 *p = nullptr;
        if (t.what == translation::kind::fault) {
            // (Another thread's stack, not in this one's translations now: the page walk.)
            PPC::core::segment seg;
            PPC::core::tlb_hit hit;
            if (!cpu().segment_lookup(ea, false, seg) || !cpu().tlb_translate(seg.vsid, ea, seg.shift, false, hit) || hit.physical + 4 > RAM_SIZE) return false;
            p = ram + hit.physical;
        } else {
            p = bytes_at(t, 4, false);
        }
        if (!p) return false;
        value = (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
        return true;
    };
    std::fprintf(stderr, "[xbox360]   back chain from %08llx:", static_cast<unsigned long long>(frame));
    for (int depth = 0; depth < 24; ++depth) {
        u32 caller = 0, saved_lr = 0;
        if (!word(frame, caller)) {
            std::fprintf(stderr, " (%08llx does not translate)", static_cast<unsigned long long>(frame));
            break;
        }
        if (!caller || caller <= frame || caller - frame > 0x10000) {
            std::fprintf(stderr, " (ends: %08x)", caller);
            break;
        }
        if (!word(caller - 8, saved_lr)) break;
        std::fprintf(stderr, " %08x", saved_lr);
        frame = caller;
    }
    std::fprintf(stderr, "\n");
}

// The 4 KB above a stack pointer, each word that looks like code (the kernel's 0x80000000-0x801FFFFF,
// a title's 0x82000000-0x8FFFFFFF) with its offset: the saved LRs and the saved context of an
// exception (SRR0, LR, CTR) a back chain does not walk through. Dishonored's bug check 1Eh (an
// instruction fetch at a garbage address, 1 run in 4 or so) is what it was added for.
void core::print_stack_code_words(u64 sp) {
    std::fprintf(stderr, "[xbox360]   code-like words above %08llx:", static_cast<unsigned long long>(sp));
    u32 shown = 0;
    for (u64 at = sp & ~3ull; at < (sp & ~3ull) + 0x1000 && shown < 96; at += 4) {
        const translation t = translate(at, access::read);
        if (t.what == translation::kind::fault) break;
        const u8 *p = bytes_at(t, 4, false);
        if (!p) break;
        const u32 v = (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
        if ((v >= 0x80000000u && v < 0x80200000u) || (v >= 0x82000000u && v < 0x90000000u)) {
            std::fprintf(stderr, "%s+%llx:%08x", shown % 8 ? " " : "\n[xbox360]     ", static_cast<unsigned long long>(at - sp), v);
            ++shown;
        }
    }
    std::fprintf(stderr, "\n");
}

// New translation generations by cause (generation_causes): since `from` a second over `secs`, or
// in all where `from` is null.
void core::print_generation_causes(const std::array<u64, GEN_CAUSES> *from, double secs) {
    static constexpr const char *names[GEN_CAUSES] = {"",           "a segment",          "every segment",    "HRMOR",
                                                      "the context", "TLB, no host layer", "TLB, VSID-0 count to or from 0",      "TLB, past its segment",
                                                      "TLB, a VSID many EAs reach",              "TLB, across 4 GB"};
    char line[600];
    int n = std::snprintf(line, sizeof line, "%s", from ? "[xbox360 profile]   new generations a second by cause:" : "[xbox360] new translation generations by cause:");
    bool any = false;
    for (u32 k = 1; k < GEN_CAUSES; ++k) {
        const u64 count = generation_causes[k] - (from ? (*from)[k] : 0);
        if (!count || n >= static_cast<int>(sizeof line)) continue;
        any = true;
        n += from ? std::snprintf(line + n, sizeof line - n, " %s %.0f;", names[k], count / secs)
                  : std::snprintf(line + n, sizeof line - n, " %s %llu;", names[k], static_cast<unsigned long long>(count));
    }
    if (any) std::fprintf(stderr, "%s\n", line);
    if (!from) {
        std::fprintf(stderr, "[xbox360] TLB entry changes taken page by page: %llu; %llu mappings refused as the core's other thread had changed their translation\n",
                     static_cast<unsigned long long>(precise_tlb_changes.load()), static_cast<unsigned long long>(translations_overtaken.load()));
        static constexpr const char *regs[3] = {"LPCR", "LPIDR", "HID6"};
        for (u32 r = 0; r < 3; ++r)
            if (const u64 same = context_writes[r][0].load(), changed = context_writes[r][1].load(); same || changed)
                std::fprintf(stderr, "[xbox360]   %s written %llu times: %llu changed what translations depend on (a new generation each)\n", regs[r],
                             static_cast<unsigned long long>(same + changed), static_cast<unsigned long long>(changed));
        std::vector<std::pair<u64, u64>> pcs(context_change_pcs.begin(), context_change_pcs.end());
        std::sort(pcs.begin(), pcs.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        for (size_t i = 0; i < pcs.size() && i < 6; ++i)
            std::fprintf(stderr, "[xbox360]     changed at %016llx: %llu\n", static_cast<unsigned long long>(pcs[i].first),
                         static_cast<unsigned long long>(pcs[i].second));
    }
}

void core::report_stop() {
    std::atomic_ref<bool>(stop_reported).store(true, std::memory_order_release);
    if (!census.empty()) print_census();
    if (ci_enabled) ci.print_stats();
    print_host_calls();
    print_generation_causes(nullptr, 0);
    const auto &r = cpu().regs;
    std::fprintf(stderr, "[xbox360] thread %u stopped after %llu of its instructions (%llu cycles in all): %s\n", r.pir,
                 static_cast<unsigned long long>(cpu().cycles), static_cast<unsigned long long>(machine_cycles),
                 cpu().stop_reason);
    for (const auto &c : threads)
        if (&c != &cpu())
            std::fprintf(stderr, "[xbox360]   thread %u %s  pc %016llx  %llu instructions, %llu interrupts\n",
                         c.regs.pir, c.suspended ? (ever_ran[c.regs.pir] ? "suspended" : "not started") : "running",
                         static_cast<unsigned long long>(c.regs.pc), static_cast<unsigned long long>(c.cycles),
                         static_cast<unsigned long long>(c.interrupts_taken));
    std::fprintf(stderr, "[xbox360]   thread %u took %llu interrupts\n", r.pir,
                 static_cast<unsigned long long>(cpu().interrupts_taken));
    if (!firmware_ready) return;
    std::fprintf(stderr, "[xbox360]   POST %02x  pc %016llx  lr %016llx  ctr %016llx\n", post,
                 static_cast<unsigned long long>(r.pc), static_cast<unsigned long long>(r.lr),
                 static_cast<unsigned long long>(r.ctr));
    std::fprintf(stderr, "[xbox360]   msr %016llx  cr %08x  xer %08x\n", static_cast<unsigned long long>(r.msr),
                 r.cr_value(), r.xer);
    for (u32 i = 0; i < 32; i += 4)
        std::fprintf(stderr, "[xbox360]   r%-2u %016llx  r%-2u %016llx  r%-2u %016llx  r%-2u %016llx\n", i,
                     static_cast<unsigned long long>(r.gpr[i]), i + 1, static_cast<unsigned long long>(r.gpr[i + 1]),
                     i + 2, static_cast<unsigned long long>(r.gpr[i + 2]), i + 3,
                     static_cast<unsigned long long>(r.gpr[i + 3]));
    // XBOX360_RAM_DUMP=path writes RAM there as it stands, to read the code that ran.
    // XBOX360_RAM_DUMP_BYTES=N writes only RAM's first N bytes.
    if (const char *path = test_env("XBOX360_RAM_DUMP"); path && ram) {
        u64 bytes = RAM_SIZE;
        if (const char *limit = test_env("XBOX360_RAM_DUMP_BYTES")) bytes = std::min<u64>(RAM_SIZE, std::strtoull(limit, nullptr, 0));
        if (FILE *f = std::fopen(path, "wb")) {
            const size_t written = std::fwrite(ram, 1, bytes, f);
            const bool closed = std::fclose(f) == 0;
            if (written == bytes && closed) {
                std::fprintf(stderr, "[xbox360]   RAM written to %s\n", path);
            } else {
                std::remove(path);
                std::fprintf(stderr, "[xbox360]   RAM NOT written to %s: %zu of %llu bytes went out (disk full?)\n", path,
                             written, static_cast<unsigned long long>(bytes));
            }
        } else {
            std::fprintf(stderr, "[xbox360]   cannot write RAM to %s\n", path);
        }
    }
    // XBOX360_STOP_CHAIN=address[,address...]: each a frame to follow besides r1's (another thread's
    // stack, found from a pointer into it).
    std::vector<u64> chains{r.gpr[1]};
    for (const char *from = test_env("XBOX360_STOP_CHAIN"); from && *from;) {
        char *end = nullptr;
        const u64 at = std::strtoull(from, &end, 0);
        if (end == from) break;
        chains.push_back(at);
        from = *end == ',' ? end + 1 : end;
    }
    for (u64 frame : chains) print_back_chain(frame);
    auto word = [&](u64 ea, u32 &value) {
        const translation t = translate(ea, access::read);
        if (t.what == translation::kind::fault) return false;
        const u8 *p = bytes_at(t, 4, false);
        if (!p) return false;
        value = (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
        return true;
    };
    // XBOX360_STOP_WORDS=address,count[;address,count...] prints count words of guest memory from
    // each address.
    for (const char *spec = test_env("XBOX360_STOP_WORDS"); spec && *spec;) {
        char *end = nullptr;
        u64 at = std::strtoull(spec, &end, 0) & ~3ull;
        if (end == spec) break;
        u64 count = 64;
        if (*end == ',') count = std::strtoull(end + 1, &end, 0);
        for (u64 n = 0; n < count; ++n, at += 4) {
            u32 value = 0;
            if (n % 8 == 0) std::fprintf(stderr, "%s[xbox360]   %08llx:", n ? "\n" : "", static_cast<unsigned long long>(at));
            if (word(at, value)) std::fprintf(stderr, " %08x", value);
            else std::fprintf(stderr, " --------");
        }
        std::fprintf(stderr, "\n");
        spec = *end == ';' ? end + 1 : end;
    }
    // XBOX360_STOP_DUMP=address,length,path[;...] writes each virtual range to a file, translated a
    // page at a time from the stopped thread's view (zeros where a page does not translate).
    for (const char *spec = test_env("XBOX360_STOP_DUMP"); spec && *spec;) {
        char *end = nullptr;
        const u64 from = std::strtoull(spec, &end, 0);
        if (end == spec || *end != ',') break;
        const u64 length = std::strtoull(end + 1, &end, 0);
        if (*end != ',') break;
        const char *path = end + 1;
        const char *stop = std::strchr(path, ';');
        const std::string file(path, stop ? static_cast<size_t>(stop - path) : std::strlen(path));
        std::vector<u8> bytes(length);
        u64 missing = 0;
        for (u64 at = 0; at < length; at += 4) {
            u32 value = 0;
            if (!word(from + at, value)) {
                ++missing;
                continue;
            }
            for (u32 i = 0; i < 4 && at + i < length; ++i) bytes[at + i] = static_cast<u8>(value >> (24 - 8 * i));
        }
        if (FILE *f = std::fopen(file.c_str(), "wb")) {
            std::fwrite(bytes.data(), 1, bytes.size(), f);
            std::fclose(f);
            std::fprintf(stderr, "[xbox360]   %08llx+%llx written to %s (%llu words did not translate)\n", static_cast<unsigned long long>(from),
                         static_cast<unsigned long long>(length), file.c_str(), static_cast<unsigned long long>(missing));
        }
        spec = stop ? stop + 1 : path + file.size();
    }
    // The display's timing and viewport as the CPU wrote them (the kernel's line waits read them).
    std::fprintf(stderr, "[xbox360]   display:");
    for (u32 offset : {0x6000u, 0x6004u, 0x6008u, 0x600cu, 0x6010u, 0x6014u, 0x6018u, 0x601cu, 0x6020u, 0x6534u, 0x6538u, 0x653cu, 0x6540u, 0x6544u, 0x6580u, 0x6584u}) {
        u32 value = 0;
        std::fprintf(stderr, " +%x %s", offset, xenos_gpu.display_value(offset, value) ? "" : "(unwritten)");
        std::fprintf(stderr, "%x", value);
    }
    std::fprintf(stderr, "\n");
    if (const translation t = translate(r.pc, access::fetch); t.what != translation::kind::fault)
        if (const u8 *p = bytes_at(t, 4, false)) {
            const u32 op = (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
            char text[80];
            PPC::disassemble(op, r.pc, text, sizeof text);
            std::fprintf(stderr, "[xbox360]   at pc: %08x  %s\n", op, text);
        }
}
