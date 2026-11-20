#define _DARWIN_C_SOURCE
#define _XOPEN_SOURCE 700
// Host compiler test, not a PC emulation run. Execute copied MIR bodies under
// the x86 JIT's register definitions and its ordinary external entry wrapper.
#include "component/cpu/x86/native/common/abi.h"
#include "component/cpu/x86/native/baseline/stencil.h"
#include "mir-gen.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <csignal>
#include <cstdio>
#include <optional>
#include <sstream>
#include <string_view>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#include <vector>

namespace {
using X86::native_ci::instruction_template;
using X86::native_ci::parameter;
using X86::native_ci::patch;
using X86::native_ci::patch_kind;
using X86::native_ci::recovery_site;
using X86::native_ci::fault_access;
using X86::native_ci::fault_order;
using X86::native_ci::sequence;
unsigned checks{}, failures{};

void check(bool condition, const char *message) {
    ++checks;
    if (!condition) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", message);
    }
}

#if defined(__aarch64__)
constexpr unsigned host_reg(std::string_view name) {
    unsigned result = 0;
    for (const char c : name.substr(1)) result = result * 10 + unsigned(c - '0');
    return result;
}

constexpr std::array gpr_names{
    X86_JIT_HR_G0, X86_JIT_HR_G1, X86_JIT_HR_G2, X86_JIT_HR_G3,
    X86_JIT_HR_G4, X86_JIT_HR_G5, X86_JIT_HR_G6, X86_JIT_HR_G7};

struct bank {
    std::array<MIR_reg_t, 8> gpr;
    MIR_reg_t cpu, leave;
    MIR_reg_t mask, source, entry;
#if X86_JIT_PC_RESIDENT
    MIR_reg_t pc;
#endif
#if X86_JIT_FLAG_NZCV
    MIR_reg_t nzcv;
#if X86_JIT_NZCV_AUX_RESIDENT
    MIR_reg_t aux;
#endif
#endif
};

struct packet {
    std::array<uint64_t, 8> gpr;
    uint64_t mask, source, entry;
#if X86_JIT_PC_RESIDENT
    uint64_t pc;
#endif
#if X86_JIT_FLAG_NZCV
    uint64_t nzcv;
#if X86_JIT_NZCV_AUX_RESIDENT
    uint64_t aux;
#endif
#endif
    uint64_t seen_cpu, seen_leave;
};

volatile sig_atomic_t hand_faults{}, hand_fault_bad{};
void *hand_page{};
size_t hand_page_size{};
uintptr_t hand_expected_pc{}, hand_expected_address{};
uintptr_t hand_expected_store_pc{};
unsigned hand_guest_register{};
uint64_t hand_expected_guest{};
uint32_t hand_expected_memory{};
#if X86_JIT_FLAG_NZCV
uint64_t hand_expected_nzcv{};
#if X86_JIT_NZCV_AUX_RESIDENT
uint64_t hand_expected_aux{};
#endif
#endif

void hand_fault_signal(int signal, siginfo_t *info, void *opaque) {
    auto *context = static_cast<ucontext_t *>(opaque);
    const uintptr_t pc = context->uc_mcontext->__ss.__pc;
    const bool load = pc == hand_expected_pc;
    const bool store = pc == hand_expected_store_pc;
    if ((signal != SIGSEGV && signal != SIGBUS) || (!load && !store) ||
        reinterpret_cast<uintptr_t>(info->si_addr) != hand_expected_address ||
        hand_guest_register >= 31 ||
        context->uc_mcontext->__ss.__x[hand_guest_register] != hand_expected_guest
#if X86_JIT_FLAG_NZCV
        || context->uc_mcontext->__ss.__x[6] != hand_expected_nzcv
#if X86_JIT_NZCV_AUX_RESIDENT
        || context->uc_mcontext->__ss.__x[12] != hand_expected_aux
#endif
#endif
        )
        hand_fault_bad = 1;
    if (load) {
        if (mprotect(hand_page, hand_page_size, PROT_READ)) _Exit(2);
    } else if (store) {
        if (*reinterpret_cast<volatile uint32_t *>(hand_expected_address) !=
                hand_expected_memory ||
            mprotect(hand_page, hand_page_size, PROT_READ | PROT_WRITE)) _Exit(2);
    } else {
        _Exit(2);
    }
    if (*reinterpret_cast<volatile uint32_t *>(hand_expected_address) != hand_expected_memory)
        hand_fault_bad = 1;
    hand_faults = hand_faults + 1;
}

bank declare_bank(MIR_context_t ctx, MIR_func_t fn) {
    bank result{};
    for (size_t n = 0; n < result.gpr.size(); ++n) {
        const auto name = "g" + std::to_string(n);
        result.gpr[n] = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, name.c_str(), gpr_names[n]);
    }
    result.cpu = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "cpu", X86_JIT_HR_CPU);
    result.leave = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "leave", X86_JIT_HR_RET);
    result.mask = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "mask", X86_JIT_HR_MASK);
    result.source = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "source", X86_JIT_HR_SOURCE);
    result.entry = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "entry", X86_JIT_HR_ENTRY);
#if X86_JIT_PC_RESIDENT
    result.pc = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "pc", X86_JIT_HR_PC);
#endif
#if X86_JIT_FLAG_NZCV
    result.nzcv = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "nzcv", "r6");
#if X86_JIT_NZCV_AUX_RESIDENT
    result.aux = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "aux", "r12");
#endif
#endif
    return result;
}

MIR_item_t make_body(MIR_context_t ctx, unsigned destination, instruction_template &image) {
    const auto name = "body" + std::to_string(destination);
    MIR_new_module(ctx, name.c_str());
    const auto fn = MIR_new_func(ctx, name.c_str(), 0, nullptr, 0);
    const auto regs = declare_bank(ctx, fn->u.func);
    fn->u.func->aarch64_preserve_none_p = true;
    fn->u.func->machine_code_stencil = instruction_template::capture;
    fn->u.func->machine_code_stencil_data = &image;
    MIR_append_insn(ctx, fn, MIR_new_insn(ctx, MIR_STENCIL_CONST,
        MIR_new_reg_op(ctx, regs.gpr[destination]), MIR_new_uint_op(ctx, 0),
        MIR_new_uint_op(ctx, 0xfeedfacedeadbeefull)));
    MIR_append_insn(ctx, fn, MIR_new_insn(ctx, MIR_JRET, MIR_new_reg_op(ctx, regs.leave)));
    MIR_finish_func(ctx);
    MIR_finish_module(ctx);
    MIR_load_module(ctx, fn->module);
    return fn;
}

