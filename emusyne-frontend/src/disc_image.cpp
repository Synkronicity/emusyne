#include "disc_image.h"
#include "miniz_tinfl.h"
#include <libchdr/chd.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <list>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {
// A file read at offsets, from any number of threads at once.
class raw_file {
public:
    raw_file() = default;
    raw_file(const raw_file &) = delete;
    raw_file &operator=(const raw_file &) = delete;
    ~raw_file() { close(); }
#if defined(_WIN32)
    bool open(const char *path) {
        close();
        HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                               nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        handle = h;
        LARGE_INTEGER bytes{};
        if (!GetFileSizeEx(h, &bytes)) { close(); return false; }
        length = static_cast<u64>(bytes.QuadPart);
        return true;
    }
    bool read(u64 offset, void *out, u64 bytes) const {
        if (!handle) return false;
        auto *at = static_cast<u8 *>(out);
        while (bytes) {
            // A synchronous handle reads at the OVERLAPPED's offset.
            OVERLAPPED where{};
            where.Offset = DWORD(offset);
            where.OffsetHigh = DWORD(offset >> 32);
            DWORD got = 0;
            if (!ReadFile(static_cast<HANDLE>(handle), at, DWORD(std::min<u64>(bytes, 1u << 30)), &got, &where) || !got)
                return false;
            at += got; offset += got; bytes -= got;
        }
        return true;
    }
    void low_priority() const {
        if (!handle) return;
        FILE_IO_PRIORITY_HINT_INFO hint{};
        hint.PriorityHint = IoPriorityHintLow;
        SetFileInformationByHandle(static_cast<HANDLE>(handle), FileIoPriorityHintInfo, &hint, sizeof hint);
    }
    void close() {
        if (handle) CloseHandle(static_cast<HANDLE>(handle));
        handle = nullptr;
    }
#else
    bool open(const char *path) {
        close();
        fd = ::open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return false;
        struct stat st{};
        if (fstat(fd, &st) != 0) { close(); return false; }
        length = static_cast<u64>(st.st_size);
        return true;
    }
    bool read(u64 offset, void *out, u64 bytes) const {
        if (fd < 0) return false;
        auto *at = static_cast<u8 *>(out);
        while (bytes) {
            const ssize_t got = ::pread(fd, at, static_cast<size_t>(std::min<u64>(bytes, 1u << 30)), static_cast<off_t>(offset));
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) return false;
            at += got; offset += static_cast<u64>(got); bytes -= static_cast<u64>(got);
        }
        return true;
    }
    void low_priority() const {}
    void close() {
        if (fd >= 0) ::close(fd);
        fd = -1;
    }
#endif
    [[nodiscard]] u64 size() const { return length; }

private:
#if defined(_WIN32)
    void *handle{};
#else
    i32 fd{-1};
#endif
    u64 length{};
};

u32 le32(const u8 *p) {
    return static_cast<u32>(p[0]) | static_cast<u32>(p[1]) << 8 | static_cast<u32>(p[2]) << 16 | static_cast<u32>(p[3]) << 24;
}
u64 le64(const u8 *p) { return le32(p) | static_cast<u64>(le32(p + 4)) << 32; }

class plain_image final : public disc_image {
public:
    raw_file file;
    [[nodiscard]] u64 size() const override { return file.size(); }
    bool read(u64 offset, void *out, u64 bytes) const override {
        return offset <= file.size() && bytes <= file.size() - offset && file.read(offset, out, bytes);
    }
    void low_priority() const override { file.low_priority(); }
    [[nodiscard]] const char *kind() const override { return "ISO"; }
};

enum class codec { cci, cso, zso };

// One compressed file: its blocks' places (the index, one past the last block's end at its end) and how to undo them.
struct block_part {
    raw_file file;
    codec how{};
    u64 plain_bytes{};
    u32 block_bytes{};
    u32 shift{};
    std::vector<u32> index;

