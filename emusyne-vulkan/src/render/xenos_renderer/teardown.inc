namespace {
void print_phase_times();
}

void xenos_renderer::teardown() {
    if (general_asked || general_draws)
        std::fprintf(stderr, "[xenos] general variants of long pixel programs: %llu asked for, %llu draws with one (or with their own less early tests) while "
                             "their own was built, %llu waits for one, %.1f ms in all\n", static_cast<unsigned long long>(general_asked),
                     static_cast<unsigned long long>(general_draws), static_cast<unsigned long long>(general_waits), general_waits_ns / 1e6);
    if (stand_in_opening || stand_in_asked)
        std::fprintf(stderr, "[xenos renderer] general variants of the other programs, as halves (stands_in): %llu halves queued as the pack opened, %llu pairs asked for at their second "
                             "variant, %llu draws with one\n", static_cast<unsigned long long>(stand_in_opening), static_cast<unsigned long long>(stand_in_asked),
                     static_cast<unsigned long long>(stand_in_draws));
    if (open_draws)
        std::fprintf(stderr, "[xenos renderer] open variants, one a program with its state set at the draw: %llu halves queued as the pack opened, %llu draws with one, "
                             "%llu of them with their vertices interpreted, %llu without a pixel stage\n",
                     static_cast<unsigned long long>(stand_in_opening), static_cast<unsigned long long>(open_draws), static_cast<unsigned long long>(mixed_draws),
                     static_cast<unsigned long long>(stageless_draws));
    print_early();
    if (!device) return;
    submit_stop();
    complete(true);
    if (!vk->device_lost.load(std::memory_order_relaxed)) vkDeviceWaitIdle(device); // (lost: it need not return)
    print_phase_times(); // the last jobs' (a replay's few)
    if (kept_released)
        std::fprintf(stderr, "[xenos renderer] resolves kept on the GPU: %llu copies put into RAM when reached, %.1f MB\n",
                     static_cast<unsigned long long>(kept_released), kept_bytes_released / 1048576.0);
    if (zpd_marks_early)
        std::fprintf(stderr, "[xenos renderer] occlusion query blocks: %llu memory writes into them made before the GPU wrote them\n",
                     static_cast<unsigned long long>(zpd_marks_early));
    if (images_made)
        std::fprintf(stderr, "[xenos renderer] images: %llu made, %llu taken from the pool again\n", static_cast<unsigned long long>(images_made),
                     static_cast<unsigned long long>(images_reused));
    if (flat_draws || stencil_fills || depth_fills)
        std::fprintf(stderr, "[xenos renderer] clears not drawn, their tiles filled: %llu; targets cleared to such tiles: %llu whole, %llu in part; stencils cleared where they lie: %llu, depths: %llu; of all these %llu while an occlusion query counted, their samples added\n",
                     static_cast<unsigned long long>(flat_draws), static_cast<unsigned long long>(fill_clears_whole), static_cast<unsigned long long>(fill_clears),
                     static_cast<unsigned long long>(stencil_fills), static_cast<unsigned long long>(depth_fills), static_cast<unsigned long long>(fills_counted));
    for (u32 k = 0; k < 8; ++k)
        if (fills_checked[k] || fills_wrong[k])
            std::fprintf(stderr, "[xenos zpd] clears drawn to check their counts, %ux MSAA%s: %llu as known, %llu not\n", (k & 3) == 0 ? 1u : (k & 3) == 1 ? 2u : 4u,
                         k & 4 ? ", cut by the scissor" : "", static_cast<unsigned long long>(fills_checked[k]), static_cast<unsigned long long>(fills_wrong[k]));
    if (kept_made || kept_gathered)
        std::fprintf(stderr, "[xenos renderer] kept vertex buffers: %llu made, %zu held at the end; draws bound to one as it is %llu, "
                             "gathered into their own %llu; a kept buffer missing %llu times\n",
                     static_cast<unsigned long long>(kept_made), kept_buffers.size(), static_cast<unsigned long long>(kept_binds),
                     static_cast<unsigned long long>(kept_gathered), static_cast<unsigned long long>(kept_missing));
    if (slices_made)
        std::fprintf(stderr, "[xenos renderer] vertex arenas: %zu of %llu MB; kept vertex buffers made as slices of them %llu, %llu put into one more; "
                             "draws over several buffers bound to one arena %llu\n", vertex_arenas.size(),
                     static_cast<unsigned long long>(ARENA_BYTES >> 20), static_cast<unsigned long long>(slices_made), static_cast<unsigned long long>(kept_again),
                     static_cast<unsigned long long>(kept_spread));
    if (draw_sets_made)
        std::fprintf(stderr, "[xenos renderer] draws' sets (vertices, constants): %llu made, %llu draws bound one an earlier draw made\n",
                     static_cast<unsigned long long>(draw_sets_made), static_cast<unsigned long long>(draw_sets_reused));
    if (host_barriers_left)
        std::fprintf(stderr, "[xenos renderer] barriers to the host stage left out (this driver's work for one a walk of every resource, changing nothing): %llu\n",
                     static_cast<unsigned long long>(host_barriers_left));
    if (dest_left_in_place || dest_left_read)
        std::fprintf(stderr, "[xenos renderer] resolves whose destination's old bytes were left to the copy they carry on: %llu written in place, "
                             "%llu into a new copy (read from RAM)\n",
                     static_cast<unsigned long long>(dest_left_in_place), static_cast<unsigned long long>(dest_left_read));
    if (index_made)
        std::fprintf(stderr, "[xenos renderer] kept index buffers: %llu made, %zu held at the end; draws bound to one %llu; one missing %llu times\n",
                     static_cast<unsigned long long>(index_made), kept_index_buffers.size(), static_cast<unsigned long long>(index_binds),
                     static_cast<unsigned long long>(index_missing));
    close_pack();
    destroy_displays();
    // (A target grown while the next batch was planned is with the batch before it (recording_made), and where that one had retired
    // already it waits for the slot's next.)
    for (in_flight &slot : slots) free_made(slot.made);
    for (auto &[key, f] : framebuffers) vkDestroyFramebuffer(device, f, nullptr);
    framebuffers.clear();
    for (auto &[key, t] : targets) free_image(t.img);
    targets.clear();
    for (auto &[image, view] : stencil_views) vkDestroyImageView(device, view, nullptr);
    stencil_views.clear();
    for (auto &[key, t] : texture_cache) free_image(t.img);
    texture_cache.clear();
    if (decode_cache_made)
        std::fprintf(stderr, "[xenos renderer] decodes from resolves' GPU copies kept across batches: %llu made, %llu used again, %llu brought up to date in part\n",
                     static_cast<unsigned long long>(decode_cache_made), static_cast<unsigned long long>(decode_cache_hits), static_cast<unsigned long long>(decode_cache_parts));
    for (auto &[key, d] : decode_cache) {
        if (d.words) destroy_view(d.words);
        free_image(d.img);
    }
    decode_cache.clear();
    decode_cache_bytes = 0;
    kept_buffers.each([&](kept_buffer &k) {
        if (k.arena < 0) free_buffer(k.b);
    });
    kept_buffers.clear();
    for (auto &a : vertex_arenas) {
        vmaClearVirtualBlock(a.block);
        vmaDestroyVirtualBlock(a.block);
        free_buffer(a.b);
    }
    vertex_arenas.clear();
    kept_index_buffers.each([&](kept_buffer &k) { free_buffer(k.b); });
    kept_index_buffers.clear();
    if (links_cropped || links_reversed)
        std::fprintf(stderr, "[xenos renderer] linked textures cut from their pictures %llu, their components reversed %llu\n",
                     static_cast<unsigned long long>(links_cropped), static_cast<unsigned long long>(links_reversed));
    for (auto &[key, p] : pictures) {
        if (p.swapped) destroy_view(p.swapped);
        for (VkImageView v : p.reversed)
            if (v) destroy_view(v);
        free_image(p.img);
    }
    pictures.clear();
    for (auto &p : parked_pictures) {
        if (p.swapped) destroy_view(p.swapped);
        for (VkImageView v : p.reversed)
            if (v) destroy_view(v);
        free_image(p.img);
    }
    parked_pictures.clear();
    texture_cache_bytes = 0;
    edram_owner.fill(0);
    edram_owed.fill(0);
    edram_owed_tiles = 0;
    owed_rects.clear();
    view_dests.clear();
    ++edram_generation;
    for (auto &[key, p] : pipelines) vkDestroyPipeline(device, p, nullptr);
    for (auto &[key, one] : linked)
        if (!one.open) vkDestroyPipeline(device, one.p, nullptr);
    for (auto &[key, p] : small_parts) vkDestroyPipeline(device, p, nullptr);
    for (const VkPipeline half : own_halves) vkDestroyPipeline(device, half, nullptr);
    own_halves.clear();
    linked.clear(), stand_ins.clear();
    small_parts.clear();
    pipelines.clear();
    for (auto &[key, m] : modules) vkDestroyShaderModule(device, m, nullptr);
    modules.clear();
    for (auto &[key, s] : samplers) vkDestroySampler(device, s, nullptr);
    samplers.clear(), samplers_recent.fill({});
    free_buffer(quads_in_order), quads_in_order = {}, quads_in_order_count = 0;
    free_image(dummy_texture);
    free_buffer(dummy_vertices);
    if (take_counts[0] + take_counts[1] + take_counts[2] + take_counts[3])
        std::fprintf(stderr, "[xenos renderer] pages taken back alone %llu; not: newest resolve not recorded yet %llu, its encode put off %llu, in flight %llu\n",
                     static_cast<unsigned long long>(take_counts[0]), static_cast<unsigned long long>(take_counts[1]),
                     static_cast<unsigned long long>(take_counts[2]), static_cast<unsigned long long>(take_counts[3]));
    if (tiles_written_over)
        std::fprintf(stderr, "[xenos renderer] EDRAM tiles not carried over to a target whose draw or clear writes them whole: %llu\n", static_cast<unsigned long long>(tiles_written_over));
    if (strips_joined || strips_alone || strips_unplaced)
        std::fprintf(stderr, "[xenos renderer] strips' resolves into their surface's picture alone: %llu; into one of their own and copied on: %llu; with no picture there: %llu\n",
                     static_cast<unsigned long long>(strips_alone), static_cast<unsigned long long>(strips_joined), static_cast<unsigned long long>(strips_unplaced));
    if (textures_by_resolve || textures_by_resolve_left || textures_twice)
        std::fprintf(stderr, "[xenos renderer] textures written by the resolve of their bytes: %llu (the bytes of %llu put off, read back from the texture where asked for); "
                             "decoded after it all the same %llu; resolves with more than one texture there %llu\n",
                     static_cast<unsigned long long>(textures_by_resolve), static_cast<unsigned long long>(textures_by_resolve_put_off),
                     static_cast<unsigned long long>(textures_by_resolve_left), static_cast<unsigned long long>(textures_twice));
    if (checked_texels)
        std::fprintf(stderr, "[xenos renderer] textures written by a resolve held against the usual way: %llu texels, %llu differ; their bytes made back: %llu words, %llu differ\n",
                     static_cast<unsigned long long>(checked_texels), static_cast<unsigned long long>(checked_texels_wrong), static_cast<unsigned long long>(checked_words),
                     static_cast<unsigned long long>(checked_words_wrong));
    if (resolves_dead)
        std::fprintf(stderr, "[xenos renderer] resolves not converted, the next one writing all their bytes: %llu\n", static_cast<unsigned long long>(resolves_dead));
    if (view_pictures_made || view_pictures_same)
        std::fprintf(stderr, "[xenos renderer] views' pictures made from their owners: %llu (%llu more held the pixels already)\n",
                     static_cast<unsigned long long>(view_pictures_made), static_cast<unsigned long long>(view_pictures_same));
    if (encodes_deferred || encodes_pictured_now)
        std::fprintf(stderr, "[xenos renderer] kept resolves' encodes put off %llu (%llu of them reading the destination's picture): run when read %llu, "
                             "dropped unread %llu, cut by pages %llu; %llu more made at once from the picture\n",
                     static_cast<unsigned long long>(encodes_deferred), static_cast<unsigned long long>(encodes_pictured),
                     static_cast<unsigned long long>(encodes_flushed), static_cast<unsigned long long>(encodes_dropped), static_cast<unsigned long long>(encodes_cut),
                     static_cast<unsigned long long>(encodes_pictured_now));
    if (owed_marked)
        std::fprintf(stderr, "[xenos renderer] views' trips owed (their owners' images hold more than EDRAM's words): %llu resolves left one; made %llu (%llu carried into "
                             "the surface then, the rest held there); tiles written whole first %llu; resolves not taken as views for a tile owed %llu, that read them through the words %llu\n",
                     static_cast<unsigned long long>(owed_marked), static_cast<unsigned long long>(owed_settled), static_cast<unsigned long long>(owed_carried),
                     static_cast<unsigned long long>(owed_written_over), static_cast<unsigned long long>(owed_not_viewed), static_cast<unsigned long long>(views_rounded));
    if (views_through + views_pictured + views_copied + views_mirrored)
        std::fprintf(stderr, "[xenos renderer] resolves read through another target's view: %llu straight from the owner, %llu by a picture written from it, %llu copied into "
                             "the surface (the tiles left the owner's), %llu held by the surface already\n",
                     static_cast<unsigned long long>(views_through), static_cast<unsigned long long>(views_pictured), static_cast<unsigned long long>(views_copied),
                     static_cast<unsigned long long>(views_mirrored));
    if (links_bound)
        std::fprintf(stderr, "[xenos renderer] draws' textures bound to resolves' pictures: %llu (%llu to a 32-bit float one, %llu to a depth resolve's, "
                             "%llu read at 16 bits a component); depth resolves whose conversion wrote their picture too: %llu\n",
                     static_cast<unsigned long long>(links_bound), static_cast<unsigned long long>(links_bound_float),
                     static_cast<unsigned long long>(links_bound_depth), static_cast<unsigned long long>(links_bound_as16),
                     static_cast<unsigned long long>(depth_pictures_written));
    for (auto &[base, m] : memories) {
        for (auto &e : m.pending) free_buffer(e.pixels), free_buffer(e.stencil);
        free_buffer(m.bytes);
    }
    memories.clear();
    {
        const std::lock_guard held(kept_lock);
        kept_copies.clear();
        finished_submission = 0;
    }
    drain_pools();
    releaser.reset();
    if (sampled_memory) vmaDestroyPool(vk->allocator, std::exchange(sampled_memory, VK_NULL_HANDLE)); // (its images are all gone)
    if (idle_fence) vkDestroyFence(device, idle_fence, nullptr), idle_fence = VK_NULL_HANDLE;
    for (VkFence &f : part_fences)
        if (f) vkDestroyFence(device, f, nullptr), f = VK_NULL_HANDLE;
    part_fence_used = {};
    for (auto &slot : slots) {
        if (slot.fence) fences->let_go(slot.fence), vkDestroyFence(device, slot.fence, nullptr);
        if (slot.cb) vkFreeCommandBuffers(device, batch_pool, 1, &slot.cb);
        if (slot.more[0]) vkFreeCommandBuffers(device, batch_pool, in_flight::MORE, slot.more.data());
        if (slot.pool) vkDestroyDescriptorPool(device, slot.pool, nullptr);
        if (slot.queries) vkDestroyQueryPool(device, slot.queries, nullptr);
        if (slot.samples) vkDestroyQueryPool(device, slot.samples, nullptr);
        slot = {};
    }
    if (batch_pool) vkDestroyCommandPool(device, batch_pool, nullptr);
    batch_pool = VK_NULL_HANDLE;
    next_slot = 0;
    submissions = completed = 0;
    for (auto &[key, p] : passes)
        if (p) vkDestroyRenderPass(device, p, nullptr);
    passes.clear();
    for (auto &[key, p] : colour_passes)
        if (p) vkDestroyRenderPass(device, p, nullptr);
    colour_passes.clear();
    for (auto &[key, p] : clearing_passes) vkDestroyRenderPass(device, p, nullptr);
    clearing_passes.clear();
    for (auto &[key, p] : copy_pipelines)
        if (p) vkDestroyPipeline(device, p, nullptr);
    copy_pipelines.clear();
    for (VkShaderModule &m : copy_modules)
        if (m) vkDestroyShaderModule(device, std::exchange(m, VK_NULL_HANDLE), nullptr);
    if (copy_layout) vkDestroyPipelineLayout(device, std::exchange(copy_layout, VK_NULL_HANDLE), nullptr);
    if (copy_set_layout) vkDestroyDescriptorSetLayout(device, std::exchange(copy_set_layout, VK_NULL_HANDLE), nullptr);
    blend_support.clear();
    interp_teardown();
    if (layout) vkDestroyPipelineLayout(device, layout, nullptr);
    if (set_layout) vkDestroyDescriptorSetLayout(device, set_layout, nullptr);
    if (texture_set_layout) vkDestroyDescriptorSetLayout(device, texture_set_layout, nullptr);
    layout = {};
    set_layout = texture_set_layout = {};
    release_ram_import();
    if (zpd_running.handle) {
        vmaInvalidateAllocation(vk->allocator, zpd_running.allocation, 0, VK_WHOLE_SIZE);
        std::array<u32, 4 + ZPD_CASES * ZPD_CASE_WORDS> r;
        std::memcpy(r.data(), zpd_running.mapped, sizeof r);
        for (u32 n = 0; n < std::min(r[2], ZPD_CASES); ++n) {
            const u32 *c = &r[4 + n * ZPD_CASE_WORDS];
            say_left_out(c[0], c + 1, c + 9, false);
        }
        zpd_left_out += r[2], zpd_left_zero += r[3];
        free_buffer(zpd_running);
    }
    if (zpd_early_again)
        std::fprintf(stderr, "[xenos renderer] occlusion queries ended in a block whose last result was still to come: %llu, the block changed by the game before "
                             "theirs in %llu\n",
                     static_cast<unsigned long long>(zpd_early_again), static_cast<unsigned long long>(zpd_early_changed));
    zpd_early_again = zpd_early_changed = 0;
    zpd_reuse.reset();
    if (rounded_draws)
        std::fprintf(stderr, "[xenos renderer] draws whose depth was rounded as EDRAM's words are: %llu\n", static_cast<unsigned long long>(rounded_draws));
    rounded_draws = 0;
    if (zpd_left_out)
        std::fprintf(stderr, "[xenos renderer] occlusion results not written, their blocks changed since the event: %llu, %llu of them all zero\n",
                     static_cast<unsigned long long>(zpd_left_out), static_cast<unsigned long long>(zpd_left_zero));
    if (zpd_overtaken)
        std::fprintf(stderr, "[xenos renderer] occlusion results the game wrote over as they were put there, its words left: %llu\n",
                     static_cast<unsigned long long>(zpd_overtaken));
    zpd_overtaken = 0;
    zpd_left_out = zpd_left_zero = 0;
    drain_pools(); // (those two: the pools were emptied before them)
    if (zpd_pipeline) vkDestroyPipeline(device, zpd_pipeline, nullptr), zpd_pipeline = {};
    if (lay_pipeline) vkDestroyPipeline(device, lay_pipeline, nullptr), lay_pipeline = {};
    if (lay_layout) vkDestroyPipelineLayout(device, lay_layout, nullptr), lay_layout = {};
    if (lay_set_layout) vkDestroyDescriptorSetLayout(device, lay_set_layout, nullptr), lay_set_layout = {};
    if (zpd_layout) vkDestroyPipelineLayout(device, zpd_layout, nullptr), zpd_layout = {};
    if (zpd_set_layout) vkDestroyDescriptorSetLayout(device, zpd_set_layout, nullptr), zpd_set_layout = {};
    for (auto &[hash, p] : export_pipelines)
        if (p) vkDestroyPipeline(device, p, nullptr);
    export_pipelines.clear();
    for (auto &o : export_outputs) free_buffer(o.data);
    export_outputs.clear();
    if (kept_dropped) std::fprintf(stderr, "[xenos renderer] kept copies let go unread, nothing waited for: %llu\n", static_cast<unsigned long long>(kept_dropped));
    if (export_copies || export_constants)
        std::fprintf(stderr, "[xenos renderer] memory exports' results read on the GPU before they were in RAM: %llu as vertices, %llu as a draw's constants%s\n", static_cast<unsigned long long>(export_copies),
                     static_cast<unsigned long long>(export_constants),
                     export_copies_lacking ? " (some not held: RAM's older bytes read)" : "");
    if (export_checks[0])
        std::fprintf(stderr, "[xenos renderer] XBOX360_EXPORT_VERIFY: %llu memory exports compared with the CPU's, %llu differed (%llu bytes)\n",
                     static_cast<unsigned long long>(export_checks[0]), static_cast<unsigned long long>(export_checks[1]),
                     static_cast<unsigned long long>(export_checks[2]));
    for (VkPipeline &p : view_picture_pipelines)
        if (p) vkDestroyPipeline(device, p, nullptr), p = {};
    for (VkPipeline &p : resolve_direct_pipelines)
        if (p) vkDestroyPipeline(device, p, nullptr), p = VK_NULL_HANDLE;
    for (VkPipeline *p : {&resolve_picture_pipelines[0], &resolve_picture_pipelines[1], &resolve_buffers_picture_pipeline})
        if (*p) vkDestroyPipeline(device, *p, nullptr), *p = {};
    for (const std::span<VkPipeline> list : {std::span<VkPipeline>(resolve_texture_pipelines), std::span<VkPipeline>(depth_texture_pipelines)})
        for (VkPipeline &p : list)
            if (p) vkDestroyPipeline(device, p, nullptr), p = VK_NULL_HANDLE;
    if (words_pipeline) vkDestroyPipeline(device, words_pipeline, nullptr), words_pipeline = VK_NULL_HANDLE;
    for (VkPipelineLayout *l : {&resolve_texture_layout, &depth_texture_layout})
        if (*l) vkDestroyPipelineLayout(device, *l, nullptr), *l = VK_NULL_HANDLE;
    for (VkDescriptorSetLayout *l : {&resolve_texture_set_layout, &depth_texture_set_layout})
        if (*l) vkDestroyDescriptorSetLayout(device, *l, nullptr), *l = VK_NULL_HANDLE;
    for (VkPipelineLayout *l : {&resolve_picture_layout, &resolve_buffers_picture_layout})
        if (*l) vkDestroyPipelineLayout(device, *l, nullptr), *l = {};
    for (VkDescriptorSetLayout *l : {&resolve_picture_set_layout, &resolve_buffers_picture_set_layout})
        if (*l) vkDestroyDescriptorSetLayout(device, *l, nullptr), *l = {};
    for (VkPipeline *p : {&resolve_pipeline, &untile_direct_pipeline, &untile_pipeline, &depth_sample_pipeline, &colour_sample_pipeline})
        if (*p) vkDestroyPipeline(device, *p, nullptr), *p = {};
    for (VkPipelineLayout *l : {&view_picture_layout, &resolve_direct_layout, &untile_direct_layout, &resolve_layout, &untile_layout, &depth_sample_layout, &colour_sample_layout, &export_layout})
        if (*l) vkDestroyPipelineLayout(device, *l, nullptr), *l = {};
    for (VkDescriptorSetLayout *l : {&view_picture_set_layout, &resolve_direct_set_layout, &untile_direct_set_layout, &resolve_set_layout, &untile_set_layout, &depth_sample_set_layout, &colour_sample_set_layout, &export_set_layout, &export_texture_set_layout})
        if (*l) vkDestroyDescriptorSetLayout(device, *l, nullptr), *l = {};
    device = {};
}
