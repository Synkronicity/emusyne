    std::string path, cache_path;
    std::mutex lock;
    std::condition_variable changed;
    // What the file holds: the shaders by load_shader's hash, in the order they came; the recipes.
    struct packed_shader {
        bool pixel{};
        std::vector<u32> words;
    };
    std::unordered_map<u64, packed_shader> shaders;
    std::unordered_map<u64, packed_shader> ahead_shaders; // of programs no draw has asked for (build_ahead): not the file's
    std::vector<u64> shader_order;
    std::vector<recipe> recipes;
    std::unordered_set<u64> known;
    bool dirty{};
    clock_type::time_point grew{};
    // Whether the driver's caches hold more than their file (a build of under 5 ms was found in a cache), and the bytes last read
    // or written.
    bool unsaved{};
    size_t caches_bytes{};
    bool waited{}; // the wait for the opening pack is over, what it built not written yet
    void fresh(clock_type::duration took) { unsaved |= took >= std::chrono::milliseconds(5); }
    // Whether the first thread writes now: the pack half a minute after it grew; the caches as soon as the wait before the game is
    // over, and then at the end alone. They had been written with the pack and at a clean end: an app told to end from Steam's
    // menu may have no time for one, and all that a first start after an update had built, a minute or more, was built again.
    // Never as the game runs: 33 MB written to a Steam Deck's own drive cost a pause of 65 to 82 ms about every other time (Rise
    // of the Tomb Raider's ridge; none on a RAM disk). What a machine killed in play loses is built behind the next start's bar.
    enum class due { NOTHING, PACK, CACHES };
    [[nodiscard]] due save_due() const {
        if (waited) return due::CACHES;
        return dirty && clock_type::now() - grew >= std::chrono::seconds(30) ? due::PACK : due::NOTHING;
    }