    [[nodiscard]] u64 place(u64 block) const { return static_cast<u64>(index[block] & 0x7fffffffu) << shift; }
    // CCI marks a compressed block; CSO and ZSO mark a stored one.
    [[nodiscard]] bool stored(u64 block, u64 stored_bytes) const {
        const bool marked = index[block] & 0x80000000u;
        if (how == codec::cci) return !marked;
        return marked || stored_bytes >= block_bytes;
    }
    [[nodiscard]] u64 blocks() const { return index.size() - 1; }
    [[nodiscard]] u64 plain_of(u64 block) const {
        return std::min<u64>(block_bytes, plain_bytes - block * block_bytes);
    }

    bool decode(u64 block, const u8 *in, u64 in_bytes, u8 *out) const {
        const u64 want = plain_of(block);
        if (stored(block, in_bytes)) {
            if (in_bytes < want) return false;
            std::memcpy(out, in, static_cast<size_t>(want));
            return true;
        }
        switch (how) {
        case codec::cci: {
            // The first byte: how many bytes of padding follow the compressed data.
            if (!in_bytes || static_cast<u64>(in[0]) + 1 > in_bytes) return false;
            return lz4_block_decode(in + 1, in_bytes - 1 - in[0], out, want);
        }
        case codec::zso: return lz4_block_decode(in, in_bytes, out, want);
        case codec::cso: {
            tinfl_decompressor inflater;
            tinfl_init(&inflater);
            size_t in_count = static_cast<size_t>(in_bytes), out_count = static_cast<size_t>(want);
            const tinfl_status status = tinfl_decompress(&inflater, in, &in_count, out, out, &out_count,
                                                         TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
            return (status == TINFL_STATUS_DONE || status == TINFL_STATUS_HAS_MORE_OUTPUT) && out_count == want;
        }
        }
        return false;
    }

    // Its plain bytes at offset: the blocks' stored bytes read a run at a time.
    bool read(u64 offset, u8 *out, u64 bytes) const {
        if (offset > plain_bytes || bytes > plain_bytes - offset) return false;
        constexpr u64 run_blocks = 64;
        std::vector<u8> stored_run, plain(block_bytes);
        while (bytes) {
            const u64 first = offset / block_bytes;
            const u64 last = std::min<u64>((offset + bytes - 1) / block_bytes, first + run_blocks - 1);
            const u64 from = place(first), to = place(last + 1);
            if (to < from || to > file.size()) return false;
            stored_run.resize(static_cast<size_t>(to - from));
            if (!stored_run.empty() && !file.read(from, stored_run.data(), stored_run.size())) return false;
            for (u64 block = first; block <= last; ++block) {
                const u64 at = place(block), end = place(block + 1);
                if (end < at) return false;
                const u64 start = block * block_bytes, inside = offset - start;
                const u64 take = std::min<u64>(plain_of(block) - inside, bytes);
                // A whole block goes straight to out.
                u8 *into = inside == 0 && take == plain_of(block) ? out : plain.data();
                if (!decode(block, stored_run.data() + (at - from), end - at, into)) return false;
                if (into != out) std::memcpy(out, plain.data() + inside, static_cast<size_t>(take));
                out += take; offset += take; bytes -= take;
            }
        }
        return true;
    }
};

class block_image final : public disc_image {
public:
    std::vector<std::unique_ptr<block_part>> parts;
    std::vector<u64> starts; // each part's first plain byte
    u64 total{};
    const char *name{};