MIR_item_t make_driver(MIR_context_t ctx) {
    std::ostringstream text;
    text << "driver_module: module\np: proto\n"
         << "run: func p:packet,p:entry\nglobal i64:cpu:" << X86_JIT_HR_CPU
         << ",i64:leave:" << X86_JIT_HR_RET
         << ",i64:mask:" << X86_JIT_HR_MASK
         << ",i64:source:" << X86_JIT_HR_SOURCE
         << ",i64:owner_entry:" << X86_JIT_HR_ENTRY;
#if X86_JIT_PC_RESIDENT
    text << ",i64:pc:" << X86_JIT_HR_PC;
#endif
#if X86_JIT_FLAG_NZCV
    text << ",i64:nzcv:r6";
#if X86_JIT_NZCV_AUX_RESIDENT
    text << ",i64:aux:r12";
#endif
#endif
    for (size_t n = 0; n < gpr_names.size(); ++n)
        text << ",i64:g" << n << ':' << gpr_names[n];
    text << "\nmov cpu,packet\n";
    for (size_t n = 0; n < gpr_names.size(); ++n)
        text << "mov g" << n << ",i64:" << offsetof(struct packet, gpr) + n * 8 << "(cpu)\n";
    const auto load = [&](const char *name, size_t offset) {
        text << "mov " << name << ",i64:" << offset << "(cpu)\n";
    };
    const auto store = [&](const char *name, size_t offset) {
        text << "mov i64:" << offset << "(cpu)," << name << '\n';
    };
    load("mask", offsetof(struct packet, mask));
    load("source", offsetof(struct packet, source));
    load("owner_entry", offsetof(struct packet, entry));
#if X86_JIT_PC_RESIDENT
    load("pc", offsetof(struct packet, pc));
#endif
#if X86_JIT_FLAG_NZCV
    load("nzcv", offsetof(struct packet, nzcv));
#if X86_JIT_NZCV_AUX_RESIDENT
    load("aux", offsetof(struct packet, aux));
#endif
#endif
    text << "laddr leave,resumed\njcall p,entry\nresumed:\n";
    for (size_t n = 0; n < gpr_names.size(); ++n)
        store(("g" + std::to_string(n)).c_str(), offsetof(struct packet, gpr) + n * 8);
    store("mask", offsetof(struct packet, mask));
    store("source", offsetof(struct packet, source));
    store("owner_entry", offsetof(struct packet, entry));
#if X86_JIT_PC_RESIDENT
    store("pc", offsetof(struct packet, pc));
#endif
#if X86_JIT_FLAG_NZCV
    store("nzcv", offsetof(struct packet, nzcv));
#if X86_JIT_NZCV_AUX_RESIDENT
    store("aux", offsetof(struct packet, aux));
#endif
#endif
    store("cpu", offsetof(struct packet, seen_cpu));
    store("leave", offsetof(struct packet, seen_leave));
    text << "ret\nendfunc\nendmodule\n";
    MIR_scan_string(ctx, text.str().c_str());
    auto module = DLIST_TAIL(MIR_module_t, *MIR_get_module_list(ctx));
    MIR_load_module(ctx, module);
    return DLIST_TAIL(MIR_item_t, module->items);
}

