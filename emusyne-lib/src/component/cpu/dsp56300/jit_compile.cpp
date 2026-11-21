#include "jit.h"
#include "helpers/mir_code_allocator.h"
#include "mir.h"
#include "mir-gen.h"
#include <chrono>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <deque>
#include <functional>
#include <thread>
#include <map>
#include <set>
#include "helpers/test_env.h"

namespace DSP56300::JIT {
namespace {
using op = instruction::op;
constexpr u32 sr_s0 = 1u << 10, sr_s1 = 1u << 11, sr_sc = 1u << 13, sr_dm = 1u << 14, sr_lf = 1u << 15, sr_fv = 1u << 16, sr_sa = 1u << 17,
              sr_ce = 1u << 19, sr_sm = 1u << 20, sr_rm = 1u << 21;
constexpr u8 exc_illegal = 2, exc_trap = 8;
constexpr i64 mask56 = (static_cast<i64>(1) << 56) - 1;
enum : u32 { r_x0 = 4, r_a0 = 8, r_b0 = 9, r_a2 = 10, r_b2 = 11, r_a1 = 12, r_b1 = 13, r_a = 14, r_b = 15, r_r0 = 16, r_n0 = 24, r_m0 = 32,
            r_ep = 42, r_vba = 48, r_sc = 49, r_sz = 56, r_sr = 57, r_omr = 58, r_sp = 59, r_ssh = 60, r_ssl = 61, r_la = 62, r_lc = 63 };
constexpr u32 jj_index[4]{0, 2, 1, 3};
// QQQQ (table 12-16): the S1,S2 pairs of the su/uu and DMAC multiplies; QQQ is its first half.
constexpr u8 qqqq_pairs[16][2]{{0, 0}, {2, 2}, {1, 0}, {3, 2}, {0, 3}, {2, 0}, {1, 2}, {3, 1},
                               {1, 1}, {3, 3}, {0, 1}, {2, 3}, {3, 0}, {0, 2}, {2, 1}, {1, 3}};
constexpr u32 qq_n_index[4]{3, 0, 2, 1}; // MPY S,#n QQ: Y1, X0, Y0, X1
enum flag_index : u32 { flag_c, flag_v, flag_z, flag_n, flag_u, flag_e, flag_l, flag_s };
constexpr u32 max_nodes = 512, max_block = 48, max_depth = 4, max_calls = 4;

struct frame { u32 top{}, last{}; bool forever{}, call{}; bool operator==(const frame &) const = default; };
struct context { std::vector<frame> frames; u32 mode{}; bool operator==(const context &) const = default; };
bool follow_calls() {
    static const bool on = [] {
        const char *v = test_env("EMUSYNE_DSP_JIT_CALLS");
        return !v || std::strcmp(v, "0") != 0;
    }();
    return on;
}

bool chaining() {
    static const bool on = [] {
        const char *v = test_env("EMUSYNE_DSP_JIT_CHAIN");
        return !v || std::strcmp(v, "0") != 0;
    }();
    return on;
}

bool profiling() {
    static const bool on = [] {
        const char *v = std::getenv("EMUSYNE_DSP_PROFILE");
        return v && *v && std::strcmp(v, "0") != 0;
    }();
    return on;
}

bool tracing() {
    static const bool on = [] {
        const char *v = test_env("EMUSYNE_DSP_JIT_TRACE");
        return !v || std::strcmp(v, "0") != 0;
    }();
    return on;
}

bool diamonds(u32 region_pc) {
    static const i32 mode = [] {
        const char *v = test_env("EMUSYNE_DSP_JIT_DIAMOND");
        if (!v || !*v) return -1;
        if (!std::strcmp(v, "0")) return -2;
        return static_cast<i32>(std::strtoul(v, nullptr, 16));
    }();
    return mode == -1 || (mode >= 0 && static_cast<u32>(mode) == region_pc);
}

constexpr u64 block_marker = static_cast<u64>(1) << 32;
constexpr u32 dynamic_context = ~0u;

struct node {
    u32 pc{}, ctx{}, word{};
    instruction ins;
    u32 ctx_after{};
    std::vector<u32> succ;
    bool sequential{};
    u32 preds{}, seq_preds{};
    u32 block{~0u}, index{};
    bool rep{};
    instruction body;
    u32 body_pc{}, body_word{};
    bool rep_resume{};
    bool mode_change{};
    bool m_guard{};
    bool static_mode{};
    core::fault stop{};
    bool body_fetch_fault{};
    // A REP counting from SSH: the read pulls the stack.
    bool leaves_after{};
    core::fault body_stop{};
    u32 callee_ctx{~0u};
    u32 return_pc{}, return_ctx{~0u};
};
struct block {
    std::vector<u32> nodes;
    MIR_label_t label{};
    i32 entry{-1};
    bool trace{};
    u32 trace_at{}, trace_split{};
};

bool is_peripheral(u32 a) { return a >= 0xffff80; }

bool peripheral_readable(kind model, u32 a) {
    return (a >= 0xffffb0 && a <= 0xffffb3) || a == 0xffffc5 || (model == kind::encoder && a == 0xffffca) || (a >= 0xffffd4 && a <= 0xffffd7);
}

bool peripheral_writable(kind model, u32 a) {
    return (a >= 0xffffb0 && a <= 0xffffb2) || a == 0xffffc4 || a == 0xffffc5 || (model == kind::encoder && a == 0xffffca) ||
           (a >= 0xffffd4 && a <= 0xffffd7);
}

bool control_register(u32 code) { return code >= 32; }

// Mn values: linear, reverse carry, modulo and multiple wrap-around. The others are reserved.
bool agu_mode(u32 m) {
    m &= 0xffff;
    if (m == 0xffff || m < 0x8000) return true;
    const u32 wrap = m & 0x3fff;
    return (m & 0xc000) == 0x8000 && wrap && !(wrap & (wrap + 1));
}

u32 bit_reversed24(u32 v) {
    u32 r = 0;
    for (u32 n = 0; n < 24; ++n) if (v & (1u << n)) r |= 1u << (23 - n);
    return r;
}

bool changes_mode(const instruction &ins) {
    switch (ins.kind) {
        case op::movec: return (ins.flags & 1) || (ins.a + 32) == r_ssh || (ins.at.mode == operand::reg && control_register(ins.at.value));
        case op::move_disp: return control_register(ins.a);
        case op::movem: return control_register(ins.a);
        case op::movep: return ins.second.mode == operand::reg && control_register(ins.second.value);
        case op::bit_op: case op::bit_branch: return ins.at.mode == operand::reg && control_register(ins.at.value) &&
                                                   (ins.kind == op::bit_op ? ins.a != 3 || ins.at.value == r_ssh : ins.at.value == r_ssh);
        case op::logic_control: return ins.a != 1;
        default: return false;
    }
}

// MOVE(C): W=1 writes the control register from the operand; W=0 reads the control register
// into the operand's.
i32 m_written(const instruction &ins) {
    if (ins.kind != op::movec) return -1;
    if (ins.flags & 1) return ins.a < 8 && !(ins.at.mode == operand::reg && ins.at.value == r_ssh) ? static_cast<i32>(ins.a) : -1;
    if (ins.at.mode != operand::reg || ins.at.value < r_m0 || ins.at.value >= r_m0 + 8 || ins.a + 32 == r_ssh) return -1;
    return static_cast<i32>(ins.at.value - r_m0);
}

bool m_write(const instruction &ins) { return m_written(ins) >= 0; }

// SR's reserved bits 12 and 18 stay clear.
bool static_mode(const instruction &ins, u32 sr, u32 &next) {
    u32 changed;
    if (ins.kind == op::logic_control && ins.a == 0) {
        const u32 mr = (sr >> 8) & 0xff, imm = ins.imm & 0xff;
        changed = (sr & ~0xff00u) | ((((ins.flags & 1) ? mr | imm : mr & imm) & 0xff) << 8);
    } else if (ins.kind == op::bit_op && ins.at.mode == operand::reg && ins.at.value == r_sr && ins.a < 3 && ins.b >= 8 && ins.b < 24) {
        const u32 bit = 1u << ins.b;
        changed = ins.a == 0 ? sr & ~bit : ins.a == 1 ? sr | bit : sr ^ bit;
        // With SC set the write leaves SR's top byte.
        if (sr & sr_sc) changed = (changed & 0xffffu) | (sr & 0xff0000u);
    } else return false;
    changed &= 0xffff00u & ~((1u << 12) | (1u << 18));
    if ((changed ^ sr) & (sr_lf | sr_fv)) return false;
    next = changed;
    return true;
}

bool is_call(const instruction &ins) {
    switch (ins.kind) {
        case op::jump: case op::branch: case op::bit_branch: return ins.flags & (ins.kind == op::bit_branch ? 2 : 1);
        default: return false;
    }
}

struct former {
    core &dsp;
    const request &req;
    std::vector<context> contexts;
    std::deque<node> nodes;
    std::map<std::pair<u32, u32>, u32> at;
    std::vector<u32> work;
    bool ext_lf{}, ext_fv{};
    u32 ext_la{}, ext_top{};
    former(core &d, const request &r) : dsp(d), req(r) {
        context start;
        start.mode = r.key.sr_high & ~(sr_lf | sr_fv);
        contexts.push_back(start);
        ext_lf = r.key.sr_high & sr_lf;
        ext_fv = r.key.sr_high & sr_fv;
        ext_la = r.key.la;
        ext_top = r.loop_top;
    }

    u32 intern(const context &c) {
        for (u32 i = 0; i < contexts.size(); ++i) if (contexts[i] == c) return i;
        contexts.push_back(c);
        return static_cast<u32>(contexts.size() - 1);
    }

    const frame *loop_of(u32 c) const {
        const auto &fr = contexts[c].frames;
        for (auto it = fr.rbegin(); it != fr.rend(); ++it) if (!it->call) return &*it;
        return nullptr;
    }

    bool top_loop(u32 c) const { return !contexts[c].frames.empty() && !contexts[c].frames.back().call; }
    bool top_call(u32 c) const { return !contexts[c].frames.empty() && contexts[c].frames.back().call; }
    u32 count(u32 c, bool calls) const {
        u32 k = 0;
        for (const frame &x : contexts[c].frames) k += x.call == calls;
        return k;
    }

    bool in_loop(u32 c) const { return loop_of(c) || ext_lf; }
    u32 la_of(u32 c) const {
        const frame *l = loop_of(c);
        return l ? l->last : ext_la;
    }

    u32 sr_high(u32 c) const {
        const u32 mode = contexts[c].mode;
        const frame *l = loop_of(c);
        if (!l) return mode | (req.key.sr_high & (sr_lf | sr_fv));
        return mode | sr_lf | (l->forever ? sr_fv : 0);
    }

    u32 pop(u32 c) {
        context x = contexts[c];
        x.frames.pop_back();
        return intern(x);
    }

    i32 find(u32 pc, u32 c) {
        pc &= 0xffffff;
        if (auto it = at.find({pc, c}); it != at.end()) return static_cast<i32>(it->second);
        if (nodes.size() >= max_nodes || pc >= 0x1d19) return -1;
        if (req.vector && !nodes.empty()) return -1;
        u32 word;
        if (!dsp.read_program(pc, word)) return -1;
        node n;
        n.pc = pc;
        n.ctx = c;
        n.word = word;
        nodes.push_back(n);
        const u32 index = static_cast<u32>(nodes.size() - 1);
        at[{pc, c}] = index;
        work.push_back(index);
        return static_cast<i32>(index);
    }

    void edge(node &from, i32 to) { if (to >= 0) from.succ.push_back(static_cast<u32>(to)); }
    void fall_through(u32 index) {
        node &n = nodes[index];
        if (n.ctx_after == dynamic_context) return;
        const u32 ft = (n.pc + n.ins.words) & 0xffffff, c = n.ctx_after;
        if (in_loop(c) && ft == ((la_of(c) + 1) & 0xffffff)) {
            if (top_call(c)) return;
            if (contexts[c].frames.empty()) {
                if (ext_top) edge(nodes[index], find(ext_top, c));
                return;
            }
            const frame l = contexts[c].frames.back();
            edge(nodes[index], find(l.top, c));
            if (!l.forever) {
                const u32 p = pop(c);
                edge(nodes[index], find(l.last + 1, p));
            }
            return;
        }
        edge(nodes[index], find(ft, c));
        nodes[index].sequential = nodes[index].succ.size() == 1;
    }

    // An undefined code as ILLEGAL; a word the REP may not repeat: a change of flow, a loop control,
    // a return, an exception source, a halt, two words.
    void repeatable(u32 pc, u32 word, instruction &body, core::fault &stop) const {
        core::fault why{};
        stop = core::fault::none;
        if (!dsp.decode(pc, word, true, body, why)) {
            if (why != core::fault::opcode) {
                stop = why;
                return;
            }
            body = instruction{};
            body.kind = op::illegal;
        }
    }

    void fuse_rep(u32 index, const instruction &ins) {
        node &n = nodes[index];
        const u32 body_pc = (n.pc + ins.words) & 0xffffff;
        n.ins = ins;
        n.rep = true;
        n.ctx_after = n.ctx;
        u32 word;
        if (!dsp.read_program(body_pc, word)) {
            n.body_fetch_fault = true;
            return;
        }
        repeatable(body_pc, word, n.body, n.body_stop);
        n.ins.words = static_cast<u8>(ins.words + 1);
        n.body_pc = body_pc;
        n.body_word = word & 0xffffff;
        n.leaves_after = ins.at.mode == operand::reg && ins.at.value == r_ssh;
        if (!n.leaves_after) fall_through(index);
    }

    void analyze(u32 index) {
        node &n = nodes[index];
        instruction ins;
        core::fault why{};
        if (index == 0 && req.rep_resume) {
            repeatable(n.pc, req.rep_word & 0xffffff, n.body, n.body_stop);
            n.ins = n.body;
            n.rep = true;
            n.rep_resume = true;
            n.body_pc = n.pc;
            n.body_word = req.rep_word & 0xffffff;
            n.ctx_after = n.ctx;
            return;
        }
        // An undefined operation code executes as ILLEGAL.
        if (!dsp.decode(n.pc, n.word, false, ins, why)) {
            if (why != core::fault::opcode) {
                n.stop = why;
                return;
            }
            ins = instruction{};
            ins.kind = op::illegal;
        }
        // A.3.7: instructions a fast interrupt's vector words may not contain.
        if (req.vector) switch (ins.kind) {
            case op::do_loop: case op::rep: case op::enddo: case op::brk: case op::rts: case op::rti: case op::halt: case op::trap:
                n.ins = ins;
                n.stop = core::fault::mode;
                return;
            default: break;
        }
        if (ins.kind == op::rep) {
            fuse_rep(index, ins);
            return;
        }
        if (u32 next; !req.vector && static_mode(ins, sr_high(n.ctx), next)) {
            context c = contexts[n.ctx];
            c.mode = next & ~(sr_lf | sr_fv);
            n.ins = ins;
            n.static_mode = true;
            nodes[index].ctx_after = intern(c);
            fall_through(index);
            return;
        }
        if (changes_mode(ins)) {
            n.ins = ins;
            n.mode_change = true;
            n.ctx_after = n.ctx;
            if (m_write(ins)) {
                nodes[index].m_guard = true;
                fall_through(index);
                nodes[index].sequential = false;
            }
            return;
        }
        n.ins = ins;
        n.ctx_after = n.ctx;
        const u32 pc = n.pc, ft = (pc + ins.words) & 0xffffff;
        const auto target = [&](bool relative) { return (relative ? pc + ins.target : ins.target) & 0xffffff; };
        switch (ins.kind) {
            case op::do_loop: {
                const u32 last = target(ins.flags & 1);
                // DO SSH: the count's read pulls the entry the DO just pushed.
                const bool from_ssh = ins.at.mode == operand::reg && ins.at.value == r_ssh;
                if (last < ft || count(n.ctx, false) >= max_depth || from_ssh) {
                    n.leaves_after = true;
                    return;
                }
                context body = contexts[n.ctx];
                body.frames.push_back({ft, last, static_cast<bool>(ins.a), false});
                const u32 inside = intern(body);
                nodes[index].ctx_after = inside;
                // A zero count skips the body, but in SC mode: 65536 passes, as LC counts in 16 bits.
                const bool zero_skips = !ins.a && !(sr_high(n.ctx) & sr_sc);
                const bool immediate = ins.at.mode == operand::immediate;
                const bool may_skip = zero_skips && !(immediate && (ins.at.value & 0xffffff));
                const bool may_run = !zero_skips || !(immediate && !(ins.at.value & 0xffffff));
                if (may_run) edge(nodes[index], find(ft, inside));
                if (may_skip) edge(nodes[index], find(last + 1, nodes[index].ctx));
                return;
            }
            case op::enddo:
                if (!top_loop(n.ctx)) {
                    n.ctx_after = dynamic_context;
                    return;
                }
                nodes[index].ctx_after = pop(n.ctx);
                fall_through(index);
                nodes[index].sequential = false;
                return;
            case op::brk: {
                if (!top_loop(n.ctx)) {
                    fall_through(index);
                    nodes[index].sequential = false;
                    return;
                }
                const frame l = contexts[n.ctx].frames.back();
                if (ft != ((l.last + 1) & 0xffffff)) edge(nodes[index], find(l.last + 1, pop(n.ctx)));
                fall_through(index);
                nodes[index].sequential = false;
                return;
            }
            case op::rts:
                if (top_call(n.ctx) && contexts[n.ctx].frames.back().top != ft &&
                   !(in_loop(n.ctx) && contexts[n.ctx].frames.back().top == ((la_of(n.ctx) + 1) & 0xffffff))) {
                    const u32 back = contexts[n.ctx].frames.back().top, outer = pop(n.ctx);
                    nodes[index].return_pc = back;
                    nodes[index].return_ctx = outer;
                    edge(nodes[index], find(back, outer));
                }
                return;
            case op::rti:
                return;
            case op::jump: case op::branch:
                if (is_call(ins) && !ins.a && follow_calls() && !req.vector && !(req.key.omr_bits & (1u << 20)) &&
                   count(n.ctx, true) < max_calls && target(ins.kind == op::branch) != ft) {
                    context callee = contexts[n.ctx];
                    callee.frames.push_back({ft, 0, false, true});
                    const u32 inside = intern(callee);
                    nodes[index].callee_ctx = inside;
                    if (ins.condition < 16) fall_through(index);
                    edge(nodes[index], find(target(ins.kind == op::branch), inside));
                    nodes[index].sequential = false;
                    return;
                }
                if (is_call(ins) || ins.a) {
                    // BRA Rn: PC + Rn.
                    if (ins.condition < 16) {
                        fall_through(index);
                        nodes[index].sequential = false;
                    }
                    return;
                }
                {
                    const u32 to = target(ins.kind == op::branch);
                    if (to != ft) edge(nodes[index], find(to, n.ctx));
                    if (ins.condition < 16 || to == ft) { fall_through(index); }
                    nodes[index].sequential = nodes[index].succ.size() == 1 && to == ft && nodes[index].sequential;
                }
                return;
            case op::bit_branch: {
                if (is_call(ins)) {
                    fall_through(index);
                    nodes[index].sequential = false;
                    return;
                }
                const u32 to = target(ins.flags & 4);
                if (to != ft) edge(nodes[index], find(to, n.ctx));
                fall_through(index);
                nodes[index].sequential = nodes[index].succ.size() == 1 && to == ft && nodes[index].sequential;
                return;
            }
            case op::illegal: case op::halt:
                return;
            case op::trap: case op::debug:
                if (ins.condition < 16) {
                    fall_through(index);
                    nodes[index].sequential = false;
                }
                return;
            // The cache instructions raise the illegal-instruction exception with the cache disabled
            // (SR.CE), else only perform their address update.
            case op::cache:
                if (!(sr_high(n.ctx) & sr_ce)) return;
                fall_through(index);
                return;
            default:
                fall_through(index);
                return;
        }
    }

    bool run() {
        if (find(req.pc, 0) < 0) return false;
        if (req.rep_resume) at.erase({req.pc & 0xffffff, 0u});
        while (!work.empty()) {
            const u32 i = work.back();
            work.pop_back();
            analyze(i);
        }
        return true;
    }
};

bool resident_registers() {
    static const bool on = [] {
        const char *v = test_env("EMUSYNE_DSP_JIT_RESIDENT");
        return v && std::strcmp(v, "0") != 0;
    }();
    return on;
}

struct emitter {
    core &dsp;
    state &jit;
    region &r;
    former &f;
    MIR_context_t ctx;
    MIR_item_t fi{};
    MIR_func_t fn{};
    MIR_reg_t p_dsp{}, p_budget{}, p_entry{}, left{}, base{}, i0{};
    MIR_reg_t ex_pc{}, ex_left{}, ex_reason{}, ex_slot{};
    MIR_label_t exit_label{};
    u32 temps{};
    MIR_item_t proto_read{}, proto_write{}, proto_end{}, proto_spin{}, proto_push{}, proto_rreg{}, proto_wreg{}, proto_step{}, imp_rstep{},
               proto_reset{}, proto_pull{}, proto_pread{}, proto_pwrite{}, proto_rti{}, proto_rdata{}, proto_wdata{};
    MIR_item_t imp_read{}, imp_write{}, imp_end{}, imp_spin{}, imp_push{}, imp_rreg{}, imp_wreg{}, imp_step{}, imp_reset{},
               imp_pull{}, imp_pread{}, imp_pwrite{}, imp_rti{}, imp_rdata{}, imp_wdata{};
    static constexpr u32 items = 31, item_data = 2, item_r = 6, item_n = 14, item_lc = 22, item_flags = 23;
    std::array<MIR_reg_t, items> held{};
    u32 dirty{};
    MIR_insn_t point{};
    const bool resident = resident_registers();
    MIR_insn_t entry_point{};
    u32 written{};
    MIR_reg_t sr_word{};
    struct deferred_exit {
        MIR_label_t label{};
        bool dynamic_pc{};
        u32 pc{};
        MIR_reg_t pc_reg{};
        i64 left_adjust{};
        exit reason{};
        u32 dirty{};
        std::array<MIR_reg_t, items> held{};
        bool rep{};
        MIR_reg_t rep_remaining{}, rep_saved{};
        u32 rep_word{};
        bool keep_vector{};
        core::fault stop{};
        u32 stop_word{};
        u32 overlay{};
        std::array<MIR_reg_t, items> over{};
        const dispatch_slot *slot{};
        const dispatch_table *table{};
        exit_why why{};
        MIR_label_t to_block{};
    };
    std::array<MIR_label_t, 2> trace_label{};
    std::array<u32, 2> trace_pc{}, trace_ctx{};
    MIR_label_t side_edge(MIR_label_t to) {
        if (patching) patch.push_back(deferred.size());
        deferred_exit x;
        x.label = label();
        x.to_block = to;
        x.dirty = dirty;
        x.held = held;
        x.left_adjust = static_cast<i64>(cur_len - cur_index - 1);
        deferred.push_back(x);
        return x.label;
    }
    std::vector<deferred_exit> deferred;
    struct rep_state { MIR_reg_t remaining{}, saved{}; u32 pc{}, word{}; };
    const rep_state *in_rep{};
    bool loop_active{}, loop_broken{}, patching{};
    struct loop_exit_point { MIR_insn_t after{}; u32 stored{}; };
    std::vector<loop_exit_point> loop_exits;
    void loop_exit_stores() {
        const u32 m = held_mask();
        emit_stores(m, held);
        if (loop_active && !loop_broken) loop_exits.push_back({DLIST_TAIL(MIR_insn_t, fn->insns), m});
    }

    void patch_loop_exits(u32 m) {
        for (const auto &p : loop_exits) {
            const u32 extra = m & ~p.stored;
            if (!extra) continue;
            MIR_insn_t at = p.after;
            for (MIR_insn_t i : store_insns(extra, held)) {
                MIR_insert_insn_after(ctx, fi, at, i);
                at = i;
            }
        }
        loop_exits.clear();
    }
    MIR_label_t loop_head{};
    std::vector<size_t> patch;
    std::vector<block> blocks;
    std::set<std::pair<u32, u32>> spin_edges;
    std::map<std::pair<u32, u32>, u32> spin_period;
    i64 o_pc{}, o_sr{}, o_omr{}, o_sp{}, o_sc{}, o_sz{}, o_ep{}, o_vba{}, o_la{}, o_lc{}, o_stack{}, o_data{}, o_r{}, o_n{}, o_acc{};
    i64 o_instructions{}, o_x{}, o_y{}, o_y_rom{}, o_mix{}, o_exit{};
    i64 o_repeat_left{}, o_repeat_pc{}, o_repeat_opcode{}, o_saved_lc{}, o_pending{}, o_halted{};
    i64 o_vector_pc{}, o_vector_left{}, o_resume_pc{}, o_stopped{}, o_fault_word{}, o_illegal_pc{};
    i64 o_status{}, o_control{}, o_serial{}, o_encoder_ca{}, o_frame_wait{};
    i64 o_dma_next{}, o_dma_start{}, o_dma_control{}, o_dma_configuration{}, o_dma_in_flight{}, o_dma_done_at{};
    i64 o_jit_left{}, o_jit_entry{}, o_jit_return{}, o_jit_why{}, o_m{}, o_jit_base{};
    u32 vector_words{};
    bool allow_fast{true}, fast{};
    MIR_reg_t p_window{}, p_unchecked{};
    i64 window_disp{}, unchecked_disp{};
    MIR_label_t landing{};
    struct pending_site { MIR_insn_t access{}; u32 pc{}; i64 adjust{}; u32 mask{}; std::array<MIR_reg_t, items> held{}; };
    std::vector<pending_site> sites;
    std::vector<size_t> site_patch;
    bool fast_failed{};
    u32 cur_block{}, cur_len{}, cur_index{};
    const node *cur{};
    bool cur_checked{};

    compile_space space;
    bool window_ok{};
    emitter(core &d, state &j, compile_space sp, bool window, region &rg, former &fm)
        : dsp(d), jit(j), r(rg), f(fm), ctx(sp.ctx), space(sp), window_ok(window) {
        const auto off = [&](const void *p) { return static_cast<i64>(static_cast<const char *>(p) - reinterpret_cast<const char *>(&dsp)); };
        o_pc = off(&dsp.cpu.pc);
        o_sr = off(&dsp.cpu.sr);
        o_omr = off(&dsp.cpu.omr);
        o_sp = off(&dsp.cpu.sp);
        o_sc = off(&dsp.cpu.sc);
        o_sz = off(&dsp.cpu.sz);
        o_ep = off(&dsp.cpu.ep);
        o_vba = off(&dsp.cpu.vba);
        o_la = off(&dsp.cpu.la);
        o_lc = off(&dsp.cpu.lc);
        o_stack = off(&dsp.cpu.stack[0]);
        o_data = off(&dsp.cpu.data[0]);
        o_r = off(&dsp.cpu.r[0]);
        o_n = off(&dsp.cpu.n[0]);
        o_acc = off(&dsp.cpu.accumulator[0]);
        o_instructions = off(&dsp.cpu.instructions);
        o_x = off(&dsp.x[0]);
        o_y = off(&dsp.y[0]);
        o_y_rom = off(&dsp.y_rom[0]);
        o_mix = off(&dsp.mix[0]);
        o_exit = off(&dsp.jit_exit);
        o_repeat_left = off(&dsp.cpu.repeat_left);
        o_repeat_pc = off(&dsp.cpu.repeat_pc);
        o_repeat_opcode = off(&dsp.cpu.repeat_opcode);
        o_saved_lc = off(&dsp.cpu.saved_lc);
        o_pending = off(&dsp.cpu.pending_exceptions);
        o_halted = off(&dsp.cpu.halted);
        o_vector_pc = off(&dsp.cpu.vector_pc);
        o_vector_left = off(&dsp.cpu.vector_left);
        o_resume_pc = off(&dsp.cpu.resume_pc);
        o_stopped = off(&dsp.cpu.stopped);
        o_fault_word = off(&dsp.cpu.fault_word);
        o_illegal_pc = off(&dsp.cpu.illegal_pc);
        o_status = off(&dsp.cpu.peripheral_status);
        o_control = off(&dsp.cpu.processor_control[0]);
        o_serial = off(&dsp.cpu.serial_status);
        o_encoder_ca = off(&dsp.cpu.encoder_control_ca);
        o_frame_wait = off(&dsp.cpu.frame_wait);
        o_dma_next = off(&dsp.dma.next);
        o_dma_start = off(&dsp.dma.start);
        o_dma_control = off(&dsp.dma.control);
        o_dma_configuration = off(&dsp.dma.configuration);
        o_dma_in_flight = off(&dsp.dma.in_flight);
        o_dma_done_at = off(&dsp.dma.done_at);
        o_jit_left = off(&dsp.jit_left);
        o_jit_entry = off(&dsp.jit_entry);
        o_jit_return = off(&dsp.jit_return);
        o_jit_why = off(&dsp.jit_why);
        o_m = off(&dsp.cpu.m[0]);
        o_jit_base = off(&dsp.jit_base);
        vector_words = fm.req.vector;
    }

