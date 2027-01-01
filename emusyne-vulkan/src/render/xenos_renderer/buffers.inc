// The use of a buffer the host writes once, in order, and never reads (the draws' constants): memory it writes through its
// write-combining buffers where there is such. In cached memory each line is first read, to be written over: writing them had
// been 10 % of the host threads' time in Far Cry 3 on a Steam Deck, 8 % so. Nothing may read one back: such reads are very
// slow. (A use no other buffer has: the pool keeps them apart by it.)
static constexpr VkBufferUsageFlags WRITTEN_ONCE = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;

bool xenos_renderer::make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, buffer &out) {
    if (!make_buffer_as_it_is(size, usage, out)) return false;
    if (poison_of()) {
        std::memset(out.mapped, poison_of() == 1 ? 0xa5 : 0x3c, static_cast<size_t>(out.size));
        vmaFlushAllocation(vk->allocator, out.allocation, 0, VK_WHOLE_SIZE);
    }
    return true;
}
bool xenos_renderer::make_buffer_as_it_is(VkDeviceSize size, VkBufferUsageFlags usage, buffer &out) {
    // A size class: the next power of two from 4 KB.
    VkDeviceSize cls = 4096;
    while (cls < size) cls <<= 1;
    if (pool_log && !((pool_counts[0] + pool_counts[1]) % 20000) && pool_counts[1])
        std::fprintf(stderr, "[xenos renderer] pools: buffers reused %llu, made %llu, pooled %llu, destroyed %llu, "
                             "evicted %llu; %zu MB pooled\n",
                     static_cast<unsigned long long>(pool_counts[0]), static_cast<unsigned long long>(pool_counts[1]),
                     static_cast<unsigned long long>(pool_counts[2]), static_cast<unsigned long long>(pool_counts[3]),
                     static_cast<unsigned long long>(pool_counts[4]), pooled_bytes >> 20);
    if (auto &pool = buffer_pool[{usage, cls}]; !pool.empty()) {
        out = pool.back();
        pool.pop_back();
        pooled_bytes -= static_cast<size_t>(out.size);
        ++pool_counts[0];
        return true;
    }
    ++pool_counts[1];
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = cls;
    bi.usage = usage;
    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags = (usage == WRITTEN_ONCE ? VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT : VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT) | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo info{};
    VkResult r = vmaCreateBuffer(vk->allocator, &bi, &aci, &out.handle, &out.allocation, &info);
    if (r != VK_SUCCESS) {
        char what[96];
        std::snprintf(what, sizeof what, "a buffer of %llu bytes (usage %x)", static_cast<unsigned long long>(cls), usage);
        if (!make_room(what, r)) return false;
        r = vmaCreateBuffer(vk->allocator, &bi, &aci, &out.handle, &out.allocation, &info);
        if (r != VK_SUCCESS) return out = {}, false;
    }
    out.mapped = info.pMappedData;
    out.size = bi.size;
    out.usage = usage;
    return out.mapped != nullptr;
}

void xenos_renderer::say_memory(const char *when) const {
    VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
    vmaGetHeapBudgets(vk->allocator, budgets);
    const VkPhysicalDeviceMemoryProperties *properties = nullptr;
    vmaGetMemoryProperties(vk->allocator, &properties);
    u64 held = 0, blocks = 0, count = 0, block_count = 0;
    for (u32 h = 0; h < properties->memoryHeapCount; ++h)
        held += budgets[h].statistics.allocationBytes, blocks += budgets[h].statistics.blockBytes, count += budgets[h].statistics.allocationCount,
            block_count += budgets[h].statistics.blockCount;
    size_t pooled_images = 0, idle_images = 0, idle_buffers = 0, target_bytes = 0, copies = 0, vertices = 0;
    for (const auto &[key, pool] : image_pool)
        for (const auto &i : pool) pooled_images += i.bytes(), ++idle_images;
    for (const auto &[key, pool] : buffer_pool) idle_buffers += pool.size();
    for (const auto &[key, t] : targets) target_bytes += size_t{t.img.width} * t.img.height * t.img.samples * (t.depth ? 5 : t.img.format == VK_FORMAT_R32G32B32A32_SFLOAT ? 16 : t.img.format == TARGET_FORMAT || t.img.format == PACKED10_FORMAT || t.img.format == VK_FORMAT_R32_SFLOAT ? 4 : 8);
    for (const auto &[base, m] : memories) copies += m.size;
    size_t picture_bytes = 0;
    for (const auto &[at, k] : pictures) picture_bytes += k.img.bytes();
    kept_buffers.each([&](const kept_buffer &k) { vertices += k.bytes; });
    kept_index_buffers.each([&](const kept_buffer &k) { vertices += k.bytes; });
    std::fprintf(stderr, "[xenos memory] %s: the device's %llu MB in %llu allocations (%llu MB of %llu blocks): textures %zu MB (%zu), decodes %llu MB (%zu), "
                         "idle pools %zu MB (%zu images of %zu MB, %zu buffers), resolves' pictures %zu MB (%zu), EDRAM targets %zu MB (%zu), resolves' copies %zu MB (%zu), vertices and indices %zu MB; "
                         "pipelines %zu, shaders %zu\n",
                 when, static_cast<unsigned long long>(held >> 20), static_cast<unsigned long long>(count), static_cast<unsigned long long>(blocks >> 20),
                 static_cast<unsigned long long>(block_count),
                 texture_cache_bytes >> 20, texture_cache.size(), static_cast<unsigned long long>(decode_cache_bytes >> 20), decode_cache.size(), pooled_bytes >> 20,
                 idle_images, pooled_images >> 20, idle_buffers, picture_bytes >> 20, pictures.size(), target_bytes >> 20, targets.size(), copies >> 20, memories.size(), vertices >> 20, pipelines.size(), modules.size());
}

