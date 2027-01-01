    // The registers the next instruction touches: kept from eviction while it is emitted.
    bool room(std::initializer_list<u32> regs) {
        pinned = 0;
        for (u32 r : regs) pinned |= 1u << r;
        ++clock;
        return true;
    }
    u32 hold(u32 r) {
        if (host[r] != 0xff) {
            last_use[r] = clock;
            return host[r];
        }
        touched |= 1u << r;
        if (!free_count) {
            evicted = true;
            u32 victim = 32;
            for (u32 g = 0; g < 32; ++g)
                if (host[g] != 0xff && !(pinned >> g & 1) && (victim == 32 || last_use[g] < last_use[victim])) victim = g;
            if (dirty >> victim & 1) a.str_off(host[victim], CPU, L.gpr + 8 * victim, 8);
            free_regs[free_count++] = host[victim];
            host[victim] = 0xff;
            loaded &= ~(1u << victim);
            dirty &= ~(1u << victim);
        }
        host[r] = free_regs[--free_count];
        last_use[r] = clock;
        return host[r];
    }
    // A guest register to read: loaded from the CPU on its first read.
    u32 R(u32 r) {
        use(r, false);
        const u32 h = hold(r);
        if (!(loaded >> r & 1)) {
            a.ldr_off(h, CPU, L.gpr + 8 * r, 8);
            loaded |= 1u << r;
        }
        return h;
    }
    // A guest register to write: no load; dirty from here.
    u32 W(u32 r) {
        use(r, true);
        const u32 h = hold(r);
        loaded |= 1u << r;
        dirty |= 1u << r;
        written |= 1u << r;
        return h;
    }
    void write_back() {
        cr_store();
        for (u32 r = 0; r < 32; ++r)
            if (dirty >> r & 1) a.str_off(host[r], CPU, L.gpr + 8 * r, 8);
        vflush();
    }
    // Nothing cached, as at a block's entry (memory holds everything: after a write_back). A side
    // tail starts so.
    void forget_all() {
        std::memset(host, 0xff, sizeof host);
        loaded = dirty = pinned = 0;
        free_count = POOL_SIZE;
        for (u32 i = 0; i < POOL_SIZE; ++i) free_regs[i] = static_cast<u8>(POOL[POOL_SIZE - 1 - i]);
        // (vforget keeps the dirty bits, for the caller's vclean: cleared here, memory holding all.)
        vforget();
        vr_dirty[0] = vr_dirty[1] = vr_dirty[2] = 0;
        cr_pending = -1;
        flags_field = pending_flags = -1;
        carry_pos = ~0u;
        pending_carry = false;
        d1_vbase = false;
        loop_keep = false;
    }

    // A load at any offset: the scaled form where it reaches, else the address formed first.
    void load_far(u32 rt, u32 rn, u32 off, u32 size) {
        if (buffer::fits(size, off)) a.ldr_off(rt, rn, off, size);
        else {
            a.mov_imm(T4, off);
            a.ldr_reg(rt, rn, T4, size);
        }
    }

    // rd = rn + imm, 64-bit.
    void add_const(u32 rd, u32 rn, i64 imm) {
        if (imm >= 0 && imm < 4096) a.add_imm(rd, rn, static_cast<u32>(imm));
        else if (imm < 0 && imm > -4096) a.sub_imm(rd, rn, static_cast<u32>(-imm));
        else if (imm >= 0 && imm < (1 << 24) && !(imm & 0xfff)) a.add_imm(rd, rn, static_cast<u32>(imm >> 12), true, true);
        else if (imm < 0 && imm > -(1 << 24) && !(-imm & 0xfff)) a.sub_imm(rd, rn, static_cast<u32>(-imm >> 12), true, true);
        else {
            a.mov_imm(T4, static_cast<u64>(imm));
            a.add(rd, rn, T4);
        }
    }
    // rd = rn OP v (logical, 64-bit).
    void and_const(u32 rd, u32 rn, u64 v) {
        if (!a.and_imm(rd, rn, v)) {
            if (v == 0) a.mov(rd, ZR);
            else if (v == ~0ull) a.mov(rd, rn);
            else a.mov_imm(T4, v), a.and_(rd, rn, T4);
        }
    }
    void orr_const(u32 rd, u32 rn, u64 v) {
        if (v == 0) {
            if (rd != rn) a.mov(rd, rn);
        } else if (!a.orr_imm(rd, rn, v)) a.mov_imm(T4, v), a.orr(rd, rn, T4);
    }
    void eor_const(u32 rd, u32 rn, u64 v) {
        if (v == 0) {
            if (rd != rn) a.mov(rd, rn);
        } else if (!a.eor_imm(rd, rn, v)) a.mov_imm(T4, v), a.eor(rd, rn, T4);
    }