    MIR_op_t R(MIR_reg_t v) { return MIR_new_reg_op(ctx, v); }
    MIR_op_t I(i64 v) { return MIR_new_int_op(ctx, v); }
    MIR_op_t M32(i64 disp, MIR_reg_t index = 0, u8 scale = 1) { return MIR_new_mem_op(ctx, MIR_T_U32, disp, p_dsp, index, scale); }
    MIR_op_t M64(i64 disp) { return MIR_new_mem_op(ctx, MIR_T_I64, disp, p_dsp, 0, 1); }
    MIR_op_t M8(i64 disp) { return MIR_new_mem_op(ctx, MIR_T_U8, disp, p_dsp, 0, 1); }
    MIR_op_t L(MIR_label_t l) { return MIR_new_label_op(ctx, l); }
    void ap(MIR_insn_t i) { MIR_append_insn(ctx, fi, i); }
    void e2(MIR_insn_code_t c, MIR_op_t a, MIR_op_t b) { ap(MIR_new_insn(ctx, c, a, b)); }
    void e3(MIR_insn_code_t c, MIR_op_t a, MIR_op_t b, MIR_op_t d) { ap(MIR_new_insn(ctx, c, a, b, d)); }
    MIR_reg_t t() {
        char n[16];
        std::snprintf(n, sizeof n, "t%u", temps++);
        return MIR_new_func_reg(ctx, fn, MIR_T_I64, n);
    }

    MIR_reg_t named(const char *s) { return MIR_new_func_reg(ctx, fn, MIR_T_I64, s); }
    MIR_label_t label() { return MIR_new_label(ctx); }
    void place(MIR_label_t l) { ap(l); }
    void jmp(MIR_label_t l) { ap(MIR_new_insn(ctx, MIR_JMP, L(l))); }
    void br(MIR_insn_code_t c, MIR_label_t l, MIR_op_t a, MIR_op_t b) { ap(MIR_new_insn(ctx, c, L(l), a, b)); }
    void bf(MIR_label_t l, MIR_op_t a) { ap(MIR_new_insn(ctx, MIR_BF, L(l), a)); }
    MIR_reg_t op3(MIR_insn_code_t c, MIR_op_t a, MIR_op_t b) {
        const MIR_reg_t d = t();
        e3(c, R(d), a, b);
        return d;
    }

    MIR_reg_t mov(MIR_op_t a) {
        const MIR_reg_t d = t();
        e2(MIR_MOV, R(d), a);
        return d;
    }

    MIR_reg_t sext(MIR_op_t v, u32 width) {
        const MIR_reg_t d = op3(MIR_LSH, v, I(64 - width));
        e3(MIR_RSH, R(d), R(d), I(64 - width));
        return d;
    }

    const mode &key() const { return r.key; }
    u32 sr_mode() const { return cur ? f.sr_high(cur->ctx) : r.key.sr_high; }
    bool sm() const { return sr_mode() & sr_sm; }
    bool rm() const { return sr_mode() & sr_rm; }
    bool dm() const { return sr_mode() & sr_dm; }
    bool sixteen() const { return sr_mode() & sr_sa; }
    // Sixteen-bit Compatibility mode (SR.SC): the AGU and the program controller's registers move
    // 16 bits, addresses and loop counts included.
    bool compat() const { return sr_mode() & sr_sc; }
    u32 address_mask() const { return compat() ? 0xffff : 0xffffff; }
    // LC as the loop step tests it: its low 16 bits in SC mode.
    MIR_op_t loop_count(MIR_reg_t lc) { return compat() ? R(op3(MIR_AND, R(lc), I(0xffff))) : R(lc); }
    bool agu(u32 rn) const { return agu_mode(key().m[rn & 7]); }

    std::vector<MIR_insn_t> load_insns(u32 item, MIR_reg_t v) {
        std::vector<MIR_insn_t> out;
        if (item < item_data) {
            out.push_back(MIR_new_insn(ctx, MIR_MOV, R(v), M64(o_acc + 8 * static_cast<i64>(item))));
            out.push_back(MIR_new_insn(ctx, MIR_LSH, R(v), R(v), I(8)));
            out.push_back(MIR_new_insn(ctx, MIR_RSH, R(v), R(v), I(8)));
        } else if (item == item_flags + flag_e) {
            const MIR_reg_t u = t();
            out.push_back(MIR_new_insn(ctx, MIR_URSH, R(v), R(sr_word), I(flag_u)));
            out.push_back(MIR_new_insn(ctx, MIR_AND, R(u), R(v), I(1)));
            out.push_back(MIR_new_insn(ctx, MIR_XOR, R(u), R(u), I(1)));
            out.push_back(MIR_new_insn(ctx, MIR_AND, R(v), R(v), I(2)));
            out.push_back(MIR_new_insn(ctx, MIR_LSH, R(v), R(v), I(1)));
            out.push_back(MIR_new_insn(ctx, MIR_OR, R(v), R(v), R(u)));
        } else if (item >= item_flags) {
            out.push_back(MIR_new_insn(ctx, MIR_MOV, R(v), R(sr_word)));
            if (item > item_flags) out.push_back(MIR_new_insn(ctx, MIR_URSH, R(v), R(v), I(item - item_flags)));
            out.push_back(MIR_new_insn(ctx, MIR_AND, R(v), R(v), I(1)));
        } else out.push_back(MIR_new_insn(ctx, MIR_MOV, R(v), M32(item_offset(item))));
        return out;
    }

    i64 item_offset(u32 item) const {
        if (item < item_r) return o_data + 4 * static_cast<i64>(item - item_data);
        if (item < item_n) return o_r + 4 * static_cast<i64>(item - item_r);
        if (item < item_lc) return o_n + 4 * static_cast<i64>(item - item_n);
        return o_lc;
    }
    bool staging{}, restarted{};
    u32 staged_mask{};
    std::array<MIR_reg_t, items> staged{};
    MIR_insn_t stage_point{};
    void begin_staging() {
        staging = true;
        restarted = false;
        staged_mask = 0;
        stage_point = DLIST_TAIL(MIR_insn_t, fn->insns);
    }

    std::array<MIR_reg_t, items> view() const {
        auto v = held;
        for (u32 i = 0; i < items; ++i) if (staged_mask & (1u << i)) v[i] = staged[i];
        return v;
    }

    void commit() {
        for (u32 i = 0; i < items; ++i) if (staged_mask & (1u << i)) e2(MIR_MOV, R(held[i]), R(staged[i]));
        staged_mask = 0;
        staging = false;
    }

    MIR_reg_t get(u32 item) {
        if (staged_mask & (1u << item)) return staged[item];
        if (!held[item]) {
            const MIR_reg_t v = t();
            held[item] = v;
            MIR_insn_t &at = resident ? entry_point : point;
            const MIR_insn_t was = at;
            if (item >= item_flags && !sr_word) {
                sr_word = t();
                const MIR_insn_t read = MIR_new_insn(ctx, MIR_MOV, R(sr_word), M32(o_sr));
                MIR_insert_insn_after(ctx, fi, at, read);
                at = read;
            }
            for (MIR_insn_t i : load_insns(item, v)) {
                MIR_insert_insn_after(ctx, fi, at, i);
                at = i;
            }
            if (staging && stage_point == was) stage_point = at;
        }
        return held[item];
    }

    MIR_reg_t put(u32 item) {
        const MIR_reg_t v = get(item);
        dirty |= 1u << item;
        written |= 1u << item;
        if (!staging || (staged_mask & (1u << item))) return v;
        staged[item] = t();
        staged_mask |= 1u << item;
        MIR_insn_t &at = restarted ? point : stage_point;
        const MIR_insn_t init = MIR_new_insn(ctx, MIR_MOV, R(staged[item]), R(v));
        MIR_insert_insn_after(ctx, fi, at, init);
        at = init;
        return staged[item];
    }

    std::vector<MIR_insn_t> store_insns(u32 mask, const std::array<MIR_reg_t, items> &regs) {
        std::vector<MIR_insn_t> out;
        for (u32 item = 0; item < item_flags; ++item) {
            if (!(mask & (1u << item))) continue;
            if (item < item_data) {
                const MIR_reg_t v = t();
                out.push_back(MIR_new_insn(ctx, MIR_AND, R(v), R(regs[item]), I(mask56)));
                out.push_back(MIR_new_insn(ctx, MIR_MOV, M64(o_acc + 8 * static_cast<i64>(item)), R(v)));
            } else out.push_back(MIR_new_insn(ctx, MIR_MOV, M32(item_offset(item)), R(regs[item])));
        }
        const u32 flags = sr_flags(mask);
        if (flags) {
            const MIR_reg_t s = t();
            out.push_back(MIR_new_insn(ctx, MIR_MOV, R(s), M32(o_sr)));
            out.push_back(MIR_new_insn(ctx, MIR_AND, R(s), R(s), I(~static_cast<i64>(flags))));
            for (u32 k = 0; k < 8; ++k) {
                if (!(flags & (1u << k)) || k == flag_u) continue;
                if (!k) {
                    out.push_back(MIR_new_insn(ctx, MIR_OR, R(s), R(s), R(regs[item_flags])));
                    continue;
                }
                if (k == flag_e) {
                    const MIR_reg_t b = t();
                    for (MIR_insn_t i : eu_bits(regs[item_flags + flag_e], b)) out.push_back(i);
                    out.push_back(MIR_new_insn(ctx, MIR_OR, R(s), R(s), R(b)));
                    continue;
                }
                const MIR_reg_t b = t();
                out.push_back(MIR_new_insn(ctx, MIR_LSH, R(b), R(regs[item_flags + k]), I(k)));
                out.push_back(MIR_new_insn(ctx, MIR_OR, R(s), R(s), R(b)));
            }
            out.push_back(MIR_new_insn(ctx, MIR_MOV, M32(o_sr), R(s)));
        }
        return out;
    }

    void sync_calls() {
        std::vector<MIR_insn_t> calls;
        for (MIR_insn_t i = DLIST_HEAD(MIR_insn_t, fn->insns); i; i = DLIST_NEXT(MIR_insn_t, i)) if (i->code == MIR_CALL) calls.push_back(i);
        for (MIR_insn_t call : calls) {
            for (MIR_insn_t s : store_insns(written, held)) MIR_insert_insn_before(ctx, fi, call, s);
            MIR_insn_t after = call;
            if (sr_word) {
                const MIR_insn_t read = MIR_new_insn(ctx, MIR_MOV, R(sr_word), M32(o_sr));
                MIR_insert_insn_after(ctx, fi, after, read);
                after = read;
            }
            for (u32 item = 0; item < items; ++item) {
                if (!held[item]) continue;
                for (MIR_insn_t l : load_insns(item, held[item])) {
                    MIR_insert_insn_after(ctx, fi, after, l);
                    after = l;
                }
            }
        }
    }

    MIR_reg_t current_sr() {
        if (!resident) {
            flush_flags();
            return mov(M32(o_sr));
        }
        const MIR_reg_t s = op3(MIR_AND, R(mov(M32(o_sr))), I(~static_cast<i64>(0xff)));
        e3(MIR_OR, R(s), R(s), R(F(0)));
        for (u32 k = 1; k < 8; ++k) {
            if (k == flag_u) continue;
            const MIR_reg_t b = t();
            if (k == flag_e) for (MIR_insn_t i : eu_bits(F(flag_e), b)) ap(i);
            else e3(MIR_LSH, R(b), R(F(k)), I(k));
            e3(MIR_OR, R(s), R(s), R(b));
        }
        return s;
    }

    void emit_stores(u32 mask, const std::array<MIR_reg_t, items> &regs) {
        for (u32 item = 0; item < item_flags; ++item) {
            if (!(mask & (1u << item))) continue;
            if (item < item_data) {
                const MIR_reg_t v = op3(MIR_AND, R(regs[item]), I(mask56));
                e2(MIR_MOV, M64(o_acc + 8 * static_cast<i64>(item)), R(v));
            } else e2(MIR_MOV, M32(item_offset(item)), R(regs[item]));
        }
        const u32 flags = sr_flags(mask);
        if (flags) {
            const MIR_reg_t s = mov(M32(o_sr));
            e3(MIR_AND, R(s), R(s), I(~static_cast<i64>(flags)));
            for (u32 k = 0; k < 8; ++k) {
                if (!(flags & (1u << k)) || k == flag_u) continue;
                if (!k) {
                    e3(MIR_OR, R(s), R(s), R(regs[item_flags]));
                    continue;
                }
                const MIR_reg_t b = t();
                if (k == flag_e) for (MIR_insn_t i : eu_bits(regs[item_flags + flag_e], b)) ap(i);
                else e3(MIR_LSH, R(b), R(regs[item_flags + k]), I(k));
                e3(MIR_OR, R(s), R(s), R(b));
            }
            e2(MIR_MOV, M32(o_sr), R(s));
        }
    }

    void flush() {
        if (!resident) emit_stores(dirty, view());
        dirty = 0;
    }

    void flush_flags() {
        if (loop_active && !loop_broken) {
            for (u32 k = 0; k < 8; ++k) if (k != flag_u) F(k);
            emit_stores(0xffu << item_flags, view());
            return;
        }
        const u32 m = dirty & (0xffu << item_flags);
        emit_stores(m, view());
        dirty &= ~m;
    }

    void begin(MIR_insn_t after) {
        if (resident) return;
        held.fill(0);
        dirty = 0;
        point = after;
        sr_word = 0;
        staged_mask = 0;
        restarted = staging;
    }

    u32 held_mask() const {
        u32 m = 0;
        for (u32 i = 0; i < items; ++i) if (held[i]) m |= 1u << i;
        return m;
    }

    MIR_reg_t A(u32 d) { return get(d & 1); }
    MIR_reg_t Aw(u32 d) { return put(d & 1); }
    MIR_reg_t D(u32 i) { return get(item_data + i); }
    MIR_reg_t Dw(u32 i) { return put(item_data + i); }
    MIR_reg_t Rn(u32 i) { return get(item_r + (i & 7)); }
    MIR_reg_t Rw(u32 i) { return put(item_r + (i & 7)); }
    MIR_reg_t Nn(u32 i) { return get(item_n + (i & 7)); }
    MIR_reg_t Nw(u32 i) { return put(item_n + (i & 7)); }
    MIR_reg_t F(u32 k) { return get(item_flags + k); }
    MIR_reg_t Fw(u32 k) { return put(item_flags + k); }
    // s, a result shifted right by the integer part's low bit less one, so that s's bit 0 is the
    // bit below the integer part, bit 1 its low bit, and the bits above that its integer part and
    // extension, sign-extended. E: s>>1 neither all zeros nor all ones; U: bits 0 and 1 alike.
    MIR_reg_t flag_E(MIR_reg_t s) {
        const MIR_reg_t e = op3(MIR_RSH, R(s), I(1));
        e3(MIR_ADD, R(e), R(e), I(1));
        e3(MIR_UGT, R(e), R(e), I(1));
        return e;
    }

    MIR_reg_t flag_U(MIR_reg_t s) {
        const MIR_reg_t u = op3(MIR_URSH, R(s), I(1));
        e3(MIR_XOR, R(u), R(u), R(s));
        e3(MIR_AND, R(u), R(u), I(1));
        e3(MIR_XOR, R(u), R(u), I(1));
        return u;
    }

    void set_eu(MIR_reg_t e, MIR_reg_t u) {
        const MIR_reg_t s = op3(MIR_LSH, R(e), I(2));
        const MIR_reg_t n = op3(MIR_XOR, R(u), I(1));
        e3(MIR_OR, R(Fw(flag_e)), R(s), R(n));
    }

    // SR's bits 5 (E) and 4 (U).
    std::vector<MIR_insn_t> eu_bits(MIR_reg_t s, MIR_reg_t d) {
        const MIR_reg_t u = t();
        return {MIR_new_insn(ctx, MIR_RSH, R(d), R(s), I(1)), MIR_new_insn(ctx, MIR_ADD, R(d), R(d), I(1)),
                MIR_new_insn(ctx, MIR_UGT, R(d), R(d), I(1)), MIR_new_insn(ctx, MIR_LSH, R(d), R(d), I(flag_e)),
                MIR_new_insn(ctx, MIR_URSH, R(u), R(s), I(1)), MIR_new_insn(ctx, MIR_XOR, R(u), R(u), R(s)),
                MIR_new_insn(ctx, MIR_AND, R(u), R(u), I(1)), MIR_new_insn(ctx, MIR_XOR, R(u), R(u), I(1)),
                MIR_new_insn(ctx, MIR_LSH, R(u), R(u), I(flag_u)), MIR_new_insn(ctx, MIR_OR, R(d), R(d), R(u))};
    }

    static u32 sr_flags(u32 mask) {
        u32 flags = (mask >> item_flags) & 0xff & ~(1u << flag_u);
        if (flags & (1u << flag_e)) flags |= 1u << flag_u;
        return flags;
    }

    MIR_reg_t now() {
        const MIR_reg_t v = op3(MIR_SUB, R(mov(M64(o_jit_base))), R(left));
        e3(MIR_SUB, R(v), R(v), I(static_cast<i64>(cur_len - cur_index)));
        return v;
    }

    MIR_label_t exit_to(u32 pc, i64 left_adjust, exit reason) {
        if (patching) patch.push_back(deferred.size());
        deferred_exit x;
        x.label = label();
        x.pc = pc & 0xffffff;
        x.left_adjust = left_adjust;
        x.reason = reason;
        x.why = reason == exit::interpret ? exit_why::interpret : reason == exit::stopped ? exit_why::stopped : exit_why::other;
        x.dirty = dirty;
        x.held = held;
        if (reason != exit::interpret && staged_mask) {
            x.held = view();
            x.overlay = staged_mask;
            x.over = staged;
        }
        if (in_rep) {
            x.pc = in_rep->pc;
            x.rep = true;
            x.rep_remaining = in_rep->remaining;
            x.rep_saved = in_rep->saved;
            x.rep_word = in_rep->word;
        }
        deferred.push_back(x);
        return x.label;
    }

    MIR_label_t exit_to_reg(MIR_reg_t pc, i64 left_adjust, exit reason) {
        if (patching) patch.push_back(deferred.size());
        deferred_exit x;
        x.label = label();
        x.dynamic_pc = true;
        x.pc_reg = pc;
        x.left_adjust = left_adjust;
        x.reason = reason;
        x.why = reason == exit::interpret ? exit_why::interpret : reason == exit::stopped ? exit_why::stopped : exit_why::dynamic;
        x.dirty = dirty;
        x.held = held;
        if (reason != exit::interpret && staged_mask) {
            x.held = view();
            x.overlay = staged_mask;
            x.over = staged;
        }
        deferred.push_back(x);
        return x.label;
    }

    MIR_label_t chain_to(u32 pc, u32 c) {
        const MIR_label_t out = exit_to(pc, after_adjust(), exit::next);
        pc &= 0xffffff;
        if (chaining() && !vector_words && !in_rep && c != dynamic_context && pc < 0x2000) {
            deferred.back().slot = &jit.table_for(mode_at(c)).slots[pc];
            deferred.back().why = exit_why::chainable;
        }
        return out;
    }

    MIR_label_t chain_to_reg(MIR_reg_t pc, u32 c) {
        const MIR_label_t out = exit_to_reg(pc, after_adjust(), exit::next);
        if (chaining() && !vector_words && !in_rep && c != dynamic_context) {
            deferred.back().table = &jit.table_for(mode_at(c));
            deferred.back().why = exit_why::chainable;
        }
        return out;
    }

    mode mode_at(u32 c) const {
        mode m = r.key;
        m.sr_high = f.sr_high(c);
        m.la = (m.sr_high & sr_lf) ? f.la_of(c) : 0;
        return m;
    }

    i64 after_adjust() const { return static_cast<i64>(cur_len - cur_index - 1); }

    // The data-ALU domain: the 56-bit accumulator, or in Sixteen-bit Arithmetic mode (SR.SA) the
    // 40-bit EXT:MSP[47:32]:LSP[23:8].
    u32 W() const { return sixteen() ? 40 : 56; }
    u32 P() const { return sixteen() ? 16 : 24; }
    i64 width_mask() const { return (static_cast<i64>(1) << W()) - 1; }
    i64 part_mask() const { return (static_cast<i64>(1) << P()) - 1; }
    MIR_reg_t acc(u32 d) {
        const MIR_reg_t a = A(d);
        if (!sixteen()) return a;
        const MIR_reg_t v = op3(MIR_RSH, R(a), I(48));
        e3(MIR_LSH, R(v), R(v), I(32));
        const MIR_reg_t high = op3(MIR_URSH, R(a), I(32));
        e3(MIR_AND, R(high), R(high), I(0xffff));
        e3(MIR_LSH, R(high), R(high), I(16));
        const MIR_reg_t low = op3(MIR_URSH, R(a), I(8));
        e3(MIR_AND, R(low), R(low), I(0xffff));
        e3(MIR_OR, R(v), R(v), R(high));
        e3(MIR_OR, R(v), R(v), R(low));
        return v;
    }

    MIR_reg_t image(MIR_reg_t v) {
        if (!sixteen()) return v;
        const MIR_reg_t a = op3(MIR_RSH, R(v), I(32));
        e3(MIR_LSH, R(a), R(a), I(48));
        const MIR_reg_t high = op3(MIR_URSH, R(v), I(16));
        e3(MIR_AND, R(high), R(high), I(0xffff));
        e3(MIR_LSH, R(high), R(high), I(32));
        const MIR_reg_t low = op3(MIR_AND, R(v), I(0xffff));
        e3(MIR_LSH, R(low), R(low), I(8));
        e3(MIR_OR, R(a), R(a), R(high));
        e3(MIR_OR, R(a), R(a), R(low));
        return a;
    }

    void set_acc(u32 d, MIR_reg_t v) { e2(MIR_MOV, R(Aw(d)), R(image(v))); }
    // A 24-bit register's datum in SA mode: bits 23-8.
    MIR_reg_t datum(MIR_reg_t r) {
        const MIR_reg_t v = op3(MIR_URSH, R(r), I(8));
        e3(MIR_AND, R(v), R(v), I(0xffff));
        return v;
    }

    // X0-Y1 as an operand: sign-extended with a zero LSP (in SA mode the datum).
    MIR_reg_t register_word(MIR_op_t v) {
        const MIR_reg_t d = op3(MIR_LSH, v, I(40));
        if (!sixteen()) {
            e3(MIR_RSH, R(d), R(d), I(16));
            return d;
        }
        e3(MIR_RSH, R(d), R(d), I(48));
        e3(MIR_LSH, R(d), R(d), I(16));
        return d;
    }

    // A bus word into the data ALU (immediate data, a move into A or B): sign-extended into the MSP;
    // in SA mode the 16-bit datum is right-aligned on the bus.
    MIR_reg_t bus_word(MIR_reg_t v) {
        const MIR_reg_t d = op3(MIR_LSH, R(v), I(sixteen() ? 48 : 40));
        e3(MIR_RSH, R(d), R(d), I(sixteen() ? 32 : 16));
        return d;
    }

    i64 bus_constant(u32 v) const { return sixteen() ? static_cast<i64>(static_cast<i16>(v & 0xffff)) * 65536 : static_cast<i64>(static_cast<i32>(v << 8)) * 65536; }
    // X1:X0 or Y1:Y0 as one operand (in SA mode their data).
    MIR_reg_t long_word(MIR_reg_t high, MIR_reg_t low) {
        if (sixteen()) {
            const MIR_reg_t h = op3(MIR_LSH, R(high), I(40));
            e3(MIR_RSH, R(h), R(h), I(48));
            e3(MIR_LSH, R(h), R(h), I(16));
            e3(MIR_OR, R(h), R(h), R(datum(low)));
            return h;
        }
        const MIR_reg_t d = op3(MIR_LSH, R(high), I(24));
        e3(MIR_OR, R(d), R(d), R(low));
        e3(MIR_LSH, R(d), R(d), I(16));
        e3(MIR_RSH, R(d), R(d), I(16));
        return d;
    }

    MIR_reg_t jjj_source(u32 jjj, u32 d) {
        switch (jjj) {
            case 0: case 1: return acc(d ^ 1);
            case 2: return long_word(D(1), D(0));
            case 3: return long_word(D(3), D(2));
            default: return register_word(R(D(jj_index[jjj - 4])));
        }
    }
    struct sum { MIR_reg_t value, carry, overflow; };
    sum addw(MIR_op_t a, MIR_op_t b, MIR_op_t cin, bool has_cin) {
        const MIR_reg_t ua = op3(MIR_AND, a, I(width_mask())), ub = op3(MIR_AND, b, I(width_mask()));
        const MIR_reg_t raw = op3(MIR_ADD, R(ua), R(ub));
        if (has_cin) e3(MIR_ADD, R(raw), R(raw), cin);
        const MIR_reg_t value = sext(R(raw), W());
        const MIR_reg_t carry = op3(MIR_URSH, R(raw), I(W()));
        const MIR_reg_t exact = op3(MIR_ADD, a, b);
        if (has_cin) e3(MIR_ADD, R(exact), R(exact), cin);
        const MIR_reg_t overflow = op3(MIR_NE, R(value), R(exact));
        return {value, carry, overflow};
    }

    sum subw(MIR_op_t a, MIR_op_t b, MIR_op_t bin, bool has_bin) {
        const MIR_reg_t ua = op3(MIR_AND, a, I(width_mask())), ub = op3(MIR_AND, b, I(width_mask()));
        const MIR_reg_t diff = op3(MIR_SUB, R(ua), R(ub));
        if (has_bin) e3(MIR_SUB, R(diff), R(diff), bin);
        const MIR_reg_t value = sext(R(diff), W());
        MIR_reg_t carry;
        if (has_bin) {
            const MIR_reg_t sb = op3(MIR_ADD, R(ub), bin);
            carry = op3(MIR_ULT, R(ua), R(sb));
        } else carry = op3(MIR_ULT, R(ua), R(ub));
        const MIR_reg_t exact = op3(MIR_SUB, a, b);
        if (has_bin) e3(MIR_SUB, R(exact), R(exact), bin);
        const MIR_reg_t overflow = op3(MIR_NE, R(value), R(exact));
        return {value, carry, overflow};
    }

    std::pair<MIR_reg_t, MIR_reg_t> addw_value(MIR_op_t a, MIR_op_t b, bool subtract = false) {
        const MIR_reg_t exact = op3(subtract ? MIR_SUB : MIR_ADD, a, b);
        const MIR_reg_t value = sext(R(exact), W());
        return {value, op3(MIR_NE, R(value), R(exact))};
    }

    // The scaling mode, SR S1:S0: 0 none, 1 down, 2 up. It moves the integer portion's low bit,
    // the rounding bit, the bit S watches and the bus shift.
    u32 scaling() const {
        const u32 m = (sr_mode() >> 10) & 3;
        return m == 3 ? 0 : m;
    }

    u32 integer_low() const { return scaling() == 1 ? W() - 8 : scaling() == 2 ? W() - 10 : W() - 9; }
    u32 rounding_position() const { return scaling() == 1 ? P() : scaling() == 2 ? P() - 2 : P() - 1; }
    // Rounding at the LSP's MSB (moved by scaling): add half an LSB of the MSP; convergent rounding
    // (RM clear) also clears the MSP's LSB when the LSP was exactly half.
    std::pair<MIR_reg_t, MIR_reg_t> round_value(MIR_reg_t v) {
        const u32 position = rounding_position();
        const i64 low_mask = (static_cast<i64>(1) << (position + 1)) - 1;
        const auto [rounded_value, rounded_overflow] = addw_value(R(v), I(static_cast<i64>(1) << position));
        const MIR_reg_t x = mov(R(rounded_value));
        if (!rm()) {
            const MIR_label_t keep = label();
            const MIR_reg_t low = op3(MIR_AND, R(x), I(low_mask));
            br(MIR_BNE, keep, R(low), I(0));
            e3(MIR_AND, R(x), R(x), I(~(static_cast<i64>(1) << (position + 1))));
            place(keep);
        }
        e3(MIR_AND, R(x), R(x), I(~low_mask));
        return {x, rounded_overflow};
    }

    // E U N Z from a result; L latches V.
    void standard_flags(MIR_reg_t v, MIR_op_t overflow, bool has_carry, MIR_op_t carry) {
        e3(MIR_RSH, R(Fw(flag_e)), R(v), I(integer_low() - 1)); // E and U
        e3(MIR_URSH, R(Fw(flag_n)), R(v), I(63));
        e3(MIR_EQ, R(Fw(flag_z)), R(v), I(0));
        e2(MIR_MOV, R(Fw(flag_v)), overflow);
        const MIR_reg_t l = Fw(flag_l);
        e3(MIR_OR, R(l), R(l), overflow);
        if (has_carry) e2(MIR_MOV, R(Fw(flag_c)), carry);
    }

    // Logical results (a part's bits): N its MSB, Z, V cleared.
    void logic_flags(MIR_reg_t v) {
        const MIR_reg_t n = Fw(flag_n);
        e3(MIR_URSH, R(n), R(v), I(P() - 1));
        e3(MIR_AND, R(n), R(n), I(1));
        e3(MIR_EQ, R(Fw(flag_z)), R(v), I(0));
        e2(MIR_MOV, R(Fw(flag_v)), I(0));
    }

    // An arithmetic result: saturated in SM mode to W-8 bits by the test of bits W-1, W-8 and W-9;
    // a rounding instruction to a rounded limit.
    void finish(u32 d, MIR_reg_t v, MIR_op_t overflow, bool has_carry, MIR_op_t carry, bool store, bool saturable, bool rounded) {
        MIR_reg_t value = v;
        MIR_op_t ovf = overflow;
        if (saturable && sm()) {
            const u32 w = W();
            value = mov(R(v));
            const MIR_reg_t o = mov(overflow);
            ovf = R(o);
            const MIR_reg_t b = op3(MIR_RSH, R(v), I(w - 9));
            e3(MIR_AND, R(b), R(b), I(3));
            const MIR_reg_t sign = op3(MIR_RSH, R(v), I(63));
            e3(MIR_AND, R(sign), R(sign), I(3));
            const MIR_label_t fine = label(), positive = label();
            br(MIR_BEQ, fine, R(b), R(sign));
            e2(MIR_MOV, R(o), I(1));
            br(MIR_BEQ, positive, R(sign), I(0));
            e2(MIR_MOV, R(value), I(-(static_cast<i64>(1) << (w - 9))));
            jmp(fine);
            place(positive);
            const i64 max = (static_cast<i64>(1) << (w - 9)) - 1;
            e2(MIR_MOV, R(value), I(rounded ? max & ~part_mask() : max));
            place(fine);
        }
        if (store) set_acc(d, value);
        standard_flags(value, ovf, has_carry, carry);
    }

