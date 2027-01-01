// XBOX360_POISON=n (a debugging aid): every buffer and image the renderer makes or takes from a pool filled with what n gives before
// it is used. What reads one before it is written differs then between n = 1 and n = 2; else fresh memory hides it, zeros here and
// another program's leavings on another driver. Not filled: the
// block-compressed images, which a clear cannot fill, and the draws' arenas after their first use, which hold older draws' data.
static u32 poison_of() {
    static const u32 n = [] {
        const char *v = test_env("XBOX360_POISON");
        const u32 kind = v ? static_cast<u32>(std::strtoul(v, nullptr, 0)) : 0;
        if (kind) std::fprintf(stderr, "[xenos renderer] XBOX360_POISON=%u: fresh buffers and images are filled before use\n", kind);
        return kind;
    }();
    return n;
}

void xenos_renderer::poison(const image &i, u32 levels) {
    if ((i.format >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && i.format <= VK_FORMAT_BC7_SRGB_BLOCK)) return;
    const float v = poison_of() == 1 ? 0.8f : 0.3f;
    const bool depth = i.format == depth_format;
    const VkImageSubresourceRange all{depth ? VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT} : VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT}, 0, levels, 0, 1};
    VkCommandBuffer cb = vk->begin_oneshot();
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = i.handle;
    b.subresourceRange = all;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    if (depth) {
        const VkClearDepthStencilValue value{v, poison_of() == 1 ? 0xa5u : 0x5au};
        vkCmdClearDepthStencilImage(cb, i.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &all);
    } else {
        const VkClearColorValue value{{v, 1.0f - v, v * 0.5f, 1.0f}};
        vkCmdClearColorImage(cb, i.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &all);
    }
    end_oneshot(cb);
}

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

// Something could not be made: said, with what the device holds, and the pools' idle buffers and images freed for another try.
// False where none were held.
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

bool xenos_renderer::storable(VkFormat format, u32 &image_format) {
    switch (format) {
        case TARGET_FORMAT: image_format = 0; break;
        case VK_FORMAT_R32_SFLOAT: image_format = 1; break;
        case VK_FORMAT_R32G32_SFLOAT: image_format = 2; break;
        case VK_FORMAT_R32G32B32A32_SFLOAT: image_format = 3; break;
        case VK_FORMAT_R16G16_SFLOAT: image_format = 4; break;
        case VK_FORMAT_R16G16B16A16_SFLOAT: image_format = 5; break;
        case VK_FORMAT_R16G16B16A16_UNORM: image_format = 6; break;
        case PACKED10_FORMAT: image_format = 7; break;
        case VK_FORMAT_R16G16B16A16_SNORM: image_format = 8; break;
        case VK_FORMAT_R8G8B8A8_SNORM: image_format = 9; break;
        default: return false;
    }
    static std::map<VkFormat, bool> known;
    const auto [it, fresh] = known.try_emplace(format, false);
    if (fresh) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(vk->phys, format, &fp);
        it->second = fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
    }
    return it->second;
}

// The format of whole numbers that has a float format's bits, or none.
static VkFormat words_format(VkFormat f) {
    return f == VK_FORMAT_R32_SFLOAT || f == VK_FORMAT_R16G16_SFLOAT ? VK_FORMAT_R32_UINT
           : f == VK_FORMAT_R32G32_SFLOAT || f == VK_FORMAT_R16G16B16A16_SFLOAT ? VK_FORMAT_R32G32_UINT : VK_FORMAT_UNDEFINED;
}

