#pragma once

#include <cassert>
#include "x86_native_span_hash.h"

namespace X86 {

struct native_validator_layout {
    uint32_t window{}, physical_pages{}, context{}, active_bank{}, eip{}, slow{};
    uintptr_t page_states{}, page_versions{}, rearm{};
    uintptr_t rearm_many{};
    uint32_t extra_sources{}, extra_physical{}, extra_version{};
    uint32_t region_pointer{}, region_table{};
    uint8_t extra_shift{};
    uint32_t valid{}, linear{}, bytes{}, pages{}, page{}, version{}, hash{}, owner_rearm{}, chain{};
    uint32_t next{}, slot{}, entry{}, record_context{}, record_linear{}, bank{};
    uint32_t primary_invalid{}, suffix_invalid{}, record_rearm{};
    bool pc_resident{};
};

#if defined(__aarch64__)
inline void *make_native_validator(MIR_context_t context, const native_validator_layout &l,
                                   const native_span_hash_code &hash, size_t *bytes = nullptr,
                                   bool multiple_pages = false, bool region_sources = false) {
    multiple_pages |= region_sources;
    struct assembler {
        std::vector<uint32_t> code;
        struct fixup { size_t at; u32 label; uint32_t opcode; bool adr; };
        std::vector<size_t> labels;
        std::vector<fixup> fixups;
        u32 label() { labels.push_back(SIZE_MAX); return static_cast<u32>(labels.size() - 1); }
        void bind(u32 n) { assert(labels[n] == SIZE_MAX); labels[n] = code.size(); }
        void emit(uint32_t v) { code.push_back(v); }
        void branch(u32 n, uint32_t opcode) {
            fixups.push_back({code.size(), n, opcode, false}); emit(0);
        }
        void adr(u32 rd, u32 n) {
            fixups.push_back({code.size(), n, 0x10000000u | rd, true}); emit(0);
        }
        void constant(u32 rd, uint64_t value) {
            emit(0xd2800000u | (static_cast<uint32_t>(value & 0xffff) << 5) | rd);
            for (u32 word = 1; word < 4; ++word) {
                uint32_t part = static_cast<uint32_t>(value >> (16 * word)) & 0xffff;
                if (part) emit(0xf2800000u | (word << 21) | (part << 5) | rd);
            }
        }
        void mov(u32 rd, u32 rn) { emit(0xaa0003e0u | (rn << 16) | rd); }
        void add(u32 rd, u32 rn, u32 rm, u32 shift = 0) {
            emit(0x8b000000u | (rm << 16) | (shift << 10) | (rn << 5) | rd);
        }
        void load(u32 rd, u32 rn, uint32_t offset, u32 size = 8) {
            assert(offset % size == 0 && offset / size < 4096);
            const uint32_t op = size == 8 ? 0xf9400000u : size == 4 ? 0xb9400000u
                                : size == 2                                         ? 0x79400000u : 0x39400000u;
            emit(op | ((offset / size) << 10) | (rn << 5) | rd);
        }
        void store(u32 rd, u32 rn, uint32_t offset, u32 size = 8) {
            assert(offset % size == 0 && offset / size < 4096);
            const uint32_t op = size == 8 ? 0xf9000000u : size == 4 ? 0xb9000000u
                                : size == 2                                         ? 0x79000000u : 0x39000000u;
            emit(op | ((offset / size) << 10) | (rn << 5) | rd);
        }
        void cpu(u32 rd, uint32_t offset, u32 size = 8) {
            constant(rd, offset); add(rd, 19, rd); load(rd, rd, 0, size);
        }
        void cmp(u32 rn, u32 rm, bool wide = false) {
            emit((wide ? 0xeb00001fu : 0x6b00001fu) | (rm << 16) | (rn << 5));
        }
        void lsr(u32 rd, u32 rn, u32 shift, bool wide = false) {
            emit((wide ? 0xd3400000u : 0x53000000u) | (shift << 16) |
                 ((wide ? 63u : 31u) << 10) | (rn << 5) | rd);
        }
        void low(u32 rd, u32 rn, u32 bits) {
            emit(0x53000000u | ((bits - 1) << 10) | (rn << 5) | rd);
        }
        void finish() {
            for (const auto &f : fixups) {
                assert(labels[f.label] != SIZE_MAX);
                const int64_t d = static_cast<int64_t>(labels[f.label]) - static_cast<int64_t>(f.at);
                assert(d >= -(1 << 18) && d < (1 << 18));
                if (f.adr) {
                    const uint32_t bytes = static_cast<uint32_t>(d * 4) & 0x1fffff;
                    code[f.at] = f.opcode | ((bytes & 3) << 29) | ((bytes >> 2) << 5);
                } else code[f.at] = f.opcode | ((static_cast<uint32_t>(d) & 0x7ffff) << 5);
            }
        }
    } a;
    const u32 slow = a.label(), hashed = a.label(), protected_pages = a.label();
    const u32 rearm = a.label(), one_page = a.label(), rearm_args = a.label();
    const u32 versions_done = a.label(), records = a.label(), next = a.label();
    const u32 accept = a.label(), done = a.label();
    const auto owner = [&] { a.emit(0xf85f0317u); }; // ldur x23,[x24,#-16]
    const auto nonzero = [&](u32 reg, u32 label) {
        a.branch(label, 0xb5000000u | reg); // cbnz xN
    };
    const auto zero = [&](u32 reg, u32 label) {
        a.branch(label, 0xb4000000u | reg); // cbz xN
    };
    const auto source_address = [&](uint32_t primary, uint32_t extra) {
        const u32 overflow = a.label(), joined = a.label();
        a.constant(8, 2); a.cmp(16, 8); a.branch(overflow, 0x54000002u); // b.hs
        a.constant(11, primary); a.add(11, 23, 11); a.add(11, 11, 16, 2);
        a.branch(joined, 0xb400001fu);
        a.bind(overflow);
        a.load(11, 23, l.extra_sources);
        a.emit(0xd1000a08u); // sub x8,x16,#2
        a.add(11, 11, 8, l.extra_shift);
        if (extra) { a.constant(8, extra); a.add(11, 11, 8); }
        a.bind(joined);
    };
    const auto source_table = [&] {
        a.load(11, 23, l.extra_sources);
        a.load(11, 11, l.region_pointer);
        if (l.region_table) { a.constant(8, l.region_table); a.add(11, 11, 8); }
    };
    owner();
    a.load(8, 23, l.valid, 1); zero(8, slow);
    a.load(10, 23, l.linear, 4);
    if (l.pc_resident) a.mov(11, 20); else a.cpu(11, l.eip, 4);
    a.cmp(10, 11); a.branch(slow, 0x54000001); // b.ne
    a.load(13, 23, l.bytes, 2); zero(13, slow);
    if (region_sources) {
        source_table();
        a.load(9, 11, offsetof(region_source_table, spans));
        a.load(10, 11, offsetof(region_source_table, count), 4);
        zero(10, slow);
    } else {
    a.low(8, 10, 12);
    a.cpu(11, l.window);
    a.add(9, 11, 10);
    a.lsr(10, 10, 12);
    a.emit(0x1100054au); // add w10,w10,#1
    a.low(10, 10, 20); // guest linear wrap
    a.add(11, 11, 10, 12);
    a.constant(10, 4096);
    a.emit(0x4b08014au); // sub w10,w10,w8
    a.cmp(13, 10);
    a.emit(0x1a8a31aau); // csel w10,w13,w10,lo
    a.emit(0x4b0a01adu); // sub w13,w13,w10
    }
    a.adr(14, hashed); a.constant(8, reinterpret_cast<uintptr_t>(hash.entry));
    a.emit(0xd61f0100u); // br x8
    a.bind(hashed);
    owner();
    a.load(8, 23, l.valid, 1); zero(8, slow);
    a.load(8, 23, l.hash); a.cmp(8, 16, true); a.branch(slow, 0x54000001);

    if (multiple_pages) {
        const u32 scan = a.label(), protected_source = a.label();
        a.cpu(9, l.physical_pages);
        a.load(10, 23, l.linear, 4); a.lsr(10, 10, 12);
        a.load(13, 23, l.pages, 1); zero(13, slow);
        a.mov(16, 31); a.mov(14, 31);
        a.bind(scan);
        if (region_sources) {
            source_table();
            a.load(11, 11, offsetof(region_source_table, page_offsets));
            a.add(11, 11, 16, 2); a.load(8, 11, 0, 4); a.lsr(8, 8, 12);
            a.load(10, 23, l.linear, 4); a.lsr(10, 10, 12);
            a.add(10, 10, 8); a.low(10, 10, 20);
        }
        source_address(l.page, l.extra_physical); a.load(11, 11, 0, 4);
        a.add(8, 9, 10, 2); a.emit(0x88dffd08u); a.emit(0x51000508u);
        a.cmp(8, 11); a.branch(slow, 0x54000001u);
        a.constant(8, l.page_states); a.add(8, 8, 11); a.load(8, 8, 0, 1);
        a.emit(0x7100051fu); a.branch(protected_source, 0x54000000u);
        a.constant(14, 1);
        a.bind(protected_source);
        a.emit(0x11000610u); // add w16,w16,#1
        if (!region_sources) { a.emit(0x1100054au); a.low(10, 10, 20); }
        a.cmp(16, 13); a.branch(scan, 0x54000003u); // b.lo
        nonzero(14, rearm); a.branch(protected_pages, 0xb400001fu);
    } else {
    a.cpu(9, l.physical_pages);
    a.load(10, 23, l.linear, 4); a.lsr(10, 10, 12);
    a.add(8, 9, 10, 2); a.emit(0x88dffd08u); // ldar w8,[x8]
    a.emit(0x51000508u); // sub w8,w8,#1
    a.load(11, 23, l.page, 4); a.cmp(8, 11); a.branch(slow, 0x54000001);
    a.load(8, 23, l.pages, 1); a.emit(0x7100051fu); // cmp w8,#1
    a.branch(one_page, 0x54000000);
    a.emit(0x1100054au); a.low(10, 10, 20);
    a.add(8, 9, 10, 2); a.emit(0x88dffd08u); a.emit(0x51000508u);
    a.load(11, 23, l.page + 4, 4); a.cmp(8, 11); a.branch(slow, 0x54000001);
    a.bind(one_page);
    a.constant(9, l.page_states);
    a.load(10, 23, l.page, 4); a.add(8, 9, 10); a.load(8, 8, 0, 1);
    a.emit(0x7100051fu); a.branch(rearm, 0x54000001);
    a.load(8, 23, l.pages, 1); a.emit(0x7100051fu);
    a.branch(protected_pages, 0x54000000);
    a.load(10, 23, l.page + 4, 4); a.add(8, 9, 10); a.load(8, 8, 0, 1);
    a.emit(0x7100051fu); a.branch(protected_pages, 0x54000000);
    }

    a.bind(rearm);
    a.emit(0xd10283ffu); // sub sp,sp,#160
    for (u32 n = 0; n < 18; n += 2)
        a.emit(0xa9000000u | ((n / 2 * 2) << 15) | ((n + 1) << 10) | (31 << 5) | n);
    a.emit(0xa9097bf2u); // stp x18,x30,[sp,#144]
    a.mov(0, 19);
    if (multiple_pages) {
        a.mov(1, 23);
        a.constant(8, l.rearm_many);
    } else {
    a.load(1, 23, l.page, 4);
    a.constant(2, UINT32_MAX);
    a.load(8, 23, l.pages, 1); a.emit(0x7100051fu);
    a.branch(rearm_args, 0x54000000);
    a.load(2, 23, l.page + 4, 4);
    a.bind(rearm_args);
    a.constant(8, l.rearm);
    }
    a.emit(0xd63f0100u); // blr x8
    a.mov(23, 0);
    for (u32 n = 0; n < 18; n += 2)
        a.emit(0xa9400000u | ((n / 2 * 2) << 15) | ((n + 1) << 10) | (31 << 5) | n);
    a.emit(0xa9497bf2u); // ldp x18,x30,[sp,#144]
    a.emit(0x910283ffu); // add sp,sp,#160
    zero(23, slow); owner();
    a.bind(protected_pages);
    a.constant(9, l.page_versions);
    if (multiple_pages) {
        const u32 versions = a.label();
        a.mov(16, 31); a.load(13, 23, l.pages, 1);
        a.bind(versions);
        source_address(l.page, l.extra_physical); a.load(10, 11, 0, 4);
        a.add(8, 9, 10, 2); a.load(10, 8, 0, 4);
        source_address(l.version, l.extra_version); a.store(10, 11, 0, 4);
        a.emit(0x11000610u); a.cmp(16, 13); a.branch(versions, 0x54000003u);
    } else {
    a.load(10, 23, l.page, 4); a.add(8, 9, 10, 2); a.load(8, 8, 0, 4);
    a.store(8, 23, l.version, 4);
    a.load(8, 23, l.pages, 1); a.emit(0x7100051fu);
    a.branch(versions_done, 0x54000000);
    a.load(10, 23, l.page + 4, 4); a.add(8, 9, 10, 2); a.load(8, 8, 0, 4);
    a.store(8, 23, l.version + 4, 4);
    a.bind(versions_done);
    }
    a.store(31, 23, l.owner_rearm, 1);
    a.load(9, 23, l.chain); a.load(10, 23, l.linear, 4);
    a.cpu(11, l.context); a.mov(16, 31);
    a.cpu(14, l.active_bank, 1);
    a.bind(records); zero(9, done);
    a.load(8, 9, l.bank, 1); a.cmp(8, 14); a.branch(next, 0x54000001);
    a.load(8, 9, l.record_linear, 4); a.cmp(8, 10); a.branch(next, 0x54000001);
    a.load(13, 9, l.record_context); zero(13, accept);
    a.cmp(13, 11, true); a.branch(next, 0x54000001);
    a.bind(accept);
    a.store(31, 9, l.primary_invalid, 1);
    a.store(31, 9, l.suffix_invalid, 1);
    a.store(31, 9, l.record_rearm, 1);
    a.load(13, 9, l.entry); a.load(8, 9, l.slot);
    a.emit(0xc89ffd0du); // stlr x13,[x8]
    a.mov(16, 13);
    a.bind(next); a.load(9, 9, l.next); a.branch(records, 0xb400001fu); // cbz xzr
    a.bind(done); zero(16, slow); a.emit(0xd61f0200u); // br x16
    a.bind(slow); a.cpu(8, l.slow); a.emit(0xd61f0100u);
    a.finish();
    if (bytes) *bytes = a.code.size() * sizeof(uint32_t);
    return _MIR_publish_thunk(context, reinterpret_cast<const uint8_t *>(a.code.data()),
                              a.code.size() * sizeof(uint32_t));
}
#endif

} // namespace X86
