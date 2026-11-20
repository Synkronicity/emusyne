void glide_frontend::reset() {
    std::lock_guard lock(published_mutex);
    stw_hints = 0;
    gamma = 1.0f;
    window_open = false;
    texture.reset();
    building = {};
    published = {};
    published_index = -1;
    published_reading.store(-1, std::memory_order_release);
    published_reading.notify_all();
    sequence = 0;
    presented_sequence = 0;
    published_triangles = 0;
    presented_triangles = 0;
    max_pending_swaps = 0;
    pending_overflow_reported = false;
    clear_pending_swaps();
    textures.clear();
    palette.fill(0);
    palette_revision = 1;
    lfb_lock = {};
}

void glide_frontend::publish() {
    std::lock_guard lock(published_mutex);
    const i32 next = (published_index + 1) & 1;
    while (published_reading.load(std::memory_order_acquire) == next)
        published_reading.wait(next, std::memory_order_acquire);
    presented_triangles += building.triangles.size();
    building.sequence = ++presented_sequence;
    building.gamma = gamma;
    std::swap(published[static_cast<size_t>(next)], building);
    published_index = next;

    building.triangles.clear();
    building.clears.clear();
    building.clear_color = 0;
    building.clear_depth = 0;
    building.width = published[static_cast<size_t>(next)].width;
    building.height = published[static_cast<size_t>(next)].height;
    building.sequence = 0;
    building.gamma = 1.0f;
    building.clear = false;
}

void glide_frontend::queue_swap(u32 interval, u64 master_frame, u64 master_cycles) {
    sequence++;
    published_triangles += building.triangles.size();
    building.master_cycles = master_cycles;
    building.master_frame = master_frame;
    if (interval == 0) {
        publish();
        return;
    }

    auto frame = take_pending();
    const u64 previous_due = pending_swaps.empty() ? master_frame
                                                   : pending_swaps.back().due_frame;
    pending_swaps.push_back({
        .frame = std::move(frame),
        .due_frame = std::max(master_frame + interval, previous_due + interval),
    });
    const u32 depth = num_pending_swaps();
    *pending_count = depth;
    if (depth > max_pending_swaps) {
        max_pending_swaps = depth;
    }
    if (depth > 7 && !pending_overflow_reported) {
        pending_overflow_reported = true;
        fprintf(stderr,
                "[glide-swap] ERROR: pending queue depth %u exceeds Glide maximum 7\n", depth);
    }
}

void glide_frontend::present_swaps(u64 master_frame) {
    // A retrace can expose at most one queued color buffer. Later swaps remain queued even when
    // guest code submitted them during the same refresh interval.
    if (pending_swaps.empty() || pending_swaps.front().due_frame > master_frame) return;
    auto next_building = std::move(building);
    building = std::move(pending_swaps.front().frame);
    pending_swaps.pop_front();
    *pending_count = static_cast<u32>(pending_swaps.size());
    publish();
    building = std::move(next_building);
}

u32 glide_frontend::num_pending_swaps() const {
    return static_cast<u32>(pending_swaps.size());
}

glide_frame glide_frontend::take_pending() {
    glide_frame pending = std::move(building);
    pending.sequence = 0;
    pending.gamma = gamma;
    building = {};
    building.width = pending.width;
    building.height = pending.height;
    return pending;
}

bool glide_frontend::copy_published(glide_frame &out, u64 after_sequence) const {
    std::lock_guard lock(published_mutex);
    if (published_index < 0) return false;
    const auto &frame = published[static_cast<size_t>(published_index)];
    if (frame.sequence <= after_sequence) return false;
    out = frame;
    return true;
}

const glide_frame *glide_frontend::acquire_published(
    u64 after_sequence, i32 &slot) const {
    std::lock_guard lock(published_mutex);
    slot = -1;
    if (published_index < 0) return nullptr;
    const auto &frame = published[static_cast<size_t>(published_index)];
    if (frame.sequence <= after_sequence) return nullptr;
    slot = published_index;
    published_reading.store(slot, std::memory_order_release);
    return &frame;
}

void glide_frontend::release_published(i32 slot) const {
    if (slot < 0) return;
    i32 expected = slot;
    published_reading.compare_exchange_strong(
        expected, -1, std::memory_order_release, std::memory_order_relaxed);
    published_reading.notify_all();
}