bool xenos_renderer::make_image(u32 width, u32 height, VkFormat format, VkSampleCountFlagBits samples, VkImageUsageFlags usage,
                                image &out, u32 levels) {
    if (const auto pool = image_pool.find({width, height, format, samples, usage, levels}); pool != image_pool.end() && !pool->second.empty()) {
        out = pool->second.back();
        pool->second.pop_back();
        pooled_bytes -= out.bytes();
        ++images_reused;
        if (poison_of()) poison(out, levels);
        return true;
    }
    ++images_made;
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = format;
    ii.extent = {width, height, 1};
    ii.mipLevels = levels;
    ii.arrayLayers = 1;
    ii.samples = samples;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage | (poison_of() ? VkImageUsageFlags{VK_IMAGE_USAGE_TRANSFER_DST_BIT} : 0);
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    // A 2x depth target drawn with Xenos's sample positions (xenos_2x_places), which its
    // layout changes pass along (target_barrier).
    if (vk->sample_locations_2x && samples == VK_SAMPLE_COUNT_2_BIT && (usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))
        ii.flags |= VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT;
    // A decoded texture of floats is seen as whole numbers too (cached_decode::words).
    const VkFormat seen_as[2] = {format, words_format(format)};
    VkImageFormatListCreateInfo list{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    if (seen_as[1] != VK_FORMAT_UNDEFINED && (usage & VK_IMAGE_USAGE_STORAGE_BIT) && (usage & VK_IMAGE_USAGE_SAMPLED_BIT))
        list.viewFormatCount = 2, list.pViewFormats = seen_as, ii.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, ii.pNext = &list;
    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    if (sampled_memory && !(usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))) aci.pool = sampled_memory;
    VkResult r = vmaCreateImage(vk->allocator, &ii, &aci, &out.handle, &out.allocation, nullptr);
    if (r != VK_SUCCESS && aci.pool) { // (larger than a block, or of a type it has not)
        aci.pool = VK_NULL_HANDLE;
        r = vmaCreateImage(vk->allocator, &ii, &aci, &out.handle, &out.allocation, nullptr);
    }
    if (r != VK_SUCCESS) {
        char what[128];
        std::snprintf(what, sizeof what, "an image of %ux%u, format %d, %d samples, %u levels (usage %x)", width, height, static_cast<int>(format), static_cast<int>(samples), levels, usage);
        if (!make_room(what, r)) return false;
        r = vmaCreateImage(vk->allocator, &ii, &aci, &out.handle, &out.allocation, nullptr);
        if (r != VK_SUCCESS) return out = {}, false;
    }
    out.width = width;
    out.height = height;
    out.format = format;
    out.samples = samples;
    out.usage = usage;
    out.levels = levels;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = out.handle;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {format != depth_format ? VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT}
                                                  : VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT},
                           0, levels, 0, 1};
    if (vkCreateImageView(device, &vi, nullptr, &out.view) != VK_SUCCESS) return false;
    if (usage & VK_IMAGE_USAGE_SAMPLED_BIT) viewed_images[out.view] = {vi};
    if (poison_of()) poison(out, levels);
    return true;
}

void xenos_renderer::destroy_view(VkImageView view) {
    if (const auto found = viewed_images.find(view); found != viewed_images.end()) {
        for (const auto &[order, v] : found->second.ordered) vkDestroyImageView(device, v, nullptr);
        if (!found->second.ordered.empty()) ordered_recent.fill({});
        viewed_images.erase(found);
    }
    vkDestroyImageView(device, view, nullptr);
}

VkImageView xenos_renderer::ordered_view(VkImageView view, u32 order) {
    if (order == ORDER_IDENTITY) return view;
    auto &recent = ordered_recent[(reinterpret_cast<u64>(view) >> 4 ^ reinterpret_cast<u64>(view) >> 12 ^ order) & (ordered_recent.size() - 1)];
    if (recent.of == view && recent.order == order) return recent.view;
    const auto found = viewed_images.find(view);
    if (found == viewed_images.end()) {
        report_unmodelled("xenos renderer", "a texture's view not known where its swizzle is needed: its own components");
        return view;
    }
    viewed &v = found->second;
    const auto have = std::ranges::find_if(v.ordered, [&](const auto &o) { return o.first == order; });
    VkImageView made = have != v.ordered.end() ? have->second : VK_NULL_HANDLE;
    if (!made) {
        VkImageViewCreateInfo vi = v.create;
        const VkComponentSwizzle own[4] = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A};
        const VkComponentSwizzle given[4] = {v.create.components.r, v.create.components.g, v.create.components.b, v.create.components.a};
        VkComponentSwizzle to[4];
        for (u32 i = 0; i < 4; ++i) {
            const u32 sel = (order >> (3 * i)) & 7;
            to[i] = sel > 3 ? (sel == 5 ? VK_COMPONENT_SWIZZLE_ONE : VK_COMPONENT_SWIZZLE_ZERO) : given[sel] == VK_COMPONENT_SWIZZLE_IDENTITY ? own[sel] : given[sel];
        }
        vi.components = {to[0], to[1], to[2], to[3]};
        if (vkCreateImageView(device, &vi, nullptr, &made) != VK_SUCCESS) {
            report_unmodelled("xenos renderer", "a texture's view in its swizzle's order could not be made: its own components");
            return view;
        }
        v.ordered.emplace_back(order, made);
    }
    recent = {view, made, order};
    return made;
}

void xenos_renderer::free_made(batch_resources &made) {
    for (VkImageView v : made.views) destroy_view(v);
    for (VkFramebuffer f : made.framebuffers) vkDestroyFramebuffer(device, f, nullptr);
    for (auto &b : made.buffers) free_buffer(b);
    free_slices(made);
    for (auto &i : made.images) free_image(i);
    made.views.clear();
    made.framebuffers.clear();
    made.buffers.clear();
    made.images.clear();
}

