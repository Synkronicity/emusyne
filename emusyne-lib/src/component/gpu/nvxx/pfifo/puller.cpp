#include "../nvxx.h"
#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

namespace NVxx {
u32 core::instance_dword(u32 offset) { return instance_dword(port.memory(port.context), offset); }

void core::instance_write_dword(u32 offset, u32 value) {
    if (port.coherent_write) {
        port.coherent_write(port.context, instance_address(offset), &value, 4);
        return;
    }
    u8 *const memory = port.memory(port.context);
    for (u32 i = 0; i < 4; ++i) memory[instance_address(offset + i)] = static_cast<u8>(value >> (i * 8));
}

// RAMHT entries are (handle, instance>>4 | engine<<16 | chid<<24 | valid).
// The handle folds in chunks of the chip's width, the channel mixes into the
// top four bits, and collisions continue for up to the programmed search count.
bool core::ramht_lookup(u32 handle, u32 chid, u32 &instance, u32 &engine) {
    const u32 ramht = pfifo.ramht;
    const u32 base = (ramht & 0x1f0u) << 8;
    const u32 bits = model.ramht_fold_base + ((ramht >> 16) & 3);
    const u32 mask = (1u << bits) - 1;
    u32 hash = 0;
    for (u32 h = handle; h; h >>= bits) hash ^= h & mask;
    hash = (hash ^ (chid << (bits - 4))) & mask;
    for (u32 probe = 0; probe < pfifo.hash_search(); ++probe) {
        const u32 entry = base + ((hash + probe) & mask) * 8;
        if (entry + 8 > regs::instance_bytes) return false;
        const u32 word0 = instance_dword(entry), word1 = instance_dword(entry + 4);
        if (word0 == handle && (word1 & 0x80000000u) && ((word1 >> 24) & 0x1f) == chid) {
            instance = (word1 & 0xffffu) << 4;
            engine = (word1 >> 16) & 3;
            return true;
        }
    }
    return false;
}

// Methods below 100h belong to the FIFO object. SET_OBJECT resolves its handle through RAMHT
// before PGRAPH binds the instance. REF_CNT updates the channel reference read back through USER.
// RAMHT also names each object's engine, which the puller records per subchannel in
// CACHE1_ENGINE. Methods on an object RAMHT marks SOFTWARE, engine 0, do not reach PGRAPH:
// the puller stops on them with CACHE_ERROR and leaves the method at CACHE1 GET for the
// driver's interrupt handler, the resolved instance of any object it names in HASH. The
// handler advances GET and turns PULL0 back on.
template<bool observed>
bool core::puller_method(u32 subchannel, u32 method, u32 parameter) {
    auto &cache = pfifo.cache;
    const u32 chid = cache.push1 & 0x1f, shift = (subchannel & 7) * 4;
    if (chid != context_channel && !graphics_context_ready(chid)) {
        if (method == 0x50) { // REF_CNT is the FIFO's own
            cache.ref = parameter;
            return true;
        }
        request_graphics_context(chid, subchannel, method, parameter);
        return false;
    }
    if (method == 0) {
        u32 instance, engine;
        if (ramht_lookup(parameter, chid, instance, engine)) {
            cache.engine = (cache.engine & ~(0xfu << shift)) | (engine << shift);
            software_bound = engine ? software_bound & ~(1u << subchannel) : software_bound | (1u << subchannel);
            cache.hash1 = instance >> 4;
            if (!engine) {
                software_method(subchannel, method, parameter);
                return true;
            }
            parameter = instance;
        }
        pgraph_method_as<observed>(subchannel, 0, parameter);
        return true;
    }
    if (method == 0x50) {
        cache.ref = parameter;
        return true;
    }
    if (method >= 0x100 && (software_bound & (1u << subchannel)) && !((cache.engine >> shift) & 0xf)) {
        u32 instance, engine;
        if (method >= 0x180 && method < 0x200 && ramht_lookup(parameter, chid, instance, engine)) cache.hash1 = instance >> 4;
        software_method(subchannel, method, parameter);
        return true;
    }
    pgraph_method_as<observed>(subchannel, method, parameter);
    return true;
}

#if EMUSYNE_TEST_ENV
namespace {
template<class T> bool same_vector(const std::vector<T> &a, const std::vector<T> &b) {
    return a.size() == b.size() && (a.empty() || !std::memcmp(a.data(), b.data(), a.size() * sizeof(T)));
}
template<class T> bool same_blocks(const graphics::shared_blocks<T> &a, const graphics::shared_blocks<T> &b) {
    if (a.written != b.written) return false;
    for (size_t i = 0; i < a.recent.size(); ++i) {
        if (!a.recent[i] != !b.recent[i]) return false;
        if (a.recent[i] && a.recent[i] != b.recent[i] && std::memcmp(a.recent[i].get(), b.recent[i].get(), sizeof(T)))
            return false;
    }
    return true;
}
// graphics' bytes compared as bytes: all but its padding (bytes no constructor writes) and the members holding
// pointers, which are compared by what they point at.
struct graphics_bytes {
    std::vector<std::pair<size_t, size_t>> ranges;
    size_t padding{};
};
const graphics_bytes &graphics_layout() {
    static const graphics_bytes layout = [] {
        graphics_bytes out;
        alignas(graphics) static unsigned char zeros[sizeof(graphics)], ones[sizeof(graphics)];
        std::memset(zeros, 0, sizeof zeros);
        std::memset(ones, 0xff, sizeof ones);
        auto *a = new (zeros) graphics;
        auto *b = new (ones) graphics;
        std::vector<bool> compared(sizeof(graphics));
        for (size_t i = 0; i < compared.size(); ++i) compared[i] = zeros[i] == ones[i];
        out.padding = static_cast<size_t>(std::count(compared.begin(), compared.end(), false));
        const auto deep = [&](const auto &member) {
            const size_t at = static_cast<size_t>(reinterpret_cast<const unsigned char *>(&member) - zeros);
            std::fill_n(compared.begin() + static_cast<std::ptrdiff_t>(at), sizeof member, false);
        };
        // One added to graphics and missing here shows as a difference in its pointers.
        deep(a->cc_kept);
        deep(a->inline_array);
        deep(a->inline_elements);
        deep(a->moved_arrays);
        deep(a->imm_vertices);
        deep(a->program_blocks);
        deep(a->constant_blocks);
        deep(a->fixed_blocks);
        a->~graphics();
        b->~graphics();
        for (size_t i = 0; i < compared.size();) {
            if (!compared[i]) { ++i; continue; }
            size_t end = i;
            while (end < compared.size() && compared[end]) ++end;
            out.ranges.emplace_back(i, end);
            i = end;
        }
        return out;
    }();
    return layout;
}
// Where two states differ (nullptr: nowhere), with an offset, size or method in detail; the owners of the methods
// owner_compared names (nullptr: all).
const char *state_difference(const graphics &a, const graphics &b, const std::array<u8, 0x800> &owners_a,
                             const std::array<u8, 0x800> &owners_b, u64 serial_a, u64 serial_b, u64 &detail,
                             bool (*owner_compared)(u32 method) = nullptr) {
    const auto *x = reinterpret_cast<const unsigned char *>(&a), *y = reinterpret_cast<const unsigned char *>(&b);
    for (const auto &[begin, end] : graphics_layout().ranges)
        if (std::memcmp(x + begin, y + begin, end - begin))
            for (size_t i = begin; i < end; ++i)
                if (x[i] != y[i]) return detail = i, "PGRAPH byte at offset";
    if (!same_vector(a.cc_kept, b.cc_kept)) return detail = a.cc_kept.size(), "PGRAPH cc_kept";
    if (!same_vector(a.inline_array, b.inline_array)) return detail = a.inline_array.size(), "PGRAPH inline_array";
    if (!same_vector(a.inline_elements, b.inline_elements)) return detail = a.inline_elements.size(), "PGRAPH inline_elements";
    if (!same_vector(a.moved_arrays, b.moved_arrays)) return detail = a.moved_arrays.size(), "PGRAPH moved_arrays";
    if (!same_vector(a.imm_vertices, b.imm_vertices)) return detail = a.imm_vertices.size(), "PGRAPH imm_vertices";
    if (!same_blocks(a.program_blocks, b.program_blocks)) return detail = 0, "PGRAPH program_blocks";
    if (!same_blocks(a.constant_blocks, b.constant_blocks)) return detail = 0, "PGRAPH constant_blocks";
    if (!same_blocks(a.fixed_blocks, b.fixed_blocks)) return detail = 0, "PGRAPH fixed_blocks";
    for (size_t i = 0; i < owners_a.size(); ++i)
        if (owners_a[i] != owners_b[i] && (!owner_compared || owner_compared(static_cast<u32>(i * 4))))
            return detail = i * 4, "method owner of method";
    if (serial_a != serial_b) return detail = serial_a - serial_b, "draw state serial, first minus second";
    return nullptr;
}
} // namespace

// Between two cores the owners of the methods a burst may take: the one-word path's draw methods (BEGIN_END, the
// index lists) skip pgraph_apply and leave theirs unset.
const char *core::state_difference(const core &a, const core &b, u64 &detail) {
    return NVxx::state_difference(a.pgraph, b.pgraph, a.method_owner, b.method_owner, a.draw_state_serial,
                                  b.draw_state_serial, detail, &burst_state_method);
}

// XBOX_TEST_BURST_VERIFY (test builds): a run of state words puller_burst_state took, taken again from the same
// state through the one-word path. PGRAPH is compared byte for byte: its containers and shared blocks by what they
// hold, the rest by its bytes, padding (bytes no constructor writes) left out.
struct core::burst_verify_state {
    u32 every{1};
    u64 seen{}, passages{}, words{}, unreplayed{}, unreplayed_words{};
    graphics before, burst;
    std::array<u8, 0x800> owner_before{}, owner_burst{};
    u64 serial_before{}, serial_burst{};
    // Verified words by method; why verified runs ended (stop_names); words the renderer might have held before.
    std::array<u64, 0x800> method_words{};
    static constexpr const char *stop_names[] = {"at the last word given", "interrupt", "context request", "NOTIFY",
                                                 "2D upload", "method the burst leaves", "method with no owner yet",
                                                 "handler declined"};
    std::array<u64, std::size(stop_names)> stops{};
    u64 may_hold{};
    const std::array<u8, 0x800> &owners; // the core's method_owner
    burst_verify_state(u32 every_nth, const std::array<u8, 0x800> &method_owner) : every(every_nth), owners(method_owner) {
        std::fprintf(stderr, "[burst-verify] every %u runs of state words; PGRAPH %zu bytes, %zu of them padding\n",
                     every, sizeof(graphics), graphics_layout().padding);
    }
    void summary() const {
        std::fprintf(stderr, "[burst-verify] %llu runs (%llu words) verified, no difference; %llu runs (%llu words) not "
                     "replayed (they reached the host's recording)\n", static_cast<unsigned long long>(passages),
                     static_cast<unsigned long long>(words), static_cast<unsigned long long>(unreplayed),
                     static_cast<unsigned long long>(unreplayed_words));
    }
    ~burst_verify_state() {
        summary();
        std::fprintf(stderr, "[burst-verify] verified runs ended:");
        for (size_t i = 0; i < stops.size(); ++i)
            std::fprintf(stderr, "%s %s %llu", i ? "," : "", stop_names[i], static_cast<unsigned long long>(stops[i]));
        std::fprintf(stderr, "; the renderer might hold before %llu words\n[burst-verify] words by method/owner:",
                     static_cast<unsigned long long>(may_hold));
        for (size_t i = 0; i < method_words.size(); ++i)
            if (method_words[i])
                std::fprintf(stderr, " %04zx/%u:%llu", i * 4, owners[i], static_cast<unsigned long long>(method_words[i]));
        // Methods a burst may take that ran here (they have an owner) and were never verified in one.
        std::fprintf(stderr, "\n[burst-verify] run but never verified in a burst, method/owner:");
        for (size_t i = 0; i < method_words.size(); ++i) {
            const u8 owner = owners[i];
            if (!method_words[i] && burst_state_method(static_cast<u32>(i * 4)) &&
                (owner == 1 || owner == 2 || owner == 3 || owner == 5))
                std::fprintf(stderr, " %04zx/%u", i * 4, owner);
        }
        std::fprintf(stderr, "\n");
    }
};

#endif

// Methods that only accumulate: ARRAY_ELEMENT16/32, an indexed draw's index list, Xbox Direct3D
// pushes every index; INLINE_ARRAY, inline vertices; zero NOPs; transform constant uploads.
u32 core::puller_burst(u32 subchannel, u32 method, bool increments, const u8 *bytes, u32 word_count) {
    if (pgraph.notify_pending || g2d.pending) return 0;
    const auto &cache = pfifo.cache;
    const u32 engine_shift = (subchannel & 7) * 4;
    if ((cache.push1 & 0x1f) != context_channel || ((software_bound & (1u << subchannel)) && !((cache.engine >> engine_shift) & 0xf))) return 0;
    const u32 object_class = pgraph.context_cache[subchannel & 7][0] & 0xfff;
    if (!object_class || is_2d_class(object_class)) return 0;
    const auto word = [bytes](u32 i) {
        u32 w;
        std::memcpy(&w, bytes + static_cast<size_t>(i) * 4, 4);
        return w;
    };
    constexpr size_t inline_cap = 1u << 20;
    u32 taken = 0;
    if (!increments && (method == 0x1800 || method == 0x1808)) {
        auto &elements = pgraph.inline_elements;
        const bool pairs = method == 0x1800;
        const size_t size = elements.size();
        const size_t room = size < inline_cap ? (pairs ? (inline_cap - size + 1) / 2 : inline_cap - size) : 0;
        const u32 fit = static_cast<u32>(std::min<size_t>(word_count, room));
        elements.resize(size + static_cast<size_t>(fit) * (pairs ? 2 : 1));
        u32 *out = elements.data() + size;
        if (pairs) for (u32 i = 0; i < fit; ++i) {
            const u32 w = word(i);
            out[2 * i] = w & 0xffff;
            out[2 * i + 1] = w >> 16;
        } else std::memcpy(out, bytes, static_cast<size_t>(fit) * 4);
        taken = word_count;
    } else if (!increments && method == 0x1818) {
        auto &array = pgraph.inline_array;
        const size_t size = array.size();
        const u32 fit = static_cast<u32>(std::min<size_t>(word_count, size < inline_cap ? inline_cap - size : 0));
        array.resize(size + fit);
        std::memcpy(array.data() + size, bytes, static_cast<size_t>(fit) * 4);
        taken = word_count;
    } else if (!increments && method == 0x100) {
        while (taken < word_count && !word(taken)) ++taken;
    } else if (increments && method >= 0x0b00 && method <= 0x0b7c) {
        // SET_TRANSFORM_PROGRAM: as the constants, four words a row (SVC Chaos loads its program before each sprite).
        const u32 first = (method - 0x0b00) / 4;
        taken = std::min(word_count, 32 - first);
        auto &program = pgraph.transform_program;
        for (u32 i = 0; i < taken; ++i) {
            const u32 slot = first + i, at = pgraph.transform_program_load * 4 + (slot % 4);
            if (at < program.size()) program[at] = word(i);
            if (slot % 4 == 3) ++pgraph.transform_program_load;
        }
        pgraph.program_blocks.written = true;
        ++draw_state_serial; // as each word's method does
    } else if (increments && method >= 0x0b80 && method <= 0x0bfc) {
        // SET_TRANSFORM_CONSTANT: four words a row, the load row advancing after each fourth.
        const u32 first = (method - 0x0b80) / 4;
        taken = std::min(word_count, 32 - first);
        auto &constants = pgraph.transform_constants;
        for (u32 i = 0; i < taken; ++i) {
            const u32 slot = first + i, at = pgraph.transform_constant_load * 4 + (slot % 4);
            if (at < constants.size()) constants[at] = word(i);
            if (slot % 4 == 3) ++pgraph.transform_constant_load;
        }
        pgraph.constant_blocks.written = true;
    } else if (increments) {
#if EMUSYNE_TEST_ENV
        static const u32 verify_every = [] {
            const char *every = test_env("XBOX_TEST_BURST_VERIFY");
            return every ? static_cast<u32>(std::max(1l, std::strtol(every, nullptr, 10))) : 0u;
        }();
        if (verify_every && !burst_verify) burst_verify = std::make_shared<burst_verify_state>(verify_every, method_owner);
        taken = burst_verify ? puller_burst_state_verified(subchannel, object_class, method, bytes, word_count)
                             : puller_burst_state(subchannel, object_class, method, bytes, word_count);
#else
        taken = puller_burst_state(subchannel, object_class, method, bytes, word_count);
#endif
    }
    if (taken) {
        pgraph.evidence.methods += taken;
        pgraph.load_object(subchannel);
    }
    return taken;
}

// A run of state methods (Direct3D's matrices, lights, vertex array formats, texture stages, render states, the
// per-draw words DOA2's and other fixed-function games send in passages): each word goes to the handler its
// method has had (method_owner), as pgraph_method_as would send it, without the per-word dispatch. The run ends
// before a method it may not take (burst_state_method) or one not run yet (no owner), and after a word that left
// what the puller checks between methods changed: an interrupt or a context request, a NOTIFY or a 2D upload
// pending, or a recorded write (the pushbuffer page's cleanliness).
u32 core::puller_burst_state(u32 subchannel, u32 object_class, u32 method, const u8 *bytes, u32 word_count) {
    const u64 generation = host.pending_generation;
    pgraph.load_object(subchannel);
    u32 taken = 0;
    while (taken < word_count) {
        const u32 at = (method + taken * 4) & 0x1ffc;
        if (!burst_state_method(at)) break;
        const u8 owner = method_owner[(at >> 2) & 0x7ff];
        if (owner != 1 && owner != 2 && owner != 3 && owner != 5) break;
        u32 parameter;
        std::memcpy(&parameter, bytes + static_cast<size_t>(taken) * 4, 4);
        bool implemented;
        if (owner == 5) {
            implemented = apply_fixed_function(pgraph.fixed_function, at, parameter,
                                               {pgraph.transform_constants, pgraph.constant_blocks.written});
            if (implemented) pgraph.fixed_blocks.written = true;
            else {
                pgraph.evidence.last_method = at;
                pgraph.evidence.last_subchannel = subchannel;
            }
        } else {
            const method_outcome outcome = owner == 1 ? draw_method(at, parameter)
                                         : owner == 2 ? transform_method(at, parameter)
                                                      : raster_method(at, parameter);
            if (outcome == method_outcome::not_mine) break; // no longer its owner's: pgraph_apply finds the new one
            implemented = outcome == method_outcome::applied;
        }
        ++taken;
        if (!vertex_method(at)) ++draw_state_serial;
        if (!implemented)
            report_unmodelled(model.name, "PGRAPH method or its parameter not modelled (class << 16 | method)",
                              static_cast<u64>(object_class) << 16 | at);
        if (!pgraph.accepting() || pfifo.requested || pgraph.notify_pending || g2d.pending ||
            host.pending_generation != generation)
            break;
    }
    return taken;
}

#if EMUSYNE_TEST_ENV

u32 core::puller_burst_state_verified(u32 subchannel, u32 object_class, u32 method, const u8 *bytes, u32 word_count) {
    auto &v = *burst_verify;
    if (v.seen++ % v.every) return puller_burst_state(subchannel, object_class, method, bytes, word_count);
    const auto word = [bytes](u32 i) {
        u32 w;
        std::memcpy(&w, bytes + static_cast<size_t>(i) * 4, 4);
        return w;
    };
    const auto at = [method](u32 i) { return (method + i * 4) & 0x1ffc; };
    v.before = pgraph;
    v.owner_before = method_owner;
    v.serial_before = draw_state_serial;
    const size_t commands = host.render_commands.size();
    const u64 generation = host.pending_generation;
    const u32 taken = puller_burst_state(subchannel, object_class, method, bytes, word_count);
    if (!taken) return 0;
    // A word the host's recording saw (CLEAR_SURFACE records a clear and may hand the recording over) is not taken
    // twice.
    bool clears = false;
    for (u32 i = 0; i < taken; ++i) clears |= at(i) == 0x1d94;
    if (clears || host.render_commands.size() != commands || host.pending_generation != generation) {
        ++v.unreplayed;
        v.unreplayed_words += taken;
        return taken;
    }
    {
        size_t why = 0;
        if (taken < word_count) {
            const u32 next = at(taken);
            const u8 owner = method_owner[(next >> 2) & 0x7ff];
            why = !pgraph.accepting() ? 1 : pfifo.requested ? 2 : pgraph.notify_pending ? 3 : g2d.pending ? 4
                : !burst_state_method(next) ? 5 : owner != 1 && owner != 2 && owner != 3 && owner != 5 ? 6 : 7;
        }
        ++v.stops[why];
    }
    for (u32 i = 0; i < taken; ++i) ++v.method_words[(at(i) >> 2) & 0x7ff];
    // As puller_burst's caller ends a burst, then as the one-word path takes the same words.
    pgraph.evidence.methods += taken;
    pgraph.load_object(subchannel);
    v.burst = pgraph;
    v.owner_burst = method_owner;
    v.serial_burst = draw_state_serial;
    pgraph = v.before;
    method_owner = v.owner_before;
    draw_state_serial = v.serial_before;
    const auto fail = [&](const char *what, u64 detail) {
        std::fprintf(stderr, "[burst-verify] DIFFERENCE: %s (%llx), class %03x, passage from method %04x, %u of %u words "
                     "taken; after %llu runs verified\n", what, static_cast<unsigned long long>(detail), object_class, method,
                     taken, word_count, static_cast<unsigned long long>(v.passages));
        std::abort();
    };
    for (u32 i = 0; i < taken; ++i) {
        const bool may_hold = renderer_may_hold(subchannel, at(i));
        v.may_hold += may_hold;
        if (may_hold && host.renderer.finished && renderer_holds(subchannel, at(i)))
            fail("the one-word path holds before this word", at(i));
        if (!puller_method<false>(subchannel, at(i), word(i))) fail("the one-word path did not take this word", at(i));
        if (i + 1 < taken && (!pgraph.accepting() || pfifo.requested || pgraph.notify_pending || g2d.pending ||
                              host.pending_generation != generation))
            fail("the burst went on past a word that stops the pull", at(i));
    }
    u64 detail = 0;
    if (const char *what = NVxx::state_difference(pgraph, v.burst, method_owner, v.owner_burst, draw_state_serial,
                                                  v.serial_burst, detail))
        fail(what, detail);
    // The caller adds the burst's words to the evidence.
    pgraph.evidence.methods -= taken;
    ++v.passages;
    v.words += taken;
    if (!(v.passages & 0xfffff)) v.summary();
    return taken;
}

core::burst_verify_counts core::burst_verify_counts_now() const {
    burst_verify_counts counts;
    if (!burst_verify) return counts;
    const auto &v = *burst_verify;
    counts.runs = v.passages;
    counts.words = v.words;
    counts.unreplayed = v.unreplayed;
    std::copy(v.stops.begin(), v.stops.end(), counts.stops.begin());
    counts.method_words = v.method_words;
    return counts;
}
#endif

thread_local bool core::on_pull_job{};
void core::pull_job_fence_tripwire() const {
    if (!on_pull_job) return;
    std::fprintf(stderr, "[pull-job] TRIPWIRE: fence work on the job\n");
    std::fflush(stderr);
    std::abort();
}

void core::pull_job_tripwire(const char *what) const {
    if (on_pull_job || !pull_job_running.load(std::memory_order_acquire)) return;
    std::fprintf(stderr, "[pull-job] TRIPWIRE: %s on another thread while the job runs\n", what);
    std::fflush(stderr);
    std::abort();
}

// A report the job records as it does a draw: under honest fences (HLE timing) it joins the completions, and
// the look that writes it is the CPU's. Halo and Fable put a visibility test around nearly every draw. Without
// honest fences a report's path may wait: it goes through the CPU's thread.
bool core::pull_job_report_fits(u32 method, u32 word) const {
    if (!host.renderer.finished) return false;
    return method == 0x17c8 ? word == 1 : (word >> 24) == 1;
}

// What a job off the CPU's thread may do. Stops are counted by reason.
bool core::pull_job_takes(u32 subchannel, u32 method, u32 word, bool counted) {
    const auto &cache = pfifo.cache;
    const u32 shift = (subchannel & 7) * 4, cls = pgraph.context_cache[subchannel & 7][0] & 0xfff;
    u32 why = 0;
    if ((cache.push1 & 0x1f) != context_channel) why = 1;
    else if ((software_bound & (1u << subchannel)) && !((cache.engine >> shift) & 0xf)) why = 2;
    else if (pgraph.notify_pending || g2d.pending) why = 3;
    else if (!cls || (is_2d_class(cls) && !pull_job_takes_2d(subchannel, cls, method))) why = 4;
    else if (is_2d_class(cls)) {} // its state, or its progress as a completion
    // burst_state_method must leave each method refused here, since a burst asks only for its first word (nvxx-core-tests).
    else switch (method) {
        case 0: why = 5; break; // SET_OBJECT
        case 0x50: why = 6; break; // REF
        case 0x100: if (word) why = 7; break; // a NOP with a parameter traps
        case 0x104: why = 3; break; // NOTIFY
        case 0x110: if (port.wait_for_idle_holds) why = 8; break; // WAIT_FOR_IDLE
        case 0x180: why = 10; break; // binds a notifier in instance memory
        case 0x17c8: case 0x17d0: if (!pull_job_report_fits(method, word)) why = 11; break; // reports
        case 0x1d70: if (!host.renderer.finished) why = 12; break; // a semaphore's release
        default: break;
    }
    if (!why) return true;
    if (counted) ++pull_job_stops[why];
    return false;
}

bool core::present_holds(u32 subchannel, u32 method, u32 word) {
    // 1: Direct3D's Present. 2: Direct3D's InsertCallback: NOP 6 read, 7 write.
    const u8 kind = method == 0x12c ? 1 : method == 0x100 && (word == 6 || word == 7) ? 2 : 0;
    if (!kind) return false;
    const u32 object_class = pgraph.context_cache[subchannel & 7][0] & 0xfff;
    if (!object_class || is_2d_class(object_class)) return false;
    if (present_passed) return false;
    const bool limited = present_interval && present_vblank && (kind == 1 || (!title_paces_flips && self_flipped && callback_streak >= 4));
    const u64 due = present_waiting ? present_due : present_vblank + present_interval;
    if (limited && !(present_waiting && present_go) && (present_waiting || (vblanks < due && presents_in_vblank >= pictures_a_vblank))) {
        if (!present_waiting) {
            present_waiting = true;
            present_due = due;
            flush_render_commands();
        }
        return true;
    }
    present_waiting = present_go = false;
    presents_in_vblank = present_vblank == vblanks ? presents_in_vblank + limited : 1;
    present_vblank = vblanks;
    if (kind == 2) ++callbacks_since_change;
    present_passed = true;
    return false;
}

bool core::flip_stall_holds(u32 subchannel) {
    if (!pgraph.flip_modulo || !pgraph.flip_stalled()) return false;
    const u32 chid = pfifo.cache.push1 & 0x1f;
    if (chid != context_channel && !graphics_context_ready(chid)) return false;
    const u32 object_class = pgraph.context_cache[subchannel & 7][0] & 0xfff;
    return object_class && !is_2d_class(object_class);
}

// A NOTIFY that interrupts: PGRAPH stops for the driver's handler. A double-buffering driver
// draws its next frame only once its flip has happened.
bool core::renderer_holds(u32 subchannel, u32 method) {
    auto &cache = pfifo.cache;
    if (method != 0x50) {
        if (method < 0x100) return false;
        const u32 chid = cache.push1 & 0x1f, shift = (subchannel & 7) * 4;
        if (chid != context_channel && !graphics_context_ready(chid)) return false;
        if ((software_bound & (1u << subchannel)) && !((cache.engine >> shift) & 0xf)) return false;
        const u32 object_class = pgraph.context_cache[subchannel & 7][0] & 0xfff;
        if (is_2d_class(object_class) ? !waits_for_renderer_2d(subchannel, object_class, method)
                            : !(method == 0x110 && port.wait_for_idle_holds) &&
                              !(pgraph.notify_pending && pgraph.notify_type == 1 && method != 0x104))
            return false;
    }
    fence_work work(*this);
    flush_render_commands();
    advance_renderer();
    if (completions.empty() && host.renderer.finished->load(std::memory_order_acquire) >= host.renderer.handed) {
        store_drawn_through(host.renderer.handed);
        holding_for_renderer = false;
        return false;
    }
    holding_for_renderer = true;
    if (port.renderer_wait) {
#if defined(XBOX_DIAG)
        const u64 t0 = on_pull_job ? job_wait_now() : 0;
#endif
        port.renderer_wait(port.context);
#if defined(XBOX_DIAG)
        if (t0) {
            job_waits[2].ns += job_wait_now() - t0;
            job_waits[2].n++;
        }
#endif
    }
    return true;
}

void core::software_method(u32 subchannel, u32 method, u32 parameter) {
    auto &cache = pfifo.cache;
    const u32 slot = (cache.get & 0x3fc) >> 2;
    cache.cache_method[slot] = ((subchannel & 7) << 13) | (method & 0x1ffc);
    cache.cache_data[slot] = parameter;
    cache.put = (cache.get + 4) & 0x3fc;
    cache.pull0 |= 0x100; // stopped on a software method
    pfifo.pending |= 1; // CACHE_ERROR
}

bool core::pull_continues(u32 instance) const {
    const auto &cache = pfifo.cache;
    return (cache.caches & 1) && (cache.push0 & 1) && (cache.dma_push & 1) && !(cache.dma_push & 0x1000) && !(cache.dma_state & 0xe0000000u) &&
           !(cache.status & 0x10) && !(cache.pull0 & 0x100) && pgraph.accepting() && !pfifo.requested &&
           (cache.dma_ctl & cache.dma_ctl_valid) && ((cache.dma_instance & 0xffffu) << 4) == instance && push_view.valid &&
           push_view.instance == instance && push_view.ctl == cache.dma_ctl;
}

#if defined(XBOX_DIAG)
// XBOX_LONG_JOB_MS: words the pull job moved this run, by class and method, for a long job's report.
job_method_row job_methods[256];
bool job_methods_on;
job_wait_row job_waits[4];
u64 job_wait_now() { return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }

static void note_job_words(u32 cls, u32 method, u32 n) {
    const u32 key = cls << 16 | method;
    u32 i = (key * 2654435761u) >> 24;
    for (u32 k = 0; k < 256; ++k, i = (i + 1) & 255) {
        auto &r = job_methods[i];
        if (r.words && r.key != key) continue;
        r.key = key;
        r.words += n;
        r.runs++;
        return;
    }
}
#endif

void core::pfifo_pull() {
    if (!pull_kind) pfifo_pull_with<false, false>();
    else pfifo_pull_otherwise();
}

[[gnu::noinline]] void core::pfifo_pull_otherwise() {
    if (pull_kind == 1) pfifo_pull_with<true, false>();
    else if (pull_kind == 2) pfifo_pull_with<false, true>();
    else pfifo_pull_with<true, true>();
}

void core::take_time(u64 word_ns) {
    command_word_ns = word_ns;
    pull_kind = (pull_kind & 1) | (word_ns && port.now && port.pull_later ? 2 : 0);
    commands_done_at = 0;
    pfifo_pull();
}

void core::commands_taken(u64 words) {
    if (catching_up) return;
    commands_done_at = std::max(commands_done_at, port.now(port.context)) + words * command_word_ns;
    if (pfifo.cache.dma_get != pfifo.cache.dma_put && !pfifo.held) port.pull_later(port.context, commands_done_at);
}

void core::take_commands_left() {
    if (!(pull_kind & 2)) return;
    catching_up = true;
    pfifo_pull();
    catching_up = false;
    commands_done_at = 0;
}

template<bool observed, bool paced>
void core::pfifo_pull_with() {
    if (pulling || (pull_deferred && !on_pull_job)) return;
    if constexpr (paced)
        if (!catching_up && commands_done_at > port.now(port.context)) {
            port.pull_later(port.context, commands_done_at);
            return;
        }
    [[maybe_unused]] u64 words_taken = 0;
    struct take_time_t {
        core &gpu;
        u64 &words;
        ~take_time_t() { if constexpr (paced) if (words) gpu.commands_taken(words); }
    } taking{*this, words_taken};
    pulling = true;
    // Direct3D's GetVisibilityTestResult polls a visibility test's report.
    struct feed_renderer {
        core &gpu;
        ~feed_renderer() {
            const auto *progress = gpu.host.renderer.finished ? gpu.host.renderer.finished : gpu.host.renderer.drawn;
            if (progress && !gpu.host.render_commands.empty() &&
               ((gpu.host.render_commands.size() + gpu.host.merged_draws >= core::feed_commands &&
                 (!gpu.hand_over_by_progress || progress->load(std::memory_order_acquire) >= gpu.host.renderer.handed)) ||
                (gpu.hand_over_by_progress && gpu.report_unhanded())))
                gpu.flush_render_commands();
            if (gpu.publish_due && !on_pull_job) { // the CPU's thread publishes as the job ends
                gpu.publish_due = false;
                gpu.publish_pending();
            }
        }
    } feed{*this};
    struct done_pulling { bool &flag; ~done_pulling() { flag = false; } } guard{pulling};
    auto &cache = pfifo.cache;
    // The hardware puller runs continuously.
    for (u32 n = 0; n < 0x400000; ++n) {
        if (on_pull_job && pull_job_stop.load(std::memory_order_relaxed)) {
            ++pull_job_stops[15];
            return;
        }
        if (!(cache.caches & 1)) return; // CACHE1 admitted
        if (!(cache.push0 & 1)) return;
        if (!(cache.dma_push & 1) || (cache.dma_push & 0x1000)) return; // access and unread status
        if constexpr (paced) if (words_taken >= words_at_once && !catching_up) return;
        if (cache.dma_state & 0xe0000000u) return; // latched error stops dispatch
        if (cache.status & 0x10) return; // driver commanded stall
        if (cache.pull0 & 0x100) return; // a software method awaits the driver
        if (!pgraph.accepting()) { // PGRAPH holds for its driver
            if (on_pull_job) ++pull_job_stops[0];
            return;
        }
        if (on_pull_job && pfifo.requested) {
            ++pull_job_stops[13];
            return;
        }
        if (!pfifo.held && pfifo.requested && switch_to_requested_channel()) continue;
        u32 get = cache.dma_get, put = cache.dma_put;
        if (get == put) {
            pfifo.held = false;
            if (push_ring.outside) push_ring_back(get);
            if (on_pull_job) {
                ++pull_job_stops[14];
                return;
            }
            if (switch_to_requested_channel() || resume_unfinished_channel()) continue;
            return;
        }
        const u32 instance = (cache.dma_instance & 0xffffu) << 4;
        load_dma_cache();
        // The pushbuffer lies wherever its DMA object says: local memory, or system memory the
        // board reaches over PCI or AGP. CACHE1 keeps the object until DMA_INSTANCE or DMA_CTL
        // changes, and the page a word lies in like its TLB.
        auto &view = push_view;
        if (!view.valid || view.instance != instance || view.ctl != cache.dma_ctl) {
            view.object = dma_decode(instance);
            view.instance = instance;
            view.ctl = cache.dma_ctl;
            view.page = ~0u;
            view.valid = true;
        }
        const u32 limit = view.object.limit;
        u32 word;
        dma_address word_address;
        const u8 *bytes = nullptr;
        const u32 object_offset = view.object.adjust + get;
        bool translated = get <= limit && put <= limit;
        bool in_cached_page = false;
        if (translated && (object_offset >> 12) == view.page && (object_offset & 0xfffu) <= 0xffcu && limit - get >= 3) {
            word_address = {view.page_target, view.page_base + (object_offset & 0xfffu)};
            in_cached_page = true;
        } else if (translated && (translated = dma_translate(view.object, get, 4, word_address)) && (object_offset & 0xfffu) <= 0xffcu) {
            view.page = object_offset >> 12;
            view.page_target = word_address.target;
            view.page_base = word_address.address - (object_offset & 0xfffu);
            view.page_bytes = nullptr;
            view.clean_generation = ~0ull;
            if ((word_address.target == dma_target::local || word_address.target == dma_target::local_tiled) && port.memory &&
               static_cast<u64>(view.page_base) + 4096 <= memory_size &&
               (!port.backing_address || port.backing_address(port.context, view.page_base) == view.page_base))
                view.page_bytes = port.memory(port.context) + view.page_base;
            in_cached_page = true;
        }
        bool page_readable = false;
        if (in_cached_page && view.page_bytes) {
            if (view.clean_generation != host.pending_generation) {
                view.clean = push_page_clean(view.page_base);
                view.clean_generation = host.pending_generation;
            }
            page_readable = view.clean;
        }
        if (page_readable) bytes = view.page_bytes + (object_offset & 0xfffu);
        else if (!translated || !(bytes = dma_bytes(word_address, 4))) {
            stall_pusher(6u << 29, get, 0);
            return;
        }
        std::memcpy(&word, bytes, 4);
        const u32 next_get = (get + 4 > limit) ? 0 : get + 4;
        const u32 open_words = (cache.dma_state >> 18) & 0x7ff;
        if (open_words) {
            // Data words of an open method passage. The 3D object's FLIP_STALL holds here, the word
            // unread, until the vblank handler's INCREMENT moves READ past WRITE.
            u32 subchannel = (cache.dma_state >> 13) & 7;
            u32 page_offset = object_offset & 0xfffu;
            for (;;) {
                const u32 left = (cache.dma_state >> 18) & 0x7ff;
                const bool increments = (cache.dma_state & 1) == 0;
                const u32 method = cache.dma_state & 0x1ffc;
                if (on_pull_job && pull_job_stop.load(std::memory_order_relaxed)) {
                    ++pull_job_stops[15];
                    return;
                }
                if (on_pull_job && !pull_job_takes(subchannel, method, word)) return;
                pfifo.held = (method == 0x130 && flip_stall_holds(subchannel)) ||
                           ((method == 0x12c || method == 0x130 || method == 0x100) && present_holds(subchannel, method, word)) ||
                           (host.renderer.finished && renderer_may_hold(subchannel, method) &&
                            renderer_holds(subchannel, method));
                if (pfifo.held) {
                    if (on_pull_job) ++pull_job_stops[9];
                    return;
                }
                if (pull_stop_for_job && pull_job_takes(subchannel, method, word, false)) {
                    pull_wants_job = true;
                    return;
                }
                u32 taken = 0;
                if (cache.dcount && left > 1) {
                    u32 burst_words = std::min(left, (0x1000u - page_offset) / 4);
                    burst_words = std::min<u32>(burst_words, static_cast<u32>((static_cast<u64>(limit) + 1 - get) / 4));
                    if (put > get) burst_words = std::min(burst_words, (put - get) / 4);
                    if constexpr (paced) burst_words = std::min(burst_words, words_at_once);
                    const u8 *burst_bytes = burst_words <= 1 ? nullptr : page_readable ? view.page_bytes + page_offset : dma_bytes(word_address, burst_words * 4);
                    if ((taken = !observed && burst_bytes ? puller_burst(subchannel, method, increments, burst_bytes, burst_words) : 0)) {
#if defined(XBOX_DIAG)
                        if (on_pull_job && job_methods_on) note_job_words(pgraph.context_cache[subchannel][0] & 0xfff, method, taken);
#endif
                        get += taken * 4;
                        if (get > limit) get = 0;
                        cache.dcount += taken;
                        if (increments) cache.dma_state = (cache.dma_state & ~0x1ffcu) | ((method + taken * 4) & 0x1ffcu);
                        cache.dma_state = (cache.dma_state & ~0x1ffc0000u) | ((left - taken) << 18);
                        cache.dma_get = get;
                        cache.status &= ~0x10u;
                        page_offset += taken * 4;
                    }
                }
                if constexpr (paced) words_taken += taken ? taken : 1;
                if (!taken) {
#if defined(XBOX_DIAG)
                    if (on_pull_job && job_methods_on) note_job_words(pgraph.context_cache[subchannel][0] & 0xfff, method, 1);
#endif
                    get = (get + 4 > limit) ? 0 : get + 4;
                    if ((method == 0x17fc || method == 0x1800 || method == 0x1808) && !observed &&
                       !pgraph.notify_pending && !g2d.pending && (cache.push1 & 0x1f) == context_channel &&
                       !(software_bound & (1u << subchannel))) {
                        const u32 object_class = pgraph.context_cache[subchannel][0] & 0xfff;
                        if (object_class && !is_2d_class(object_class)) {
                            ++pgraph.evidence.methods;
                            pgraph.load_object(subchannel);
                            if (draw_method(method, word) == method_outcome::applied) goto consumed;
                            report_unmodelled(model.name, "PGRAPH method or its parameter not modelled (class << 16 | method)", static_cast<u64>(object_class) << 16 | method);
                            goto consumed;
                        }
                    }
                    if (!puller_method<observed>(subchannel, method, word)) return; // not taken: CONTEXT_SWITCH raised
                    consumed:
                    ++cache.dcount;
                    if (increments) cache.dma_state = (cache.dma_state & ~0x1ffcu) | ((method + 4) & 0x1ffcu);
                    cache.dma_state = (cache.dma_state & ~0x1ffc0000u) | ((left - 1) << 18);
                    cache.dma_get = get;
                    cache.status &= ~0x10u;
                    page_offset += 4;
                }
                put = cache.dma_put;
                if constexpr (paced) if (words_taken >= words_at_once && !catching_up) return;
                if (!page_readable || !get || page_offset > 0xffcu || get == put || put > limit ||
                   !pull_continues(instance) || view.clean_generation != host.pending_generation) break;
                std::memcpy(&word, view.page_bytes + page_offset, 4);
                if ((cache.dma_state >> 18) & 0x7ff) continue;
                const u32 kind = word & 0xe0030003u, words = (word >> 18) & 0x7ff;
                const u32 first = (get + 4 > limit) ? 0 : get + 4;
                if ((kind != 0 && kind != 0x40000000u) || !words || !first || first == put || limit - first < 3 ||
                   page_offset + 4 > 0xffcu) break;
                get = first;
                cache.dma_state = (cache.dma_state & ~0x1ffcffffu) | (kind ? 1u : 0u)
                          | ((word & 0x1fff) & ~3u) | (((word >> 13) & 7) << 13) | (words << 18);
                cache.dcount = 0;
                cache.dma_get = get;
                cache.status &= ~0x10u;
                subchannel = (cache.dma_state >> 13) & 7;
                page_offset += 4;
                if constexpr (paced) ++words_taken;
                std::memcpy(&word, view.page_bytes + page_offset, 4);
            }
            continue;
        } else if ((word & 0xe0000003u) == 0x20000000u) {
            // Old JUMP form.
            cache.jmp_shadow = get + 4;
            get = word & 0x1fffffffu;
            note_push_jump(cache.jmp_shadow - 4, get);
        } else if ((word & 3u) == 1) {
            cache.jmp_shadow = get + 4;
            get = word & ~3u;
            note_push_jump(cache.jmp_shadow - 4, get);
        } else if ((word & 3u) == 2) {
            if (cache.subroutine & 1) {
                stall_pusher(1u << 29, get, word);
                return;
            }
            cache.subroutine = get + 4;
            cache.subroutine |= 1;
            if (!push_ring.outside) {
                push_ring.call_left = true;
                push_ring_left(get);
            }
            get = word & ~3u;
        } else if (word == 0x00020000u) {
            if (!(cache.subroutine & 1)) {
                stall_pusher(3u << 29, get, word);
                return;
            }
            get = cache.subroutine & ~3u;
            cache.subroutine = 0;
            if (push_ring.call_left) push_ring_back(get);
        } else if ((word & 0xe0030003u) == 0) {
            get = next_get;
            cache.dma_state = (cache.dma_state & ~0x1ffcffffu)
                      | ((word & 0x1fff) & ~3u) | (((word >> 13) & 7) << 13) | (((word >> 18) & 0x7ff) << 18);
            cache.dcount = 0;
        } else if ((word & 0xe0030003u) == 0x40000000u) {
            get = next_get;
            cache.dma_state = (cache.dma_state & ~0x1ffcffffu) | 1u
                      | ((word & 0x1fff) & ~3u) | (((word >> 13) & 7) << 13) | (((word >> 18) & 0x7ff) << 18);
            cache.dcount = 0;
        } else {
            if (port.command_fault)
                port.command_fault(port.context, {instance, instance_dword(instance), limit, instance_dword(instance + 8),
                                                 word_address.address, get, put, word});
            stall_pusher(4u << 29, get, word);
            return;
        }
        cache.dma_get = get;
        // A consumed word clears the low-mark hold.
        cache.status &= ~0x10u;
        if constexpr (paced) ++words_taken;
    }
}
}
