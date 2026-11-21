#if defined(PC_CI_RUNTIME_PROFILES)
    static constexpr const char *profile_marker_name(u32 kind) {
        switch (kind) {
            case PM_PARA_ENTRY: return "para-entry";
            case PM_PARA_BODY: return "para-body";
            case PM_PARA_RETIRE: return "para-retirement";
            case PM_PARA_SCHEDULER: return "para-scheduler";
            case PM_PARA_APERTURE: return "para-aperture";
            case PM_PARA_COLD: return "para-cold-exit";
            case PM_PARA_LOOP_BOOKKEEPING: return "para-loop-bookkeeping";
            case PM_BLOCK_ENTRY: return "block-entry";
            case PM_BLOCK_BODY: return "block-body";
            case PM_BLOCK_CELL: return "cell";
            case PM_BLOCK_EPILOGUE: return "block-epilogue";
            case PM_BLOCK_BOUNDARY: return "block-boundary";
            case PM_BLOCK_SIDE_EXIT: return "block-side-exit";
            case PM_BLOCK_TRAMPOLINE: return "block-trampoline";
            case PM_DRIVER_ENTRY: return "driver-entry";
            case PM_DRIVER_VALIDATION: return "driver-native-validation";
            case PM_DRIVER_SLOW_LOOKUP: return "driver-slow-lookup";
            case PM_DRIVER_GUARD_CI: return "driver-guard-CI-handoff";
            case PM_DRIVER_OWNER_CI: return "driver-owner-CI-handoff";
            case PM_DRIVER_VALIDATE_CI: return "driver-validation-CI-handoff";
            case PM_DRIVER_HASH: return "driver-native-hash";
            case PM_NATIVE_C_SEAM: return "native-c-seam";
            case PM_NATIVE_X87_PUBLISH: return "native-x87-publication";
            case PM_DRIVER_RESUME: return "driver-resume";
            case PM_DRIVER_DEADLINE: return "driver-deadline";
            case PM_DRIVER_RETSTACK: return "driver-retstack";
            case PM_DRIVER_EDGE: return "driver-edge";
            case PM_DRIVER_APERTURE: return "driver-aperture";
            case PM_DRIVER_L1: return "driver-l1";
            case PM_DRIVER_L2: return "driver-l2";
            case PM_DRIVER_HOST_DISPATCH: return "driver-host-dispatch";
            case PM_DRIVER_RESOLVER: return "driver-resolver";
            case PM_DRIVER_EXIT: return "driver-exit";
            case PM_DRIVER_L2_WAY: return "driver-l2-way";
            case PM_DRIVER_L2_REFILL: return "driver-l2-refill";
            case PM_DRIVER_L2_MISS: return "driver-l2-miss";
            case PM_DRIVER_RESOLVER_CALL: return "driver-resolver-call";
            case PM_DRIVER_RESOLVER_RELOAD: return "driver-resolver-reload";
            case PM_ENTRY_THUNK: return "entry-thunk";
            default: return "unknown";
        }
    }

    static u64 profile_wall_ns() {
        return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()) .count());
    }

    static void retire_profile_generation(state *st) {
        if (!st->profile_map) return;
        const u64 now = profile_wall_ns();
        std::lock_guard<std::mutex> lk(st->profile_map_m);
        for (auto &rec : st->profile_records)
            if (!rec.retired_unix_ns) rec.retired_unix_ns = now;
    }

    static void record_profile_block(state *st, native_block *nb, size_t context) {
        if (!st->profile_map || !nb->machine_code || !nb->machine_code_len) return;
        profile_record rec{};
        rec.sequence = st->profile_record_seq.fetch_add(1, std::memory_order_relaxed);
        rec.generation = st->profile_generation;
        rec.born_unix_ns = profile_wall_ns();
        rec.code_base = reinterpret_cast<uintptr_t>(nb->machine_code);
        rec.code_len = nb->machine_code_len;
        rec.context = context;
        rec.guest_eip = nb->dbg_eip;
        rec.physical_start = nb->key.physical_start;
        rec.icount = nb->icount;
        rec.cfg_blocks = nb->region ? static_cast<u32>(nb->region->blocks.size()) : 0;
        rec.byte_span = nb->key.byte_span;
        rec.code_hash = nb->key.code_hash;
        rec.required_mask = nb->required_mask;
        rec.mode = nb->key.mode;
        rec.fp_variant = nb->fp_variant;
        rec.memory_tier = nb->checked_memory ? 2 : nb->checked_write ? 1 : 0;
        if (st->profile_map_code) {
            const auto *code = static_cast<const u8 *>(nb->machine_code);
            rec.code.assign(code, code + nb->machine_code_len);
        }
        rec.markers = nb->profile_markers;
        std::sort(rec.markers.begin(), rec.markers.end(), [](const auto &a, const auto &b) {
            if (a.code_offset != b.code_offset) return a.code_offset < b.code_offset;
            if (a.kind != b.kind) return a.kind < b.kind;
            return a.index < b.index;
        });
        u32 eip = nb->dbg_eip;
        rec.cells.reserve(nb->icount);
        for (u32 n = 0; n < nb->icount; n++) {
            const cell_t &cell = nb->cells[n];
            if (nb->region) eip = nb->dbg_eip + nb->region->sites[n].guest_offset;
            rec.cells.push_back({eip, cell.opcode, cell.opcode2, cell.modrm, cell.length});
            eip += cell.length;
        }
        const bool deferred = std::any_of(rec.cells.begin(), rec.cells.end(),
                                          [](const auto &cell) { return !cell.length; });
        std::lock_guard<std::mutex> lk(st->profile_map_m);
        if (auto it = st->profile_guest_snapshots.find(nb); it != st->profile_guest_snapshots.end()) {
            if (it->second.hash == rec.code_hash && !deferred)
                rec.guest_code = std::move(it->second.bytes);
            it->second.hash = 0;
        }
        if (st->profile_records.size() >= state::profile_capacity) {
            st->profile_dropped++;
            return;
        }
        st->profile_records.push_back(std::move(rec));
#if defined(__aarch64__)
        if (nb->async_entry && nb->async_entry != nb->machine_code) {
            profile_record thunk{};
            thunk.sequence = st->profile_record_seq.fetch_add(1, std::memory_order_relaxed);
            thunk.generation = st->profile_generation;
            thunk.born_unix_ns = profile_wall_ns();
            thunk.code_base = reinterpret_cast<uintptr_t>(nb->async_entry);
            thunk.code_len = 16;
            thunk.context = context;
            thunk.guest_eip = nb->dbg_eip;
            thunk.physical_start = nb->key.physical_start;
            thunk.entry_thunk = true;
            thunk.markers.push_back({0, PM_ENTRY_THUNK, 0});
            if (st->profile_records.size() < state::profile_capacity)
                st->profile_records.push_back(std::move(thunk));
            else
                st->profile_dropped++;
        }
#endif
    }

    static void record_profile_driver(state *st, void *code, size_t len,
                                      std::vector<profile_marker> markers) {
        if (!st->profile_map || !code || !len) return;
        profile_record rec{};
        rec.sequence = st->profile_record_seq.fetch_add(1, std::memory_order_relaxed);
        rec.generation = st->profile_generation;
        rec.born_unix_ns = profile_wall_ns();
        rec.code_base = reinterpret_cast<uintptr_t>(code);
        rec.code_len = len;
        rec.driver = true;
        if (st->profile_map_code) {
            const auto *bytes = static_cast<const u8 *>(code);
            rec.code.assign(bytes, bytes + len);
        }
        rec.markers = std::move(markers);
        std::sort(rec.markers.begin(), rec.markers.end(), [](const auto &a, const auto &b) {
            if (a.code_offset != b.code_offset) return a.code_offset < b.code_offset;
            if (a.kind != b.kind) return a.kind < b.kind;
            return a.index < b.index;
        });
        std::lock_guard<std::mutex> lk(st->profile_map_m);
        if (st->profile_records.size() >= state::profile_capacity) {
            st->profile_dropped++;
            return;
        }
        st->profile_records.push_back(std::move(rec));
    }

    static void dump_profile_map(state *st) {
        if (!st->profile_map || st->profile_map_path.empty()) return;
        std::lock_guard<std::mutex> lk(st->profile_map_m);
        if (st->profile_records.empty()) {
            fprintf(stderr, "[x86-native-profile] no native ranges; retaining %s\n",
                    st->profile_map_path.c_str());
            return;
        }
        FILE *f = fopen(st->profile_map_path.c_str(), "w");
        if (!f) {
            fprintf(stderr, "[x86-native-profile] cannot write %s: %s\n",
                    st->profile_map_path.c_str(), strerror(errno));
            return;
        }
        fprintf(f, "# x86-jit-native-profile-v2\n");
        fprintf(f, "# code-sidecar=%s.code\n", st->profile_map_path.c_str());
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        fprintf(f, "# cpu-layout raw_read=%lld raw_write=%lld aperture=%lld eip=%lld\n",
                (long long)st->layout.hread, (long long)st->layout.hwrite,
                (long long)st->layout.host_dispatch_aperture, (long long)st->layout.eip);
#endif
        fprintf(f,
                "# config shared-boundary=%u linkcache=%u slowlink=%u l2=%u "
                "dispatch-aperture=%u host-dispatch=%u host-dispatch-only=%u "
                "raw-read=%u raw-write=%u "
                "el1-direct-read=%u\n",
                static_cast<u32>(X86_JIT_SHARED_BOUNDARY),
                static_cast<u32>(st->linkcache), static_cast<u32>(st->slowlink),
                static_cast<u32>(static_cast<bool>(st->slcache)),
                0u,
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
                static_cast<u32>(st->host_dispatch),
                static_cast<u32>(st->host_dispatch_only),
#else
                0u, 0u,
#endif
                1u, 1u,
                static_cast<u32>(st->el1_direct_read));
        fprintf(f, "# R seq generation context type host_start host_end guest_eip physical "
                   "icount byte_span mode fp_variant memory_tier hash required_mask\n");
        fprintf(f, "# M seq code_offset kind index name\n");
        fprintf(f, "# C seq index guest_eip opcode opcode2 modrm length\n");
        fprintf(f, "# G seq hex_guest_bytes (verified code snapshot, absent if unavailable)\n");
        fprintf(f, "# T seq born_unix_ns retired_unix_ns (0=arena still live)\n");
        for (const profile_record &rec : st->profile_records) {
            fprintf(f,
                    "R\t%llu\t%llu\t%zu\t%s\t%016llx\t%016llx\t%08x\t%08x\t%u\t%u\t"
                    "%02x\t%u\t%u\t%016llx\t%016llx\n",
                    static_cast<unsigned long long>(rec.sequence),
                    static_cast<unsigned long long>(rec.generation), rec.context,
                    rec.entry_thunk ? "entry-thunk" : rec.driver ? "driver" : "block",
                    static_cast<unsigned long long>(rec.code_base),
                    static_cast<unsigned long long>(rec.code_base + rec.code_len), rec.guest_eip,
                    rec.physical_start, rec.icount, rec.byte_span, rec.mode, rec.fp_variant,
                    rec.memory_tier, static_cast<unsigned long long>(rec.code_hash),
                    static_cast<unsigned long long>(rec.required_mask));
            fprintf(f, "T\t%llu\t%llu\t%llu\n",
                    static_cast<unsigned long long>(rec.sequence),
                    static_cast<unsigned long long>(rec.born_unix_ns),
                    static_cast<unsigned long long>(rec.retired_unix_ns));
            if (!rec.driver && !rec.entry_thunk)
                fprintf(f, "Q\t%llu\t%u\n",
                        static_cast<unsigned long long>(rec.sequence), rec.cfg_blocks);
            for (const profile_marker &marker : rec.markers)
                fprintf(f, "M\t%llu\t%zu\t%u\t%u\t%s\n",
                        static_cast<unsigned long long>(rec.sequence), marker.code_offset,
                        marker.kind, marker.index, profile_marker_name(marker.kind));
            for (size_t n = 0; n < rec.cells.size(); n++) {
                const profile_cell &cell = rec.cells[n];
                fprintf(f, "C\t%llu\t%zu\t%08x\t%02x\t%02x\t%02x\t%u\n",
                        static_cast<unsigned long long>(rec.sequence), n, cell.guest_eip,
                        cell.opcode, cell.opcode2, cell.modrm, cell.length);
            }
            if (!rec.guest_code.empty()) {
                fprintf(f, "G\t%llu\t", (unsigned long long)rec.sequence);
                for (u8 byte : rec.guest_code) fprintf(f, "%02x", byte);
                fputc('\n', f);
            }
        }
        fclose(f);
        const std::string code_path = st->profile_map_path + ".code";
        if (FILE *code_file = fopen(code_path.c_str(), "wb")) {
            static constexpr char magic[16] = {'X', '8', '6', 'J', 'I', 'T', 'C', 'O', 'D', 'E', '1', '\0',
                                                '\0', '\0', '\0', '\0'};
            fwrite(magic, 1, sizeof(magic), code_file);
            const u64 count = st->profile_records.size();
            fwrite(&count, sizeof(count), 1, code_file);
            for (const profile_record &rec : st->profile_records) {
                const u64 sequence = rec.sequence;
                const u64 base = rec.code_base;
                const u64 len = rec.code.size();
                fwrite(&sequence, sizeof(sequence), 1, code_file);
                fwrite(&base, sizeof(base), 1, code_file);
                fwrite(&len, sizeof(len), 1, code_file);
                if (len) fwrite(rec.code.data(), 1, static_cast<size_t>(len), code_file);
            }
            fclose(code_file);
        } else {
            fprintf(stderr, "[x86-native-profile] cannot write %s: %s\n", code_path.c_str(),
                    strerror(errno));
        }
        fprintf(stderr, "[x86-native-profile] wrote %zu native ranges to %s (%llu over the "
                        "%zu-record capacity dropped)\n",
                st->profile_records.size(), st->profile_map_path.c_str(),
                static_cast<unsigned long long>(st->profile_dropped), state::profile_capacity);
    }
#endif