// Something could not be made: said, with what the device holds, and the pools' idle buffers and images freed for another try.
// False where none were held.
// A query's result left out: its block at the event and as it was found.
static void say_left_out(u32 at, const u32 *was, const u32 *now, bool earlier) {
    std::fprintf(stderr, "[xenos zpd] block %08x not written:", at);
    for (u32 n = 0; n < 8; ++n) std::fprintf(stderr, " %08x", std::byteswap(was[n]));
    std::fprintf(stderr, " at the event,");
    for (u32 n = 0; n < 8; ++n) std::fprintf(stderr, " %08x", std::byteswap(now[n]));
    std::fprintf(stderr, " now%s\n", earlier ? "; another result for it was still to come at the event" : "");
}
// X::texture_bc's, by its number.
static constexpr VkFormat BLOCK_FORMATS[6] = {VK_FORMAT_UNDEFINED,       VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC2_UNORM_BLOCK,
                                              VK_FORMAT_BC3_UNORM_BLOCK, VK_FORMAT_BC4_UNORM_BLOCK,      VK_FORMAT_BC5_UNORM_BLOCK};

bool xenos_renderer::make_room(const char *what, VkResult r) {
    const size_t pooled = pooled_bytes;
    if (rooms_made++ < 40) {
        VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
        vmaGetHeapBudgets(vk->allocator, budgets);
        const VkPhysicalDeviceMemoryProperties *properties = nullptr;
        vmaGetMemoryProperties(vk->allocator, &properties);
        std::string heaps;
        char text[160];
        for (u32 h = 0; h < properties->memoryHeapCount; ++h)
            std::snprintf(text, sizeof text, " heap %u: %llu MB in %u allocations, %llu MB of blocks, budget %llu;", h,
                          static_cast<unsigned long long>(budgets[h].statistics.allocationBytes >> 20), budgets[h].statistics.allocationCount,
                          static_cast<unsigned long long>(budgets[h].statistics.blockBytes >> 20), static_cast<unsigned long long>(budgets[h].budget >> 20)),
                heaps += text;
        std::fprintf(stderr, "[xenos renderer] %s could not be made (VkResult %d); the pools' %zu MB freed for another try;%s %zu EDRAM targets, %zu viewed images\n", what,
                     static_cast<int>(r), pooled >> 20, heaps.c_str(), targets.size(), viewed_images.size());
    }
    const bool some = !buffer_pool.empty() || !image_pool.empty() || releasing();
    drain_pools(); // (waits for what is on its way back)
    return some;
}

bool xenos_renderer::pool_room(size_t bytes) {
    if (bytes > pool_limit / 4) return false;
    while (pooled_bytes + bytes > pool_limit) {
        // The pool whose first (longest pooled) entry is oldest gives it up.
        std::vector<buffer> *bs = nullptr;
        std::vector<image> *is = nullptr;
        u64 oldest = ~u64{};
        for (auto &[key, pool] : buffer_pool)
            if (!pool.empty() && pool.front().pooled_at < oldest) oldest = pool.front().pooled_at, bs = &pool;
        for (auto &[key, pool] : image_pool)
            if (!pool.empty() && pool.front().pooled_at < oldest) oldest = pool.front().pooled_at, is = &pool, bs = nullptr;
        if (is) {
            image &i = is->front();
            pooled_bytes -= i.bytes();
            release({i}, {});
            is->erase(is->begin());
        } else if (bs) {
            buffer &b = bs->front();
            pooled_bytes -= static_cast<size_t>(b.size);
            release({}, {b});
            bs->erase(bs->begin());
        } else {
            return false;
        }
        ++pool_counts[4];
    }
    return true;
}

void xenos_renderer::free_buffer(buffer &b) {
    if (!b.handle) return;
    if (b.usage && pool_room(static_cast<size_t>(b.size))) {
        pooled_bytes += static_cast<size_t>(b.size);
        b.pooled_at = ++pool_clock, b.pooled_in = batch_number;
        buffer_pool[{b.usage, b.size}].push_back(b);
        ++pool_counts[2];
    } else {
        vmaDestroyBuffer(vk->allocator, b.handle, b.allocation);
        ++pool_counts[3];
    }
    b = {};
}