    // The MSP logical operations work on: bits 47-24, or 47-32 in SA mode.
    MIR_reg_t msp(u32 d) {
        const MIR_reg_t v = op3(MIR_RSH, R(A(d)), I(sixteen() ? 32 : 24));
        e3(MIR_AND, R(v), R(v), I(part_mask()));
        return v;
    }

    void set_msp(u32 d, MIR_reg_t v) {
        const u32 at = sixteen() ? 32 : 24;
        const MIR_reg_t a = Aw(d);
        e3(MIR_AND, R(a), R(a), I(~(part_mask() << at)));
        const MIR_reg_t s = op3(MIR_LSH, R(v), I(at));
        e3(MIR_OR, R(a), R(a), R(s));
    }

    // The condition codes, table 12-18.
    MIR_reg_t condition(u32 cccc) {
        MIR_reg_t v;
        switch (cccc & 7) {
            case 0: v = mov(R(F(flag_c))); break;
            case 1: v = op3(MIR_XOR, R(F(flag_n)), R(F(flag_v))); break;
            case 2: v = mov(R(F(flag_z))); break;
            case 3: v = mov(R(F(flag_n))); break;
            case 4: {
                const MIR_reg_t s = F(flag_e);
                v = op3(MIR_OR, R(flag_U(s)), R(flag_E(s)));
                e3(MIR_XOR, R(v), R(v), I(1));
                e3(MIR_OR, R(v), R(v), R(F(flag_z)));
                break;
            }
            case 5: v = flag_E(F(flag_e)); break;
            case 6: v = mov(R(F(flag_l))); break;
            default: v = op3(MIR_XOR, R(F(flag_n)), R(F(flag_v))); e3(MIR_OR, R(v), R(v), R(F(flag_z))); break;
        }
        // Codes 0-7 are the negations of these conditions; 8-15 the conditions.
        if (!(cccc & 8)) e3(MIR_XOR, R(v), R(v), I(1));
        return v;
    }

    // S latches when the value grows into the bit it watches (moved by scaling).
    void latch_scaling(MIR_reg_t v) {
        const u32 grow = scaling() == 1 ? W() - 9 : scaling() == 2 ? W() - 11 : W() - 10;
        const MIR_reg_t s1 = op3(MIR_RSH, R(v), I(grow - 1)), s2 = op3(MIR_RSH, R(v), I(grow));
        e3(MIR_XOR, R(s1), R(s1), R(s2));
        e3(MIR_AND, R(s1), R(s1), I(1));
        const MIR_reg_t s = Fw(flag_s);
        e3(MIR_OR, R(s), R(s), R(s1));
    }

    // A full accumulator onto the bus: S latched, the MSP taken at the scaled position (in SA mode a
    // 16-bit datum, sign-extended), limited (L set) when the integer portion is in use.
    MIR_reg_t read_accumulator(u32 d) {
        const MIR_reg_t v = acc(d);
        latch_scaling(v);
        const MIR_reg_t lim = Fw(flag_l);
        const MIR_reg_t out = op3(MIR_RSH, R(v), I(scaling() == 1 ? P() + 1 : scaling() == 2 ? P() - 1 : P()));
        if (sixteen()) {
            e3(MIR_LSH, R(out), R(out), I(48));
            e3(MIR_RSH, R(out), R(out), I(48));
        }
        e3(MIR_AND, R(out), R(out), I(0xffffff));
        const MIR_reg_t e = op3(MIR_RSH, R(v), I(integer_low()));
        e3(MIR_ADD, R(e), R(e), I(1));
        const MIR_label_t done = label();
        br(MIR_UBLE, done, R(e), I(1));
        const MIR_reg_t neg = op3(MIR_URSH, R(v), I(63));
        // The limit: $7FFFFF or $800000 ($007FFF or $FF8000 in SA mode).
        if (sixteen()) {
            e3(MIR_MUL, R(out), R(neg), I(0xff0001));
            e3(MIR_ADD, R(out), R(out), I(0x7fff));
        } else e3(MIR_ADD, R(out), R(neg), I(0x7fffff));
        e2(MIR_MOV, R(lim), I(1));
        place(done);
        return out;
    }

    // In SA mode X0-Y1 and the accumulators' parts move their 16-bit data.
    bool read_register(u32 code, MIR_reg_t &value) {
        if (code >= r_x0 && code < r_a0) {
            value = sixteen() ? datum(D(code - r_x0)) : D(code - r_x0);
            return true;
        }
        switch (code) {
            case r_a0: case r_b0: value = sixteen() ? datum(A(code & 1)) : op3(MIR_AND, R(A(code & 1)), I(0xffffff)); return true;
            case r_a1: case r_b1: value = msp(code & 1); return true;
            case r_a2: case r_b2: value = op3(MIR_RSH, R(A(code & 1)), I(48)); e3(MIR_AND, R(value), R(value), I(0xffffff)); return true;
            case r_a: case r_b: value = read_accumulator(code & 1); return true;
            // The program controller's registers, R, N and M: 16 bits in SC mode.
            case r_sr: value = current_sr(); e3(MIR_AND, R(value), R(value), I(address_mask())); return true;
            case r_lc: value = op3(MIR_AND, R(get(item_lc)), I(address_mask())); return true;
            case r_la: case r_ep: case r_sz: case r_omr: case r_sp: {
                const i64 o = code == r_la ? o_la : code == r_ep ? o_ep : code == r_sz                               ? o_sz : code == r_omr                              ? o_omr : o_sp;
                value = mov(M32(o));
                e3(MIR_AND, R(value), R(value), I(address_mask()));
                return true;
            }
            case r_vba: value = mov(M32(o_vba)); e3(MIR_AND, R(value), R(value), I(address_mask() & 0xffff00)); return true;
            case r_sc: value = mov(M32(o_sc)); e3(MIR_AND, R(value), R(value), I(0x1f)); return true;
            case r_ssl: {
                const MIR_reg_t sp = mov(M32(o_sp));
                e3(MIR_AND, R(sp), R(sp), I(15));
                value = mov(M32(o_stack + 4, sp, 8));
                e3(MIR_AND, R(value), R(value), I(address_mask()));
                return true;
            }
            default: break;
        }
        if (code >= r_r0 && code < r_r0 + 8) {
            value = compat() ? op3(MIR_AND, R(Rn(code - r_r0)), I(0xffff)) : Rn(code - r_r0);
            return true;
        }
        if (code >= r_n0 && code < r_n0 + 8) {
            value = compat() ? op3(MIR_AND, R(Nn(code - r_n0)), I(0xffff)) : Nn(code - r_n0);
            return true;
        }
        if (code >= r_m0 && code < r_m0 + 8) {
            value = mov(I(key().m[code - r_m0] & address_mask()));
            return true;
        }
        return false;
    }

    bool writable(u32 code) const { return code >= r_x0 && code < 32; }
    void write_register(u32 code, MIR_reg_t v) {
        // A data-ALU register or part: 24 bits, or in SA mode the datum into bits 23-8.
        const auto part = [&] {
            const MIR_reg_t s = op3(MIR_AND, R(v), I(sixteen() ? 0xffff : 0xffffff));
            if (sixteen()) e3(MIR_LSH, R(s), R(s), I(8));
            return s;
        };
        if (code >= r_x0 && code < r_a0) {
            e2(MIR_MOV, R(Dw(code - r_x0)), R(part()));
            return;
        }
        switch (code) {
            case r_a0: case r_b0: {
                const MIR_reg_t s = part();
                const MIR_reg_t a = Aw(code & 1);
                e3(MIR_AND, R(a), R(a), I(~static_cast<i64>(0xffffff)));
                e3(MIR_OR, R(a), R(a), R(s));
                return;
            }
            case r_a1: case r_b1: {
                const MIR_reg_t s = part();
                e3(MIR_LSH, R(s), R(s), I(24));
                const MIR_reg_t a = Aw(code & 1);
                e3(MIR_AND, R(a), R(a), I(~(static_cast<i64>(0xffffff) << 24)));
                e3(MIR_OR, R(a), R(a), R(s));
                return;
            }
            case r_a2: case r_b2: {
                const MIR_reg_t s = op3(MIR_AND, R(v), I(0xff));
                e3(MIR_LSH, R(s), R(s), I(48));
                const MIR_reg_t a = Aw(code & 1);
                e3(MIR_AND, R(a), R(a), I((static_cast<i64>(1) << 48) - 1));
                e3(MIR_OR, R(a), R(a), R(s));
                e3(MIR_LSH, R(a), R(a), I(8));
                e3(MIR_RSH, R(a), R(a), I(8));
                return;
            }
            case r_a: case r_b: set_acc(code & 1, bus_word(v)); return;
            default: break;
        }
        if (code >= r_r0 && code < r_r0 + 8) {
            e3(MIR_AND, R(Rw(code - r_r0)), R(v), I(address_mask()));
            return;
        }
        e3(MIR_AND, R(Nw(code - r_n0)), R(v), I(address_mask()));
    }

    // Immediate short data: a signed fraction in the MSBs of X0-Y1, A and B; an unsigned integer in
    // the LSBs of A0-B1 (bits 15-8 in SA mode), A2/B2, and the AGU registers.
    void write_short_immediate(u32 code, u32 imm) {
        imm &= 0xff;
        if (code >= r_x0 && code < r_a0) {
            e2(MIR_MOV, R(Dw(code - r_x0)), I(static_cast<i64>(imm) << 16));
            return;
        }
        switch (code) {
            case r_a: case r_b: e2(MIR_MOV, R(Aw(code & 1)), I(static_cast<i64>(static_cast<i8>(imm)) << 40)); return;
            case r_a0: case r_b0: case r_a1: case r_b1: {
                const u32 shift = code >= r_a1 ? 24 : 0;
                const MIR_reg_t a = Aw(code & 1);
                e3(MIR_AND, R(a), R(a), I(~(static_cast<i64>(0xffffff) << shift)));
                e3(MIR_OR, R(a), R(a), I(static_cast<i64>(sixteen() ? imm << 8 : imm) << shift));
                return;
            }
            default: write_register(code, mov(I(imm))); return;
        }
    }

    struct place_t { enum { ram, rom, peripheral, invalid } where{invalid}; bool dynamic{}, window{}; i64 offset{}; MIR_reg_t offset_reg{}; u32 address{}; u8 scale{1}; };
    static i64 window_offset(bool y) { return y ? static_cast<i64>(core::y_window) : 0; }
    place_t static_place(bool y, u32 a) {
        place_t p;
        p.address = a;
        const bool gp = dsp.model == kind::general;
        // The GP's buses decode Y's low 12 address bits and X's low 14 below its peripherals:
        // RAM Y:0-7FF, X:0-BFF, MIXBUF at X:C00 and X:1400. The EP's Y bus decodes 13: RAM Y:0-FF
        // and ROM Y:800-FFF.
        if (gp && (y || a < 0xffff80u)) {
            const u32 e = core::gp_data_address(y, a);
            if (y) {
                if (e < 0x800u) {
                    p.where = place_t::ram;
                    p.offset = o_y + 4 * static_cast<i64>(e);
                }
                return p;
            }
            if (e < 0xc00u) {
                p.where = place_t::ram;
                p.offset = o_x + 4 * static_cast<i64>(e);
            } else if (e < 0x1000u) {
                p.where = place_t::ram;
                p.offset = o_mix + 4 * static_cast<i64>(e - 0xc00);
            } else if (e >= 0x1400 && e < 0x1800) {
                p.where = place_t::ram;
                p.offset = o_mix + 4 * static_cast<i64>(e - 0x1400);
            }
            return p;
        }
        if (y) {
            const u32 e = a & 0x1fff;
            if (e < 0x100u) {
                p.where = place_t::ram;
                p.offset = o_y + 4 * static_cast<i64>(e);
            } else if (e >= 0x800u && e < 0x1000u) {
                p.where = place_t::rom;
                p.offset = o_y_rom + 4 * static_cast<i64>(e - 0x800);
            }
            return p;
        }
        if (a < 0xc00u) {
            p.where = place_t::ram;
            p.offset = o_x + 4 * static_cast<i64>(a);
            return p;
        }
        if (is_peripheral(a)) p.where = place_t::peripheral;
        return p;
    }

    place_t dynamic_place(bool y, MIR_reg_t a, MIR_label_t miss, bool load) {
        place_t p;
        p.where = place_t::ram;
        p.dynamic = true;
        const bool gp = dsp.model == kind::general;
        if (y == gp) {
            br(MIR_UBGE, miss, R(a), I(y ? 0x800 : 0xc00));
            p.offset = y ? o_y : o_x;
            p.offset_reg = a;
            p.scale = 4;
            return p;
        }
        if (y) {
            // The EP's 13-bit Y decode.
            p.offset_reg = t();
            const MIR_reg_t o = p.offset_reg;
            e3(MIR_AND, R(o), R(a), I(0x1fff));
            if (!load) {
                br(MIR_UBGE, miss, R(o), I(0x100));
                e3(MIR_LSH, R(o), R(o), I(2));
                e3(MIR_ADD, R(o), R(o), I(o_y));
                return p;
            }
            const MIR_label_t rom = label(), done = label();
            br(MIR_UBGE, rom, R(o), I(0x100));
            e3(MIR_LSH, R(o), R(o), I(2));
            e3(MIR_ADD, R(o), R(o), I(o_y));
            jmp(done);
            place(rom);
            e3(MIR_SUB, R(o), R(o), I(0x800));
            br(MIR_UBGE, miss, R(o), I(0x800));
            e3(MIR_LSH, R(o), R(o), I(2));
            e3(MIR_ADD, R(o), R(o), I(o_y_rom));
            place(done);
            return p;
        }
        if (fast) {
            // The GP's X RAM and both MIXBUF places.
            const MIR_label_t ok = label();
            br(MIR_UBLT, ok, R(a), I(0x1000));
            br(MIR_UBGE, miss, R(op3(MIR_SUB, R(a), I(0x1400))), I(0x400));
            place(ok);
            p.window = true;
            p.offset = window_offset(false);
            p.offset_reg = a;
            return p;
        }
        p.offset_reg = t();
        const MIR_reg_t o = p.offset_reg;
        const MIR_label_t high = label(), upper = label(), done = label();
        br(MIR_UBGE, high, R(a), I(0xc00));
        e3(MIR_LSH, R(o), R(a), I(2));
        e3(MIR_ADD, R(o), R(o), I(o_x));
        jmp(done);
        place(high);
        br(MIR_UBGE, upper, R(a), I(0x1000));
        e3(MIR_SUB, R(o), R(a), I(0xc00));
        e3(MIR_LSH, R(o), R(o), I(2));
        e3(MIR_ADD, R(o), R(o), I(o_mix));
        jmp(done);
        place(upper);
        e3(MIR_SUB, R(o), R(a), I(0x1400));
        br(MIR_UBGE, miss, R(o), I(0x400));
        e3(MIR_LSH, R(o), R(o), I(2));
        e3(MIR_ADD, R(o), R(o), I(o_mix));
        place(done);
        return p;
    }

    MIR_op_t ram(const place_t &p) {
        if (p.window) return MIR_new_mem_op(ctx, MIR_T_U32, window_disp + p.offset, p_window, p.dynamic ? p.offset_reg : 0, p.dynamic ? 4 : 1);
        return p.dynamic ? MIR_new_mem_op(ctx, MIR_T_U32, p.offset, p_dsp, p.offset_reg, p.scale) : M32(p.offset);
    }

    bool unchecked(bool y) const { return fast && may_interpret() && !(y && dsp.model == kind::encoder); }
    MIR_op_t unchecked_word(bool y, MIR_reg_t a) {
        MIR_op_t m = MIR_new_mem_op(ctx, MIR_T_U32, unchecked_disp + window_offset(y), p_unchecked, a, 4);
        m.u.mem.code_marker = static_cast<u32>(sites.size() + 2);
        return m;
    }

    void note_site(MIR_insn_t access) {
        if (patching) site_patch.push_back(sites.size());
        sites.push_back({access, cur->pc, static_cast<i64>(cur_len - cur_index), dirty, held});
    }

    MIR_reg_t unchecked_load(bool y, MIR_reg_t a) {
        const MIR_reg_t v = t();
        const MIR_insn_t i = MIR_new_insn(ctx, MIR_MOV, R(v), unchecked_word(y, a));
        ap(i);
        note_site(i);
        return v;
    }

    void unchecked_store(bool y, MIR_reg_t a, MIR_reg_t v) {
        const MIR_insn_t i = MIR_new_insn(ctx, MIR_MOV, unchecked_word(y, a), R(v));
        ap(i);
        note_site(i);
    }

    MIR_reg_t bit_reverse24(MIR_reg_t v) {
        MIR_reg_t x = v;
        static constexpr struct { u32 shift; i64 mask; } swaps[]{{1, 0x555555}, {2, 0x333333}, {4, 0x0f0f0f}};
        for (const auto &w : swaps) {
            const MIR_reg_t low = op3(MIR_AND, R(x), I(w.mask));
            e3(MIR_LSH, R(low), R(low), I(w.shift));
            const MIR_reg_t high = op3(MIR_URSH, R(x), I(w.shift));
            e3(MIR_AND, R(high), R(high), I(w.mask));
            x = op3(MIR_OR, R(low), R(high));
        }
        const MIR_reg_t out = op3(MIR_AND, R(x), I(0xff));
        e3(MIR_LSH, R(out), R(out), I(16));
        const MIR_reg_t top = op3(MIR_URSH, R(x), I(16));
        e3(MIR_AND, R(top), R(top), I(0xff));
        const MIR_reg_t middle = op3(MIR_AND, R(x), I(0xff00));
        e3(MIR_OR, R(out), R(out), R(middle));
        e3(MIR_OR, R(out), R(out), R(top));
        return out;
    }

    MIR_reg_t modify(u32 rn, MIR_reg_t r, MIR_reg_t offset, i64 k) {
        const u32 m = key().m[rn & 7] & 0xffff;
        const MIR_op_t delta = offset ? R(offset) : I(k);
        // In SC mode Rn and the result are 16 bits.
        if (compat()) r = op3(MIR_AND, R(r), I(0xffff));
        if (m == 0xffff) {
            const MIR_reg_t v = op3(MIR_ADD, R(r), delta);
            e3(MIR_AND, R(v), R(v), I(address_mask()));
            return v;
        }
        if ((m & 0xc000) == 0x8000) {
            // Multiple wrap-around: the low bits (2^k - 1) wrap, the bits above them stay.
            const u32 wrap = m & 0x3fff;
            const MIR_reg_t v = op3(MIR_ADD, R(r), delta);
            e3(MIR_AND, R(v), R(v), I(wrap));
            const MIR_reg_t high = op3(MIR_AND, R(r), I(address_mask() & ~static_cast<i64>(wrap)));
            e3(MIR_OR, R(v), R(v), R(high));
            return v;
        }
        MIR_reg_t negative{}, magnitude{};
        if (offset) {
            negative = op3(MIR_LT, R(offset), I(0));
            magnitude = mov(R(offset));
            const MIR_label_t positive = label();
            bf(positive, R(negative));
            e2(MIR_NEG, R(magnitude), R(offset));
            place(positive);
        }
        if (!m) {
            // Reverse carry: the bit-reversed magnitude added to (or taken from) the bit-reversed
            // address, the carry running from the MSB down.
            const MIR_reg_t reversed = bit_reverse24(r);
            MIR_reg_t sum;
            if (offset) {
                e3(MIR_AND, R(magnitude), R(magnitude), I(0xffffff));
                const MIR_reg_t step = bit_reverse24(magnitude);
                sum = op3(MIR_ADD, R(reversed), R(step));
                const MIR_label_t done = label();
                bf(done, R(negative));
                e3(MIR_SUB, R(sum), R(reversed), R(step));
                place(done);
            } else sum = op3(k < 0 ? MIR_SUB : MIR_ADD, R(reversed), I(bit_reversed24(static_cast<u32>(k < 0 ? -k : k) & 0xffffff)));
            e3(MIR_AND, R(sum), R(sum), I(0xffffff));
            const MIR_reg_t out = bit_reverse24(sum);
            if (compat()) e3(MIR_AND, R(out), R(out), I(0xffff));
            return out;
        }
        // Modulo M+1 within the 2^k block holding Rn. An offset that is a nonzero multiple of 2^k
        // moves to the same place in another block.
        const u32 modulus = m + 1;
        u32 block = 1;
        while (block < modulus) block <<= 1;
        const MIR_reg_t v = op3(MIR_ADD, R(r), delta);
        const MIR_reg_t base = op3(MIR_AND, R(r), I(~static_cast<i64>(block - 1)));
        const MIR_label_t done = label();
        if (offset) {
            const MIR_reg_t within = op3(MIR_AND, R(magnitude), I(block - 1));
            const MIR_label_t wraps = label(), below = label();
            br(MIR_BNE, wraps, R(within), I(0));
            br(MIR_BNE, done, R(magnitude), I(0));
            place(wraps);
            br(MIR_BLT, below, R(offset), I(0));
            br(MIR_BEQ, done, R(offset), I(0));
            const MIR_reg_t upper = op3(MIR_ADD, R(base), I(m));
            br(MIR_BLE, done, R(v), R(upper));
            e3(MIR_SUB, R(v), R(v), I(modulus));
            jmp(done);
            place(below);
            br(MIR_BGE, done, R(v), R(base));
            e3(MIR_ADD, R(v), R(v), I(modulus));
        } else if (k && (k < 0 ? -k : k) % block) {
            if (k > 0) {
                const MIR_reg_t upper = op3(MIR_ADD, R(base), I(m));
                br(MIR_BLE, done, R(v), R(upper));
                e3(MIR_SUB, R(v), R(v), I(modulus));
            } else {
                br(MIR_BGE, done, R(v), R(base));
                e3(MIR_ADD, R(v), R(v), I(modulus));
            }
        }
        place(done);
        e3(MIR_AND, R(v), R(v), I(address_mask()));
        return v;
    }
    struct address_t { bool dynamic{}; u32 value{}; MIR_reg_t reg{}; bool update{}; u32 rn{}; MIR_reg_t updated{}; };
    bool effective(const operand &o, address_t &out) {
        out = {};
        if (o.mode == operand::absolute) {
            out.value = o.value & address_mask();
            return true;
        }
        const u32 rn = o.rn & 7;
        if ((o.mode > 7 && o.mode != operand::displacement) || o.mode == 6) return false;
        const MIR_reg_t rv = compat() ? op3(MIR_AND, R(Rn(rn)), I(0xffff)) : Rn(rn);
        out.dynamic = true;
        if (o.mode == 4) {
            out.reg = rv;
            return true;
        }
        if (!agu(rn)) return false;
        // Rn moved by Nn (taken away for (Rn)-Nn): linear addresses wrap at 24 bits (16 in SC mode)
        // whatever the sign.
        const auto by_n = [&](bool subtract) -> MIR_reg_t {
            if ((key().m[rn] & 0xffff) == 0xffff) {
                const MIR_reg_t v = op3(subtract ? MIR_SUB : MIR_ADD, R(rv), R(Nn(rn)));
                e3(MIR_AND, R(v), R(v), I(address_mask()));
                return v;
            }
            const MIR_reg_t n = sext(R(Nn(rn)), compat() ? 16 : 24);
            if (subtract) e2(MIR_NEG, R(n), R(n));
            return modify(rn, rv, n, 0);
        };
        switch (o.mode) {
            case 0: out.reg = rv; out.update = true; out.rn = rn; out.updated = by_n(true); return true;
            case 1: out.reg = rv; out.update = true; out.rn = rn; out.updated = by_n(false); return true;
            case 2: out.reg = rv; out.update = true; out.rn = rn; out.updated = modify(rn, rv, 0, -1); return true;
            case 3: out.reg = rv; out.update = true; out.rn = rn; out.updated = modify(rn, rv, 0, 1); return true;
            case 4: out.reg = rv; return true;
            case 5: out.reg = by_n(false); return true;
            case 7: out.reg = modify(rn, rv, 0, -1); out.update = true; out.rn = rn; out.updated = out.reg; return true;
            case operand::displacement: out.reg = modify(rn, rv, 0, static_cast<i64>(static_cast<i32>((o.value & 0xffffff) << 8)) >> 8); return true;
            default: return false;
        }
    }

    // DMA in flight that has finished retires: RUN clears, EOL latches in the status, whenever it
    // is not frozen.
    void retire_dma_at(MIR_reg_t at, bool force) {
        const MIR_label_t done = label();
        br(MIR_BEQ, done, R(mov(M8(o_dma_in_flight))), I(0));
        const MIR_reg_t control = mov(M32(o_dma_control));
        br(MIR_BNE, done, R(op3(MIR_AND, R(control), I(8))), I(0));
        if (!force) br(MIR_UBLT, done, R(at), R(mov(M64(o_dma_done_at))));
        e2(MIR_MOV, M8(o_dma_in_flight), I(0));
        e3(MIR_AND, R(control), R(control), I(~static_cast<i64>(16)));
        e3(MIR_OR, R(control), R(control), I(32));
        e2(MIR_MOV, M32(o_dma_control), R(control));
        const MIR_reg_t status = op3(MIR_OR, R(mov(M32(o_status))), I(0x80));
        e2(MIR_MOV, M32(o_status), R(status));
        place(done);
    }

    MIR_reg_t read_peripheral(u32 address) {
        retire_dma_at(now(), false);
        i64 at;
        if (address >= 0xffffb0 && address <= 0xffffb2) at = o_control + 4 * static_cast<i64>(address - 0xffffb0);
        else switch (address) {
            case 0xffffb3: at = o_serial; break;
            case 0xffffc5: at = o_status; break;
            case 0xffffca: at = o_encoder_ca; break;
            case 0xffffd4: at = o_dma_next; break;
            case 0xffffd5: at = o_dma_start; break;
            case 0xffffd6: at = o_dma_control; break;
            default: at = o_dma_configuration; break; // 0xffffd7
        }
        return mov(M32(at));
    }
    bool past_passes{};
    u32 current_word() const { return in_rep ? in_rep->word : past_passes ? cur->body_word : cur->word; }
    MIR_label_t stop_exit() { return exit_to(cur->pc, static_cast<i64>(cur_len - cur_index), exit::stopped); }
    MIR_label_t fault_exit(core::fault why) {
        const MIR_label_t at = stop_exit();
        deferred.back().stop = why;
        deferred.back().stop_word = current_word();
        return at;
    }

    void fault(core::fault why) { jmp(fault_exit(why)); }
    bool address_of(const operand &o, address_t &a) {
        if (effective(o, a)) return true;
        fault(core::fault::mode);
        a = address_t{};
        a.reg = a.updated = mov(I(0));
        return false;
    }

    bool may_interpret() const { return !in_rep && !vector_words && !cur_checked; }
    MIR_label_t interpret_exit() { return exit_to(cur->pc, static_cast<i64>(cur_len - cur_index), exit::interpret); }
    bool past_gp_memory(bool y, u32 a) const { return dsp.model == kind::general && core::past_gp_memory(y, a); }
    MIR_reg_t load_data(bool y, const address_t &a, bool before = false) {
        if (!a.dynamic) {
            const place_t p = static_place(y, a.value);
            if (p.where == place_t::ram || p.where == place_t::rom) return mov(ram(p));
            if (p.where == place_t::peripheral && !y && peripheral_readable(dsp.model, p.address)) return read_peripheral(p.address);
            if (past_gp_memory(y, a.value)) {
                const MIR_reg_t v = t();
                read_helper(y, mov(I(a.value)), v);
                return v;
            }
            fault(core::fault::data_address);
            return mov(I(0));
        }
        if (before && unchecked(y)) return unchecked_load(y, a.reg);
        const MIR_reg_t v = t();
        if (before && may_interpret()) {
            const place_t p = dynamic_place(y, a.reg, interpret_exit(), true);
            e2(MIR_MOV, R(v), ram(p));
            return v;
        }
        const MIR_label_t slow = label(), done = label();
        const place_t p = dynamic_place(y, a.reg, slow, true);
        e2(MIR_MOV, R(v), ram(p));
        jmp(done);
        place(slow);
        read_helper(y, a.reg, v);
        place(done);
        return v;
    }

    void read_helper(bool y, MIR_reg_t address, MIR_reg_t v) {
        const MIR_reg_t res = t(), at = now();
        ap(MIR_new_call_insn(ctx, 8, MIR_new_ref_op(ctx, proto_rdata), MIR_new_ref_op(ctx, imp_rdata), R(res), R(p_dsp), I(y), R(address), R(at), I(current_word())));
        br(MIR_BEQ, stop_exit(), R(op3(MIR_URSH, R(res), I(32))), I(static_cast<i64>(helper_stopped)));
        e3(MIR_AND, R(v), R(res), I(0xffffff));
    }

    void write_helper(bool y, MIR_reg_t address, MIR_reg_t v) {
        if (!leave_after) leave_after = mov(I(0));
        const MIR_reg_t res = t(), at = now();
        ap(MIR_new_call_insn(ctx, 9, MIR_new_ref_op(ctx, proto_wdata), MIR_new_ref_op(ctx, imp_wdata), R(res), R(p_dsp), I(y), R(address), R(v), R(at), I(current_word())));
        br(MIR_BEQ, stop_exit(), R(res), I(static_cast<i64>(helper_stopped)));
        const MIR_reg_t after = op3(MIR_EQ, R(res), I(static_cast<i64>(helper_exit_after)));
        e3(MIR_OR, R(leave_after), R(leave_after), R(after));
    }

