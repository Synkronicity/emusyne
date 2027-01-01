void xenos_renderer::note_scene(const X::command_list &commands) {
    if (!pack) return;
    pack->batch_now.store(batch_number, std::memory_order_relaxed); // (most_needed: what no batch draws any more is another scene's)
    const auto now = clock_type::now();
    scene_commands += commands.size();
    if (early.fresh.load(std::memory_order_relaxed)) {
        for (size_t n = 0; n < commands.size(); n += SCENE_STRIDE) {
            if (commands.note(n).what != X::command_fields::kind::draw) continue;
            const u32 depth = commands[n].reg(X::CTX::RB_DEPTHCONTROL); // (bit 1: tested; 4 to 6: the function, 7 passes always)
            scene_tested += (depth & 2) && (depth & 0x70) != 0x70;
        }
    } else scene_tested = SCENE_TESTED;
    if (now - scene_from < std::chrono::milliseconds(250)) return;
    if (scene_commands >= SCENE_COMMANDS && scene_tested >= SCENE_TESTED)
        pack->scene_at.store(std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count(), std::memory_order_relaxed);
    scene_from = now, scene_commands = scene_tested = 0;
}