void xenos_renderer::free_image(image &i) {
    if (!i.handle) return;
    const size_t bytes = i.bytes();
    static const bool pool_mips = !(test_env("XBOX360_POOL_MIPS") && test_env("XBOX360_POOL_MIPS")[0] == '0'); // =0 (a test switch): none with mip levels
    if (i.view && i.width && (i.levels == 1 || pool_mips) && pool_room(bytes)) {
        pooled_bytes += bytes;
        i.pooled_at = ++pool_clock, i.pooled_in = batch_number;
        image_pool[{i.width, i.height, i.format, i.samples, i.usage, i.levels}].push_back(i);
    } else {
        if (i.view) destroy_view(i.view);
        vmaDestroyImage(vk->allocator, i.handle, i.allocation);
    }
    i = {};
}

// Threads that turn textures' bytes into the host's texels while the render thread records the batch that draws with them: each
// fills a staging buffer of its own, all of them done before the batch is submitted (finish, which works on them too).
// XBOX360_DECODE_THREADS=n (2 where the host has 8 threads or more, else none: the render thread does them as it comes to them).
struct xenos_renderer::texel_helpers {
    std::mutex lock;
    std::condition_variable work, idle;
    std::deque<std::function<void()>> queue;
    u32 running{};
    bool over{};
    std::vector<std::thread> threads;
    u64 jobs{};
    explicit texel_helpers(u32 n) {
        for (u32 i = 0; i < n; ++i)
            threads.emplace_back([this] {
                std::unique_lock held(lock);
                for (;;) {
                    work.wait(held, [&] { return over || !queue.empty(); });
                    if (over) return;
                    one(held);
                }
            });
    }
    ~texel_helpers() {
        {
            const std::lock_guard held(lock);
            over = true;
        }
        work.notify_all();
        for (auto &t : threads) t.join();
    }
    void one(std::unique_lock<std::mutex> &held) {
        const auto f = std::move(queue.front());
        queue.pop_front();
        ++running;
        held.unlock();
        f();
        held.lock();
        if (!--running && queue.empty()) idle.notify_all();
    }
    void put(std::function<void()> f) {
        if (threads.empty()) return f();
        {
            const std::lock_guard held(lock);
            queue.push_back(std::move(f));
            ++jobs;
        }
        work.notify_one();
    }
    bool busy() {
        const std::lock_guard held(lock);
        return running || !queue.empty();
    }
    void finish() {
        std::unique_lock held(lock);
        while (!queue.empty()) one(held);
        idle.wait(held, [&] { return !running && queue.empty(); });
    }
};

void xenos_renderer::drain_pools() {
    for (auto &[key, pool] : buffer_pool)
        for (auto &b : pool) vmaDestroyBuffer(vk->allocator, b.handle, b.allocation);
    buffer_pool.clear();
    for (auto &[key, pool] : image_pool)
        for (auto &i : pool) {
            if (i.view) destroy_view(i.view);
            vmaDestroyImage(vk->allocator, i.handle, i.allocation);
        }
    image_pool.clear();
    pooled_bytes = 0;
    if (releaser) releaser->finish();
}

bool xenos_renderer::releasing() const { return releaser && releaser->busy(); }

void xenos_renderer::release(std::vector<image> &&images, std::vector<buffer> &&buffers) {
    for (auto &i : images)
        if (i.view) destroy_view(i.view);
    if (!releaser) releaser = std::make_shared<texel_helpers>(1);
    releaser->put([allocator = vk->allocator, images = std::move(images), buffers = std::move(buffers)] {
        for (const auto &i : images) vmaDestroyImage(allocator, i.handle, i.allocation);
        for (const auto &b : buffers) vmaDestroyBuffer(allocator, b.handle, b.allocation);
    });
}

void xenos_renderer::trim_pools() {
    u32 left = POOL_TRIM_MOST;
    std::vector<image> images;
    std::vector<buffer> buffers;
    // (Each pool's longest pooled are its first.)
    const auto trim = [&](auto &pools, auto &out, auto &&bytes) {
        for (auto it = pools.begin(); it != pools.end() && left;) {
            auto &pool = it->second;
            size_t n = 0;
            for (; n < pool.size() && left && pool[n].pooled_in + pool_idle < batch_number; ++n, --left, ++pool_idled)
                pooled_bytes -= bytes(pool[n]), out.push_back(pool[n]);
            pool.erase(pool.begin(), pool.begin() + static_cast<std::ptrdiff_t>(n));
            it = pool.empty() ? pools.erase(it) : std::next(it);
        }
    };
    trim(image_pool, images, [](const image &i) { return i.bytes(); });
    trim(buffer_pool, buffers, [](const buffer &b) { return static_cast<size_t>(b.size); });
    if (!images.empty() || !buffers.empty()) release(std::move(images), std::move(buffers));
}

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