    void store_data(bool y, const address_t &a, MIR_reg_t v) {
        if (!a.dynamic) {
            const place_t p = static_place(y, a.value);
            if (p.where == place_t::ram) {
                e2(MIR_MOV, ram(p), R(v));
                return;
            }
            if (p.where == place_t::rom) return; // the ROM keeps its word
            if (p.where == place_t::peripheral && !y && peripheral_writable(dsp.model, p.address)) {
                mark_leave(write_peripheral(p.address, v));
                return;
            }
            if (past_gp_memory(y, a.value)) {
                write_helper(y, mov(I(a.value)), v);
                return;
            }
            fault(core::fault::data_address);
            return;
        }
        const MIR_label_t slow = label(), done = label();
        if (!leave_after) leave_after = mov(I(0));
        const place_t p = dynamic_place(y, a.reg, slow, false);
        e2(MIR_MOV, ram(p), R(v));
        jmp(done);
        place(slow);
        write_helper(y, a.reg, v);
        place(done);
    }

    MIR_reg_t program_read(const address_t &a) {
        const MIR_reg_t at = a.dynamic ? a.reg : mov(I(a.value)), res = t();
        ap(MIR_new_call_insn(ctx, 6, MIR_new_ref_op(ctx, proto_pread), MIR_new_ref_op(ctx, imp_pread), R(res), R(p_dsp), R(at), I(current_word())));
        br(MIR_BEQ, stop_exit(), R(op3(MIR_URSH, R(res), I(32))), I(static_cast<i64>(helper_stopped)));
        return op3(MIR_AND, R(res), I(0xffffff));
    }

    MIR_reg_t program_write(const address_t &a, MIR_reg_t v) {
        const MIR_reg_t at = a.dynamic ? a.reg : mov(I(a.value)), res = t();
        ap(MIR_new_call_insn(ctx, 7, MIR_new_ref_op(ctx, proto_pwrite), MIR_new_ref_op(ctx, imp_pwrite), R(res), R(p_dsp), R(at), R(v), I(current_word())));
        br(MIR_BEQ, stop_exit(), R(res), I(static_cast<i64>(helper_stopped)));
        return op3(MIR_EQ, R(res), I(static_cast<i64>(helper_exit_after)));
    }

    // X:FFFFC5: the status bits written clear; 1 into X:FFFFC4, the frame yield, waits for the
    // next frame.
    MIR_reg_t write_peripheral(u32 address, MIR_reg_t value) {
        const MIR_reg_t res = t();
        if (address == 0xffffc5) {
            retire_dma_at(now(), false);
            const MIR_reg_t cleared = op3(MIR_AND, R(value), I(0xffffff));
            e3(MIR_XOR, R(cleared), R(cleared), I(-1));
            const MIR_reg_t status = op3(MIR_AND, R(mov(M32(o_status))), R(cleared));
            e2(MIR_MOV, M32(o_status), R(status));
            e3(MIR_NE, R(res), R(mov(M8(o_frame_wait))), I(0));
            return res;
        }
        MIR_label_t done{};
        if (address == 0xffffc4) {
            done = label();
            const MIR_label_t other = label();
            br(MIR_BNE, other, R(op3(MIR_AND, R(value), I(0xffffff))), I(1));
            e2(MIR_MOV, M8(o_frame_wait), I(1));
            retire_dma_at(now(), true);
            e2(MIR_MOV, R(res), I(static_cast<i64>(helper_exit_after)));
            jmp(done);
            place(other);
        }
        const MIR_reg_t n = now();
        ap(MIR_new_call_insn(ctx, 8, MIR_new_ref_op(ctx, proto_write), MIR_new_ref_op(ctx, imp_write), R(res),
                             R(p_dsp), I(address), R(value), R(n), I(current_word())));
        br(MIR_BEQ, stop_exit(), R(res), I(static_cast<i64>(helper_stopped)));
        if (done) place(done);
        return res;
    }

    // SSH: the read pulling the stack.
    MIR_reg_t register_value(u32 code) {
        MIR_reg_t v;
        if (code != r_ssh && read_register(code, v)) return v;
        return control_read(code);
    }

    void register_write(u32 code, MIR_reg_t v) {
        if (writable(code)) write_register(code, v);
        else control_write(code, v);
    }

    MIR_reg_t read_operand(const operand &o, u32 space, bool before = false) {
        if (o.mode == operand::immediate) return mov(I(o.value & 0xffffff));
        if (o.mode == operand::reg) return register_value(o.value);
        address_t a;
        if (!address_of(o, a)) return mov(I(0));
        const MIR_reg_t v = space == 2 ? program_read(a) : load_data(space == 1, a, before);
        apply(a);
        return v;
    }

    void write_operand(const operand &o, u32 space, MIR_reg_t v) {
        if (o.mode == operand::reg) {
            register_write(o.value, v);
            return;
        }
        address_t a;
        if (!address_of(o, a)) return;
        if (space == 2) mark_leave(program_write(a, v));
        else store_data(space == 1, a, v);
        apply(a);
    }

    MIR_reg_t leave_after{};
    void mark_leave(MIR_reg_t res) {
        if (!leave_after) leave_after = mov(I(0));
        e3(MIR_OR, R(leave_after), R(leave_after), R(res));
    }

    // |v|: the most negative value stays itself.
    MIR_reg_t magnitude(MIR_reg_t v) {
        const MIR_reg_t m = mov(R(v));
        const MIR_label_t done = label();
        br(MIR_BGE, done, R(v), I(0));
        e2(MIR_NEG, R(m), R(v));
        e3(MIR_LSH, R(m), R(m), I(64 - W()));
        e3(MIR_RSH, R(m), R(m), I(64 - W()));
        place(done);
        return m;
    }

    void alu(const alu_operation &a) {
        const u32 d = a.d;
        if (a.kind == alu_operation::form::multiply) {
            const auto &p = qqqq_pairs[a.source & 7];
            // Double Precision Multiply mode (SR.DM; not in SA mode) turns four operations into the
            // DSP56000 algorithm's steps: MPY Y0,X0 multiplies unsigned, MAC X1,Y0 is DMACsu, MAC
            // X0,Y1 is MACsu Y1,X0, and MAC Y1,X1 is DMACss.
            if (dm() && !sixteen() && !(a.flags & 5)) {
                const u32 q = a.source & 7;
                const bool accumulate = a.flags & 2;
                if (q == 5 && !accumulate) {
                    multiply(d, product(p[0], p[1], true, true), a.flags, false);
                    return;
                }
                if (q == 6 && accumulate) {
                    multiply(d, product(p[0], p[1], false, true), a.flags, false, 24);
                    return;
                }
                if (q == 4 && accumulate) {
                    multiply(d, product(p[1], p[0], false, true), a.flags, false);
                    return;
                }
                if (q == 7 && accumulate) {
                    multiply(d, product(p[0], p[1], false, false), a.flags, true, 24);
                    return;
                }
            }
            multiply(d, product(p[0], p[1], false, false), a.flags, true);
            return;
        }
        switch (a.op) {
            case alu_op::add: case alu_op::adc: case alu_op::sub: case alu_op::sbc: case alu_op::cmp: {
                const bool with_carry = a.op == alu_op::adc || a.op == alu_op::sbc;
                const MIR_reg_t s = jjj_source(a.source, d);
                const MIR_op_t cin = with_carry ? R(F(flag_c)) : I(0);
                const sum res = (a.op == alu_op::add || a.op == alu_op::adc) ? addw(R(acc(d)), R(s), cin, with_carry) : subw(R(acc(d)), R(s), cin, with_carry);
                finish(d, res.value, R(res.overflow), true, R(res.carry), a.op != alu_op::cmp, true, false);
                return;
            }
            case alu_op::tfr:
                // The other accumulator moves as it is.
                if (a.source < 2) {
                    const MIR_reg_t s = A(d ^ 1);
                    e2(MIR_MOV, R(Aw(d)), R(s));
                } else set_acc(d, jjj_source(a.source, d));
                return;
            case alu_op::cmpm: {
                const MIR_reg_t s = jjj_source(a.source, d);
                const MIR_reg_t ma = magnitude(acc(d)), ms = magnitude(s);
                const sum res = subw(R(ma), R(ms), I(0), false);
                finish(d, res.value, R(res.overflow), true, R(res.carry), false, true, false);
                return;
            }
            case alu_op::neg: {
                const auto [v, o] = addw_value(I(0), R(acc(d)), true);
                finish(d, v, R(o), false, I(0), true, true, false);
                return;
            }
            case alu_op::abs: {
                const MIR_reg_t v = acc(d), value = mov(R(v)), overflow = mov(I(0));
                const MIR_label_t done = label();
                br(MIR_BGE, done, R(v), I(0));
                const auto [nv, no] = addw_value(I(0), R(v), true);
                e2(MIR_MOV, R(value), R(nv));
                e2(MIR_MOV, R(overflow), R(no));
                place(done);
                finish(d, value, R(overflow), false, I(0), true, true, false);
                return;
            }
            case alu_op::clr: e2(MIR_MOV, R(Aw(d)), I(0)); standard_flags(mov(I(0)), I(0), false, I(0)); return;
            case alu_op::tst: standard_flags(acc(d), I(0), false, I(0)); return;
            case alu_op::rnd: {
                const auto [x, o] = round_value(acc(d));
                finish(d, x, R(o), false, I(0), true, true, true);
                return;
            }
            case alu_op::addr: case alu_op::subr: {
                const MIR_reg_t half = op3(MIR_RSH, R(acc(d)), I(1));
                const MIR_reg_t other = acc(d ^ 1);
                const sum res = a.op == alu_op::addr ? addw(R(half), R(other), I(0), false) : subw(R(half), R(other), I(0), false);
                finish(d, res.value, R(res.overflow), true, R(res.carry), true, true, false);
                return;
            }
            case alu_op::addl: case alu_op::subl: {
                // 2D +- S: V also when the shift changes the MSB.
                const MIR_reg_t v = acc(d), other = acc(d ^ 1);
                const MIR_reg_t twice = op3(MIR_LSH, R(v), I(1));
                e3(MIR_LSH, R(twice), R(twice), I(64 - W()));
                e3(MIR_RSH, R(twice), R(twice), I(64 - W()));
                const MIR_reg_t top = op3(MIR_RSH, R(v), I(W() - 1)), below = op3(MIR_RSH, R(v), I(W() - 2));
                e3(MIR_XOR, R(top), R(top), R(below));
                e3(MIR_AND, R(top), R(top), I(1));
                const sum res = a.op == alu_op::addl ? addw(R(twice), R(other), I(0), false) : subw(R(twice), R(other), I(0), false);
                e3(MIR_OR, R(res.overflow), R(res.overflow), R(top));
                finish(d, res.value, R(res.overflow), true, R(res.carry), true, true, false);
                return;
            }
            case alu_op::asl: shift_left(d, acc(d), 1); return;
            case alu_op::asr: shift_right(d, acc(d), 1); return;
            case alu_op::lsl: logical_shift(d, true, 1); return;
            case alu_op::lsr: logical_shift(d, false, 1); return;
            case alu_op::rol: case alu_op::ror: {
                const MIR_reg_t v = msp(d), cin = F(flag_c);
                const bool left_ = a.op == alu_op::rol;
                const MIR_reg_t carry = left_ ? op3(MIR_URSH, R(v), I(P() - 1)) : op3(MIR_AND, R(v), I(1));
                if (left_) e3(MIR_AND, R(carry), R(carry), I(1));
                MIR_reg_t result;
                if (left_) {
                    result = op3(MIR_LSH, R(v), I(1));
                    e3(MIR_OR, R(result), R(result), R(cin));
                    e3(MIR_AND, R(result), R(result), I(part_mask()));
                } else {
                    result = op3(MIR_URSH, R(v), I(1));
                    const MIR_reg_t c = op3(MIR_LSH, R(cin), I(P() - 1));
                    e3(MIR_OR, R(result), R(result), R(c));
                }
                set_msp(d, result);
                logic_flags(result);
                e2(MIR_MOV, R(Fw(flag_c)), R(carry));
                return;
            }
            case alu_op::and_: case alu_op::or_: case alu_op::eor: {
                // A register's word (its datum in SA mode) with the MSP.
                const MIR_reg_t r = D(jj_index[a.source & 3]), s = sixteen() ? datum(r) : r, v = msp(d);
                const MIR_reg_t result = op3(a.op == alu_op::and_ ? MIR_AND : a.op == alu_op::or_ ? MIR_OR : MIR_XOR, R(v), R(s));
                e3(MIR_AND, R(result), R(result), I(part_mask()));
                set_msp(d, result);
                logic_flags(result);
                return;
            }
            case alu_op::not_: {
                const MIR_reg_t v = msp(d);
                const MIR_reg_t result = op3(MIR_XOR, R(v), I(part_mask()));
                set_msp(d, result);
                logic_flags(result);
                return;
            }
            case alu_op::max: case alu_op::maxm: {
                // B := A when B - A (|B| - |A|) is negative or zero; C when it is not.
                MIR_reg_t x = acc(0), y = acc(1);
                if (a.op == alu_op::maxm) {
                    x = magnitude(x);
                    y = magnitude(y);
                }
                const sum res = subw(R(y), R(x), I(0), false);
                const MIR_reg_t transfer = op3(MIR_LE, R(res.value), I(0));
                const MIR_reg_t a0 = A(0), b = Aw(1);
                const MIR_label_t skip = label();
                bf(skip, R(transfer));
                e2(MIR_MOV, R(b), R(a0));
                place(skip);
                e3(MIR_XOR, R(Fw(flag_c)), R(transfer), I(1));
                return;
            }
        }
    }

    // ASL/ASR by a constant (the bit-field unit, no saturation): V when bit W-1 changes during the
    // shift, C the last bit out (none for a zero count).
    void shift_left(u32 d, MIR_reg_t source, u32 count, bool c_affected = true) {
        const u32 w = W();
        if (!count) {
            const MIR_reg_t v = mov(R(source));
            set_acc(d, v);
            standard_flags(v, I(0), c_affected, I(0));
            return;
        }
        MIR_reg_t result, carry, overflow;
        if (count < w) {
            result = op3(MIR_LSH, R(source), I(count));
            e3(MIR_LSH, R(result), R(result), I(64 - w));
            e3(MIR_RSH, R(result), R(result), I(64 - w));
            carry = op3(MIR_URSH, R(source), I(w - count));
            e3(MIR_AND, R(carry), R(carry), I(1));
            const MIR_reg_t top = op3(MIR_RSH, R(source), I(w - 1 - count));
            e3(MIR_ADD, R(top), R(top), I(1));
            overflow = op3(MIR_UGT, R(top), I(1));
        } else {
            result = mov(I(0));
            carry = count == w ? op3(MIR_AND, R(source), I(1)) : mov(I(0));
            const MIR_reg_t s = op3(MIR_ADD, R(source), I(1));
            overflow = op3(MIR_UGT, R(s), I(1));
        }
        set_acc(d, result);
        standard_flags(result, R(overflow), c_affected, R(carry));
    }

    void shift_right(u32 d, MIR_reg_t source, u32 count, bool c_affected = true) {
        const MIR_reg_t result = op3(MIR_RSH, R(source), I(std::min(count, 63u)));
        MIR_reg_t carry;
        if (!count) carry = mov(I(0));
        else if (count <= W()) {
            carry = op3(MIR_URSH, R(source), I(count - 1));
            e3(MIR_AND, R(carry), R(carry), I(1));
        } else carry = op3(MIR_URSH, R(source), I(63));
        set_acc(d, result);
        standard_flags(result, I(0), c_affected, R(carry));
    }

    // LSL/LSR on the MSP (a part's bits): zeros enter, C the last bit out.
    void logical_shift(u32 d, bool left_, u32 count) {
        const u32 p = P();
        const MIR_reg_t v = msp(d);
        const MIR_reg_t carry = mov(I(0));
        if (count && count <= p) {
            e3(MIR_URSH, R(carry), R(v), I(left_ ? p - count : count - 1));
            e3(MIR_AND, R(carry), R(carry), I(1));
        }
        MIR_reg_t result;
        if (count < p) {
            if (left_) {
                result = op3(MIR_LSH, R(v), I(count));
                e3(MIR_AND, R(result), R(result), I(part_mask()));
            } else result = op3(MIR_URSH, R(v), I(count));
        } else result = mov(I(0));
        set_msp(d, result);
        logic_flags(result);
        e2(MIR_MOV, R(Fw(flag_c)), R(carry));
    }

    // ASL: V when the bits shifted through bit W-1 are not all the sign, C the last bit out (none
    // for a zero count).
    void shift_left_by(u32 d, MIR_reg_t source, MIR_reg_t count, bool c_affected) {
        const u32 w = W();
        const MIR_reg_t moved = op3(MIR_LSH, R(source), R(count));
        const MIR_reg_t result = op3(MIR_LSH, R(moved), I(64 - w));
        e3(MIR_RSH, R(result), R(result), I(64 - w));
        // Bits W-1 down to W-1-count must all be the sign (every bit, past W-1).
        const MIR_reg_t amount = mov(I(w - 1));
        e3(MIR_SUB, R(amount), R(amount), R(count));
        const MIR_reg_t below = op3(MIR_RSH, R(amount), I(63));
        e3(MIR_XOR, R(below), R(below), I(-1));
        e3(MIR_AND, R(amount), R(amount), R(below));
        const MIR_reg_t top = op3(MIR_RSH, R(source), R(amount));
        e3(MIR_ADD, R(top), R(top), I(1));
        const MIR_reg_t overflow = op3(MIR_UGT, R(top), I(1));
        const MIR_reg_t carry = op3(MIR_URSH, R(moved), I(w));
        e3(MIR_AND, R(carry), R(carry), I(1));
        const MIR_reg_t moved_any = op3(MIR_NE, R(count), I(0));
        e3(MIR_AND, R(carry), R(carry), R(moved_any));
        set_acc(d, result);
        standard_flags(result, R(overflow), c_affected, R(carry));
    }

    // ASR: C the last bit out (the sign past bit W-1, none for a zero count); never V.
    void shift_right_by(u32 d, MIR_reg_t source, MIR_reg_t count, bool c_affected) {
        const MIR_reg_t result = op3(MIR_RSH, R(source), R(count));
        const MIR_reg_t carry = op3(MIR_LSH, R(source), I(1));
        e3(MIR_RSH, R(carry), R(carry), R(count));
        e3(MIR_AND, R(carry), R(carry), I(1));
        set_acc(d, result);
        standard_flags(result, I(0), c_affected, R(carry));
    }

    // LSL/LSR on the MSP: zeros enter, C the last bit out (none for a zero count or past the part).
    void logical_shift_by(u32 d, bool left_, MIR_reg_t count) {
        const MIR_reg_t v = msp(d);
        MIR_reg_t result, carry;
        if (left_) {
            const MIR_reg_t moved = op3(MIR_LSH, R(v), R(count));
            result = op3(MIR_AND, R(moved), I(part_mask()));
            carry = op3(MIR_URSH, R(moved), I(P()));
            e3(MIR_AND, R(carry), R(carry), I(1));
        } else {
            const MIR_reg_t moved = op3(MIR_LSH, R(v), I(1));
            e3(MIR_URSH, R(moved), R(moved), R(count));
            carry = op3(MIR_AND, R(moved), I(1));
            result = op3(MIR_URSH, R(moved), I(1));
        }
        set_msp(d, result);
        logic_flags(result);
        e2(MIR_MOV, R(Fw(flag_c)), R(carry));
    }

    // The three-bit register selectors of the shift and bit-field instructions: SSS/sss A1, B1, X0,
    // Y0, X1, Y1 (2-7); qqq has A0 and B0 in place of A1 and B1. The registers' 24 bits as they are.
    MIR_reg_t sss_register(u32 sss) {
        switch (sss) {
            case 2: case 3: { const MIR_reg_t v = op3(MIR_URSH, R(A(sss & 1)), I(24)); e3(MIR_AND, R(v), R(v), I(0xffffff)); return v; }
            case 4: return D(0);
            case 5: return D(2);
            case 6: return D(1);
            default: return D(3);
        }
    }

    MIR_reg_t qqq_register(u32 qqq) {
        if (qqq == 2 || qqq == 3) return op3(MIR_AND, R(A(qqq & 1)), I(0xffffff));
        return sss_register(qqq);
    }

    // A six-bit count or field of a register's word, from its datum in SA mode.
    MIR_reg_t control_field(MIR_reg_t r, u32 low) {
        const MIR_reg_t v = op3(MIR_URSH, R(r), I((sixteen() ? 8 : 0) + low));
        e3(MIR_AND, R(v), R(v), I(63));
        return v;
    }

    // NORM Rn,D: one normalization step from the current E, U and Z: ASL and Rn-1 when the extension
    // is not in use, the value unnormalized and not zero; ASR and Rn+1 when the extension is in use;
    // otherwise nothing. C is unaffected.
    void emit_norm(const instruction &ins) {
        const u32 rn = ins.a & 7, d = ins.b & 1;
        const MIR_reg_t e = flag_E(F(flag_e)), u = flag_U(F(flag_e)), z = mov(R(F(flag_z)));
        const MIR_reg_t r = Rn(rn), source = acc(d);
        const MIR_label_t right = label(), done = label();
        br(MIR_BNE, right, R(e), I(0));
        br(MIR_BEQ, done, R(u), I(0));
        br(MIR_BNE, done, R(z), I(0));
        if (!agu(rn)) fault(core::fault::mode);
        else {
            const MIR_reg_t v = modify(rn, r, 0, -1);
            shift_left(d, source, 1, false);
            e2(MIR_MOV, R(Rw(rn)), R(v));
        }
        jmp(done);
        place(right);
        if (!agu(rn)) fault(core::fault::mode);
        else {
            const MIR_reg_t v = modify(rn, r, 0, 1);
            shift_right(d, source, 1, false);
            e2(MIR_MOV, R(Rw(rn)), R(v));
        }
        place(done);
    }

    // NORMF S,D: right by the signed count in S (its datum in SA mode), left when it is negative (C
    // unaffected).
    void emit_normf(const instruction &ins) {
        const u32 d = ins.b & 1;
        const MIR_reg_t raw = sss_register(ins.a);
        MIR_reg_t count;
        if (sixteen()) {
            count = op3(MIR_LSH, R(raw), I(40));
            e3(MIR_RSH, R(count), R(count), I(48));
        } else count = sext(R(raw), 24);
        const MIR_reg_t source = acc(d);
        const MIR_label_t left_ = label(), done = label();
        br(MIR_BLT, left_, R(count), I(0));
        {
            const MIR_reg_t n = mov(R(count));
            const MIR_label_t fits = label();
            br(MIR_BLE, fits, R(n), I(63));
            e2(MIR_MOV, R(n), I(63));
            place(fits);
            shift_right_by(d, source, n, false);
        }
        jmp(done);
        place(left_);
        {
            const MIR_reg_t n = t();
            e2(MIR_NEG, R(n), R(count));
            const MIR_label_t fits = label();
            br(MIR_BLE, fits, R(n), I(63));
            e2(MIR_MOV, R(n), I(63));
            place(fits);
            shift_left_by(d, source, n, false);
        }
        place(done);
    }

    MIR_reg_t leading_zeros(MIR_reg_t v) {
        const MIR_reg_t x = mov(R(v)), n = mov(I(0));
        for (u32 s : {32u, 16u, 8u, 4u, 2u, 1u}) {
            const MIR_reg_t top = op3(MIR_URSH, R(x), I(64 - s));
            const MIR_reg_t step = op3(MIR_EQ, R(top), I(0));
            e3(MIR_MUL, R(step), R(step), I(s));
            e3(MIR_ADD, R(n), R(n), R(step));
            e3(MIR_LSH, R(x), R(x), R(step));
        }
        const MIR_reg_t zero = op3(MIR_EQ, R(x), I(0));
        e3(MIR_ADD, R(n), R(n), R(zero));
        return n;
    }

    // CLB S,D: nine minus the run of leading bits equal to the MSB, as an integer in D's MSP (the
    // extension sign-extended, the LSP cleared); zero for a zero source. N and Z from the part, V
    // cleared.
    void emit_clb(const instruction &ins) {
        const MIR_reg_t sv = acc(ins.a & 1);
        const MIR_reg_t x = op3(MIR_RSH, R(sv), I(63));
        e3(MIR_XOR, R(x), R(x), R(sv));
        const MIR_reg_t result = mov(I(73 - static_cast<i64>(W())));
        e3(MIR_SUB, R(result), R(result), R(leading_zeros(x)));
        {
            const MIR_label_t nonzero = label();
            br(MIR_BNE, nonzero, R(sv), I(0));
            e2(MIR_MOV, R(result), I(0));
            place(nonzero);
        }
        set_acc(ins.b & 1, op3(MIR_LSH, R(result), I(P())));
        const MIR_reg_t word = op3(MIR_AND, R(result), I(part_mask()));
        logic_flags(word);
    }

    // MERGE S,D: {S[11:0], D[35:24]} into D's MSP ({S[15:8], D[39:32]} in SA mode); N and Z from it,
    // V cleared.
    void emit_merge(const instruction &ins) {
        const u32 d = ins.b & 1, half = P() / 2;
        const MIR_reg_t raw = sss_register(ins.a);
        const MIR_reg_t s = sixteen() ? op3(MIR_URSH, R(raw), I(8)) : mov(R(raw));
        e3(MIR_AND, R(s), R(s), I((static_cast<i64>(1) << half) - 1));
        e3(MIR_LSH, R(s), R(s), I(half));
        const MIR_reg_t v = msp(d);
        e3(MIR_AND, R(v), R(v), I((static_cast<i64>(1) << half) - 1));
        e3(MIR_OR, R(s), R(s), R(v));
        set_msp(d, s);
        logic_flags(s);
    }
    // EXTRACT(U)/INSERT: the control word (#CO, or a register) holds the field width in bits 17-12
    // and its offset in bits 5-0 (21-16 and 13-8 in SA mode). A zero width is an empty field.
    struct bit_field { MIR_reg_t width, offset, mask; };
    bit_field field_control(const instruction &ins) {
        const MIR_reg_t control = (ins.flags & 2) ? mov(I(ins.imm & 0xffffff)) : sss_register(ins.a);
        bit_field f;
        f.width = control_field(control, 12);
        f.offset = control_field(control, 0);
        f.mask = mov(I(1));
        e3(MIR_LSH, R(f.mask), R(f.mask), R(f.width));
        e3(MIR_SUB, R(f.mask), R(f.mask), I(1));
        return f;
    }

    // EXTRACT(U) S2 field into D, right-aligned, sign- or zero-extended. C and V cleared.
    void emit_extract(const instruction &ins) {
        const bit_field f = field_control(ins);
        const MIR_reg_t field = op3(MIR_AND, R(acc(ins.c & 1)), I(width_mask()));
        e3(MIR_URSH, R(field), R(field), R(f.offset));
        e3(MIR_AND, R(field), R(field), R(f.mask));
        if (!(ins.flags & 1)) {
            // Signed: the field's top bit extends it (an empty field stays zero).
            const MIR_reg_t up = mov(I(64));
            e3(MIR_SUB, R(up), R(up), R(f.width));
            e3(MIR_LSH, R(field), R(field), R(up));
            e3(MIR_RSH, R(field), R(field), R(up));
        }
        const MIR_reg_t result = sext(R(field), W());
        set_acc(ins.b & 1, result);
        standard_flags(result, I(0), true, I(0));
    }

    // INSERT: S1's low bits placed at the offset in D, D's other bits kept. C and V cleared. In SA
    // mode the word is the datum and the offset carries a bias of 16 (a negative place shifts right).
    void emit_insert(const instruction &ins) {
        const bit_field f = field_control(ins);
        const MIR_reg_t raw = qqq_register(ins.c);
        const MIR_reg_t placed = op3(MIR_AND, R(sixteen() ? datum(raw) : raw), R(f.mask));
        const MIR_reg_t place_mask = mov(R(f.mask));
        if (sixteen()) {
            const MIR_reg_t place = op3(MIR_SUB, R(f.offset), I(16));
            const MIR_reg_t negative = op3(MIR_LT, R(place), I(0)), all = t();
            e2(MIR_NEG, R(all), R(negative));
            const MIR_reg_t right = t();
            e2(MIR_NEG, R(right), R(place));
            e3(MIR_AND, R(right), R(right), R(all));
            const MIR_reg_t left_ = op3(MIR_XOR, R(all), I(-1));
            e3(MIR_AND, R(left_), R(left_), R(place));
            for (const MIR_reg_t v : {placed, place_mask}) {
                e3(MIR_LSH, R(v), R(v), R(left_));
                e3(MIR_URSH, R(v), R(v), R(right));
            }
        } else {
            e3(MIR_LSH, R(placed), R(placed), R(f.offset));
            e3(MIR_LSH, R(place_mask), R(place_mask), R(f.offset));
        }
        e3(MIR_AND, R(place_mask), R(place_mask), I(width_mask()));
        const MIR_reg_t kept = op3(MIR_XOR, R(place_mask), I(-1));
        e3(MIR_AND, R(kept), R(kept), R(acc(ins.b & 1)));
        e3(MIR_AND, R(kept), R(kept), I(width_mask()));
        e3(MIR_AND, R(placed), R(placed), R(place_mask));
        e3(MIR_OR, R(kept), R(kept), R(placed));
        const MIR_reg_t result = sext(R(kept), W());
        set_acc(ins.b & 1, result);
        standard_flags(result, I(0), true, I(0));
    }