    [[nodiscard]] u64 size() const override { return total; }
    bool read(u64 offset, void *out, u64 bytes) const override {
        if (offset > total || bytes > total - offset) return false;
        auto *at = static_cast<u8 *>(out);
        while (bytes) {
            const size_t p = static_cast<size_t>(std::upper_bound(starts.begin(), starts.end(), offset) - starts.begin()) - 1;
            const block_part &part = *parts[p];
            const u64 inside = offset - starts[p];
            const u64 take = std::min<u64>(part.plain_bytes - inside, bytes);
            if (!part.read(inside, at, take)) return false;
            at += take; offset += take; bytes -= take;
        }
        return true;
    }
    void low_priority() const override {
        for (const auto &part : parts) part->file.low_priority();
    }
    [[nodiscard]] const char *kind() const override { return name; }
};

// libchdr reads a hunk's compressed bytes on their own, a few KB at a time: on a hard drive, handles reading at once
// would seek between them for each.
struct chd_cursor {
    static constexpr u64 run_bytes = 256 * 1024;
    const raw_file *file{};
    u64 at{};
    std::vector<u8> run;
    u64 run_at{};
    bool read(void *out, u64 bytes) {
        if (bytes >= run_bytes) return file->read(at, out, bytes);
        if (at < run_at || at + bytes > run_at + run.size()) {
            run.resize(static_cast<size_t>(std::min<u64>(run_bytes, file->size() - at)));
            run_at = at;
            if (!file->read(run_at, run.data(), run.size())) {
                run.clear();
                return false;
            }
        }
        std::memcpy(out, run.data() + (at - run_at), static_cast<size_t>(bytes));
        return true;
    }
};
uint64_t chd_file_size(void *argp) { return static_cast<chd_cursor *>(argp)->file->size(); }
size_t chd_file_read(void *out, size_t size, size_t count, void *argp) {
    auto *cursor = static_cast<chd_cursor *>(argp);
    const u64 total = cursor->file->size();
    if (!size || cursor->at >= total) return 0;
    const u64 items = std::min<u64>(count, (total - cursor->at) / size);
    if (!items || !cursor->read(out, items * size)) return 0;
    cursor->at += items * size;
    return static_cast<size_t>(items);
}
int chd_file_close(void *argp) {
    delete static_cast<chd_cursor *>(argp);
    return 0;
}
int chd_file_seek(void *argp, int64_t offset, int whence) {
    auto *cursor = static_cast<chd_cursor *>(argp);
    const i64 from = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? static_cast<i64>(cursor->at) : static_cast<i64>(cursor->file->size());
    if (from + offset < 0) return -1;
    cursor->at = static_cast<u64>(from + offset);
    return 0;
}
const core_file_callbacks chd_callbacks{chd_file_size, chd_file_read, chd_file_close, chd_file_seek};

// libchdr closes the cursor with the handle, and when the open fails.
chd_file *open_chd_handle(const raw_file &file, chd_error &error) {
    chd_file *chd = nullptr;
    auto *cursor = new chd_cursor;
    cursor->file = &file;
    error = chd_open_core_file_callbacks(&chd_callbacks, cursor, CHD_OPEN_READ, nullptr, &chd);
    return error == CHDERR_NONE ? chd : nullptr;
}

bool chd_has(chd_file *chd, u32 tag) {
    char data[16];
    u32 bytes = 0, found = 0;
    u8 flags = 0;
    return chd_get_metadata(chd, tag, 0, data, sizeof data, &bytes, &found, &flags) == CHDERR_NONE;
}

chd_holds chd_kind(chd_file *chd) {
    if (chd_has(chd, DVD_METADATA_TAG)) return chd_holds::dvd;
    for (const u32 tag : {CDROM_TRACK_METADATA2_TAG, CDROM_TRACK_METADATA_TAG, CDROM_OLD_METADATA_TAG,
                          GDROM_TRACK_METADATA_TAG, GDROM_OLD_METADATA_TAG})
        if (chd_has(chd, tag)) return chd_holds::cd;
    return chd_holds::other;
}

// chd_read is not reentrant on one handle.
class chd_image final : public disc_image {
public:
    raw_file file;
    u64 total{};
    u32 hunk_bytes{}, hunks{};

    ~chd_image() override {
        {
            const std::lock_guard<std::mutex> hold(lock);
            stopping = true;
        }
        ahead_wake.notify_all();
        if (ahead.joinable()) ahead.join();
        for (chd_file *chd : idle) chd_close(chd);
    }
    [[nodiscard]] u64 size() const override { return total; }
    [[nodiscard]] const char *kind() const override { return "CHD"; }
    void low_priority() const override {
        file.low_priority();
        background.store(true, std::memory_order_relaxed);
    }

