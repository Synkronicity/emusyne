    const layout &L;
    bool sf;
    buffer a;
    // Guest register state: its host register, whether loaded (equal to memory), whether dirty.
    u8 host[32];
    u32 loaded{}, dirty{};
    // Host registers of the pool not holding a guest register; when none is free, the least
    // recently used guest register the current instruction does not touch is evicted.
    u32 free_count{POOL_SIZE};
    u8 free_regs[POOL_SIZE];
    u32 last_use[32]{};
    u32 clock{};
    u32 pinned{};
    bool uses_fp{}, uses_vec{};
    // Exits in the middle of the block, their budget refunds patched once the count is known:
    // (the add's position, the instruction after which it leaves).
    // (the add's position, the instruction after which it leaves, its segment).
    std::vector<std::array<u32, 3>> refunds;
    std::vector<site> sites;
    // Free running's layout (rule 1): no budget in native code (x15 unused). A block's one check is
    // its entry's guard store, to its class's page (G0 integer, G1 FP, G2 VMX, G3 both), which a
    // kick arms as well as an off context: time to exit. Back edges store to it too (8 bytes on, so
    // the handler knows one), their registers' map a site.
    bool free{};
    // A unit's guard before its first instruction, not at the block's entry (XBOX360_JIT_UNIT_GUARDS=0: at the entry, as before
    // 2026-12-24): one store to the unit's page (UNIT_GUARD) before the first FP instruction, one before the first VMX one and,
    // apart, before the first VMX load, store or move (MOVE_GUARD: those need MSR[VEC] alone, not VSCR[NJ]), as the x86-64
    // tier's. An entry guard for the units a block uses fired whether or not its path reached them: with the kernel turning
    // FP and VMX on lazily, at the first instruction that needs one, a block whose FP was on a path not taken left at its
    // entry every time it ran with the unit off (Mass Effect's loads: 870,000 such exits a second). `fp_on` and the rest: the
    // stores made so far on this path.
    bool unit_guards{}, fp_on{}, vec_on{}, vec_moves{};
    // Which kinds of store the block has on any of its paths (a side tail starts its own afresh): the check that each unit
    // its emitters use has its guard somewhere (compile_pass's inline_units).
    bool fp_seen{}, vec_seen{}, moves_seen{};
    void unit_guard(u32 op, u32 index) {
        const op_entry *e = PPC::decode(op);
        if (!e || !e->name) return;
        const std::string_view name = e->name;
        const u32 primary = op >> 26;
        const bool vec = primary == 4 || primary == 5 || primary == 6 || (primary == 31 && (name.starts_with("lv") || name.starts_with("stv"))),
                   fp = primary == 59 || primary == 63 || name.starts_with("lf") || name.starts_with("stf");
        const auto is = [&](std::initializer_list<std::string_view> starts) {
            return std::any_of(starts.begin(), starts.end(), [&](std::string_view s) { return name.starts_with(s); });
        };
        const bool moves = vec && is({"lv", "stv", "mfvscr", "mtvscr", "vor", "vand", "vxor", "vnor", "vsel", "vperm", "vsldoi", "vsplt", "vmrg"});
        if ((!vec && !fp) || (fp && fp_on) || (vec && vec_on) || (moves && vec_moves)) return;
        (fp ? fp_on : moves ? vec_moves : vec_on) = true;
        (fp ? fp_seen : moves ? moves_seen : vec_seen) = true;
        note_site(index);
        a.str_off(ZR, RS, 4096 * (1 + (vec ? G_VEC : G_FP)) + (moves ? MOVE_GUARD : UNIT_GUARD), 8);
    }
    bool went_round{};
    std::vector<u32> calls, call_slots;
    // The device access being emitted's specialization (io_spec), and how many the block has.
    io_spec cur_spec{};
    u16 specialized{};
    // Conditional branches by how they decide: on NZCV, on a CR bit (tbz/tbnz), on a register.
    u16 flag_branches{}, bit_branches{}, reg_branches{};
    // The trace being compiled: the segment under way; whether another follows the current one
    // and where it starts; whether the current one's branch to the trace's start is a native loop
    // (its label: the trace's entry, past its charge); the back edges' charges and guard stores
    // (patched with the first segment's count and the trace's guard).
    u32 seg{};
    // Links (rule 6): allowed in this segment; its page by address and in RAM; the slots so far.
    bool link_ok{};
    std::vector<native_block::link> links;
    bool has_follow{}, loop_back{};
    u64 follow_ea{}, trace_start{};
    u32 loop_label{};
    std::vector<u32> back_charges, back_refunds, back_census, back_guards, back_counts;
    // A loop's guest registers kept in host registers across its back edges (rule 1): loaded once
    // before its head (loop_pre), and the head's state (each one's host register, those dirty); a
    // back edge in that state goes round with no stores or loads, one in another writes them back
    // and goes round through the loads. The guest registers held and written (the dry pass's
    // findings for the real one), and whether a register was ever evicted.
    // The block has guard stores (entry and back edges): only where it may use FP or VMX, whose
    // contexts (G1-G3) a guard checks. Kicks take the budget instead (jit_guards::kick_budget).
    bool guarded{true};
    bool loop_keep{};
    u32 loop_pre{}, head_loaded{}, head_dirty{};
    u8 head_host[32]{};
    u32 touched{}, written{};
    bool evicted{};

    compiler(const layout &l, bool mode64) : L(l), sf(mode64) {
        std::memset(host, 0xff, sizeof host);
        vforget();
        for (u32 i = 0; i < POOL_SIZE; ++i) free_regs[i] = static_cast<u8>(POOL[POOL_SIZE - 1 - i]);
        if (L.census) use_r.assign(USE_KEYS, 0), use_w.assign(USE_KEYS, 0);
    }
    // The census (L.census): how often this block's code reads and writes each piece of guest state,
    // for choosing which to pin (the report weighs them by the block's entries and loop rounds):
    // GPRs 0-31, then the FPR/VR cache's keys (VRs at 32-159, FPRs at 160-191), CR fields 192-199,
    // LR 200, CTR 201, XER 202.
    static constexpr u32 USE_VKEY = use_key::VR, USE_CR = use_key::CR, USE_LR = use_key::LR, USE_CTR = use_key::CTR,
                         USE_XER = use_key::XER, USE_KEYS = use_key::COUNT;
    std::vector<u32> use_r, use_w;
    void use(u32 key, bool write) {
        if (L.census) ++(write ? use_w : use_r)[key];
    }
    // A call into C (blr D0, its arguments set), counted by kind under the census in the run state's
    // calls (0 a device's access, 1 the time base, 2 the interpreter's handler, 3 a host call). T4
    // is free here: scratch, and the call clobbers it.
    // After a call that gave the run state to go on in, or 1 (called_out): x22 written only for another, as a kick between the
    // call's return and here may have moved it itself.
    void go_on_in() {
        const u32 same = a.tbnz(0, 0);
        a.mov(RS, 0);
        a.bind(same, a.pos());
    }
    void call_c(u32 kind) {
        if (L.census) {
            a.ldr_off(T4, RS, L.rs_calls + 8 * kind, 8);
            a.add_imm(T4, T4, 1);
            a.str_off(T4, RS, L.rs_calls + 8 * kind, 8);
            // This call's own count (x12/x13: no argument's, the call clobbers them anyway).
            const u32 slot = call_site_next.fetch_add(1, std::memory_order_relaxed);
            if (slot < CALL_SITES) {
                a.mov_imm(T3, reinterpret_cast<u64>(&call_site_counts[slot]));
                a.ldr_off(T4, T3, 0, 8);
                a.add_imm(T4, T4, 1);
                a.str_off(T4, T3, 0, 8);
            }
            call_slots.push_back(slot < CALL_SITES ? slot : ~0u);
        }
        a.blr(D0);
    }