    // MPY/MAC/MPYR/MACR: C is unaffected. DMAC shifts the accumulator right by a part first.
    void multiply(u32 d, MIR_reg_t product, u32 flags, bool saturable, u32 accumulate_shift = 0) {
        MIR_reg_t prod = product;
        if (flags & 4) {
            prod = t();
            e2(MIR_NEG, R(prod), R(product));
        }
        MIR_reg_t value = prod;
        const MIR_reg_t overflow = mov(I(0));
        if (flags & 2) {
            MIR_reg_t a = acc(d);
            if (accumulate_shift) a = op3(MIR_RSH, R(a), I(accumulate_shift));
            const auto [v, o] = addw_value(R(a), R(prod));
            value = v;
            e2(MIR_MOV, R(overflow), R(o));
        }
        if (flags & 1) {
            const auto [x, o] = round_value(value);
            value = x;
            e3(MIR_OR, R(overflow), R(overflow), R(o));
        }
        finish(d, value, R(overflow), false, I(0), true, saturable, flags & 1);
    }

    // A multiplier input from X0, X1, Y0, Y1: its datum in SA mode.
    MIR_reg_t multiplicand(u32 i, bool is_unsigned) {
        if (sixteen()) return is_unsigned ? datum(D(i)) : sext(R(datum(D(i))), 16);
        return is_unsigned ? mov(R(D(i))) : sext(R(D(i)), 24);
    }

    // The fractional product of two of them: the integer product shifted left once.
    MIR_reg_t product(u32 i, u32 j, bool i_unsigned, bool j_unsigned) {
        const MIR_reg_t p = op3(MIR_MUL, R(multiplicand(i, i_unsigned)), R(multiplicand(j, j_unsigned)));
        e3(MIR_LSH, R(p), R(p), I(1));
        return p;
    }

    // MPY/MAC (+-)S,#n,D: S times 2^-n.
    void emit_multiply_n(const instruction &ins) {
        const MIR_reg_t s = multiplicand(qq_n_index[ins.a & 3], false);
        const u32 n = ins.imm & 31, p = P();
        const MIR_reg_t prod = n <= p ? op3(MIR_LSH, R(s), I(p - n)) : op3(MIR_RSH, R(s), I(n - p));
        multiply(ins.b & 1, prod, ins.flags, true);
    }

    // MPYI/MACI/MPYRI/MACRI #xxxx,S,D (a 16-bit immediate in SA mode).
    void emit_multiply_imm(const instruction &ins) {
        const i64 imm = sixteen() ? static_cast<i64>(static_cast<i16>(ins.imm & 0xffff)) : static_cast<i64>(static_cast<i32>((ins.imm & 0xffffff) << 8)) >> 8;
        const MIR_reg_t prod = op3(MIR_MUL, R(multiplicand(jj_index[ins.a & 3], false)), I(imm * 2));
        multiply(ins.b & 1, prod, ins.flags, true);
    }

    // MPY/MAC su, uu: signed (uu: unsigned) times unsigned, never saturated.
    void emit_multiply_su(const instruction &ins) {
        const auto &p = qqqq_pairs[ins.a & 15];
        multiply(ins.b & 1, product(p[0], p[1], ins.flags & 4, true), ((ins.flags & 1) ? 4u : 0u) | ((ins.flags & 2) ? 2u : 0u), false);
    }

    // DMACss/su/uu: the accumulator, a part down, plus the product; only ss saturates.
    void emit_dmac(const instruction &ins) {
        const auto &p = qqqq_pairs[ins.a & 15];
        const u32 mode = (ins.flags >> 1) & 3; // 0 ss, 2 su, 3 uu
        multiply(ins.b & 1, product(p[0], p[1], mode == 3, mode >= 2), ((ins.flags & 1) ? 4u : 0u) | 2u, mode == 0, P());
    }

    // LRA: PC plus a displacement or Rn, into a register.
    void emit_lra(const instruction &ins, u32 pc) {
        MIR_reg_t v;
        if (ins.a) {
            v = op3(MIR_ADD, R(Rn(ins.b & 7)), I(pc));
            e3(MIR_AND, R(v), R(v), I(0xffffff));
        } else v = mov(I((pc + ins.target) & 0xffffff));
        write_register(ins.c, v);
    }

    // VSL S,i,L:ea: X:ea = S1, Y:ea = S0 shifted left with i entering the LSB (the accumulator's
    // bits as they are, not through the bus): X written first, then Y, then the update.
    void emit_vsl(const instruction &ins) {
        address_t address;
        if (!address_of(ins.at, address)) return;
        const MIR_reg_t a = A(ins.a & 1);
        const MIR_reg_t high = op3(MIR_RSH, R(a), I(24));
        e3(MIR_AND, R(high), R(high), I(0xffffff));
        const MIR_reg_t low = op3(MIR_AND, R(a), I(0x7fffff));
        e3(MIR_LSH, R(low), R(low), I(1));
        e3(MIR_OR, R(low), R(low), I(ins.b & 1));
        store_data(false, address, high);
        store_data(true, address, low);
        apply(address);
    }

    // A full accumulator onto both buses (48 bits, 32 in SA mode): S latched as for one word, the
    // value limited (L set) when its integer portion is in use, shifted by the scaling mode.
    void read_accumulator_long(u32 d, MIR_reg_t &high, MIR_reg_t &low) {
        const MIR_reg_t v = acc(d);
        latch_scaling(v);
        const MIR_reg_t lim = Fw(flag_l);
        const MIR_reg_t scaled = scaling() == 1 ? op3(MIR_RSH, R(v), I(1)) : scaling() == 2 ? op3(MIR_LSH, R(v), I(1)) : mov(R(v));
        if (sixteen()) {
            // Bits 31-16 sign-extended to 24 bits, and bits 15-0.
            high = op3(MIR_LSH, R(scaled), I(32));
            e3(MIR_RSH, R(high), R(high), I(48));
            e3(MIR_AND, R(high), R(high), I(0xffffff));
            low = op3(MIR_AND, R(scaled), I(0xffff));
        } else {
            high = op3(MIR_URSH, R(scaled), I(24));
            e3(MIR_AND, R(high), R(high), I(0xffffff));
            low = op3(MIR_AND, R(scaled), I(0xffffff));
        }
        const MIR_reg_t e = op3(MIR_RSH, R(v), I(integer_low()));
        e3(MIR_ADD, R(e), R(e), I(1));
        const MIR_label_t done = label();
        br(MIR_UBLE, done, R(e), I(1));
        const MIR_reg_t neg = op3(MIR_URSH, R(v), I(63));
        // $7FFFFF:$FFFFFF or $800000:$000000 ($007FFF:$FFFF or $FF8000:$0000 in SA mode).
        if (sixteen()) {
            e3(MIR_MUL, R(high), R(neg), I(0xff0001));
            e3(MIR_ADD, R(high), R(high), I(0x7fff));
        } else e3(MIR_ADD, R(high), R(neg), I(0x7fffff));
        e3(MIR_SUB, R(low), R(neg), I(1));
        e3(MIR_AND, R(low), R(low), I(sixteen() ? 0xffff : 0xffffff));
        e2(MIR_MOV, R(lim), I(1));
        place(done);
    }

    // The L: pairs (table 12-15): A10, B10, X, Y, A, B, AB, BA; high is the X word, low the Y word.
    // In SA mode the registers' parts move their data.
    void read_long(u32 lll, MIR_reg_t &high, MIR_reg_t &low) {
        const auto word = [&](MIR_reg_t r) { return sixteen() ? datum(r) : mov(R(r)); };
        switch (lll & 7) {
            case 0: case 1: high = msp(lll & 1); low = sixteen() ? datum(A(lll & 1)) : op3(MIR_AND, R(A(lll & 1)), I(0xffffff)); return;
            case 2: high = word(D(1)); low = word(D(0)); return;
            case 3: high = word(D(3)); low = word(D(2)); return;
            case 4: case 5: read_accumulator_long(lll & 1, high, low); return;
            case 6: high = read_accumulator(0); low = read_accumulator(1); return;
            default: high = read_accumulator(1); low = read_accumulator(0); return;
        }
    }

    void write_long(u32 lll, MIR_reg_t high, MIR_reg_t low) {
        // A word into a register part: 24 bits, or in SA mode the datum into bits 23-8.
        const auto part = [&](MIR_reg_t v) {
            const MIR_reg_t s = op3(MIR_AND, R(v), I(sixteen() ? 0xffff : 0xffffff));
            if (sixteen()) e3(MIR_LSH, R(s), R(s), I(8));
            return s;
        };
        switch (lll & 7) {
            case 0: case 1: {
                // A1:A0 (B1:B0), the extension kept.
                const MIR_reg_t h = part(high);
                e3(MIR_LSH, R(h), R(h), I(24));
                const MIR_reg_t l = part(low);
                const MIR_reg_t a = Aw(lll & 1);
                e3(MIR_AND, R(a), R(a), I(~((static_cast<i64>(1) << 48) - 1)));
                e3(MIR_OR, R(a), R(a), R(h));
                e3(MIR_OR, R(a), R(a), R(l));
                return;
            }
            case 2: e2(MIR_MOV, R(Dw(1)), R(part(high))); e2(MIR_MOV, R(Dw(0)), R(part(low))); return;
            case 3: e2(MIR_MOV, R(Dw(3)), R(part(high))); e2(MIR_MOV, R(Dw(2)), R(part(low))); return;
            case 4: case 5: {
                // The 48-bit value (32 in SA mode), sign-extended.
                const u32 p = P();
                const MIR_reg_t v = op3(MIR_AND, R(high), I(part_mask()));
                e3(MIR_LSH, R(v), R(v), I(p));
                const MIR_reg_t l = op3(MIR_AND, R(low), I(part_mask()));
                e3(MIR_OR, R(v), R(v), R(l));
                set_acc(lll & 1, sext(R(v), 2 * p));
                return;
            }
            case 6: write_register(r_a, high); write_register(r_b, low); return;
            default: write_register(r_b, high); write_register(r_a, low); return;
        }
    }

    void emit_parallel(const instruction &ins) {
        bool peripheral_store = false;
        for (const transfer &tr : ins.moves)
            if (tr.kind == transfer::form::memory && !tr.load && tr.at.mode == operand::absolute && is_peripheral(tr.at.value & address_mask()))
                peripheral_store = true;
        struct move_plan { address_t address; MIR_reg_t value{}, value2{}; bool placed{}, early{}; place_t at, at2; } plan[2];
        for (u32 n = 0; n < 2; ++n) {
            const transfer &tr = ins.moves[n];
            auto &p = plan[n];
            switch (tr.kind) {
                case transfer::form::update:
                    if (!address_of(tr.at, p.address)) return;
                    break;
                case transfer::form::reg: p.value = mov(R(register_value(tr.source))); break;
                case transfer::form::memory:
                    if (!address_of(tr.at, p.address)) return;
                    if (tr.load) p.value = load_data(tr.y, p.address, true);
                    else {
                        p.value = mov(R(register_value(tr.reg)));
                        if (p.address.dynamic && unchecked(tr.y) && !peripheral_store) p.early = true;
                        else if (p.address.dynamic && may_interpret()) {
                            p.at = dynamic_place(tr.y, p.address.reg, interpret_exit(), false);
                            p.placed = true;
                        }
                    }
                    break;
                case transfer::form::long_memory:
                    if (!address_of(tr.at, p.address)) return;
                    if (tr.load) {
                        p.value = load_data(false, p.address, true);
                        p.value2 = load_data(true, p.address, true);
                    } else {
                        read_long(tr.reg, p.value, p.value2);
                        if (p.address.dynamic && unchecked(false) && unchecked(true) && !peripheral_store) p.early = true;
                        else if (p.address.dynamic && may_interpret()) {
                            p.at = dynamic_place(false, p.address.reg, interpret_exit(), false);
                            p.at2 = dynamic_place(true, p.address.reg, interpret_exit(), false);
                            p.placed = true;
                        }
                    }
                    break;
                default: break;
            }
        }
        for (u32 n = 0; n < 2; ++n) {
            const auto &p = plan[n];
            if (!p.early) continue;
            if (ins.moves[n].kind == transfer::form::long_memory) {
                unchecked_store(false, p.address.reg, p.value);
                unchecked_store(true, p.address.reg, p.value2);
            } else unchecked_store(ins.moves[n].y, p.address.reg, p.value);
        }
        if (ins.alu.kind != alu_operation::form::none) {
            MIR_label_t skip{};
            MIR_reg_t saved[8]{};
            if (ins.condition < 16) {
                for (u32 k = 0; k < 8; ++k) if (k != flag_u) F(k);
                if (ins.condition_keeps_ccr) for (u32 k = 0; k < 8; ++k) if (k != flag_u) saved[k] = mov(R(F(k)));
                skip = label();
                const MIR_reg_t c = condition(ins.condition);
                bf(skip, R(c));
            }
            alu(ins.alu);
            if (ins.condition < 16 && ins.condition_keeps_ccr)
                for (u32 k = 0; k < 8; ++k) if (k != flag_u) e2(MIR_MOV, R(Fw(k)), R(saved[k]));
            if (skip) place(skip);
        }
        for (u32 n = 0; n < 2; ++n) {
            const transfer &tr = ins.moves[n];
            auto &p = plan[n];
            switch (tr.kind) {
                case transfer::form::reg: write_register(tr.reg, p.value); break;
                case transfer::form::immediate: write_register(tr.reg, mov(I(tr.at.value & 0xffffff))); break;
                case transfer::form::short_immediate: write_short_immediate(tr.reg, tr.at.value); break;
                case transfer::form::memory:
                    if (tr.load) write_register(tr.reg, p.value);
                    else if (p.early) break;
                    else if (p.placed) e2(MIR_MOV, ram(p.at), R(p.value));
                    else store_data(tr.y, p.address, p.value);
                    break;
                case transfer::form::long_memory:
                    if (tr.load) write_long(tr.reg, p.value, p.value2);
                    else if (p.early) break;
                    else if (p.placed) {
                        e2(MIR_MOV, ram(p.at), R(p.value));
                        e2(MIR_MOV, ram(p.at2), R(p.value2));
                    } else {
                        store_data(false, p.address, p.value);
                        store_data(true, p.address, p.value2);
                    }
                    break;
                default: break;
            }
        }
        // Address registers last; a move into the same register takes precedence.
        for (u32 n = 0; n < 2; ++n) {
            const auto &u = plan[n].address;
            if (!u.update) continue;
            bool moved = false;
            for (const transfer &tr : ins.moves) {
                const bool writes = tr.kind == transfer::form::reg || tr.kind == transfer::form::immediate ||
                                  tr.kind == transfer::form::short_immediate || (tr.kind == transfer::form::memory && tr.load);
                moved = moved || (writes && tr.reg == r_r0 + u.rn);
            }
            if (!moved) e2(MIR_MOV, R(Rw(u.rn)), R(u.updated));
        }
    }

    void apply(const address_t &a) { if (a.update) e2(MIR_MOV, R(Rw(a.rn)), R(a.updated)); }

    MIR_reg_t cond_reg{};
    void emit_bit_branch(const instruction &ins) {
        const MIR_reg_t value = read_operand(ins.at, ins.c, true);
        const MIR_reg_t bit = op3(MIR_URSH, R(value), I(ins.b));
        e3(MIR_AND, R(bit), R(bit), I(1));
        if (!(ins.flags & 1)) e3(MIR_XOR, R(bit), R(bit), I(1));
        cond_reg = bit;
    }

    // BCLR/BSET/BCHG/BTST: the word read, the bit tested, the changed word written, then C and the
    // address update.
    void emit_bit_op(const instruction &ins) {
        const bool in_memory = ins.at.mode != operand::reg;
        MIR_reg_t value;
        address_t address;
        place_t at;
        bool placed = false, early = false;
        if (in_memory) {
            if (!address_of(ins.at, address)) return;
            if (address.dynamic && unchecked(ins.c == 1)) {
                early = true;
                value = unchecked_load(ins.c == 1, address.reg);
            } else if (address.dynamic && may_interpret()) {
                at = dynamic_place(ins.c == 1, address.reg, interpret_exit(), false);
                placed = true;
                value = mov(ram(at));
            } else value = load_data(ins.c == 1, address);
        } else value = register_value(ins.at.value);
        const u32 mask = 1u << ins.b;
        const MIR_reg_t tested = op3(MIR_URSH, R(value), I(ins.b));
        e3(MIR_AND, R(tested), R(tested), I(1));
        if (ins.a != 3) {
            const MIR_reg_t changed = ins.a == 0 ? op3(MIR_AND, R(value), I(~static_cast<i64>(mask))) : ins.a == 1 ? op3(MIR_OR, R(value), I(mask)) :
                                                                                      op3(MIR_XOR, R(value), I(mask));
            if (early) e2(MIR_MOV, ram({place_t::ram, true, true, window_offset(ins.c == 1), address.reg, 0, 4}), R(changed));
            else if (placed) e2(MIR_MOV, ram(at), R(changed));
            else if (in_memory) store_data(ins.c == 1, address, changed);
            else write_register(ins.at.value, changed);
        }
        e2(MIR_MOV, R(Fw(flag_c)), R(tested));
        apply(address);
    }

    void emit_move_disp(const instruction &ins) {
        address_t address;
        if (!address_of(ins.at, address)) return;
        if (ins.flags & 1) {
            write_register(ins.a, load_data(ins.c == 1, address, true));
            return;
        }
        const MIR_reg_t v = register_value(ins.a);
        if (address.dynamic && unchecked(ins.c == 1)) unchecked_store(ins.c == 1, address.reg, v);
        else if (address.dynamic && may_interpret()) e2(MIR_MOV, ram(dynamic_place(ins.c == 1, address.reg, interpret_exit(), false)), R(v));
        else store_data(ins.c == 1, address, v);
    }

    void emit_movep(const instruction &ins) {
        address_t peripheral;
        effective(ins.at, peripheral); // absolute
        if (ins.flags & 1) {
            const MIR_reg_t value = read_operand(ins.second, ins.b);
            store_data(ins.c == 1, peripheral, value);
        } else write_operand(ins.second, ins.b, load_data(ins.c == 1, peripheral));
    }

    void emit_movec(const instruction &ins) {
        write_operand(ins.at, ins.c, register_value(32 + ins.a));
    }

    // ADD/SUB/CMP/AND/OR/EOR #xx or #xxxx: an unsigned six-bit or a 24-bit immediate, entering the
    // data ALU as a bus word (16 bits in SA mode).
    void emit_alu_imm(const instruction &ins) {
        const u32 d = ins.b, imm = (ins.flags & 1) ? ins.imm & 0xffffff : ins.imm & 63;
        if (ins.a == 0 || ins.a == 4 || ins.a == 5) {
            const i64 s = bus_constant(imm);
            const sum res = ins.a == 0 ? addw(R(acc(d)), I(s), I(0), false) : subw(R(acc(d)), I(s), I(0), false);
            finish(d, res.value, R(res.overflow), true, R(res.carry), ins.a != 5, true, false);
            return;
        }
        // AND (6), OR (2), EOR (3) on the MSP.
        const MIR_reg_t v = msp(d);
        const MIR_reg_t result = op3(ins.a == 6 ? MIR_AND : ins.a == 2 ? MIR_OR : MIR_XOR, R(v), I(sixteen() ? imm & 0xffff : imm));
        set_msp(d, result);
        logic_flags(result);
    }

    void emit_tcc(const instruction &ins) {
        MIR_reg_t source{}, dest{}, rs{}, rd{};
        if (ins.flags & 1) {
            source = ins.a < 2 ? A(ins.b ^ 1) : image(jjj_source(ins.a, ins.b));
            dest = Aw(ins.b);
        }
        if (ins.flags & 2) {
            rs = Rn(ins.c & 7);
            rd = Rw(ins.imm & 7);
        }
        const MIR_label_t skip = label();
        const MIR_reg_t c = condition(ins.condition & 15);
        bf(skip, R(c));
        if (ins.flags & 1) e2(MIR_MOV, R(dest), R(source));
        if (ins.flags & 2) e2(MIR_MOV, R(rd), R(rs));
        place(skip);
    }

    // LUA: the address the mode leaves in Rn, or Rn plus a displacement; Rn itself is unchanged.
    void emit_lua(const instruction &ins) {
        address_t address;
        if (!address_of(ins.at, address)) return;
        write_register(ins.a, ins.at.mode == operand::displacement ? address.reg : address.updated);
    }

    void emit_shift(const instruction &ins) {
        if (ins.flags & 2) {
            // The count from a register's low six bits (its datum's in SA mode).
            const MIR_reg_t count = control_field(sss_register(ins.imm), 0);
            switch (ins.a) {
                case 0: shift_left_by(ins.b, acc(ins.c), count, true); return;
                case 1: shift_right_by(ins.b, acc(ins.c), count, true); return;
                default: logical_shift_by(ins.b, ins.a == 2, count); return;
            }
        }
        switch (ins.a) {
            case 0: shift_left(ins.b, acc(ins.c), ins.imm); return;
            case 1: shift_right(ins.b, acc(ins.c), ins.imm); return;
            default: logical_shift(ins.b, ins.a == 2, ins.imm); return;
        }
    }

    // DIV: one nonrestoring division step. D shifts left taking C into its LSB; the divisor (a
    // register word) is added when the signs of D and S differ and subtracted when they match.
    // C = NOT the result's sign; V (and L) when the shift changed D's sign.
    void emit_div(const instruction &ins) {
        const u32 d = ins.b & 1, w = W();
        const MIR_reg_t dv = acc(d);
        const MIR_reg_t s = register_word(R(D(jj_index[ins.a & 3])));
        const MIR_reg_t differ = op3(MIR_XOR, R(dv), R(s));
        e3(MIR_LT, R(differ), R(differ), I(0));
        const MIR_reg_t overflow = op3(MIR_URSH, R(dv), I(w - 2));
        e3(MIR_XOR, R(overflow), R(overflow), R(op3(MIR_URSH, R(dv), I(w - 1))));
        e3(MIR_AND, R(overflow), R(overflow), I(1));
        const MIR_reg_t shifted = op3(MIR_LSH, R(dv), I(1));
        e3(MIR_OR, R(shifted), R(shifted), R(F(flag_c)));
        const MIR_reg_t sh = sext(R(shifted), w);
        const MIR_reg_t value = t();
        const MIR_label_t subtract = label(), done = label();
        bf(subtract, R(differ));
        {
            const auto [v, o] = addw_value(R(sh), R(s));
            e2(MIR_MOV, R(value), R(v));
            jmp(done);
        }
        place(subtract);
        {
            const auto [v, o] = addw_value(R(sh), R(s), true);
            e2(MIR_MOV, R(value), R(v));
        }
        place(done);
        set_acc(d, value);
        const MIR_reg_t sign = op3(MIR_URSH, R(value), I(w - 1));
        e3(MIR_AND, R(sign), R(sign), I(1));
        e3(MIR_XOR, R(Fw(flag_c)), R(sign), I(1));
        e2(MIR_MOV, R(Fw(flag_v)), R(overflow));
        e3(MIR_OR, R(Fw(flag_l)), R(F(flag_l)), R(overflow));
    }

    // CMPU: S2 - S1 as unsigned W-8 bit values, the extension ignored; a word S1 left-aligned and
    // zero-filled. V cleared.
    void emit_cmpu(const instruction &ins) {
        const u32 bits = W() - 8;
        const i64 mask = (static_cast<i64>(1) << bits) - 1;
        const MIR_reg_t s2 = op3(MIR_AND, R(acc(ins.b)), I(mask));
        MIR_reg_t s1;
        if (ins.a) {
            s1 = register_word(R(D(jj_index[(ins.a - 4) & 3])));
            e3(MIR_AND, R(s1), R(s1), I(mask));
        } else s1 = op3(MIR_AND, R(acc(ins.b ^ 1)), I(mask));
        const MIR_reg_t result = op3(MIR_SUB, R(s2), R(s1));
        e3(MIR_AND, R(result), R(result), I(mask));
        e3(MIR_UGT, R(Fw(flag_c)), R(s1), R(s2));
        e2(MIR_MOV, R(Fw(flag_v)), I(0));
        e3(MIR_EQ, R(Fw(flag_z)), R(result), I(0));
        e3(MIR_URSH, R(Fw(flag_n)), R(result), I(bits - 1));
    }

    void emit_inc_dec(const instruction &ins) {
        const sum res = ins.a ? subw(R(acc(ins.b)), I(1), I(0), false) : addw(R(acc(ins.b)), I(1), I(0), false);
        finish(ins.b, res.value, R(res.overflow), true, R(res.carry), true, true, false);
    }

    void emit_logic_ccr(const instruction &ins) {
        const bool orr = ins.flags & 1;
        for (u32 k = 0; k < 8; ++k) {
            if (k == flag_u || k == flag_e) continue;
            const bool set = (ins.imm >> k) & 1;
            if (orr) { if (set) e2(MIR_MOV, R(Fw(k)), I(1)); }
            else if (!set) e2(MIR_MOV, R(Fw(k)), I(0));
        }
        const bool e_set = (ins.imm >> flag_e) & 1, u_set = (ins.imm >> flag_u) & 1;
        if (orr ? (e_set || u_set) : (!e_set || !u_set)) {
            const MIR_reg_t s = F(flag_e);
            MIR_reg_t e = flag_E(s), u = flag_U(s);
            if (orr) {
                if (e_set) e = mov(I(1));
                if (u_set) u = mov(I(1));
            } else {
                if (!e_set) e = mov(I(0));
                if (!u_set) u = mov(I(0));
            }
            set_eu(e, u);
        }
    }

    MIR_reg_t pull_return() {
        const bool sen = key().omr_bits & (1u << 20);
        const MIR_reg_t ssh = t();
        const MIR_label_t slow = label(), done = label();
        const MIR_reg_t sp = mov(M32(o_sp));
        const MIR_reg_t sc = mov(M32(o_sc));
        const MIR_reg_t next_sc = op3(MIR_SUB, R(sc), I(1));
        e3(MIR_AND, R(next_sc), R(next_sc), I(0x1f));
        MIR_reg_t slot, next_sp;
        if (!sen) {
            slot = op3(MIR_AND, R(sp), I(15));
            br(MIR_BEQ, slow, R(slot), I(0));
            const MIR_reg_t p = op3(MIR_SUB, R(slot), I(1));
            next_sp = op3(MIR_AND, R(sp), I(0x30));
            e3(MIR_OR, R(next_sp), R(next_sp), R(p));
        } else {
            br(MIR_BEQ, slow, R(sp), I(0));
            slot = op3(MIR_AND, R(sp), I(15));
            next_sp = op3(MIR_SUB, R(sp), I(1));
            e3(MIR_AND, R(next_sp), R(next_sp), I(0xffffff));
            const MIR_label_t no_fill = label();
            br(MIR_UBGE, no_fill, R(next_sc), I(2));
            br(MIR_UBGT, slow, R(next_sp), R(next_sc));
            place(no_fill);
        }
        e2(MIR_MOV, R(ssh), M32(o_stack, slot, 8));
        e2(MIR_MOV, M32(o_sp), R(next_sp));
        e2(MIR_MOV, M32(o_sc), R(next_sc));
        jmp(done);
        place(slow);
        if (may_interpret()) jmp(interpret_exit());
        else {
            const MIR_reg_t res = t();
            ap(MIR_new_call_insn(ctx, 5, MIR_new_ref_op(ctx, proto_pull), MIR_new_ref_op(ctx, imp_pull), R(res), R(p_dsp), I(current_word())));
            const MIR_reg_t status = op3(MIR_URSH, R(res), I(32));
            br(MIR_BEQ, stop_exit(), R(status), I(static_cast<i64>(helper_stopped)));
            e3(MIR_AND, R(ssh), R(res), I(0xffffff));
        }
        place(done);
        return ssh;
    }

    void leave_for(const node &n, MIR_reg_t next, bool same_mode = false) {
        flush();
        if (f.in_loop(n.ctx) || vector_words) {
            const MIR_label_t other = label();
            br(MIR_BNE, other, R(next), I((n.pc + n.ins.words) & 0xffffff));
            leave_after_instruction(n);
            place(other);
        }
        jmp(same_mode ? chain_to_reg(next, n.ctx_after) : exit_to_reg(next, after_adjust(), exit::next));
    }

    MIR_reg_t end_loop_status(bool checked = false) {
        const MIR_reg_t res = end_loop_result(checked);
        br(MIR_BEQ, stop_exit(), R(res), I(static_cast<i64>(helper_stopped)));
        return op3(MIR_EQ, R(res), I(static_cast<i64>(helper_exit_after)));
    }

    // LF and FV from the top entry's SSL, then LA and LC from the one below, SP and SC back two.
    MIR_reg_t end_loop_result(bool checked = false) {
        const MIR_reg_t res = t();
        const bool sen = key().omr_bits & (1u << 20);
        checked = checked && !sen;
        MIR_label_t slow{}, done{};
        if (!sen) {
            slow = label();
            done = label();
            const MIR_reg_t sp = mov(M32(o_sp));
            const MIR_reg_t p = op3(MIR_AND, R(sp), I(15));
            if (!checked) br(MIR_UBLT, slow, R(p), I(2));
            const MIR_reg_t top_ssl = mov(M32(o_stack + 4, p, 8));
            const MIR_reg_t below = op3(MIR_SUB, R(p), I(1));
            const MIR_reg_t la = mov(M32(o_stack, below, 8)), lc = mov(M32(o_stack + 4, below, 8));
            e2(MIR_MOV, M32(o_sp), R(op3(MIR_SUB, R(sp), I(2))));
            const MIR_reg_t sc = op3(MIR_SUB, R(mov(M32(o_sc))), I(2));
            e3(MIR_AND, R(sc), R(sc), I(0x1f));
            e2(MIR_MOV, M32(o_sc), R(sc));
            const MIR_reg_t sr = op3(MIR_AND, R(mov(M32(o_sr))), I(~static_cast<i64>(sr_lf | sr_fv)));
            e3(MIR_AND, R(top_ssl), R(top_ssl), I(sr_lf | sr_fv));
            e3(MIR_OR, R(sr), R(sr), R(top_ssl));
            e2(MIR_MOV, M32(o_sr), R(sr));
            e2(MIR_MOV, M32(o_la), R(la));
            if (resident) e2(MIR_MOV, R(put(item_lc)), R(lc));
            else e2(MIR_MOV, M32(o_lc), R(lc));
            const MIR_reg_t pending = op3(MIR_NE, R(mov(M8(o_pending))), I(0));
            e3(MIR_MUL, R(res), R(pending), I(static_cast<i64>(helper_exit_after)));
            if (checked) return res;
            jmp(done);
            place(slow);
        }
        ap(MIR_new_call_insn(ctx, 5, MIR_new_ref_op(ctx, proto_end), MIR_new_ref_op(ctx, imp_end), R(res), R(p_dsp), I(current_word())));
        if (!sen) place(done);
        return res;
    }

