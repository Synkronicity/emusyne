#include "zip_entry.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>

#include "miniz.h"

namespace zip_entry {

namespace {

constexpr u64 CHECKPOINT = u64{4} << 20;
constexpr size_t INPUT_BYTES = size_t{32} << 10;

int seek(std::FILE *f, u64 at) {
#ifdef _WIN32
    return _fseeki64(f, static_cast<__int64>(at), SEEK_SET);
#else
    return fseeko(f, static_cast<off_t>(at), SEEK_SET);
#endif
}

// miniz's reader of the archive's directory, over a file opened here (its name as the other readers' here).
struct directory {
    std::FILE *f{};
    mz_zip_archive zip{};
    bool ok{};
    explicit directory(const std::string &path) {
        const std::filesystem::path file(path);
        std::error_code ec;
        const u64 bytes = std::filesystem::file_size(file, ec);
        if (ec || bytes < 22) return;
        f = std::fopen(file.string().c_str(), "rb");
        ok = f && mz_zip_reader_init_cfile(&zip, f, bytes, MZ_ZIP_FLAG_DO_NOT_SORT_CENTRAL_DIRECTORY);
    }
    ~directory() {
        if (ok) mz_zip_reader_end(&zip);
        if (f) std::fclose(f);
    }
    bool stat(u32 index, mz_zip_archive_file_stat &s) {
        return mz_zip_reader_file_stat(&zip, index, &s) && !s.m_is_directory && !s.m_is_encrypted && s.m_is_supported &&
               (s.m_method == 0 || s.m_method == MZ_DEFLATED);
    }
};

} // namespace

bool list(const std::string &zip_path, std::vector<listed> &out) {
    out.clear();
    directory d(zip_path);
    if (!d.ok) return false;
    const u32 count = mz_zip_reader_get_num_files(&d.zip);
    for (u32 i = 0; i < count; ++i) {
        mz_zip_archive_file_stat s{};
        if (!d.stat(i, s)) continue;
        out.push_back({i, s.m_filename, s.m_uncomp_size});
        for (char &c : out.back().path)
            if (c == '\\') c = '/';
    }
    return true;
}

// The unpacked bytes made last are in the window, `made` of them from window_at: the file's from `at`.
struct file::inflater {
    tinfl_decompressor state{};
    std::array<u8, TINFL_LZ_DICT_SIZE> window{};
    size_t window_at{}, made{};
    u64 at{};
    u64 packed_at{}; // the packed bytes taken
    bool ended{};
};

file::file() = default;

file::~file() {
    if (archive) std::fclose(archive);
}

bool file::open(const std::string &zip_path, u32 index) {
    if (archive) std::fclose(archive);
    archive = nullptr;
    now.reset();
    kept.clear();
    u64 header_at = 0;
    {
        directory d(zip_path);
        mz_zip_archive_file_stat s{};
        if (!d.ok || !d.stat(index, s)) return false;
        header_at = s.m_local_header_ofs, packed_bytes = s.m_comp_size, bytes = s.m_uncomp_size, stored = s.m_method == 0;
    }
    archive = std::fopen(std::filesystem::path(zip_path).string().c_str(), "rb");
    // The data is after the file's own header, whose name and extra field may be other lengths than the directory's.
    u8 head[30];
    if (!archive || seek(archive, header_at) || std::fread(head, 1, sizeof head, archive) != sizeof head || std::memcmp(head, "PK\3\4", 4) ||
        (stored && packed_bytes != bytes))
        return false;
    data_at = header_at + sizeof head + (head[26] | head[27] << 8) + (head[28] | head[29] << 8);
    return true;
}

// The state to go on from for a read at `offset`: the present one, or the last one kept before it.
bool file::start_at(u64 offset) {
    const inflater *from = nullptr;
    for (const auto &k : kept)
        if (k->at <= offset) from = k.get();
    if (now && now->at <= offset && (!from || from->at <= now->at)) return true;
    if (from) {
        now = std::make_unique<inflater>(*from);
        return true;
    }
    now = std::make_unique<inflater>();
    tinfl_init(&now->state);
    return true;
}

bool file::inflate_more() {
    inflater &z = *now;
    if (z.ended) return false;
    if (z.at + z.made >= (kept.empty() ? 0 : kept.back()->at) + CHECKPOINT) kept.push_back(std::make_unique<inflater>(z));
    const size_t to = (z.window_at + z.made) % z.window.size();
    std::array<u8, INPUT_BYTES> in;
    if (seek(archive, data_at + z.packed_at)) return false;
    for (;;) {
        const size_t give = static_cast<size_t>(std::min<u64>(in.size(), packed_bytes - z.packed_at));
        if (std::fread(in.data(), 1, give, archive) != give) return false;
        size_t taken = give, made = z.window.size() - to;
        const tinfl_status status = tinfl_decompress(&z.state, in.data(), &taken, z.window.data(), z.window.data() + to, &made,
                                                     z.packed_at + give < packed_bytes ? TINFL_FLAG_HAS_MORE_INPUT : 0);
        z.packed_at += taken;
        if (status < TINFL_STATUS_DONE) return false;
        z.ended = status == TINFL_STATUS_DONE;
        if (made) {
            z.at += z.made, z.window_at = to, z.made = made;
            return true;
        }
        if (z.ended || z.packed_at >= packed_bytes || seek(archive, data_at + z.packed_at)) return false;
    }
}

bool file::read(u64 offset, std::span<u8> out) {
    if (!archive || offset > bytes || out.size() > bytes - offset) return false;
    if (stored) return !seek(archive, data_at + offset) && std::fread(out.data(), 1, out.size(), archive) == out.size();
    if (out.empty()) return true;
    if (!start_at(offset)) return false;
    while (!out.empty()) {
        if (offset >= now->at + now->made) {
            if (!inflate_more()) return false;
            continue;
        }
        const size_t skip = static_cast<size_t>(offset - now->at), take = std::min(now->made - skip, out.size());
        std::memcpy(out.data(), now->window.data() + now->window_at + skip, take);
        out = out.subspan(take), offset += take;
    }
    return true;
}

} // namespace zip_entry
