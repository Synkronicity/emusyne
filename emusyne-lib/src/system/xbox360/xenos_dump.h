#pragma once
// Xenos draw dumps: what each draw packet the command processor takes from the ring reads, as the
// guest gave it: the registers it changed since the packet before, its shaders' words, and the RAM
// ranges its capture and memory export read, each range's bytes stored once by their hash. A dump
// is written as the packets run (XBOX360_DUMP), so a stop leaves it whole up to the packet that
// stopped (that one recorded with why). emusyne-headless's xenos-replay runs the packets again on a
// command processor and renderer of its own, from these inputs alone: a dump keeps working as the
// capture and the renderer change, and shows what they now draw (a regression corpus; a stop's
// draw tried again in seconds, not a boot).
//
// The file: "XDUMP360", the version (u32) and the register file's size (u32), then records, each
// a tag, its payload's size and the payload (little-endian):
//   1 a blob: its hash (u64, XXH3), its bytes;
//   2 an event: the frame (u64); the initiator, VGT_DMA_BASE, VGT_DMA_SIZE and the front buffer's
//     base (u32 each); the vertex and pixel shaders' blobs (u64 each, 0 none); the registers it
//     changed (a count, then index and value); the ranges read (a count, then address, size and
//     blob); whether it ran (u32 1) or stopped the machine (0), and why (a count, then its bytes); then (from
//     2026-12-14; older readers skip it) the live renderer's retired resolves of the dump's own as it began (u64), its
//     pending ones (u32); then (from 2026-12-26) which of the capture's pictures it finished (u32, 0 none);
//   3 RAM as the dump began (before its first event): the page size (u32), a count, then each page that is not
//     all zeros, its address (u32) and blob (u64). A replay starts from it, as from the EDRAM seeds: the GPU's
//     reads the capture did not note (and those of memory the dump's resolves own) find the guest's bytes, not
//     zeros. (Dumps from before 2026-12-14 have none: their replays start from zeros.)
#include <array>
#include <atomic>
#include <cstdio>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "helpers/int.h"

