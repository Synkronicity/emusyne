void xenos_renderer::unready_plan(const X::command_list &commands, std::vector<u8> &may_leave) {
    ++batches_drawn;
    if (!leave_out_unready) {
        // Off, it costs nothing; turned on, it knows a surface again after REMADE_TIMES resolves.
        if (!resolved_to.empty()) resolved_to.clear(), target_remade.clear();
        return;
    }
    // Bounded: a game that streams its surfaces' addresses would grow it (those of old batches are no use).
    if (resolved_to.size() > 4096) std::erase_if(resolved_to, [&](const auto &r) { return batches_drawn - r.second.batch > REMADE_WITHIN; });
    const auto target_of = [](const X::command_note &c) { return c.source == 4 ? (c.depth & 0xfff) | 0x10000 : c.colors[c.source & 3] & 0xfffu; };
    std::vector<u8> goes_to(commands.size(), 0);
    for (size_t n = 0; n < commands.size(); ++n) {
        const auto &c = commands.note(n);
        if (!c.copies) continue;
        remade &r = resolved_to[commands[n].reg(CTX::RB_COPY_DEST_BASE)];
        const bool often = r.times >= REMADE_TIMES && batches_drawn - r.batch <= REMADE_WITHIN;
        r.times = batches_drawn - r.batch <= REMADE_WITHIN ? r.times + 1 : 1;
        r.batch = batches_drawn;
        goes_to[n] = often;
        target_remade[target_of(c)] = often;
    }
    if (batches_drawn <= LEAVE_OUT_AFTER) return;
    may_leave.assign(commands.size(), 0);
    // From the end: each target's next resolve after a draw.
    std::unordered_map<u32, bool> next;
    const auto remade_target = [&](u32 target, bool unknown) {
        if (const auto f = next.find(target); f != next.end()) return f->second;
        const auto last = target_remade.find(target);
        return last == target_remade.end() ? unknown : last->second;
    };
    for (size_t n = commands.size(); n-- > 0;) {
        const auto &c = commands.note(n);
        if (c.what == X::render_command::kind::resolve) {
            if (c.copies) next[target_of(c)] = goes_to[n];
        } else if (c.draws()) {
            // (A depth target never resolved is this picture's own; a colour target never seen resolved is not known.)
            bool may = remade_target((c.depth & 0xfff) | 0x10000, true);
            for (u32 i = 0; i < 4 && may; ++i)
                if (c.targets >> i & 1) may = remade_target(c.colors[i] & 0xfff, false);
            may_leave[n] = may;
        }
    }
}
