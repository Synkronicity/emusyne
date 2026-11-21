#pragma once

#include <cstdint>
#include <cassert>
#include <vector>
#include "vendor/mir/mir.h"
#include "x86_dispatch_sources.h"
#include "x86_code_hash.h"

namespace X86 {

struct native_span_hash_code {
    void *entry{};
    size_t bytes{};
    uintptr_t load_pc[4]{};
};

#if defined(__aarch64__)
namespace span_hash_detail {
struct emitter {
    std::vector<uint32_t> code;
    size_t loads[4]{};
    size_t load_count{};
    void constant(uint32_t reg, uint64_t value) {
        code.push_back(0xd2800000u | (static_cast<uint32_t>(value & 0xffffu) << 5) | reg);
        for (uint32_t word = 1; word < 4; ++word) {
            const uint32_t part = static_cast<uint32_t>(value >> (word * 16)) & 0xffffu;
            if (part) code.push_back(0xf2800000u | (word << 21) | (part << 5) | reg);
        }
    }

    size_t placeholder() { const auto n = code.size(); code.push_back(0); return n; }
    void branch(size_t at, size_t to, uint32_t opcode) {
        const auto distance = static_cast<int32_t>(to) - static_cast<int32_t>(at);
        code[at] = opcode | ((static_cast<uint32_t>(distance) & 0x7ffffu) << 5);
    }

    void seed() {
#if X86_CODE_HASH_PAIRED_CRC
        constant(16, UINT32_MAX); constant(23, UINT32_MAX);
#else
        constant(16, code_hashing::seed); constant(23, UINT64_C(1099511628211));
#endif
    }

    void load(uint32_t opcode) {
        assert(load_count < 4);
        loads[load_count++] = code.size(); code.push_back(opcode);
    }

    void span(uint32_t pointer, uint32_t count) {
#if X86_CODE_HASH_PAIRED_CRC
        code.push_back(0xf100201fu | (count << 5)); // cmp count,#8
        const size_t short_span = placeholder();
        const size_t wide = code.size();
        load(0xf8408408u | (pointer << 5)); // ldr x8,[pointer],#8
        code.push_back(0x9ac84e10u); // crc32x w16,w16,x8
        code.push_back(0x9ac85ef7u); // crc32cx w23,w23,x8
        code.push_back(0xd1002000u | (count << 5) | count); // sub count,count,#8
        code.push_back(0xf100201fu | (count << 5)); // cmp count,#8
        branch(placeholder(), wide, 0x54000002u); // b.hs
        branch(short_span, code.size(), 0x54000003u); // b.lo
#endif
        const size_t empty = placeholder();
        const size_t byte = code.size();
        load(0x38401408u | (pointer << 5)); // ldrb w8,[pointer],#1
#if X86_CODE_HASH_PAIRED_CRC
        code.push_back(0x1ac84210u); // crc32b w16,w16,w8
        code.push_back(0x1ac852f7u); // crc32cb w23,w23,w8
#else
        code.push_back(0xca080210u); code.push_back(0x9b177e10u);
#endif
        code.push_back(0xf1000400u | (count << 5) | count); // subs count,count,#1
        branch(placeholder(), byte, 0x54000001u); // b.ne
        branch(empty, code.size(), 0xb4000000u | count); // cbz count
    }

    native_span_hash_code publish(MIR_context_t context) {
#if X86_CODE_HASH_PAIRED_CRC
        code.push_back(0xaa178210u); // orr x16,x16,x23,lsl#32
#endif
        code.push_back(0xd61f01c0u); // br x14
        const size_t bytes = code.size() * sizeof(uint32_t);
        auto *entry = _MIR_publish_thunk(context,
            reinterpret_cast<const uint8_t *>(code.data()), bytes);
        if (!entry) return {};
        native_span_hash_code result{entry, bytes, {}};
        for (size_t n = 0; n < load_count; ++n)
            result.load_pc[n] = reinterpret_cast<uintptr_t>(entry + loads[n] * 4);
        return result;
    }
};
} // namespace span_hash_detail

inline native_span_hash_code make_native_span_hash(MIR_context_t context,
                                                   bool multiple_pages = false,
                                                   uint32_t window_offset = 0) {
    span_hash_detail::emitter e;
    auto &code = e.code;
    e.seed(); e.span(9, 10);
    const size_t next = code.size();
    const size_t empty = e.placeholder();
    if (multiple_pages) {
        code.push_back(0xaa0b03e9u); // mov x9,x11
        e.constant(8, window_offset);
        code.push_back(0x8b080268u); code.push_back(0xf940010au);
        code.push_back(0xcb0a016bu);
        e.constant(8, 4096); code.push_back(0x8b08016bu);
        e.constant(8, UINT32_MAX); code.push_back(0x8a08016bu);
        code.push_back(0x8b0a016bu);
        e.constant(8, 4096);
        code.push_back(0xeb0801bfu); code.push_back(0x9a8831aau);
        code.push_back(0xcb0a01adu);
        e.span(9, 10);
        e.branch(e.placeholder(), next, 0xb500000du); // cbnz x13
    } else e.span(11, 13);
    e.branch(empty, code.size(), 0xb400000du); // cbz x13
    return e.publish(context);
}

inline native_span_hash_code make_native_region_hash(MIR_context_t context,
                                                      uint32_t window_offset,
                                                      uint32_t eip_offset, bool pc_resident) {
    span_hash_detail::emitter e;
    auto &code = e.code;
    e.seed();
    const size_t empty = e.placeholder();
    const size_t next = code.size();
    code.push_back(0xb940012bu); // ldr w11,[x9]
    if (pc_resident) code.push_back(0x0b14016bu); // add w11,w11,w20
    else {
        e.constant(8, eip_offset);
        code.push_back(0x8b080268u); code.push_back(0xb9400108u);
        code.push_back(0x0b08016bu);
    }
    e.constant(8, window_offset);
    code.push_back(0x8b080268u); code.push_back(0xf9400108u);
    code.push_back(0x8b0b010bu);
    code.push_back(0xb940092du); // ldr w13,[x9,#8]
    code.push_back(0x91003129u);
    e.span(11, 13);
    code.push_back(0xf100054au); // subs x10,x10,#1
    e.branch(e.placeholder(), next, 0x54000001u);
    e.branch(empty, code.size(), 0xb400000au);
    return e.publish(context);
}
#endif
} // namespace X86