void check_graph_inventory(const instruction_template &image) {
    sequence graph;
    std::string error;
    const std::array binding{parameter{0, 0x12345678ull}};
    for (unsigned n = 0; n < 4; ++n)
        check(graph.append(image, binding, error), "append graph cell");
    if (graph.bodies().size() != 4) return;
    for (unsigned n = 0; n < 4; ++n) {
        const auto &cell = graph.bodies()[n];
        check(cell.offset == n * image.size() && cell.end == cell.offset + image.size() &&
                  cell.tail + 4 == cell.end && cell.successor == sequence::no_body,
              "exact per-cell executable range and reserved exit slot");
    }
    check(graph.link(0, 1, true, error), "declare fall-through predecessor");
    check(X86::native_ci::read_word(graph.bytes().data() + graph.bodies()[0].tail) ==
              0xd503201fu, "reserved successor slot carries NOP fall-through");
    check(graph.bodies()[1].incoming.size() == 1 &&
              graph.bodies()[1].incoming[0] == sequence::incoming_patch{0, graph.bodies()[0].tail},
          "fall-through is recorded as an incoming patch site");
    check(graph.link(0, 1, false, error) && graph.bodies()[1].incoming.size() == 1 &&
              X86::native_ci::read_word(graph.bytes().data() + graph.bodies()[0].tail) ==
                  0x14000001u, "same-target relink changes NOP to branch without duplicate edge");
    check(graph.link(0, 1, true, error) && graph.bodies()[1].incoming.size() == 1 &&
              X86::native_ci::read_word(graph.bytes().data() + graph.bodies()[0].tail) ==
                  0xd503201fu, "same-target relink restores reserved fall-through slot");
    for (unsigned n = 1; n < 4; ++n)
        check(graph.link(n, 1, false, error), "declare self and back edges");
    // Appending the replacement can move the construction vectors. Earlier
    // predecessors retain offsets and cell indices, never byte pointers.
    check(graph.append(image, binding, error), "append replacement after linking predecessors");
    if (graph.bodies().size() != 5) return;
    const auto &replacement = graph.bodies()[4];
    check(replacement.offset == 4 * image.size() && replacement.end == 5 * image.size() &&
              replacement.tail + 4 == replacement.end,
          "replacement has its own full executable byte range");
    check(graph.link(4, 1, false, error), "declare replacement back edge");
    check(graph.bodies()[1].incoming.size() == 5 &&
              graph.bodies()[1].successor == 1, "self and loop-back sites belong to target");

    const auto before_bytes = std::vector<uint8_t>(graph.bytes().begin(), graph.bytes().end());
    const auto before_cells = std::vector<sequence::body>(graph.bodies().begin(), graph.bodies().end());
    check(!graph.redirect_incoming(1, 99, error), "reject invalid replacement");
    check(std::equal(before_bytes.begin(), before_bytes.end(), graph.bytes().begin()) &&
              std::equal(before_cells.begin(), before_cells.end(), graph.bodies().begin()),
          "failed redirect changes neither bytes nor inventory");

    // Corrupt the last recorded site to force failure after earlier sites have
    // already passed prevalidation. The failed redirect must not patch those
    // earlier bytes or change any edge inventory.
    const auto last_site = graph.bodies()[1].incoming.back().offset;
    const auto saved_word = X86::native_ci::read_word(graph.bytes().data() + last_site);
    X86::native_ci::write_word(const_cast<uint8_t *>(graph.bytes().data()) + last_site,
                               0xd503201fu);
    const auto corrupt_snapshot = std::vector<uint8_t>(graph.bytes().begin(), graph.bytes().end());
    check(!graph.redirect_incoming(1, 4, error), "reject stale predecessor patch bytes");
    check(std::equal(corrupt_snapshot.begin(), corrupt_snapshot.end(), graph.bytes().begin()) &&
              std::equal(before_cells.begin(), before_cells.end(), graph.bodies().begin()),
          "late redirect failure leaves earlier edges and inventory unchanged");
    X86::native_ci::write_word(const_cast<uint8_t *>(graph.bytes().data()) + last_site,
                               saved_word);

    check(graph.redirect_incoming(1, 4, error), "redirect every incoming edge");
    check(graph.bodies()[1].incoming.empty() && graph.bodies()[4].incoming.size() == 5,
          "replacement owns all predecessor and loop-back patch sites");
    for (unsigned n = 0; n < 5; ++n) {
        const auto &cell = graph.bodies()[n];
        uint32_t expected{};
        const auto delta = static_cast<int64_t>(graph.bodies()[4].offset) -
                           static_cast<int64_t>(cell.tail);
        check(cell.successor == 4 && X86::native_ci::encode_branch(delta, expected) &&
                  X86::native_ci::read_word(graph.bytes().data() + cell.tail) == expected,
              "redirected predecessor, self, and back-edge branch bytes");
    }
    check(graph.bodies()[4].successor == 4, "replacement's former back edge becomes self edge");
    check(graph.link(0, 2, true, error), "relink one predecessor after redirect");
    check(graph.bodies()[0].successor == 2 && graph.bodies()[2].incoming.size() == 1 &&
              graph.bodies()[4].incoming.size() == 4,
          "relink removes old incoming site and adds new target site");
    bool reverse_indices = true;
    for (size_t target = 0; target < graph.bodies().size(); ++target)
        for (size_t slot = 0; slot < graph.bodies()[target].incoming.size(); ++slot) {
            const auto &site = graph.bodies()[target].incoming[slot];
            reverse_indices &= graph.bodies()[site.predecessor].successor == target &&
                               graph.bodies()[site.predecessor].incoming_slot == slot;
        }
    check(reverse_indices, "all touched incoming and outgoing reverse indices agree");

    sequence fanin;
    check(fanin.append(image, binding, error), "append many-to-one target");
    if (fanin.bodies().empty()) return;
    size_t capacity_changes = 0, prior_capacity = fanin.bodies()[0].incoming.capacity();
    bool fanin_links = true;
    for (size_t n = 0; n < 256; ++n) {
        if (!fanin.append(image, binding, error) || !fanin.link(n + 1, 0, false, error)) {
            fanin_links = false;
            break;
        }
        const auto capacity = fanin.bodies()[0].incoming.capacity();
        if (capacity != prior_capacity) ++capacity_changes;
        prior_capacity = capacity;
    }
    check(fanin_links && fanin.bodies()[0].incoming.size() == 256,
          "construct 256 predecessors to one cell");
    check(capacity_changes <= 9 && prior_capacity >= 256,
          "incoming inventory grows geometrically, not once per edge");
    bool fanin_slots = fanin_links;
    if (fanin_links) for (size_t slot = 0; slot < 256; ++slot) {
        const auto &site = fanin.bodies()[0].incoming[slot];
        fanin_slots &= site.predecessor == slot + 1 &&
                       site.offset == fanin.bodies()[slot + 1].tail &&
                       fanin.bodies()[slot + 1].successor == 0 &&
                       fanin.bodies()[slot + 1].incoming_slot == slot;
    }
    check(fanin_slots, "all many-to-one reverse slots remain exact");
}

