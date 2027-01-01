bool core::ram_span(u64 ea, u64 bytes, access a, std::pair<u64, u64> avoid) {
    while (bytes) {
        const translation t = translate(ea, a);
        if (t.what != translation::kind::ram || !t.page_bytes) return false;
        const u64 take = std::min(bytes, t.page_bytes - (ea & (t.page_bytes - 1)));
        if (t.physical + take > RAM_SIZE) return false;
        if (avoid.second && t.physical < avoid.first + avoid.second && avoid.first < t.physical + take) return false;
        ea = cpu().next_address(ea + take);
        bytes -= take;
    }
    return true;
}

namespace {
// Guest bytes for the native SHA-1, read where they lie: each piece the run of RAM to its page's end.
// Checked as RAM beforehand (core::ram_span).
struct guest_bytes final : sha_bytes {
    core &m;
    u64 ea;
    guest_bytes(core &m, u64 ea) : m(m), ea(ea) {}
    std::span<const u8> piece(u64 offset, u64 most) const override {
        const u64 at = m.cpu().next_address(ea + offset);
        const translation t = m.translate(at, access::read);
        return {m.ram + t.physical, std::min(most, t.page_bytes - (at & (t.page_bytes - 1)))};
    }
};
// The same bytes through the guest's own load path, a byte at a time (XBOX360_HOST_CALLS=verify).
struct loaded_bytes final : sha_bytes {
    core &m;
    u64 ea;
    mutable u8 bytes[64]{};
    loaded_bytes(core &m, u64 ea) : m(m), ea(ea) {}
    std::span<const u8> piece(u64 offset, u64 most) const override {
        const u64 n = std::min<u64>(most, sizeof bytes);
        for (u64 i = 0; i < n; ++i) bytes[i] = static_cast<u8>(m.read(m.cpu().next_address(ea + offset + i), 1));
        return {bytes, n};
    }
};
} // namespace
