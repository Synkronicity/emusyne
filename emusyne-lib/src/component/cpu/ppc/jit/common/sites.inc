// A key's place at a site, or a stop (a recipe that restored a wrong value silently would be worse).
static u64 site_place(const site &s, u32 key, u8 place, u64 constant, const u64 *gprs) {
    if (place < 31) return gprs[place];
    if (place == site::CONSTANT) return constant;
    if (place == site::STACK)
        for (const site::slot &slot : s.slots)
            if (slot.key == key) {
                u64 v;
                std::memcpy(&v, reinterpret_cast<const u8 *>(gprs[slot.base]) + slot.disp, 8);
                return v;
            }
    std::fprintf(stderr, "[ppc-jit] a fault site (instruction %u, segment %u) has key %u dirty with no place (%#x)\n", s.instruction,
                 s.segment, key, place);
    std::abort();
}

u64 site_value(const site &s, u32 key, const u64 *gprs) {
    const u8 place = s.host[key];
    if (place == site::CONSTANT) {
        for (const auto &[k, value] : s.constants)
            if (k == key) return value;
        std::fprintf(stderr, "[ppc-jit] a fault site (instruction %u, segment %u) names a constant for key %u it does not list\n",
                     s.instruction, s.segment, key);
        std::abort();
    }
    return site_place(s, key, place, 0, gprs);
}

u8 site_cr(const site &s, u32 field, const u64 *gprs, u32 xer) {
    const u32 key = site::KEY_CR + field;
    const u8 so = (xer >> 31) & 1;
    if (s.host[key] != site::COMPARE) return static_cast<u8>(site_value(s, key, gprs) & 0xf); // the tier's own byte
    for (const site::compare &c : s.compares) {
        if (c.key != key) continue;
        if (c.nzcv) {
            const u64 f = gprs[c.a] >> 28;
            const bool n = f & 8, z = f & 4, carry = f & 2, v = f & 1;
            const bool lt = c.is_signed ? n != v : !carry, gt = c.is_signed ? !z && n == v : carry && !z;
            return static_cast<u8>((lt ? 8 : 0) | (gt ? 4 : 0) | (z ? 2 : 0) | so);
        }
        const auto operand = [&](u8 place, u64 constant, u8 base, i32 disp) {
            u64 v;
            if (place == site::HOME) std::memcpy(&v, reinterpret_cast<const u8 *>(gprs[base]) + disp, 8);
            else v = site_place(s, key, place, constant, gprs);
            return !c.word ? v : c.is_signed ? static_cast<u64>(static_cast<i64>(static_cast<i32>(v))) : static_cast<u64>(static_cast<u32>(v));
        };
        const u64 a = operand(c.a, c.ka, c.base_a, c.disp_a), b = operand(c.b, c.kb, c.base_b, c.disp_b);
        const bool lt = c.is_signed ? static_cast<i64>(a) < static_cast<i64>(b) : a < b;
        const bool gt = c.is_signed ? static_cast<i64>(a) > static_cast<i64>(b) : a > b;
        return static_cast<u8>((lt ? 8 : 0) | (gt ? 4 : 0) | (a == b ? 2 : 0) | so);
    }
    std::fprintf(stderr, "[ppc-jit] a fault site (instruction %u, segment %u) names a compare for cr%u it does not list\n", s.instruction,
                 s.segment, field);
    std::abort();
}

const site *site_at(native_block &b, u64 pc) {
    const u64 start = reinterpret_cast<u64>(b.code);
    if (pc < start || pc >= start + b.code_bytes) return nullptr;
    if (b.source) first_sites(b);
    if (b.packed) unpack_sites(b);
    const u32 off = static_cast<u32>(pc - start);
    for (const site &s : b.sites)
        if (s.code_offset == off) return &s;
    return nullptr;
}
