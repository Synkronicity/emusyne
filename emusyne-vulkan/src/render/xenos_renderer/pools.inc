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