void check_handwritten_fault_order(MIR_context_t ctx, MIR_item_t driver) {
    constexpr uint64_t source_parameter = 1;
    constexpr uint64_t destination_parameter = 2;
    constexpr uint64_t offset_parameter = 3;
    constexpr unsigned source_reg = host_reg(X86_JIT_HR_SOURCE);
    constexpr unsigned destination_reg = host_reg(X86_JIT_HR_G0);
    constexpr unsigned return_reg = host_reg(X86_JIT_HR_RET);
    static_assert(source_reg < 31 && destination_reg < 31 && return_reg < 31);

    // ldr w9,[Xsource,#offset]; add w9,w9,#1; str w9,[Xsource,#offset].
    // The scratch result remains transient.  Resident flags and the guest GPR
    // are deliberately changed only after the potentially faulting store.
    std::vector<uint32_t> words{
        0xb9400009u,
        0x11000529u,
        0xb9000009u,
    };
#if X86_JIT_FLAG_NZCV
    words.push_back(0x52824686u); // mov w6,#0x1234
#if X86_JIT_NZCV_AUX_RESIDENT
    words.push_back(0x528acf0cu); // mov w12,#0x5678
#endif
#endif
    const size_t guest_mutation = words.size() * sizeof(uint32_t);
    words.push_back(0x11000400u); // add Wguest,Wguest,#1
    const size_t terminal = words.size() * sizeof(uint32_t);
    words.push_back(0xd61f0000u | (return_reg << 5));
    const std::array patches{
        patch{.kind = patch_kind::a64_rn, .offset = 0,
              .parameter_id = source_parameter},
        patch{.kind = patch_kind::a64_uimm12, .offset = 0,
              .parameter_id = offset_parameter, .scale_log2 = 2},
        patch{.kind = patch_kind::a64_rn, .offset = 8,
              .parameter_id = source_parameter},
        patch{.kind = patch_kind::a64_uimm12, .offset = 8,
              .parameter_id = offset_parameter, .scale_log2 = 2},
        patch{.kind = patch_kind::a64_rd, .offset = guest_mutation,
              .parameter_id = destination_parameter},
        patch{.kind = patch_kind::a64_rn, .offset = guest_mutation,
              .parameter_id = destination_parameter},
        patch{.kind = patch_kind::terminal, .offset = terminal,
              .reg = static_cast<uint8_t>(return_reg)},
    };
    const std::array recoveries{
        recovery_site{.offset = 0, .first_visible_mutation = 8,
                      .access_size = 4, .access = fault_access::load,
                      .memory = {.displacement = {0, offset_parameter},
                                 .base = {0, source_parameter}}},
        recovery_site{.offset = 8, .first_visible_mutation = 8,
                      .access_size = 4, .access = fault_access::store,
                      .memory = {.displacement = {0, offset_parameter},
                                 .base = {0, source_parameter},
                                 .value_register = {9}}},
    };
    std::string error;
    instruction_template image;
    check(image.define_aarch64(words, patches, recoveries, error),
          "accept hand-written fault-before-mutate stencil");
    if (!image.ready()) return;

    instruction_template invalid;
    auto bad_recovery = recoveries;
    bad_recovery[1].first_visible_mutation = 4;
    check(!invalid.define_aarch64(words, patches, bad_recovery, error),
          "reject fault site after declared architectural mutation");
    auto inconsistent_recovery = recoveries;
    inconsistent_recovery[0].memory.base.bits = 1;
    check(!invalid.define_aarch64(words, patches, inconsistent_recovery, error),
          "reject code and recovery operands with conflicting defaults");
    auto orphan_recovery = recoveries;
    orphan_recovery[0].memory.base.parameter_id = 99;
    check(!invalid.define_aarch64(words, patches, orphan_recovery, error),
          "reject recovery operand without a matching code patch");
    const std::array interleaved_recovery{
        recovery_site{.offset = 0, .first_visible_mutation = 4,
                      .access_size = 4, .access = fault_access::load,
                      .memory = {.displacement = {0, offset_parameter},
                                 .base = {0, source_parameter}}},
        recovery_site{.offset = 8, .first_visible_mutation = 8,
                      .access_size = 4, .access = fault_access::store,
                      .memory = {.displacement = {0, offset_parameter},
                                 .base = {0, source_parameter},
                                 .value_register = {9}}},
    };
    check(!invalid.define_aarch64(words, patches, interleaved_recovery, error),
          "reject atomic stencil mutation between faultable accesses");
    check(invalid.define_aarch64(words, patches, interleaved_recovery, error,
                                 fault_order::progressive),
          "require explicit progressive fault-order policy for partial commit");

    sequence program;
    for (unsigned n = 0; n < 2; ++n) {
        const std::array bindings{
            parameter{source_parameter, source_reg},
            parameter{destination_parameter, destination_reg},
            parameter{offset_parameter, 4u + 4u * n},
        };
        check(program.append(image, bindings, error),
              "instantiate hand-written operand-patched stencil");
    }
    check(program.bodies().size() == 2 && program.recovery_sites().size() == 4 &&
              program.recovery_sites()[0].cell == 0 &&
              program.recovery_sites()[1].cell == 0 &&
              program.recovery_sites()[2].cell == 1 &&
              program.recovery_sites()[3].cell == 1 &&
              program.recovery_sites()[0].offset == 0 &&
              program.recovery_sites()[1].offset == 8 &&
              program.recovery_sites()[2].offset == image.size() &&
              program.recovery_sites()[3].offset == image.size() + 8,
          "rebase exact recovery sites for each copied cell");
    auto *code = _MIR_publish_code(ctx, program.bytes().data(), program.bytes().size());
    check(code != nullptr, "publish hand-written copied sequence");
    auto published = code
        ? program.bind_published(code, program.bytes().size(), error) : std::nullopt;
    check(published.has_value(), "bind hand-written recovery inventory");
    if (!published) return;
    for (unsigned n = 0; n < 2; ++n) {
        for (const auto &expected : recoveries) {
            const auto *site = published->find_recovery(
                published->entry(n) + expected.offset);
            check(site && site->cell == n && site->access == expected.access &&
                      site->access_size == 4 && site->memory.base == source_reg &&
                      site->memory.displacement == static_cast<int64_t>(4u + 4u * n) &&
                      (site->access == fault_access::load ||
                       site->memory.value_register == 9),
                  "look up exact recovery metadata in an independent copied body");
        }
    }
    check(!published->find_recovery(published->entry(0) + 4),
          "reject a non-faulting host PC inside a copied body");

    hand_page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    hand_page = mmap(nullptr, hand_page_size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANON, -1, 0);
    check(hand_page != MAP_FAILED, "allocate protected page for hand-written stencil");
    if (hand_page == MAP_FAILED) return;
    struct sigaction action{}, old_segv{}, old_bus{};
    action.sa_sigaction = hand_fault_signal;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    check(!sigaction(SIGSEGV, &action, &old_segv) &&
              !sigaction(SIGBUS, &action, &old_bus),
          "install hand-written stencil fault observer");
    hand_faults = 0;
    hand_fault_bad = 0;
    hand_guest_register = destination_reg;
    for (unsigned n = 0; n < 2; ++n) {
        auto *target = reinterpret_cast<uint32_t *>(
            static_cast<uint8_t *>(hand_page) + 4 + 4 * n);
        *target = 40 + n;
        packet actual{};
        actual.gpr[0] = 9 + n;
        actual.source = reinterpret_cast<uintptr_t>(hand_page);
#if X86_JIT_FLAG_NZCV
        actual.nzcv = 0xa0000000u + n;
        hand_expected_nzcv = actual.nzcv;
#if X86_JIT_NZCV_AUX_RESIDENT
        actual.aux = 0x5500u + n;
        hand_expected_aux = actual.aux;
#endif
#endif
        hand_expected_pc = reinterpret_cast<uintptr_t>(published->entry(n));
        hand_expected_store_pc = reinterpret_cast<uintptr_t>(published->entry(n) + 8);
        hand_expected_address = reinterpret_cast<uintptr_t>(target);
        hand_expected_guest = actual.gpr[0];
        hand_expected_memory = *target;
        check(!mprotect(hand_page, hand_page_size, PROT_NONE),
              "protect hand-written stencil destination");
        X86::x86_jit_enter(
            reinterpret_cast<X86::x86_native_fn>(driver->u.func->machine_code),
            &actual, published->entry(n));
        check(*target == 41 + n && actual.gpr[0] == 10 + n
#if X86_JIT_FLAG_NZCV
                  && actual.nzcv == 0x1234u
#if X86_JIT_NZCV_AUX_RESIDENT
                  && actual.aux == 0x5678u
#endif
#endif
                  ,
              "commit memory before guest-register mutation after retry");
    }
    check(hand_faults == 4 && !hand_fault_bad,
          "faulting hand-written loads and stores preserve pre-mutation state");
    mprotect(hand_page, hand_page_size, PROT_READ | PROT_WRITE);
    sigaction(SIGBUS, &old_bus, nullptr);
    sigaction(SIGSEGV, &old_segv, nullptr);
    munmap(hand_page, hand_page_size);
    hand_page = nullptr;
}

