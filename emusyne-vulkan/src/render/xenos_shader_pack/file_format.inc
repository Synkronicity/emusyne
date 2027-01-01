u64 fnv(u64 h, const void *data, size_t bytes) {
    const auto *b = static_cast<const u8 *>(data);
    for (size_t i = 0; i < bytes; ++i) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

u64 nanoseconds(clock_type::duration d) {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count());
}

// The pack's file: this header, then its shaders (a word that is 1 for a pixel shader, a count of
// words, the words), then its recipes, all as the host stores them. A file that is anything else is
// not used, and the next save replaces it. A change to what a recipe means takes a new magic.
struct pack_header {
    char magic[8]{'X', 'E', 'N', 'O', 'S', 'P', '0', '5'};
    u32 shaders{}, recipes{};
    u64 check{}; // FNV-1a over the bytes after the header
};
static_assert(sizeof(pack_header) == 24);

// The driver's caches' file: this header, then each cache's data in turn (the worker's, then each
// compile thread's where they have their own).
constexpr u32 MAX_CACHES = 8;
struct cache_header {
    char magic[8]{'X', 'E', 'N', 'O', 'S', 'C', '0', '1'};
    u64 stamp{}; // xenos_renderer::translator_stamp
    u32 caches{}, unused{};
    u64 bytes[MAX_CACHES]{};
};

// Beside the driver's caches' file (its name and ".disc"): how many programs of the game's disc were compiled into them, and
// the size of the disc where all of it was read and compiled, so that it is not read at every start. (AMD's Windows driver keeps
// about 17 KB for a pipeline: the caches' size is allowed for these too, see open_pack.)
struct disc_mark {
    char magic[8]{'X', 'E', 'N', 'O', 'S', 'D', '0', '1'};
    u64 stamp{}; // xenos_renderer::translator_stamp
    u64 bytes{}, programs{};
};
