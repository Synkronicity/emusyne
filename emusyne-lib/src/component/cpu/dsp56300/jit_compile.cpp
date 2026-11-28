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
    former(core &owner, const request &wanted) : dsp(owner), req(wanted) {
        context start;
        start.mode = wanted.key.sr_high & ~(sr_lf | sr_fv);
        contexts.push_back(start);
        ext_lf = wanted.key.sr_high & sr_lf;
        ext_fv = wanted.key.sr_high & sr_fv;
        ext_la = wanted.key.la;
        ext_top = wanted.loop_top;
    }

    u32 intern(const context &value) {
        for (u32 i = 0; i < contexts.size(); ++i) if (contexts[i] == value) return i;
        contexts.push_back(value);
        return static_cast<u32>(contexts.size() - 1);
    }

    const frame *loop_of(u32 context_index) const {
        const auto &fr = contexts[context_index].frames;
        for (auto it = fr.rbegin(); it != fr.rend(); ++it) if (!it->call) return &*it;
        return nullptr;
    }

    bool top_loop(u32 context_index) const { return !contexts[context_index].frames.empty() && !contexts[context_index].frames.back().call; }
    bool top_call(u32 context_index) const { return !contexts[context_index].frames.empty() && contexts[context_index].frames.back().call; }
    u32 count(u32 context_index, bool calls) const {
        u32 k = 0;
        for (const frame &x : contexts[context_index].frames) k += x.call == calls;
        return k;
    }

    bool in_loop(u32 context_index) const { return loop_of(context_index) || ext_lf; }
    u32 la_of(u32 context_index) const {
        const frame *loop = loop_of(context_index);
        return loop ? loop->last : ext_la;
    }

    // `next_pc` is the word after the active loop's LA.
    bool past_loop(u32 context_index, u32 next_pc) const { return in_loop(context_index) && next_pc == ((la_of(context_index) + 1) & 0xffffff); }

    u32 sr_high(u32 context_index) const {
        const u32 mode = contexts[context_index].mode;
        const frame *loop = loop_of(context_index);
        if (!loop) return mode | (req.key.sr_high & (sr_lf | sr_fv));
        return mode | sr_lf | (loop->forever ? sr_fv : 0);
    }

    u32 pop(u32 context_index) {
        context x = contexts[context_index];
        x.frames.pop_back();
        return intern(x);
    }

    i32 find(u32 pc, u32 context_index) {
        pc &= 0xffffff;
        if (auto it = at.find({pc, context_index}); it != at.end()) return static_cast<i32>(it->second);
        if (nodes.size() >= max_nodes || pc >= 0x1d19) return -1;
        if (req.vector && !nodes.empty()) return -1;
        u32 word;
        if (!dsp.read_program(pc, word)) return -1;
        node n;
        n.pc = pc;
        n.ctx = context_index;
        n.word = word;
        nodes.push_back(n);
        const u32 index = static_cast<u32>(nodes.size() - 1);
        at[{pc, context_index}] = index;
        work.push_back(index);
        return static_cast<i32>(index);
    }

    void edge(node &from, i32 to) { if (to >= 0) from.succ.push_back(static_cast<u32>(to)); }
    void fall_through(u32 index) {
        node &n = nodes[index];
        if (n.ctx_after == dynamic_context) return;
        const u32 next_pc = (n.pc + n.ins.words) & 0xffffff, c = n.ctx_after;
        if (past_loop(c, next_pc)) {
            if (top_call(c)) return;
            if (contexts[c].frames.empty()) {
                if (ext_top) edge(nodes[index], find(ext_top, c));
                return;
            }
            const frame loop = contexts[c].frames.back();
            edge(nodes[index], find(loop.top, c));
            if (!loop.forever) {
                const u32 p = pop(c);
                edge(nodes[index], find(loop.last + 1, p));
            }
            return;
        }
        edge(nodes[index], find(next_pc, c));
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
        const u32 pc = n.pc, next_pc = (pc + ins.words) & 0xffffff;
        const auto target = [&](bool relative) { return (relative ? pc + ins.target : ins.target) & 0xffffff; };
        switch (ins.kind) {
            case op::do_loop: {
                const u32 last = target(ins.flags & 1);
                // DO SSH: the count's read pulls the entry the DO just pushed.
                const bool from_ssh = ins.at.mode == operand::reg && ins.at.value == r_ssh;
                if (last < next_pc || count(n.ctx, false) >= max_depth || from_ssh) {
                    n.leaves_after = true;
                    return;
                }
                context body = contexts[n.ctx];
                body.frames.push_back({next_pc, last, static_cast<bool>(ins.a), false});
                const u32 inside = intern(body);
                nodes[index].ctx_after = inside;
                // A zero count skips the body, but in SC mode: 65536 passes, as LC counts in 16 bits.
                const bool zero_skips = !ins.a && !(sr_high(n.ctx) & sr_sc);
                const bool immediate = ins.at.mode == operand::immediate;
                const bool may_skip = zero_skips && !(immediate && (ins.at.value & 0xffffff));
                const bool may_run = !zero_skips || !(immediate && !(ins.at.value & 0xffffff));
                if (may_run) edge(nodes[index], find(next_pc, inside));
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
                const frame loop = contexts[n.ctx].frames.back();
                if (next_pc != ((loop.last + 1) & 0xffffff)) edge(nodes[index], find(loop.last + 1, pop(n.ctx)));
                fall_through(index);
                nodes[index].sequential = false;
                return;
            }
            case op::rts:
                // An RTS at LA steps the loop as it returns (leave_for): no in-line return.
                if (top_call(n.ctx) && contexts[n.ctx].frames.back().top != next_pc && !past_loop(n.ctx, next_pc)) {
                    const u32 back = contexts[n.ctx].frames.back().top, outer = pop(n.ctx);
                    nodes[index].return_pc = back;
                    nodes[index].return_ctx = outer;
                    edge(nodes[index], find(back, outer));
                }
                return;
            case op::rti:
                return;
            case op::jump: case op::branch:
                if (is_call(ins) && !ins.a && follow_calls() && !req.vector && !(req.key.omr_bits & (1u << 20)) && !past_loop(n.ctx, next_pc) &&
                   count(n.ctx, true) < max_calls && target(ins.kind == op::branch) != next_pc) {
                    context callee = contexts[n.ctx];
                    callee.frames.push_back({next_pc, 0, false, true});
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
                    // From LA the jump steps the loop first, which may end it: the target is reached through an exit.
                    const u32 to = target(ins.kind == op::branch);
                    if (to != next_pc && !past_loop(n.ctx, next_pc)) edge(nodes[index], find(to, n.ctx));
                    if (ins.condition < 16 || to == next_pc) { fall_through(index); }
                    nodes[index].sequential = nodes[index].succ.size() == 1 && to == next_pc && nodes[index].sequential;
                }
                return;
            case op::bit_branch: {
                if (is_call(ins)) {
                    fall_through(index);
                    nodes[index].sequential = false;
                    return;
                }
                const u32 to = target(ins.flags & 4);
                if (to != next_pc && !past_loop(n.ctx, next_pc)) edge(nodes[index], find(to, n.ctx));
                fall_through(index);
                nodes[index].sequential = nodes[index].succ.size() == 1 && to == next_pc && nodes[index].sequential;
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
    region &compiled;
    former &flow;
    MIR_context_t ctx;
    MIR_item_t func_item{};
    MIR_func_t func{};
    MIR_reg_t p_dsp{}, p_budget{}, p_entry{}, left{}, base{}, i0{};
    MIR_reg_t ex_pc{}, ex_left{}, ex_reason{}, ex_slot{};
    MIR_label_t exit_label{};
    u32 temps{};
    MIR_item_t proto_read{}, proto_write{}, proto_end{}, proto_spin{}, proto_push{}, proto_rreg{}, proto_wreg{}, proto_step{},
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
    // DOs compiled where no interpreter exit may guard their pushes (inside a REP, a fast interrupt's words or
    // checked code): theirs can carry P past 15, so their loop's end may not take P >= 2 for granted.
    std::vector<std::pair<u32, u32>> unguarded_loops;
    [[nodiscard]] bool loop_guarded(const frame &l) const {
        return std::find(unguarded_loops.begin(), unguarded_loops.end(), std::pair<u32, u32>{l.top, l.last}) == unguarded_loops.end();
    }
    [[nodiscard]] bool top_loop_guarded(u32 context_index) const {
        return flow.top_loop(context_index) && loop_guarded(flow.contexts[context_index].frames.back());
    }
    struct loop_exit_point { MIR_insn_t after{}; u32 stored{}; };
    std::vector<loop_exit_point> loop_exits;
    void loop_exit_stores() {
        const u32 held_items = held_mask();
        emit_stores(held_items, held);
        if (loop_active && !loop_broken) loop_exits.push_back({DLIST_TAIL(MIR_insn_t, func->insns), held_items});
    }

    void patch_loop_exits(u32 held_items) {
        for (const auto &p : loop_exits) {
            const u32 extra = held_items & ~p.stored;
            if (!extra) continue;
            MIR_insn_t at = p.after;
            for (MIR_insn_t i : store_insns(extra, held)) {
                MIR_insert_insn_after(ctx, func_item, at, i);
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
    emitter(core &owner, state &jit_state, compile_space compile, bool window, region &target_region, former &region_flow)
        : dsp(owner), jit(jit_state), compiled(target_region), flow(region_flow), ctx(compile.ctx), space(compile), window_ok(window) {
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
        vector_words = region_flow.req.vector;
    }

    MIR_op_t reg_op(MIR_reg_t v) { return MIR_new_reg_op(ctx, v); }
    MIR_op_t int_op(i64 v) { return MIR_new_int_op(ctx, v); }
    MIR_op_t mem32(i64 disp, MIR_reg_t index = 0, u8 scale = 1) { return MIR_new_mem_op(ctx, MIR_T_U32, disp, p_dsp, index, scale); }
    MIR_op_t mem64(i64 disp) { return MIR_new_mem_op(ctx, MIR_T_I64, disp, p_dsp, 0, 1); }
    MIR_op_t mem8(i64 disp) { return MIR_new_mem_op(ctx, MIR_T_U8, disp, p_dsp, 0, 1); }
    MIR_op_t label_op(MIR_label_t l) { return MIR_new_label_op(ctx, l); }
    void append(MIR_insn_t i) { MIR_append_insn(ctx, func_item, i); }
    void emit(MIR_insn_code_t c, MIR_op_t a, MIR_op_t b) { append(MIR_new_insn(ctx, c, a, b)); }
    void emit(MIR_insn_code_t c, MIR_op_t a, MIR_op_t b, MIR_op_t d) { append(MIR_new_insn(ctx, c, a, b, d)); }
    MIR_reg_t temp() {
        char n[16];
        std::snprintf(n, sizeof n, "t%u", temps++);
        return MIR_new_func_reg(ctx, func, MIR_T_I64, n);
    }

    MIR_reg_t named(const char *s) { return MIR_new_func_reg(ctx, func, MIR_T_I64, s); }
    MIR_label_t label() { return MIR_new_label(ctx); }
    void place(MIR_label_t l) { append(l); }
    void jmp(MIR_label_t l) { append(MIR_new_insn(ctx, MIR_JMP, label_op(l))); }
    void branch(MIR_insn_code_t c, MIR_label_t l, MIR_op_t a, MIR_op_t b) { append(MIR_new_insn(ctx, c, label_op(l), a, b)); }
    void branch_if_zero(MIR_label_t l, MIR_op_t a) { append(MIR_new_insn(ctx, MIR_BF, label_op(l), a)); }
    MIR_reg_t compute(MIR_insn_code_t c, MIR_op_t a, MIR_op_t b) {
        const MIR_reg_t result = temp();
        emit(c, reg_op(result), a, b);
        return result;
    }

    MIR_reg_t mov(MIR_op_t a) {
        const MIR_reg_t result = temp();
        emit(MIR_MOV, reg_op(result), a);
        return result;
    }

    MIR_reg_t sext(MIR_op_t v, u32 width) {
        const MIR_reg_t result = compute(MIR_LSH, v, int_op(64 - width));
        emit(MIR_RSH, reg_op(result), reg_op(result), int_op(64 - width));
        return result;
    }

    const mode &key() const { return compiled.key; }
    u32 sr_mode() const { return cur ? flow.sr_high(cur->ctx) : compiled.key.sr_high; }
    bool saturation_mode() const { return sr_mode() & sr_sm; }
    bool rounding_mode() const { return sr_mode() & sr_rm; }
    bool double_precision_mode() const { return sr_mode() & sr_dm; }
    bool sixteen() const { return sr_mode() & sr_sa; }
    // Sixteen-bit Compatibility mode (SR.SC): the AGU and the program controller's registers move
    // 16 bits, addresses and loop counts included.
    bool compat() const { return sr_mode() & sr_sc; }
    u32 address_mask() const { return compat() ? 0xffff : 0xffffff; }
    // LC as the loop step tests it: its low 16 bits in SC mode.
    MIR_op_t loop_count(MIR_reg_t lc) { return compat() ? reg_op(compute(MIR_AND, reg_op(lc), int_op(0xffff))) : reg_op(lc); }
    bool agu(u32 rn) const { return agu_mode(key().m[rn & 7]); }

    std::vector<MIR_insn_t> load_insns(u32 item, MIR_reg_t v) {
        std::vector<MIR_insn_t> out;
        if (item < item_data) {
            out.push_back(MIR_new_insn(ctx, MIR_MOV, reg_op(v), mem64(o_acc + 8 * static_cast<i64>(item))));
            out.push_back(MIR_new_insn(ctx, MIR_LSH, reg_op(v), reg_op(v), int_op(8)));
            out.push_back(MIR_new_insn(ctx, MIR_RSH, reg_op(v), reg_op(v), int_op(8)));
        } else if (item == item_flags + flag_e) {
            const MIR_reg_t u = temp();
            out.push_back(MIR_new_insn(ctx, MIR_URSH, reg_op(v), reg_op(sr_word), int_op(flag_u)));
            out.push_back(MIR_new_insn(ctx, MIR_AND, reg_op(u), reg_op(v), int_op(1)));
            out.push_back(MIR_new_insn(ctx, MIR_XOR, reg_op(u), reg_op(u), int_op(1)));
            out.push_back(MIR_new_insn(ctx, MIR_AND, reg_op(v), reg_op(v), int_op(2)));
            out.push_back(MIR_new_insn(ctx, MIR_LSH, reg_op(v), reg_op(v), int_op(1)));
            out.push_back(MIR_new_insn(ctx, MIR_OR, reg_op(v), reg_op(v), reg_op(u)));
        } else if (item >= item_flags) {
            out.push_back(MIR_new_insn(ctx, MIR_MOV, reg_op(v), reg_op(sr_word)));
            if (item > item_flags) out.push_back(MIR_new_insn(ctx, MIR_URSH, reg_op(v), reg_op(v), int_op(item - item_flags)));
            out.push_back(MIR_new_insn(ctx, MIR_AND, reg_op(v), reg_op(v), int_op(1)));
        } else out.push_back(MIR_new_insn(ctx, MIR_MOV, reg_op(v), mem32(item_offset(item))));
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
        stage_point = DLIST_TAIL(MIR_insn_t, func->insns);
    }

    std::array<MIR_reg_t, items> view() const {
        auto v = held;
        for (u32 i = 0; i < items; ++i) if (staged_mask & (1u << i)) v[i] = staged[i];
        return v;
    }

    void commit() {
        for (u32 i = 0; i < items; ++i) if (staged_mask & (1u << i)) emit(MIR_MOV, reg_op(held[i]), reg_op(staged[i]));
        staged_mask = 0;
        staging = false;
    }

    MIR_reg_t get(u32 item) {
        if (staged_mask & (1u << item)) return staged[item];
        if (!held[item]) {
            const MIR_reg_t v = temp();
            held[item] = v;
            MIR_insn_t &at = resident ? entry_point : point;
            const MIR_insn_t was = at;
            if (item >= item_flags && !sr_word) {
                sr_word = temp();
                const MIR_insn_t read = MIR_new_insn(ctx, MIR_MOV, reg_op(sr_word), mem32(o_sr));
                MIR_insert_insn_after(ctx, func_item, at, read);
                at = read;
            }
            for (MIR_insn_t i : load_insns(item, v)) {
                MIR_insert_insn_after(ctx, func_item, at, i);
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
        staged[item] = temp();
        staged_mask |= 1u << item;
        MIR_insn_t &at = restarted ? point : stage_point;
        const MIR_insn_t init = MIR_new_insn(ctx, MIR_MOV, reg_op(staged[item]), reg_op(v));
        MIR_insert_insn_after(ctx, func_item, at, init);
        at = init;
        return staged[item];
    }

    std::vector<MIR_insn_t> store_insns(u32 mask, const std::array<MIR_reg_t, items> &regs) {
        std::vector<MIR_insn_t> out;
        for (u32 item = 0; item < item_flags; ++item) {
            if (!(mask & (1u << item))) continue;
            if (item < item_data) {
                const MIR_reg_t v = temp();
                out.push_back(MIR_new_insn(ctx, MIR_AND, reg_op(v), reg_op(regs[item]), int_op(mask56)));
                out.push_back(MIR_new_insn(ctx, MIR_MOV, mem64(o_acc + 8 * static_cast<i64>(item)), reg_op(v)));
            } else out.push_back(MIR_new_insn(ctx, MIR_MOV, mem32(item_offset(item)), reg_op(regs[item])));
        }
        const u32 flags = sr_flags(mask);
        if (flags) {
            const MIR_reg_t s = temp();
            out.push_back(MIR_new_insn(ctx, MIR_MOV, reg_op(s), mem32(o_sr)));
            out.push_back(MIR_new_insn(ctx, MIR_AND, reg_op(s), reg_op(s), int_op(~static_cast<i64>(flags))));
            for (u32 k = 0; k < 8; ++k) {
                if (!(flags & (1u << k)) || k == flag_u) continue;
                if (!k) {
                    out.push_back(MIR_new_insn(ctx, MIR_OR, reg_op(s), reg_op(s), reg_op(regs[item_flags])));
                    continue;
                }
                if (k == flag_e) {
                    const MIR_reg_t b = temp();
                    for (MIR_insn_t i : eu_bits(regs[item_flags + flag_e], b)) out.push_back(i);
                    out.push_back(MIR_new_insn(ctx, MIR_OR, reg_op(s), reg_op(s), reg_op(b)));
                    continue;
                }
                const MIR_reg_t b = temp();
                out.push_back(MIR_new_insn(ctx, MIR_LSH, reg_op(b), reg_op(regs[item_flags + k]), int_op(k)));
                out.push_back(MIR_new_insn(ctx, MIR_OR, reg_op(s), reg_op(s), reg_op(b)));
            }
            out.push_back(MIR_new_insn(ctx, MIR_MOV, mem32(o_sr), reg_op(s)));
        }
        return out;
    }

    void sync_calls() {
        std::vector<MIR_insn_t> calls;
        for (MIR_insn_t i = DLIST_HEAD(MIR_insn_t, func->insns); i; i = DLIST_NEXT(MIR_insn_t, i)) if (i->code == MIR_CALL) calls.push_back(i);
        for (MIR_insn_t call : calls) {
            for (MIR_insn_t s : store_insns(written, held)) MIR_insert_insn_before(ctx, func_item, call, s);
            MIR_insn_t after = call;
            if (sr_word) {
                const MIR_insn_t read = MIR_new_insn(ctx, MIR_MOV, reg_op(sr_word), mem32(o_sr));
                MIR_insert_insn_after(ctx, func_item, after, read);
                after = read;
            }
            for (u32 item = 0; item < items; ++item) {
                if (!held[item]) continue;
                for (MIR_insn_t l : load_insns(item, held[item])) {
                    MIR_insert_insn_after(ctx, func_item, after, l);
                    after = l;
                }
            }
        }
    }

    MIR_reg_t current_sr() {
        if (!resident) {
            flush_flags();
            return mov(mem32(o_sr));
        }
        const MIR_reg_t s = compute(MIR_AND, reg_op(mov(mem32(o_sr))), int_op(~static_cast<i64>(0xff)));
        emit(MIR_OR, reg_op(s), reg_op(s), reg_op(get_flag(0)));
        for (u32 k = 1; k < 8; ++k) {
            if (k == flag_u) continue;
            const MIR_reg_t b = temp();
            if (k == flag_e) for (MIR_insn_t i : eu_bits(get_flag(flag_e), b)) append(i);
            else emit(MIR_LSH, reg_op(b), reg_op(get_flag(k)), int_op(k));
            emit(MIR_OR, reg_op(s), reg_op(s), reg_op(b));
        }
        return s;
    }

    void emit_stores(u32 mask, const std::array<MIR_reg_t, items> &regs) {
        for (u32 item = 0; item < item_flags; ++item) {
            if (!(mask & (1u << item))) continue;
            if (item < item_data) {
                const MIR_reg_t v = compute(MIR_AND, reg_op(regs[item]), int_op(mask56));
                emit(MIR_MOV, mem64(o_acc + 8 * static_cast<i64>(item)), reg_op(v));
            } else emit(MIR_MOV, mem32(item_offset(item)), reg_op(regs[item]));
        }
        const u32 flags = sr_flags(mask);
        if (flags) {
            const MIR_reg_t s = mov(mem32(o_sr));
            emit(MIR_AND, reg_op(s), reg_op(s), int_op(~static_cast<i64>(flags)));
            for (u32 k = 0; k < 8; ++k) {
                if (!(flags & (1u << k)) || k == flag_u) continue;
                if (!k) {
                    emit(MIR_OR, reg_op(s), reg_op(s), reg_op(regs[item_flags]));
                    continue;
                }
                const MIR_reg_t b = temp();
                if (k == flag_e) for (MIR_insn_t i : eu_bits(regs[item_flags + flag_e], b)) append(i);
                else emit(MIR_LSH, reg_op(b), reg_op(regs[item_flags + k]), int_op(k));
                emit(MIR_OR, reg_op(s), reg_op(s), reg_op(b));
            }
            emit(MIR_MOV, mem32(o_sr), reg_op(s));
        }
    }

    void flush() {
        if (!resident) emit_stores(dirty, view());
        dirty = 0;
    }

    void flush_flags() {
        if (loop_active && !loop_broken) {
            for (u32 k = 0; k < 8; ++k) if (k != flag_u) get_flag(k);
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

    MIR_reg_t get_acc(u32 accumulator) { return get(accumulator & 1); }
    MIR_reg_t put_acc(u32 accumulator) { return put(accumulator & 1); }
    MIR_reg_t get_data(u32 i) { return get(item_data + i); }
    MIR_reg_t put_data(u32 i) { return put(item_data + i); }
    MIR_reg_t get_r(u32 i) { return get(item_r + (i & 7)); }
    MIR_reg_t put_r(u32 i) { return put(item_r + (i & 7)); }
    MIR_reg_t get_n(u32 i) { return get(item_n + (i & 7)); }
    MIR_reg_t put_n(u32 i) { return put(item_n + (i & 7)); }
    MIR_reg_t get_flag(u32 k) { return get(item_flags + k); }
    MIR_reg_t put_flag(u32 k) { return put(item_flags + k); }
    MIR_reg_t flag_E(MIR_reg_t s) {
        const MIR_reg_t e = compute(MIR_RSH, reg_op(s), int_op(1));
        emit(MIR_ADD, reg_op(e), reg_op(e), int_op(1));
        emit(MIR_UGT, reg_op(e), reg_op(e), int_op(1));
        return e;
    }

    MIR_reg_t flag_U(MIR_reg_t s) {
        const MIR_reg_t u = compute(MIR_URSH, reg_op(s), int_op(1));
        emit(MIR_XOR, reg_op(u), reg_op(u), reg_op(s));
        emit(MIR_AND, reg_op(u), reg_op(u), int_op(1));
        emit(MIR_XOR, reg_op(u), reg_op(u), int_op(1));
        return u;
    }

    void set_eu(MIR_reg_t e, MIR_reg_t u) {
        const MIR_reg_t s = compute(MIR_LSH, reg_op(e), int_op(2));
        const MIR_reg_t n = compute(MIR_XOR, reg_op(u), int_op(1));
        emit(MIR_OR, reg_op(put_flag(flag_e)), reg_op(s), reg_op(n));
    }

    // SR's bits 5 (E) and 4 (U).
    std::vector<MIR_insn_t> eu_bits(MIR_reg_t s, MIR_reg_t d) {
        const MIR_reg_t u = temp();
        return {MIR_new_insn(ctx, MIR_RSH, reg_op(d), reg_op(s), int_op(1)), MIR_new_insn(ctx, MIR_ADD, reg_op(d), reg_op(d), int_op(1)),
                MIR_new_insn(ctx, MIR_UGT, reg_op(d), reg_op(d), int_op(1)), MIR_new_insn(ctx, MIR_LSH, reg_op(d), reg_op(d), int_op(flag_e)),
                MIR_new_insn(ctx, MIR_URSH, reg_op(u), reg_op(s), int_op(1)), MIR_new_insn(ctx, MIR_XOR, reg_op(u), reg_op(u), reg_op(s)),
                MIR_new_insn(ctx, MIR_AND, reg_op(u), reg_op(u), int_op(1)), MIR_new_insn(ctx, MIR_XOR, reg_op(u), reg_op(u), int_op(1)),
                MIR_new_insn(ctx, MIR_LSH, reg_op(u), reg_op(u), int_op(flag_u)), MIR_new_insn(ctx, MIR_OR, reg_op(d), reg_op(d), reg_op(u))};
    }

    static u32 sr_flags(u32 mask) {
        u32 flags = (mask >> item_flags) & 0xff & ~(1u << flag_u);
        if (flags & (1u << flag_e)) flags |= 1u << flag_u;
        return flags;
    }

    MIR_reg_t now() {
        const MIR_reg_t v = compute(MIR_SUB, reg_op(mov(mem64(o_jit_base))), reg_op(left));
        emit(MIR_SUB, reg_op(v), reg_op(v), int_op(static_cast<i64>(cur_len - cur_index)));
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

    MIR_label_t chain_to(u32 pc, u32 context_index) {
        const MIR_label_t out = exit_to(pc, after_adjust(), exit::next);
        pc &= 0xffffff;
        if (chaining() && !vector_words && !in_rep && context_index != dynamic_context && pc < 0x2000) {
            deferred.back().slot = &jit.table_for(mode_at(context_index)).slots[pc];
            deferred.back().why = exit_why::chainable;
        }
        return out;
    }

    MIR_label_t chain_to_reg(MIR_reg_t pc, u32 context_index) {
        const MIR_label_t out = exit_to_reg(pc, after_adjust(), exit::next);
        if (chaining() && !vector_words && !in_rep && context_index != dynamic_context) {
            deferred.back().table = &jit.table_for(mode_at(context_index));
            deferred.back().why = exit_why::chainable;
        }
        return out;
    }

    mode mode_at(u32 context_index) const {
        mode m = compiled.key;
        m.sr_high = flow.sr_high(context_index);
        m.la = (m.sr_high & sr_lf) ? flow.la_of(context_index) : 0;
        return m;
    }

    i64 after_adjust() const { return static_cast<i64>(cur_len - cur_index - 1); }

    // The data-ALU domain: the 56-bit accumulator, or in Sixteen-bit Arithmetic mode (SR.SA) the
    // 40-bit EXT:MSP[47:32]:LSP[23:8].
    u32 alu_width() const { return sixteen() ? 40 : 56; }
    u32 part_width() const { return sixteen() ? 16 : 24; }
    i64 width_mask() const { return (static_cast<i64>(1) << alu_width()) - 1; }
    i64 part_mask() const { return (static_cast<i64>(1) << part_width()) - 1; }
    MIR_reg_t acc(u32 accumulator) {
        const MIR_reg_t a = get_acc(accumulator);
        if (!sixteen()) return a;
        const MIR_reg_t v = compute(MIR_RSH, reg_op(a), int_op(48));
        emit(MIR_LSH, reg_op(v), reg_op(v), int_op(32));
        const MIR_reg_t high = compute(MIR_URSH, reg_op(a), int_op(32));
        emit(MIR_AND, reg_op(high), reg_op(high), int_op(0xffff));
        emit(MIR_LSH, reg_op(high), reg_op(high), int_op(16));
        const MIR_reg_t low = compute(MIR_URSH, reg_op(a), int_op(8));
        emit(MIR_AND, reg_op(low), reg_op(low), int_op(0xffff));
        emit(MIR_OR, reg_op(v), reg_op(v), reg_op(high));
        emit(MIR_OR, reg_op(v), reg_op(v), reg_op(low));
        return v;
    }

    MIR_reg_t image(MIR_reg_t v) {
        if (!sixteen()) return v;
        const MIR_reg_t a = compute(MIR_RSH, reg_op(v), int_op(32));
        emit(MIR_LSH, reg_op(a), reg_op(a), int_op(48));
        const MIR_reg_t high = compute(MIR_URSH, reg_op(v), int_op(16));
        emit(MIR_AND, reg_op(high), reg_op(high), int_op(0xffff));
        emit(MIR_LSH, reg_op(high), reg_op(high), int_op(32));
        const MIR_reg_t low = compute(MIR_AND, reg_op(v), int_op(0xffff));
        emit(MIR_LSH, reg_op(low), reg_op(low), int_op(8));
        emit(MIR_OR, reg_op(a), reg_op(a), reg_op(high));
        emit(MIR_OR, reg_op(a), reg_op(a), reg_op(low));
        return a;
    }

    void set_acc(u32 accumulator, MIR_reg_t v) { emit(MIR_MOV, reg_op(put_acc(accumulator)), reg_op(image(v))); }
    // A 24-bit register's datum in SA mode: bits 23-8.
    MIR_reg_t datum(MIR_reg_t word) {
        const MIR_reg_t v = compute(MIR_URSH, reg_op(word), int_op(8));
        emit(MIR_AND, reg_op(v), reg_op(v), int_op(0xffff));
        return v;
    }

    // X0-Y1 as an operand: sign-extended with a zero LSP (in SA mode the datum).
    MIR_reg_t register_word(MIR_op_t v) {
        const MIR_reg_t result = compute(MIR_LSH, v, int_op(40));
        if (!sixteen()) {
            emit(MIR_RSH, reg_op(result), reg_op(result), int_op(16));
            return result;
        }
        emit(MIR_RSH, reg_op(result), reg_op(result), int_op(48));
        emit(MIR_LSH, reg_op(result), reg_op(result), int_op(16));
        return result;
    }

    // A bus word into the data ALU (immediate data, a move into A or B): sign-extended into the MSP;
    // in SA mode the 16-bit datum is right-aligned on the bus.
    MIR_reg_t bus_word(MIR_reg_t v) {
        const MIR_reg_t result = compute(MIR_LSH, reg_op(v), int_op(sixteen() ? 48 : 40));
        emit(MIR_RSH, reg_op(result), reg_op(result), int_op(sixteen() ? 32 : 16));
        return result;
    }

    i64 bus_constant(u32 v) const { return sixteen() ? static_cast<i64>(static_cast<i16>(v & 0xffff)) * 65536 : static_cast<i64>(static_cast<i32>(v << 8)) * 65536; }
    // X1:X0 or Y1:Y0 as one operand (in SA mode their data).
    MIR_reg_t long_word(MIR_reg_t high, MIR_reg_t low) {
        if (sixteen()) {
            const MIR_reg_t h = compute(MIR_LSH, reg_op(high), int_op(40));
            emit(MIR_RSH, reg_op(h), reg_op(h), int_op(48));
            emit(MIR_LSH, reg_op(h), reg_op(h), int_op(16));
            emit(MIR_OR, reg_op(h), reg_op(h), reg_op(datum(low)));
            return h;
        }
        const MIR_reg_t result = compute(MIR_LSH, reg_op(high), int_op(24));
        emit(MIR_OR, reg_op(result), reg_op(result), reg_op(low));
        emit(MIR_LSH, reg_op(result), reg_op(result), int_op(16));
        emit(MIR_RSH, reg_op(result), reg_op(result), int_op(16));
        return result;
    }

    MIR_reg_t jjj_source(u32 jjj, u32 accumulator) {
        switch (jjj) {
            case 0: case 1: return acc(accumulator ^ 1);
            case 2: return long_word(get_data(1), get_data(0));
            case 3: return long_word(get_data(3), get_data(2));
            default: return register_word(reg_op(get_data(jj_index[jjj - 4])));
        }
    }
    struct sum { MIR_reg_t value, carry, overflow; };
    sum addw(MIR_op_t a, MIR_op_t b, MIR_op_t cin, bool has_cin) {
        const MIR_reg_t ua = compute(MIR_AND, a, int_op(width_mask())), ub = compute(MIR_AND, b, int_op(width_mask()));
        const MIR_reg_t raw = compute(MIR_ADD, reg_op(ua), reg_op(ub));
        if (has_cin) emit(MIR_ADD, reg_op(raw), reg_op(raw), cin);
        const MIR_reg_t value = sext(reg_op(raw), alu_width());
        const MIR_reg_t carry = compute(MIR_URSH, reg_op(raw), int_op(alu_width()));
        const MIR_reg_t exact = compute(MIR_ADD, a, b);
        if (has_cin) emit(MIR_ADD, reg_op(exact), reg_op(exact), cin);
        const MIR_reg_t overflow = compute(MIR_NE, reg_op(value), reg_op(exact));
        return {value, carry, overflow};
    }

    sum subw(MIR_op_t a, MIR_op_t b, MIR_op_t bin, bool has_bin) {
        const MIR_reg_t ua = compute(MIR_AND, a, int_op(width_mask())), ub = compute(MIR_AND, b, int_op(width_mask()));
        const MIR_reg_t diff = compute(MIR_SUB, reg_op(ua), reg_op(ub));
        if (has_bin) emit(MIR_SUB, reg_op(diff), reg_op(diff), bin);
        const MIR_reg_t value = sext(reg_op(diff), alu_width());
        MIR_reg_t carry;
        if (has_bin) {
            const MIR_reg_t sb = compute(MIR_ADD, reg_op(ub), bin);
            carry = compute(MIR_ULT, reg_op(ua), reg_op(sb));
        } else carry = compute(MIR_ULT, reg_op(ua), reg_op(ub));
        const MIR_reg_t exact = compute(MIR_SUB, a, b);
        if (has_bin) emit(MIR_SUB, reg_op(exact), reg_op(exact), bin);
        const MIR_reg_t overflow = compute(MIR_NE, reg_op(value), reg_op(exact));
        return {value, carry, overflow};
    }

    std::pair<MIR_reg_t, MIR_reg_t> addw_value(MIR_op_t a, MIR_op_t b, bool subtract = false) {
        const MIR_reg_t exact = compute(subtract ? MIR_SUB : MIR_ADD, a, b);
        const MIR_reg_t value = sext(reg_op(exact), alu_width());
        return {value, compute(MIR_NE, reg_op(value), reg_op(exact))};
    }

    // The scaling mode, SR S1:S0: 0 none, 1 down, 2 up. It moves the integer portion's low bit,
    // the rounding bit, the bit S watches and the bus shift.
    u32 scaling() const {
        const u32 m = (sr_mode() >> 10) & 3;
        return m == 3 ? 0 : m;
    }

    u32 integer_low() const { return scaling() == 1 ? alu_width() - 8 : scaling() == 2 ? alu_width() - 10 : alu_width() - 9; }
    u32 rounding_position() const { return scaling() == 1 ? part_width() : scaling() == 2 ? part_width() - 2 : part_width() - 1; }
    // Rounding at the LSP's MSB (moved by scaling): add half an LSB of the MSP; convergent rounding
    // (RM clear) also clears the MSP's LSB when the LSP was exactly half.
    std::pair<MIR_reg_t, MIR_reg_t> round_value(MIR_reg_t v) {
        const u32 position = rounding_position();
        const i64 low_mask = (static_cast<i64>(1) << (position + 1)) - 1;
        const auto [rounded_value, rounded_overflow] = addw_value(reg_op(v), int_op(static_cast<i64>(1) << position));
        const MIR_reg_t x = mov(reg_op(rounded_value));
        if (!rounding_mode()) {
            const MIR_label_t keep = label();
            const MIR_reg_t low = compute(MIR_AND, reg_op(x), int_op(low_mask));
            branch(MIR_BNE, keep, reg_op(low), int_op(0));
            emit(MIR_AND, reg_op(x), reg_op(x), int_op(~(static_cast<i64>(1) << (position + 1))));
            place(keep);
        }
        emit(MIR_AND, reg_op(x), reg_op(x), int_op(~low_mask));
        return {x, rounded_overflow};
    }

    // E U N Z from a result; L latches V.
    void standard_flags(MIR_reg_t v, MIR_op_t overflow, bool has_carry, MIR_op_t carry) {
        emit(MIR_RSH, reg_op(put_flag(flag_e)), reg_op(v), int_op(integer_low() - 1));
        emit(MIR_URSH, reg_op(put_flag(flag_n)), reg_op(v), int_op(63));
        emit(MIR_EQ, reg_op(put_flag(flag_z)), reg_op(v), int_op(0));
        emit(MIR_MOV, reg_op(put_flag(flag_v)), overflow);
        const MIR_reg_t l = put_flag(flag_l);
        emit(MIR_OR, reg_op(l), reg_op(l), overflow);
        if (has_carry) emit(MIR_MOV, reg_op(put_flag(flag_c)), carry);
    }

    // Logical results (a part's bits): N its MSB, Z, V cleared.
    void logic_flags(MIR_reg_t v) {
        const MIR_reg_t n = put_flag(flag_n);
        emit(MIR_URSH, reg_op(n), reg_op(v), int_op(part_width() - 1));
        emit(MIR_AND, reg_op(n), reg_op(n), int_op(1));
        emit(MIR_EQ, reg_op(put_flag(flag_z)), reg_op(v), int_op(0));
        emit(MIR_MOV, reg_op(put_flag(flag_v)), int_op(0));
    }

    // An arithmetic result: saturated in SM mode to W-8 bits by the test of bits W-1, W-8 and W-9;
    // a rounding instruction to a rounded limit.
    void finish(u32 accumulator, MIR_reg_t v, MIR_op_t overflow, bool has_carry, MIR_op_t carry, bool store, bool saturable, bool rounded) {
        MIR_reg_t value = v;
        MIR_op_t ovf = overflow;
        if (saturable && saturation_mode()) {
            const u32 w = alu_width();
            value = mov(reg_op(v));
            const MIR_reg_t o = mov(overflow);
            ovf = reg_op(o);
            const MIR_reg_t b = compute(MIR_RSH, reg_op(v), int_op(w - 9));
            emit(MIR_AND, reg_op(b), reg_op(b), int_op(3));
            const MIR_reg_t sign = compute(MIR_RSH, reg_op(v), int_op(63));
            emit(MIR_AND, reg_op(sign), reg_op(sign), int_op(3));
            const MIR_label_t fine = label(), positive = label();
            branch(MIR_BEQ, fine, reg_op(b), reg_op(sign));
            emit(MIR_MOV, reg_op(o), int_op(1));
            branch(MIR_BEQ, positive, reg_op(sign), int_op(0));
            emit(MIR_MOV, reg_op(value), int_op(-(static_cast<i64>(1) << (w - 9))));
            jmp(fine);
            place(positive);
            const i64 max = (static_cast<i64>(1) << (w - 9)) - 1;
            emit(MIR_MOV, reg_op(value), int_op(rounded ? max & ~part_mask() : max));
            place(fine);
        }
        if (store) set_acc(accumulator, value);
        standard_flags(value, ovf, has_carry, carry);
    }

    // The MSP logical operations work on: bits 47-24, or 47-32 in SA mode.
    MIR_reg_t msp(u32 accumulator) {
        const MIR_reg_t v = compute(MIR_RSH, reg_op(get_acc(accumulator)), int_op(sixteen() ? 32 : 24));
        emit(MIR_AND, reg_op(v), reg_op(v), int_op(part_mask()));
        return v;
    }

    void set_msp(u32 accumulator, MIR_reg_t v) {
        const u32 at = sixteen() ? 32 : 24;
        const MIR_reg_t a = put_acc(accumulator);
        emit(MIR_AND, reg_op(a), reg_op(a), int_op(~(part_mask() << at)));
        const MIR_reg_t s = compute(MIR_LSH, reg_op(v), int_op(at));
        emit(MIR_OR, reg_op(a), reg_op(a), reg_op(s));
    }

    // The condition codes, table 12-18.
    MIR_reg_t condition(u32 cccc) {
        MIR_reg_t v;
        switch (cccc & 7) {
            case 0: v = mov(reg_op(get_flag(flag_c))); break;
            case 1: v = compute(MIR_XOR, reg_op(get_flag(flag_n)), reg_op(get_flag(flag_v))); break;
            case 2: v = mov(reg_op(get_flag(flag_z))); break;
            case 3: v = mov(reg_op(get_flag(flag_n))); break;
            case 4: {
                const MIR_reg_t s = get_flag(flag_e);
                v = compute(MIR_OR, reg_op(flag_U(s)), reg_op(flag_E(s)));
                emit(MIR_XOR, reg_op(v), reg_op(v), int_op(1));
                emit(MIR_OR, reg_op(v), reg_op(v), reg_op(get_flag(flag_z)));
                break;
            }
            case 5: v = flag_E(get_flag(flag_e)); break;
            case 6: v = mov(reg_op(get_flag(flag_l))); break;
            default: v = compute(MIR_XOR, reg_op(get_flag(flag_n)), reg_op(get_flag(flag_v))); emit(MIR_OR, reg_op(v), reg_op(v), reg_op(get_flag(flag_z))); break;
        }
        // Codes 0-7 are the negations of these conditions; 8-15 the conditions.
        if (!(cccc & 8)) emit(MIR_XOR, reg_op(v), reg_op(v), int_op(1));
        return v;
    }

    // S latches when the value grows into the bit it watches (moved by scaling).
    void latch_scaling(MIR_reg_t v) {
        const u32 grow = scaling() == 1 ? alu_width() - 9 : scaling() == 2 ? alu_width() - 11 : alu_width() - 10;
        const MIR_reg_t s1 = compute(MIR_RSH, reg_op(v), int_op(grow - 1)), s2 = compute(MIR_RSH, reg_op(v), int_op(grow));
        emit(MIR_XOR, reg_op(s1), reg_op(s1), reg_op(s2));
        emit(MIR_AND, reg_op(s1), reg_op(s1), int_op(1));
        const MIR_reg_t s = put_flag(flag_s);
        emit(MIR_OR, reg_op(s), reg_op(s), reg_op(s1));
    }

    // A full accumulator onto the bus: S latched, the MSP taken at the scaled position (in SA mode a
    // 16-bit datum, sign-extended), limited (L set) when the integer portion is in use.
    MIR_reg_t read_accumulator(u32 accumulator) {
        const MIR_reg_t v = acc(accumulator);
        latch_scaling(v);
        const MIR_reg_t lim = put_flag(flag_l);
        const MIR_reg_t out = compute(MIR_RSH, reg_op(v), int_op(scaling() == 1 ? part_width() + 1 : scaling() == 2 ? part_width() - 1 : part_width()));
        if (sixteen()) {
            emit(MIR_LSH, reg_op(out), reg_op(out), int_op(48));
            emit(MIR_RSH, reg_op(out), reg_op(out), int_op(48));
        }
        emit(MIR_AND, reg_op(out), reg_op(out), int_op(0xffffff));
        const MIR_reg_t e = compute(MIR_RSH, reg_op(v), int_op(integer_low()));
        emit(MIR_ADD, reg_op(e), reg_op(e), int_op(1));
        const MIR_label_t done = label();
        branch(MIR_UBLE, done, reg_op(e), int_op(1));
        const MIR_reg_t neg = compute(MIR_URSH, reg_op(v), int_op(63));
        // The limit: $7FFFFF or $800000 ($007FFF or $FF8000 in SA mode).
        if (sixteen()) {
            emit(MIR_MUL, reg_op(out), reg_op(neg), int_op(0xff0001));
            emit(MIR_ADD, reg_op(out), reg_op(out), int_op(0x7fff));
        } else emit(MIR_ADD, reg_op(out), reg_op(neg), int_op(0x7fffff));
        emit(MIR_MOV, reg_op(lim), int_op(1));
        place(done);
        return out;
    }

    // In SA mode X0-Y1 and the accumulators' parts move their 16-bit data.
    bool read_register(u32 code, MIR_reg_t &value) {
        if (code >= r_x0 && code < r_a0) {
            value = sixteen() ? datum(get_data(code - r_x0)) : get_data(code - r_x0);
            return true;
        }
        switch (code) {
            case r_a0: case r_b0: value = sixteen() ? datum(get_acc(code & 1)) : compute(MIR_AND, reg_op(get_acc(code & 1)), int_op(0xffffff)); return true;
            case r_a1: case r_b1: value = msp(code & 1); return true;
            case r_a2: case r_b2: value = compute(MIR_RSH, reg_op(get_acc(code & 1)), int_op(48)); emit(MIR_AND, reg_op(value), reg_op(value), int_op(0xffffff)); return true;
            case r_a: case r_b: value = read_accumulator(code & 1); return true;
            // The program controller's registers, R, N and M: 16 bits in SC mode.
            case r_sr: value = current_sr(); emit(MIR_AND, reg_op(value), reg_op(value), int_op(address_mask())); return true;
            case r_lc: value = compute(MIR_AND, reg_op(get(item_lc)), int_op(address_mask())); return true;
            case r_la: case r_ep: case r_sz: case r_omr: case r_sp: {
                const i64 o = code == r_la ? o_la : code == r_ep ? o_ep : code == r_sz                               ? o_sz : code == r_omr                              ? o_omr : o_sp;
                value = mov(mem32(o));
                emit(MIR_AND, reg_op(value), reg_op(value), int_op(address_mask()));
                return true;
            }
            case r_vba: value = mov(mem32(o_vba)); emit(MIR_AND, reg_op(value), reg_op(value), int_op(address_mask() & 0xffff00)); return true;
            case r_sc: value = mov(mem32(o_sc)); emit(MIR_AND, reg_op(value), reg_op(value), int_op(0x1f)); return true;
            case r_ssl: {
                const MIR_reg_t sp = mov(mem32(o_sp));
                emit(MIR_AND, reg_op(sp), reg_op(sp), int_op(15));
                value = mov(mem32(o_stack + 4, sp, 8));
                emit(MIR_AND, reg_op(value), reg_op(value), int_op(address_mask()));
                return true;
            }
            default: break;
        }
        if (code >= r_r0 && code < r_r0 + 8) {
            value = compat() ? compute(MIR_AND, reg_op(get_r(code - r_r0)), int_op(0xffff)) : get_r(code - r_r0);
            return true;
        }
        if (code >= r_n0 && code < r_n0 + 8) {
            value = compat() ? compute(MIR_AND, reg_op(get_n(code - r_n0)), int_op(0xffff)) : get_n(code - r_n0);
            return true;
        }
        if (code >= r_m0 && code < r_m0 + 8) {
            value = mov(int_op(key().m[code - r_m0] & address_mask()));
            return true;
        }
        return false;
    }

    bool writable(u32 code) const { return code >= r_x0 && code < 32; }
    void write_register(u32 code, MIR_reg_t v) {
        // A data-ALU register or part: 24 bits, or in SA mode the datum into bits 23-8.
        const auto part = [&] {
            const MIR_reg_t s = compute(MIR_AND, reg_op(v), int_op(sixteen() ? 0xffff : 0xffffff));
            if (sixteen()) emit(MIR_LSH, reg_op(s), reg_op(s), int_op(8));
            return s;
        };
        if (code >= r_x0 && code < r_a0) {
            emit(MIR_MOV, reg_op(put_data(code - r_x0)), reg_op(part()));
            return;
        }
        switch (code) {
            case r_a0: case r_b0: {
                const MIR_reg_t s = part();
                const MIR_reg_t a = put_acc(code & 1);
                emit(MIR_AND, reg_op(a), reg_op(a), int_op(~static_cast<i64>(0xffffff)));
                emit(MIR_OR, reg_op(a), reg_op(a), reg_op(s));
                return;
            }
            case r_a1: case r_b1: {
                const MIR_reg_t s = part();
                emit(MIR_LSH, reg_op(s), reg_op(s), int_op(24));
                const MIR_reg_t a = put_acc(code & 1);
                emit(MIR_AND, reg_op(a), reg_op(a), int_op(~(static_cast<i64>(0xffffff) << 24)));
                emit(MIR_OR, reg_op(a), reg_op(a), reg_op(s));
                return;
            }
            case r_a2: case r_b2: {
                const MIR_reg_t s = compute(MIR_AND, reg_op(v), int_op(0xff));
                emit(MIR_LSH, reg_op(s), reg_op(s), int_op(48));
                const MIR_reg_t a = put_acc(code & 1);
                emit(MIR_AND, reg_op(a), reg_op(a), int_op((static_cast<i64>(1) << 48) - 1));
                emit(MIR_OR, reg_op(a), reg_op(a), reg_op(s));
                emit(MIR_LSH, reg_op(a), reg_op(a), int_op(8));
                emit(MIR_RSH, reg_op(a), reg_op(a), int_op(8));
                return;
            }
            case r_a: case r_b: set_acc(code & 1, bus_word(v)); return;
            default: break;
        }
        if (code >= r_r0 && code < r_r0 + 8) {
            emit(MIR_AND, reg_op(put_r(code - r_r0)), reg_op(v), int_op(address_mask()));
            return;
        }
        emit(MIR_AND, reg_op(put_n(code - r_n0)), reg_op(v), int_op(address_mask()));
    }

    // Immediate short data: a signed fraction in the MSBs of X0-Y1, A and B; an unsigned integer in
    // the LSBs of A0-B1 (bits 15-8 in SA mode), A2/B2, and the AGU registers.
    void write_short_immediate(u32 code, u32 imm) {
        imm &= 0xff;
        if (code >= r_x0 && code < r_a0) {
            emit(MIR_MOV, reg_op(put_data(code - r_x0)), int_op(static_cast<i64>(imm) << 16));
            return;
        }
        switch (code) {
            case r_a: case r_b: emit(MIR_MOV, reg_op(put_acc(code & 1)), int_op(static_cast<i64>(static_cast<i8>(imm)) << 40)); return;
            case r_a0: case r_b0: case r_a1: case r_b1: {
                const u32 shift = code >= r_a1 ? 24 : 0;
                const MIR_reg_t a = put_acc(code & 1);
                emit(MIR_AND, reg_op(a), reg_op(a), int_op(~(static_cast<i64>(0xffffff) << shift)));
                emit(MIR_OR, reg_op(a), reg_op(a), int_op(static_cast<i64>(sixteen() ? imm << 8 : imm) << shift));
                return;
            }
            default: write_register(code, mov(int_op(imm))); return;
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
            branch(MIR_UBGE, miss, reg_op(a), int_op(y ? 0x800 : 0xc00));
            p.offset = y ? o_y : o_x;
            p.offset_reg = a;
            p.scale = 4;
            return p;
        }
        if (y) {
            // The EP's 13-bit Y decode.
            p.offset_reg = temp();
            const MIR_reg_t o = p.offset_reg;
            emit(MIR_AND, reg_op(o), reg_op(a), int_op(0x1fff));
            if (!load) {
                branch(MIR_UBGE, miss, reg_op(o), int_op(0x100));
                emit(MIR_LSH, reg_op(o), reg_op(o), int_op(2));
                emit(MIR_ADD, reg_op(o), reg_op(o), int_op(o_y));
                return p;
            }
            const MIR_label_t rom = label(), done = label();
            branch(MIR_UBGE, rom, reg_op(o), int_op(0x100));
            emit(MIR_LSH, reg_op(o), reg_op(o), int_op(2));
            emit(MIR_ADD, reg_op(o), reg_op(o), int_op(o_y));
            jmp(done);
            place(rom);
            emit(MIR_SUB, reg_op(o), reg_op(o), int_op(0x800));
            branch(MIR_UBGE, miss, reg_op(o), int_op(0x800));
            emit(MIR_LSH, reg_op(o), reg_op(o), int_op(2));
            emit(MIR_ADD, reg_op(o), reg_op(o), int_op(o_y_rom));
            place(done);
            return p;
        }
        if (fast) {
            // The GP's X RAM and both MIXBUF places.
            const MIR_label_t ok = label();
            branch(MIR_UBLT, ok, reg_op(a), int_op(0x1000));
            branch(MIR_UBGE, miss, reg_op(compute(MIR_SUB, reg_op(a), int_op(0x1400))), int_op(0x400));
            place(ok);
            p.window = true;
            p.offset = window_offset(false);
            p.offset_reg = a;
            return p;
        }
        p.offset_reg = temp();
        const MIR_reg_t o = p.offset_reg;
        const MIR_label_t high = label(), upper = label(), done = label();
        branch(MIR_UBGE, high, reg_op(a), int_op(0xc00));
        emit(MIR_LSH, reg_op(o), reg_op(a), int_op(2));
        emit(MIR_ADD, reg_op(o), reg_op(o), int_op(o_x));
        jmp(done);
        place(high);
        branch(MIR_UBGE, upper, reg_op(a), int_op(0x1000));
        emit(MIR_SUB, reg_op(o), reg_op(a), int_op(0xc00));
        emit(MIR_LSH, reg_op(o), reg_op(o), int_op(2));
        emit(MIR_ADD, reg_op(o), reg_op(o), int_op(o_mix));
        jmp(done);
        place(upper);
        emit(MIR_SUB, reg_op(o), reg_op(a), int_op(0x1400));
        branch(MIR_UBGE, miss, reg_op(o), int_op(0x400));
        emit(MIR_LSH, reg_op(o), reg_op(o), int_op(2));
        emit(MIR_ADD, reg_op(o), reg_op(o), int_op(o_mix));
        place(done);
        return p;
    }

    MIR_op_t ram(const place_t &p) {
        if (p.window) return MIR_new_mem_op(ctx, MIR_T_U32, window_disp + p.offset, p_window, p.dynamic ? p.offset_reg : 0, p.dynamic ? 4 : 1);
        return p.dynamic ? MIR_new_mem_op(ctx, MIR_T_U32, p.offset, p_dsp, p.offset_reg, p.scale) : mem32(p.offset);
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
        const MIR_reg_t v = temp();
        const MIR_insn_t i = MIR_new_insn(ctx, MIR_MOV, reg_op(v), unchecked_word(y, a));
        append(i);
        note_site(i);
        return v;
    }

    void unchecked_store(bool y, MIR_reg_t a, MIR_reg_t v) {
        const MIR_insn_t i = MIR_new_insn(ctx, MIR_MOV, unchecked_word(y, a), reg_op(v));
        append(i);
        note_site(i);
    }

    MIR_reg_t bit_reverse24(MIR_reg_t v) {
        MIR_reg_t x = v;
        static constexpr struct { u32 shift; i64 mask; } swaps[]{{1, 0x555555}, {2, 0x333333}, {4, 0x0f0f0f}};
        for (const auto &w : swaps) {
            const MIR_reg_t low = compute(MIR_AND, reg_op(x), int_op(w.mask));
            emit(MIR_LSH, reg_op(low), reg_op(low), int_op(w.shift));
            const MIR_reg_t high = compute(MIR_URSH, reg_op(x), int_op(w.shift));
            emit(MIR_AND, reg_op(high), reg_op(high), int_op(w.mask));
            x = compute(MIR_OR, reg_op(low), reg_op(high));
        }
        const MIR_reg_t out = compute(MIR_AND, reg_op(x), int_op(0xff));
        emit(MIR_LSH, reg_op(out), reg_op(out), int_op(16));
        const MIR_reg_t top = compute(MIR_URSH, reg_op(x), int_op(16));
        emit(MIR_AND, reg_op(top), reg_op(top), int_op(0xff));
        const MIR_reg_t middle = compute(MIR_AND, reg_op(x), int_op(0xff00));
        emit(MIR_OR, reg_op(out), reg_op(out), reg_op(middle));
        emit(MIR_OR, reg_op(out), reg_op(out), reg_op(top));
        return out;
    }

    MIR_reg_t modify(u32 rn, MIR_reg_t address, MIR_reg_t offset, i64 k) {
        const u32 m = key().m[rn & 7] & 0xffff;
        const MIR_op_t delta = offset ? reg_op(offset) : int_op(k);
        // In SC mode Rn and the result are 16 bits.
        if (compat()) address = compute(MIR_AND, reg_op(address), int_op(0xffff));
        if (m == 0xffff) {
            const MIR_reg_t v = compute(MIR_ADD, reg_op(address), delta);
            emit(MIR_AND, reg_op(v), reg_op(v), int_op(address_mask()));
            return v;
        }
        if ((m & 0xc000) == 0x8000) {
            // Multiple wrap-around: the low bits (2^k - 1) wrap, the bits above them stay.
            const u32 wrap = m & 0x3fff;
            const MIR_reg_t v = compute(MIR_ADD, reg_op(address), delta);
            emit(MIR_AND, reg_op(v), reg_op(v), int_op(wrap));
            const MIR_reg_t high = compute(MIR_AND, reg_op(address), int_op(address_mask() & ~static_cast<i64>(wrap)));
            emit(MIR_OR, reg_op(v), reg_op(v), reg_op(high));
            return v;
        }
        MIR_reg_t negative{}, magnitude{};
        if (offset) {
            negative = compute(MIR_LT, reg_op(offset), int_op(0));
            magnitude = mov(reg_op(offset));
            const MIR_label_t positive = label();
            branch_if_zero(positive, reg_op(negative));
            emit(MIR_NEG, reg_op(magnitude), reg_op(offset));
            place(positive);
        }
        if (!m) {
            // Reverse carry: the bit-reversed magnitude added to (or taken from) the bit-reversed
            // address, the carry running from the MSB down.
            const MIR_reg_t reversed = bit_reverse24(address);
            MIR_reg_t sum;
            if (offset) {
                emit(MIR_AND, reg_op(magnitude), reg_op(magnitude), int_op(0xffffff));
                const MIR_reg_t step = bit_reverse24(magnitude);
                sum = compute(MIR_ADD, reg_op(reversed), reg_op(step));
                const MIR_label_t done = label();
                branch_if_zero(done, reg_op(negative));
                emit(MIR_SUB, reg_op(sum), reg_op(reversed), reg_op(step));
                place(done);
            } else sum = compute(k < 0 ? MIR_SUB : MIR_ADD, reg_op(reversed), int_op(bit_reversed24(static_cast<u32>(k < 0 ? -k : k) & 0xffffff)));
            emit(MIR_AND, reg_op(sum), reg_op(sum), int_op(0xffffff));
            const MIR_reg_t out = bit_reverse24(sum);
            if (compat()) emit(MIR_AND, reg_op(out), reg_op(out), int_op(0xffff));
            return out;
        }
        // Modulo M+1 within the 2^k block holding Rn. An offset that is a nonzero multiple of 2^k
        // moves to the same place in another block.
        const u32 modulus = m + 1;
        u32 block = 1;
        while (block < modulus) block <<= 1;
        const MIR_reg_t v = compute(MIR_ADD, reg_op(address), delta);
        const MIR_reg_t base = compute(MIR_AND, reg_op(address), int_op(~static_cast<i64>(block - 1)));
        const MIR_label_t done = label();
        if (offset) {
            const MIR_reg_t within = compute(MIR_AND, reg_op(magnitude), int_op(block - 1));
            const MIR_label_t wraps = label(), below = label();
            branch(MIR_BNE, wraps, reg_op(within), int_op(0));
            branch(MIR_BNE, done, reg_op(magnitude), int_op(0));
            place(wraps);
            branch(MIR_BLT, below, reg_op(offset), int_op(0));
            branch(MIR_BEQ, done, reg_op(offset), int_op(0));
            const MIR_reg_t upper = compute(MIR_ADD, reg_op(base), int_op(m));
            branch(MIR_BLE, done, reg_op(v), reg_op(upper));
            emit(MIR_SUB, reg_op(v), reg_op(v), int_op(modulus));
            jmp(done);
            place(below);
            branch(MIR_BGE, done, reg_op(v), reg_op(base));
            emit(MIR_ADD, reg_op(v), reg_op(v), int_op(modulus));
        } else if (k && (k < 0 ? -k : k) % block) {
            if (k > 0) {
                const MIR_reg_t upper = compute(MIR_ADD, reg_op(base), int_op(m));
                branch(MIR_BLE, done, reg_op(v), reg_op(upper));
                emit(MIR_SUB, reg_op(v), reg_op(v), int_op(modulus));
            } else {
                branch(MIR_BGE, done, reg_op(v), reg_op(base));
                emit(MIR_ADD, reg_op(v), reg_op(v), int_op(modulus));
            }
        }
        place(done);
        emit(MIR_AND, reg_op(v), reg_op(v), int_op(address_mask()));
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
        const MIR_reg_t rv = compat() ? compute(MIR_AND, reg_op(get_r(rn)), int_op(0xffff)) : get_r(rn);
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
                const MIR_reg_t v = compute(subtract ? MIR_SUB : MIR_ADD, reg_op(rv), reg_op(get_n(rn)));
                emit(MIR_AND, reg_op(v), reg_op(v), int_op(address_mask()));
                return v;
            }
            const MIR_reg_t n = sext(reg_op(get_n(rn)), compat() ? 16 : 24);
            if (subtract) emit(MIR_NEG, reg_op(n), reg_op(n));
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

    // DMA that has finished: RUN clears, EOL latches in the status, whenever it is not frozen.
    void retire_dma_at(MIR_reg_t at, bool force) {
        const MIR_label_t done = label();
        branch(MIR_BEQ, done, reg_op(mov(mem8(o_dma_in_flight))), int_op(0));
        const MIR_reg_t control = mov(mem32(o_dma_control));
        branch(MIR_BNE, done, reg_op(compute(MIR_AND, reg_op(control), int_op(8))), int_op(0));
        if (!force) branch(MIR_UBLT, done, reg_op(at), reg_op(mov(mem64(o_dma_done_at))));
        emit(MIR_MOV, mem8(o_dma_in_flight), int_op(0));
        emit(MIR_AND, reg_op(control), reg_op(control), int_op(~static_cast<i64>(16)));
        emit(MIR_OR, reg_op(control), reg_op(control), int_op(32));
        emit(MIR_MOV, mem32(o_dma_control), reg_op(control));
        const MIR_reg_t status = compute(MIR_OR, reg_op(mov(mem32(o_status))), int_op(0x80));
        emit(MIR_MOV, mem32(o_status), reg_op(status));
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
        return mov(mem32(at));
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
        a.reg = a.updated = mov(int_op(0));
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
                const MIR_reg_t v = temp();
                read_helper(y, mov(int_op(a.value)), v);
                return v;
            }
            fault(core::fault::data_address);
            return mov(int_op(0));
        }
        if (before && unchecked(y)) return unchecked_load(y, a.reg);
        const MIR_reg_t v = temp();
        if (before && may_interpret()) {
            const place_t p = dynamic_place(y, a.reg, interpret_exit(), true);
            emit(MIR_MOV, reg_op(v), ram(p));
            return v;
        }
        const MIR_label_t slow = label(), done = label();
        const place_t p = dynamic_place(y, a.reg, slow, true);
        emit(MIR_MOV, reg_op(v), ram(p));
        jmp(done);
        place(slow);
        read_helper(y, a.reg, v);
        place(done);
        return v;
    }

    void read_helper(bool y, MIR_reg_t address, MIR_reg_t v) {
        const MIR_reg_t res = temp(), at = now();
        append(MIR_new_call_insn(ctx, 8, MIR_new_ref_op(ctx, proto_rdata), MIR_new_ref_op(ctx, imp_rdata), reg_op(res), reg_op(p_dsp), int_op(y), reg_op(address), reg_op(at), int_op(current_word())));
        branch(MIR_BEQ, stop_exit(), reg_op(compute(MIR_URSH, reg_op(res), int_op(32))), int_op(static_cast<i64>(helper_stopped)));
        emit(MIR_AND, reg_op(v), reg_op(res), int_op(0xffffff));
    }

    void write_helper(bool y, MIR_reg_t address, MIR_reg_t v) {
        if (!leave_after) leave_after = mov(int_op(0));
        const MIR_reg_t res = temp(), at = now();
        append(MIR_new_call_insn(ctx, 9, MIR_new_ref_op(ctx, proto_wdata), MIR_new_ref_op(ctx, imp_wdata), reg_op(res), reg_op(p_dsp), int_op(y), reg_op(address), reg_op(v), reg_op(at), int_op(current_word())));
        branch(MIR_BEQ, stop_exit(), reg_op(res), int_op(static_cast<i64>(helper_stopped)));
        const MIR_reg_t after = compute(MIR_EQ, reg_op(res), int_op(static_cast<i64>(helper_exit_after)));
        emit(MIR_OR, reg_op(leave_after), reg_op(leave_after), reg_op(after));
    }

    void store_data(bool y, const address_t &a, MIR_reg_t v) {
        if (!a.dynamic) {
            const place_t p = static_place(y, a.value);
            if (p.where == place_t::ram) {
                emit(MIR_MOV, ram(p), reg_op(v));
                return;
            }
            if (p.where == place_t::rom) return; // the ROM keeps its word
            if (p.where == place_t::peripheral && !y && peripheral_writable(dsp.model, p.address)) {
                mark_leave(write_peripheral(p.address, v));
                return;
            }
            if (past_gp_memory(y, a.value)) {
                write_helper(y, mov(int_op(a.value)), v);
                return;
            }
            fault(core::fault::data_address);
            return;
        }
        const MIR_label_t slow = label(), done = label();
        if (!leave_after) leave_after = mov(int_op(0));
        const place_t p = dynamic_place(y, a.reg, slow, false);
        emit(MIR_MOV, ram(p), reg_op(v));
        jmp(done);
        place(slow);
        write_helper(y, a.reg, v);
        place(done);
    }

    MIR_reg_t program_read(const address_t &a) {
        const MIR_reg_t at = a.dynamic ? a.reg : mov(int_op(a.value)), res = temp();
        append(MIR_new_call_insn(ctx, 6, MIR_new_ref_op(ctx, proto_pread), MIR_new_ref_op(ctx, imp_pread), reg_op(res), reg_op(p_dsp), reg_op(at), int_op(current_word())));
        branch(MIR_BEQ, stop_exit(), reg_op(compute(MIR_URSH, reg_op(res), int_op(32))), int_op(static_cast<i64>(helper_stopped)));
        return compute(MIR_AND, reg_op(res), int_op(0xffffff));
    }

    MIR_reg_t program_write(const address_t &a, MIR_reg_t v) {
        const MIR_reg_t at = a.dynamic ? a.reg : mov(int_op(a.value)), res = temp();
        append(MIR_new_call_insn(ctx, 7, MIR_new_ref_op(ctx, proto_pwrite), MIR_new_ref_op(ctx, imp_pwrite), reg_op(res), reg_op(p_dsp), reg_op(at), reg_op(v), int_op(current_word())));
        branch(MIR_BEQ, stop_exit(), reg_op(res), int_op(static_cast<i64>(helper_stopped)));
        return compute(MIR_EQ, reg_op(res), int_op(static_cast<i64>(helper_exit_after)));
    }

    // X:FFFFC5: the status bits written clear; 1 into X:FFFFC4, the frame yield, waits for the
    // next frame.
    MIR_reg_t write_peripheral(u32 address, MIR_reg_t value) {
        const MIR_reg_t res = temp();
        if (address == 0xffffc5) {
            retire_dma_at(now(), false);
            const MIR_reg_t cleared = compute(MIR_AND, reg_op(value), int_op(0xffffff));
            emit(MIR_XOR, reg_op(cleared), reg_op(cleared), int_op(-1));
            const MIR_reg_t status = compute(MIR_AND, reg_op(mov(mem32(o_status))), reg_op(cleared));
            emit(MIR_MOV, mem32(o_status), reg_op(status));
            emit(MIR_NE, reg_op(res), reg_op(mov(mem8(o_frame_wait))), int_op(0));
            return res;
        }
        MIR_label_t done{};
        if (address == 0xffffc4) {
            done = label();
            const MIR_label_t other = label();
            branch(MIR_BNE, other, reg_op(compute(MIR_AND, reg_op(value), int_op(0xffffff))), int_op(1));
            emit(MIR_MOV, mem8(o_frame_wait), int_op(1));
            retire_dma_at(now(), true);
            emit(MIR_MOV, reg_op(res), int_op(static_cast<i64>(helper_exit_after)));
            jmp(done);
            place(other);
        }
        const MIR_reg_t n = now();
        append(MIR_new_call_insn(ctx, 8, MIR_new_ref_op(ctx, proto_write), MIR_new_ref_op(ctx, imp_write), reg_op(res),
                             reg_op(p_dsp), int_op(address), reg_op(value), reg_op(n), int_op(current_word())));
        branch(MIR_BEQ, stop_exit(), reg_op(res), int_op(static_cast<i64>(helper_stopped)));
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
        if (o.mode == operand::immediate) return mov(int_op(o.value & 0xffffff));
        if (o.mode == operand::reg) return register_value(o.value);
        address_t a;
        if (!address_of(o, a)) return mov(int_op(0));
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
        if (!leave_after) leave_after = mov(int_op(0));
        emit(MIR_OR, reg_op(leave_after), reg_op(leave_after), reg_op(res));
    }

    // |v|: the most negative value stays itself.
    MIR_reg_t magnitude(MIR_reg_t v) {
        const MIR_reg_t m = mov(reg_op(v));
        const MIR_label_t done = label();
        branch(MIR_BGE, done, reg_op(v), int_op(0));
        emit(MIR_NEG, reg_op(m), reg_op(v));
        emit(MIR_LSH, reg_op(m), reg_op(m), int_op(64 - alu_width()));
        emit(MIR_RSH, reg_op(m), reg_op(m), int_op(64 - alu_width()));
        place(done);
        return m;
    }

    void alu(const alu_operation &a) {
        const u32 accumulator = a.accumulator;
        if (a.kind == alu_operation::form::multiply) {
            const auto &p = qqqq_pairs[a.source & 7];
            // Double Precision Multiply mode (SR.DM; not in SA mode) turns four operations into the
            // DSP56000 algorithm's steps: MPY Y0,X0 multiplies unsigned, MAC X1,Y0 is DMACsu, MAC
            // X0,Y1 is MACsu Y1,X0, and MAC Y1,X1 is DMACss.
            if (double_precision_mode() && !sixteen() && !(a.flags & 5)) {
                const u32 q = a.source & 7;
                const bool accumulate = a.flags & 2;
                if (q == 5 && !accumulate) {
                    multiply(accumulator, product(p[0], p[1], true, true), a.flags, false);
                    return;
                }
                if (q == 6 && accumulate) {
                    multiply(accumulator, product(p[0], p[1], false, true), a.flags, false, 24);
                    return;
                }
                if (q == 4 && accumulate) {
                    multiply(accumulator, product(p[1], p[0], false, true), a.flags, false);
                    return;
                }
                if (q == 7 && accumulate) {
                    multiply(accumulator, product(p[0], p[1], false, false), a.flags, true, 24);
                    return;
                }
            }
            multiply(accumulator, product(p[0], p[1], false, false), a.flags, true);
            return;
        }
        switch (a.op) {
            case alu_op::add: case alu_op::adc: case alu_op::sub: case alu_op::sbc: case alu_op::cmp: {
                const bool with_carry = a.op == alu_op::adc || a.op == alu_op::sbc;
                const MIR_reg_t s = jjj_source(a.source, accumulator);
                const MIR_op_t cin = with_carry ? reg_op(get_flag(flag_c)) : int_op(0);
                const sum res = (a.op == alu_op::add || a.op == alu_op::adc) ? addw(reg_op(acc(accumulator)), reg_op(s), cin, with_carry) : subw(reg_op(acc(accumulator)), reg_op(s), cin, with_carry);
                finish(accumulator, res.value, reg_op(res.overflow), true, reg_op(res.carry), a.op != alu_op::cmp, true, false);
                return;
            }
            case alu_op::tfr:
                // The other accumulator moves as it is.
                if (a.source < 2) {
                    const MIR_reg_t s = get_acc(accumulator ^ 1);
                    emit(MIR_MOV, reg_op(put_acc(accumulator)), reg_op(s));
                } else set_acc(accumulator, jjj_source(a.source, accumulator));
                return;
            case alu_op::cmpm: {
                const MIR_reg_t s = jjj_source(a.source, accumulator);
                const MIR_reg_t ma = magnitude(acc(accumulator)), ms = magnitude(s);
                const sum res = subw(reg_op(ma), reg_op(ms), int_op(0), false);
                finish(accumulator, res.value, reg_op(res.overflow), true, reg_op(res.carry), false, true, false);
                return;
            }
            case alu_op::neg: {
                const auto [v, o] = addw_value(int_op(0), reg_op(acc(accumulator)), true);
                finish(accumulator, v, reg_op(o), false, int_op(0), true, true, false);
                return;
            }
            case alu_op::abs: {
                const MIR_reg_t v = acc(accumulator), value = mov(reg_op(v)), overflow = mov(int_op(0));
                const MIR_label_t done = label();
                branch(MIR_BGE, done, reg_op(v), int_op(0));
                const auto [nv, no] = addw_value(int_op(0), reg_op(v), true);
                emit(MIR_MOV, reg_op(value), reg_op(nv));
                emit(MIR_MOV, reg_op(overflow), reg_op(no));
                place(done);
                finish(accumulator, value, reg_op(overflow), false, int_op(0), true, true, false);
                return;
            }
            case alu_op::clr: emit(MIR_MOV, reg_op(put_acc(accumulator)), int_op(0)); standard_flags(mov(int_op(0)), int_op(0), false, int_op(0)); return;
            case alu_op::tst: standard_flags(acc(accumulator), int_op(0), false, int_op(0)); return;
            case alu_op::rnd: {
                const auto [x, o] = round_value(acc(accumulator));
                finish(accumulator, x, reg_op(o), false, int_op(0), true, true, true);
                return;
            }
            case alu_op::addr: case alu_op::subr: {
                const MIR_reg_t half = compute(MIR_RSH, reg_op(acc(accumulator)), int_op(1));
                const MIR_reg_t other = acc(accumulator ^ 1);
                const sum res = a.op == alu_op::addr ? addw(reg_op(half), reg_op(other), int_op(0), false) : subw(reg_op(half), reg_op(other), int_op(0), false);
                finish(accumulator, res.value, reg_op(res.overflow), true, reg_op(res.carry), true, true, false);
                return;
            }
            case alu_op::addl: case alu_op::subl: {
                // 2D +- S: V also when the shift changes the MSB.
                const MIR_reg_t v = acc(accumulator), other = acc(accumulator ^ 1);
                const MIR_reg_t twice = compute(MIR_LSH, reg_op(v), int_op(1));
                emit(MIR_LSH, reg_op(twice), reg_op(twice), int_op(64 - alu_width()));
                emit(MIR_RSH, reg_op(twice), reg_op(twice), int_op(64 - alu_width()));
                const MIR_reg_t top = compute(MIR_RSH, reg_op(v), int_op(alu_width() - 1)), below = compute(MIR_RSH, reg_op(v), int_op(alu_width() - 2));
                emit(MIR_XOR, reg_op(top), reg_op(top), reg_op(below));
                emit(MIR_AND, reg_op(top), reg_op(top), int_op(1));
                const sum res = a.op == alu_op::addl ? addw(reg_op(twice), reg_op(other), int_op(0), false) : subw(reg_op(twice), reg_op(other), int_op(0), false);
                emit(MIR_OR, reg_op(res.overflow), reg_op(res.overflow), reg_op(top));
                finish(accumulator, res.value, reg_op(res.overflow), true, reg_op(res.carry), true, true, false);
                return;
            }
            case alu_op::asl: shift_left(accumulator, acc(accumulator), 1); return;
            case alu_op::asr: shift_right(accumulator, acc(accumulator), 1); return;
            case alu_op::lsl: logical_shift(accumulator, true, 1); return;
            case alu_op::lsr: logical_shift(accumulator, false, 1); return;
            case alu_op::rol: case alu_op::ror: {
                const MIR_reg_t v = msp(accumulator), cin = get_flag(flag_c);
                const bool left_ = a.op == alu_op::rol;
                const MIR_reg_t carry = left_ ? compute(MIR_URSH, reg_op(v), int_op(part_width() - 1)) : compute(MIR_AND, reg_op(v), int_op(1));
                if (left_) emit(MIR_AND, reg_op(carry), reg_op(carry), int_op(1));
                MIR_reg_t result;
                if (left_) {
                    result = compute(MIR_LSH, reg_op(v), int_op(1));
                    emit(MIR_OR, reg_op(result), reg_op(result), reg_op(cin));
                    emit(MIR_AND, reg_op(result), reg_op(result), int_op(part_mask()));
                } else {
                    result = compute(MIR_URSH, reg_op(v), int_op(1));
                    const MIR_reg_t c = compute(MIR_LSH, reg_op(cin), int_op(part_width() - 1));
                    emit(MIR_OR, reg_op(result), reg_op(result), reg_op(c));
                }
                set_msp(accumulator, result);
                logic_flags(result);
                emit(MIR_MOV, reg_op(put_flag(flag_c)), reg_op(carry));
                return;
            }
            case alu_op::and_: case alu_op::or_: case alu_op::eor: {
                // A register's word (its datum in SA mode) with the MSP.
                const MIR_reg_t register_word = get_data(jj_index[a.source & 3]), s = sixteen() ? datum(register_word) : register_word, v = msp(accumulator);
                const MIR_reg_t result = compute(a.op == alu_op::and_ ? MIR_AND : a.op == alu_op::or_ ? MIR_OR : MIR_XOR, reg_op(v), reg_op(s));
                emit(MIR_AND, reg_op(result), reg_op(result), int_op(part_mask()));
                set_msp(accumulator, result);
                logic_flags(result);
                return;
            }
            case alu_op::not_: {
                const MIR_reg_t v = msp(accumulator);
                const MIR_reg_t result = compute(MIR_XOR, reg_op(v), int_op(part_mask()));
                set_msp(accumulator, result);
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
                const sum res = subw(reg_op(y), reg_op(x), int_op(0), false);
                const MIR_reg_t transfer = compute(MIR_LE, reg_op(res.value), int_op(0));
                const MIR_reg_t a0 = get_acc(0), b = put_acc(1);
                const MIR_label_t skip = label();
                branch_if_zero(skip, reg_op(transfer));
                emit(MIR_MOV, reg_op(b), reg_op(a0));
                place(skip);
                emit(MIR_XOR, reg_op(put_flag(flag_c)), reg_op(transfer), int_op(1));
                return;
            }
        }
    }

    // ASL/ASR by a constant (the bit-field unit, no saturation): V when bit W-1 changes during the
    // shift, C the last bit out (none for a zero count).
    void shift_left(u32 accumulator, MIR_reg_t source, u32 count, bool c_affected = true) {
        const u32 w = alu_width();
        if (!count) {
            const MIR_reg_t v = mov(reg_op(source));
            set_acc(accumulator, v);
            standard_flags(v, int_op(0), c_affected, int_op(0));
            return;
        }
        MIR_reg_t result, carry, overflow;
        if (count < w) {
            result = compute(MIR_LSH, reg_op(source), int_op(count));
            emit(MIR_LSH, reg_op(result), reg_op(result), int_op(64 - w));
            emit(MIR_RSH, reg_op(result), reg_op(result), int_op(64 - w));
            carry = compute(MIR_URSH, reg_op(source), int_op(w - count));
            emit(MIR_AND, reg_op(carry), reg_op(carry), int_op(1));
            const MIR_reg_t top = compute(MIR_RSH, reg_op(source), int_op(w - 1 - count));
            emit(MIR_ADD, reg_op(top), reg_op(top), int_op(1));
            overflow = compute(MIR_UGT, reg_op(top), int_op(1));
        } else {
            result = mov(int_op(0));
            carry = count == w ? compute(MIR_AND, reg_op(source), int_op(1)) : mov(int_op(0));
            const MIR_reg_t s = compute(MIR_ADD, reg_op(source), int_op(1));
            overflow = compute(MIR_UGT, reg_op(s), int_op(1));
        }
        set_acc(accumulator, result);
        standard_flags(result, reg_op(overflow), c_affected, reg_op(carry));
    }

    void shift_right(u32 accumulator, MIR_reg_t source, u32 count, bool c_affected = true) {
        const MIR_reg_t result = compute(MIR_RSH, reg_op(source), int_op(std::min(count, 63u)));
        MIR_reg_t carry;
        if (!count) carry = mov(int_op(0));
        else if (count <= alu_width()) {
            carry = compute(MIR_URSH, reg_op(source), int_op(count - 1));
            emit(MIR_AND, reg_op(carry), reg_op(carry), int_op(1));
        } else carry = compute(MIR_URSH, reg_op(source), int_op(63));
        set_acc(accumulator, result);
        standard_flags(result, int_op(0), c_affected, reg_op(carry));
    }

    // LSL/LSR on the MSP (a part's bits): zeros enter, C the last bit out.
    void logical_shift(u32 accumulator, bool left_, u32 count) {
        const u32 p = part_width();
        const MIR_reg_t v = msp(accumulator);
        const MIR_reg_t carry = mov(int_op(0));
        if (count && count <= p) {
            emit(MIR_URSH, reg_op(carry), reg_op(v), int_op(left_ ? p - count : count - 1));
            emit(MIR_AND, reg_op(carry), reg_op(carry), int_op(1));
        }
        MIR_reg_t result;
        if (count < p) {
            if (left_) {
                result = compute(MIR_LSH, reg_op(v), int_op(count));
                emit(MIR_AND, reg_op(result), reg_op(result), int_op(part_mask()));
            } else result = compute(MIR_URSH, reg_op(v), int_op(count));
        } else result = mov(int_op(0));
        set_msp(accumulator, result);
        logic_flags(result);
        emit(MIR_MOV, reg_op(put_flag(flag_c)), reg_op(carry));
    }

    // ASL: V when the bits shifted through bit W-1 are not all the sign, C the last bit out (none
    // for a zero count).
    void shift_left_by(u32 accumulator, MIR_reg_t source, MIR_reg_t count, bool c_affected) {
        const u32 w = alu_width();
        const MIR_reg_t moved = compute(MIR_LSH, reg_op(source), reg_op(count));
        const MIR_reg_t result = compute(MIR_LSH, reg_op(moved), int_op(64 - w));
        emit(MIR_RSH, reg_op(result), reg_op(result), int_op(64 - w));
        // Bits W-1 down to W-1-count must all be the sign (every bit, past W-1).
        const MIR_reg_t amount = mov(int_op(w - 1));
        emit(MIR_SUB, reg_op(amount), reg_op(amount), reg_op(count));
        const MIR_reg_t below = compute(MIR_RSH, reg_op(amount), int_op(63));
        emit(MIR_XOR, reg_op(below), reg_op(below), int_op(-1));
        emit(MIR_AND, reg_op(amount), reg_op(amount), reg_op(below));
        const MIR_reg_t top = compute(MIR_RSH, reg_op(source), reg_op(amount));
        emit(MIR_ADD, reg_op(top), reg_op(top), int_op(1));
        const MIR_reg_t overflow = compute(MIR_UGT, reg_op(top), int_op(1));
        const MIR_reg_t carry = compute(MIR_URSH, reg_op(moved), int_op(w));
        emit(MIR_AND, reg_op(carry), reg_op(carry), int_op(1));
        const MIR_reg_t moved_any = compute(MIR_NE, reg_op(count), int_op(0));
        emit(MIR_AND, reg_op(carry), reg_op(carry), reg_op(moved_any));
        set_acc(accumulator, result);
        standard_flags(result, reg_op(overflow), c_affected, reg_op(carry));
    }

    // ASR: C the last bit out (the sign past bit W-1, none for a zero count); never V.
    void shift_right_by(u32 accumulator, MIR_reg_t source, MIR_reg_t count, bool c_affected) {
        const MIR_reg_t result = compute(MIR_RSH, reg_op(source), reg_op(count));
        const MIR_reg_t carry = compute(MIR_LSH, reg_op(source), int_op(1));
        emit(MIR_RSH, reg_op(carry), reg_op(carry), reg_op(count));
        emit(MIR_AND, reg_op(carry), reg_op(carry), int_op(1));
        set_acc(accumulator, result);
        standard_flags(result, int_op(0), c_affected, reg_op(carry));
    }

    // LSL/LSR on the MSP: zeros enter, C the last bit out (none for a zero count or past the part).
    void logical_shift_by(u32 accumulator, bool left_, MIR_reg_t count) {
        const MIR_reg_t v = msp(accumulator);
        MIR_reg_t result, carry;
        if (left_) {
            const MIR_reg_t moved = compute(MIR_LSH, reg_op(v), reg_op(count));
            result = compute(MIR_AND, reg_op(moved), int_op(part_mask()));
            carry = compute(MIR_URSH, reg_op(moved), int_op(part_width()));
            emit(MIR_AND, reg_op(carry), reg_op(carry), int_op(1));
        } else {
            const MIR_reg_t moved = compute(MIR_LSH, reg_op(v), int_op(1));
            emit(MIR_URSH, reg_op(moved), reg_op(moved), reg_op(count));
            carry = compute(MIR_AND, reg_op(moved), int_op(1));
            result = compute(MIR_URSH, reg_op(moved), int_op(1));
        }
        set_msp(accumulator, result);
        logic_flags(result);
        emit(MIR_MOV, reg_op(put_flag(flag_c)), reg_op(carry));
    }

    // The three-bit register selectors of the shift and bit-field instructions: SSS/sss A1, B1, X0,
    // Y0, X1, Y1 (2-7); qqq has A0 and B0 in place of A1 and B1. The registers' 24 bits as they are.
    MIR_reg_t sss_register(u32 sss) {
        switch (sss) {
            case 2: case 3: { const MIR_reg_t v = compute(MIR_URSH, reg_op(get_acc(sss & 1)), int_op(24)); emit(MIR_AND, reg_op(v), reg_op(v), int_op(0xffffff)); return v; }
            case 4: return get_data(0);
            case 5: return get_data(2);
            case 6: return get_data(1);
            default: return get_data(3);
        }
    }

    MIR_reg_t qqq_register(u32 qqq) {
        if (qqq == 2 || qqq == 3) return compute(MIR_AND, reg_op(get_acc(qqq & 1)), int_op(0xffffff));
        return sss_register(qqq);
    }

    // A six-bit count or field of a register's word, from its datum in SA mode.
    MIR_reg_t control_field(MIR_reg_t word, u32 low) {
        const MIR_reg_t v = compute(MIR_URSH, reg_op(word), int_op((sixteen() ? 8 : 0) + low));
        emit(MIR_AND, reg_op(v), reg_op(v), int_op(63));
        return v;
    }

    // NORM Rn,D: one normalization step from the current E, U and Z: ASL and Rn-1 when the extension
    // is not in use, the value unnormalized and not zero; ASR and Rn+1 when the extension is in use;
    // otherwise nothing. C is unaffected.
    void emit_norm(const instruction &ins) {
        const u32 rn = ins.a & 7, d = ins.b & 1;
        const MIR_reg_t e = flag_E(get_flag(flag_e)), u = flag_U(get_flag(flag_e)), z = mov(reg_op(get_flag(flag_z)));
        const MIR_reg_t address = get_r(rn), source = acc(d);
        const MIR_label_t right = label(), done = label();
        branch(MIR_BNE, right, reg_op(e), int_op(0));
        branch(MIR_BEQ, done, reg_op(u), int_op(0));
        branch(MIR_BNE, done, reg_op(z), int_op(0));
        if (!agu(rn)) fault(core::fault::mode);
        else {
            const MIR_reg_t v = modify(rn, address, 0, -1);
            shift_left(d, source, 1, false);
            emit(MIR_MOV, reg_op(put_r(rn)), reg_op(v));
        }
        jmp(done);
        place(right);
        if (!agu(rn)) fault(core::fault::mode);
        else {
            const MIR_reg_t v = modify(rn, address, 0, 1);
            shift_right(d, source, 1, false);
            emit(MIR_MOV, reg_op(put_r(rn)), reg_op(v));
        }
        place(done);
    }

    // NORMF S,D: right by the signed count in S (its datum in SA mode), left when it is negative (C
    // unaffected).
    void emit_normf(const instruction &ins) {
        const u32 accumulator = ins.b & 1;
        const MIR_reg_t raw = sss_register(ins.a);
        MIR_reg_t count;
        if (sixteen()) {
            count = compute(MIR_LSH, reg_op(raw), int_op(40));
            emit(MIR_RSH, reg_op(count), reg_op(count), int_op(48));
        } else count = sext(reg_op(raw), 24);
        const MIR_reg_t source = acc(accumulator);
        const MIR_label_t left_ = label(), done = label();
        branch(MIR_BLT, left_, reg_op(count), int_op(0));
        {
            const MIR_reg_t n = mov(reg_op(count));
            const MIR_label_t fits = label();
            branch(MIR_BLE, fits, reg_op(n), int_op(63));
            emit(MIR_MOV, reg_op(n), int_op(63));
            place(fits);
            shift_right_by(accumulator, source, n, false);
        }
        jmp(done);
        place(left_);
        {
            const MIR_reg_t n = temp();
            emit(MIR_NEG, reg_op(n), reg_op(count));
            const MIR_label_t fits = label();
            branch(MIR_BLE, fits, reg_op(n), int_op(63));
            emit(MIR_MOV, reg_op(n), int_op(63));
            place(fits);
            shift_left_by(accumulator, source, n, false);
        }
        place(done);
    }

    MIR_reg_t leading_zeros(MIR_reg_t v) {
        const MIR_reg_t x = mov(reg_op(v)), n = mov(int_op(0));
        for (u32 s : {32u, 16u, 8u, 4u, 2u, 1u}) {
            const MIR_reg_t top = compute(MIR_URSH, reg_op(x), int_op(64 - s));
            const MIR_reg_t step = compute(MIR_EQ, reg_op(top), int_op(0));
            emit(MIR_MUL, reg_op(step), reg_op(step), int_op(s));
            emit(MIR_ADD, reg_op(n), reg_op(n), reg_op(step));
            emit(MIR_LSH, reg_op(x), reg_op(x), reg_op(step));
        }
        const MIR_reg_t zero = compute(MIR_EQ, reg_op(x), int_op(0));
        emit(MIR_ADD, reg_op(n), reg_op(n), reg_op(zero));
        return n;
    }

    // CLB S,D: nine minus the run of leading bits equal to the MSB, as an integer in D's MSP (the
    // extension sign-extended, the LSP cleared); zero for a zero source. N and Z from the part, V
    // cleared.
    void emit_clb(const instruction &ins) {
        const MIR_reg_t sv = acc(ins.a & 1);
        const MIR_reg_t x = compute(MIR_RSH, reg_op(sv), int_op(63));
        emit(MIR_XOR, reg_op(x), reg_op(x), reg_op(sv));
        const MIR_reg_t result = mov(int_op(73 - static_cast<i64>(alu_width())));
        emit(MIR_SUB, reg_op(result), reg_op(result), reg_op(leading_zeros(x)));
        {
            const MIR_label_t nonzero = label();
            branch(MIR_BNE, nonzero, reg_op(sv), int_op(0));
            emit(MIR_MOV, reg_op(result), int_op(0));
            place(nonzero);
        }
        set_acc(ins.b & 1, compute(MIR_LSH, reg_op(result), int_op(part_width())));
        const MIR_reg_t word = compute(MIR_AND, reg_op(result), int_op(part_mask()));
        logic_flags(word);
    }

    // MERGE S,D: {S[11:0], D[35:24]} into D's MSP ({S[15:8], D[39:32]} in SA mode); N and Z from it,
    // V cleared.
    void emit_merge(const instruction &ins) {
        const u32 accumulator = ins.b & 1, half = part_width() / 2;
        const MIR_reg_t raw = sss_register(ins.a);
        const MIR_reg_t s = sixteen() ? compute(MIR_URSH, reg_op(raw), int_op(8)) : mov(reg_op(raw));
        emit(MIR_AND, reg_op(s), reg_op(s), int_op((static_cast<i64>(1) << half) - 1));
        emit(MIR_LSH, reg_op(s), reg_op(s), int_op(half));
        const MIR_reg_t v = msp(accumulator);
        emit(MIR_AND, reg_op(v), reg_op(v), int_op((static_cast<i64>(1) << half) - 1));
        emit(MIR_OR, reg_op(s), reg_op(s), reg_op(v));
        set_msp(accumulator, s);
        logic_flags(s);
    }
    // EXTRACT(U)/INSERT: the control word (#CO, or a register) holds the field width in bits 17-12
    // and its offset in bits 5-0 (21-16 and 13-8 in SA mode). A zero width is an empty field.
    struct bit_field { MIR_reg_t width, offset, mask; };
    bit_field field_control(const instruction &ins) {
        const MIR_reg_t control = (ins.flags & 2) ? mov(int_op(ins.imm & 0xffffff)) : sss_register(ins.a);
        bit_field layout;
        layout.width = control_field(control, 12);
        layout.offset = control_field(control, 0);
        layout.mask = mov(int_op(1));
        emit(MIR_LSH, reg_op(layout.mask), reg_op(layout.mask), reg_op(layout.width));
        emit(MIR_SUB, reg_op(layout.mask), reg_op(layout.mask), int_op(1));
        return layout;
    }

    // EXTRACT(U) S2 field into D, right-aligned, sign- or zero-extended. C and V cleared.
    void emit_extract(const instruction &ins) {
        const bit_field layout = field_control(ins);
        const MIR_reg_t field = compute(MIR_AND, reg_op(acc(ins.c & 1)), int_op(width_mask()));
        emit(MIR_URSH, reg_op(field), reg_op(field), reg_op(layout.offset));
        emit(MIR_AND, reg_op(field), reg_op(field), reg_op(layout.mask));
        if (!(ins.flags & 1)) {
            // Signed: the field's top bit extends it (an empty field stays zero).
            const MIR_reg_t up = mov(int_op(64));
            emit(MIR_SUB, reg_op(up), reg_op(up), reg_op(layout.width));
            emit(MIR_LSH, reg_op(field), reg_op(field), reg_op(up));
            emit(MIR_RSH, reg_op(field), reg_op(field), reg_op(up));
        }
        const MIR_reg_t result = sext(reg_op(field), alu_width());
        set_acc(ins.b & 1, result);
        standard_flags(result, int_op(0), true, int_op(0));
    }

    // INSERT: S1's low bits placed at the offset in D, D's other bits kept. C and V cleared. In SA
    // mode the word is the datum and the offset carries a bias of 16 (a negative place shifts right).
    void emit_insert(const instruction &ins) {
        const bit_field layout = field_control(ins);
        const MIR_reg_t raw = qqq_register(ins.c);
        const MIR_reg_t placed = compute(MIR_AND, reg_op(sixteen() ? datum(raw) : raw), reg_op(layout.mask));
        const MIR_reg_t place_mask = mov(reg_op(layout.mask));
        if (sixteen()) {
            const MIR_reg_t place = compute(MIR_SUB, reg_op(layout.offset), int_op(16));
            const MIR_reg_t negative = compute(MIR_LT, reg_op(place), int_op(0)), all = temp();
            emit(MIR_NEG, reg_op(all), reg_op(negative));
            const MIR_reg_t right = temp();
            emit(MIR_NEG, reg_op(right), reg_op(place));
            emit(MIR_AND, reg_op(right), reg_op(right), reg_op(all));
            const MIR_reg_t left_ = compute(MIR_XOR, reg_op(all), int_op(-1));
            emit(MIR_AND, reg_op(left_), reg_op(left_), reg_op(place));
            for (const MIR_reg_t v : {placed, place_mask}) {
                emit(MIR_LSH, reg_op(v), reg_op(v), reg_op(left_));
                emit(MIR_URSH, reg_op(v), reg_op(v), reg_op(right));
            }
        } else {
            emit(MIR_LSH, reg_op(placed), reg_op(placed), reg_op(layout.offset));
            emit(MIR_LSH, reg_op(place_mask), reg_op(place_mask), reg_op(layout.offset));
        }
        emit(MIR_AND, reg_op(place_mask), reg_op(place_mask), int_op(width_mask()));
        const MIR_reg_t kept = compute(MIR_XOR, reg_op(place_mask), int_op(-1));
        emit(MIR_AND, reg_op(kept), reg_op(kept), reg_op(acc(ins.b & 1)));
        emit(MIR_AND, reg_op(kept), reg_op(kept), int_op(width_mask()));
        emit(MIR_AND, reg_op(placed), reg_op(placed), reg_op(place_mask));
        emit(MIR_OR, reg_op(kept), reg_op(kept), reg_op(placed));
        const MIR_reg_t result = sext(reg_op(kept), alu_width());
        set_acc(ins.b & 1, result);
        standard_flags(result, int_op(0), true, int_op(0));
    }

    // MPY/MAC/MPYR/MACR: C is unaffected. DMAC shifts the accumulator right by a part first.
    void multiply(u32 accumulator, MIR_reg_t product, u32 flags, bool saturable, u32 accumulate_shift = 0) {
        MIR_reg_t prod = product;
        if (flags & 4) {
            prod = temp();
            emit(MIR_NEG, reg_op(prod), reg_op(product));
        }
        MIR_reg_t value = prod;
        const MIR_reg_t overflow = mov(int_op(0));
        if (flags & 2) {
            MIR_reg_t a = acc(accumulator);
            if (accumulate_shift) a = compute(MIR_RSH, reg_op(a), int_op(accumulate_shift));
            const auto [v, o] = addw_value(reg_op(a), reg_op(prod));
            value = v;
            emit(MIR_MOV, reg_op(overflow), reg_op(o));
        }
        if (flags & 1) {
            const auto [x, o] = round_value(value);
            value = x;
            emit(MIR_OR, reg_op(overflow), reg_op(overflow), reg_op(o));
        }
        finish(accumulator, value, reg_op(overflow), false, int_op(0), true, saturable, flags & 1);
    }

    // A multiplier input from X0, X1, Y0, Y1: its datum in SA mode.
    MIR_reg_t multiplicand(u32 i, bool is_unsigned) {
        if (sixteen()) return is_unsigned ? datum(get_data(i)) : sext(reg_op(datum(get_data(i))), 16);
        return is_unsigned ? mov(reg_op(get_data(i))) : sext(reg_op(get_data(i)), 24);
    }

    // The fractional product of two of them: the integer product shifted left once.
    MIR_reg_t product(u32 i, u32 j, bool i_unsigned, bool j_unsigned) {
        const MIR_reg_t p = compute(MIR_MUL, reg_op(multiplicand(i, i_unsigned)), reg_op(multiplicand(j, j_unsigned)));
        emit(MIR_LSH, reg_op(p), reg_op(p), int_op(1));
        return p;
    }

    // MPY/MAC (+-)S,#n,D: S times 2^-n.
    void emit_multiply_n(const instruction &ins) {
        const MIR_reg_t s = multiplicand(qq_n_index[ins.a & 3], false);
        const u32 n = ins.imm & 31, p = part_width();
        const MIR_reg_t prod = n <= p ? compute(MIR_LSH, reg_op(s), int_op(p - n)) : compute(MIR_RSH, reg_op(s), int_op(n - p));
        multiply(ins.b & 1, prod, ins.flags, true);
    }

    // MPYI/MACI/MPYRI/MACRI #xxxx,S,D (a 16-bit immediate in SA mode).
    void emit_multiply_imm(const instruction &ins) {
        const i64 imm = sixteen() ? static_cast<i64>(static_cast<i16>(ins.imm & 0xffff)) : static_cast<i64>(static_cast<i32>((ins.imm & 0xffffff) << 8)) >> 8;
        const MIR_reg_t prod = compute(MIR_MUL, reg_op(multiplicand(jj_index[ins.a & 3], false)), int_op(imm * 2));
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
        multiply(ins.b & 1, product(p[0], p[1], mode == 3, mode >= 2), ((ins.flags & 1) ? 4u : 0u) | 2u, mode == 0, part_width());
    }

    // LRA: PC plus a displacement or Rn, into a register.
    void emit_lra(const instruction &ins, u32 pc) {
        MIR_reg_t v;
        if (ins.a) {
            v = compute(MIR_ADD, reg_op(get_r(ins.b & 7)), int_op(pc));
            emit(MIR_AND, reg_op(v), reg_op(v), int_op(0xffffff));
        } else v = mov(int_op((pc + ins.target) & 0xffffff));
        write_register(ins.c, v);
    }

    // VSL S,i,L:ea: X:ea = S1, Y:ea = S0 shifted left with i entering the LSB (the accumulator's
    // bits as they are, not through the bus): X written first, then Y, then the update.
    void emit_vsl(const instruction &ins) {
        address_t address;
        if (!address_of(ins.at, address)) return;
        const MIR_reg_t a = get_acc(ins.a & 1);
        const MIR_reg_t high = compute(MIR_RSH, reg_op(a), int_op(24));
        emit(MIR_AND, reg_op(high), reg_op(high), int_op(0xffffff));
        const MIR_reg_t low = compute(MIR_AND, reg_op(a), int_op(0x7fffff));
        emit(MIR_LSH, reg_op(low), reg_op(low), int_op(1));
        emit(MIR_OR, reg_op(low), reg_op(low), int_op(ins.b & 1));
        store_data(false, address, high);
        store_data(true, address, low);
        apply(address);
    }

    // A full accumulator onto both buses (48 bits, 32 in SA mode): S latched as for one word, the
    // value limited (L set) when its integer portion is in use, shifted by the scaling mode.
    void read_accumulator_long(u32 accumulator, MIR_reg_t &high, MIR_reg_t &low) {
        const MIR_reg_t v = acc(accumulator);
        latch_scaling(v);
        const MIR_reg_t lim = put_flag(flag_l);
        const MIR_reg_t scaled = scaling() == 1 ? compute(MIR_RSH, reg_op(v), int_op(1)) : scaling() == 2 ? compute(MIR_LSH, reg_op(v), int_op(1)) : mov(reg_op(v));
        if (sixteen()) {
            // Bits 31-16 sign-extended to 24 bits, and bits 15-0.
            high = compute(MIR_LSH, reg_op(scaled), int_op(32));
            emit(MIR_RSH, reg_op(high), reg_op(high), int_op(48));
            emit(MIR_AND, reg_op(high), reg_op(high), int_op(0xffffff));
            low = compute(MIR_AND, reg_op(scaled), int_op(0xffff));
        } else {
            high = compute(MIR_URSH, reg_op(scaled), int_op(24));
            emit(MIR_AND, reg_op(high), reg_op(high), int_op(0xffffff));
            low = compute(MIR_AND, reg_op(scaled), int_op(0xffffff));
        }
        const MIR_reg_t e = compute(MIR_RSH, reg_op(v), int_op(integer_low()));
        emit(MIR_ADD, reg_op(e), reg_op(e), int_op(1));
        const MIR_label_t done = label();
        branch(MIR_UBLE, done, reg_op(e), int_op(1));
        const MIR_reg_t neg = compute(MIR_URSH, reg_op(v), int_op(63));
        // $7FFFFF:$FFFFFF or $800000:$000000 ($007FFF:$FFFF or $FF8000:$0000 in SA mode).
        if (sixteen()) {
            emit(MIR_MUL, reg_op(high), reg_op(neg), int_op(0xff0001));
            emit(MIR_ADD, reg_op(high), reg_op(high), int_op(0x7fff));
        } else emit(MIR_ADD, reg_op(high), reg_op(neg), int_op(0x7fffff));
        emit(MIR_SUB, reg_op(low), reg_op(neg), int_op(1));
        emit(MIR_AND, reg_op(low), reg_op(low), int_op(sixteen() ? 0xffff : 0xffffff));
        emit(MIR_MOV, reg_op(lim), int_op(1));
        place(done);
    }

    // The L: pairs (table 12-15): A10, B10, X, Y, A, B, AB, BA; high is the X word, low the Y word.
    // In SA mode the registers' parts move their data.
    void read_long(u32 lll, MIR_reg_t &high, MIR_reg_t &low) {
        const auto word = [&](MIR_reg_t value) { return sixteen() ? datum(value) : mov(reg_op(value)); };
        switch (lll & 7) {
            case 0: case 1: high = msp(lll & 1); low = sixteen() ? datum(get_acc(lll & 1)) : compute(MIR_AND, reg_op(get_acc(lll & 1)), int_op(0xffffff)); return;
            case 2: high = word(get_data(1)); low = word(get_data(0)); return;
            case 3: high = word(get_data(3)); low = word(get_data(2)); return;
            case 4: case 5: read_accumulator_long(lll & 1, high, low); return;
            case 6: high = read_accumulator(0); low = read_accumulator(1); return;
            default: high = read_accumulator(1); low = read_accumulator(0); return;
        }
    }

    void write_long(u32 lll, MIR_reg_t high, MIR_reg_t low) {
        // A word into a register part: 24 bits, or in SA mode the datum into bits 23-8.
        const auto part = [&](MIR_reg_t v) {
            const MIR_reg_t s = compute(MIR_AND, reg_op(v), int_op(sixteen() ? 0xffff : 0xffffff));
            if (sixteen()) emit(MIR_LSH, reg_op(s), reg_op(s), int_op(8));
            return s;
        };
        switch (lll & 7) {
            case 0: case 1: {
                // A1:A0 (B1:B0), the extension kept.
                const MIR_reg_t h = part(high);
                emit(MIR_LSH, reg_op(h), reg_op(h), int_op(24));
                const MIR_reg_t l = part(low);
                const MIR_reg_t a = put_acc(lll & 1);
                emit(MIR_AND, reg_op(a), reg_op(a), int_op(~((static_cast<i64>(1) << 48) - 1)));
                emit(MIR_OR, reg_op(a), reg_op(a), reg_op(h));
                emit(MIR_OR, reg_op(a), reg_op(a), reg_op(l));
                return;
            }
            case 2: emit(MIR_MOV, reg_op(put_data(1)), reg_op(part(high))); emit(MIR_MOV, reg_op(put_data(0)), reg_op(part(low))); return;
            case 3: emit(MIR_MOV, reg_op(put_data(3)), reg_op(part(high))); emit(MIR_MOV, reg_op(put_data(2)), reg_op(part(low))); return;
            case 4: case 5: {
                // The 48-bit value (32 in SA mode), sign-extended.
                const u32 p = part_width();
                const MIR_reg_t v = compute(MIR_AND, reg_op(high), int_op(part_mask()));
                emit(MIR_LSH, reg_op(v), reg_op(v), int_op(p));
                const MIR_reg_t l = compute(MIR_AND, reg_op(low), int_op(part_mask()));
                emit(MIR_OR, reg_op(v), reg_op(v), reg_op(l));
                set_acc(lll & 1, sext(reg_op(v), 2 * p));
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
                case transfer::form::reg: p.value = mov(reg_op(register_value(tr.source))); break;
                case transfer::form::memory:
                    if (!address_of(tr.at, p.address)) return;
                    if (tr.load) p.value = load_data(tr.y, p.address, true);
                    else {
                        p.value = mov(reg_op(register_value(tr.reg)));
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
                for (u32 k = 0; k < 8; ++k) if (k != flag_u) get_flag(k);
                if (ins.condition_keeps_ccr) for (u32 k = 0; k < 8; ++k) if (k != flag_u) saved[k] = mov(reg_op(get_flag(k)));
                skip = label();
                const MIR_reg_t holds = condition(ins.condition);
                branch_if_zero(skip, reg_op(holds));
            }
            alu(ins.alu);
            if (ins.condition < 16 && ins.condition_keeps_ccr)
                for (u32 k = 0; k < 8; ++k) if (k != flag_u) emit(MIR_MOV, reg_op(put_flag(k)), reg_op(saved[k]));
            if (skip) place(skip);
        }
        for (u32 n = 0; n < 2; ++n) {
            const transfer &tr = ins.moves[n];
            auto &p = plan[n];
            switch (tr.kind) {
                case transfer::form::reg: write_register(tr.reg, p.value); break;
                case transfer::form::immediate: write_register(tr.reg, mov(int_op(tr.at.value & 0xffffff))); break;
                case transfer::form::short_immediate: write_short_immediate(tr.reg, tr.at.value); break;
                case transfer::form::memory:
                    if (tr.load) write_register(tr.reg, p.value);
                    else if (p.early) break;
                    else if (p.placed) emit(MIR_MOV, ram(p.at), reg_op(p.value));
                    else store_data(tr.y, p.address, p.value);
                    break;
                case transfer::form::long_memory:
                    if (tr.load) write_long(tr.reg, p.value, p.value2);
                    else if (p.early) break;
                    else if (p.placed) {
                        emit(MIR_MOV, ram(p.at), reg_op(p.value));
                        emit(MIR_MOV, ram(p.at2), reg_op(p.value2));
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
            if (!moved) emit(MIR_MOV, reg_op(put_r(u.rn)), reg_op(u.updated));
        }
    }

    void apply(const address_t &a) { if (a.update) emit(MIR_MOV, reg_op(put_r(a.rn)), reg_op(a.updated)); }

    MIR_reg_t cond_reg{};
    void emit_bit_branch(const instruction &ins) {
        const MIR_reg_t value = read_operand(ins.at, ins.c, true);
        const MIR_reg_t bit = compute(MIR_URSH, reg_op(value), int_op(ins.b));
        emit(MIR_AND, reg_op(bit), reg_op(bit), int_op(1));
        if (!(ins.flags & 1)) emit(MIR_XOR, reg_op(bit), reg_op(bit), int_op(1));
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
        const MIR_reg_t tested = compute(MIR_URSH, reg_op(value), int_op(ins.b));
        emit(MIR_AND, reg_op(tested), reg_op(tested), int_op(1));
        if (ins.a != 3) {
            const MIR_reg_t changed = ins.a == 0 ? compute(MIR_AND, reg_op(value), int_op(~static_cast<i64>(mask))) : ins.a == 1 ? compute(MIR_OR, reg_op(value), int_op(mask)) :
                                                                                      compute(MIR_XOR, reg_op(value), int_op(mask));
            if (early) emit(MIR_MOV, ram({place_t::ram, true, true, window_offset(ins.c == 1), address.reg, 0, 4}), reg_op(changed));
            else if (placed) emit(MIR_MOV, ram(at), reg_op(changed));
            else if (in_memory) store_data(ins.c == 1, address, changed);
            else write_register(ins.at.value, changed);
        }
        emit(MIR_MOV, reg_op(put_flag(flag_c)), reg_op(tested));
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
        else if (address.dynamic && may_interpret()) emit(MIR_MOV, ram(dynamic_place(ins.c == 1, address.reg, interpret_exit(), false)), reg_op(v));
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
        const u32 accumulator = ins.b, imm = (ins.flags & 1) ? ins.imm & 0xffffff : ins.imm & 63;
        if (ins.a == 0 || ins.a == 4 || ins.a == 5) {
            const i64 s = bus_constant(imm);
            const sum res = ins.a == 0 ? addw(reg_op(acc(accumulator)), int_op(s), int_op(0), false) : subw(reg_op(acc(accumulator)), int_op(s), int_op(0), false);
            finish(accumulator, res.value, reg_op(res.overflow), true, reg_op(res.carry), ins.a != 5, true, false);
            return;
        }
        // AND (6), OR (2), EOR (3) on the MSP.
        const MIR_reg_t v = msp(accumulator);
        const MIR_reg_t result = compute(ins.a == 6 ? MIR_AND : ins.a == 2 ? MIR_OR : MIR_XOR, reg_op(v), int_op(sixteen() ? imm & 0xffff : imm));
        set_msp(accumulator, result);
        logic_flags(result);
    }

    void emit_tcc(const instruction &ins) {
        MIR_reg_t source{}, dest{}, rs{}, rd{};
        if (ins.flags & 1) {
            source = ins.a < 2 ? get_acc(ins.b ^ 1) : image(jjj_source(ins.a, ins.b));
            dest = put_acc(ins.b);
        }
        if (ins.flags & 2) {
            rs = get_r(ins.c & 7);
            rd = put_r(ins.imm & 7);
        }
        const MIR_label_t skip = label();
        const MIR_reg_t holds = condition(ins.condition & 15);
        branch_if_zero(skip, reg_op(holds));
        if (ins.flags & 1) emit(MIR_MOV, reg_op(dest), reg_op(source));
        if (ins.flags & 2) emit(MIR_MOV, reg_op(rd), reg_op(rs));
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
        const u32 accumulator = ins.b & 1, w = alu_width();
        const MIR_reg_t dv = acc(accumulator);
        const MIR_reg_t s = register_word(reg_op(get_data(jj_index[ins.a & 3])));
        const MIR_reg_t differ = compute(MIR_XOR, reg_op(dv), reg_op(s));
        emit(MIR_LT, reg_op(differ), reg_op(differ), int_op(0));
        const MIR_reg_t overflow = compute(MIR_URSH, reg_op(dv), int_op(w - 2));
        emit(MIR_XOR, reg_op(overflow), reg_op(overflow), reg_op(compute(MIR_URSH, reg_op(dv), int_op(w - 1))));
        emit(MIR_AND, reg_op(overflow), reg_op(overflow), int_op(1));
        const MIR_reg_t shifted = compute(MIR_LSH, reg_op(dv), int_op(1));
        emit(MIR_OR, reg_op(shifted), reg_op(shifted), reg_op(get_flag(flag_c)));
        const MIR_reg_t sh = sext(reg_op(shifted), w);
        const MIR_reg_t value = temp();
        const MIR_label_t subtract = label(), done = label();
        branch_if_zero(subtract, reg_op(differ));
        {
            const auto [v, o] = addw_value(reg_op(sh), reg_op(s));
            emit(MIR_MOV, reg_op(value), reg_op(v));
            jmp(done);
        }
        place(subtract);
        {
            const auto [v, o] = addw_value(reg_op(sh), reg_op(s), true);
            emit(MIR_MOV, reg_op(value), reg_op(v));
        }
        place(done);
        set_acc(accumulator, value);
        const MIR_reg_t sign = compute(MIR_URSH, reg_op(value), int_op(w - 1));
        emit(MIR_AND, reg_op(sign), reg_op(sign), int_op(1));
        emit(MIR_XOR, reg_op(put_flag(flag_c)), reg_op(sign), int_op(1));
        emit(MIR_MOV, reg_op(put_flag(flag_v)), reg_op(overflow));
        emit(MIR_OR, reg_op(put_flag(flag_l)), reg_op(get_flag(flag_l)), reg_op(overflow));
    }

    // CMPU: S2 - S1 as unsigned W-8 bit values, the extension ignored; a word S1 left-aligned and
    // zero-filled. V cleared.
    void emit_cmpu(const instruction &ins) {
        const u32 bits = alu_width() - 8;
        const i64 mask = (static_cast<i64>(1) << bits) - 1;
        const MIR_reg_t s2 = compute(MIR_AND, reg_op(acc(ins.b)), int_op(mask));
        MIR_reg_t s1;
        if (ins.a) {
            s1 = register_word(reg_op(get_data(jj_index[(ins.a - 4) & 3])));
            emit(MIR_AND, reg_op(s1), reg_op(s1), int_op(mask));
        } else s1 = compute(MIR_AND, reg_op(acc(ins.b ^ 1)), int_op(mask));
        const MIR_reg_t result = compute(MIR_SUB, reg_op(s2), reg_op(s1));
        emit(MIR_AND, reg_op(result), reg_op(result), int_op(mask));
        emit(MIR_UGT, reg_op(put_flag(flag_c)), reg_op(s1), reg_op(s2));
        emit(MIR_MOV, reg_op(put_flag(flag_v)), int_op(0));
        emit(MIR_EQ, reg_op(put_flag(flag_z)), reg_op(result), int_op(0));
        emit(MIR_URSH, reg_op(put_flag(flag_n)), reg_op(result), int_op(bits - 1));
    }

    void emit_inc_dec(const instruction &ins) {
        const sum res = ins.a ? subw(reg_op(acc(ins.b)), int_op(1), int_op(0), false) : addw(reg_op(acc(ins.b)), int_op(1), int_op(0), false);
        finish(ins.b, res.value, reg_op(res.overflow), true, reg_op(res.carry), true, true, false);
    }

    void emit_logic_ccr(const instruction &ins) {
        const bool orr = ins.flags & 1;
        for (u32 k = 0; k < 8; ++k) {
            if (k == flag_u || k == flag_e) continue;
            const bool set = (ins.imm >> k) & 1;
            if (orr) { if (set) emit(MIR_MOV, reg_op(put_flag(k)), int_op(1)); }
            else if (!set) emit(MIR_MOV, reg_op(put_flag(k)), int_op(0));
        }
        const bool e_set = (ins.imm >> flag_e) & 1, u_set = (ins.imm >> flag_u) & 1;
        if (orr ? (e_set || u_set) : (!e_set || !u_set)) {
            const MIR_reg_t s = get_flag(flag_e);
            MIR_reg_t e = flag_E(s), u = flag_U(s);
            if (orr) {
                if (e_set) e = mov(int_op(1));
                if (u_set) u = mov(int_op(1));
            } else {
                if (!e_set) e = mov(int_op(0));
                if (!u_set) u = mov(int_op(0));
            }
            set_eu(e, u);
        }
    }

    MIR_reg_t pull_return() {
        const bool sen = key().omr_bits & (1u << 20);
        const MIR_reg_t ssh = temp();
        const MIR_label_t slow = label(), done = label();
        const MIR_reg_t sp = mov(mem32(o_sp));
        const MIR_reg_t sc = mov(mem32(o_sc));
        const MIR_reg_t next_sc = compute(MIR_SUB, reg_op(sc), int_op(1));
        emit(MIR_AND, reg_op(next_sc), reg_op(next_sc), int_op(0x1f));
        MIR_reg_t slot, next_sp;
        if (!sen) {
            slot = compute(MIR_AND, reg_op(sp), int_op(15));
            branch(MIR_BEQ, slow, reg_op(slot), int_op(0));
            const MIR_reg_t p = compute(MIR_SUB, reg_op(slot), int_op(1));
            next_sp = compute(MIR_AND, reg_op(sp), int_op(0x30));
            emit(MIR_OR, reg_op(next_sp), reg_op(next_sp), reg_op(p));
        } else {
            branch(MIR_BEQ, slow, reg_op(sp), int_op(0));
            slot = compute(MIR_AND, reg_op(sp), int_op(15));
            next_sp = compute(MIR_SUB, reg_op(sp), int_op(1));
            emit(MIR_AND, reg_op(next_sp), reg_op(next_sp), int_op(0xffffff));
            const MIR_label_t no_fill = label();
            branch(MIR_UBGE, no_fill, reg_op(next_sc), int_op(2));
            branch(MIR_UBGT, slow, reg_op(next_sp), reg_op(next_sc));
            place(no_fill);
        }
        emit(MIR_MOV, reg_op(ssh), mem32(o_stack, slot, 8));
        emit(MIR_MOV, mem32(o_sp), reg_op(next_sp));
        emit(MIR_MOV, mem32(o_sc), reg_op(next_sc));
        jmp(done);
        place(slow);
        if (may_interpret()) jmp(interpret_exit());
        else {
            const MIR_reg_t res = temp();
            append(MIR_new_call_insn(ctx, 5, MIR_new_ref_op(ctx, proto_pull), MIR_new_ref_op(ctx, imp_pull), reg_op(res), reg_op(p_dsp), int_op(current_word())));
            const MIR_reg_t status = compute(MIR_URSH, reg_op(res), int_op(32));
            branch(MIR_BEQ, stop_exit(), reg_op(status), int_op(static_cast<i64>(helper_stopped)));
            emit(MIR_AND, reg_op(ssh), reg_op(res), int_op(0xffffff));
        }
        place(done);
        return ssh;
    }

    void leave_for(const node &n, MIR_reg_t next, bool same_mode = false) {
        flush();
        if (flow.in_loop(n.ctx) || vector_words) {
            const MIR_label_t other = label();
            branch(MIR_BNE, other, reg_op(next), int_op((n.pc + n.ins.words) & 0xffffff));
            leave_after_instruction(n);
            place(other);
        }
        if (!vector_words && flow.past_loop(n.ctx, (n.pc + n.ins.words) & 0xffffff)) {
            jump_from_loop_end(n, next);
            return;
        }
        jmp(same_mode ? chain_to_reg(next, n.ctx_after) : exit_to_reg(next, after_adjust(), exit::next));
    }

    // A taken jump, branch or RTS whose last word is at LA: the loop steps (LC down, or the loop ends at
    // LC 1), and the flow goes on to its target.
    void jump_from_loop_end(const node &n, MIR_reg_t target) {
        if (loop_active) loop_broken = true;
        flush();
        const MIR_reg_t res = temp();
        append(MIR_new_call_insn(ctx, 6, MIR_new_ref_op(ctx, proto_step), MIR_new_ref_op(ctx, imp_step), reg_op(res), reg_op(p_dsp), int_op((n.pc + n.ins.words) & 0xffffff),
                                 int_op(current_word())));
        const MIR_reg_t status = compute(MIR_URSH, reg_op(res), int_op(32));
        branch(MIR_BEQ, exit_to(n.pc, static_cast<i64>(cur_len - cur_index), exit::stopped), reg_op(status), int_op(static_cast<i64>(helper_stopped)));
        jmp(exit_to_reg(target, after_adjust(), exit::next));
        deferred.back().why = exit_why::step;
    }

    MIR_reg_t end_loop_status(bool checked = false) {
        const MIR_reg_t res = end_loop_result(checked);
        branch(MIR_BEQ, stop_exit(), reg_op(res), int_op(static_cast<i64>(helper_stopped)));
        return compute(MIR_EQ, reg_op(res), int_op(static_cast<i64>(helper_exit_after)));
    }

    // LF and FV from the top entry's SSL, then LA and LC from the one below, SP and SC back two.
    MIR_reg_t end_loop_result(bool checked = false) {
        const MIR_reg_t res = temp();
        const bool sen = key().omr_bits & (1u << 20);
        checked = checked && !sen;
        MIR_label_t slow{}, done{};
        if (!sen) {
            slow = label();
            done = label();
            const MIR_reg_t sp = mov(mem32(o_sp));
            const MIR_reg_t p = compute(MIR_AND, reg_op(sp), int_op(15));
            if (!checked) branch(MIR_UBLT, slow, reg_op(p), int_op(2));
            const MIR_reg_t top_ssl = mov(mem32(o_stack + 4, p, 8));
            const MIR_reg_t below = compute(MIR_SUB, reg_op(p), int_op(1));
            const MIR_reg_t la = mov(mem32(o_stack, below, 8)), lc = mov(mem32(o_stack + 4, below, 8));
            emit(MIR_MOV, mem32(o_sp), reg_op(compute(MIR_SUB, reg_op(sp), int_op(2))));
            const MIR_reg_t sc = compute(MIR_SUB, reg_op(mov(mem32(o_sc))), int_op(2));
            emit(MIR_AND, reg_op(sc), reg_op(sc), int_op(0x1f));
            emit(MIR_MOV, mem32(o_sc), reg_op(sc));
            const MIR_reg_t sr = compute(MIR_AND, reg_op(mov(mem32(o_sr))), int_op(~static_cast<i64>(sr_lf | sr_fv)));
            emit(MIR_AND, reg_op(top_ssl), reg_op(top_ssl), int_op(sr_lf | sr_fv));
            emit(MIR_OR, reg_op(sr), reg_op(sr), reg_op(top_ssl));
            emit(MIR_MOV, mem32(o_sr), reg_op(sr));
            emit(MIR_MOV, mem32(o_la), reg_op(la));
            if (resident) emit(MIR_MOV, reg_op(put(item_lc)), reg_op(lc));
            else emit(MIR_MOV, mem32(o_lc), reg_op(lc));
            const MIR_reg_t pending = compute(MIR_NE, reg_op(mov(mem8(o_pending))), int_op(0));
            emit(MIR_MUL, reg_op(res), reg_op(pending), int_op(static_cast<i64>(helper_exit_after)));
            if (checked) return res;
            jmp(done);
            place(slow);
        }
        append(MIR_new_call_insn(ctx, 5, MIR_new_ref_op(ctx, proto_end), MIR_new_ref_op(ctx, imp_end), reg_op(res), reg_op(p_dsp), int_op(current_word())));
        if (!sen) place(done);
        return res;
    }

    // ENDDO: the code after it runs outside the loop.
    void emit_enddo(const node &n) {
        if (loop_active) loop_broken = true;
        flush();
        const MIR_reg_t raised = end_loop_status(top_loop_guarded(n.ctx));
        if (n.ctx_after == dynamic_context) {
            leave_after_instruction(n);
            return;
        }
        const MIR_label_t stay = label();
        branch_if_zero(stay, reg_op(raised));
        leave_after_instruction(n);
        place(stay);
        fall_through(false);
    }

    // BRKcc: when the condition holds the loop ends and the code goes on at LA + 1 (LA as it was);
    // otherwise BRK falls through.
    void emit_brk(const node &n) {
        const instruction &ins = n.ins;
        const u32 next_pc = (n.pc + ins.words) & 0xffffff;
        if (loop_active) loop_broken = true;
        flush();
        const MIR_label_t stay = label();
        if (ins.condition < 16) branch_if_zero(stay, reg_op(condition(ins.condition)));
        if (flow.top_loop(n.ctx)) {
            const u32 next = (flow.contexts[n.ctx].frames.back().last + 1) & 0xffffff;
            const MIR_reg_t raised = end_loop_status(top_loop_guarded(n.ctx));
            if (next == next_pc) leave_after_instruction(n);
            else {
                const MIR_label_t go_on = label();
                branch_if_zero(go_on, reg_op(raised));
                jmp(exit_to(next, after_adjust(), exit::next));
                place(go_on);
                go(next, flow.pop(n.ctx), false);
            }
        } else {
            const MIR_reg_t next = mov(mem32(o_la));
            emit(MIR_ADD, reg_op(next), reg_op(next), int_op(1));
            emit(MIR_AND, reg_op(next), reg_op(next), int_op(0xffffff));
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

    const node &N(u32 i) const { return flow.nodes[i]; }
    void go(u32 pc, u32 context_index, bool leave) {
        pc &= 0xffffff;
        if (vector_words) {
            // A vector word's change of flow ends the fast interrupt, unless it is to the next word.
            if (pc == ((cur->pc + cur->ins.words) & 0xffffff)) vector_continue(*cur);
            else jmp(exit_to(pc, after_adjust(), exit::next));
            return;
        }
        if (!leave) {
            for (u32 k = 0; k < 2; ++k) if (trace_label[k] && pc == trace_pc[k] && context_index == trace_ctx[k]) {
                jmp(trace_label[k]);
                return;
            }
            if (auto it = flow.at.find({pc, context_index}); it != flow.at.end() && N(it->second).block != ~0u) {
                const node &to = N(it->second);
                const block &b = blocks[to.block];
                if (to.index == 0) {
                    const auto key = std::make_pair(cur_block, to.block);
                    if (spin_edges.count(key)) {
                        const MIR_reg_t at = compute(MIR_SUB, reg_op(mov(mem64(o_jit_base))), reg_op(left));
                        const MIR_reg_t skip = temp();
                        append(MIR_new_call_insn(ctx, 7, MIR_new_ref_op(ctx, proto_spin), MIR_new_ref_op(ctx, imp_spin), reg_op(skip),
                                             reg_op(p_dsp), reg_op(at), reg_op(left), int_op(spin_period[key])));
                        emit(MIR_SUB, reg_op(left), reg_op(left), reg_op(skip));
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
            jmp(chain_to(pc, context_index));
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
        const u32 next_pc = (n.pc + n.ins.words) & 0xffffff;
        if (n.ctx_after == dynamic_context) {
            jmp(exit_to(next_pc, after_adjust(), exit::next));
            return;
        }
        const u32 c = n.ctx_after;
        if (!flow.past_loop(c, next_pc)) {
            go(next_pc, c, leave);
            return;
        }
        if (flow.top_call(c)) {
            leave_after_instruction(n);
            return;
        }
        const auto &loops = flow.contexts[c].frames;
        const auto step_back = [&](MIR_reg_t count) {
            emit(MIR_SUB, reg_op(count), reg_op(count), int_op(1));
            emit(MIR_AND, reg_op(count), reg_op(count), int_op(address_mask()));
            if (!resident) emit(MIR_MOV, mem32(o_lc), reg_op(count));
        };
        if (loops.empty() && loop_active && !loop_broken) {
            const MIR_reg_t lc = put(item_lc);
            const auto back = [&] {
                emit(MIR_SUB, reg_op(lc), reg_op(lc), int_op(1));
                emit(MIR_AND, reg_op(lc), reg_op(lc), int_op(address_mask()));
                const MIR_reg_t sp = mov(mem32(o_sp));
                emit(MIR_AND, reg_op(sp), reg_op(sp), int_op(15));
                const MIR_reg_t top = mov(mem32(o_stack, sp, 8));
                if (!leave) {
                    const MIR_label_t other = label();
                    branch(MIR_BNE, other, reg_op(top), int_op(flow.ext_top));
                    jmp(loop_head);
                    place(other);
                }
                jmp(leave ? exit_to_reg(top, after_adjust(), exit::next) : chain_to_reg(top, c));
            };
            if (flow.ext_fv) {
                back();
                return;
            }
            const MIR_label_t again = label();
            branch(MIR_BNE, again, loop_count(lc), int_op(1));
            patching = false;
            loop_exit_stores();
            const u32 carried = dirty;
            dirty = 0;
            end_loop_call(n);
            jmp(exit_to(flow.ext_la + 1, after_adjust(), exit::next));
            dirty = carried;
            patching = true;
            place(again);
            back();
            return;
        }
        const MIR_reg_t count = resident ? put(item_lc) : mov(mem32(o_lc));
        if (loops.empty()) {
            const auto back_to_top = [&] {
                step_back(count);
                const MIR_reg_t sp = mov(mem32(o_sp));
                emit(MIR_AND, reg_op(sp), reg_op(sp), int_op(15));
                const MIR_reg_t top = mov(mem32(o_stack, sp, 8));
                if (flow.ext_top && !leave) {
                    const MIR_label_t other = label();
                    branch(MIR_BNE, other, reg_op(top), int_op(flow.ext_top));
                    go(flow.ext_top, c, false);
                    place(other);
                }
                jmp(leave ? exit_to_reg(top, after_adjust(), exit::next) : chain_to_reg(top, c));
            };
            if (flow.ext_fv) {
                back_to_top();
                return;
            }
            const MIR_label_t again = label();
            branch(MIR_BNE, again, loop_count(count), int_op(1));
            end_loop_call(n);
            jmp(exit_to(flow.ext_la + 1, after_adjust(), exit::next));
            place(again);
            back_to_top();
            return;
        }
        const frame l = loops.back();
        if (loop_active && !loop_broken) {
            const MIR_reg_t lc = put(item_lc);
            const auto back = [&] {
                emit(MIR_SUB, reg_op(lc), reg_op(lc), int_op(1));
                emit(MIR_AND, reg_op(lc), reg_op(lc), int_op(address_mask()));
                if (leave) jmp(exit_to(l.top, after_adjust(), exit::next));
                else jmp(loop_head);
            };
            if (l.forever) {
                back();
                return;
            }
            const MIR_label_t again = label();
            branch(MIR_BNE, again, loop_count(lc), int_op(1));
            patching = false;
            loop_exit_stores();
            const u32 carried = dirty;
            dirty = 0;
            end_loop_call(n, loop_guarded(l));
            go(l.last + 1, flow.pop(c), leave);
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
        branch(MIR_BNE, again, loop_count(count), int_op(1));
        end_loop_call(n, loop_guarded(l));
        go(l.last + 1, flow.pop(c), leave);
        place(again);
        step_back(count);
        go(l.top, c, leave);
    }

    void end_loop_call(const node &n, bool checked = false) {
        const MIR_reg_t res = end_loop_result(checked);
        branch(MIR_BEQ, exit_to(n.pc, static_cast<i64>(cur_len - cur_index), exit::stopped), reg_op(res), int_op(static_cast<i64>(helper_stopped)));
        const MIR_label_t fine = label();
        branch(MIR_BNE, fine, reg_op(res), int_op(static_cast<i64>(helper_exit_after)));
        jmp(exit_to(n.pc + n.ins.words, after_adjust(), exit::next));
        place(fine);
    }

    // REP: LC holds the count, one less each pass, and its old value after the last.
    void emit_rep_body(const node &n) {
        const instruction &ins = n.body;
        if (changes_mode(ins)) {
            mode_change_access(ins);
            mark_leave(mov(int_op(1)));
            return;
        }
        switch (ins.kind) {
            // An exception source: the exception waits for the REP's end.
            case op::illegal: raise_illegal(n.body_pc); mark_leave(mov(int_op(1))); return;
            case op::cache:
                if (!(sr_mode() & sr_ce)) {
                    raise_illegal(n.body_pc);
                    mark_leave(mov(int_op(1)));
                    return;
                }
                break;
            case op::debug: {
                mark_leave(mov(int_op(0)));
                MIR_label_t skip{};
                if (ins.condition < 16) {
                    skip = label();
                    branch_if_zero(skip, reg_op(condition(ins.condition)));
                }
                emit(MIR_MOV, mem8(o_halted), int_op(1));
                emit(MIR_MOV, reg_op(leave_after), int_op(1));
                if (skip) place(skip);
                return;
            }
            default: break;
        }
        emit_operation(ins, n.body_pc);
    }

    void set_lc(MIR_reg_t v) {
        if (resident) emit(MIR_MOV, reg_op(put(item_lc)), reg_op(v));
        else emit(MIR_MOV, mem32(o_lc), reg_op(v));
    }

    void step_lc(MIR_op_t mask) {
        const MIR_reg_t lc = resident ? put(item_lc) : mov(mem32(o_lc));
        emit(MIR_SUB, reg_op(lc), reg_op(lc), int_op(1));
        emit(MIR_AND, reg_op(lc), reg_op(lc), mask);
        if (!resident) emit(MIR_MOV, mem32(o_lc), reg_op(lc));
    }

    void emit_rep(const node &n, bool last) {
        const instruction &ins = n.ins;
        rep_state st;
        st.pc = n.body_pc;
        st.word = n.body_word;
        const MIR_label_t head = label(), done = label();
        if (n.rep_resume) {
            if (loop_active) loop_broken = true;
            flush();
            emit(MIR_ADD, reg_op(left), reg_op(left), int_op(1));
            st.remaining = mov(mem32(o_repeat_left));
            st.saved = mov(mem32(o_saved_lc));
        } else {
            if (loop_active) loop_broken = true;
            const MIR_reg_t count = read_operand(ins.at, ins.c, true);
            if (n.body_fetch_fault) {
                emit_stop(core::fault::program_address);
                return;
            }
            flush();
            st.remaining = compute(MIR_AND, reg_op(count), int_op(address_mask()));
            st.saved = resident ? mov(reg_op(get(item_lc))) : mov(mem32(o_lc));
            set_lc(st.remaining);
            emit(MIR_MOV, mem32(o_repeat_pc), int_op(st.pc));
            emit(MIR_MOV, mem32(o_repeat_opcode), int_op(st.word));
            emit(MIR_MOV, mem32(o_saved_lc), reg_op(st.saved));
            // A zero count is annulled: the word is passed over, LC restored; in SC mode, 65536 passes.
            if (!compat()) branch(MIR_BEQ, done, reg_op(st.remaining), int_op(0));
            else {
                const MIR_label_t nonzero = label();
                branch(MIR_BNE, nonzero, reg_op(st.remaining), int_op(0));
                emit(MIR_MOV, reg_op(st.remaining), int_op(65536));
                place(nonzero);
            }
        }
        place(head);
        begin(head);
        emit(MIR_SUB, reg_op(left), reg_op(left), int_op(1));
        in_rep = &st;
        if (n.body_stop != core::fault::none) emit_stop(n.body_stop);
        else emit_rep_body(n);
        in_rep = nullptr;
        flush();
        if (leave_after) {
            const MIR_label_t stay = label();
            branch_if_zero(stay, reg_op(leave_after));
            leave_after = 0;
            const MIR_reg_t rest = compute(MIR_SUB, reg_op(st.remaining), int_op(1));
            const MIR_label_t final_pass = label();
            branch(MIR_BEQ, final_pass, reg_op(rest), int_op(0));
            // LC counts in 16 bits under SC.
            const MIR_reg_t narrow = compute(MIR_AND, reg_op(mov(mem32(o_sr))), int_op(sr_sc));
            emit(MIR_NE, reg_op(narrow), reg_op(narrow), int_op(0));
            const MIR_reg_t lc_mask = compute(MIR_MUL, reg_op(narrow), int_op(0xff0000));
            emit(MIR_XOR, reg_op(lc_mask), reg_op(lc_mask), int_op(0xffffff));
            step_lc(reg_op(lc_mask));
            emit(MIR_MOV, mem32(o_repeat_left), reg_op(rest));
            emit(MIR_MOV, mem32(o_repeat_pc), int_op(st.pc));
            emit(MIR_MOV, mem32(o_repeat_opcode), int_op(st.word));
            emit(MIR_MOV, mem32(o_saved_lc), reg_op(st.saved));
            jmp(exit_to(st.pc, after_adjust(), exit::next));
            place(final_pass);
            set_lc(st.saved);
            emit(MIR_MOV, mem32(o_repeat_left), int_op(0));
            past_passes = true;
            leave_after_instruction(n);
            past_passes = false;
            place(stay);
        }
        emit(MIR_SUB, reg_op(st.remaining), reg_op(st.remaining), int_op(1));
        branch(MIR_BEQ, done, reg_op(st.remaining), int_op(0));
        step_lc(int_op(address_mask()));
        // A REP may count to 2^24.
        {
            const MIR_label_t more = label();
            branch(MIR_BGT, more, reg_op(left), int_op(0));
            emit(MIR_MOV, mem32(o_repeat_left), reg_op(st.remaining));
            emit(MIR_MOV, mem32(o_repeat_pc), int_op(st.pc));
            emit(MIR_MOV, mem32(o_repeat_opcode), int_op(st.word));
            emit(MIR_MOV, mem32(o_saved_lc), reg_op(st.saved));
            jmp(exit_to(st.pc, after_adjust(), exit::next));
            place(more);
        }
        jmp(head);
        place(done);
        emit(MIR_MOV, mem32(o_repeat_left), int_op(0));
        if (resident) set_lc(st.saved);
        else {
            const MIR_insn_t restored = MIR_new_insn(ctx, MIR_MOV, mem32(o_lc), reg_op(st.saved));
            append(restored);
            begin(restored);
        }
        past_passes = true;
        if (n.leaves_after) leave_after_instruction(n);
        else if (last) fall_through(false);
    }

    // A call's push: its return address and SR, or among a fast interrupt's words the long
    // interrupt's: the interrupted PC; LF, S1:S0 and SA clear, the mask rises.
    // raised_pc: for a call whose callee is compiled in line, where the code leaves to when the push raises the stack
    // error (the slow path's helper says so); without one, the caller leaves the region after the call anyway.
    void push_return_address(const node &n, bool before = false, u32 raised_pc = ~0u) {
        flush();
        const MIR_label_t raised = raised_pc != ~0u ? exit_to(raised_pc, after_adjust(), exit::next) : nullptr;
        const bool checked = before && may_interpret() && !(key().omr_bits & (1u << 20));
        if (checked) branch(MIR_UBGE, interpret_exit(), reg_op(compute(MIR_AND, reg_op(mov(mem32(o_sp))), int_op(15))), int_op(15));
        const MIR_reg_t sr = current_sr();
        if (vector_words) {
            push_call(reg_op(mov(mem32(o_resume_pc))), reg_op(sr));
            const MIR_reg_t entered = compute(MIR_AND, reg_op(sr), int_op(~static_cast<i64>(sr_lf | sr_s0 | sr_s1 | sr_sa)));
            emit(MIR_OR, reg_op(entered), reg_op(entered), int_op(3 << 8));
            emit(MIR_MOV, mem32(o_sr), reg_op(entered));
        } else push_call(int_op((n.pc + n.ins.words) & 0xffffff), reg_op(sr), checked, raised);
    }

    // DO: LA and LC stacked; the count read, DO SP and DO SSL see that push, into LC; PC and SR
    // stacked; LA set, LF set and FV as the form says; a zero count ends the loop at once.
    MIR_reg_t push_call(MIR_op_t ssh, MIR_op_t ssl, bool checked = false, MIR_label_t raised = nullptr) {
        const MIR_reg_t leave = temp();
        const bool sen = key().omr_bits & (1u << 20);
        checked = checked && !sen;
        MIR_label_t slow{}, done{};
        if (!sen) {
            slow = label();
            done = label();
            const MIR_reg_t sp = mov(mem32(o_sp));
            const MIR_reg_t p = compute(MIR_AND, reg_op(sp), int_op(15));
            if (!checked) branch(MIR_BEQ, slow, reg_op(p), int_op(15));
            emit(MIR_MOV, mem32(o_sp), reg_op(compute(MIR_ADD, reg_op(sp), int_op(1))));
            const MIR_reg_t slot = compute(MIR_ADD, reg_op(p), int_op(1));
            emit(MIR_MOV, mem32(o_stack, slot, 8), reg_op(compute(MIR_AND, ssh, int_op(0xffffff))));
            emit(MIR_MOV, mem32(o_stack + 4, slot, 8), reg_op(compute(MIR_AND, ssl, int_op(0xffffff))));
            const MIR_reg_t sc = compute(MIR_ADD, reg_op(mov(mem32(o_sc))), int_op(1));
            emit(MIR_AND, reg_op(sc), reg_op(sc), int_op(0x1f));
            emit(MIR_MOV, mem32(o_sc), reg_op(sc));
            emit(MIR_NE, reg_op(leave), reg_op(mov(mem8(o_pending))), int_op(0));
            if (checked) return leave;
            jmp(done);
            place(slow);
        }
        const MIR_reg_t res = temp();
        append(MIR_new_call_insn(ctx, 7, MIR_new_ref_op(ctx, proto_push), MIR_new_ref_op(ctx, imp_push), reg_op(res), reg_op(p_dsp), ssh, ssl, int_op(current_word())));
        branch(MIR_BEQ, stop_exit(), reg_op(res), int_op(static_cast<i64>(helper_stopped)));
        if (raised) branch(MIR_BEQ, raised, reg_op(res), int_op(static_cast<i64>(helper_exit_after)));
        emit(MIR_EQ, reg_op(leave), reg_op(res), int_op(static_cast<i64>(helper_exit_after)));
        if (!sen) place(done);
        return leave;
    }

    void emit_do(const node &n) {
        const instruction &ins = n.ins;
        const u32 next_pc = (n.pc + ins.words) & 0xffffff;
        const u32 last_address = ((ins.flags & 1) ? n.pc + ins.target : ins.target) & 0xffffff;
        const bool forever = ins.a;
        if (loop_active) loop_broken = true;
        flush();
        const bool checked = may_interpret() && !(key().omr_bits & (1u << 20));
        if (checked) branch(MIR_UBGT, interpret_exit(), reg_op(compute(MIR_AND, reg_op(mov(mem32(o_sp))), int_op(15))), int_op(13));
        else unguarded_loops.push_back({next_pc, last_address});
        const MIR_reg_t leave = push_call(reg_op(mov(mem32(o_la))), reg_op(resident ? get(item_lc) : mov(mem32(o_lc))), checked);
        MIR_reg_t count{};
        if (!forever) {
            count = compute(MIR_AND, reg_op(read_operand(ins.at, ins.c)), int_op(address_mask()));
            set_lc(count);
            // An accumulator count went through the bus (S, L): those flags are stacked with SR.
            flush();
        }
        const MIR_reg_t sr = current_sr();
        emit(MIR_OR, reg_op(leave), reg_op(leave), reg_op(push_call(int_op(next_pc), reg_op(sr), checked)));
        emit(MIR_MOV, mem32(o_la), int_op(last_address));
        const MIR_reg_t sr2 = current_sr();
        emit(MIR_AND, reg_op(sr2), reg_op(sr2), int_op(~static_cast<i64>(sr_fv)));
        emit(MIR_OR, reg_op(sr2), reg_op(sr2), int_op(sr_lf | (forever ? sr_fv : 0)));
        const MIR_insn_t sr_store = MIR_new_insn(ctx, MIR_MOV, mem32(o_sr), reg_op(sr2));
        append(sr_store);
        begin(sr_store);
        if (!forever && !compat()) {
            // A zero count: the loop ends at once, past its last word (in SC mode it runs 65536 passes).
            const MIR_label_t run = label();
            branch(MIR_BNE, run, reg_op(count), int_op(0));
            const MIR_reg_t raised = end_loop_status(checked);
            emit(MIR_OR, reg_op(raised), reg_op(raised), reg_op(leave));
            const MIR_label_t stay = label();
            branch_if_zero(stay, reg_op(raised));
            leave_for(n, mov(int_op((last_address + 1) & 0xffffff)));
            place(stay);
            if (n.leaves_after) leave_for(n, mov(int_op((last_address + 1) & 0xffffff)));
            else go(last_address + 1, n.ctx, false);
            place(run);
        }
        const MIR_label_t stay = label();
        branch_if_zero(stay, reg_op(leave));
        leave_after_instruction(n);
        place(stay);
        if (n.leaves_after) leave_after_instruction(n);
        else go(next_pc, n.ctx_after, false);
    }

    // An SSH read pulls, a write pushes, SR and OMR keep their writable bits.
    MIR_reg_t control_read(u32 code) {
        if (code != r_ssh) {
            MIR_reg_t v;
            if (read_register(code, v)) return v;
        }
        flush();
        const MIR_reg_t res = temp();
        append(MIR_new_call_insn(ctx, 6, MIR_new_ref_op(ctx, proto_rreg), MIR_new_ref_op(ctx, imp_rreg), reg_op(res), reg_op(p_dsp), int_op(code), int_op(current_word())));
        const MIR_reg_t status = compute(MIR_URSH, reg_op(res), int_op(32));
        branch(MIR_BEQ, stop_exit(), reg_op(status), int_op(static_cast<i64>(helper_stopped)));
        return compute(MIR_AND, reg_op(res), int_op(0xffffff));
    }

    void control_write(u32 code, MIR_reg_t v) {
        flush();
        const MIR_reg_t res = temp();
        const MIR_insn_t call = MIR_new_call_insn(ctx, 7, MIR_new_ref_op(ctx, proto_wreg), MIR_new_ref_op(ctx, imp_wreg), reg_op(res), reg_op(p_dsp), int_op(code), reg_op(v), int_op(current_word()));
        append(call);
        begin(call);
        branch(MIR_BEQ, stop_exit(), reg_op(res), int_op(static_cast<i64>(helper_stopped)));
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
            const MIR_reg_t narrow = compute(MIR_AND, reg_op(v), int_op((sr_mode() & sr_sc) ? 0xffff : 0xffffff));
            emit(MIR_MOV, mem32(o_m + 4 * static_cast<i64>(k)), reg_op(narrow));
            flush();

            const MIR_label_t other = label();
            branch(MIR_BNE, other, reg_op(narrow), int_op(static_cast<i64>(key().m[k])));
            branch(MIR_BNE, other, reg_op(mov(mem8(o_pending))), int_op(0));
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
                const MIR_reg_t v = mov(reg_op(control_read(code)));
                const MIR_reg_t tested = compute(MIR_URSH, reg_op(v), int_op(ins.b));
                emit(MIR_AND, reg_op(tested), reg_op(tested), int_op(1));
                if (ins.a != 3) {
                    const u32 mask = 1u << ins.b;
                    const MIR_reg_t changed = ins.a == 0 ? compute(MIR_AND, reg_op(v), int_op(~static_cast<i64>(mask))) : ins.a == 1 ? compute(MIR_OR, reg_op(v), int_op(mask)) :
                                                                                       compute(MIR_XOR, reg_op(v), int_op(mask));
                    control_write(code, changed);
                }
                // C takes the tested bit, except that changing a bit of SR itself only changes it.
                if (!(code == r_sr && ins.a != 3)) emit(MIR_MOV, reg_op(put_flag(flag_c)), reg_op(tested));
                break;
            }
            case op::logic_control: {
                // MR is SR's middle byte, COM and EOM OMR's low and middle bytes.
                const u32 code = ins.a < 2 ? r_sr : r_omr, shift = (ins.a == 0 || ins.a == 3) ? 8 : 0;
                MIR_reg_t v;
                read_register(code, v);
                const MIR_reg_t field = compute(MIR_URSH, reg_op(v), int_op(shift));
                emit(MIR_AND, reg_op(field), reg_op(field), int_op(0xff));
                emit((ins.flags & 1) ? MIR_OR : MIR_AND, reg_op(field), reg_op(field), int_op(ins.imm & 0xff));
                emit(MIR_AND, reg_op(field), reg_op(field), int_op(0xff));
                const MIR_reg_t result = compute(MIR_AND, reg_op(v), int_op(~(static_cast<i64>(0xff) << shift)));
                emit(MIR_LSH, reg_op(field), reg_op(field), int_op(shift));
                emit(MIR_OR, reg_op(result), reg_op(result), reg_op(field));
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
        const MIR_reg_t bit = compute(MIR_URSH, reg_op(v), int_op(ins.b));
        emit(MIR_AND, reg_op(bit), reg_op(bit), int_op(1));
        if (!(ins.flags & 1)) emit(MIR_XOR, reg_op(bit), reg_op(bit), int_op(1));
        const u32 target = ((ins.flags & 4) ? n.pc + ins.target : ins.target) & 0xffffff;
        const MIR_label_t not_taken = label();
        flush();
        branch_if_zero(not_taken, reg_op(bit));
        if ((ins.flags & 2) && flow.past_loop(n.ctx, (n.pc + ins.words) & 0xffffff)) call_from_loop_end(n, mov(int_op(target)));
        else {
            if (ins.flags & 2) push_return_address(n);
            leave_for(n, mov(int_op(target)));
        }
        place(not_taken);
        leave_after_instruction(n);
    }

    // A fast interrupt: PC stays frozen at the interrupted instruction.
    void vector_continue(const node &n) {
        flush();
        const u32 words = n.ins.words;
        emit(MIR_MOV, mem32(o_vector_pc), int_op((n.pc + words) & 0xffffff));
        emit(MIR_MOV, mem32(o_vector_left), int_op(words < vector_words ? vector_words - words : 0));
        const MIR_label_t out = exit_to(n.pc, after_adjust(), exit::next);
        deferred.back().keep_vector = true;
        jmp(out);
    }

    void emit_stop(core::fault why) {
        emit(MIR_MOV, mem8(o_stopped), int_op(static_cast<i64>(why)));
        emit(MIR_MOV, mem32(o_fault_word), int_op(current_word()));
        jmp(stop_exit());
    }

    void leave_after_instruction(const node &n) {
        if (vector_words) {
            vector_continue(n);
            return;
        }
        const u32 next_pc = (n.pc + n.ins.words) & 0xffffff;
        flush();
        const MIR_reg_t res = temp();
        append(MIR_new_call_insn(ctx, 6, MIR_new_ref_op(ctx, proto_step), MIR_new_ref_op(ctx, imp_step), reg_op(res), reg_op(p_dsp), int_op(next_pc), int_op(current_word())));
        const MIR_reg_t status = compute(MIR_URSH, reg_op(res), int_op(32));
        branch(MIR_BEQ, exit_to(n.pc, static_cast<i64>(cur_len - cur_index), exit::stopped), reg_op(status), int_op(static_cast<i64>(helper_stopped)));
        const MIR_reg_t next = compute(MIR_AND, reg_op(res), int_op(0xffffff));
        jmp(exit_to_reg(next, after_adjust(), exit::next));
        deferred.back().why = exit_why::step;
    }

    // A call whose last word is at LA: the loop steps, then the call stacks where the loop goes next.
    void call_from_loop_end(const node &n, MIR_reg_t target) {
        if (loop_active) loop_broken = true;
        flush();
        const MIR_reg_t res = temp();
        append(MIR_new_call_insn(ctx, 6, MIR_new_ref_op(ctx, proto_step), MIR_new_ref_op(ctx, imp_step), reg_op(res), reg_op(p_dsp), int_op((n.pc + n.ins.words) & 0xffffff),
                                 int_op(current_word())));
        const MIR_reg_t status = compute(MIR_URSH, reg_op(res), int_op(32));
        branch(MIR_BEQ, exit_to(n.pc, static_cast<i64>(cur_len - cur_index), exit::stopped), reg_op(status), int_op(static_cast<i64>(helper_stopped)));
        push_call(reg_op(compute(MIR_AND, reg_op(res), int_op(0xffffff))), reg_op(current_sr()));
        jmp(exit_to_reg(target, after_adjust(), exit::next));
        deferred.back().why = exit_why::step;
    }

    // ILLEGAL, TRAPcc and a cache instruction with the cache disabled raise their exception; DEBUGcc
    // and WAIT/STOP halt the core. The instruction completes.
    void raise(u8 exception) {
        const MIR_reg_t p = mov(mem8(o_pending));
        emit(MIR_OR, reg_op(p), reg_op(p), int_op(exception));
        emit(MIR_MOV, mem8(o_pending), reg_op(p));
    }

    void raise_illegal(u32 pc) {
        emit(MIR_MOV, mem32(o_illegal_pc), int_op(pc));
        raise(exc_illegal);
    }

    void emit_trap_or_halt(const node &n) {
        const instruction &ins = n.ins;
        if (loop_active) loop_broken = true;
        flush();
        MIR_label_t skip{};
        if ((ins.kind == op::trap || ins.kind == op::debug) && ins.condition < 16) {
            skip = label();
            branch_if_zero(skip, reg_op(condition(ins.condition)));
        }
        switch (ins.kind) {
            case op::illegal: case op::cache: raise_illegal(n.pc); break;
            case op::trap: raise(exc_trap); break;
            default: emit(MIR_MOV, mem8(o_halted), int_op(1)); break;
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
                append(MIR_new_call_insn(ctx, 5, MIR_new_ref_op(ctx, proto_reset), MIR_new_ref_op(ctx, imp_reset), reg_op(temp()), reg_op(p_dsp), reg_op(at)));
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
        const u32 next_pc = (n.pc + ins.words) & 0xffffff;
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
                        target_reg = a.dynamic ? mov(reg_op(a.reg)) : mov(int_op(a.value));
                        apply(a);
                    } else target_reg = compute(MIR_ADD, reg_op(get_r(ins.b & 7)), int_op(n.pc));
                    emit(MIR_AND, reg_op(target_reg), reg_op(target_reg), int_op(0xffffff));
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
                    const MIR_reg_t sr = compute(MIR_AND, reg_op(mov(mem32(o_sr))), int_op(0xff));
                    emit(MIR_OR, reg_op(sr), reg_op(sr), int_op(static_cast<i64>(flow.sr_high(n.ctx_after))));
                    emit(MIR_MOV, mem32(o_sr), reg_op(sr));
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
            branch_if_zero(stay, reg_op(leave_after));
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
            leave_for(n, pull_return(), true);
            return;
        }
        if (ins.kind == op::rti) {
            // PC and SR from the stack.
            const MIR_reg_t res = temp();
            append(MIR_new_call_insn(ctx, 5, MIR_new_ref_op(ctx, proto_rti), MIR_new_ref_op(ctx, imp_rti), reg_op(res), reg_op(p_dsp), int_op(current_word())));
            const MIR_reg_t status = compute(MIR_URSH, reg_op(res), int_op(32));
            branch(MIR_BEQ, stop_exit(), reg_op(status), int_op(static_cast<i64>(helper_stopped)));
            const MIR_reg_t next = compute(MIR_AND, reg_op(res), int_op(0xffffff));
            if (vector_words) {
                leave_for(n, next);
                return;
            }
            // The SR it restores can start a loop: an RTI at LA that lands on LA + 1 takes the
            // loop's step.
            flush();
            const MIR_label_t other = label();
            branch(MIR_BNE, other, reg_op(next), int_op((n.pc + n.ins.words) & 0xffffff));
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
                branch_if_zero(not_taken, reg_op(taken));
            }
            if (!vector_words && flow.past_loop(n.ctx, next_pc)) call_from_loop_end(n, target_reg ? target_reg : mov(int_op(target_pc)));
            else {
                // A callee compiled in line: a stack error the push raises is taken first, at the callee's entry.
                if (n.callee_ctx != ~0u) {
                    push_return_address(n, ins.kind != op::bit_branch && !ins.a, target_pc);
                    go(target_pc, n.callee_ctx, false);
                } else {
                    push_return_address(n, ins.kind != op::bit_branch && !ins.a);
                    leave_for(n, target_reg ? target_reg : mov(int_op(target_pc)), true);
                }
            }
            if (not_taken) {
                place(not_taken);
                fall_through(false);
            }
            return;
        }
        if (target_reg) {
            if (taken) {
                const MIR_label_t not_taken = label();
                branch_if_zero(not_taken, reg_op(taken));
                leave_for(n, target_reg, true);
                place(not_taken);
                fall_through(false);
            } else leave_for(n, target_reg, true);
            return;
        }
        if (ins.kind == op::jump || ins.kind == op::branch || ins.kind == op::bit_branch) {
            if (target_pc != next_pc) {
                const bool loop_end = !vector_words && flow.past_loop(n.ctx, next_pc);
                const auto to_target = [&] {
                    if (loop_end) jump_from_loop_end(n, mov(int_op(target_pc)));
                    else go(target_pc, n.ctx, false);
                };
                if (taken) {
                    const MIR_label_t not_taken = label();
                    branch_if_zero(not_taken, reg_op(taken));
                    to_target();
                    place(not_taken);
                } else {
                    to_target();
                    return;
                }
            }
            fall_through(false);
            return;
        }
        if (last) fall_through(false);
    }

    static constexpr u32 max_trace = 8;
    bool traceable(const node &x, u32 context_index) const {
        if (x.ctx != context_index || x.ctx_after != context_index || x.rep || x.mode_change || x.m_guard || x.static_mode || x.stop != core::fault::none ||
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
        if (n.ctx_after != c || c == dynamic_context || !flow.in_loop(c) || flow.top_call(c)) return {};
        const frame *l = flow.loop_of(c);
        const u32 top = l ? l->top : flow.ext_top, la = l ? l->last : flow.ext_la;
        const node &head = flow.nodes[b.nodes.front()];
        if (head.pc != top || head.ctx != c) return {};
        std::array<std::vector<u32>, 2> runs;
        for (u32 k = 0; k < 2; ++k) {
            auto &run = runs[k];
            for (u32 at = n.succ[k];;) {
                const node &x = flow.nodes[at];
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

    bool plain_head(const block &b, u32 context_index) const {
        for (u32 i = 0; i + 1 < b.nodes.size(); ++i) if (!traceable(flow.nodes[b.nodes[i]], context_index)) return false;
        return true;
    }

    void form_blocks() {
        auto &nodes = flow.nodes;
        for (u32 i = 0; i < nodes.size(); ++i) for (u32 s : nodes[i].succ) {
            ++nodes[s].preds;
            if (nodes[i].sequential) ++nodes[s].seq_preds;
        }
        std::vector<bool> leader(nodes.size());
        for (u32 i = 0; i < nodes.size(); ++i) leader[i] = i == 0 || nodes[i].preds != 1 || nodes[i].seq_preds != 1;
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
                    const bool both = diamonds(compiled.pc) && !runs[0].empty() && !runs[1].empty() && plain_head(b, n.ctx) &&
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
                                std::fprintf(stderr, "[dsp-jit] diamond in region %04x (%s, sr %06x):\n", compiled.pc,
                                             dsp.model == kind::general ? "GP" : "EP", compiled.key.sr_high);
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
                if (flow.past_loop(n.ctx, (n.pc + ins.words) & 0xffffff)) return false;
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
            for (u32 s : flow.nodes[blocks[bi].nodes.back()].succ) {
                const u32 to = flow.nodes[s].block;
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
        const node &first = flow.nodes[b.nodes.front()], &last = flow.nodes[b.nodes.back()];
        switch (last.ins.kind) {
            case op::jump: case op::branch: case op::bit_branch: case op::rts: case op::do_loop: case op::enddo: case op::brk:
                return false;
            default: break;
        }
        const u32 c = last.ctx_after;
        if (c == dynamic_context || c != first.ctx || flow.top_call(c)) return false;
        if (flow.contexts[c].frames.empty())
            return flow.ext_lf && flow.ext_top == first.pc && ((last.pc + last.ins.words) & 0xffffff) == ((flow.ext_la + 1) & 0xffffff);
        const frame &l = flow.contexts[c].frames.back();
        return l.top == first.pc && ((last.pc + last.ins.words) & 0xffffff) == ((l.last + 1) & 0xffffff);
    }

    void make_entries() {
        for (u32 bi = 0; bi < blocks.size(); ++bi) {
            auto &b = blocks[bi];
            const node &n = flow.nodes[b.nodes[0]];
            auto e = std::make_unique<entry>();
            e->owner = &compiled;
            e->pc = n.pc;
            e->index = static_cast<u32>(compiled.entries.size());
            e->key = compiled.key;
            e->key.sr_high = flow.sr_high(n.ctx);
            e->key.la = (e->key.sr_high & sr_lf) ? flow.la_of(n.ctx) : 0;
            const auto &frames = flow.contexts[n.ctx].frames;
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
                    outer_high = compiled.key.sr_high;
                    outer_lf = compiled.key.sr_high & sr_lf;
                    outer_la = compiled.key.la;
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
            e->rep_resume = flow.req.rep_resume && b.nodes[0] == 0;
            e->rep_word = e->rep_resume ? flow.req.rep_word & 0xffffff : 0;
            e->vector = b.nodes[0] == 0 ? flow.req.vector : 0;
            b.entry = static_cast<i32>(e->index);
            compiled.entries.push_back(std::move(e));
        }
    }

    void dispatch(u32 lo, u32 hi, const std::vector<MIR_label_t> &targets) {
        if (hi - lo == 1) {
            jmp(targets[lo]);
            return;
        }
        const u32 mid = (lo + hi) / 2;
        const MIR_label_t upper = label();
        branch(MIR_UBGE, upper, reg_op(p_entry), int_op(mid));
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
        imp_reset = MIR_new_import(ctx, "dsp56300_jit_reset_peripherals");
        imp_pull = MIR_new_import(ctx, "dsp56300_jit_pull");
        imp_rti = MIR_new_import(ctx, "dsp56300_jit_rti");
        imp_rdata = MIR_new_import(ctx, "dsp56300_jit_read_data");
        imp_wdata = MIR_new_import(ctx, "dsp56300_jit_write_data");
        imp_pread = MIR_new_import(ctx, "dsp56300_jit_read_program");
        imp_pwrite = MIR_new_import(ctx, "dsp56300_jit_write_program");
        char fname[64];
        std::snprintf(fname, sizeof fname, "%s_f", name);
        func_item = MIR_new_func(ctx, fname, 0, nullptr, 0);
        func = func_item->u.func;
        p_dsp = named("dsp");
        p_budget = named("budget");
        p_entry = named("entry");
        compiled.dsp = &dsp;
        emit(MIR_MOV, reg_op(p_dsp), MIR_new_mem_op(ctx, MIR_T_I64, 0, mov(int_op(static_cast<i64>(reinterpret_cast<uintptr_t>(&compiled.dsp)))), 0, 1));
        emit(MIR_MOV, reg_op(p_budget), mem64(o_jit_left));
        emit(MIR_MOV, reg_op(p_entry), mem64(o_jit_entry));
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
        compiled.profile.clear();
        if (profiling()) {
            compiled.profile.resize(blocks.size());
            for (u32 bi = 0; bi < blocks.size(); ++bi) {
                compiled.profile[bi].pc = flow.nodes[blocks[bi].nodes[0]].pc;
                compiled.profile[bi].instructions = blocks[bi].trace_split ? blocks[bi].trace_split : static_cast<u32>(blocks[bi].nodes.size());
            }
        }
        emit(MIR_MOV, reg_op(i0), mem64(o_instructions));
        emit(MIR_ADD, reg_op(base), reg_op(i0), reg_op(p_budget));
        emit(MIR_MOV, mem64(o_jit_base), reg_op(base));
        emit(MIR_MOV, reg_op(left), reg_op(p_budget));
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
                emit(MIR_MOV, reg_op(reg), int_op(static_cast<i64>(reinterpret_cast<uintptr_t>(w))));
            };
            from_core(dsp.window, p_window, window_disp, "window");
            if (dsp.window_unmapped) from_core(dsp.window_unmapped, p_unchecked, unchecked_disp, "unmapped");
            else {
                p_unchecked = p_window;
                unchecked_disp = window_disp;
            }
            landing = label();
            branch(MIR_BEQ, landing, reg_op(p_entry), int_op(-1));
        }
        entry_point = DLIST_TAIL(MIR_insn_t, func->insns);
        std::vector<MIR_label_t> targets(compiled.entries.size());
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
            const node &head = flow.nodes[b.nodes[0]];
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
            if (!compiled.profile.empty()) {
                const MIR_reg_t at = mov(int_op(static_cast<i64>(reinterpret_cast<uintptr_t>(&compiled.profile[bi].passes))));
                const MIR_reg_t passes = mov(MIR_new_mem_op(ctx, MIR_T_I64, 0, at, 0, 1));
                emit(MIR_ADD, reg_op(passes), reg_op(passes), int_op(1));
                emit(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, 0, at, 0, 1), reg_op(passes));
                MIR_op_t mark[2]{MIR_new_uint_op(ctx, MIR_USE_CODE_MARKER), MIR_new_uint_op(ctx, block_marker + bi)};
                append(MIR_new_insn_arr(ctx, MIR_USE, 2, mark));
            }
            if (budget_at[bi]) {
                branch(MIR_BLE, exit_to(head.pc, 0, exit::next), reg_op(left), int_op(0));
                deferred.back().why = exit_why::budget;
            }
            const MIR_insn_t start = MIR_new_insn(ctx, MIR_SUB, reg_op(left), reg_op(left), int_op(cur_len));
            append(start);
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
                    emit(MIR_SUB, reg_op(left), reg_op(left), int_op(cur_len));
                }
                cur_index = i - segment;
                const bool branch = b.trace && i == b.trace_at;
                if (branch) {
                    for (u32 k = 0; k < 2; ++k) {
                        const u32 at = k ? b.trace_split : i + 1;
                        if (k && !b.trace_split) break;
                        run_label[k] = label();
                        trace_label[k] = run_label[k];
                        trace_pc[k] = flow.nodes[b.nodes[at]].pc;
                        trace_ctx[k] = flow.nodes[b.nodes[at]].ctx;
                    }
                }
                const bool last = i + 1 == b.nodes.size() || (b.trace_split && i + 1 == b.trace_split);
                emit_node(flow.nodes[b.nodes[i]], last);
                if (branch) {
                    trace_label = {};
                    branch_held = held;
                    branch_dirty = dirty;
                    branch_sr = sr_word;
                }
            }
            if (loop_active && !loop_broken) {
                const u32 held_items = held_mask();
                patch_loop_exits(held_items);
                for (size_t k : patch) {
                    auto &x = deferred[k];
                    x.dirty = held_items | x.overlay;
                    x.held = held;
                    for (u32 i = 0; i < items; ++i) if (x.overlay & (1u << i)) x.held[i] = x.over[i];
                }
                for (size_t k : site_patch) {
                    sites[k].mask = held_items;
                    sites[k].held = held;
                }
            }
            site_patch.clear();
            loop_active = false;
            patching = false;
        }
        for (u32 s = 0; s < sites.size(); ++s) {
            std::vector<MIR_op_t> ops{MIR_new_uint_op(ctx, MIR_USE_CODE_MARKER), MIR_new_uint_op(ctx, s + 1)};
            for (u32 item = 0; item < items; ++item) if (sites[s].mask & (1u << item)) ops.push_back(reg_op(sites[s].held[item]));
            ops.push_back(reg_op(left));
            MIR_insert_insn_before(ctx, func_item, sites[s].access, MIR_new_insn_arr(ctx, MIR_USE, ops.size(), ops.data()));
        }
        for (const auto &x : deferred) {
            place(x.label);
            if (resident) emit_stores(written, held);
            else emit_stores(x.dirty, x.held);
            if (x.to_block) {
                if (x.left_adjust) emit(MIR_ADD, reg_op(left), reg_op(left), int_op(x.left_adjust));
                jmp(x.to_block);
                continue;
            }
            if (x.stop != core::fault::none) {
                emit(MIR_MOV, mem8(o_stopped), int_op(static_cast<i64>(x.stop)));
                emit(MIR_MOV, mem32(o_fault_word), int_op(x.stop_word));
            }
            if (x.rep) {
                emit(MIR_MOV, mem32(o_repeat_left), reg_op(x.rep_remaining));
                emit(MIR_MOV, mem32(o_repeat_pc), int_op(x.pc));
                emit(MIR_MOV, mem32(o_repeat_opcode), int_op(x.rep_word));
                emit(MIR_MOV, mem32(o_saved_lc), reg_op(x.rep_saved));
            }
            if (vector_words && (x.reason != exit::next || x.keep_vector)) emit(MIR_MOV, reg_op(ex_pc), mem32(o_pc));
            else {
                if (vector_words) emit(MIR_MOV, mem32(o_vector_left), int_op(0));
                if (x.dynamic_pc) emit(MIR_MOV, reg_op(ex_pc), reg_op(x.pc_reg));
                else emit(MIR_MOV, reg_op(ex_pc), int_op(x.pc));
            }
            emit(MIR_ADD, reg_op(ex_left), reg_op(left), int_op(x.left_adjust));
            emit(MIR_MOV, reg_op(ex_reason), int_op(static_cast<i64>(x.reason)));
            emit(MIR_MOV, reg_op(ex_slot), int_op(static_cast<i64>(reinterpret_cast<uintptr_t>(x.slot))));
            if (x.table) {
                static_assert(sizeof(dispatch_slot) == 16);
                const MIR_label_t none = label();
                branch(MIR_UBGE, none, reg_op(ex_pc), int_op(0x2000));
                emit(MIR_LSH, reg_op(ex_slot), reg_op(ex_pc), int_op(4));
                emit(MIR_ADD, reg_op(ex_slot), reg_op(ex_slot), int_op(static_cast<i64>(reinterpret_cast<uintptr_t>(x.table->slots.data()))));
                place(none);
            }
            if (jit.census) emit(MIR_MOV, mem8(o_jit_why), int_op(static_cast<i64>(x.why)));
            jmp(exit_label);
        }
        place(exit_label);
        emit(MIR_MOV, mem32(o_pc), reg_op(ex_pc));
        const MIR_reg_t count = compute(MIR_SUB, reg_op(mov(mem64(o_jit_base))), reg_op(ex_left));
        emit(MIR_MOV, mem64(o_instructions), reg_op(count));
        emit(MIR_MOV, mem32(o_exit), reg_op(ex_reason));
        emit(MIR_MOV, mem64(o_jit_left), reg_op(ex_left));
        {
            const MIR_label_t back = label();
            branch(MIR_BEQ, back, reg_op(ex_slot), int_op(0));
            branch(MIR_BLE, back, reg_op(ex_left), int_op(0));
            branch(MIR_BNE, back, reg_op(mov(mem8(o_pending))), int_op(0));
            {
                const MIR_label_t none = label();
                branch(MIR_BEQ, none, reg_op(mov(mem8(o_dma_in_flight))), int_op(0));
                branch(MIR_UBGE, back, reg_op(count), reg_op(mov(mem64(o_dma_done_at))));
                place(none);
            }
            if (jit.census) {
                const MIR_reg_t at = mov(int_op(static_cast<i64>(reinterpret_cast<uintptr_t>(&jit.stats.chained))));
                const MIR_reg_t n = mov(MIR_new_mem_op(ctx, MIR_T_I64, 0, at, 0, 1));
                emit(MIR_ADD, reg_op(n), reg_op(n), int_op(1));
                emit(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, 0, at, 0, 1), reg_op(n));
            }
            const MIR_reg_t code = mov(MIR_new_mem_op(ctx, MIR_T_I64, static_cast<i64>(offsetof(dispatch_slot, code)), ex_slot, 0, 1));
            emit(MIR_MOV, mem64(o_jit_entry), MIR_new_mem_op(ctx, MIR_T_I64, static_cast<i64>(offsetof(dispatch_slot, entry)), ex_slot, 0, 1));
            append(MIR_new_insn(ctx, MIR_JRET, reg_op(code)));
            place(back);
            append(MIR_new_insn(ctx, MIR_JRET, reg_op(mov(mem64(o_jit_return)))));
        }
        if (fast) {
            place(landing);
            MIR_op_t mark[2]{MIR_new_uint_op(ctx, MIR_USE_CODE_MARKER), MIR_new_uint_op(ctx, 0)};
            append(MIR_new_insn_arr(ctx, MIR_USE, 2, mark));
            const MIR_reg_t at = mov(int_op(static_cast<i64>(reinterpret_cast<uintptr_t>(&dsp.jit_return))));
            append(MIR_new_insn(ctx, MIR_JRET, reg_op(mov(MIR_new_mem_op(ctx, MIR_T_I64, 0, at, 0, 1)))));
        }
        if (resident) sync_calls();
        MIR_finish_func(ctx);
        MIR_finish_module(ctx);
        if (const char *dump = std::getenv("EMUSYNE_DSP_JIT_DUMP"); dump && (!std::strcmp(dump, "all") || std::strtoul(dump, nullptr, 16) == compiled.pc)) {
            std::fprintf(stderr, "[dsp-jit] region %04x key sr %06x la %x top %x: %zu nodes, %zu blocks\n", compiled.pc, compiled.key.sr_high, compiled.key.la, flow.ext_top, flow.nodes.size(), blocks.size());
            for (u32 bi = 0; bi < blocks.size(); ++bi) {
                const auto &b = blocks[bi];
                const node &h = flow.nodes[b.nodes[0]];
                std::fprintf(stderr, "  block %u: pc %04x ctx %u len %zu entry %d preds %u seq %u self %d:", bi, h.pc, h.ctx, b.nodes.size(), b.entry, h.preds, h.seq_preds, static_cast<i32>(self_loop(b)));
                for (u32 i : b.nodes) std::fprintf(stderr, " %x", flow.nodes[i].pc);
                std::fprintf(stderr, "\n");
            }
            std::fprintf(stderr, "[dsp-jit] region %04x MIR:\n", compiled.pc);
            MIR_output_item(ctx, stderr, func_item);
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
        MIR_load_external(ctx, "dsp56300_jit_reset_peripherals", reinterpret_cast<void *>(&dsp56300_jit_reset_peripherals));
        MIR_load_external(ctx, "dsp56300_jit_pull", reinterpret_cast<void *>(&dsp56300_jit_pull));
        MIR_load_external(ctx, "dsp56300_jit_rti", reinterpret_cast<void *>(&dsp56300_jit_rti));
        MIR_load_external(ctx, "dsp56300_jit_read_data", reinterpret_cast<void *>(&dsp56300_jit_read_data));
        MIR_load_external(ctx, "dsp56300_jit_write_data", reinterpret_cast<void *>(&dsp56300_jit_write_data));
        MIR_load_external(ctx, "dsp56300_jit_read_program", reinterpret_cast<void *>(&dsp56300_jit_read_program));
        MIR_load_external(ctx, "dsp56300_jit_write_program", reinterpret_cast<void *>(&dsp56300_jit_write_program));
        FILE *gen_debug = nullptr;
        if (const char *dump = std::getenv("EMUSYNE_DSP_JIT_DUMP"), *file = std::getenv("EMUSYNE_DSP_JIT_GEN_DEBUG");
           dump && file && (!std::strcmp(dump, "all") || std::strtoul(dump, nullptr, 16) == compiled.pc) && (gen_debug = std::fopen(file, "a"))) {
            MIR_gen_set_debug_file(ctx, gen_debug);
            MIR_gen_set_debug_level(ctx, 2);
        }
        marker_sink sink;
        if (fast) {
            sink.recipe.resize(sites.size());
            sink.use_offset.assign(sites.size(), ~0u);
        }
        if (fast || !compiled.profile.empty()) {
            func->machine_code_marker = &note_marker;
            func->machine_code_marker_data = &sink;
        }
        MIR_link(ctx, MIR_set_gen_interface, nullptr);
        struct release { MIR_context_t ctx; MIR_module_t module; ~release() { MIR_remove_module(ctx, module); } } released{ctx, module};
        compiled.code = MIR_gen(ctx, func_item) ? func->machine_code : nullptr;
        if (compiled.code && !compiled.profile.empty()) {
            for (const auto &[b, offset] : sink.blocks) if (b < compiled.profile.size()) compiled.profile[b].offset = std::min(compiled.profile[b].offset, offset);
            compiled.machine = reinterpret_cast<uintptr_t>(func->machine_code);
            compiled.machine_bytes = func->machine_code_len;
        }
        if (const char *v = std::getenv("EMUSYNE_DSP_JIT_DRIVER_DUMP"); compiled.code && v && *v == '1') {
            const auto *b = static_cast<const u8 *>(func->machine_code);
            std::fprintf(stderr, "[dsp-jit] region %04x %p prologue:", compiled.pc, func->machine_code);
            for (size_t k = 0; k < 48 && k < func->machine_code_len; ++k) std::fprintf(stderr, " %02x", b[k]);
            std::fprintf(stderr, "\n");
        }
        func->machine_code_marker = nullptr;
        func->machine_code_marker_data = nullptr;
        if (gen_debug) {
            MIR_gen_set_debug_file(ctx, nullptr);
            std::fclose(gen_debug);
        }
        if (!compiled.code) return false;
        if (fast && !sites.empty()) {
            if (sink.bad || sink.landing.size() != 1) {
                static u32 shown = 0;
                if (shown++ < 8) {
                    std::fprintf(stderr, "[dsp-jit] region %04x: its unchecked accesses are not recoverable (reason %d detail %llx, %zu landings, %zu sites)", compiled.pc, sink.bad, static_cast<unsigned long long>(sink.detail), sink.landing.size(), sites.size());
                    if (sink.bad == 6) {
                        const u32 from = static_cast<u32>(sink.detail >> 32), to = static_cast<u32>(sink.detail);
                        const auto *code = static_cast<const u8 *>(func->machine_code);
                        std::fprintf(stderr, ":");
                        for (u32 k = from; k < to + 8 && k < func->machine_code_len; ++k) std::fprintf(stderr, "%s%02x", k == to ? " | " : " ", code[k]);
                    }
                    std::fprintf(stderr, "\n");
                }
                fast_failed = true;
                return false;
            }
            compiled.dsp = &dsp;
            compiled.machine = reinterpret_cast<uintptr_t>(func->machine_code);
            compiled.machine_bytes = func->machine_code_len;
            compiled.landing = compiled.machine + sink.landing[0];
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
                compiled.sites.push_back(std::move(out));
            }
            compiled.points = std::move(sink.points);
            std::sort(compiled.points.begin(), compiled.points.end(), [](const fault_point &a, const fault_point &b) { return a.offset < b.offset; });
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
    const auto reg_op = [&](MIR_reg_t r) { return MIR_new_reg_op(ctx, r); };
    const auto field = [&](MIR_reg_t base, const void *p) {
        return MIR_new_mem_op(ctx, MIR_T_I64, static_cast<i64>(static_cast<const char *>(p) - reinterpret_cast<const char *>(&dsp)), base, 0, 1);
    };
    const MIR_op_t core_address = MIR_new_int_op(ctx, static_cast<i64>(reinterpret_cast<uintptr_t>(&dsp)));
    MIR_module_t module = MIR_new_module(ctx, "dspdrv");
    const auto append = [&](MIR_item_t f, MIR_insn_t i) { MIR_append_insn(ctx, f, i); };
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
    append(fi, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, framed), reg_op(entry), MIR_new_int_op(ctx, -2)));
    append(fi, MIR_new_call_insn(ctx, 2, MIR_new_ref_op(ctx, nothing_proto), MIR_new_ref_op(ctx, nothing)));
    append(fi, framed);
    append(fi, MIR_new_insn(ctx, MIR_MOV, field(d, &dsp.jit_budget), reg_op(budget)));
    append(fi, MIR_new_insn(ctx, MIR_MOV, field(d, &dsp.jit_left), reg_op(budget)));
    append(fi, MIR_new_insn(ctx, MIR_MOV, field(d, &dsp.jit_entry), reg_op(entry)));
    append(fi, MIR_new_insn(ctx, MIR_LADDR, reg_op(to), MIR_new_label_op(ctx, back)));
    append(fi, MIR_new_insn(ctx, MIR_MOV, field(d, &dsp.jit_return), reg_op(to)));
    append(fi, MIR_new_insn(ctx, MIR_JMPI, reg_op(code)));
    append(fi, back);
    append(fi, MIR_new_insn(ctx, MIR_MOV, reg_op(c), core_address));
    append(fi, MIR_new_insn(ctx, MIR_MOV, reg_op(left), field(c, &dsp.jit_left)));
    append(fi, MIR_new_insn(ctx, MIR_MOV, reg_op(total), field(c, &dsp.jit_budget)));
    append(fi, MIR_new_insn(ctx, MIR_SUB, reg_op(total), reg_op(total), reg_op(left)));
    append(fi, MIR_new_ret_insn(ctx, 1, reg_op(total)));
    MIR_finish_func(ctx);
    MIR_item_t si = MIR_new_func(ctx, "dsp_return", 0, nullptr, 0);
    const MIR_reg_t sc = MIR_new_func_reg(ctx, si->u.func, MIR_T_I64, "c"), st = MIR_new_func_reg(ctx, si->u.func, MIR_T_I64, "to");
    append(si, MIR_new_insn(ctx, MIR_MOV, reg_op(sc), core_address));
    append(si, MIR_new_insn(ctx, MIR_MOV, reg_op(st), field(sc, &dsp.jit_return)));
    append(si, MIR_new_insn(ctx, MIR_JRET, reg_op(st)));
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
    struct job { request wanted; std::unique_ptr<compile_input> input; u64 revision{}; bool guest_code{}; };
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
            job next;
            {
                std::lock_guard held(lock);
                if (jobs.empty()) continue;
                next = std::move(jobs.front());
                jobs.pop_front();
                queued.fetch_sub(1, std::memory_order_relaxed);
            }
            const auto start = std::chrono::steady_clock::now();
            core::program_view = &next.input->program;
            finished out;
            out.wanted = next.wanted;
            out.revision = next.revision;
            out.compiled = compile(dsp, jit, next.wanted, {context(next.guest_code), &names[next.guest_code]}, next.input->window, out.fell_back);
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

void submit(core &dsp, state &jit, const request &wanted) {
    prepare_context(dsp, jit);
    auto input = std::make_unique<compile_input>();
    input->program = dsp.program;
    input->window = window_ready(dsp);
    std::lock_guard held(jit.worker->lock);
    jit.worker->jobs.push_back({wanted, std::move(input), dsp.program_revision, !jsm::mir_code::host_thread});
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

std::unique_ptr<region> compile(core &dsp, state &jit, const request &wanted, compile_space space, bool window, bool &fell_back) {
    fell_back = false;
    former flow(dsp, wanted);
    if (!flow.run()) return nullptr;
    auto compiled = std::make_unique<region>();
    compiled->pc = wanted.pc;
    compiled->key = wanted.key;
    std::set<u32> words;
    for (const auto &n : flow.nodes) {
        words.insert(n.pc);
        for (u32 k = 1; k < n.ins.words; ++k) words.insert((n.pc + k) & 0xffffff);
    }
    compiled->words.assign(words.begin(), words.end());
    compiled->hash = hash_words(dsp, compiled->words);
    compiled->instructions = static_cast<u32>(flow.nodes.size());
    emitter attempt(dsp, jit, space, window, *compiled, flow);
    if (!attempt.generate()) {
        if (!attempt.fast_failed) return nullptr;
        fell_back = true;
        compiled->sites.clear();
        compiled->points.clear();
        compiled->entries.clear();
        former again(dsp, wanted);
        if (!again.run()) return nullptr;
        emitter checked(dsp, jit, space, window, *compiled, again);
        checked.allow_fast = false;
        if (!checked.generate()) return nullptr;
        compiled->blocks = static_cast<u32>(checked.blocks.size());
        return compiled;
    }
    compiled->blocks = static_cast<u32>(attempt.blocks.size());
    return compiled;
}
}
