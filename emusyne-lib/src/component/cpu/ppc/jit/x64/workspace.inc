// What a slow path's code is made by, once the trace's own is: a small lambda, kept in place.
struct closure {
    alignas(8) unsigned char held[112];
    void (*run)(void *){};
    template<class F>
    void set(const F &f) {
        static_assert(sizeof(F) <= sizeof held && alignof(F) <= 8 && std::is_trivially_copyable_v<F> && std::is_trivially_destructible_v<F>);
        new (held) F(f);
        run = [](void *p) { (*static_cast<F *>(p))(); };
    }
    void operator()() { run(held); }
};
// Things whose addresses stay while more are added, their memory kept when cleared.
template<class T, size_t EACH>
struct chunks {
    std::vector<std::unique_ptr<T[]>> blocks;
    size_t n{};
    T &add() {
        if (n == blocks.size() * EACH) blocks.push_back(std::make_unique<T[]>(EACH));
        T &t = (*this)[n];
        ++n;
        return t;
    }
    T &operator[](size_t i) { return blocks[i / EACH][i % EACH]; }
    [[nodiscard]] size_t size() const { return n; }
    void clear() { n = 0; }
};
// A place several ways come to, a trace's repeating round or a region's block: the state each way brings there, and what an
// earlier pass found that not all of them hold. (Of a region's block with one way in: the state that way has.)
struct join {
    label at;
    bool made{}, laid{};
    u8 units{}; // the units' guards every way there has stored (tier::units_on)
    u8 units_off{};
    u64 known_off{}, upper_off{}, dirty_on{}, vdirty_on[3]{};
    u32 cr_off{};
    state st;
    void forget() { units_off = 0, known_off = upper_off = dirty_on = vdirty_on[0] = vdirty_on[1] = vdirty_on[2] = 0, cr_off = 0; }
};
struct cold {
    label from;
    state st;
    u32 seg{}, now{};
    u64 cia{};
    closure f;
};
// A compile's, kept for the next one.
struct workspace {
    assembler a;
    chunks<cold, 32> colds;
    chunks<label, 64> labels;
    chunks<state, 8> kept;
    // Where each key is used: (key, instruction) as the first pass meets them; then by key, in order (from[k] to from[k + 1]),
    // with the place each key's last look ended at.
    std::vector<std::pair<u32, u32>> met;
    std::vector<u32> at;
    std::array<u32, KEYS + VKEYS + 1> from;
    std::array<u32, KEYS + VKEYS> last, look;
    std::vector<u8> sites; // packed_sites
    join loop;                // a trace's repeating round
    chunks<join, 16> joins;   // a region's blocks
    std::vector<u32> weights; // each key's, for a place (tier::weigh)
    std::vector<u8> depths;   // each instruction's block's (block_flow::depth)
    cold unkept; // for passes that are not the last one
    label spent; // (trace::first)
};
struct workspaces {
    std::mutex lock;
    std::vector<std::unique_ptr<workspace>> idle;
} g_workspaces;
struct held_workspace {
    std::unique_ptr<workspace> at;
    held_workspace() {
        {
            const std::lock_guard held(g_workspaces.lock);
            if (!g_workspaces.idle.empty()) at = std::move(g_workspaces.idle.back()), g_workspaces.idle.pop_back();
        }
        if (!at) at = std::make_unique<workspace>();
    }
    ~held_workspace() {
        const std::lock_guard held(g_workspaces.lock);
        g_workspaces.idle.push_back(std::move(at));
    }
    held_workspace(const held_workspace &) = delete;
    held_workspace &operator=(const held_workspace &) = delete;
};

// The fault sites of one compile as bytes, one after the other: few are ever asked for (native_block::packed), and a `site` is
// 224 bytes and up to three lists. Each: `head`; the host register of each dirty general key, in the keys' order (or
// site::CONSTANT); the values of those that are constants; the compares; the fcmps; the vector registers' keys, then theirs.
struct packed_sites {
    struct head {
        u64 dirty; // (the general keys; the CR fields' are the compares')
        u32 code_offset;
        u16 instruction, segment;
        u8 constants, compares, fp_compares, vectors;
    };
    std::vector<u8> &to;
    template<class T> void put(const T &v) {
        static_assert(std::is_trivially_copyable_v<T>);
        const size_t at = to.size();
        to.resize(at + sizeof(T));
        std::memcpy(to.data() + at, &v, sizeof(T));
    }
    static void unpack(const u8 *from, const u8 *end, std::vector<site> &out) {
        const auto take = [&](auto &v) { std::memcpy(&v, from, sizeof v), from += sizeof v; };
        while (from < end) {
            head h;
            take(h);
            site &x = out.emplace_back();
            x.code_offset = h.code_offset, x.instruction = h.instruction, x.segment = h.segment, x.dirty = h.dirty;
            std::memset(x.host, site::NONE, sizeof x.host);
            for (u64 left = h.dirty; left; left &= left - 1) take(x.host[std::countr_zero(left)]);
            if (h.constants)
                for (u64 left = h.dirty; left; left &= left - 1)
                    if (const u32 k = static_cast<u32>(std::countr_zero(left)); x.host[k] == site::CONSTANT) take(x.constants.emplace_back(static_cast<u8>(k), 0).second);
            for (u32 i = 0; i < h.compares; ++i) {
                site::compare &c = x.compares.emplace_back();
                take(c);
                x.host[c.key] = site::COMPARE, x.dirty |= bit(c.key);
            }
            for (u32 i = 0; i < h.fp_compares; ++i) take(x.fp_compares.emplace_back());
            x.vcount = h.vectors;
            for (u32 i = 0; i < h.vectors; ++i) take(x.vkey[i]);
            for (u32 i = 0; i < h.vectors; ++i) take(x.vhost[i]);
        }
    }
};
