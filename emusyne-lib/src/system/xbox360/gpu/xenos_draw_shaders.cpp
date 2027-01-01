// A shader program taken from guest memory: hashed, parsed once.
#include <algorithm>
#include <mutex>
#include <vector>

#include "helpers/report_unmodelled.h"
#include "xenos_draw.h"
#include "xenos_export.h"
#include "xenos_texture.h"
#include "xenos_tiling.h"

#define XXH_INLINE_ALL
#include "vendor/xxhash/xxhash.h"
#include "xenos_dump.h"

namespace XBOX360::XENOS {
// Parsed shaders by their words: Direct3D loads the same few again and again (IM_LOAD at each
// change), and parsing each anew had been ~9% of the CP's thread at BioShock Infinite's title
// screen. Shared, never changed once loaded; up to 8,192 kept (all dropped past that).
// Only the machine's threads load here: what they drop is freed on them, and in the VM a block a
// host thread allocated cannot be (its heap's memory is not mapped there: the device thread's free
// of a shader pack thread's shader at the clear past 8,192 was a data abort in mimalloc's delayed
// free, Dishonored's first loading screen). A host thread parses its own (parse_shader).
u64 shader_hash(bool pixel, std::span<const u32> words) {
    u64 h = 0xcbf29ce484222325ull ^ pixel;
    for (u32 w : words) h = (h ^ w) * 0x100000001b3ull;
    return h;
}

std::shared_ptr<shader> parse_shader(bool pixel, std::vector<u32> words) {
    auto s = std::make_shared<shader>();
    s->pixel = pixel;
    s->words = std::move(words);
    s->hash = shader_hash(pixel, s->words);
    s->parsed = UCODE::parse(s->words, pixel, s->program, s->refused, sizeof s->refused);
    if (s->parsed && !pixel) s->layout = UCODE::open_layout_of(s->words, s->program);
    if (s->parsed)
        for (size_t n = 0; n < s->program.steps.size(); ++n) {
            const auto &st = s->program.steps[n];
            if (st.what == UCODE::step::kind::vertex_fetch) {
                const auto &f = st.vfetch;
                s->vertex_steps.push_back(static_cast<u16>(n));
                if (f.slot < 96) s->fetch_parts |= 1u << 2 * f.slot / command_registers::FETCH_PART;
                s->vertex_reads.push_back({st.guard, f.offset, f.stride, f.format, f.exp_adjust, f.slot});
            }
            if (st.what == UCODE::step::kind::texture_fetch) {
                s->texture_steps.push_back(static_cast<u16>(n));
                if (st.tfetch.slot < 32)
                    s->fetch_parts |= 1u << 6 * st.tfetch.slot / command_registers::FETCH_PART | 1u << (6 * st.tfetch.slot + 5) / command_registers::FETCH_PART;
                s->texture_reads.push_back({st.guard, static_cast<u8>(st.tfetch.slot), static_cast<u8>(st.tfetch.dimension), st.tfetch.query});
            }
            if (st.what == UCODE::step::kind::alu && st.op.exporting && (st.op.vector_mask | st.op.scalar_mask)) s->colour_writes.push_back({st.guard, st.op.vector_dest});
            if (st.what == UCODE::step::kind::alu && st.op.exporting && (st.op.vector_mask | st.op.scalar_mask)) s->colour_steps.push_back(static_cast<u16>(n));
            if (st.what == UCODE::step::kind::texture_fetch && st.tfetch.query == 0 && st.tfetch.slot < 32) s->fetch_slots |= 1u << st.tfetch.slot;
            else if (st.what == UCODE::step::kind::alu) {
                s->kills |= UCODE::vector_kills(st.op.vector_op) || UCODE::scalar_kills(st.op.scalar_op);
                for (const auto *o : {&st.op.src[0], &st.op.src[1], &st.op.src[2], &st.op.scalar_a, &st.op.scalar_b})
                    if (!o->temporary) {
                        s->constants = std::max(s->constants, o->relative || o->loop_relative ? 256u : std::min(o->index, 255u) + 1);
                        if (o->relative || o->loop_relative) s->constants_read.fill(~0ull);
                        else s->constants_read[std::min(o->index, 255u) >> 6] |= u64{1} << (std::min(o->index, 255u) & 63);
                    }
            }
        }
    for (u32 slot = 0; slot < 32; ++slot)
        if (s->program.slot_filters[slot]) s->filter_slots |= 1u << slot;
    for (u32 i = 0; i < s->constants;) {
        if (!(s->constants_read[i >> 6] >> (i & 63) & 1)) {
            ++i;
            continue;
        }
        const u32 first = i;
        while (i < s->constants && (s->constants_read[i >> 6] >> (i & 63) & 1)) ++i;
        s->constant_runs.emplace_back(static_cast<u16>(first), static_cast<u16>(i - first));
    }
    std::array<u8, 256> named{}; // a bit a component
    const auto name = [&](const UCODE::alu::source &o, u32 lanes) {
        if (o.temporary || o.relative || o.loop_relative) return;
        for (u32 i = 0; i < 4; ++i)
            if ((lanes >> i) & 1) named[std::min(o.index, 255u)] |= static_cast<u8>(1u << (o.swizzle[i] & 3));
    };
    if (s->parsed)
        for (const auto &st : s->program.steps) {
            if (st.what != UCODE::step::kind::alu) continue;
            const auto &a = st.op;
            const u32 sources = UCODE::vector_sources(a.vector_op);
            const bool by_component = a.vector_op <= UCODE::V_CND_GT;
            const u32 lanes = by_component ? a.vector_mask : a.vector_op == UCODE::V_DP3 ? 7u : a.vector_op == UCODE::V_DP2ADD ? 3u : 0xfu;
            for (u32 k = 0; k < sources; ++k) name(a.src[k], a.vector_op == UCODE::V_DP2ADD && k == 2 ? 1u : lanes);
            if (a.scalar_op == UCODE::S_RETAIN_PREV) continue;
            if (a.scalar_operands >= 1) name(a.scalar_a, 1u << a.scalar_a.component);
            if (a.scalar_operands >= 2) name(a.scalar_b, 1u << a.scalar_b.component);
        }
    u32 at = 0;
    for (const auto &[first, count] : s->constant_runs)
        for (u32 i = 0; i < 4u * count; ++i, ++at)
            if ((named[first + i / 4] >> (i & 3)) & 1) s->constant_words.push_back(static_cast<u16>(at));
    return s;
}

std::shared_ptr<shader> load_shader(bool pixel, std::vector<u32> words) {
    const u64 h = shader_hash(pixel, words);
    static std::mutex lock;
    static std::unordered_multimap<u64, std::shared_ptr<shader>> parsed;
    {
        const std::lock_guard held(lock);
        const auto [from, to] = parsed.equal_range(h);
        for (auto it = from; it != to; ++it)
            if (it->second->pixel == pixel && it->second->words == words) return it->second;
    }
    auto s = parse_shader(pixel, std::move(words));
    const std::lock_guard held(lock);
    if (parsed.size() >= 8192) parsed.clear();
    parsed.emplace(h, s);
    return s;
}
} // namespace XBOX360::XENOS
