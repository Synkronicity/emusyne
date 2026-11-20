
    struct shared_driver {
        std::string key;
        void *entry{};
    };
    static constexpr size_t MAX_SHARED_DRIVERS = 64;
    static std::mutex &shared_driver_mutex() { static std::mutex m; return m; }
    static std::vector<shared_driver> &shared_drivers() { static std::vector<shared_driver> d; return d; }

    static std::string driver_key(MIR_context_t mc, MIR_item_t fi) {
        std::string key;
        const auto put = [&](const void *p, size_t n) { key.append(static_cast<const char *>(p), n); };
        const auto put64 = [&](u64 v) { put(&v, sizeof v); };
        const auto put_name = [&](const char *s) { key += s ? s : ""; key += '\0'; };
        const MIR_func_t fn = fi->u.func;
        put64(fn->nargs);
        put64(fn->nres);
        for (VARR(MIR_var_t) *vars : {fn->vars, fn->global_vars}) {
            const size_t count = vars ? VARR_LENGTH(MIR_var_t, vars) : 0;
            put64(count);
            for (size_t n = 0; n < count; ++n) {
                const MIR_var_t var = VARR_GET(MIR_var_t, vars, n);
                put64(var.type);
                put_name(var.name);
            }
        }
        std::unordered_map<MIR_insn_t, u64> labels;
        for (auto insn = DLIST_HEAD(MIR_insn_t, fn->insns); insn; insn = DLIST_NEXT(MIR_insn_t, insn))
            if (insn->code == MIR_LABEL) labels.emplace(insn, labels.size());
        for (auto insn = DLIST_HEAD(MIR_insn_t, fn->insns); insn; insn = DLIST_NEXT(MIR_insn_t, insn)) {
            put64(insn->code);
            put64(insn->nops);
            if (insn->code == MIR_LABEL) { put64(labels.at(insn)); continue; }
            for (size_t n = 0; n < insn->nops; ++n) {
                const MIR_op_t &op = insn->ops[n];
                put64(op.mode);
                switch (op.mode) {
                case MIR_OP_REG: put64(op.u.reg); break;
                case MIR_OP_INT: case MIR_OP_UINT: put64(op.u.u); break;
                case MIR_OP_FLOAT: put(&op.u.f, sizeof op.u.f); break;
                case MIR_OP_DOUBLE: put(&op.u.d, sizeof op.u.d); break;
                case MIR_OP_REF: put_name(MIR_item_name(mc, op.u.ref)); break;
                case MIR_OP_STR: put64(op.u.str.len); put(op.u.str.s, op.u.str.len); break;
                case MIR_OP_MEM:
                    put64(op.u.mem.type); put64(op.u.mem.scale); put64(op.u.mem.alias);
                    put64(op.u.mem.nonalias); put64(op.u.mem.code_marker);
                    put64(op.u.mem.base); put64(op.u.mem.index); put64(op.u.mem.disp);
                    break;
                case MIR_OP_LABEL: put64(labels.at(op.u.label)); break;
                default: return {};
                }
            }
        }
        return key;
    }

    static bool install_shared_driver(state *st) {
#if defined(__aarch64__)
#if defined(PC_CI_RUNTIME_PROFILES)
        if (st->profile_map || st->stats) return false;
#endif
        if (test_env("PC_CI_NATIVE_UNSHARED_DRIVER")) return false;
        std::string key = driver_key(st->ctx, emit_driver(st->ctx, st));
        if (key.empty()) return false;
        std::lock_guard lock(shared_driver_mutex());
        auto &drivers = shared_drivers();
        auto found = std::find_if(drivers.begin(), drivers.end(),
                                  [&](const shared_driver &d) { return d.key == key; });
        if (found == drivers.end()) {
            if (drivers.size() >= MAX_SHARED_DRIVERS) return false;
            static MIR_context_t mc = create_mir_context();
            MIR_item_t fi = emit_driver(mc, st, static_cast<u32>(drivers.size() + 1));
            MIR_load_module(mc, fi->module);
            MIR_link(mc, MIR_set_gen_interface, nullptr);
            void *entry = MIR_gen(mc, fi);
            if (!entry) return false;
            dump_driver(fi->u.func->machine_code, fi->u.func->machine_code_len);
            drivers.push_back({std::move(key), entry});
            found = std::prev(drivers.end());
        }
        st->driver = found->entry;
        return true;
#else
        return false;
#endif
    }
