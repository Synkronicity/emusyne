xenos_shader_progress xenos_renderer::shader_progress() const {
    if (!pack) return {};
    const std::lock_guard held(pack->lock);
    if (pack->parts_left) return {true, pack->part_bytes_done, pack->part_bytes};
    if (disc_reading.load(std::memory_order_acquire))
        return {false, disc_bytes.load(std::memory_order_relaxed), disc_size.load(std::memory_order_relaxed), pack->interp_waiting != 0, true,
                disc_programs.load(std::memory_order_relaxed)};
    // With fast_linking the halves alone would do to draw with, but a game then shares the processor with the whole ones' building
    // and draws with linked pipelines meanwhile: Rise of the Tomb Raider on a Steam Deck after an update, 25 pictures a second for 29.
    const size_t left = std::min(pack->opened_with, fast_linking ? pack->interp_waiting + pack->exports_opening + pack->general_opening + (fast_linking == 1 ? pack->whole_opening : pack->halves_opening) +
                                                                     std::min(pack->found_opening, pack->pending.size() + pack->building.size())
                                                                 : pack->pending.size() + pack->building.size());
    return {false, pack->opened_with - left, pack->opened_with, pack->interp_waiting != 0};
}

void xenos_renderer::hurry_pack(bool on) {
    if (!pack) return;
    const std::lock_guard held(pack->lock);
    if (fast_linking == 1 && on != pack->hurry) {
        if (on || pack->whole_opening) pack->arrange(on);
        else pack->drop_halves();
    }
    pack->hurry = on;
    // (Not at "Start now": the game is waiting for what is left.)
    pack->waited = !on && pack->unsaved && (fast_linking ? !pack->whole_opening : pack->pending.empty() && pack->building.empty());
    pack->changed.notify_all();
}
