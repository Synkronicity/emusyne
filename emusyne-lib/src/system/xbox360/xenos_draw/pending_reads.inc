texture_index *held_textures{};

// The renderer's GPU copies of pending resolves' destinations (render_command::gpu_memory,
// texture_pending); XBOX360_NO_GPU_MEMORY=1: none (textures from pending resolves waited for).
bool gpu_memory_on() {
    static const bool off = test_env("XBOX360_NO_GPU_MEMORY") != nullptr;
    return !off;
}

// Bytes a pending resolve holds the newest of: a kept one only where its pages are still the copy's.
// (Asked for every stream and texture of every draw: where every pending resolve is kept, the pages' own bits say no at once.)
bool overlaps_pending(u32 address, u32 bytes) {
    if (!pending_covers(address, u64{address} + bytes) ||
        ((!unsettled_unkept || address >= unkept_hi || u64{address} + bytes <= unkept_lo) && !any_page_kept(address, u64{address} + bytes)))
        return false;
    const auto &all = slims();
    const pending_list::answer &here = unsettled_list->about(address, bytes);
    const u32 n = here.over_more ? static_cast<u32>(all.size()) : here.over_n;
    for (u32 k = 0; k < n; ++k)
        if (const auto &p = all[here.over_more ? k : here.over[k]];
            u64{address} < p.end && u64{address} + bytes > p.begin &&
            (!p.kept || any_page_kept(std::max<u64>(address, p.begin), std::min<u64>(u64{address} + bytes, p.end))))
            return true;
    return false;
}

void note_unkept() {
    unsettled_unkept = unsettled_list && unsettled_list->any_unkept();
    unkept_lo = unsettled_unkept ? unsettled_list->unkept_from() : ~0ull, unkept_hi = unsettled_unkept ? unsettled_list->unkept_to() : 0;
}

// Where everything pending over [address, + bytes) is memory exports' (pending_surface::exported), what they write there noted
// for the renderer to lay over the captured bytes (render_command::export_reads); else false, nothing noted. (Rise of the Tomb
// Raider moves its snow on the GPU: the particles' state in textures it has just drawn, a vertex shader exporting a vertex
// buffer from them, drawn at once. Each step had been waited for: ~14 ms of a picture's 45.) XBOX360_EXPORT_READS=0: waited
// for, as before 2026-12-16.
bool note_export_reads(u32 address, u32 bytes, i32 slot, render_command &out) {
    static const bool off = test_env("XBOX360_EXPORT_READS") && test_env("XBOX360_EXPORT_READS")[0] == '0';
    if (off || !bytes || (address & 3)) return false;
    const auto &pending = slims();
    for (const auto &p : pending)
        if (u64{address} < p.end && u64{address} + bytes > p.begin && !p.exported &&
            (!p.kept || any_page_kept(std::max<u64>(address, p.begin), std::min<u64>(u64{address} + bytes, p.end))))
            return false;
    // The newest alone where it wrote over all of it: its copy began from those before it (an export's own destination).
    for (size_t n = pending.size(); n-- > 0;) {
        const auto &p = pending[n];
        if (!p.exported || u64{address} >= p.end || u64{address} + bytes <= p.begin) continue;
        if (p.begin > address || u64{address} + bytes > p.end) break;
        out.rare_to_set().export_reads.push_back({slot, address, 0, bytes, p.serial});
        return true;
    }
    for (const auto &p : pending) {
        if (!p.exported) continue;
        const u32 b = std::max(address, p.begin), e = static_cast<u32>(std::min<u64>(u64{address} + bytes, p.end));
        if (b < e) out.rare_to_set().export_reads.push_back({slot, b, b - address, e - b, p.serial});
    }
    return true;
}

// Pages of pending kept resolves there the CPU has taken back: RAM's, among the copy's.
bool partly_taken(u32 address, u32 bytes) {
    if (!kept_bitmap || !pending_covers(address, u64{address} + bytes)) return false;
    const auto &all = slims();
    const pending_list::answer &here = unsettled_list->about(address, bytes);
    // The entries reaching in (the answer's, or all where it lists only some), each's pages asked of the bits now.
    const u32 n = here.over_more ? static_cast<u32>(all.size()) : here.over_n;
    for (u32 k = 0; k < n; ++k)
        if (const auto &p = all[here.over_more ? k : here.over[k]]; p.kept && u64{address} < p.end && u64{address} + bytes > p.begin) {
            const u64 b = std::max<u64>(address, p.begin) >> 12, e = (std::min<u64>(u64{address} + bytes, p.end) - 1) >> 12;
            for (u64 page = b; page <= e;) {
                const u64 left = std::min<u64>(64 - (page & 63), e - page + 1), all = left == 64 ? ~u64{0} : (u64{1} << left) - 1;
                if (((kept_bitmap[page >> 6].load(std::memory_order_acquire) >> (page & 63)) & all) != all) return true;
                page += left;
            }
        }
    return false;
}

// The parts of a texture's range whose newest bytes are kept resolves', in order and apart: their pages the CPU has not taken
// back. False where one there is not kept (its bytes come to RAM by themselves).
bool gather_parts(u32 address, u32 bytes, std::vector<std::pair<u32, u32>> &parts) {
    parts.clear();
    if (!kept_bitmap || !resolves_kept) return false;
    const auto &all = slims();
    const pending_list::answer &here = unsettled_list->about(address, bytes);
    const u32 n = here.over_more ? static_cast<u32>(all.size()) : here.over_n;
    const u64 end = u64{address} + bytes;
    for (u32 k = 0; k < n; ++k) {
        const auto &p = all[here.over_more ? k : here.over[k]];
        if (address >= p.end || end <= p.begin) continue;
        if (!p.kept || !p.gpu || !p.region) return false;
        const u64 from = std::max<u64>(address, p.begin), to = std::min<u64>(end, p.end);
        for (u64 at = from; at < to;) {
            const u64 page = at >> 12, next = std::min<u64>(to, (page + 1) << 12);
            if ((kept_bitmap[page >> 6].load(std::memory_order_acquire) >> (page & 63)) & 1) {
                if (!parts.empty() && parts.back().second == at) parts.back().second = static_cast<u32>(next);
                else parts.emplace_back(static_cast<u32>(at), static_cast<u32>(next));
            }
            at = next;
        }
    }
    std::ranges::sort(parts);
    size_t held = 0;
    for (size_t i = 1; i < parts.size(); ++i)
        if (parts[i].first <= parts[held].second) parts[held].second = std::max(parts[held].second, parts[i].second);
        else parts[++held] = parts[i];
    if (!parts.empty()) parts.resize(held + 1);
    return true;
}

// Whether one of the renderer's copies of kept resolves (one region) holds the newest of every byte there, none of its pages
// taken back by the CPU.
bool in_one_copy(u32 address, u32 bytes) {
    u32 region = 0;
    const auto &pending = slims();
    for (const auto &p : pending)
        if (u64{address} < p.end && u64{address} + bytes > p.begin) {
            if (!p.kept || !p.gpu || !p.region || (region && p.region != region)) return false;
            region = p.region;
        }
    if (!region || partly_taken(address, bytes)) return false;
    u64 lo = ~0ull, hi = 0;
    for (const auto &p : pending)
        if (p.region == region) lo = std::min<u64>(lo, p.begin), hi = std::max<u64>(hi, p.end);
    return lo <= address && u64{address} + bytes <= hi;
}