    // ENDDO: the code after it runs outside the loop.
    void emit_enddo(const node &n) {
        if (loop_active) loop_broken = true;
        flush();
        const MIR_reg_t raised = end_loop_status(f.top_loop(n.ctx));
        if (n.ctx_after == dynamic_context) {
            leave_after_instruction(n);
            return;
        }
        const MIR_label_t stay = label();
        bf(stay, R(raised));
        leave_after_instruction(n);
        place(stay);
        fall_through(false);
    }

    // BRKcc: when the condition holds the loop ends and the code goes on at LA + 1 (LA as it was);
    // otherwise BRK falls through.
    void emit_brk(const node &n) {
        const instruction &ins = n.ins;
        const u32 ft = (n.pc + ins.words) & 0xffffff;
        if (loop_active) loop_broken = true;
        flush();
        const MIR_label_t stay = label();
        if (ins.condition < 16) bf(stay, R(condition(ins.condition)));
        if (f.top_loop(n.ctx)) {
            const u32 next = (f.contexts[n.ctx].frames.back().last + 1) & 0xffffff;
            const MIR_reg_t raised = end_loop_status(true);
            if (next == ft) leave_after_instruction(n);
            else {
                const MIR_label_t go_on = label();
                bf(go_on, R(raised));
                jmp(exit_to(next, after_adjust(), exit::next));
                place(go_on);
                go(next, f.pop(n.ctx), false);
            }
        } else {
            const MIR_reg_t next = mov(M32(o_la));
            e3(MIR_ADD, R(next), R(next), I(1));
            e3(MIR_AND, R(next), R(next), I(0xffffff));
            end_loop_status();
            leave_for(n, next);
        }
        place(stay);
        fall_through(false);
    }

    // MOVE(M): a store reads its register before forming the address.
    void emit_movem(const instruction &ins) {
        if (ins.flags & 1) write_register(ins.a, read_operand(ins.at, 2));
        else write_operand(ins.at, 2, register_value(ins.a));
    }

    const node &N(u32 i) const { return f.nodes[i]; }
    void go(u32 pc, u32 c, bool leave) {
        pc &= 0xffffff;
        if (vector_words) {
            // A vector word's change of flow ends the fast interrupt, unless it is to the next word.
            if (pc == ((cur->pc + cur->ins.words) & 0xffffff)) vector_continue(*cur);
            else jmp(exit_to(pc, after_adjust(), exit::next));
            return;
        }
        if (!leave) {
            for (u32 k = 0; k < 2; ++k) if (trace_label[k] && pc == trace_pc[k] && c == trace_ctx[k]) {
                jmp(trace_label[k]);
                return;
            }
            if (auto it = f.at.find({pc, c}); it != f.at.end() && N(it->second).block != ~0u) {
                const node &to = N(it->second);
                const block &b = blocks[to.block];
                if (to.index == 0) {
                    const auto key = std::make_pair(cur_block, to.block);
                    if (spin_edges.count(key)) {
                        const MIR_reg_t at = op3(MIR_SUB, R(mov(M64(o_jit_base))), R(left));
                        const MIR_reg_t skip = t();
                        ap(MIR_new_call_insn(ctx, 7, MIR_new_ref_op(ctx, proto_spin), MIR_new_ref_op(ctx, imp_spin), R(skip),
                                             R(p_dsp), R(at), R(left), I(spin_period[key])));
                        e3(MIR_SUB, R(left), R(left), R(skip));
                    }
                    if (trace_label[0]) {
                        jmp(side_edge(b.label));
                        return;
                    }
                    jmp(b.label);
                    return;
                }
            }
        }
        if (!leave) {
            jmp(chain_to(pc, c));
            return;
        }
        jmp(exit_to(pc, after_adjust(), exit::next));
        deferred.back().why = exit_why::leaving;
    }

    void fall_through(bool leave) {
        const node &n = *cur;
        if (vector_words) {
            vector_continue(n);
            return;
        }
        const u32 ft = (n.pc + n.ins.words) & 0xffffff;
        if (n.ctx_after == dynamic_context) {
            jmp(exit_to(ft, after_adjust(), exit::next));
            return;
        }
        const u32 c = n.ctx_after;
        if (!(f.in_loop(c) && ft == ((f.la_of(c) + 1) & 0xffffff))) {
            go(ft, c, leave);
            return;
        }
        if (f.top_call(c)) {
            leave_after_instruction(n);
            return;
        }
        const auto &loops = f.contexts[c].frames;
        const auto step_back = [&](MIR_reg_t count) {
            e3(MIR_SUB, R(count), R(count), I(1));
            e3(MIR_AND, R(count), R(count), I(address_mask()));
            if (!resident) e2(MIR_MOV, M32(o_lc), R(count));
        };
        if (loops.empty() && loop_active && !loop_broken) {
            const MIR_reg_t lc = put(item_lc);
            const auto back = [&] {
                e3(MIR_SUB, R(lc), R(lc), I(1));
                e3(MIR_AND, R(lc), R(lc), I(address_mask()));
                const MIR_reg_t sp = mov(M32(o_sp));
                e3(MIR_AND, R(sp), R(sp), I(15));
                const MIR_reg_t top = mov(M32(o_stack, sp, 8));
                if (!leave) {
                    const MIR_label_t other = label();
                    br(MIR_BNE, other, R(top), I(f.ext_top));
                    jmp(loop_head);
                    place(other);
                }
                jmp(leave ? exit_to_reg(top, after_adjust(), exit::next) : chain_to_reg(top, c));
            };
            if (f.ext_fv) {
                back();
                return;
            }
            const MIR_label_t again = label();
            br(MIR_BNE, again, loop_count(lc), I(1));
            patching = false;
            loop_exit_stores();
            const u32 carried = dirty;
            dirty = 0;
            end_loop_call(n);
            jmp(exit_to(f.ext_la + 1, after_adjust(), exit::next));
            dirty = carried;
            patching = true;
            place(again);
            back();
            return;
        }
        const MIR_reg_t count = resident ? put(item_lc) : mov(M32(o_lc));
        if (loops.empty()) {
            const auto back_to_top = [&] {
                step_back(count);
                const MIR_reg_t sp = mov(M32(o_sp));
                e3(MIR_AND, R(sp), R(sp), I(15));
                const MIR_reg_t top = mov(M32(o_stack, sp, 8));
                if (f.ext_top && !leave) {
                    const MIR_label_t other = label();
                    br(MIR_BNE, other, R(top), I(f.ext_top));
                    go(f.ext_top, c, false);
                    place(other);
                }
                jmp(leave ? exit_to_reg(top, after_adjust(), exit::next) : chain_to_reg(top, c));
            };
            if (f.ext_fv) {
                back_to_top();
                return;
            }
            const MIR_label_t again = label();
            br(MIR_BNE, again, loop_count(count), I(1));
            end_loop_call(n);
            jmp(exit_to(f.ext_la + 1, after_adjust(), exit::next));
            place(again);
            back_to_top();
            return;
        }
        const frame l = loops.back();
        if (loop_active && !loop_broken) {
            const MIR_reg_t lc = put(item_lc);
            const auto back = [&] {
                e3(MIR_SUB, R(lc), R(lc), I(1));
                e3(MIR_AND, R(lc), R(lc), I(address_mask()));
                if (leave) jmp(exit_to(l.top, after_adjust(), exit::next));
                else jmp(loop_head);
            };
            if (l.forever) {
                back();
                return;
            }
            const MIR_label_t again = label();
            br(MIR_BNE, again, loop_count(lc), I(1));
            patching = false;
            loop_exit_stores();
            const u32 carried = dirty;
            dirty = 0;
            end_loop_call(n, true);
            go(l.last + 1, f.pop(c), leave);
            dirty = carried;
            patching = true;
            place(again);
            back();
            return;
        }
        if (l.forever) {
            step_back(count);
            go(l.top, c, leave);
            return;
        }
        const MIR_label_t again = label();
        br(MIR_BNE, again, loop_count(count), I(1));
        end_loop_call(n, true);
        go(l.last + 1, f.pop(c), leave);
        place(again);
        step_back(count);
        go(l.top, c, leave);
    }

    void end_loop_call(const node &n, bool checked = false) {
        const MIR_reg_t res = end_loop_result(checked);
        br(MIR_BEQ, exit_to(n.pc, static_cast<i64>(cur_len - cur_index), exit::stopped), R(res), I(static_cast<i64>(helper_stopped)));
        const MIR_label_t fine = label();
        br(MIR_BNE, fine, R(res), I(static_cast<i64>(helper_exit_after)));
        jmp(exit_to(n.pc + n.ins.words, after_adjust(), exit::next));
        place(fine);
    }

    // REP: LC holds the count, one less each pass, and its old value after the last.
    void emit_rep_body(const node &n) {
        const instruction &ins = n.body;
        if (changes_mode(ins)) {
            mode_change_access(ins);
            mark_leave(mov(I(1)));
            return;
        }
        switch (ins.kind) {
            // An exception source: the exception waits for the REP's end.
            case op::illegal: raise_illegal(n.body_pc); mark_leave(mov(I(1))); return;
            case op::cache:
                if (!(sr_mode() & sr_ce)) {
                    raise_illegal(n.body_pc);
                    mark_leave(mov(I(1)));
                    return;
                }
                break;
            case op::debug: {
                mark_leave(mov(I(0)));
                MIR_label_t skip{};
                if (ins.condition < 16) {
                    skip = label();
                    bf(skip, R(condition(ins.condition)));
                }
                e2(MIR_MOV, M8(o_halted), I(1));
                e2(MIR_MOV, R(leave_after), I(1));
                if (skip) place(skip);
                return;
            }
            default: break;
        }
        emit_operation(ins, n.body_pc);
    }

    void set_lc(MIR_reg_t v) {
        if (resident) e2(MIR_MOV, R(put(item_lc)), R(v));
        else e2(MIR_MOV, M32(o_lc), R(v));
    }

    void step_lc(MIR_op_t mask) {
        const MIR_reg_t lc = resident ? put(item_lc) : mov(M32(o_lc));
        e3(MIR_SUB, R(lc), R(lc), I(1));
        e3(MIR_AND, R(lc), R(lc), mask);
        if (!resident) e2(MIR_MOV, M32(o_lc), R(lc));
    }

    void emit_rep(const node &n, bool last) {
        const instruction &ins = n.ins;
        rep_state st;
        st.pc = n.body_pc;
        st.word = n.body_word;
        if (n.rep_resume) {
            if (loop_active) loop_broken = true;
            flush();
            e3(MIR_ADD, R(left), R(left), I(1));
            st.remaining = mov(M32(o_repeat_left));
            st.saved = mov(M32(o_saved_lc));
        } else {
            if (loop_active) loop_broken = true;
            const MIR_reg_t count = read_operand(ins.at, ins.c, true);
            if (n.body_fetch_fault) {
                emit_stop(core::fault::program_address);
                return;
            }
            flush();
            st.remaining = op3(MIR_AND, R(count), I(address_mask()));
            st.saved = resident ? mov(R(get(item_lc))) : mov(M32(o_lc));
            set_lc(st.remaining);
            e2(MIR_MOV, M32(o_repeat_pc), I(st.pc));
            e2(MIR_MOV, M32(o_repeat_opcode), I(st.word));
            e2(MIR_MOV, M32(o_saved_lc), R(st.saved));
            {
                const MIR_label_t nonzero = label();
                br(MIR_BNE, nonzero, R(st.remaining), I(0));
                e2(MIR_MOV, R(st.remaining), I(65536));
                place(nonzero);
            }
        }
        const MIR_label_t head = label(), done = label();
        place(head);
        begin(head);
        e3(MIR_SUB, R(left), R(left), I(1));
        in_rep = &st;
        if (n.body_stop != core::fault::none) emit_stop(n.body_stop);
        else emit_rep_body(n);
        in_rep = nullptr;
        flush();
        if (leave_after) {
            const MIR_label_t stay = label();
            bf(stay, R(leave_after));
            leave_after = 0;
            const MIR_reg_t rest = op3(MIR_SUB, R(st.remaining), I(1));
            const MIR_label_t final_pass = label();
            br(MIR_BEQ, final_pass, R(rest), I(0));
            // LC counts in 16 bits under SC.
            const MIR_reg_t narrow = op3(MIR_AND, R(mov(M32(o_sr))), I(sr_sc));
            e3(MIR_NE, R(narrow), R(narrow), I(0));
            const MIR_reg_t lc_mask = op3(MIR_MUL, R(narrow), I(0xff0000));
            e3(MIR_XOR, R(lc_mask), R(lc_mask), I(0xffffff));
            step_lc(R(lc_mask));
            e2(MIR_MOV, M32(o_repeat_left), R(rest));
            e2(MIR_MOV, M32(o_repeat_pc), I(st.pc));
            e2(MIR_MOV, M32(o_repeat_opcode), I(st.word));
            e2(MIR_MOV, M32(o_saved_lc), R(st.saved));
            jmp(exit_to(st.pc, after_adjust(), exit::next));
            place(final_pass);
            set_lc(st.saved);
            e2(MIR_MOV, M32(o_repeat_left), I(0));
            past_passes = true;
            leave_after_instruction(n);
            past_passes = false;
            place(stay);
        }
        e3(MIR_SUB, R(st.remaining), R(st.remaining), I(1));
        br(MIR_BEQ, done, R(st.remaining), I(0));
        step_lc(I(address_mask()));
        // A REP may count to 2^24.
        {
            const MIR_label_t more = label();
            br(MIR_BGT, more, R(left), I(0));
            e2(MIR_MOV, M32(o_repeat_left), R(st.remaining));
            e2(MIR_MOV, M32(o_repeat_pc), I(st.pc));
            e2(MIR_MOV, M32(o_repeat_opcode), I(st.word));
            e2(MIR_MOV, M32(o_saved_lc), R(st.saved));
            jmp(exit_to(st.pc, after_adjust(), exit::next));
            place(more);
        }
        jmp(head);
        place(done);
        e2(MIR_MOV, M32(o_repeat_left), I(0));
        if (resident) set_lc(st.saved);
        else {
            const MIR_insn_t restored = MIR_new_insn(ctx, MIR_MOV, M32(o_lc), R(st.saved));
            ap(restored);
            begin(restored);
        }
        past_passes = true;
        if (n.leaves_after) leave_after_instruction(n);
        else if (last) fall_through(false);
    }

    // A call's push: its return address and SR, or among a fast interrupt's words the long
    // interrupt's: the interrupted PC; LF, S1:S0 and SA clear, the mask rises.
    void push_return_address(const node &n, bool before = false) {
        flush();
        const bool checked = before && may_interpret() && !(key().omr_bits & (1u << 20));
        if (checked) br(MIR_UBGE, interpret_exit(), R(op3(MIR_AND, R(mov(M32(o_sp))), I(15))), I(15));
        const MIR_reg_t sr = current_sr();
        if (vector_words) {
            push_call(R(mov(M32(o_resume_pc))), R(sr));
            const MIR_reg_t entered = op3(MIR_AND, R(sr), I(~static_cast<i64>(sr_lf | sr_s0 | sr_s1 | sr_sa)));
            e3(MIR_OR, R(entered), R(entered), I(3 << 8));
            e2(MIR_MOV, M32(o_sr), R(entered));
        } else push_call(I((n.pc + n.ins.words) & 0xffffff), R(sr), checked);
    }

    // DO: LA and LC stacked; the count read, DO SP and DO SSL see that push, into LC; PC and SR
    // stacked; LA set, LF set and FV as the form says; a zero count ends the loop at once.
    MIR_reg_t push_call(MIR_op_t ssh, MIR_op_t ssl, bool checked = false) {
        const MIR_reg_t leave = t();
        const bool sen = key().omr_bits & (1u << 20);
        checked = checked && !sen;
        MIR_label_t slow{}, done{};
        if (!sen) {
            slow = label();
            done = label();
            const MIR_reg_t sp = mov(M32(o_sp));
            const MIR_reg_t p = op3(MIR_AND, R(sp), I(15));
            if (!checked) br(MIR_BEQ, slow, R(p), I(15));
            e2(MIR_MOV, M32(o_sp), R(op3(MIR_ADD, R(sp), I(1))));
            const MIR_reg_t slot = op3(MIR_ADD, R(p), I(1));
            e2(MIR_MOV, M32(o_stack, slot, 8), R(op3(MIR_AND, ssh, I(0xffffff))));
            e2(MIR_MOV, M32(o_stack + 4, slot, 8), R(op3(MIR_AND, ssl, I(0xffffff))));
            const MIR_reg_t sc = op3(MIR_ADD, R(mov(M32(o_sc))), I(1));
            e3(MIR_AND, R(sc), R(sc), I(0x1f));
            e2(MIR_MOV, M32(o_sc), R(sc));
            e3(MIR_NE, R(leave), R(mov(M8(o_pending))), I(0));
            if (checked) return leave;
            jmp(done);
            place(slow);
        }
        const MIR_reg_t res = t();
        ap(MIR_new_call_insn(ctx, 7, MIR_new_ref_op(ctx, proto_push), MIR_new_ref_op(ctx, imp_push), R(res), R(p_dsp), ssh, ssl, I(current_word())));
        br(MIR_BEQ, stop_exit(), R(res), I(static_cast<i64>(helper_stopped)));
        e3(MIR_EQ, R(leave), R(res), I(static_cast<i64>(helper_exit_after)));
        if (!sen) place(done);
        return leave;
    }

    void emit_do(const node &n) {
        const instruction &ins = n.ins;
        const u32 ft = (n.pc + ins.words) & 0xffffff;
        const u32 last_address = ((ins.flags & 1) ? n.pc + ins.target : ins.target) & 0xffffff;
        const bool forever = ins.a;
        if (loop_active) loop_broken = true;
        flush();
        const bool checked = may_interpret() && !(key().omr_bits & (1u << 20));
        if (checked) br(MIR_UBGT, interpret_exit(), R(op3(MIR_AND, R(mov(M32(o_sp))), I(15))), I(13));
        const MIR_reg_t leave = push_call(R(mov(M32(o_la))), R(resident ? get(item_lc) : mov(M32(o_lc))), checked);
        MIR_reg_t count{};
        if (!forever) {
            count = op3(MIR_AND, R(read_operand(ins.at, ins.c)), I(address_mask()));
            set_lc(count);
            // An accumulator count went through the bus (S, L): those flags are stacked with SR.
            flush();
        }
        const MIR_reg_t sr = current_sr();
        e3(MIR_OR, R(leave), R(leave), R(push_call(I(ft), R(sr), checked)));
        e2(MIR_MOV, M32(o_la), I(last_address));
        const MIR_reg_t sr2 = current_sr();
        e3(MIR_AND, R(sr2), R(sr2), I(~static_cast<i64>(sr_fv)));
        e3(MIR_OR, R(sr2), R(sr2), I(sr_lf | (forever ? sr_fv : 0)));
        const MIR_insn_t sr_store = MIR_new_insn(ctx, MIR_MOV, M32(o_sr), R(sr2));
        ap(sr_store);
        begin(sr_store);
        if (!forever && !compat()) {
            // A zero count: the loop ends at once, past its last word (in SC mode it runs 65536 passes).
            const MIR_label_t run = label();
            br(MIR_BNE, run, R(count), I(0));
            const MIR_reg_t raised = end_loop_status(checked);
            e3(MIR_OR, R(raised), R(raised), R(leave));
            const MIR_label_t stay = label();
            bf(stay, R(raised));
            leave_for(n, mov(I((last_address + 1) & 0xffffff)));
            place(stay);
            if (n.leaves_after) leave_for(n, mov(I((last_address + 1) & 0xffffff)));
            else go(last_address + 1, n.ctx, false);
            place(run);
        }
        const MIR_label_t stay = label();
        bf(stay, R(leave));
        leave_after_instruction(n);
        place(stay);
        if (n.leaves_after) leave_after_instruction(n);
        else go(ft, n.ctx_after, false);
    }

    // An SSH read pulls, a write pushes, SR and OMR keep their writable bits.
    MIR_reg_t control_read(u32 code) {
        if (code != r_ssh) {
            MIR_reg_t v;
            if (read_register(code, v)) return v;
        }
        flush();
        const MIR_reg_t res = t();
        ap(MIR_new_call_insn(ctx, 6, MIR_new_ref_op(ctx, proto_rreg), MIR_new_ref_op(ctx, imp_rreg), R(res), R(p_dsp), I(code), I(current_word())));
        const MIR_reg_t status = op3(MIR_URSH, R(res), I(32));
        br(MIR_BEQ, stop_exit(), R(status), I(static_cast<i64>(helper_stopped)));
        return op3(MIR_AND, R(res), I(0xffffff));
    }

    void control_write(u32 code, MIR_reg_t v) {
        flush();
        const MIR_reg_t res = t();
        const MIR_insn_t call = MIR_new_call_insn(ctx, 7, MIR_new_ref_op(ctx, proto_wreg), MIR_new_ref_op(ctx, imp_wreg), R(res), R(p_dsp), I(code), R(v), I(current_word()));
        ap(call);
        begin(call);
        br(MIR_BEQ, stop_exit(), R(res), I(static_cast<i64>(helper_stopped)));
    }

    void emit_mode_change(const node &n) {
        if (loop_active) loop_broken = true;
        if (n.ins.kind == op::bit_branch) {
            emit_ssh_bit_branch(n);
            return;
        }
        if (n.m_guard) {
            // The write: 16 bits in SC mode, else 24.
            const u32 k = static_cast<u32>(m_written(n.ins));
            const MIR_reg_t v = (n.ins.flags & 1) ? read_operand(n.ins.at, n.ins.c) : control_read(32 + n.ins.a);
            const MIR_reg_t narrow = op3(MIR_AND, R(v), I((sr_mode() & sr_sc) ? 0xffff : 0xffffff));
            e2(MIR_MOV, M32(o_m + 4 * static_cast<i64>(k)), R(narrow));
            flush();

            const MIR_label_t other = label();
            br(MIR_BNE, other, R(narrow), I(static_cast<i64>(key().m[k])));
            br(MIR_BNE, other, R(mov(M8(o_pending))), I(0));
            fall_through(false);
            place(other);
            leave_after_instruction(n);
            return;
        }
        mode_change_access(n.ins);
        leave_after_instruction(n);
    }

    void mode_change_access(const instruction &ins) {
        switch (ins.kind) {
            case op::movec: {
                const u32 code = 32 + ins.a;
                if (ins.flags & 1) control_write(code, read_operand(ins.at, ins.c));
                else write_operand(ins.at, ins.c, control_read(code)); // the read first: SSH pulls
                break;
            }
            case op::move_disp: {
                address_t a;
                if (!address_of(ins.at, a)) break;
                if (ins.flags & 1) control_write(ins.a, load_data(ins.c == 1, a));
                else store_data(ins.c == 1, a, control_read(ins.a));
                break;
            }
            case op::movem:
                if (ins.flags & 1) control_write(ins.a, read_operand(ins.at, 2));
                else write_operand(ins.at, 2, control_read(ins.a));
                break;
            case op::movep: {
                address_t peripheral;
        effective(ins.at, peripheral); // absolute
                if (ins.flags & 1) store_data(ins.c == 1, peripheral, control_read(ins.second.value));
                else control_write(ins.second.value, load_data(ins.c == 1, peripheral));
                break;
            }
            case op::bit_op: {
                const u32 code = ins.at.value;
                const MIR_reg_t v = mov(R(control_read(code)));
                const MIR_reg_t tested = op3(MIR_URSH, R(v), I(ins.b));
                e3(MIR_AND, R(tested), R(tested), I(1));
                if (ins.a != 3) {
                    const u32 mask = 1u << ins.b;
                    const MIR_reg_t changed = ins.a == 0 ? op3(MIR_AND, R(v), I(~static_cast<i64>(mask))) : ins.a == 1 ? op3(MIR_OR, R(v), I(mask)) :
                                                                                       op3(MIR_XOR, R(v), I(mask));
                    control_write(code, changed);
                }
                // C takes the tested bit, except that changing a bit of SR itself only changes it.
                if (!(code == r_sr && ins.a != 3)) e2(MIR_MOV, R(Fw(flag_c)), R(tested));
                break;
            }
            case op::logic_control: {
                // MR is SR's middle byte, COM and EOM OMR's low and middle bytes.
                const u32 code = ins.a < 2 ? r_sr : r_omr, shift = (ins.a == 0 || ins.a == 3) ? 8 : 0;
                MIR_reg_t v;
                read_register(code, v);
                const MIR_reg_t field = op3(MIR_URSH, R(v), I(shift));
                e3(MIR_AND, R(field), R(field), I(0xff));
                e3((ins.flags & 1) ? MIR_OR : MIR_AND, R(field), R(field), I(ins.imm & 0xff));
                e3(MIR_AND, R(field), R(field), I(0xff));
                const MIR_reg_t result = op3(MIR_AND, R(v), I(~(static_cast<i64>(0xff) << shift)));
                e3(MIR_LSH, R(field), R(field), I(shift));
                e3(MIR_OR, R(result), R(result), R(field));
                control_write(code, result);
                break;
            }
            default: break;
        }
    }

    // JCLR/JSET/JSCLR/JSSET on SSH: the read pulls.
    void emit_ssh_bit_branch(const node &n) {
        const instruction &ins = n.ins;
        const MIR_reg_t v = control_read(ins.at.value);
        const MIR_reg_t bit = op3(MIR_URSH, R(v), I(ins.b));
        e3(MIR_AND, R(bit), R(bit), I(1));
        if (!(ins.flags & 1)) e3(MIR_XOR, R(bit), R(bit), I(1));
        const u32 target = ((ins.flags & 4) ? n.pc + ins.target : ins.target) & 0xffffff;
        const MIR_label_t not_taken = label();
        flush();
        bf(not_taken, R(bit));
        if (ins.flags & 2) push_return_address(n);
        leave_for(n, mov(I(target)));
        place(not_taken);
        leave_after_instruction(n);
    }

    // A fast interrupt: PC stays frozen at the interrupted instruction.
    void vector_continue(const node &n) {
        flush();
        const u32 words = n.ins.words;
        e2(MIR_MOV, M32(o_vector_pc), I((n.pc + words) & 0xffffff));
        e2(MIR_MOV, M32(o_vector_left), I(words < vector_words ? vector_words - words : 0));
        const MIR_label_t out = exit_to(n.pc, after_adjust(), exit::next);
        deferred.back().keep_vector = true;
        jmp(out);
    }

    void emit_stop(core::fault why) {
        e2(MIR_MOV, M8(o_stopped), I(static_cast<i64>(why)));
        e2(MIR_MOV, M32(o_fault_word), I(current_word()));
        jmp(stop_exit());
    }

    void leave_after_instruction(const node &n) {
        if (vector_words) {
            vector_continue(n);
            return;
        }
        const u32 ft = (n.pc + n.ins.words) & 0xffffff;
        flush();
        const MIR_reg_t res = t();
        ap(MIR_new_call_insn(ctx, 6, MIR_new_ref_op(ctx, proto_step), MIR_new_ref_op(ctx, imp_step), R(res), R(p_dsp), I(ft), I(current_word())));
        const MIR_reg_t status = op3(MIR_URSH, R(res), I(32));
        br(MIR_BEQ, exit_to(n.pc, static_cast<i64>(cur_len - cur_index), exit::stopped), R(status), I(static_cast<i64>(helper_stopped)));
        const MIR_reg_t next = op3(MIR_AND, R(res), I(0xffffff));
        jmp(exit_to_reg(next, after_adjust(), exit::next));
        deferred.back().why = exit_why::step;
    }

    // ILLEGAL, TRAPcc and a cache instruction with the cache disabled raise their exception; DEBUGcc
    // and WAIT/STOP halt the core. The instruction completes.
    void raise(u8 exception) {
        const MIR_reg_t p = mov(M8(o_pending));
        e3(MIR_OR, R(p), R(p), I(exception));
        e2(MIR_MOV, M8(o_pending), R(p));
    }

    void raise_illegal(u32 pc) {
        e2(MIR_MOV, M32(o_illegal_pc), I(pc));
        raise(exc_illegal);
    }

    void emit_trap_or_halt(const node &n) {
        const instruction &ins = n.ins;
        if (loop_active) loop_broken = true;
        flush();
        MIR_label_t skip{};
        if ((ins.kind == op::trap || ins.kind == op::debug) && ins.condition < 16) {
            skip = label();
            bf(skip, R(condition(ins.condition)));
        }
        switch (ins.kind) {
            case op::illegal: case op::cache: raise_illegal(n.pc); break;
            case op::trap: raise(exc_trap); break;
            default: e2(MIR_MOV, M8(o_halted), I(1)); break; // debug, halt
        }
        leave_after_instruction(n);
        if (skip) {
            place(skip);
            fall_through(false);
        }
    }