    bool open(const char *path, std::string &error) {
        if (!file.open(path)) { error = "cannot open it"; return false; }
        chd_error failed{};
        chd_file *chd = open_chd_handle(file, failed);
        if (!chd) { error = std::string("not a CHD that opens (") + chd_error_string(failed) + ")"; return false; }
        const chd_header &header = *chd_get_header(chd);
        const chd_holds holds = chd_kind(chd);
        if (holds != chd_holds::dvd) error = holds == chd_holds::cd ? "a CD's CHD (its tracks), not a DVD's"
                                                                    : "a CHD with no DVD in it (chdman createdvd makes one)";
        else if (header.flags & CHDFLAGS_HAS_PARENT) error = "a CHD that needs its parent CHD, which is not read";
        else if (header.unitbytes != sector || !header.hunkbytes || header.hunkbytes % sector || !header.logicalbytes ||
                 header.logicalbytes % sector)
            error = "its header makes no sense for a DVD";
        if (!error.empty()) {
            chd_close(chd);
            return false;
        }
        hunk_bytes = header.hunkbytes;
        hunks = header.totalhunks;
        total = header.logicalbytes;
        if (static_cast<u64>(hunks) * hunk_bytes < total) {
            chd_close(chd);
            error = "its hunks hold less than its size";
            return false;
        }
        idle.push_back(chd);
        opened = 1;
        keep = std::max<u64>(stream_bytes / hunk_bytes, 8);
        return true;
    }

    bool read(u64 offset, void *out, u64 bytes) const override {
        if (offset > total || bytes > total - offset) return false;
        auto *into = static_cast<u8 *>(out);
        // A large read the machine waits for (a load before the start) is split between threads, a run of hunks each.
        const u32 threads = std::min<u32>(most_handles, std::max(1u, std::thread::hardware_concurrency()));
        bool good = true;
        if (threads > 1 && bytes >= split_least && !background.load(std::memory_order_relaxed)) {
            const u64 share = (bytes / threads + hunk_bytes - 1) / hunk_bytes * hunk_bytes;
            std::vector<std::thread> helpers;
            std::atomic<bool> all{true};
            for (u64 from = share; from < bytes; from += share) {
                const u64 n = std::min(share, bytes - from);
                helpers.emplace_back([&, from, n] {
                    if (!read_run(offset + from, into + from, n)) all = false;
                });
            }
            good = read_run(offset, into, std::min(share, bytes));
            for (std::thread &helper : helpers) helper.join();
            good = good && all.load();
        } else good = read_run(offset, into, bytes);
        if (good && ahead_on.load(std::memory_order_acquire)) {
            next_read.store((offset + bytes) / hunk_bytes, std::memory_order_relaxed);
            ahead_wake.notify_one();
        }
        return good;
    }

    bool read_ahead(u64 most_bytes) const override {
        const std::lock_guard<std::mutex> hold(lock);
        if (ahead.joinable()) return true;
        window = std::max<u64>(most_bytes / hunk_bytes, 1);
        keep += window;
        ahead = std::thread([this] { run_ahead(); });
        ahead_on.store(true, std::memory_order_release);
        return true;
    }

private:
    static constexpr u64 sector = 2048;
    static constexpr u64 stream_bytes = static_cast<u64>(16) << 20;
    static constexpr u64 split_least = static_cast<u64>(1) << 20;
    // libchdr decodes the map into each handle: some 20 MB for a DVD in 4 KB hunks.
    static constexpr u32 most_handles = 3;

    mutable std::mutex lock;
    mutable std::condition_variable handle_free, ahead_wake;
    mutable std::vector<chd_file *> idle;
    mutable u32 opened{};
    mutable std::list<std::pair<u32, std::vector<u8>>> kept;
    mutable std::unordered_map<u32, decltype(kept)::iterator> where;
    mutable u64 keep{};
    mutable u64 window{};
    mutable std::atomic<u64> next_read{};
    mutable std::thread ahead;
    mutable std::atomic<bool> ahead_on{};
    mutable bool stopping{};
    mutable std::atomic<bool> said{};
    mutable std::atomic<bool> background{};