void run_level(unsigned level) {
    auto ctx = MIR_init();
    MIR_set_thunk_prefix(ctx, 16, 16);
    MIR_gen_init(ctx);
    MIR_gen_set_optimize_level(ctx, level);
    instruction_template first, second;
    auto a = make_body(ctx, 0, first);
    auto b = make_body(ctx, 3, second);
    auto driver = make_driver(ctx);
    MIR_link(ctx, MIR_set_gen_interface, nullptr);
    MIR_gen(ctx, a);
    MIR_gen(ctx, b);
    MIR_gen(ctx, driver);
    std::string error;
    check(first.finish(a->u.func->machine_code, error), "validate first MIR template");
    check(second.finish(b->u.func->machine_code, error), "validate second MIR template");
    if (!first.ready() || !second.ready()) {
        MIR_gen_finish(ctx);
        MIR_finish(ctx);
        return;
    }
    check_graph_inventory(first);
    {
        const auto ret = static_cast<uint8_t>(host_reg(X86_JIT_HR_RET));
        const std::array<uint32_t, 2> fork_words{
            0x14000000u, 0xd61f0000u | (ret << 5)}; // b edge1; br edge0
        const std::array fork_patches{
            patch{.kind = patch_kind::edge, .offset = 0},
            patch{.kind = patch_kind::terminal, .offset = 4, .reg = ret}};
        const std::array<recovery_site, 0> no_recovery{};
        instruction_template fork;
        check(fork.define_aarch64(fork_words, fork_patches, no_recovery, error),
              "construct checked multi-edge template");
        sequence graph;
        const std::array left_binding{parameter{0, 0x1111}};
        const std::array right_binding{parameter{0, 0x2222}};
        check(graph.append(fork, {}, error) && graph.append(first, left_binding, error) &&
                  graph.append(first, right_binding, error),
              "append a two-way weave without adding control cells");
        check(graph.bodies().size() == 3 && graph.bodies()[0].edges.size() == 1,
              "keep guest-cell numbering dense with an interior exit");
        const std::array<uint64_t, 2> publication_prefix{};
        check(!graph.publish_thunk(ctx,
                  std::span<const uint8_t>{
                      reinterpret_cast<const uint8_t *>(publication_prefix.data()),
                      sizeof(publication_prefix)}, error),
              "reject publication before every interior edge is linked");
        check(graph.link_edge(0, 1, 1, false, error) &&
                  graph.link(0, 2, false, error),
              "link both exits from one copied guest cell");
        if (graph.bodies().size() == 3 && graph.bodies()[0].edges.size() == 1) {
            const auto interior = graph.bodies()[0].edges[0].offset;
            check(graph.bodies()[1].incoming ==
                      std::vector<sequence::incoming_patch>{{0, interior, 1}} &&
                      graph.bodies()[2].incoming ==
                      std::vector<sequence::incoming_patch>{{0, graph.bodies()[0].tail, 0}},
                  "inventory each branch site and its edge identity");
            check(graph.redirect_incoming(1, 2, error) &&
                      graph.bodies()[1].incoming.empty() &&
                      graph.bodies()[2].incoming.size() == 2 &&
                      graph.bodies()[0].edges[0].successor == 2 &&
                      graph.bodies()[0].successor == 2,
                  "redirect one arm without losing the other arm's inventory");
        }
        instruction_template corrupt;
        auto corrupt_words = fork_words;
        corrupt_words[0] = 0xd503201fu;
        check(!corrupt.define_aarch64(corrupt_words, fork_patches, no_recovery, error),
              "reject an interior edge whose bytes disagree with its declaration");

        sequence controlled;
        check(controlled.append(first, left_binding, error) &&
                  controlled.append(first, right_binding, error) &&
                  controlled.append_control(fork, {}, error),
              "append control flow after the dense guest-cell inventory");
        check(controlled.guest_count() == 2 && controlled.bodies().size() == 3 &&
                  controlled.bodies()[0].guest && controlled.bodies()[1].guest &&
                  !controlled.bodies()[2].guest,
              "exclude control fragments from guest recovery ordinals");
        check(controlled.link(0, 2, false, error) &&
                  controlled.link_edge(2, 1, 0, false, error) &&
                  controlled.link(2, 1, false, error),
              "link guest cells through an out-of-line control weave");
        check(controlled.append(first, left_binding, error) &&
                  controlled.guest_count() == 3 && controlled.bodies().size() == 4 &&
                  controlled.guest_body(1) == 1 && controlled.guest_body(2) == 3 &&
                  controlled.guest_body(3) == sequence::no_body,
              "a guest cell after a control fragment keeps a dense guest ordinal");
    }
    check(first.patches().size() == 2 && second.patches().size() == 2,
          "MIR exported each operand and terminal JRET");
    const auto original_first = std::vector<uint8_t>(first.bytes().begin(), first.bytes().end());
    const auto original_second = std::vector<uint8_t>(second.bytes().begin(), second.bytes().end());
    instruction_template corrupt_template;
    std::vector<MIR_stencil_patch_t> mir_patches;
    for (const auto &site : first.patches()) {
        MIR_stencil_patch_t exported{};
        exported.kind = site.kind == patch_kind::constant64
            ? MIR_STENCIL_PATCH_CONST64 : MIR_STENCIL_PATCH_JRET;
        exported.offset = site.offset;
        exported.parameter_id = site.parameter_id;
        exported.initial_bits = site.initial_bits;
        exported.reg = site.reg;
        mir_patches.push_back(exported);
    }
    instruction_template::capture(&corrupt_template, first.size(), first.size(),
                                  mir_patches.data(), mir_patches.size());
    auto corrupt_bytes = original_first;
    const auto operand_patch = std::find_if(first.patches().begin(), first.patches().end(),
        [](const auto &patch) { return patch.kind == patch_kind::constant64; });
    if (operand_patch != first.patches().end()) {
        X86::native_ci::write_word(corrupt_bytes.data() + operand_patch->offset, 0xd503201fu);
        check(!corrupt_template.finish(corrupt_bytes.data(), error),
              "reject MIR operand metadata that disagrees with code");
    }
    for (bool fallthrough : {false, true}) {
        // Each pair produces two independent copies of each shared template.
        for (uint64_t value : {0ull, 1ull, 0xffffffffffffffffull, 0x8000000000000000ull,
                               0x123456789abcdef0ull}) {
            std::array<sequence, 2> programs;
            std::array<uint8_t *, 2> code{};
            std::array<std::optional<sequence::publication>, 2> published;
            for (unsigned n = 0; n < programs.size(); ++n) {
                const std::array p0{parameter{0, value ^ n}};
                const std::array p1{parameter{0, ~value ^ n}};
                check(programs[n].append(first, p0, error), "instantiate first template");
                check(programs[n].append(second, p1, error), "instantiate second template");
                check(programs[n].link(0, 1, fallthrough, error), "link copied successors");
                const auto bytes = programs[n].bytes();
                const auto bodies = programs[n].bodies();
                check(bodies.size() == 2 && bodies[0].offset == 0 &&
                          bodies[1].offset == first.size(), "stencil body layout");
                if (bodies.size() == 2) {
                    const uint32_t expected_tail = fallthrough ? 0xd503201fu : 0x14000001u;
                    check(X86::native_ci::read_word(bytes.data() + bodies[0].tail) == expected_tail,
                          "explicit successor patch encoding");
                    const auto check_operand = [&](const instruction_template &image,
                                                   size_t offset, uint64_t expected) {
                        for (const auto &patch : image.patches()) {
                            if (patch.kind != patch_kind::constant64) continue;
                            // The slot's MOVZ or MOVN, its MOVKs and NOPs, run on the register.
                            uint64_t decoded = 0;
                            bool encoded = true;
                            for (unsigned part = 0; part < 4; ++part) {
                                const auto word = X86::native_ci::read_word(
                                    bytes.data() + offset + patch.offset + part * 4);
                                if (word == 0xd503201fu) continue;
                                const unsigned shift = 16 * ((word >> 21) & 3);
                                const uint64_t imm = uint64_t((word >> 5) & 0xffffu) << shift;
                                encoded &= (word & 0x1fu) == patch.reg;
                                switch (word & 0xff800000u) {
                                    case 0xd2800000u: decoded = imm; break;
                                    case 0x92800000u: decoded = ~imm; break;
                                    case 0xf2800000u: decoded = (decoded & ~(uint64_t{0xffff} << shift)) | imm; break;
                                    default: encoded = false;
                                }
                            }
                            check(encoded && decoded == expected, "explicit operand patch encoding");
                        }
                    };
                    check_operand(first, bodies[0].offset, value ^ n);
                    check_operand(second, bodies[1].offset, ~value ^ n);
                    check(X86::native_ci::read_word(bytes.data() + bodies[1].tail) ==
                              X86::native_ci::read_word(original_second.data() + second.tail_offset()),
                          "final JRET remains intact");
                }
                code[n] = _MIR_publish_code(ctx, bytes.data(), bytes.size());
                check(code[n] != nullptr, "publish copied sequence");
                if (code[n]) {
                    check(!programs[n].bind_published(code[n], bytes.size() - 4, error),
                          "reject mismatched published image length");
                    published[n] = programs[n].bind_published(code[n], bytes.size(), error);
                    check(published[n].has_value() && published[n]->entry(0) == code[n] &&
                              published[n]->entry(1) == code[n] + first.size() &&
                              published[n]->exit_site(0) == code[n] + first.tail_offset() &&
                              published[n]->inventory()[0].end == first.size(),
                          "bind executable pointers from the copied cell inventory");
                }
                programs[n] = sequence{}; // published code must own its bytes
            }
            check(code[0] != code[1], "separate instances have separate code addresses");
            for (unsigned n = 0; n < programs.size(); ++n) {
                packet actual{};
                for (unsigned r = 0; r < actual.gpr.size(); ++r)
                    actual.gpr[r] = 0xaabbccdd00110000ull + r * 0x101;
                actual.mask = 0x1122334455667788ull;
                actual.source = 0x8877665544332211ull;
                actual.entry = 0x0123456789abcdefull;
#if X86_JIT_PC_RESIDENT
                actual.pc = 0xa0b0c0d0e0f00123ull;
#endif
#if X86_JIT_FLAG_NZCV
                actual.nzcv = 0x00000000a55a5aa5ull;
#if X86_JIT_NZCV_AUX_RESIDENT
                actual.aux = 0x000000000000a5a5ull;
#endif
#endif
                auto expected = actual;
                expected.gpr[0] = value ^ n;
                expected.gpr[3] = ~value ^ n;
                if (published[n]) X86::x86_jit_enter(
                    reinterpret_cast<X86::x86_native_fn>(driver->u.func->machine_code),
                    &actual, published[n]->entry(0));
                check(actual.gpr == expected.gpr, "patched values and preserved guest GPR bank");
                check(actual.mask == expected.mask && actual.source == expected.source &&
                          actual.entry == expected.entry, "preserved transition carrier bank");
#if X86_JIT_PC_RESIDENT
                check(actual.pc == expected.pc, "preserved resident guest PC");
#endif
#if X86_JIT_FLAG_NZCV
                check(actual.nzcv == expected.nzcv, "preserved resident NZCV bank");
#if X86_JIT_NZCV_AUX_RESIDENT
                check(actual.aux == expected.aux, "preserved resident auxiliary flags");
#endif
#endif
                check(actual.seen_cpu == reinterpret_cast<uintptr_t>(&actual) &&
                          actual.seen_leave != 0, "preserved CPU and return carriers");
            }
        }
    }
    check(std::equal(first.bytes().begin(), first.bytes().end(), original_first.begin()) &&
              std::equal(second.bytes().begin(), second.bytes().end(), original_second.begin()),
          "template bytes remain immutable across all instances");
    check_handwritten_fault_order(ctx, driver);
    {
        const auto ret = static_cast<uint8_t>(host_reg(X86_JIT_HR_RET));
        const std::array<recovery_site, 0> no_recovery{};
        const std::array terminal_patch{
            patch{.kind = patch_kind::terminal, .offset = 4, .reg = ret}};
        const std::array<uint32_t, 2> prefix_words{
            0x91000400u, 0xd61f0000u | (ret << 5)}; // add x0,x0,#1; br return
        const std::array<uint32_t, 2> body_words{
            0x91000800u, 0xd61f0000u | (ret << 5)}; // add x0,x0,#2; br return
        const std::array<uint32_t, 2> suffix_words{
            0x91001000u, 0xd61f0000u | (ret << 5)}; // add x0,x0,#4; br return
        instruction_template prefix, body, suffix;
        sequence shelled;
        check(prefix.define_aarch64(prefix_words, terminal_patch, no_recovery, error) &&
                  body.define_aarch64(body_words, terminal_patch, no_recovery, error) &&
                  suffix.define_aarch64(suffix_words, terminal_patch, no_recovery, error),
              "construct checked block-shell templates");
        sequence redirected_prefix;
        check(redirected_prefix.set_prefix(prefix, {}, error) &&
                  redirected_prefix.append(body, {}, error) &&
                  redirected_prefix.append(body, {}, error) &&
                  redirected_prefix.redirect_incoming(0, 1, error) &&
                  X86::native_ci::read_word(
                      redirected_prefix.bytes().data() + 4) == 0x14000003u,
              "redirect the block-prefix edge with a replaced first cell");
        check(shelled.set_prefix(prefix, {}, error) &&
                  shelled.append(body, {}, error) &&
                  shelled.append_suffix(suffix, {}, error) &&
                  shelled.link_to_suffix(0, true, error),
              "wrap one guest cell without changing its inventory index");
        check(shelled.bodies().size() == 1 && shelled.bodies()[0].offset == 8 &&
                  shelled.bodies()[0].exits_to_suffix &&
                  X86::native_ci::read_word(shelled.bytes().data() + 4) == 0xd503201fu &&
                  X86::native_ci::read_word(shelled.bytes().data() + 12) == 0xd503201fu,
              "link prefix, guest cell and suffix by fallthrough");
        check(!shelled.append(body, {}, error),
              "reject a guest cell appended after the block suffix");
        const std::array<uint64_t, 2> shell_prefix{
            0x1111222233334444ull, 0x5555666677778888ull};
        const auto shell_prefix_bytes = std::span<const uint8_t>{
            reinterpret_cast<const uint8_t *>(shell_prefix.data()),
            sizeof(shell_prefix)};
        auto published_shell = shelled.publish_thunk(ctx, shell_prefix_bytes, error);
        check(published_shell && published_shell->block_entry() &&
                  published_shell->entry(0) == published_shell->block_entry() + 8,
              "separate block entry from exact guest-cell entry");
        if (published_shell) {
            packet actual{};
            actual.gpr[0] = 10;
            X86::x86_jit_enter(
                reinterpret_cast<X86::x86_native_fn>(driver->u.func->machine_code),
                &actual, published_shell->block_entry());
            check(actual.gpr[0] == 17,
                  "execute copied prefix, guest cell and suffix in order");
        }

        // Straight-line layout: no exit words between prefix, cells and suffix, and a
        // cell's outlined section placed after the whole owner.
        //   cbnz x0,Lcold; Lback: add x0,x0,#8; br return || Lcold: add x0,x0,#16; b Lback
        const std::array<uint32_t, 5> cold_words{
            0xb5000000u, 0x91002000u, 0xd61f0000u | (ret << 5), 0x91004000u, 0x14000000u};
        const std::array cold_patches{
            patch{.kind = patch_kind::terminal, .offset = 8, .reg = ret},
            patch{.kind = patch_kind::cold_link, .offset = 0, .initial_bits = 12, .reg = 1},
            patch{.kind = patch_kind::cold_link, .offset = 16, .initial_bits = 4, .reg = 0}};
        instruction_template outlined;
        check(outlined.define_aarch64(cold_words, cold_patches, no_recovery, error,
                                      fault_order::atomic_instruction, 12) &&
                  outlined.cold_offset() == 12 && outlined.tail_offset() == 8 &&
                  X86::native_ci::read_word(outlined.bytes().data()) == 0xb5000060u &&
                  X86::native_ci::read_word(outlined.bytes().data() + 16) == 0x17fffffdu,
              "define a template with an outlined section and local cold links");
        instruction_template rejected;
        const std::array same_section{
            patch{.kind = patch_kind::terminal, .offset = 8, .reg = ret},
            patch{.kind = patch_kind::cold_link, .offset = 0, .initial_bits = 4, .reg = 0}};
        check(!rejected.define_aarch64(cold_words, same_section, no_recovery, error,
                                       fault_order::atomic_instruction, 12),
              "reject a cold link that stays in its section");
        check(!rejected.define_aarch64(cold_words, cold_patches, no_recovery, error,
                                       fault_order::atomic_instruction, 16),
              "reject a terminal that does not end the inline section");

        sequence straight;
        straight.fall_through_next();
        check(!straight.append(body, {}, error), "reject fall-through without a predecessor");
        check(straight.set_prefix(prefix, {}, error), "straight-line prefix");
        straight.fall_through_next();
        check(straight.append(body, {}, error), "prefix runs into cell 0");
        straight.fall_through_next();
        check(straight.append(outlined, {}, error), "cell 0 runs into cell 1");
        check(straight.link(0, 1, true, error) && !straight.link(0, 0, false, error),
              "an elided exit keeps its successor");
        check(!straight.redirect_incoming(1, 0, error),
              "refuse to redirect a fall-through successor");
        check(!straight.publish_thunk(ctx, shell_prefix_bytes, error), "refuse unplaced outlined code");
        straight.fall_through_next();
        check(straight.append_suffix(suffix, {}, error) &&
                  straight.link_to_suffix(1, true, error),
              "last cell runs into the suffix");
        const auto straight_word = [&](size_t offset) {
            return X86::native_ci::read_word(straight.bytes().data() + offset);
        };
        check(straight.bytes().size() == 32 && straight.bodies().size() == 2 &&
                  straight.bodies()[0].offset == 4 && straight.bodies()[0].end == 8 &&
                  straight.bodies()[0].elided && straight.bodies()[0].successor == 1 &&
                  straight.bodies()[1].offset == 8 && straight.bodies()[1].end == 16 &&
                  straight.bodies()[1].exits_to_suffix &&
                  straight_word(0) == 0x91000400u && straight_word(4) == 0x91000800u &&
                  straight_word(8) == 0xb5000080u && straight_word(12) == 0x91002000u &&
                  straight_word(16) == 0x91001000u && straight_word(24) == 0x91004000u &&
                  straight_word(28) == 0x17fffffcu,
              "lay out cells back to back with outlined code after the suffix");
        bool nop = false;
        for (size_t offset = 0; offset < straight.bytes().size(); offset += 4)
            nop |= straight_word(offset) == 0xd503201fu;
        check(!nop, "straight-line layout has no NOP");
        if (auto published = straight.publish_thunk(ctx, shell_prefix_bytes, error)) {
            packet actual{};
            actual.gpr[0] = 10;
            X86::x86_jit_enter(
                reinterpret_cast<X86::x86_native_fn>(driver->u.func->machine_code),
                &actual, published->block_entry());
            check(actual.gpr[0] == 41, "execute straight-line cells and outlined code");
        } else {
            check(false, "publish straight-line sequence");
        }

        // A wrapper with its own outlined section around a cell with one: inline code
        // of both first, then both outlined sections.
        //   cbz x0,Lzero; br return || Lzero: add x0,x0,#32; br return
        const std::array<uint32_t, 4> gate_words{
            0xb4000000u, 0xd61f0000u | (ret << 5), 0x91008000u, 0xd61f0000u | (ret << 5)};
        const std::array gate_patches{
            patch{.kind = patch_kind::terminal, .offset = 4, .reg = ret},
            patch{.kind = patch_kind::cold_link, .offset = 0, .initial_bits = 8, .reg = 1}};
        instruction_template gate, wrapped;
        check(gate.define_aarch64(gate_words, gate_patches, no_recovery, error,
                                  fault_order::atomic_instruction, 8) &&
                  wrapped.define_wrapped(outlined, gate, error) &&
                  wrapped.cold_offset() == 16 && wrapped.tail_offset() == 12 &&
                  wrapped.size() == 32,
              "wrap a cell and a gate, both with outlined sections");
        sequence gated;
        gated.wrap_next(gate, {});
        check(!gated.set_prefix(prefix, {}, error), "a wrapper applies to guest cells only");
        gated = sequence{};
        check(gated.set_prefix(prefix, {}, error), "gated prefix");
        gated.wrap_next(gate, {});
        gated.fall_through_next();
        check(gated.append(outlined, {}, error) && gated.guest_count() == 1,
              "wrapped cell stays one guest body");
        gated.fall_through_next();
        check(gated.append_suffix(suffix, {}, error), "gated suffix");
        if (auto published = gated.publish_thunk(ctx, shell_prefix_bytes, error)) {
            // 10: the cell's outlined path, then the gate falls into the suffix (39).
            // -25: the cell leaves x0 zero, so the gate's outlined exit returns 32.
            for (const uint64_t start : {uint64_t{10}, ~uint64_t{24}}) {
                packet actual{};
                actual.gpr[0] = start;
                X86::x86_jit_enter(
                    reinterpret_cast<X86::x86_native_fn>(driver->u.func->machine_code),
                    &actual, published->block_entry());
                check(actual.gpr[0] == (start == 10 ? 39u : 32u),
                      "execute wrapped inline and outlined paths");
            }
        } else {
            check(false, "publish wrapped sequence");
        }
    }
    {
        sequence owner_program;
        const std::array binding{parameter{0, 0x0123456789abcdefull}};
        check(owner_program.append(first, binding, error),
              "construct prefix-bearing copied sequence");
        const std::array<uint64_t, 2> prefix{
            0xfeedfacecafebeefull, 0x0ddc0ffeebadf00dull};
        const auto prefix_bytes = std::span<const uint8_t>{
            reinterpret_cast<const uint8_t *>(prefix.data()), sizeof(prefix)};
        auto owner_publication = owner_program.publish_thunk(ctx, prefix_bytes, error);
        check(owner_publication.has_value(),
              "publish copied sequence through prefix-bearing executable allocator");
        if (owner_publication) {
            auto *entry = owner_publication->entry(0);
            check(!(reinterpret_cast<uintptr_t>(entry) & 15u) &&
                      !std::memcmp(entry - 16, prefix.data(), sizeof(prefix)),
                  "preserve P/P-8/P-16 publication layout");
            packet actual{};
            X86::x86_jit_enter(
                reinterpret_cast<X86::x86_native_fn>(driver->u.func->machine_code),
                &actual, entry);
            check(actual.gpr[0] == binding[0].bits,
                  "execute prefix-bearing copied sequence at P");
        }
        check(!owner_program.publish_thunk(ctx, {}, error),
              "reject copied publication with the wrong prefix contract");
    }
    sequence invalid;
    check(!invalid.append(first, {}, error), "reject missing operand");
    check(invalid.bytes().empty(), "failed append leaves sequence unchanged");
    const std::array extra{parameter{1, 0}};
    check(!invalid.append(first, extra, error), "reject unknown operand");
    const std::array duplicates{parameter{0, 1}, parameter{0, 2}};
    check(!invalid.append(first, duplicates, error), "reject duplicate operand");
    check(!invalid.link(0, 1, true, error), "reject nonexistent successor");
    MIR_gen_finish(ctx);
    MIR_finish(ctx);
    sequence after_context;
    const std::array binding{parameter{0, 0xdecafbad01234567ull}};
    check(after_context.append(first, binding, error), "template survives MIR context lifetime");
    check(after_context.bytes().size() == first.size(), "context-independent template bytes");
}
#endif
} // namespace

int main() {
#if !defined(__aarch64__)
    std::puts("x86 native CI stencil test requires native AArch64");
    return 77;
#else
    uint32_t branch;
    check(X86::native_ci::encode_branch(4, branch) && branch == 0x14000001u, "forward branch");
    check(X86::native_ci::encode_branch(-4, branch) && branch == 0x17ffffffu, "backward branch");
    check(X86::native_ci::encode_branch(-(int64_t{1} << 27), branch), "negative branch range edge");
    check(X86::native_ci::encode_branch((int64_t{1} << 27) - 4, branch), "positive branch range edge");
    check(!X86::native_ci::encode_branch(int64_t{1} << 27, branch), "reject positive range overflow");
    check(!X86::native_ci::encode_branch(-(int64_t{1} << 27) - 4, branch), "reject negative range overflow");
    check(!X86::native_ci::encode_branch(2, branch), "reject misaligned branch");
    for (unsigned level : {0u, 2u}) run_level(level);
    std::printf("native CI stencils: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
#endif
}