    void emit_operation(const instruction &ins, u32 pc) {
        switch (ins.kind) {
            case op::nop: return;
            case op::parallel: emit_parallel(ins); return;
            case op::move_disp: emit_move_disp(ins); return;
            case op::alu_imm: emit_alu_imm(ins); return;
            case op::tcc: emit_tcc(ins); return;
            case op::lua: emit_lua(ins); return;
            case op::shift: emit_shift(ins); return;
            case op::cmpu: emit_cmpu(ins); return;
            case op::div: emit_div(ins); return;
            case op::inc_dec: emit_inc_dec(ins); return;
            case op::logic_control: emit_logic_ccr(ins); return;
            case op::bit_op: emit_bit_op(ins); return;
            case op::movep: emit_movep(ins); return;
            case op::movec: emit_movec(ins); return;
            case op::norm: emit_norm(ins); return;
            case op::normf: emit_normf(ins); return;
            case op::clb: emit_clb(ins); return;
            case op::merge: emit_merge(ins); return;
            case op::extract: emit_extract(ins); return;
            case op::insert: emit_insert(ins); return;
            case op::multiply_n: emit_multiply_n(ins); return;
            case op::multiply_imm: emit_multiply_imm(ins); return;
            case op::multiply_su: emit_multiply_su(ins); return;
            case op::dmac: emit_dmac(ins); return;
            case op::lra: emit_lra(ins, pc); return;
            case op::vsl: emit_vsl(ins); return;
            case op::movem: emit_movem(ins); return;
            case op::cache:
                // PLOCK/PUNLOCK ea
                if (ins.a) {
                    address_t a;
                    if (address_of(ins.at, a)) apply(a);
                }
                return;
            case op::dsp_reset: {
                // The on-chip peripherals (the DMA controller) return to their reset state.
                const MIR_reg_t at = now();
                ap(MIR_new_call_insn(ctx, 5, MIR_new_ref_op(ctx, proto_reset), MIR_new_ref_op(ctx, imp_reset), R(t()), R(p_dsp), R(at)));
                return;
            }
            default:
                std::fprintf(stderr, "[dsp-jit] no in-line emitter for %s at %04x\n", disassemble(ins, pc).c_str(), pc);
                std::abort();
        }
    }

    void emit_node(const node &n, bool last) {
        cur = &n;
        leave_after = 0;
        cond_reg = 0;
        past_passes = false;
        cur_checked = jit.checked_sites[n.pc & 0x1fff].load(std::memory_order_relaxed);
        if (n.stop != core::fault::none) {
            emit_stop(n.stop);
            return;
        }
        if (n.rep) {
            emit_rep(n, last);
            return;
        }
        if (n.mode_change) {
            emit_mode_change(n);
            return;
        }
        const instruction &ins = n.ins;
        const u32 ft = (n.pc + ins.words) & 0xffffff;
        u32 target_pc = 0;
        MIR_reg_t taken{}, target_reg{};
        switch (ins.kind) {
            case op::illegal: case op::trap: case op::debug: case op::halt: emit_trap_or_halt(n); return;
            case op::enddo: emit_enddo(n); return;
            case op::brk: emit_brk(n); return;
            case op::do_loop: emit_do(n); return;
            case op::cache:
                if (!(sr_mode() & sr_ce)) {
                    emit_trap_or_halt(n);
                    return;
                }
                emit_operation(ins, n.pc);
                break;
            case op::rts: case op::rti: break;
            case op::jump: case op::branch:
                if (ins.a) {
                    // Through a register: the address (its register updated whether or not the
                    // jump is taken), or PC + Rn.
                    if (ins.kind == op::jump) {
                        address_t a;
                        address_of(ins.at, a);
                        target_reg = a.dynamic ? mov(R(a.reg)) : mov(I(a.value));
                        apply(a);
                    } else target_reg = op3(MIR_ADD, R(Rn(ins.b & 7)), I(n.pc));
                    e3(MIR_AND, R(target_reg), R(target_reg), I(0xffffff));
                } else target_pc = (ins.kind == op::branch ? n.pc + ins.target : ins.target) & 0xffffff;
                if (ins.condition < 16) taken = condition(ins.condition);
                break;
            case op::bit_branch:
                emit_bit_branch(ins);
                target_pc = ((ins.flags & 4) ? n.pc + ins.target : ins.target) & 0xffffff;
                taken = cond_reg;
                break;
            default:
                if (n.static_mode) {
                    const MIR_reg_t sr = op3(MIR_AND, R(mov(M32(o_sr))), I(0xff));
                    e3(MIR_OR, R(sr), R(sr), I(static_cast<i64>(f.sr_high(n.ctx_after))));
                    e2(MIR_MOV, M32(o_sr), R(sr));
                } else {
                    begin_staging();
                    emit_operation(ins, n.pc);
                    commit();
                }
                break;
        }
        if (last && !(loop_active && !loop_broken)) flush();
        if (leave_after) {
            const MIR_label_t stay = label();
            bf(stay, R(leave_after));
            fall_through(true);
            place(stay);
        }
        if (ins.kind == op::rts) {
            if (n.return_ctx != ~0u) {
                flush();
                pull_return();
                go(n.return_pc, n.return_ctx, false);
                return;
            }
            const MIR_reg_t next = pull_return();
            // A return to LA + 1 while a loop runs ends that loop's pass.
            flush();
            const MIR_label_t plain = label();
            const MIR_reg_t lf = op3(MIR_AND, R(mov(M32(o_sr))), I(sr_lf));
            br(MIR_BEQ, plain, R(lf), I(0));
            const MIR_reg_t end = mov(M32(o_la));
            e3(MIR_ADD, R(end), R(end), I(1));
            e3(MIR_AND, R(end), R(end), I(0xffffff));
            br(MIR_BNE, plain, R(next), R(end));
            const MIR_reg_t res = t();
            ap(MIR_new_call_insn(ctx, 6, MIR_new_ref_op(ctx, proto_step), MIR_new_ref_op(ctx, imp_rstep), R(res), R(p_dsp), R(next), I(current_word())));
            const MIR_reg_t status = op3(MIR_URSH, R(res), I(32));
            br(MIR_BEQ, exit_to(n.pc, static_cast<i64>(cur_len - cur_index), exit::stopped), R(status), I(static_cast<i64>(helper_stopped)));
            jmp(exit_to_reg(op3(MIR_AND, R(res), I(0xffffff)), after_adjust(), exit::next));
            place(plain);
            leave_for(n, next, true);
            return;
        }
        if (ins.kind == op::rti) {
            // PC and SR from the stack.
            const MIR_reg_t res = t();
            ap(MIR_new_call_insn(ctx, 5, MIR_new_ref_op(ctx, proto_rti), MIR_new_ref_op(ctx, imp_rti), R(res), R(p_dsp), I(current_word())));
            const MIR_reg_t status = op3(MIR_URSH, R(res), I(32));
            br(MIR_BEQ, stop_exit(), R(status), I(static_cast<i64>(helper_stopped)));
            const MIR_reg_t next = op3(MIR_AND, R(res), I(0xffffff));
            if (vector_words) {
                leave_for(n, next);
                return;
            }
            // The SR it restores can start a loop: an RTI at LA that lands on LA + 1 takes the
            // loop's step.
            flush();
            const MIR_label_t other = label();
            br(MIR_BNE, other, R(next), I((n.pc + n.ins.words) & 0xffffff));
            leave_after_instruction(n);
            place(other);
            jmp(exit_to_reg(next, after_adjust(), exit::next));
            return;
        }
        if ((ins.kind == op::jump || ins.kind == op::branch || ins.kind == op::bit_branch) && is_call(ins)) {
            // The call happens when its condition holds: the return address and SR go on the
            // stack. A full stack raises the stack error and the call completes.
            MIR_label_t not_taken{};
            if (taken) {
                not_taken = label();
                bf(not_taken, R(taken));
            }
            push_return_address(n, ins.kind != op::bit_branch && !ins.a);
            if (n.callee_ctx != ~0u) go(target_pc, n.callee_ctx, false);
            else leave_for(n, target_reg ? target_reg : mov(I(target_pc)), true);
            if (not_taken) {
                place(not_taken);
                fall_through(false);
            }
            return;
        }
        if (target_reg) {
            if (taken) {
                const MIR_label_t not_taken = label();
                bf(not_taken, R(taken));
                leave_for(n, target_reg, true);
                place(not_taken);
                fall_through(false);
            } else leave_for(n, target_reg, true);
            return;
        }
        if (ins.kind == op::jump || ins.kind == op::branch || ins.kind == op::bit_branch) {
            if (target_pc != ft) {
                if (taken) {
                    const MIR_label_t not_taken = label();
                    bf(not_taken, R(taken));
                    go(target_pc, n.ctx, false);
                    place(not_taken);
                } else {
                    go(target_pc, n.ctx, false);
                    return;
                }
            }
            fall_through(false);
            return;
        }
        if (last) fall_through(false);
    }

    static constexpr u32 max_trace = 8;
    bool traceable(const node &x, u32 c) const {
        if (x.ctx != c || x.ctx_after != c || x.rep || x.mode_change || x.m_guard || x.static_mode || x.stop != core::fault::none ||
           x.leaves_after || x.body_stop != core::fault::none || x.callee_ctx != ~0u || x.return_ctx != ~0u) return false;
        switch (x.ins.kind) {
            case op::jump: case op::branch: case op::bit_branch: case op::rts: case op::rti: case op::do_loop:
            case op::enddo: case op::brk: case op::illegal: case op::trap: case op::debug: case op::halt: case op::cache:
                return false;
            default: return true;
        }
    }

    std::array<std::vector<u32>, 2> trace_successor(const block &b, const node &n) const {
        if (!tracing() || n.succ.size() != 2 || n.rep || n.mode_change || n.stop != core::fault::none) return {};
        switch (n.ins.kind) {
            case op::branch: case op::jump: case op::bit_branch: break;
            default: return {};
        }
        if (is_call(n.ins) || (n.ins.kind != op::bit_branch && n.ins.a)) return {};
        const u32 c = n.ctx;
        if (n.ctx_after != c || c == dynamic_context || !f.in_loop(c) || f.top_call(c)) return {};
        const frame *l = f.loop_of(c);
        const u32 top = l ? l->top : f.ext_top, la = l ? l->last : f.ext_la;
        const node &head = f.nodes[b.nodes.front()];
        if (head.pc != top || head.ctx != c) return {};
        std::array<std::vector<u32>, 2> runs;
        for (u32 k = 0; k < 2; ++k) {
            auto &run = runs[k];
            for (u32 at = n.succ[k];;) {
                const node &x = f.nodes[at];
                if (!traceable(x, c) || run.size() >= max_trace) {
                    run.clear();
                    break;
                }
                run.push_back(at);
                if (x.pc == la) break;
                if (!x.sequential) {
                    run.clear();
                    break;
                }
                at = x.succ[0];
            }
        }
        return runs;
    }

    bool plain_head(const block &b, u32 c) const {
        for (u32 i = 0; i + 1 < b.nodes.size(); ++i) if (!traceable(f.nodes[b.nodes[i]], c)) return false;
        return true;
    }

    void form_blocks() {
        auto &nodes = f.nodes;
        for (u32 i = 0; i < nodes.size(); ++i) for (u32 s : nodes[i].succ) {
            ++nodes[s].preds;
            if (nodes[i].sequential) ++nodes[s].seq_preds;
        }
        std::vector<bool> leader(nodes.size());
        for (u32 i = 0; i < nodes.size(); ++i)
            leader[i] = i == 0 || nodes[i].preds != 1 || nodes[i].seq_preds != 1;
        for (u32 i = 0; i < nodes.size(); ++i) {
            if (!leader[i]) continue;
            block b;
            u32 at_node = i;
            for (;;) {
                nodes[at_node].block = static_cast<u32>(blocks.size());
                nodes[at_node].index = static_cast<u32>(b.nodes.size());
                b.nodes.push_back(at_node);
                const node &n = nodes[at_node];
                if (!n.sequential && b.nodes.size() < max_block) {
                    const auto runs = trace_successor(b, n);
                    const bool both = diamonds(r.pc) && !runs[0].empty() && !runs[1].empty() && plain_head(b, n.ctx) &&
                                    b.nodes.size() + runs[0].size() + runs[1].size() <= max_block;
                    const auto &one = !runs[0].empty() ? runs[0] : runs[1];
                    if (both || (!one.empty() && b.nodes.size() + one.size() <= max_block)) {
                        b.trace = true;
                        b.trace_at = static_cast<u32>(b.nodes.size() - 1);
                        if (both) {
                            b.nodes.insert(b.nodes.end(), runs[0].begin(), runs[0].end());
                            b.trace_split = static_cast<u32>(b.nodes.size());
                            b.nodes.insert(b.nodes.end(), runs[1].begin(), runs[1].end());
                            if (const char *v = std::getenv("EMUSYNE_DSP_JIT_DIAMOND_LOG"); v && *v == '1') {
                                std::fprintf(stderr, "[dsp-jit] diamond in region %04x (%s, sr %06x):\n", r.pc,
                                             dsp.model == kind::general ? "GP" : "EP", r.key.sr_high);
                                for (u32 k = 0; k < b.nodes.size(); ++k) {
                                    const node &x = nodes[b.nodes[k]];
                                    std::fprintf(stderr, "    %s %04x  %s\n", k <= b.trace_at ? "head" : k < b.trace_split ? "A   " : "B   ",
                                                 x.pc, disassemble(x.ins, x.pc).c_str());
                                }
                            }
                        } else b.nodes.insert(b.nodes.end(), one.begin(), one.end());
                    }
                    break;
                }
                if (!n.sequential || b.nodes.size() >= max_block) break;
                const u32 s = n.succ[0];
                if (leader[s]) break;
                at_node = s;
            }
            blocks.push_back(std::move(b));
        }
        for (u32 i = 0; i < nodes.size(); ++i) {
            if (nodes[i].block != ~0u) continue;
            block b;
            nodes[i].block = static_cast<u32>(blocks.size());
            nodes[i].index = 0;
            b.nodes.push_back(i);
            blocks.push_back(std::move(b));
        }
        // An instruction at a hardware loop's LA: its loop step counts LC down every pass, and a
        // counted loop ends at LC = 1.
        const auto spin_block = [&](const block &b) {
            for (u32 i : b.nodes) {
                const node &n = nodes[i];
                const instruction &ins = n.ins;
                if (f.in_loop(n.ctx) && ((n.pc + ins.words) & 0xffffff) == ((f.la_of(n.ctx) + 1) & 0xffffff)) return false;
                if (ins.kind == op::nop) continue;
                if (ins.kind != op::bit_branch || is_call(ins) || ins.at.mode != operand::absolute || ins.c != 0 ||
                   !is_peripheral(ins.at.value & 0xffffff) || !peripheral_readable(dsp.model, ins.at.value & 0xffffff)) return false;
            }
            return true;
        };
        std::set<u32> in_cycle;
        for (u32 head = 0; head < blocks.size(); ++head) {
            if (in_cycle.count(head) || !spin_block(blocks[head])) continue;
            std::vector<u32> path{head};
            std::function<bool(u32)> search = [&](u32 at_block) -> bool {
                const node &last = nodes[blocks[at_block].nodes.back()];
                for (u32 s : last.succ) {
                    const u32 sb = nodes[s].block;
                    if (nodes[s].index != 0) continue;
                    if (sb == head) {
                        u32 period = 0;
                        for (u32 b : path) {
                            period += static_cast<u32>(blocks[b].nodes.size());
                            in_cycle.insert(b);
                        }
                        spin_edges.insert({at_block, head});
                        spin_period[{at_block, head}] = period;
                        return true;
                    }
                    if (path.size() >= 4 || !spin_block(blocks[sb]) || std::find(path.begin(), path.end(), sb) != path.end()) continue;
                    path.push_back(sb);
                    if (search(sb)) return true;
                    path.pop_back();
                }
                return false;
            };
            search(head);
        }
    }

    std::vector<bool> budget_blocks() const {
        static const bool every = [] {
            const char *v = test_env("EMUSYNE_DSP_JIT_BLOCK_BUDGET");
            return v && std::strcmp(v, "0") != 0;
        }();
        std::vector<bool> head(blocks.size(), every);
        if (every) return head;
        std::vector<u8> state(blocks.size());
        std::function<void(u32)> walk = [&](u32 bi) {
            state[bi] = 1;
            for (u32 s : f.nodes[blocks[bi].nodes.back()].succ) {
                const u32 to = f.nodes[s].block;
                if (to == ~0u) continue;
                if (state[to] == 1) head[to] = true;
                else if (!state[to]) walk(to);
            }
            state[bi] = 2;
        };
        for (u32 bi = 0; bi < blocks.size(); ++bi) if (!state[bi]) walk(bi);
        return head;
    }

    bool self_loop(const block &b) const {
        const node &first = f.nodes[b.nodes.front()], &last = f.nodes[b.nodes.back()];
        switch (last.ins.kind) {
            case op::jump: case op::branch: case op::bit_branch: case op::rts: case op::do_loop: case op::enddo: case op::brk:
                return false;
            default: break;
        }
        const u32 c = last.ctx_after;
        if (c == dynamic_context || c != first.ctx || f.top_call(c)) return false;
        if (f.contexts[c].frames.empty())
            return f.ext_lf && f.ext_top == first.pc && ((last.pc + last.ins.words) & 0xffffff) == ((f.ext_la + 1) & 0xffffff);
        const frame &l = f.contexts[c].frames.back();
        return l.top == first.pc && ((last.pc + last.ins.words) & 0xffffff) == ((l.last + 1) & 0xffffff);
    }

    void make_entries() {
        for (u32 bi = 0; bi < blocks.size(); ++bi) {
            auto &b = blocks[bi];
            const node &n = f.nodes[b.nodes[0]];
            auto e = std::make_unique<entry>();
            e->owner = &r;
            e->pc = n.pc;
            e->index = static_cast<u32>(r.entries.size());
            e->key = r.key;
            e->key.sr_high = f.sr_high(n.ctx);
            e->key.la = (e->key.sr_high & sr_lf) ? f.la_of(n.ctx) : 0;
            const auto &frames = f.contexts[n.ctx].frames;
            u32 depth = 0;
            for (u32 j = static_cast<u32>(frames.size()); j--;) {
                if (frames[j].call) {
                    e->stack.push_back({depth, frames[j].top, true, 0, 0});
                    ++depth;
                    continue;
                }
                u32 outer_high, outer_la;
                bool outer_lf;
                u32 below = j;
                while (below && frames[below - 1].call) --below;
                if (!below) {
                    outer_high = r.key.sr_high;
                    outer_lf = r.key.sr_high & sr_lf;
                    outer_la = r.key.la;
                } else {
                    outer_high = sr_lf | (frames[below - 1].forever ? sr_fv : 0);
                    outer_lf = true;
                    outer_la = frames[below - 1].last;
                }
                e->stack.push_back({depth, frames[j].top, true, sr_lf | sr_fv, outer_high & (sr_lf | sr_fv)});
                if (outer_lf) e->stack.push_back({depth + 1, outer_la, true, 0, 0});
                depth += 2;
            }
            e->on_chip = depth;
            e->rep_resume = f.req.rep_resume && b.nodes[0] == 0;
            e->rep_word = e->rep_resume ? f.req.rep_word & 0xffffff : 0;
            e->vector = b.nodes[0] == 0 ? f.req.vector : 0;
            b.entry = static_cast<i32>(e->index);
            r.entries.push_back(std::move(e));
        }
    }

    void dispatch(u32 lo, u32 hi, const std::vector<MIR_label_t> &targets) {
        if (hi - lo == 1) {
            jmp(targets[lo]);
            return;
        }
        const u32 mid = (lo + hi) / 2;
        const MIR_label_t upper = label();
        br(MIR_UBGE, upper, R(p_entry), I(mid));
        dispatch(lo, mid, targets);
        place(upper);
        dispatch(mid, hi, targets);
    }