    bool read_run(u64 offset, u8 *into, u64 bytes) const {
        while (bytes) {
            const u64 hunk = offset / hunk_bytes, inside = offset % hunk_bytes;
            const u64 take = std::min<u64>(hunk_bytes - inside, bytes);
            if (!fetch(static_cast<u32>(hunk), inside, into, take)) return false;
            into += take; offset += take; bytes -= take;
        }
        return true;
    }

    chd_file *take_handle() const {
        std::unique_lock<std::mutex> hold(lock);
        while (idle.empty()) {
            if (opened < most_handles) {
                ++opened;
                hold.unlock();
                chd_error failed{};
                if (chd_file *chd = open_chd_handle(file, failed)) return chd;
                hold.lock();
                --opened;
                if (!opened) return nullptr;
            }
            handle_free.wait(hold);
        }
        chd_file *chd = idle.back();
        idle.pop_back();
        return chd;
    }
    void give_handle(chd_file *chd) const {
        {
            const std::lock_guard<std::mutex> hold(lock);
            idle.push_back(chd);
        }
        handle_free.notify_one();
    }
    bool decode(u32 hunk, u8 *out) const {
        chd_file *chd = take_handle();
        if (!chd) return false;
        const chd_error failed = chd_read(chd, hunk, out);
        give_handle(chd);
        if (failed == CHDERR_NONE) return true;
        if (!said.exchange(true))
            std::fprintf(stderr, "[disc] CHD: hunk %u does not decompress (%s)\n", hunk, chd_error_string(failed));
        return false;
    }
    bool copy_kept(u32 hunk, u64 inside, u8 *out, u64 bytes) const {
        const auto found = where.find(hunk);
        if (found == where.end()) return false;
        kept.splice(kept.begin(), kept, found->second);
        std::memcpy(out, found->second->second.data() + inside, static_cast<size_t>(bytes));
        return true;
    }
    void keep_hunk(u32 hunk, std::vector<u8> &&bytes) const {
        if (where.count(hunk)) return;
        if (kept.size() >= keep) {
            where.erase(kept.back().first);
            kept.pop_back();
        }
        kept.emplace_front(hunk, std::move(bytes));
        where[hunk] = kept.begin();
    }
    bool fetch(u32 hunk, u64 inside, u8 *out, u64 bytes) const {
        {
            const std::lock_guard<std::mutex> hold(lock);
            if (copy_kept(hunk, inside, out, bytes)) return true;
        }
        if (bytes == hunk_bytes) return decode(hunk, out);
        std::vector<u8> plain(hunk_bytes);
        if (!decode(hunk, plain.data())) return false;
        std::memcpy(out, plain.data() + inside, static_cast<size_t>(bytes));
        const std::lock_guard<std::mutex> hold(lock);
        keep_hunk(hunk, std::move(plain));
        return true;
    }
    void run_ahead() const {
        u64 from = ~0ull, next = 0;
        std::vector<u8> plain;
        std::unique_lock<std::mutex> hold(lock);
        while (!stopping) {
            const u64 asked = next_read.load(std::memory_order_relaxed);
            if (asked != from && (asked < from || asked >= next)) next = asked;
            from = asked;
            if (next >= hunks || next >= from + window) {
                ahead_wake.wait_for(hold, std::chrono::milliseconds(50));
                continue;
            }
            const u32 hunk = static_cast<u32>(next++);
            if (where.count(hunk)) continue;
            hold.unlock();
            plain.resize(hunk_bytes);
            const bool good = decode(hunk, plain.data());
            hold.lock();
            if (good) keep_hunk(hunk, std::move(plain));
        }
    }
};

bool ends_with_ci(std::string_view text, std::string_view tail) {
    if (tail.size() > text.size()) return false;
    for (size_t i = 0; i < tail.size(); ++i) {
        char c = text[text.size() - tail.size() + i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
        if (c != tail[i]) return false;
    }
    return true;
}

// One part, its header read: CCIM, CISO or ZISO.
std::unique_ptr<block_part> open_part(const char *path, std::string &error) {
    auto part = std::make_unique<block_part>();
    if (!part->file.open(path)) { error = "cannot open it"; return nullptr; }
    u8 header[32]{};
    if (part->file.size() < sizeof header || !part->file.read(0, header, sizeof header)) {
        error = "too short for its header";
        return nullptr;
    }
    u64 index_at{};
    if (!std::memcmp(header, "CCIM", 4)) {
        // Header bytes, plain bytes, the index's place, block bytes, version, the index's alignment (a shift).
        part->how = codec::cci;
        part->plain_bytes = le64(header + 8);
        index_at = le64(header + 16);
        part->block_bytes = le32(header + 24);
        part->shift = header[29];
    } else if (!std::memcmp(header, "CISO", 4) || !std::memcmp(header, "ZISO", 4)) {
        // Header bytes, plain bytes, block bytes, version, the index's alignment; the index after the 24 bytes.
        part->how = header[0] == 'C' ? codec::cso : codec::zso;
        part->plain_bytes = le64(header + 8);
        part->block_bytes = le32(header + 16);
        part->shift = header[21];
        if (part->how == codec::cso && header[20] > 1) { error = "a CSO of version 2, not read yet"; return nullptr; }
        index_at = 24;
    } else {
        error = "not a compressed disc image";
        return nullptr;
    }
    const u32 bs = part->block_bytes;
    if (bs < 512 || bs > (1u << 20) || (bs & (bs - 1)) || part->shift > 16 || !part->plain_bytes) {
        error = "its header makes no sense";
        return nullptr;
    }
    const u64 blocks = (part->plain_bytes + bs - 1) / bs;
    const u64 index_bytes = (blocks + 1) * 4;
    if (index_at > part->file.size() || index_bytes > part->file.size() - index_at) {
        error = "its index runs past its end";
        return nullptr;
    }
    std::vector<u8> raw(static_cast<size_t>(index_bytes));
    if (!part->file.read(index_at, raw.data(), raw.size())) { error = "cannot read its index"; return nullptr; }
    part->index.resize(static_cast<size_t>(blocks + 1));
    for (u64 i = 0; i <= blocks; ++i) part->index[i] = le32(raw.data() + i * 4);
    for (u64 i = 0; i < blocks; ++i)
        if (part->place(i + 1) < part->place(i) || part->place(i + 1) > part->file.size()) {
            error = "its index is damaged";
            return nullptr;
        }
    return part;
}
}

bool compressed_disc_name(const char *path) {
    return ends_with_ci(path, ".cci") || ends_with_ci(path, ".cso") || ends_with_ci(path, ".zso");
}

// A version 5 header names its first metadata entry at 30h; each entry is its tag, its flags and length, and the next
// one's place, all big-endian. libchdr's open decodes the whole map first. DVD metadata came with version 5.
chd_holds chd_contents(const char *path) {
    raw_file file;
    if (!file.open(path)) return chd_holds::unreadable;
    const auto be32 = [](const u8 *p) { return static_cast<u32>(p[0]) << 24 | static_cast<u32>(p[1]) << 16 | static_cast<u32>(p[2]) << 8 | p[3]; };
    const auto be64 = [&](const u8 *p) { return static_cast<u64>(be32(p)) << 32 | be32(p + 4); };
    u8 header[0x38]{};
    if (file.size() < sizeof header || !file.read(0, header, sizeof header) || std::memcmp(header, "MComprHD", 8))
        return chd_holds::unreadable;
    if (be32(header + 12) != 5) {
        chd_error failed{};
        chd_file *chd = open_chd_handle(file, failed);
        if (!chd) return chd_holds::unreadable;
        const chd_holds holds = chd_kind(chd);
        chd_close(chd);
        return holds;
    }
    chd_holds holds = chd_holds::other;
    u64 at = be64(header + 0x30);
    for (u32 n = 0; at && n < 4096; ++n) {
        u8 entry[16];
        if (at > file.size() || file.size() - at < sizeof entry || !file.read(at, entry, sizeof entry)) break;
        switch (be32(entry)) {
        case DVD_METADATA_TAG: return chd_holds::dvd;
        case CDROM_TRACK_METADATA2_TAG: case CDROM_TRACK_METADATA_TAG: case CDROM_OLD_METADATA_TAG:
        case GDROM_TRACK_METADATA_TAG: case GDROM_OLD_METADATA_TAG: holds = chd_holds::cd; break;
        default: break;
        }
        at = be64(entry + 8);
    }
    return holds;
}

std::unique_ptr<disc_image> open_disc_image(const char *path, std::string &error) {
    if (ends_with_ci(path, ".chd")) {
        auto image = std::make_unique<chd_image>();
        if (!image->open(path, error)) return nullptr;
        return image;
    }
    if (!compressed_disc_name(path)) {
        auto image = std::make_unique<plain_image>();
        if (!image->file.open(path)) { error = "cannot open it"; return nullptr; }
        return image;
    }
    auto image = std::make_unique<block_image>();
    // A split CCI: NAME.1.cci, NAME.2.cci, ... one image.
    std::vector<std::string> paths{path};
    const std::string_view whole(path);
    if (ends_with_ci(whole, ".1.cci")) {
        const std::string stem(whole.substr(0, whole.size() - 6));
        std::error_code ec;
        for (int n = 2;; ++n) {
            std::string next = stem + "." + std::to_string(n) + std::string(whole.substr(whole.size() - 4));
            if (!std::filesystem::is_regular_file(next, ec)) break;
            paths.push_back(std::move(next));
        }
    }
    for (const std::string &part_path : paths) {
        std::unique_ptr<block_part> part = open_part(part_path.c_str(), error);
        if (!part) {
            if (paths.size() > 1) error = std::filesystem::path(part_path).filename().string() + ": " + error;
            return nullptr;
        }
        if (!image->parts.empty() && part->how != image->parts.front()->how) {
            error = "its parts are of different kinds";
            return nullptr;
        }
        image->starts.push_back(image->total);
        image->total += part->plain_bytes;
        image->parts.push_back(std::move(part));
    }
    switch (image->parts.front()->how) {
    case codec::cci: image->name = "CCI"; break;
    case codec::cso: image->name = "CSO"; break;
    case codec::zso: image->name = "ZSO"; break;
    }
    return image;
}

// LZ4's block format: sequences of a token (literals' count in its high four bits, the match's length less four in
// its low four, fifteen in either continued by bytes added on until one under 255), the literals, then the match's
// offset back (two bytes, little-endian) and its copy, which may overlap what it copies. The last sequence has
// literals only.
bool lz4_block_decode(const u8 *in, u64 in_bytes, u8 *out, u64 out_bytes) {
    const u8 *ip = in, *const ip_end = in + in_bytes;
    u64 op = 0;
    const auto length = [&](u64 base) -> u64 {
        u64 n = base;
        if (base != 15) return n;
        for (;;) {
            if (ip >= ip_end) return ~0ull;
            const u8 more = *ip++;
            n += more;
            if (more != 255) return n;
        }
    };
    while (ip < ip_end) {
        const u8 token = *ip++;
        const u64 literals = length(token >> 4);
        if (literals == ~0ull || literals > static_cast<u64>(ip_end - ip) || literals > out_bytes - op) return false;
        std::memcpy(out + op, ip, static_cast<size_t>(literals));
        ip += literals;
        op += literals;
        if (ip >= ip_end) break;
        if (ip_end - ip < 2) return false;
        const u64 back = static_cast<u64>(ip[0]) | static_cast<u64>(ip[1]) << 8;
        ip += 2;
        if (!back || back > op) return false;
        const u64 match = length(token & 15);
        if (match == ~0ull) return false;
        const u64 count = match + 4;
        if (count > out_bytes - op) return false;
        for (u64 i = 0; i < count; ++i, ++op) out[op] = out[op - back];
    }
    return op == out_bytes;
}
