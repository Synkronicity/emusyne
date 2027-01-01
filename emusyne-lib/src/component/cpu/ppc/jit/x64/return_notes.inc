// XBOX360_RETURN_NOTES=2 (a test): each return by a note looked up in the aperture too. The same code; a note not linked yet; other
// native code, the last such one's address, the note's code and the aperture's; no native code there.
u64 note_checks[7]{};
static bool notes_checked() {
    static const bool on = test_env("XBOX360_RETURN_NOTES") && test_env("XBOX360_RETURN_NOTES")[0] == '2';
    return on;
}
const void *by_table_stub() {
    static const void *const stub = []() -> const void * {
        assembler a;
        a.mov(true, RCX, at(AP, RAX, 1, 0));
        a.mov(true, WIN, at(RCX, static_cast<u32>(-16)));
        a.jmp_to(at(RCX, static_cast<u32>(-8)));
        a.finish();
        return pool_keep(a.b.data(), a.b.size());
    }();
    return stub;
}
void exit_window(bool begins) {
    if (!exit_census()) return;
    const std::lock_guard held(g_exits.lock);
    if (begins)
        for (auto &e : g_exits.all) e.before = e.taken;
    else g_exits.tell("in the profile's window");
}
