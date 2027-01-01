bool capture_export(const u32 *file, const u8 *ram, u64 ram_size, const std::shared_ptr<const shader> &vs, u32 initiator, u32 begin,
                    u32 bytes, std::vector<u32> indices, render_command &out, char *why, size_t why_size,
                    const pending_list *pending, bool keep) {
    out.reset();
    unsettled_list = pending;
    unsettled = pending ? pending->all() : std::span<const pending_surface>{};
    note_unkept(); // (it had read the last draw capture's: stale where a resolve was recorded since)
    note_unkept();
    held_textures = nullptr;
    out.what = render_command::kind::memory_export;
    out.initiator = initiator;
    out.take_context(file);
    out.take_constants(file, vs.get(), nullptr);
    out.fetch_taken = render_command::ALL_FETCH_PARTS;
    out.take_fetch(file, out.fetch_taken);
    std::copy_n(file + UCODE::LOOP_BASE, UCODE::LOOP_COUNT, out.loops.begin());
    if (!shader_usable(vs, "vertex", why, why_size)) return false;
    out.vs = vs;
    out.vs_met = vs->met(file + UCODE::BOOL_BASE);
    if (!copy_vertices(*vs, out.vs_met, nullptr, 0, ram, ram_size, out, why, why_size)) return false;
    if (!out.needs_settle && !copy_textures(*vs, out.vs_met, ram, ram_size, out, why, why_size)) return false;
    if (out.needs_settle) return true;
    // Kept: carried on from the kept resolves it overlaps or touches, as a resolve is; its old bytes theirs where they hold
    // them all, else RAM's with theirs over them. (Its place in their copy is a storage buffer's offset: up to 256 bytes' multiple.)
    if (keep && gpu_memory_on() && resolves_kept && std::ranges::all_of(slims(), [&](const pending_list::slim &p) {
            if (p.gpu && (p.begin & 0xff)) return false;
            return begin >= p.end || u64{begin} + bytes <= p.begin || (p.kept && p.gpu && p.region);
        })) {
        i32 index = static_cast<i32>(out.memory.size());
        if (in_one_copy(begin, bytes)) {
            note_read(begin, bytes);
            out.memory.push_back({begin, {}});
            out.dest_left = true;
        } else if (!copy_memory(ram, ram_size, begin, bytes, out, index, "a memory export's destination", why, why_size)) return false;
        out.gpu_memory = out.chain = true;
        out.dest_extent = bytes;
        out.export_memory = index;
        out.export_begin = begin;
        out.export_bytes = bytes;
        out.rare_to_set().export_indices = std::move(indices);
        return true;
    }
    if (overlaps_pending(begin, bytes) && !note_export_reads(begin, bytes, -1, out)) {
        out.needs_settle = true;
        out.needs_settle_why = "a memory export's destination in a pending resolve";
        out.needs_settle_begin = begin, out.needs_settle_end = begin + bytes;
        return true;
    }
    i32 index = 0;
    if (!copy_memory(ram, ram_size, begin, bytes, out, index, "a memory export's destination", why, why_size)) return false;
    out.export_memory = index;
    out.export_begin = begin;
    out.export_bytes = bytes;
    out.rare_to_set().export_indices = std::move(indices);
    return true;
}
