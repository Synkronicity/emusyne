u32 core::left(const stream &s) const {
    return s.ring ? (s.end + s.size - s.at) % s.size : s.end - s.at;
}

bool core::read_slow(stream &s, u32 &word, char *why, size_t why_size) {
    if (s.at == s.end) {
        std::snprintf(why, why_size, "Xenos CP: a packet runs past the %s's end", s.ring ? "ring's write pointer" : "indirect buffer");
        return false;
    }
    if (const u32 at = s.base + 4 * s.at; !(at & 3) && port.ram && u64{at} + 4 <= port.ram_size) std::memcpy(&word, port.ram + at, 4);
    else if (!ram_read(at, word, why, why_size)) return false;
    word = gpu_swap(word, s.swap); // ram_read left it as stored; the stream's swap applies
    s.at = s.ring ? (s.at + 1) % s.size : s.at + 1;
    return true;
}

// The next `count` words of a stream as they lie in RAM, where they do in one piece; nullptr where not.
const u8 *core::in_place(const stream &s, u32 count) const {
    const u32 at = s.base + 4 * s.at;
    if ((s.ring && s.at + count > s.size) || left(s) < count || (at & 3) || !port.ram || u64{at} + 4ull * count > port.ram_size) return nullptr;
    return port.ram + at;
}

// Registers from `index` on written with the next `count` words (constants, hundreds at a time).
bool core::write_registers(stream &s, u32 index, u32 count, char *why, size_t why_size) {
    static const bool watched = test_env("XBOX360_REG_WATCH") != nullptr;
    const u8 *from = index >= render_command::CONTEXT_BASE && u64{index} + count <= REG::REGISTER_COUNT && !watched ? in_place(s, count) : nullptr;
    if (from && written_run[index] < count) {
        for (u32 n = 0; n < count && from; ++n)
            if (!written_reported[index + n]) from = nullptr;
        if (from) written_run[index] = static_cast<u16>(count);
    }
    if (!from) {
        for (u32 n = 0; n < count; ++n) {
            u32 v = 0;
            if (!read(s, v, why, why_size) || !write_register(index + n, v, why, why_size)) return false;
        }
        return true;
    }
    u32 *const to = file.data() + index;
    const auto take = [&]<u32 SWAP>() {
        for (u32 n = 0; n < count; ++n) {
            u32 v;
            std::memcpy(&v, from + 4 * n, 4);
            to[n] = gpu_swap(v, SWAP);
        }
    };
    if ((s.swap & 3) == 2) take.template operator()<2>();
    else if ((s.swap & 3) == 1) take.template operator()<1>();
    else if ((s.swap & 3) == 3) take.template operator()<3>();
    else take.template operator()<0>();
    // As write_register: a constant written here is no longer one still coming from memory.
    if (constants_coming)
        for (u32 n = 0; n < count; ++n)
            if (index + n - 0x4000u < 0x800u) constant_written(index + n - 0x4000u);
    s.at = s.ring ? (s.at + count) % s.size : s.at + count;
    return true;
}