void xenos_renderer::write_now(u32 at, u32 stored) {
    if (!memory || !memory->ram || u64{at} + 4 > memory->ram_size) {
        if (deferred_error.empty()) deferred_error = "xenos renderer: a write after the batches is outside RAM";
        return;
    }
    std::memcpy(memory->ram + at, &stored, 4);
    jsm::g_ram_write_log.note(memory->ram + at, 4);
}

// Guest RAM as one storage buffer (VK_EXT_external_memory_host), for the query blocks the GPU writes.
// Made once (again where the machine's RAM moved, the batches in flight finished first); where it
// cannot be, the CPU's path from the start (never both: the running count is one or the other's).
bool xenos_renderer::import_ram() {
    if (!memory || !memory->ram || !memory->ram_size) return false;
    if (ram_import.buffer && ram_import.base == memory->ram && ram_import.size == memory->ram_size) return true;
    const auto give_up = [&](const char *why) {
        report_unmodelled("xenos renderer", why);
        std::fprintf(stderr, "[xenos renderer] occlusion query blocks: %s; written by the CPU at retirement\n", why);
        ram_import.failed = true;
        counts_on_gpu = false;
        if (zpd_running.handle) {
            // Counted on the GPU till now (every batch done: the re-import's wait): the CPU's
            // from here.
            complete(true);
            vmaInvalidateAllocation(vk->allocator, zpd_running.allocation, 0, VK_WHOLE_SIZE);
            std::memcpy(&zpass_count, zpd_running.mapped, 8);
        }
        return false;
    };
    if (ram_import.failed) return false;
    if (ram_import.buffer) {
        complete(true);
        release_ram_import();
    }
    const VkDeviceSize align = vk->host_pointer_alignment;
    const auto at = reinterpret_cast<uintptr_t>(memory->ram);
    if (!align || at % align || memory->ram_size % align) return give_up("guest RAM not aligned for a host pointer import");
    if (vk->props.limits.maxStorageBufferRange < memory->ram_size) return give_up("guest RAM larger than one storage buffer may be");
    const auto host_pointer_properties =
        reinterpret_cast<PFN_vkGetMemoryHostPointerPropertiesEXT>(vkGetDeviceProcAddr(device, "vkGetMemoryHostPointerPropertiesEXT"));
    if (!host_pointer_properties) return give_up("vkGetMemoryHostPointerPropertiesEXT missing");
    VkMemoryHostPointerPropertiesEXT hp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (host_pointer_properties(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, memory->ram, &hp) != VK_SUCCESS ||
        !hp.memoryTypeBits)
        return give_up("guest RAM's host pointer refused by the device");
    VkExternalMemoryBufferCreateInfo eb{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    eb.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.pNext = &eb;
    bi.size = memory->ram_size;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device, &bi, nullptr, &ram_import.buffer) != VK_SUCCESS) return give_up("guest RAM's buffer could not be made");
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(device, ram_import.buffer, &req);
    const u32 types = hp.memoryTypeBits & req.memoryTypeBits;
    if (!types) {
        release_ram_import();
        return give_up("no memory type for guest RAM's import");
    }
    VkImportMemoryHostPointerInfoEXT imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
    imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    imp.pHostPointer = memory->ram;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.pNext = &imp;
    ai.allocationSize = memory->ram_size;
    ai.memoryTypeIndex = static_cast<u32>(std::countr_zero(types));
    if (vkAllocateMemory(device, &ai, nullptr, &ram_import.memory) != VK_SUCCESS ||
        vkBindBufferMemory(device, ram_import.buffer, ram_import.memory, 0) != VK_SUCCESS) {
        release_ram_import();
        return give_up("guest RAM could not be imported");
    }
    if (!zpd_running.handle) {
        if (!make_buffer(ZPD_RUNNING_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, zpd_running)) {
            release_ram_import();
            return give_up("the running count's buffer could not be made");
        }
        std::memset(zpd_running.mapped, 0, ZPD_RUNNING_BYTES);
        vmaFlushAllocation(vk->allocator, zpd_running.allocation, 0, VK_WHOLE_SIZE);
    }
    ram_import.base = memory->ram;
    ram_import.size = memory->ram_size;
    std::fprintf(stderr, "[xenos renderer] occlusion query blocks written by the GPU: guest RAM imported (%llu MB)\n",
                 static_cast<unsigned long long>(memory->ram_size >> 20));
    return true;
}

void xenos_renderer::release_ram_import() {
    if (ram_import.buffer) vkDestroyBuffer(device, ram_import.buffer, nullptr);
    if (ram_import.memory) vkFreeMemory(device, ram_import.memory, nullptr);
    ram_import.buffer = {};
    ram_import.memory = {};
    ram_import.base = nullptr;
    ram_import.size = 0;
}
