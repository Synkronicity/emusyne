void xenos_renderer::trim_textures() {
    // Between batches: those unused for TEXTURE_IDLE batches, then the least recently used while
    // over the limit; never one a batch in flight may read.
    if (batch_number % 64 == 0)
        for (auto it = texture_cache.begin(); it != texture_cache.end();) {
            if (it->second.used + TEXTURE_IDLE + in_flight_most < batch_number) {
                texture_cache_bytes -= it->second.bytes;
                free_image(it->second.img);
                it = texture_cache.erase(it);
            } else {
                ++it;
            }
        }
    while (texture_cache_bytes > TEXTURE_CACHE_LIMIT) {
        auto oldest = texture_cache.begin();
        for (auto it = texture_cache.begin(); it != texture_cache.end(); ++it)
            if (it->second.used < oldest->second.used) oldest = it;
        if (oldest == texture_cache.end() || oldest->second.used + in_flight_most >= batch_number) break;
        texture_cache_bytes -= oldest->second.bytes;
        free_image(oldest->second.img);
        texture_cache.erase(oldest);
    }
}
