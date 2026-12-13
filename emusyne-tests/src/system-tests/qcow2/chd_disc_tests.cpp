// Xbox discs in CHDs (chdman createdvd): files made here as chdman lays them out, read back byte for byte through
// disc_image and the disc source, in each way the source loads one.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <thread>
#include <vector>

#include "disc_image.h"
#include "helpers/buf.h"
#include "host_memory.h"
#include "miniz.h"
#include "raw_disc_source.h"
#include "xiso_loader.h"

#include "support.h"
#include "tests.h"

namespace qcow2_test {

namespace {

constexpr u64 sector = 2048;
constexpr u64 video_partition = 198144 * sector; // a full XGD1 image's game partition starts here

// The plain image's bytes, a hunk at a time.
using hunk_source = std::function<void(u64 hunk, u8 *out)>;

void put_be(std::vector<u8> &out, u64 at, u64 value, u32 bytes) {
    for (u32 i = 0; i < bytes; ++i) out[at + i] = static_cast<u8>(value >> (8 * (bytes - 1 - i)));
}
void append_be(std::vector<u8> &out, u64 value, u32 bytes) {
    out.resize(out.size() + bytes);
    put_be(out, out.size() - bytes, value, bytes);
}

// CRC-16/CCITT (initial value FFFFh), as CHD's map and hunks are checked.
u16 crc16(const u8 *p, u64 bytes) {
    u16 crc = 0xffff;
    while (bytes--) {
        crc ^= static_cast<u16>(*p++) << 8;
        for (int bit = 0; bit < 8; ++bit) crc = static_cast<u16>(crc & 0x8000 ? (crc << 1) ^ 0x1021 : crc << 1);
    }
    return crc;
}

// Bits most significant first, as libchdr reads them.
struct bit_writer {
    std::vector<u8> bytes;
    u32 used{};
    void put(u64 value, u32 bits) {
        while (bits--) {
            if (!used) bytes.push_back(0);
            if ((value >> bits) & 1) bytes.back() |= static_cast<u8>(0x80 >> used);
            used = (used + 1) & 7;
        }
    }
};

enum chd_layout {
    CL_stored,     // no compressor: every hunk stored, the map plain (a hunk's place in hunks, zero for an empty one)
    CL_compressed, // deflate: each hunk deflated, stored when that saves nothing, or a copy of an earlier same one
};

constexpr u32 tag(char a, char b, char c, char d) {
    return static_cast<u32>(a) << 24 | static_cast<u32>(b) << 16 | static_cast<u32>(c) << 8 | static_cast<u32>(d);
}

// A version 5 CHD of `total` bytes: its header, its hunks, its map, then one metadata entry tagged `metadata`.
std::vector<u8> make_chd(u64 total, u32 hunk_bytes, const hunk_source &source, chd_layout layout, u32 metadata) {
    const u64 hunks = (total + hunk_bytes - 1) / hunk_bytes;
    std::vector<u8> file(124);
    std::memcpy(file.data(), "MComprHD", 8);
    put_be(file, 8, 124, 4);
    put_be(file, 12, 5, 4);
    put_be(file, 16, layout == CL_compressed ? tag('z', 'l', 'i', 'b') : 0, 4);
    put_be(file, 32, total, 8);
    put_be(file, 56, hunk_bytes, 4);
    put_be(file, 60, sector, 4);
    std::vector<u8> plain(hunk_bytes);
    if (layout == CL_stored) {
        file.resize(hunk_bytes); // hunks sit at multiples of their size
        std::vector<u32> places(hunks);
        for (u64 h = 0; h < hunks; ++h) {
            std::fill(plain.begin(), plain.end(), 0);
            source(h, plain.data());
            if (std::all_of(plain.begin(), plain.end(), [](u8 b) { return !b; })) continue;
            places[h] = static_cast<u32>(file.size() / hunk_bytes);
            file.insert(file.end(), plain.begin(), plain.end());
        }
        put_be(file, 40, file.size(), 8);
        for (const u32 place : places) append_be(file, place, 4);
    } else {
        // The map's kinds: 0 deflated (one bit, "1"), 4 stored ("00"), 5 a copy of an earlier hunk ("01").
        struct entry {
            u8 kind;
            u32 length;
            u64 offset;
            u16 crc;
        };
        std::vector<entry> entries;
        std::vector<std::pair<std::vector<u8>, u64>> seen; // each different hunk once, with its number
        const u64 first = file.size();
        u64 at = first;
        for (u64 h = 0; h < hunks; ++h) {
            std::fill(plain.begin(), plain.end(), 0);
            source(h, plain.data());
            const auto same = std::find_if(seen.begin(), seen.end(), [&](const auto &s) { return s.first == plain; });
            if (same != seen.end()) {
                entries.push_back({5, 0, same->second, 0});
                continue;
            }
            if (seen.size() < 64) seen.emplace_back(plain, h);
            const u16 crc = crc16(plain.data(), hunk_bytes);
            size_t packed_bytes = 0;
            void *packed = tdefl_compress_mem_to_heap(plain.data(), hunk_bytes, &packed_bytes, TDEFL_DEFAULT_MAX_PROBES);
            if (packed && packed_bytes < hunk_bytes) {
                entries.push_back({0, static_cast<u32>(packed_bytes), at, crc});
                file.insert(file.end(), static_cast<u8 *>(packed), static_cast<u8 *>(packed) + packed_bytes);
            } else {
                entries.push_back({4, hunk_bytes, at, crc});
                file.insert(file.end(), plain.begin(), plain.end());
            }
            mz_free(packed);
            at = file.size();
        }
        // As chdman sizes them: libchdr reads no more than 25 bits at once.
        const auto width = [](u64 most) {
            u32 bits = 1;
            while (most >> bits) ++bits;
            return bits;
        };
        u64 longest = 0;
        for (const entry &e : entries) longest = std::max<u64>(longest, e.length);
        const u32 length_bits = width(longest), self_bits = width(hunks - 1);
        bit_writer bits;
        // The kinds' Huffman tree, sixteen lengths of four bits each: 1 is written twice (alone it starts a run).
        for (u32 code = 0; code < 16; ++code) {
            const u32 length = code == 0 ? 1 : code == 4 || code == 5 ? 2 : 0;
            if (length == 1) bits.put(1, 4);
            bits.put(length, 4);
        }
        for (const entry &e : entries) {
            if (e.kind == 0) bits.put(1, 1);
            else bits.put(e.kind == 4 ? 0 : 1, 2);
        }
        std::vector<u8> raw; // the map as libchdr decodes it, for its CRC
        for (const entry &e : entries) {
            if (e.kind == 0) { bits.put(e.length, length_bits); bits.put(e.crc, 16); }
            else if (e.kind == 4) bits.put(e.crc, 16);
            else bits.put(e.offset, self_bits);
            raw.push_back(e.kind);
            append_be(raw, e.length, 3);
            append_be(raw, e.offset, 6);
            append_be(raw, e.crc, 2);
        }
        put_be(file, 40, file.size(), 8);
        append_be(file, bits.bytes.size(), 4);
        append_be(file, first, 6);
        append_be(file, crc16(raw.data(), raw.size()), 2);
        file.push_back(length_bits);
        file.push_back(self_bits);
        file.push_back(0);
        file.push_back(0);
        file.insert(file.end(), bits.bytes.begin(), bits.bytes.end());
    }
    put_be(file, 48, file.size(), 8);
    static constexpr char track[] = "TRACK:1 TYPE:MODE1 SUBTYPE:NONE FRAMES:1000";
    const bool cd = metadata != tag('D', 'V', 'D', ' ');
    const u32 data_bytes = cd ? static_cast<u32>(sizeof track) : 0;
    append_be(file, metadata, 4);
    append_be(file, 0x01000000u | data_bytes, 4);
    append_be(file, 0, 8);
    if (cd) file.insert(file.end(), track, track + sizeof track);
    return file;
}

// An XISO's bytes: the game partition's descriptor at sector 32, a few hunks empty, a few the same, the rest a
// pattern that deflate shrinks or bytes it cannot.
u8 xiso_byte(u64 at) {
    const u64 s = at / sector;
    if (s == 32) {
        static constexpr char signature[] = "MICROSOFT*XBOX*MEDIA";
        const u64 inside = at % sector;
        if (inside < 20) return static_cast<u8>(signature[inside]);
        if (inside >= 0x7ec && inside < 0x7ec + 20) return static_cast<u8>(signature[inside - 0x7ec]);
        return 0;
    }
    if (s % 37 == 5 || (s >= 300 && s < 340)) return 0;
    if (s % 41 == 7) return 0x5a;
    if (s % 3 == 0) { // bytes deflate cannot shrink
        u64 x = at * 0x9e3779b97f4a7c15ull;
        x ^= x >> 29;
        x *= 0xbf58476d1ce4e5b9ull;
        return static_cast<u8>(x >> 32);
    }
    return static_cast<u8>((at * 7 + s) % 251);
}

struct disc {
    u64 total{}, partition{};
    [[nodiscard]] u8 at(u64 offset) const { return offset < partition ? 0 : xiso_byte(offset - partition); }
    hunk_source hunks(u32 hunk_bytes) const {
        return [this, hunk_bytes](u64 hunk, u8 *out) {
            const u64 from = hunk * hunk_bytes, end = std::min<u64>(total, from + hunk_bytes);
            for (u64 o = from; o < end; ++o) out[o - from] = at(o);
        };
    }
    bool same(u64 offset, const std::vector<u8> &got) const {
        for (u64 i = 0; i < got.size(); ++i)
            if (got[i] != at(offset + i)) return false;
        return true;
    }
};

bool image_reads(const disc_image &image, const disc &d, u64 offset, u64 bytes) {
    std::vector<u8> got(bytes);
    return image.read(offset, got.data(), bytes) && d.same(offset, got);
}

void one_layout(const std::string &work, const std::string &name, const disc &d, u32 hunk_bytes, chd_layout layout) {
    const std::string path = work + "/" + name + ".chd";
    const std::string label = "CHD " + name + ": ";
    if (!check(save_file(path, make_chd(d.total, hunk_bytes, d.hunks(hunk_bytes), layout, tag('D', 'V', 'D', ' '))),
               label + "saved"))
        return;
    check(chd_contents(path.c_str()) == chd_holds::dvd, label + "holds a DVD");
    std::string error;
    const std::unique_ptr<disc_image> image = open_disc_image(path.c_str(), error);
    if (!check(image != nullptr, label + "opens (" + error + ")")) return;
    check(!std::strcmp(image->kind(), "CHD") && image->size() == d.total, label + "its kind and size");
    check(image_reads(*image, d, 0, d.total), label + "reads whole as the image");
    // Across hunks' edges, inside one, and the last hunk (part of it past the image's end).
    bool spans = true;
    for (const auto &[offset, bytes] : std::vector<std::pair<u64, u64>>{
             {hunk_bytes - 1, 2}, {hunk_bytes - 100, hunk_bytes + 200}, {3 * hunk_bytes + 17, 5}, {7, 3 * hunk_bytes},
             {d.total - 1, 1}, {d.total - hunk_bytes - 3, hunk_bytes + 3}, {d.partition + 32 * sector, sector}})
        spans &= image_reads(*image, d, offset, bytes);
    check(spans, label + "reads across and inside hunks");
    std::vector<u8> past(16);
    check(!image->read(d.total - 8, past.data(), past.size()), label + "a read past the end fails");
    // Four readers at once, each its own handle while they overlap.
    std::atomic<bool> all{true};
    std::vector<std::thread> readers;
    for (u32 t = 0; t < 4; ++t)
        readers.emplace_back([&, t] {
            u64 x = 0x1234567 + t;
            for (u32 n = 0; n < 300; ++n) {
                x = x * 6364136223846793005ull + 1442695040888963407ull;
                const u64 offset = (x >> 16) % d.total, bytes = std::min<u64>(d.total - offset, 1 + (x >> 40) % 40000);
                if (!image_reads(*image, d, offset, bytes)) all = false;
            }
        });
    for (std::thread &reader : readers) reader.join();
    check(all.load(), label + "four readers at once");
    // Read ahead: what the reads find already decompressed is the same.
    check(image->read_ahead(256 * 1024), label + "decompresses ahead");
    bool ahead = true;
    for (u64 offset = 0; offset < d.total && ahead; offset += 24 * 1024) {
        ahead = image_reads(*image, d, offset, std::min<u64>(24 * 1024, d.total - offset));
        if (offset % (512 * 1024) == 0) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    check(ahead, label + "reads as the image, read ahead");
    u64 partition = ~0ull, length = 0;
    check(xiso_game_partition(path.c_str(), partition, length) && partition == d.partition &&
              length == (d.total - d.partition) / sector * sector,
          label + "its game partition is found");
    check(xiso_chd(path.c_str()) && xiso_refusal(path.c_str()).empty(), label + "the Xbox's drive takes it");
}

// The disc source, in each way it loads a disc.
void disc_source(const std::string &work, const disc &d, u32 hunk_bytes) {
    const std::string path = work + "/source.chd";
    if (!check(save_file(path, make_chd(d.total, hunk_bytes, d.hunks(hunk_bytes), CL_compressed, tag('D', 'V', 'D', ' '))),
               "CHD source: saved"))
        return;
    for (const CHD_LOAD_MODE mode : {CHD_TO_RAM, CHD_ASYNC, CHD_STREAM, CHD_READ_AHEAD, CHD_AUTO}) {
        const std::string label = std::string("CHD source, ") +
                                  (mode == CHD_TO_RAM ? "before it starts" : mode == CHD_ASYNC ? "in the background"
                                   : mode == CHD_STREAM ? "as asked" : mode == CHD_READ_AHEAD ? "read ahead" : "automatic") + ": ";
        multi_file_set files;
        files.chd_mode = mode;
        const u64 length = (d.total - d.partition) / sector * sector;
        if (!check(raw_disc_attach(&files, path.c_str(), d.partition, length, "test CHD"), label + "attached")) continue;
        const disc_reader &r = files.disc_rd;
        check(r.bytes == length, label + "its size");
        bool same = true;
        for (u64 at = 0; at < length && same; at += 64 * 1024 + sector) {
            std::vector<u8> got(std::min<u64>(64 * 1024, length - at));
            same = r.read_bytes(r.ctx, at, got.data(), got.size()) && d.same(d.partition + at, got);
        }
        check(same, label + "each read has the image's bytes");
        same = true;
        for (u64 at = 3 * sector; at + 32 * 1024 <= length && same; at += 32 * 1024 * 5 + sector) {
            std::vector<u8> got(32 * 1024);
            disc_answers answer = r.start(r.ctx, at, got.data(), got.size());
            while (answer == DA_started) answer = r.take(r.ctx, got.data(), got.size());
            same = answer == DA_done && d.same(d.partition + at, got);
        }
        check(same, label + "reads the machine need not wait for");
        if (mode == CHD_ASYNC) std::this_thread::sleep_for(std::chrono::milliseconds(300));
        std::vector<u8> all(length);
        check(r.read_bytes(r.ctx, 0, all.data(), length) && d.same(d.partition, all), label + "reads whole");
        files.disc_source.reset();
    }
    // The Xbox's drive, through the loader the front ends use.
    multi_file_set files;
    files.chd_mode = CHD_STREAM;
    check(mfs_add_xiso_path(&files, path.c_str()) && files.files.size() == 1 && files.disc_toc.size() == 1 &&
              files.disc_rd.bytes == (d.total - d.partition) / sector * sector,
          "CHD source: loaded as an Xbox disc");
    files.disc_source.reset();
}

} // namespace

void chd_discs(const std::string &work) {
    raw_disc_spare_memory = [] { return host_memory_margin() + (1ull << 30); };
    // An XISO whose last hunk is part full, in 8 KB hunks.
    const disc xiso{1500 * sector + 3 * sector, 0};
    one_layout(work, "stored", xiso, 8192, CL_stored);
    one_layout(work, "compressed", xiso, 8192, CL_compressed);
    one_layout(work, "sector hunks", xiso, 2048, CL_compressed);
    // A full image: the video partition (empty here) before the game partition.
    const disc full{video_partition + 900 * sector, video_partition};
    one_layout(work, "full image", full, 16384, CL_compressed);
    disc_source(work, full, 4096);

    // What is not a DVD's: a CD's CHD is refused, and a file that is no CHD.
    const std::string cd = work + "/cd.chd", junk = work + "/junk.chd";
    if (check(save_file(cd, make_chd(1000 * 2448, 19584, xiso.hunks(19584), CL_stored, tag('C', 'H', 'T', '2'))) &&
                  save_file(junk, std::vector<u8>(4096, 0x33)),
              "CHD refusals: saved")) {
        std::string error;
        check(chd_contents(cd.c_str()) == chd_holds::cd && !open_disc_image(cd.c_str(), error) &&
                  error.find("CD") != std::string::npos,
              "CHD refusals: a CD's is not read (" + error + ")");
        check(!xiso_chd(cd.c_str()) && xiso_refusal(cd.c_str()).find("a CD's CHD") != std::string::npos,
              "CHD refusals: the Xbox's drive says why (" + xiso_refusal(cd.c_str()) + ")");
        multi_file_set files;
        check(!mfs_add_xiso_path(&files, cd.c_str()), "CHD refusals: not loaded as an Xbox disc");
        check(chd_contents(junk.c_str()) == chd_holds::unreadable && !open_disc_image(junk.c_str(), error),
              "CHD refusals: a file that is no CHD");
    }
    raw_disc_spare_memory = nullptr;
}

int run_chd(const std::string &work) {
    std::error_code ignored;
    std::filesystem::remove_all(work, ignored);
    std::filesystem::create_directories(work, ignored);
    chd_discs(work);
    std::printf("chd: %llu checks, %llu failures\n", static_cast<unsigned long long>(totals.checks),
                static_cast<unsigned long long>(totals.failures));
    if (!totals.failures) std::filesystem::remove_all(work, ignored);
    return totals.failures ? 1 : 0;
}

} // namespace qcow2_test
