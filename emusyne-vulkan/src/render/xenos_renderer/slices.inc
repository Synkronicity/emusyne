// A slice's size, up to the next at which VMA's allocator begins a list of free blocks (a 32nd of a power of two, at the
// most): any block of that list then fits, and the first is taken. With sizes between two, each slice asked for had the
// lists of an arena's leftovers walked, block by block, where none was large enough: a tenth of the render worker's time in
// Far Cry 3 on a Steam Deck. (All of them multiples of 16, so every free block begins at one.)
static VkDeviceSize slice_size(u32 bytes) {
    const u32 step = bytes < 1024 ? 16 : 1u << (std::bit_width(bytes) - 6);
    return (std::max<u32>(bytes, 4) + step - 1) & ~(step - 1);
}

bool xenos_renderer::make_slice(u32 bytes, kept_buffer &k) {
    if (bytes > ARENA_LARGEST) return false;
    VmaVirtualAllocationCreateInfo ai{};
    ai.size = slice_size(bytes);
    ai.alignment = 16;
    for (u32 pass = 0; pass < 2; ++pass) {
        for (u32 a = 0; a < vertex_arenas.size(); ++a) {
            VkDeviceSize offset = 0;
            VmaVirtualAllocation slice{};
            if (vmaVirtualAllocate(vertex_arenas[a].block, &ai, &slice, &offset) != VK_SUCCESS) continue;
            const buffer &arena = vertex_arenas[a].b;
            k.b = {arena.handle, arena.allocation, static_cast<u8 *>(arena.mapped) + offset, bytes, 0, 0};
            k.arena = static_cast<i32>(a);
            k.offset = static_cast<u32>(offset);
            k.slice = slice;
            ++slices_made;
            return true;
        }
        if (pass) break;
        // None has room: another arena.
        vertex_arena arena;
        if (!make_buffer(ARENA_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, arena.b)) return false;
        VmaVirtualBlockCreateInfo bi{};
        bi.size = ARENA_BYTES;
        if (vmaCreateVirtualBlock(&bi, &arena.block) != VK_SUCCESS) {
            free_buffer(arena.b);
            return false;
        }
        vertex_arenas.push_back(arena);
    }
    return false;
}

bool xenos_renderer::slice_in(u32 arena, u32 bytes, u32 &offset, VmaVirtualAllocation &slice) {
    VmaVirtualAllocationCreateInfo ai{};
    ai.size = slice_size(bytes);
    ai.alignment = 16;
    VkDeviceSize at = 0;
    if (vmaVirtualAllocate(vertex_arenas[arena].block, &ai, &slice, &at) != VK_SUCCESS) return false;
    offset = static_cast<u32>(at);
    return true;
}

void xenos_renderer::free_slices(batch_resources &r) {
    for (const auto &[a, slice] : r.slices) vmaVirtualFree(vertex_arenas[a].block, slice);
    r.slices.clear();
}
