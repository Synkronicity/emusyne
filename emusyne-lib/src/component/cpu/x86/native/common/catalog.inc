    struct catalog_file_header {
        char magic[8]{};
        u32 version{};
        u32 cell_size{};
        u64 build_id{};
        u64 config_id{};
        u64 count{};
    };
    struct catalog_file_record {
        u32 physical_start{};
        u64 code_hash{};
        u16 instruction_count{};
        u16 byte_span{};
        u8 mode{};
        u8 fp_variant{};
        u8 memory_tier{};
        u8 snap_x87mode{};
        u32 compiled_linear{};
        u64 snap_mask{};
        u64 modeled_sum{};
        u64 order{};
        u32 dbg_eip{};
        u32 rs_fallthrough{};
        u8 mutates_mask{};
        u8 rs_call{};
        u8 rs_ret{};
        u8 reserved{};
        u64 checksum{};
    };
    static u64 catalog_hash_bytes(u64 h, const void *data, size_t size) {
        return code_hashing::append(h, static_cast<const u8 *>(data), size);
    }

    static u64 catalog_build_id() {
        static constexpr u64 SNAPSHOT_ABI = 7;
        const u64 sizes[] = {
            SNAPSHOT_ABI, static_cast<u64>(V), code_hashing::format, sizeof(cell_t), alignof(cell_t), sizeof(native_block),
            sizeof(x86_mir_layout), UINT64_C(0x0102030405060708),
        };
        u64 h = code_hashing::seed;
        return catalog_hash_bytes(h, sizes, sizeof(sizes));
    }

    static cell_t catalog_encode_cell(const cell_t &cell) {
        cell_t out = cell;
        out.exec = nullptr;
        return out;
    }

    static void catalog_decode_cell(cell_t &cell) {
        cell.exec = nullptr;
    }

    static bool catalog_portable_block(state *st, const native_block *nb) {
        if (nb->region || !nb->icount || nb->cells.size() < nb->icount ||
            !nb->key.byte_span || nb->key.byte_span > 4096 ||
            (nb->key.physical_start & 0xfffu) + nb->key.byte_span > 0x1000u ||
            (nb->checked_write && !nb->checked_memory) ||
            !nb->checked_write_cells.empty() || !nb->checked_memory_cells.empty() ||
            !nb->sse_exact_cells.empty()) return false;
        for (u32 n = 0; n < nb->icount; n++) {
            if (nb->cells[n].opcode == 0x0F && nb->cells[n].opcode2 == 0xFF) return false;
            if (!classify(nb->cells[n]) && !x87_fast_eligible(st, nb->cells[n]) &&
                !wait_inline_eligible(nb->cells[n]) &&
                !flagop_inline_eligible(nb->cells[n],
                                        static_cast<u8>((nb->key.mode >> 3) & 3)) &&
                !pusha_popa_inline_eligible(nb->cells[n]))
                return false;
        }
        return true;
    }

    static u64 catalog_config_id(const state *st) {
        const u64 values[] = {
            st->ccall, st->x87fast, st->x87inline, st->x87bulkspill,
            st->retstack, st->x87notemode, st->x87precision,
            st->el1_direct_read, st->write_through_mask, st->timestamp_tick_divisor, st->xbox_cpuid,
            st->timestamp_rate_numerator,
            st->fault_site_meta, X86_JIT_SHARED_BOUNDARY, X86_JIT_GPR_PIN,
            X86_JIT_GPR_PIN_CALLER, X86_JIT_FLAG_NZCV, X86_JIT_NZCV_CFG,
            UINT64_C(0x736f757263652d32),
        };
        return catalog_hash_bytes(code_hashing::seed, values, sizeof(values));
    }

    static catalog_key make_catalog_key(const native_block *nb, u32 compiled_linear) {
        return {nb->key, compiled_linear, nb->fp_variant,
                static_cast<u8>(nb->checked_memory ? 2 : nb->checked_write ? 1 : 0)};
    }

    static void catalog_clear_loaded(state *st) {
        st->catalog_stop.store(true, std::memory_order_release);
        st->catalog_lookup.clear();
        st->catalog_compile_order.clear();
        st->catalog_owned.clear();
        st->catalog_load_attempted = false;
        st->catalog_loaded = false;
        st->catalog_started = false;
        st->catalog_next.store(0, std::memory_order_relaxed);
    }

    static void catalog_load(state *st) {
        static_assert(std::is_trivially_copyable_v<cell_t>);
        if (st->catalog_path.empty() || st->catalog_load_attempted) return;
        st->catalog_load_attempted = true;
        FILE *f = fopen(st->catalog_path.c_str(), "rb");
        if (!f) {
            fprintf(stderr, "[x86-native-catalog] cold: %s\n", st->catalog_path.c_str());
            return;
        }
        catalog_file_header h{};
        const char expected[8] = {'E', 'X', '8', '6', 'C', 'A', 'T', '1'};
        const bool header_ok = fread(&h, sizeof(h), 1, f) == 1 &&
                               memcmp(h.magic, expected, sizeof(expected)) == 0 &&
                               h.version == 4 && h.cell_size == sizeof(cell_t) &&
                               h.build_id == catalog_build_id() &&
                               h.config_id == catalog_config_id(st) &&
                               h.count <= state::CAP;
        if (!header_ok) {
            fprintf(stderr, "[x86-native-catalog] ignored incompatible/corrupt %s\n",
                    st->catalog_path.c_str());
            fclose(f);
            return;
        }
        const size_t count = std::min<size_t>(h.count, st->catalog_limit);
        st->catalog_owned.reserve(count);
        st->catalog_compile_order.reserve(count);
        for (size_t n = 0; n < count; n++) {
            catalog_file_record r{};
            if (fread(&r, sizeof(r), 1, f) != 1 || !r.instruction_count ||
                r.instruction_count > 4096 || r.fp_variant >= FPV_COUNT ||
                !r.byte_span || r.byte_span > 4096 ||
                (r.physical_start & 4095u) + r.byte_span > 4096u ||
                (r.memory_tier != 0 && r.memory_tier != 2)) {
                catalog_clear_loaded(st);
                st->catalog_load_attempted = true;
                fprintf(stderr, "[x86-native-catalog] truncated/corrupt record in %s\n",
                        st->catalog_path.c_str());
                fclose(f);
                return;
            }
            auto nb = std::make_unique<native_block>();
            nb->key = {.physical_start = r.physical_start, .code_hash = r.code_hash,
                       .instruction_count = r.instruction_count, .byte_span = r.byte_span,
                       .mode = r.mode};
            nb->icount = r.instruction_count;
            nb->fp_variant = r.fp_variant;
            nb->checked_write = r.memory_tier >= 1;
            nb->checked_memory = r.memory_tier >= 2;
            nb->snap_x87mode = r.snap_x87mode;
            nb->snap_mask = r.snap_mask;
            nb->modeled_sum = r.modeled_sum;
            nb->catalog_compiled_linear = r.compiled_linear;
            nb->catalog_priority = r.order;
            nb->dbg_eip = r.dbg_eip;
            nb->mutates_mask = r.mutates_mask != 0;
            nb->rs_call = r.rs_call;
            nb->rs_ret = r.rs_ret;
            nb->rs_fallthrough = r.rs_fallthrough;
            nb->cells.resize(static_cast<size_t>(r.instruction_count) + 1);
            nb->source_count = 1;
            nb->source_span_start[0] = r.physical_start;
            nb->source_span_end[0] = r.physical_start + r.byte_span;
            if (fread(nb->cells.data(), sizeof(cell_t), r.instruction_count, f) !=
                r.instruction_count) {
                catalog_clear_loaded(st);
                st->catalog_load_attempted = true;
                fprintf(stderr, "[x86-native-catalog] truncated cells in %s\n",
                        st->catalog_path.c_str());
                fclose(f);
                return;
            }
            const u64 expected_checksum = r.checksum;
            r.checksum = 0;
            u64 checksum = catalog_hash_bytes(code_hashing::seed, &r, sizeof(r));
            checksum = catalog_hash_bytes(checksum, nb->cells.data(), sizeof(cell_t) * r.instruction_count);
            if (checksum != expected_checksum || !catalog_portable_block(st, nb.get())) {
                catalog_clear_loaded(st);
                st->catalog_load_attempted = true;
                fclose(f);
                fprintf(stderr, "[x86-native-catalog] ignored corrupt/unsupported snapshot in %s\n",
                        st->catalog_path.c_str());
                return;
            }
            for (auto &cell : nb->cells) catalog_decode_cell(cell);
            nb->wait_loop = wait_loop_shape(*nb);
            bool shadow_successor_pending = false;
            for (const auto &cell : nb->cells) {
                nb->synchronous_exit |= C::decoded_cell_may_set_synchronous_exit(
                    cell, false);
                if (cell.prefix_cycles & C::decoded_cell_shadow_successor)
                    shadow_successor_pending = false;
                if (C::decoded_cell_starts_interrupt_shadow(cell))
                    shadow_successor_pending = true;
            }
            nb->synchronous_exit |= shadow_successor_pending;
            const catalog_key key{nb->key, r.compiled_linear, r.fp_variant, r.memory_tier};
            if (st->catalog_lookup.contains(key)) continue;
            const size_t index = st->catalog_owned.size();
            st->catalog_compile_order.push_back(nb.get());
            st->catalog_owned.push_back(std::move(nb));
            st->catalog_lookup.emplace(key, index);
        }
        fclose(f);
        st->catalog_loaded = !st->catalog_compile_order.empty();
        fprintf(stderr, "[x86-native-catalog] loaded %zu ordered snapshots from %s\n",
                st->catalog_compile_order.size(), st->catalog_path.c_str());
    }

    static std::unique_ptr<native_block> catalog_take(state *st, const key_t &key,
                                                       u32 compiled_linear, u8 fp_variant,
                                                       u8 memory_tier) {
        if (!st->catalog_loaded || !st->catalog_started) return {};
        const catalog_key ck{key, compiled_linear, fp_variant, memory_tier};
        const auto found = st->catalog_lookup.find(ck);
        if (found == st->catalog_lookup.end()) {
            st->catalog_misses++;
            return {};
        }
        const size_t index = found->second;
        st->catalog_lookup.erase(found);
        if (index >= st->catalog_owned.size() || !st->catalog_owned[index]) return {};
        native_block *candidate = st->catalog_owned[index].get();
        u8 ownership = 0;
        for (;;) {
            u8 cs = candidate->catalog_state.load(std::memory_order_acquire);
            if (cs == 0) {
                if (candidate->catalog_state.compare_exchange_weak(
                        cs, 3, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    ownership = 3;
                    break;
                }
                continue;
            }
            if (cs == 1) {
                std::this_thread::yield();
                continue;
            }
            ownership = cs;
            break;
        }
        if (st->catalog_owned[index]->async_state.load(std::memory_order_acquire) == 3) {
            return {};
        }
        auto nb = std::move(st->catalog_owned[index]);
        if (nb->catalog_current_order == UINT64_MAX)
            nb->catalog_current_order =
                st->catalog_current_seq.fetch_add(1, std::memory_order_relaxed);
        st->catalog_hits++;
        if (ownership == 3) st->catalog_live_steals++;
        else if (ownership == 2) st->catalog_inflight_hits++;
        else if (ownership == 4) st->catalog_ready_hits++;
        return nb;
    }

    static void catalog_start(C *c, state *st) {
#if defined(__aarch64__)
        if (!X86_JIT_SHARED_BOUNDARY || !st->async || !c->code_page_version || !st->catalog_loaded ||
            st->catalog_started || st->catalog_compile_order.empty()) return;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        if (st->host_dispatch && !c->native_host_dispatch_backend_available()) return;
#endif
        if (!st->layout_ready) {
            install_native_pointers(c);
            st->layout = make_layout(c);
            st->layout_ready = true;
            build_driver(c, st);
        }
        st->catalog_stop.store(false, std::memory_order_release);
        st->catalog_next.store(0, std::memory_order_relaxed);
        st->catalog_started = true;
        const size_t total = std::min(st->catalog_compile_order.size(), st->catalog_limit);
        for (size_t n = 0; n < total; n++) {
            native_block *nb = st->catalog_compile_order[n];
            if (!nb) continue;
            nb->owner_vp = &c->code_page_version[nb->key.physical_start >> 12];
        }
        const size_t available = st->worker_ctx.size();
        const size_t default_jobs = available > 1 ? available - 1 : available;
        const size_t jobs = std::min(total, st->catalog_workers
                                               ? std::min(st->catalog_workers, available)
                                               : default_jobs);
        if (!jobs) return;
        ensure_worker_contexts(st);
        st->submitted.fetch_add(jobs, std::memory_order_acq_rel);
        for (size_t job = 0; job < jobs; job++) {
            g_work_pool.submit_low([st](i32 wid) {
#if defined(__APPLE__)
                pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0);
#endif
                const size_t ctx_index = static_cast<size_t>(wid) < st->worker_ctx.size()
                                             ? static_cast<size_t>(wid) : 0;
                while (!st->catalog_stop.load(std::memory_order_acquire)) {
                    const size_t n = st->catalog_next.fetch_add(1, std::memory_order_relaxed);
                    if (n >= std::min(st->catalog_compile_order.size(), st->catalog_limit)) break;
                    native_block *nb = st->catalog_compile_order[n];
                    if (!nb) continue;
                    u8 available = 0;
                    if (!nb->catalog_state.compare_exchange_strong(
                            available, 1, std::memory_order_acq_rel,
                            std::memory_order_acquire))
                        continue;
                    nb->async_state.store(1, std::memory_order_release);
                    nb->catalog_state.store(2, std::memory_order_release);
                    const bool ok = catalog_portable_block(st, nb) && supported_block(st, nb) &&
                        (!st->para_only ||
                         try_compile_para(st->worker_ctx[ctx_index], st, nb, ctx_index + 1));
                    if (ok) {
                        compile_in(st->worker_ctx[ctx_index], st, nb, ctx_index + 1);
                        st->catalog_compiled.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        st->catalog_rejected.fetch_add(1, std::memory_order_relaxed);
                    }
                    nb->async_state.store(ok ? 2 : 3, std::memory_order_release);
                    nb->catalog_state.store(4, std::memory_order_release);
                }
#if defined(__APPLE__)
                pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
                on_complete(st);
            });
        }
        fprintf(stderr,
                "[x86-native-catalog] started %zu workers for %zu snapshots "
                "(%zu pool workers remain available for live/high-priority work)\n",
                jobs, total, available > jobs ? available - jobs : 0);
#else
#endif
    }

    static void catalog_save(state *st) {
        if (st->catalog_path.empty()) return;
        std::vector<native_block *> blocks;
        blocks.reserve(st->catalog_compile_order.size() + st->cache.size());
        std::unordered_set<catalog_key, catalog_key_hash> seen;
        const auto add = [&](native_block *nb, u32 linear) {
            if (!nb || nb->region || nb->cells.size() < nb->icount || !nb->icount ||
                nb->async_state.load(std::memory_order_relaxed) == 3 || nb->state == 2 ||
                (nb->checked_write && !nb->checked_memory) ||
                !catalog_portable_block(st, nb)) return;
            const catalog_key key = make_catalog_key(nb, linear);
            if (seen.insert(key).second) blocks.push_back(nb);
        };
        for (native_block *nb : st->catalog_compile_order)
            if (nb) add(nb, nb->catalog_compiled_linear);
        for (auto &[key, family] : st->cache) {
            if (!family) continue;
            for (auto &precision : family->artifact)
                for (auto &artifact : precision) add(artifact.get(), family->compiled_linear);
        }
        std::sort(blocks.begin(), blocks.end(), [](const native_block *a, const native_block *b) {
            const bool ac = a->catalog_current_order != UINT64_MAX;
            const bool bc = b->catalog_current_order != UINT64_MAX;
            if (ac != bc) return ac;
            const u64 ao = ac ? a->catalog_current_order : a->catalog_priority;
            const u64 bo = bc ? b->catalog_current_order : b->catalog_priority;
            return ao < bo;
        });
        if (blocks.size() > st->catalog_limit) blocks.resize(st->catalog_limit);
        if (blocks.empty()) {
            fprintf(stderr, "[x86-native-catalog] no live snapshots; retaining %s\n",
                    st->catalog_path.c_str());
            return;
        }
        const std::string tmp = st->catalog_path + ".tmp";
        FILE *f = fopen(tmp.c_str(), "wb");
        if (!f) {
            fprintf(stderr, "[x86-native-catalog] cannot write %s\n", tmp.c_str());
            return;
        }
        catalog_file_header h{};
        const char magic[8] = {'E', 'X', '8', '6', 'C', 'A', 'T', '1'};
        memcpy(h.magic, magic, sizeof(magic));
        h.version = 4;
        h.cell_size = sizeof(cell_t);
        h.build_id = catalog_build_id();
        h.config_id = catalog_config_id(st);
        h.count = blocks.size();
        bool ok = fwrite(&h, sizeof(h), 1, f) == 1;
        u64 order = 0;
        for (native_block *nb : blocks) {
            catalog_file_record r{
                .physical_start = nb->key.physical_start,
                .code_hash = nb->key.code_hash,
                .instruction_count = static_cast<u16>(nb->icount),
                .byte_span = nb->key.byte_span,
                .mode = nb->key.mode,
                .fp_variant = nb->fp_variant,
                .memory_tier = static_cast<u8>(nb->checked_memory ? 2 : nb->checked_write ? 1 : 0),
                .snap_x87mode = nb->snap_x87mode,
                .compiled_linear = nb->catalog_compiled_linear,
                .snap_mask = nb->snap_mask,
                .modeled_sum = nb->modeled_sum,
                .order = order++,
                .dbg_eip = nb->dbg_eip,
                .rs_fallthrough = nb->rs_fallthrough,
                .mutates_mask = static_cast<u8>(nb->mutates_mask),
                .rs_call = nb->rs_call,
                .rs_ret = nb->rs_ret,
            };
            std::vector<cell_t> encoded;
            encoded.reserve(nb->icount);
            for (u32 n = 0; n < nb->icount; ++n) encoded.push_back(catalog_encode_cell(nb->cells[n]));
            r.checksum = catalog_hash_bytes(code_hashing::seed, &r, sizeof(r));
            r.checksum = catalog_hash_bytes(r.checksum, encoded.data(), encoded.size() * sizeof(cell_t));
            ok = ok && fwrite(&r, sizeof(r), 1, f) == 1;
            for (u32 n = 0; ok && n < nb->icount; n++) {
                ok = fwrite(&encoded[n], sizeof(cell_t), 1, f) == 1;
            }
            if (!ok) break;
        }
        ok = fclose(f) == 0 && ok;
        if (ok) {
            ok = rename(tmp.c_str(), st->catalog_path.c_str()) == 0;
        }
        if (!ok) remove(tmp.c_str());
        fprintf(stderr, "[x86-native-catalog] %s %zu ordered snapshots to %s\n",
                ok ? "saved" : "failed to save", blocks.size(), st->catalog_path.c_str());
    }
