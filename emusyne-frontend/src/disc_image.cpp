#include "disc_image.h"
#include "miniz_tinfl.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string_view>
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

std::unique_ptr<disc_image> open_disc_image(const char *path, std::string &error) {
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