namespace XBOX360::XENOS {

// The RAM ranges the capture and the memory export read, where a dump is being written: noted on
// the command processor's thread as they read them.
// Each range's bytes as they were read (copies, in the order read): the dump records what the command processor
// used, not what RAM holds by the packet's end (the guest's threads run meanwhile).
struct read_log {
    std::vector<std::pair<u32, u32>> ranges;
    const u8 *ram{};
    u64 ram_size{};
    std::vector<u8> copies;
    // Ranges the capture has a key of its bytes for (note_read_keyed): one read before with the same key is that blob again,
    // neither copied nor hashed (Far Cry 3's 2,000 draws a picture read 4 GB, one in a hundred bytes of it new).
    struct keyed {
        u32 address{}, bytes{};
        u64 key{}, blob{}; // blob 0: new, its bytes next in keyed_copies
    };
    struct keyed_hash {
        size_t operator()(const std::array<u64, 2> &k) const { return static_cast<size_t>((k[0] * 0x9E3779B97F4A7C15ull) ^ k[1]); }
    };
    std::vector<keyed> by_key;
    std::vector<u8> keyed_copies;
    std::unordered_map<std::array<u64, 2>, u64, keyed_hash> known; // address and bytes, and the key: the blob
};
extern thread_local read_log *g_reads;
inline void note_read(u32 address, u64 bytes) {
    if (!g_reads || !bytes) return;
    g_reads->ranges.emplace_back(address, static_cast<u32>(bytes));
    if (g_reads->ram && u64{address} + bytes <= g_reads->ram_size)
        g_reads->copies.insert(g_reads->copies.end(), g_reads->ram + address, g_reads->ram + address + bytes);
}

// A read whose bytes `key` stands for (a hash of all of them).
inline void note_read_keyed(u32 address, u32 bytes, u64 key) {
    if (!g_reads || !bytes) return;
    if (!g_reads->ram || u64{address} + bytes > g_reads->ram_size) return note_read(address, bytes);
    for (const auto &k : g_reads->by_key)
        if (k.address == address && k.bytes == bytes && k.key == key) return;
    const auto known = g_reads->known.find({u64{address} << 32 | bytes, key});
    g_reads->by_key.push_back({address, bytes, key, known == g_reads->known.end() ? 0 : known->second});
    if (known == g_reads->known.end())
        g_reads->keyed_copies.insert(g_reads->keyed_copies.end(), g_reads->ram + address, g_reads->ram + address + bytes);
}

constexpr u32 DUMP_VERSION = 1, DUMP_BLOB = 1, DUMP_EVENT = 2, DUMP_RAM = 3, DUMP_RAM_PAGE = 65536;

struct dump_event {
    u64 frame{};
    u32 initiator{}, dma_base{}, dma_size{}, front{};
    u64 vs{}, ps{};
    std::vector<std::pair<u32, u32>> registers;
    struct read {
        u32 address{}, bytes{};
        u64 blob{};
    };
    std::vector<read> reads;
    bool ran{true};
    std::string why;
    // How many of the dump's own resolves the live run's renderer had retired as it began (~0: not recorded, dumps
    // before 2026-12-14): a replay's command processor finds the same ones pending, and its texture reads take the
    // same paths (a texture over a pending resolve decoded from the GPU copy, else read from RAM).
    u64 retired{~0ull};
    // The live command processor's pending resolves as it began (~0u: not recorded): a replay reports where its own
    // differ (the first such events), the paths its textures take then differing from live's.
    u32 pending{~0u};
    // A resolve that finished one of the game's pictures (picture_ends): which of the capture's it is, from 1; else 0.
    u32 picture{};
};

// Where the game's pictures end among its packets. A resolve into a display buffer finishes a picture: the last one there
// before the display is turned to that buffer (the game's flip). The flip comes some packets later, the next picture's first
// draws before it, so that resolve is learned from the flips (each display buffer's, once) and recognized from then on as it
// runs. A game that resolves into the one buffer always on display has no flips to learn from: never known.
struct picture_ends {
    struct resolve {
        u32 base{}, bytes{}, how{}; // its destination, that one's size, and what it copies (RB_COPY_CONTROL's source)
    };
    bool known{};
    // Before a packet: the game's flips so far, and the surface on display with its size.
    void flipped(u64 count, u32 display, u32 display_bytes);
    // After a resolve: whether it finished a picture (once known).
    bool resolved(const resolve &r);

private:
    [[nodiscard]] bool finishing(const resolve &r) const;
    u64 flips{~0ull};
    std::vector<u32> displays;
    std::vector<resolve> seen; // since the last picture's end
    bool whole{};              // `seen` begins with a picture
    resolve last{};            // the finishing one, its base counted from its display buffer's
    u32 nth{1}, matched{};     // it is the nth such one of its picture; those seen since the last end
};

struct dump_writer {
    ~dump_writer();
    // XBOX360_DUMP's form: path[,first frame[,frames]] (frames 0 or none: until the machine stops). The
    // first frame may be @file instead: the dump starts at the frame after that file appears (a watcher
    // makes it once the stills show the screen wanted, where a run's timing varies).
    bool open(const std::string &spec, u32 register_count, std::string &error);
    // The same with its fields apart (a frontend's capture: no spec to parse); a trigger file in place of
    // the first frame where `trigger_file` is given (first then ~0).
    bool open(const std::string &file_path, u64 first_frame, u64 frames, const std::string &trigger_file, u32 register_count,
              std::string &error);
    // The bytes written so far (a frontend's capture is capped by them).
    [[nodiscard]] u64 bytes() const { return file ? static_cast<u64>(ftello(file)) : 0; }
    [[nodiscard]] bool wanted(u64 frame) const {
        const u64 from = first.load(std::memory_order_relaxed);
        return file && !waiting && frame >= from && (!count || frame < from + count);
    }
    // Its frames all dumped (a dump of so many frames): closed by the command processor (core::draw).
    [[nodiscard]] bool over(u64 frame) const {
        const u64 from = first.load(std::memory_order_relaxed);
        return file && count && from != ~0ull && frame >= from + count;
    }
    // At each frame's end (the machine's thread): looks for the trigger file.
    void frame_ended(u64 frame);
    // A draw packet's inputs before it runs; its reads are noted while it runs (g_reads).
    void begin(u64 frame, const u32 *registers, std::span<const u32> vs_words, std::span<const u32> ps_words, u32 initiator,
               u32 dma_base, u32 dma_size, u32 front);
    // The live run's resolves retired as the packet begins, counted from the dump's first (see dump_event::retired).
    void note_retired(u64 count, u32 pending_count) { pending.retired = count, pending.pending = pending_count; }
    void note_picture(u32 number) { pending.picture = number; }
    // RAM, for the read copies (set before begin).
    void set_ram(const u8 *ram, u64 ram_size) { reads.ram = ram, reads.ram_size = ram_size; }
    // Reads whose bytes the guest changed between the capture's read and the packet's end (dumped as read).
    u64 reads_changed{}, reads_total{};
    // The command processor's resolve serial as the dump began (its resolves after it are the dump's own).
    u64 base_serial{};
    // RAM as the dump begins (DUMP_RAM): once, before the first event.
    void seed_ram(const u8 *ram, u64 ram_size);
    // After it: the ranges' bytes as RAM holds them now, and the record written. Not those in `owned`: the
    // destinations of resolves still pending as the packet began, whose bytes are the renderer's (its GPU copies)
    // and not yet RAM's. A replay runs those resolves itself and keeps what they wrote there; RAM's stale bytes
    // restored over it had undone them (Far Cry 3's G-buffer: the left half's floor wiped by the right half's
    // resolve, its destination captured as RAM held it, in every replay).
    void finish(const u8 *ram, u64 ram_size, bool ran, const char *why, const std::vector<std::pair<u32, u32>> &owned = {});
    std::string path;
    u64 events{}, blob_bytes{};
    // EDRAM as the dump began has been written beside it (edram_seeds), or tried; a frontend's
    // capture (core::request_capture), told when it closes.
    bool seeded{}, frontend{};
    // A capture of whole pictures of the game's (core::request_capture): how many (0: `count` scan-outs). It waits for a
    // picture's end, begins with the packet after it, and is closed by the resolve that finishes the last one asked for.
    static constexpr u64 LEARN_WAIT = 120;
    bool waiting{};
    u64 waiting_from{};
    picture_ends ends;
    u32 pictures_done{};
    // Where no picture's end was known within LEARN_WAIT scan-outs (a game without flips, or that draws nothing new), it begins
    // there; from its first draw, the pictures shown and the scan-out. Over once two more than asked for have been shown since:
    // that draw is somewhere in a picture, and the machine may be drawing the one after it before that is shown. Or, five
    // seconds of scan-outs after the last one shown: a picture takes long while it is captured (Far Cry 3's ~2,000 draws over a
    // second on a Steam Deck; given 40 scan-outs for three of them, its captures ended within the first). Counted from the
    // first draw, so it always holds some.
    static constexpr u64 PICTURE_WAIT = 300;
    u32 pictures{};
    u64 shown_from{}, frame_from{}, shown_last{};
    [[nodiscard]] bool pictures_over(u64 frame, u64 shown) {
        if (!file || !pictures || !seeded || waiting) return false;
        if (shown != shown_last) shown_last = shown, frame_from = frame;
        return shown >= shown_from + pictures + 2 || frame >= frame_from + PICTURE_WAIT;
    }

private:
    u64 blob(const void *data, size_t size);
    void record(u32 tag, const std::vector<u8> &payload);
    FILE *file{};
    std::atomic<u64> first{};
    u64 count{};
    std::string trigger;
    std::vector<u32> shadow;
    std::unordered_set<u64> written;
    dump_event pending;
    read_log reads;
};

// A dump read whole: its blobs by hash and its events in order. False with `error` where the file
// is not a dump (or not this version); a dump cut short ends at its last whole record.
struct dump_file {
    u32 register_count{};
    std::unordered_map<u64, std::vector<u8>> blobs;
    std::vector<dump_event> events;
    // RAM as the dump began (DUMP_RAM): each page not all zeros, by address; empty in older dumps.
    std::vector<std::pair<u32, u64>> ram_pages;
    u32 ram_page_bytes{};
    bool load(const std::string &path, std::string &error);
};

// EDRAM as a dump begins: its seeds, "<dump>.seeds" beside it. Every target holding EDRAM's latest
// contents somewhere, its pixels as the renderer keeps them, and each tile's holder. The renderer
// writes it once all before the dump is drawn (a multisampled holder first copied, sample for sample,
// into a single-sampled twin over the same tiles: a 4x target of pitch P is a 1x one of pitch 2P and
// twice the rows, a 2x one of pitch P and twice the rows), and a replay's renderer starts from it:
// the dump's first frame draws over what the console's EDRAM held, as the Xbox's inspector captures
// carry their targets' pixels.
//
// The file: "XSEED360", the version (u32), the host's depth format (u32, a VkFormat), the target count
// (u32); each target: depth (0 or 1), base (tiles), pitch, format (RB_COLOR_INFO's; 0 for depth),
// depth format (RB_DEPTH_INFO bit 16), width, rows, its pixels' bytes a pixel (u32 each), its pixels
// (width x rows, as the host's image holds them: a depth target's the depth aspect), a depth target's
// stencil (a byte a pixel); then each of EDRAM's 2048 tiles' holder (u32: its target's index + 1, 0 none).
constexpr u32 SEEDS_VERSION = 1, EDRAM_TILE_COUNT = 2048;
struct edram_seeds {
    struct target {
        bool depth{};
        u32 base{}, pitch{}, format{}, depth_format{}, width{}, rows{}, bytes_per_pixel{};
        std::vector<u8> pixels, stencil;
    };
    u32 host_depth_format{};
    std::vector<target> targets;
    std::array<u32, EDRAM_TILE_COUNT> owner{};
    bool save(const std::string &path, std::string &error) const;
    // False with `error` where the file is not seeds (or not this version) or is cut short.
    bool load(const std::string &path, std::string &error);
};

} // namespace XBOX360::XENOS