    bool generate() {
        char name[48];
        std::snprintf(name, sizeof name, "dsp%u", (*space.names)++);
        const MIR_module_t module = MIR_new_module(ctx, name);
        const auto proto = [&](const char *suffix, std::initializer_list<MIR_var_t> vars) {
            char pn[64];
            std::snprintf(pn, sizeof pn, "%s_%s", name, suffix);
            MIR_type_t ret = MIR_T_I64;
            std::vector<MIR_var_t> v(vars);
            return MIR_new_proto_arr(ctx, pn, 1, &ret, v.size(), v.data());
        };
        proto_read = proto("pr", {{MIR_T_P, "d", 0}, {MIR_T_I64, "a", 0}, {MIR_T_I64, "n", 0}});
        proto_write = proto("pw", {{MIR_T_P, "d", 0}, {MIR_T_I64, "a", 0}, {MIR_T_I64, "v", 0}, {MIR_T_I64, "n", 0}, {MIR_T_I64, "w", 0}});
        proto_end = proto("pe", {{MIR_T_P, "d", 0}, {MIR_T_I64, "w", 0}});
        proto_spin = proto("ps", {{MIR_T_P, "d", 0}, {MIR_T_I64, "n", 0}, {MIR_T_I64, "l", 0}, {MIR_T_I64, "p", 0}});
        proto_push = proto("pu", {{MIR_T_P, "d", 0}, {MIR_T_I64, "h", 0}, {MIR_T_I64, "l", 0}, {MIR_T_I64, "w", 0}});
        proto_rreg = proto("rr", {{MIR_T_P, "d", 0}, {MIR_T_I64, "c", 0}, {MIR_T_I64, "w", 0}});
        proto_wreg = proto("wr", {{MIR_T_P, "d", 0}, {MIR_T_I64, "c", 0}, {MIR_T_I64, "v", 0}, {MIR_T_I64, "w", 0}});
        proto_step = proto("st", {{MIR_T_P, "d", 0}, {MIR_T_I64, "f", 0}, {MIR_T_I64, "w", 0}});
        proto_reset = proto("rs", {{MIR_T_P, "d", 0}, {MIR_T_I64, "n", 0}});
        proto_pull = proto("pl", {{MIR_T_P, "d", 0}, {MIR_T_I64, "w", 0}});
        proto_rti = proto("ri", {{MIR_T_P, "d", 0}, {MIR_T_I64, "w", 0}});
        proto_rdata = proto("rd", {{MIR_T_P, "d", 0}, {MIR_T_I64, "y", 0}, {MIR_T_I64, "a", 0}, {MIR_T_I64, "n", 0}, {MIR_T_I64, "w", 0}});
        proto_wdata = proto("wd", {{MIR_T_P, "d", 0}, {MIR_T_I64, "y", 0}, {MIR_T_I64, "a", 0}, {MIR_T_I64, "v", 0}, {MIR_T_I64, "n", 0}, {MIR_T_I64, "w", 0}});
        proto_pread = proto("rp", {{MIR_T_P, "d", 0}, {MIR_T_I64, "a", 0}, {MIR_T_I64, "w", 0}});
        proto_pwrite = proto("wp", {{MIR_T_P, "d", 0}, {MIR_T_I64, "a", 0}, {MIR_T_I64, "v", 0}, {MIR_T_I64, "w", 0}});
        imp_read = MIR_new_import(ctx, "dsp56300_jit_read_peripheral");
        imp_write = MIR_new_import(ctx, "dsp56300_jit_write_peripheral");
        imp_end = MIR_new_import(ctx, "dsp56300_jit_end_loop");
        imp_spin = MIR_new_import(ctx, "dsp56300_jit_spin");
        imp_push = MIR_new_import(ctx, "dsp56300_jit_push");
        imp_rreg = MIR_new_import(ctx, "dsp56300_jit_read_register");
        imp_wreg = MIR_new_import(ctx, "dsp56300_jit_write_register");
        imp_step = MIR_new_import(ctx, "dsp56300_jit_loop_step");
        imp_rstep = MIR_new_import(ctx, "dsp56300_jit_return_step");
        imp_reset = MIR_new_import(ctx, "dsp56300_jit_reset_peripherals");
        imp_pull = MIR_new_import(ctx, "dsp56300_jit_pull");
        imp_rti = MIR_new_import(ctx, "dsp56300_jit_rti");
        imp_rdata = MIR_new_import(ctx, "dsp56300_jit_read_data");
        imp_wdata = MIR_new_import(ctx, "dsp56300_jit_write_data");
        imp_pread = MIR_new_import(ctx, "dsp56300_jit_read_program");
        imp_pwrite = MIR_new_import(ctx, "dsp56300_jit_write_program");
        char fname[64];
        std::snprintf(fname, sizeof fname, "%s_f", name);
        fi = MIR_new_func(ctx, fname, 0, nullptr, 0);
        fn = fi->u.func;
        p_dsp = named("dsp");
        p_budget = named("budget");
        p_entry = named("entry");
        r.dsp = &dsp;
        e2(MIR_MOV, R(p_dsp), MIR_new_mem_op(ctx, MIR_T_I64, 0, mov(I(static_cast<i64>(reinterpret_cast<uintptr_t>(&r.dsp)))), 0, 1));
        e2(MIR_MOV, R(p_budget), M64(o_jit_left));
        e2(MIR_MOV, R(p_entry), M64(o_jit_entry));
        left = named("left");
        base = named("base");
        i0 = named("i0");
        ex_pc = named("ex_pc");
        ex_left = named("ex_left");
        ex_reason = named("ex_reason");
        ex_slot = named("ex_slot");
        exit_label = label();

        form_blocks();
        make_entries();
        for (auto &b : blocks) b.label = label();
        r.profile.clear();
        if (profiling()) {
            r.profile.resize(blocks.size());
            for (u32 bi = 0; bi < blocks.size(); ++bi) {
                r.profile[bi].pc = f.nodes[blocks[bi].nodes[0]].pc;
                r.profile[bi].instructions = blocks[bi].trace_split ? blocks[bi].trace_split : static_cast<u32>(blocks[bi].nodes.size());
            }
        }
        e2(MIR_MOV, R(i0), M64(o_instructions));
        e3(MIR_ADD, R(base), R(i0), R(p_budget));
        e2(MIR_MOV, M64(o_jit_base), R(base));
        e2(MIR_MOV, R(left), R(p_budget));
        fast = allow_fast && !resident && window_ok;
        if (fast) {
            const auto from_core = [&](const u8 *w, MIR_reg_t &reg, i64 &disp, const char *name) {
                const i64 d = static_cast<i64>(reinterpret_cast<uintptr_t>(w)) - static_cast<i64>(reinterpret_cast<uintptr_t>(&dsp));
                const i64 room = (static_cast<i64>(1) << 31) - 2 * static_cast<i64>(core::window_bytes);
                if (d > -room && d < room) {
                    reg = p_dsp;
                    disp = d;
                    return;
                }
                reg = named(name);
                disp = 0;
                e2(MIR_MOV, R(reg), I(static_cast<i64>(reinterpret_cast<uintptr_t>(w))));
            };
            from_core(dsp.window, p_window, window_disp, "window");
            if (dsp.window_unmapped) from_core(dsp.window_unmapped, p_unchecked, unchecked_disp, "unmapped");
            else {
                p_unchecked = p_window;
                unchecked_disp = window_disp;
            }
            landing = label();
            br(MIR_BEQ, landing, R(p_entry), I(-1));
        }
        entry_point = DLIST_TAIL(MIR_insn_t, fn->insns);
        std::vector<MIR_label_t> targets(r.entries.size());
        for (const auto &b : blocks) if (b.entry >= 0) targets[static_cast<u32>(b.entry)] = b.label;
        dispatch(0, static_cast<u32>(targets.size()), targets);
        const std::vector<bool> budget_at = budget_blocks();
        for (u32 bi = 0; bi < blocks.size(); ++bi) {
            const block &b = blocks[bi];
            cur_block = bi;
            cur_len = b.trace ? b.trace_at + 1 : static_cast<u32>(b.nodes.size());
            place(b.label);
            if (!resident) {
                held.fill(0);
                dirty = 0;
                sr_word = 0;
            }
            const node &head = f.nodes[b.nodes[0]];
            cur_index = 0;
            cur = &head;
            cur_checked = jit.checked_sites[head.pc & 0x1fff].load(std::memory_order_relaxed);
            if (!resident && self_loop(b)) {
                begin(b.label);
                loop_head = label();
                place(loop_head);
                loop_active = true;
                loop_broken = false;
                patching = true;
                patch.clear();
                loop_exits.clear();
            }
            if (!r.profile.empty()) {
                const MIR_reg_t at = mov(I(static_cast<i64>(reinterpret_cast<uintptr_t>(&r.profile[bi].passes))));
                const MIR_reg_t passes = mov(MIR_new_mem_op(ctx, MIR_T_I64, 0, at, 0, 1));
                e3(MIR_ADD, R(passes), R(passes), I(1));
                e2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, 0, at, 0, 1), R(passes));
                MIR_op_t mark[2]{MIR_new_uint_op(ctx, MIR_USE_CODE_MARKER), MIR_new_uint_op(ctx, block_marker + bi)};
                ap(MIR_new_insn_arr(ctx, MIR_USE, 2, mark));
            }
            if (budget_at[bi]) {
                br(MIR_BLE, exit_to(head.pc, 0, exit::next), R(left), I(0));
                deferred.back().why = exit_why::budget;
            }
            const MIR_insn_t start = MIR_new_insn(ctx, MIR_SUB, R(left), R(left), I(cur_len));
            ap(start);
            if (!loop_active) begin(start);
            std::array<MIR_reg_t, items> branch_held{};
            u32 branch_dirty{};
            MIR_reg_t branch_sr{};
            std::array<MIR_label_t, 2> run_label{};
            u32 segment = 0;
            for (u32 i = 0; i < b.nodes.size(); ++i) {
                const bool second = b.trace_split && i == b.trace_split;
                if (b.trace && (i == b.trace_at + 1 || second)) {
                    place(run_label[second]);
                    if (second && !(loop_active && !loop_broken)) {
                        held = branch_held;
                        dirty = branch_dirty;
                        sr_word = branch_sr;
                    }
                    segment = i;
                    cur_len = (b.trace_split && !second ? b.trace_split : static_cast<u32>(b.nodes.size())) - i;
                    e3(MIR_SUB, R(left), R(left), I(cur_len));
                }
                cur_index = i - segment;
                const bool branch = b.trace && i == b.trace_at;
                if (branch) {
                    for (u32 k = 0; k < 2; ++k) {
                        const u32 at = k ? b.trace_split : i + 1;
                        if (k && !b.trace_split) break;
                        run_label[k] = label();
                        trace_label[k] = run_label[k];
                        trace_pc[k] = f.nodes[b.nodes[at]].pc;
                        trace_ctx[k] = f.nodes[b.nodes[at]].ctx;
                    }
                }
                const bool last = i + 1 == b.nodes.size() || (b.trace_split && i + 1 == b.trace_split);
                emit_node(f.nodes[b.nodes[i]], last);
                if (branch) {
                    trace_label = {};
                    branch_held = held;
                    branch_dirty = dirty;
                    branch_sr = sr_word;
                }
            }
            if (loop_active && !loop_broken) {
                const u32 m = held_mask();
                patch_loop_exits(m);
                for (size_t k : patch) {
                    auto &x = deferred[k];
                    x.dirty = m | x.overlay;
                    x.held = held;
                    for (u32 i = 0; i < items; ++i) if (x.overlay & (1u << i)) x.held[i] = x.over[i];
                }
                for (size_t k : site_patch) {
                    sites[k].mask = m;
                    sites[k].held = held;
                }
            }
            site_patch.clear();
            loop_active = false;
            patching = false;
        }
        for (u32 s = 0; s < sites.size(); ++s) {
            std::vector<MIR_op_t> ops{MIR_new_uint_op(ctx, MIR_USE_CODE_MARKER), MIR_new_uint_op(ctx, s + 1)};
            for (u32 item = 0; item < items; ++item) if (sites[s].mask & (1u << item)) ops.push_back(R(sites[s].held[item]));
            ops.push_back(R(left));
            MIR_insert_insn_before(ctx, fi, sites[s].access, MIR_new_insn_arr(ctx, MIR_USE, ops.size(), ops.data()));
        }
        for (const auto &x : deferred) {
            place(x.label);
            if (resident) emit_stores(written, held);
            else emit_stores(x.dirty, x.held);
            if (x.to_block) {
                if (x.left_adjust) e3(MIR_ADD, R(left), R(left), I(x.left_adjust));
                jmp(x.to_block);
                continue;
            }
            if (x.stop != core::fault::none) {
                e2(MIR_MOV, M8(o_stopped), I(static_cast<i64>(x.stop)));
                e2(MIR_MOV, M32(o_fault_word), I(x.stop_word));
            }
            if (x.rep) {
                e2(MIR_MOV, M32(o_repeat_left), R(x.rep_remaining));
                e2(MIR_MOV, M32(o_repeat_pc), I(x.pc));
                e2(MIR_MOV, M32(o_repeat_opcode), I(x.rep_word));
                e2(MIR_MOV, M32(o_saved_lc), R(x.rep_saved));
            }
            if (vector_words && (x.reason != exit::next || x.keep_vector)) e2(MIR_MOV, R(ex_pc), M32(o_pc));
            else {
                if (vector_words) e2(MIR_MOV, M32(o_vector_left), I(0));
                if (x.dynamic_pc) e2(MIR_MOV, R(ex_pc), R(x.pc_reg));
                else e2(MIR_MOV, R(ex_pc), I(x.pc));
            }
            e3(MIR_ADD, R(ex_left), R(left), I(x.left_adjust));
            e2(MIR_MOV, R(ex_reason), I(static_cast<i64>(x.reason)));
            e2(MIR_MOV, R(ex_slot), I(static_cast<i64>(reinterpret_cast<uintptr_t>(x.slot))));
            if (x.table) {
                static_assert(sizeof(dispatch_slot) == 16);
                const MIR_label_t none = label();
                br(MIR_UBGE, none, R(ex_pc), I(0x2000));
                e3(MIR_LSH, R(ex_slot), R(ex_pc), I(4));
                e3(MIR_ADD, R(ex_slot), R(ex_slot), I(static_cast<i64>(reinterpret_cast<uintptr_t>(x.table->slots.data()))));
                place(none);
            }
            if (jit.census) e2(MIR_MOV, M8(o_jit_why), I(static_cast<i64>(x.why)));
            jmp(exit_label);
        }
        place(exit_label);
        e2(MIR_MOV, M32(o_pc), R(ex_pc));
        const MIR_reg_t count = op3(MIR_SUB, R(mov(M64(o_jit_base))), R(ex_left));
        e2(MIR_MOV, M64(o_instructions), R(count));
        e2(MIR_MOV, M32(o_exit), R(ex_reason));
        e2(MIR_MOV, M64(o_jit_left), R(ex_left));
        {
            const MIR_label_t back = label();
            br(MIR_BEQ, back, R(ex_slot), I(0));
            br(MIR_BLE, back, R(ex_left), I(0));
            br(MIR_BNE, back, R(mov(M8(o_pending))), I(0));
            {
                const MIR_label_t none = label();
                br(MIR_BEQ, none, R(mov(M8(o_dma_in_flight))), I(0));
                br(MIR_UBGE, back, R(count), R(mov(M64(o_dma_done_at))));
                place(none);
            }
            if (jit.census) {
                const MIR_reg_t at = mov(I(static_cast<i64>(reinterpret_cast<uintptr_t>(&jit.stats.chained))));
                const MIR_reg_t n = mov(MIR_new_mem_op(ctx, MIR_T_I64, 0, at, 0, 1));
                e3(MIR_ADD, R(n), R(n), I(1));
                e2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, 0, at, 0, 1), R(n));
            }
            const MIR_reg_t code = mov(MIR_new_mem_op(ctx, MIR_T_I64, static_cast<i64>(offsetof(dispatch_slot, code)), ex_slot, 0, 1));
            e2(MIR_MOV, M64(o_jit_entry), MIR_new_mem_op(ctx, MIR_T_I64, static_cast<i64>(offsetof(dispatch_slot, entry)), ex_slot, 0, 1));
            ap(MIR_new_insn(ctx, MIR_JRET, R(code)));
            place(back);
            ap(MIR_new_insn(ctx, MIR_JRET, R(mov(M64(o_jit_return)))));
        }
        if (fast) {
            place(landing);
            MIR_op_t mark[2]{MIR_new_uint_op(ctx, MIR_USE_CODE_MARKER), MIR_new_uint_op(ctx, 0)};
            ap(MIR_new_insn_arr(ctx, MIR_USE, 2, mark));
            const MIR_reg_t at = mov(I(static_cast<i64>(reinterpret_cast<uintptr_t>(&dsp.jit_return))));
            ap(MIR_new_insn(ctx, MIR_JRET, R(mov(MIR_new_mem_op(ctx, MIR_T_I64, 0, at, 0, 1)))));
        }
        if (resident) sync_calls();
        MIR_finish_func(ctx);
        MIR_finish_module(ctx);
        if (const char *dump = std::getenv("EMUSYNE_DSP_JIT_DUMP"); dump && (!std::strcmp(dump, "all") || std::strtoul(dump, nullptr, 16) == r.pc)) {
            std::fprintf(stderr, "[dsp-jit] region %04x key sr %06x la %x top %x: %zu nodes, %zu blocks\n", r.pc, r.key.sr_high, r.key.la, f.ext_top, f.nodes.size(), blocks.size());
            for (u32 bi = 0; bi < blocks.size(); ++bi) {
                const auto &b = blocks[bi];
                const node &h = f.nodes[b.nodes[0]];
                std::fprintf(stderr, "  block %u: pc %04x ctx %u len %zu entry %d preds %u seq %u self %d:", bi, h.pc, h.ctx, b.nodes.size(), b.entry, h.preds, h.seq_preds, static_cast<i32>(self_loop(b)));
                for (u32 i : b.nodes) std::fprintf(stderr, " %x", f.nodes[i].pc);
                std::fprintf(stderr, "\n");
            }
            std::fprintf(stderr, "[dsp-jit] region %04x MIR:\n", r.pc);
            MIR_output_item(ctx, stderr, fi);
        }
        MIR_load_module(ctx, module);
        MIR_load_external(ctx, "dsp56300_jit_read_peripheral", reinterpret_cast<void *>(&dsp56300_jit_read_peripheral));
        MIR_load_external(ctx, "dsp56300_jit_write_peripheral", reinterpret_cast<void *>(&dsp56300_jit_write_peripheral));
        MIR_load_external(ctx, "dsp56300_jit_end_loop", reinterpret_cast<void *>(&dsp56300_jit_end_loop));
        MIR_load_external(ctx, "dsp56300_jit_spin", reinterpret_cast<void *>(&dsp56300_jit_spin));
        MIR_load_external(ctx, "dsp56300_jit_push", reinterpret_cast<void *>(&dsp56300_jit_push));
        MIR_load_external(ctx, "dsp56300_jit_read_register", reinterpret_cast<void *>(&dsp56300_jit_read_register));
        MIR_load_external(ctx, "dsp56300_jit_write_register", reinterpret_cast<void *>(&dsp56300_jit_write_register));
        MIR_load_external(ctx, "dsp56300_jit_loop_step", reinterpret_cast<void *>(&dsp56300_jit_loop_step));
        MIR_load_external(ctx, "dsp56300_jit_return_step", reinterpret_cast<void *>(&dsp56300_jit_return_step));
        MIR_load_external(ctx, "dsp56300_jit_reset_peripherals", reinterpret_cast<void *>(&dsp56300_jit_reset_peripherals));
        MIR_load_external(ctx, "dsp56300_jit_pull", reinterpret_cast<void *>(&dsp56300_jit_pull));
        MIR_load_external(ctx, "dsp56300_jit_rti", reinterpret_cast<void *>(&dsp56300_jit_rti));
        MIR_load_external(ctx, "dsp56300_jit_read_data", reinterpret_cast<void *>(&dsp56300_jit_read_data));
        MIR_load_external(ctx, "dsp56300_jit_write_data", reinterpret_cast<void *>(&dsp56300_jit_write_data));
        MIR_load_external(ctx, "dsp56300_jit_read_program", reinterpret_cast<void *>(&dsp56300_jit_read_program));
        MIR_load_external(ctx, "dsp56300_jit_write_program", reinterpret_cast<void *>(&dsp56300_jit_write_program));
        FILE *gen_debug = nullptr;
        if (const char *dump = std::getenv("EMUSYNE_DSP_JIT_DUMP"), *file = std::getenv("EMUSYNE_DSP_JIT_GEN_DEBUG");
           dump && file && (!std::strcmp(dump, "all") || std::strtoul(dump, nullptr, 16) == r.pc) && (gen_debug = std::fopen(file, "a"))) {
            MIR_gen_set_debug_file(ctx, gen_debug);
            MIR_gen_set_debug_level(ctx, 2);
        }
        marker_sink sink;
        if (fast) sink.recipe.resize(sites.size()), sink.use_offset.assign(sites.size(), ~0u);
        if (fast || !r.profile.empty()) {
            fn->machine_code_marker = &note_marker;
            fn->machine_code_marker_data = &sink;
        }
        MIR_link(ctx, MIR_set_gen_interface, nullptr);
        struct release { MIR_context_t ctx; MIR_module_t module; ~release() { MIR_remove_module(ctx, module); } } released{ctx, module};
        r.code = MIR_gen(ctx, fi) ? fn->machine_code : nullptr;
        if (r.code && !r.profile.empty()) {
            for (const auto &[b, offset] : sink.blocks) if (b < r.profile.size()) r.profile[b].offset = std::min(r.profile[b].offset, offset);
            r.machine = reinterpret_cast<uintptr_t>(fn->machine_code);
            r.machine_bytes = fn->machine_code_len;
        }
        if (const char *v = std::getenv("EMUSYNE_DSP_JIT_DRIVER_DUMP"); r.code && v && *v == '1') {
            const auto *b = static_cast<const u8 *>(fn->machine_code);
            std::fprintf(stderr, "[dsp-jit] region %04x %p prologue:", r.pc, fn->machine_code);
            for (size_t k = 0; k < 48 && k < fn->machine_code_len; ++k) std::fprintf(stderr, " %02x", b[k]);
            std::fprintf(stderr, "\n");
        }
        fn->machine_code_marker = nullptr;
        fn->machine_code_marker_data = nullptr;
        if (gen_debug) {
            MIR_gen_set_debug_file(ctx, nullptr);
            std::fclose(gen_debug);
        }
        if (!r.code) return false;
        if (fast && !sites.empty()) {
            if (sink.bad || sink.landing.size() != 1) {
                static u32 shown = 0;
                if (shown++ < 8) {
                    std::fprintf(stderr, "[dsp-jit] region %04x: its unchecked accesses are not recoverable (reason %d detail %llx, %zu landings, %zu sites)", r.pc, sink.bad, static_cast<unsigned long long>(sink.detail), sink.landing.size(), sites.size());
                    if (sink.bad == 6) {
                        const u32 from = static_cast<u32>(sink.detail >> 32), to = static_cast<u32>(sink.detail);
                        const auto *code = static_cast<const u8 *>(fn->machine_code);
                        std::fprintf(stderr, ":");
                        for (u32 k = from; k < to + 8 && k < fn->machine_code_len; ++k) std::fprintf(stderr, "%s%02x", k == to ? " | " : " ", code[k]);
                    }
                    std::fprintf(stderr, "\n");
                }
                fast_failed = true;
                return false;
            }
            r.dsp = &dsp;
            r.machine = reinterpret_cast<uintptr_t>(fn->machine_code);
            r.machine_bytes = fn->machine_code_len;
            r.landing = r.machine + sink.landing[0];
            for (const pending_site &s : sites) {
                fault_site out;
                out.pc = s.pc;
                out.left_adjust = s.adjust;
                for (u32 item = 0; item < items; ++item) {
                    if (!(s.mask & (1u << item))) continue;
                    fault_site::item it;
                    if (item < item_data) {
                        it.kind = fault_site::item::accumulator;
                        it.offset = static_cast<u32>(o_acc + 8 * static_cast<i64>(item));
                    } else if (item < item_flags) {
                        it.kind = fault_site::item::word;
                        it.offset = static_cast<u32>(item_offset(item));
                    } else if (item == item_flags + flag_u) continue;
                    else if (item == item_flags + flag_e) it.kind = fault_site::item::eu;
                    else {
                        it.kind = fault_site::item::flag;
                        it.bit = static_cast<u8>(item - item_flags);
                    }
                    out.items.push_back(it);
                }
                r.sites.push_back(std::move(out));
            }
            r.points = std::move(sink.points);
            std::sort(r.points.begin(), r.points.end(), [](const fault_point &a, const fault_point &b) { return a.offset < b.offset; });
        }
        return true;
    }
    struct marker_sink {
        std::vector<std::vector<location>> recipe;
        std::vector<u32> use_offset;
        std::vector<fault_point> points;
        std::vector<u32> landing;
        std::vector<std::pair<u32, u32>> blocks;
        i32 bad{};
        u64 detail{};
    };
    static void note_marker(void *data, uint64_t id, size_t offset, MIR_reg_t, MIR_insn_t insn) {
        auto &s = *static_cast<marker_sink *>(data);
        if (id >= block_marker) {
            s.blocks.push_back({static_cast<u32>(id - block_marker), static_cast<u32>(offset)});
            return;
        }
        if (!id) {
            s.landing.push_back(static_cast<u32>(offset));
            return;
        }
        const size_t site = id - 1;
        if (insn && insn->code == MIR_USE) {
            if (site >= s.recipe.size()) {
                s.bad = 1;
                return;
            }
            std::vector<location> at;
            for (size_t n = 2; n < insn->nops; ++n) {
                const MIR_op_t &op = insn->ops[n];
                location l;
                if (op.mode == MIR_OP_VAR || op.mode == MIR_OP_REG) {
                    const MIR_reg_t h = op.mode == MIR_OP_VAR ? op.u.var : op.u.reg;
                    if (h > 15) {
                        s.bad = 2;
                        s.detail = h;
                        return;
                    }
                    l.kind = location::reg;
                    l.base = static_cast<u8>(h);
                } else if (op.mode == MIR_OP_VAR_MEM) {
                    if (op.u.var_mem.base > 15 || op.u.var_mem.index != MIR_NON_VAR) {
                        s.bad = 3;
                        return;
                    }
                    l.base = static_cast<u8>(op.u.var_mem.base);
                    l.value = static_cast<u64>(op.u.var_mem.disp);
                    switch (op.u.var_mem.type) {
                        case MIR_T_I32: case MIR_T_U32: l.kind = location::stack32; break;
                        case MIR_T_I64: case MIR_T_U64: l.kind = location::stack64; break;
                        default: s.bad = 4; s.detail = op.u.var_mem.type; return;
                    }
                } else if (op.mode == MIR_OP_INT || op.mode == MIR_OP_UINT) {
                    l.kind = location::constant;
                    l.value = op.mode == MIR_OP_INT ? static_cast<u64>(op.u.i) : op.u.u;
                } else {
                    s.bad = 5;
                    s.detail = op.mode;
                    return;
                }
                at.push_back(l);
            }
            s.recipe[site] = std::move(at);
            s.use_offset[site] = static_cast<u32>(offset);
            return;
        }
        constexpr u32 max_gap = 48;
        if (site >= s.recipe.size() || s.use_offset[site] == ~0u || static_cast<u32>(offset) < s.use_offset[site] || static_cast<u32>(offset) - s.use_offset[site] > max_gap) {
            s.bad = 6;
            s.detail = (static_cast<u64>(site < s.recipe.size() ? s.use_offset[site] : 0) << 32) | offset;
            return;
        }
        s.points.push_back({static_cast<u32>(offset), static_cast<u32>(site), s.recipe[site]});
        s.use_offset[site] = ~0u;
    }
};
}

namespace {
void build_driver(core &dsp, state &jit) {
    MIR_context_t ctx = jit.ctx;
    const auto R = [&](MIR_reg_t r) { return MIR_new_reg_op(ctx, r); };
    const auto field = [&](MIR_reg_t base, const void *p) {
        return MIR_new_mem_op(ctx, MIR_T_I64, static_cast<i64>(static_cast<const char *>(p) - reinterpret_cast<const char *>(&dsp)), base, 0, 1);
    };
    const MIR_op_t core_address = MIR_new_int_op(ctx, static_cast<i64>(reinterpret_cast<uintptr_t>(&dsp)));
    MIR_module_t module = MIR_new_module(ctx, "dspdrv");
    const auto ap = [&](MIR_item_t f, MIR_insn_t i) { MIR_append_insn(ctx, f, i); };
    MIR_item_t nothing_proto = MIR_new_proto(ctx, "dsp_nothing_p", 0, nullptr, 0);
    MIR_item_t nothing = MIR_new_import(ctx, "dsp56300_jit_driver_frame");
    MIR_type_t ret = MIR_T_I64;
    MIR_item_t fi = MIR_new_func(ctx, "dsp_drive", 1, &ret, 4, MIR_T_P, "dsp", MIR_T_I64, "budget", MIR_T_P, "code", MIR_T_I64, "entry");
    MIR_func_t fn = fi->u.func;
    const MIR_reg_t d = MIR_reg(ctx, "dsp", fn), budget = MIR_reg(ctx, "budget", fn), code = MIR_reg(ctx, "code", fn),
                    entry = MIR_reg(ctx, "entry", fn);
    const MIR_reg_t to = MIR_new_func_reg(ctx, fn, MIR_T_I64, "to"), c = MIR_new_func_reg(ctx, fn, MIR_T_I64, "c"),
                    left = MIR_new_func_reg(ctx, fn, MIR_T_I64, "left"), total = MIR_new_func_reg(ctx, fn, MIR_T_I64, "total");
    const MIR_label_t back = MIR_new_label(ctx), framed = MIR_new_label(ctx);
    ap(fi, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, framed), R(entry), MIR_new_int_op(ctx, -2)));
    ap(fi, MIR_new_call_insn(ctx, 2, MIR_new_ref_op(ctx, nothing_proto), MIR_new_ref_op(ctx, nothing)));
    ap(fi, framed);
    ap(fi, MIR_new_insn(ctx, MIR_MOV, field(d, &dsp.jit_budget), R(budget)));
    ap(fi, MIR_new_insn(ctx, MIR_MOV, field(d, &dsp.jit_left), R(budget)));
    ap(fi, MIR_new_insn(ctx, MIR_MOV, field(d, &dsp.jit_entry), R(entry)));
    ap(fi, MIR_new_insn(ctx, MIR_LADDR, R(to), MIR_new_label_op(ctx, back)));
    ap(fi, MIR_new_insn(ctx, MIR_MOV, field(d, &dsp.jit_return), R(to)));
    ap(fi, MIR_new_insn(ctx, MIR_JMPI, R(code)));
    ap(fi, back);
    ap(fi, MIR_new_insn(ctx, MIR_MOV, R(c), core_address));
    ap(fi, MIR_new_insn(ctx, MIR_MOV, R(left), field(c, &dsp.jit_left)));
    ap(fi, MIR_new_insn(ctx, MIR_MOV, R(total), field(c, &dsp.jit_budget)));
    ap(fi, MIR_new_insn(ctx, MIR_SUB, R(total), R(total), R(left)));
    ap(fi, MIR_new_ret_insn(ctx, 1, R(total)));
    MIR_finish_func(ctx);
    MIR_item_t si = MIR_new_func(ctx, "dsp_return", 0, nullptr, 0);
    const MIR_reg_t sc = MIR_new_func_reg(ctx, si->u.func, MIR_T_I64, "c"), st = MIR_new_func_reg(ctx, si->u.func, MIR_T_I64, "to");
    ap(si, MIR_new_insn(ctx, MIR_MOV, R(sc), core_address));
    ap(si, MIR_new_insn(ctx, MIR_MOV, R(st), field(sc, &dsp.jit_return)));
    ap(si, MIR_new_insn(ctx, MIR_JRET, R(st)));
    MIR_finish_func(ctx);
    MIR_finish_module(ctx);
    MIR_load_module(ctx, module);
    MIR_load_external(ctx, "dsp56300_jit_driver_frame", reinterpret_cast<void *>(&dsp56300_jit_driver_frame));
    MIR_link(ctx, MIR_set_gen_interface, nullptr);
    jit.drive = reinterpret_cast<drive_code>(MIR_gen(ctx, fi));
    MIR_gen(ctx, si);
    jit.return_stub = si->u.func->machine_code;
    if (const char *v = std::getenv("EMUSYNE_DSP_JIT_DRIVER_DUMP"); v && *v == '1') {
        const auto *b = static_cast<const u8 *>(fn->machine_code);
        std::fprintf(stderr, "[dsp-jit] driver %p (%zu bytes):", fn->machine_code, static_cast<size_t>(fn->machine_code_len));
        for (size_t k = 0; k < fn->machine_code_len; ++k) std::fprintf(stderr, " %02x", b[k]);
        std::fprintf(stderr, "\n");
    }
}
}

struct background {
    struct job { request q; std::unique_ptr<compile_input> input; u64 revision{}; bool guest_code{}; };
    spin_lock lock;
    std::deque<job> jobs;
    std::vector<finished> done;
    std::atomic<bool> stop{};
    std::atomic<u32> queued{};
    std::atomic<i32> prepared{};
    core &dsp;
    state &jit;
    std::array<MIR_context_t, 2> ctx{};
    std::array<u32, 2> names{};
    std::thread thread;
    background(core &d, state &j) : dsp(d), jit(j), thread([this] { run(); }) {
        while (!prepared.load(std::memory_order_acquire)) std::this_thread::yield();
    }

    ~background() {
        stop = true;
        thread.join();
        for (auto c : ctx) if (c) {
            MIR_gen_finish(c);
            MIR_finish(c);
        }
    }

    MIR_context_t context(bool guest_code) {
        auto &c = ctx[guest_code];
        if (!c) {
            c = MIR_init2(nullptr, guest_code ? jsm::mir_code::allocator() : nullptr);
            MIR_gen_init(c);
            MIR_gen_set_optimize_level(c, 2);
        }
        return c;
    }

    void run() {
        const auto prepare = jsm::mir_code::prepare_compiler_thread;
        const bool ok = !prepare || prepare();
        prepared.store(ok ? 1 : -1, std::memory_order_release);
        if (!ok) return;
        while (!stop) {
            if (!queued.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            job j;
            {
                std::lock_guard held(lock);
                if (jobs.empty()) continue;
                j = std::move(jobs.front());
                jobs.pop_front();
                queued.fetch_sub(1, std::memory_order_relaxed);
            }
            const auto start = std::chrono::steady_clock::now();
            core::program_view = &j.input->program;
            finished out;
            out.q = j.q;
            out.revision = j.revision;
            out.r = compile(dsp, jit, j.q, {context(j.guest_code), &names[j.guest_code]}, j.input->window, out.fell_back);
            core::program_view = nullptr;
            out.ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
            std::lock_guard held(lock);
            done.push_back(std::move(out));
        }
    }
};
void start_background(core &dsp, state &jit) {
    if (!jit.async || jit.worker) return;
    jit.worker = std::make_unique<background>(dsp, jit);
    if (jit.worker->prepared.load(std::memory_order_acquire) < 0) {
        std::fprintf(stderr, "[dsp-jit] the host cannot prepare a background compiler thread: code compiles where it is first met\n");
        jit.worker.reset();
        jit.async = false;
    }
}

void submit(core &dsp, state &jit, const request &q) {
    prepare_context(dsp, jit);
    auto input = std::make_unique<compile_input>();
    input->program = dsp.program;
    input->window = window_ready(dsp);
    std::lock_guard held(jit.worker->lock);
    jit.worker->jobs.push_back({q, std::move(input), dsp.program_revision, !jsm::mir_code::host_thread});
    jit.worker->queued.fetch_add(1, std::memory_order_release);
}

std::vector<finished> take_finished(state &jit) {
    std::vector<finished> out;
    if (!jit.worker) return out;
    std::lock_guard held(jit.worker->lock);
    out.swap(jit.worker->done);
    return out;
}

state::state() = default;
state::~state() {
    worker.reset();
    if (ctx) {
        MIR_gen_finish(ctx);
        MIR_finish(ctx);
    }
}

bool flush_if_full(core &dsp, state &jit) {
    constexpr u32 max_modules = 1024, max_tables = 128;
    if (jit.worker || (jit.names < max_modules && jit.tables.size() < max_tables)) return false;
    static bool told;
    if (!told) {
        told = true;
        std::fprintf(stderr, "[dsp-jit] the %s's compiled code filled (%u regions, %zu dispatch tables): dropped, compiling afresh "
                            "(each time it fills again, counted)\n", dsp.model == kind::general ? "GP" : "EP", jit.names, jit.tables.size());
    }
    ++jit.stats.flushes;
    jit.regions.clear();
    jit.tables.clear();
    for (auto &list : jit.at) list.clear();
    jit.last.fill(nullptr);
    for (auto &list : jit.failed) list.clear();
    jit.checked_revision = ~0ull;
    if (jit.ctx) {
        MIR_gen_finish(jit.ctx);
        MIR_finish(jit.ctx);
        jit.ctx = nullptr;
    }
    jit.names = 0;
    jit.drive = nullptr;
    jit.return_stub = nullptr;
    dsp.jit_code.reset();
    return true;
}

void prepare_context(core &dsp, state &jit) {
    if (jit.ctx) return;
    jit.ctx = MIR_init2(nullptr, jsm::mir_code::allocator_for_this_thread());
    MIR_gen_init(jit.ctx);
    MIR_gen_set_optimize_level(jit.ctx, 2);
    build_driver(dsp, jit);
}

u64 hash_words(const core &dsp, const std::vector<u32> &words) {
    u64 h = 1469598103934665603ull;
    for (u32 a : words) {
        u32 w = 0;
        dsp.read_program(a, w);
        h ^= a;
        h *= 1099511628211ull;
        h ^= w;
        h *= 1099511628211ull;
    }
    return h;
}

std::unique_ptr<region> compile(core &dsp, state &jit, const request &q, compile_space space, bool window, bool &fell_back) {
    fell_back = false;
    former f(dsp, q);
    if (!f.run()) return nullptr;
    auto r = std::make_unique<region>();
    r->pc = q.pc;
    r->key = q.key;
    std::set<u32> words;
    for (const auto &n : f.nodes) {
        words.insert(n.pc);
        for (u32 k = 1; k < n.ins.words; ++k) words.insert((n.pc + k) & 0xffffff);
    }
    r->words.assign(words.begin(), words.end());
    r->hash = hash_words(dsp, r->words);
    r->instructions = static_cast<u32>(f.nodes.size());
    emitter e(dsp, jit, space, window, *r, f);
    if (!e.generate()) {
        if (!e.fast_failed) return nullptr;
        fell_back = true;
        r->sites.clear();
        r->points.clear();
        r->entries.clear();
        former again(dsp, q);
        if (!again.run()) return nullptr;
        emitter checked(dsp, jit, space, window, *r, again);
        checked.allow_fast = false;
        if (!checked.generate()) return nullptr;
        r->blocks = static_cast<u32>(checked.blocks.size());
        return r;
    }
    r->blocks = static_cast<u32>(e.blocks.size());
    return r;
}
}
