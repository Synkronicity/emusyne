    // The compile threads': their jobs (a recipe's render pass and unblendable targets found on the
    // worker as the pack opened), each thread its share by key; the keys queued and not begun
    // (`pending`; a draw that takes one first builds it itself), begun, and built and not yet taken.
    struct job {
        recipe r;
        u64 key{};
        VkRenderPass pass{};
        u32 unblended{};
        bool ahead{}; // a batch's lookahead: a draw waits for it soon
        bool interp{}; // the shader interpreter's pipeline for the recipe's state (interp_recipe)
        bool opening{}; // one of those queued as the pack opened
        // The early twin of a recipe the pack also holds without the flag (EARLY_TESTS): its draws go on with that one
        // until this is built (pipeline()), so nothing ever waits for it. With fast_linking every whole pipeline: its draws go on
        // with the linked one. And the interpreter's states no pack or game named (open_pack): one a draw asks for stops being one.
        bool spare{};
        part which{WHOLE}; // or one of the recipe's halves (fast_linking), its key the half's
        bool general{}; // a half of a pair's general variant (stands_in)
        bool found{};   // an open half of a program found in memory that no draw has asked for (build_open_ahead)
        u64 scan{};     // the pass over the memory that found it; its top bit: a program too long for the interpreter (open_wish::is_long)
        bool likely{};  // its half for the likeliest target set: what the program's first draw most likely stands in with
        // What it is worth, among those draws wait for (weigh): the GPU time the interpreter spends on its draws a batch, over
        // the time it takes to build. And the last batch it was drawn in so.
        u64 weight{}, drawn{};
        bool form{};  // the vertex half of a program found in memory, its layout open (build_forms_ahead)
        bool warms{}; // built for the driver's cache alone, a program of the game's memory no draw has had (build_ahead); then let go
        clock_type::time_point asked{clock_type::now()};
        u64 pair{}; // (`owed` ones: pair_of)
        u8 asks{};  // the driver asked for it so often (ASKS at most: each is the hashing of its two modules)
        bool used{}; // a draw has asked for it, and a slower pipeline draws for it meanwhile (used_one)
        bool stageless{}; // a whole pipeline with no pixel stage (draws_pixels): its pixel program is not compiled with it
    };
    // The order of all compile work, on every host, said here and nowhere else. A thread that is free takes the first there is of
    // these, among the jobs it may take (any, where the threads share one driver cache; its own lane's, where each has its own):
    //  MISSING: a draw has no pipeline to draw with: the interpreter draws for it, or nothing does. Every thread takes these.
    //  SLOWER:  a draw's own pipeline, while a slower one draws for it: its program's general or open variant, its twin without
    //           early tests. Those on the screen first, by the GPU's time each would save (marks). One not drawn for
    //           NEEDED_BATCHES is another scene's, and counts with the rest until it is drawn again.
    //  OTHER:   what no draw has asked for: the programs found in memory, an earlier start's pipelines, twins.
    // The last two together are held to spare_limit threads while pictures come (spare_full), the second before the third: a
    // thread that compiles takes power the GPU then has not. A 15 W laptop of six cores, Rise of the Tomb Raider's first start,
    // pictures in its menu's 20 s, its film's 40 s and its ridge's 35 s: 447 to 493, 825 to 841 and 852 to 885 so, the GPU at
    // 962 MHz in the film; 490, 794 and 835 with two threads more for the second kind, the GPU at 762 MHz and the same 24 W.
    // With one thread and the second kind behind the third, as it was where pipelines are built whole, 365 to 375, 802 to 823
    // and 822 to 828: 730 pipelines of the menu's own waited 63 s behind the general variants of the programs found for the
    // next scene, its passes at 30.7 ms of the GPU a picture, 11.2 with them. With fast_linking the second kind had one thread
    // of its own beside spare_limit's, which took the found programs' halves when none of it was left: the same game's ridge
    // took a minute on a Steam Deck to replace its open variants, 27 pictures a second there and 30 at the next visit.
    enum class rank : u8 { MISSING, SLOWER, OTHER };
    static rank rank_of(const job &j) { return j.ahead && !j.spare ? rank::MISSING : j.used || j.ahead ? rank::SLOWER : rank::OTHER; }
    // What the threads took of each, how long those had stood, and (report) the rank::OTHER ones begun while one of a better
    // rank could have been: none, as run() takes them; a change there that breaks the order shows here.
    std::array<u64, 3> taken{}, stood_ns{}, stood_most{};
    u64 out_of_turn{};
    // Whole pipelines are built by their weight (else: the one drawn last first). Of a picture of Rise of the Tomb Raider drawn by the
    // interpreter alone ten programs took four fifths of the GPU's time, passes over the whole picture, 30 to 50 ms a draw; its
    // hundreds of objects next to none.
    bool weighed{};
    bool states_few{}; // (interp_dynamic: a few states for all draws, their smaller sizes worth the front)
    size_t warming{}; // those of the jobs that warm, not done yet
    // The game's disc (disc_mark): the size of one read through before the machine started, at this start (disc_read_bytes) or at
    // an earlier one (disc_marked, with as many programs compiled then); what the file holds now.
    u64 disc_read_bytes{}, disc_marked{}, disc_programs_before{}, disc_written_bytes{}, disc_written_programs{};
    u64 warmed{}, warm_ns{};
    size_t found_waiting{}; // those not begun
    u64 found_scan{};       // the last pass one of them is of, and how many of that pass's
    size_t found_newest{};
    size_t forms_waiting{};
    void found_left(const job &j) {
        if (j.found) --found_waiting, found_newest -= j.scan == found_scan;
        if (j.form) --forms_waiting;
    }
    // The threads on spare jobs now, and how many may be at once (0: any number). A pack of before the early tests gets a
    // twin for nearly every recipe at its first opening, minutes of compiling; on a host with few cores the threads doing
    // that took the emulation's cores and its power with them (a Steam Deck, four cores at 15 W: the first 90 s of that
    // start at 10-26 pictures a second where a warm one shows 50-60, the game's loading 25 s longer; with one thread on
    // them the pictures as warm, the loading 5-10 s longer, the twins done after four and a half minutes and the game's
    // rate in play the same while they compiled; with two the loading was 15-20 s longer).
    u32 spare_running{}, spare_limit{};
    // While the game loads (no scene drawn for LOADING_AFTER, note_scene) there is time for more of them, and what they build then
    // no draw of its next scene is interpreted for: SPARE_LOADING.
    // (Where pipelines are built whole, all six threads: 17.7 s of pauses in a first start of Rise of the Tomb Raider for 18.7.)
    static constexpr u32 SPARE_LOADING = 3, SPARE_LOADING_WHOLE = 6;
    u32 spare_loading{SPARE_LOADING};
    static constexpr auto LOADING_AFTER = std::chrono::milliseconds(500);
    std::atomic<i64> scene_at{}; // (steady_clock's nanoseconds)
    [[nodiscard]] bool spare_full() const {
        const u32 running = spare_running + needed_running;
        if (!spare_limit || running < spare_limit) return false;
        return running >= spare_loading ||
               clock_type::now().time_since_epoch() - std::chrono::nanoseconds(scene_at.load(std::memory_order_relaxed)) < LOADING_AFTER;
    }
