#include "folder_disc.h"
#include "raw_file.h"
#include "helpers/disc_layout.h"

#include <cstring>
#include <list>
#include <mutex>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace {
constexpr u64 SECTOR = 2048, DESCRIPTOR = 32;
constexpr char SIGNATURE[] = "MICROSOFT*XBOX*MEDIA"; // at both ends of the descriptor's sector
constexpr size_t SIGNATURE_BYTES = sizeof SIGNATURE - 1, ROOT_SECTOR = 0x14, ROOT_BYTES = 0x18, SECOND_SIGNATURE = 0x7ec;
constexpr u8 A_DIRECTORY = 0x10, A_FILE = 0x80;
constexpr u64 MOST_BYTES = u64{1} << 43; // (sectors are numbered in 32 bits)

u64 sectors(u64 bytes) { return (bytes + SECTOR - 1) / SECTOR; }

void put16(u8 *p, u32 v) { p[0] = static_cast<u8>(v), p[1] = static_cast<u8>(v >> 8); }

void put32(u8 *p, u64 v) {
    for (u32 i = 0; i < 4; ++i) p[i] = static_cast<u8>(v >> (8 * i));
}

// A name as the system compares names: its letters as capitals.
std::string capitals(std::string_view name) {
    std::string out(name);
    for (char &c : out)
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    return out;
}

// What a computer leaves in folders, and no disc had.
bool left_by_the_computer(const std::string &name) {
    const std::string n = capitals(name);
    return n == ".DS_STORE" || n == "THUMBS.DB" || n == "DESKTOP.INI" || n.starts_with("._");
}

struct node {
    std::string name;
    fs::path path; // a file's
    std::vector<node> inside;
    bool directory{};
    u64 sector{}, bytes{}; // (a directory's: its table's)
};

bool refuse(std::string &error, std::string why) {
    error = std::move(why);
    return false;
}

bool read_folder(const fs::path &folder, node &into, u32 depth, std::string &error) {
    if (depth > 32) return refuse(error, "its folders are too deep");
    std::error_code ec;
    fs::directory_iterator it(folder, ec);
    if (ec) return refuse(error, "the folder " + folder.filename().string() + " cannot be read");
    for (const fs::directory_iterator end; it != end; it.increment(ec)) {
        if (ec) return refuse(error, "the folder " + folder.filename().string() + " cannot be read");
        node n;
        n.name = it->path().filename().string();
        if (left_by_the_computer(n.name)) continue;
        if (n.name.size() > 255 || std::any_of(n.name.begin(), n.name.end(), [](char c) { return static_cast<u8>(c) >= 0x80; }))
            return refuse(error, "a disc cannot hold the name " + n.name);
        n.directory = it->is_directory(ec);
        if (n.directory) {
            if (!read_folder(it->path(), n, depth + 1, error)) return false;
        } else {
            n.bytes = it->file_size(ec);
            if (ec) return refuse(error, n.name + " cannot be read");
            if (n.bytes >> 32) return refuse(error, n.name + " is larger than 4 GB, which a disc cannot hold");
            n.path = it->path();
        }
        into.inside.push_back(std::move(n));
    }
    std::sort(into.inside.begin(), into.inside.end(), [](const node &a, const node &b) { return capitals(a.name) < capitals(b.name); });
    for (size_t i = 1; i < into.inside.size(); ++i)
        if (capitals(into.inside[i].name) == capitals(into.inside[i - 1].name))
            return refuse(error, into.inside[i - 1].name + " and " + into.inside[i].name + " are one name to the console");
    return true;
}

// A directory's table: a binary tree of its entries by their names, each at a multiple of four bytes and none across two sectors (the
// rest of a sector FFh). An entry: where in the table those before it and those after it begin (in fours, 0: none), its first sector, its
// bytes, its attributes, its name's length, the name.
struct table {
    struct entry {
        size_t of{};
        u64 at{};
        size_t before{SIZE_MAX}, after{SIZE_MAX}; // (entries)
    };
    std::vector<entry> entries;
    u64 bytes{};

    explicit table(const node &directory) {
        if (!directory.inside.empty()) add(directory, 0, directory.inside.size());
    }
    static u64 entry_bytes(const node &n) { return (14 + n.name.size() + 3) & ~u64{3}; }

    size_t add(const node &directory, size_t from, size_t to) {
        const size_t middle = from + (to - from) / 2, self = entries.size();
        const u64 size = entry_bytes(directory.inside[middle]);
        if (bytes % SECTOR + size > SECTOR) bytes = sectors(bytes) * SECTOR;
        entries.push_back({middle, bytes});
        bytes += size;
        if (middle > from) {
            const size_t before = add(directory, from, middle);
            entries[self].before = before;
        }
        if (middle + 1 < to) {
            const size_t after = add(directory, middle + 1, to);
            entries[self].after = after;
        }
        return self;
    }
    void write(const node &directory, u8 *out) const {
        std::memset(out, 0xff, sectors(bytes) * SECTOR);
        for (const entry &e : entries) {
            const node &n = directory.inside[e.of];
            u8 *const p = out + e.at;
            put16(p, e.before == SIZE_MAX ? 0 : static_cast<u32>(entries[e.before].at / 4));
            put16(p + 2, e.after == SIZE_MAX ? 0 : static_cast<u32>(entries[e.after].at / 4));
            put32(p + 4, n.sector);
            put32(p + 8, n.bytes);
            p[12] = n.directory ? A_DIRECTORY : A_FILE;
            p[13] = static_cast<u8>(n.name.size());
            std::memcpy(p + 14, n.name.data(), n.name.size());
        }
    }
};

class folder_disc final : public disc_image {
public:
    bool open(const fs::path &folder, std::string &error) {
        node root;
        root.directory = true;
        if (!read_folder(folder, root, 0, error)) return false;
        if (root.inside.empty()) return refuse(error, "the folder is empty");
        // The descriptor, the directories' tables, then the files.
        u64 next = DESCRIPTOR + 1;
        if (!place_tables(root, next, error)) return false;
        made->head.resize(next * SECTOR);
        u8 *const d = made->head.data() + DESCRIPTOR * SECTOR;
        std::memcpy(d, SIGNATURE, SIGNATURE_BYTES);
        std::memcpy(d + SECOND_SIGNATURE, SIGNATURE, SIGNATURE_BYTES);
        put32(d + ROOT_SECTOR, root.sector);
        put32(d + ROOT_BYTES, root.bytes);
        place_files(root, next);
        write_tables(root);
        made->bytes = aligned(next) * SECTOR;
        return made->bytes <= MOST_BYTES || refuse(error, "the folder holds more than a disc can");
    }
    [[nodiscard]] u64 size() const override { return made->bytes; }
    [[nodiscard]] std::shared_ptr<const disc_layout> layout() const override { return made; }
    [[nodiscard]] const char *kind() const override { return "folder"; }

    bool read(u64 offset, void *out, u64 bytes) const override {
        if (offset > made->bytes || bytes > made->bytes - offset) return false;
        auto *to = static_cast<u8 *>(out);
        const std::vector<u8> &head = made->head;
        const auto &files = made->files;
        while (bytes) {
            u64 n = bytes;
            if (offset < head.size()) {
                n = std::min(n, head.size() - offset);
                std::memcpy(to, head.data() + offset, n);
            } else {
                // (The files lie one after another: the last that begins by here, and the place where the next one does.)
                const auto after = std::upper_bound(files.begin(), files.end(), offset, [](u64 at, const disc_layout::file &f) { return at < f.at; });
                n = std::min(n, (after == files.end() ? made->bytes : after->at) - offset);
                const disc_layout::file *const f = after == files.begin() ? nullptr : &*std::prev(after);
                const u64 in = f ? offset - f->at : 0, held = f && in < f->bytes ? std::min(n, f->bytes - in) : 0;
                if (held && !read_file(static_cast<size_t>(f - files.data()), in, to, held)) return false;
                std::memset(to + held, 0, n - held);
            }
            to += n, offset += n, bytes -= n;
        }
        return true;
    }

private:
    std::shared_ptr<disc_layout> made = std::make_shared<disc_layout>();

    // The next sector a file may begin at.
    static u64 aligned(u64 sector) { return (sector + disc_layout::ALIGNMENT / SECTOR - 1) / (disc_layout::ALIGNMENT / SECTOR) * (disc_layout::ALIGNMENT / SECTOR); }

    // The files open, the last used first: a game may have thousands.
    static constexpr size_t MOST_OPEN = 64;
    mutable std::mutex opening;
    mutable std::list<std::pair<size_t, std::shared_ptr<raw_file>>> open_files;

    bool place_tables(node &directory, u64 &next, std::string &error) {
        const table t(directory);
        // (An empty one has no table: no sector, no bytes.)
        directory.bytes = sectors(t.bytes) * SECTOR;
        directory.sector = directory.bytes ? next : 0;
        if (directory.bytes > 4 * 0xffffu) return refuse(error, "a folder in it holds more files than a disc's can");
        next += directory.bytes / SECTOR;
        for (node &n : directory.inside)
            if (n.directory && !place_tables(n, next, error)) return false;
        return true;
    }
    void place_files(node &directory, u64 &next) {
        for (node &n : directory.inside) {
            if (n.directory) {
                place_files(n, next);
                continue;
            }
            n.sector = n.bytes ? aligned(next) : 0;
            if (!n.bytes) continue;
            made->files.push_back({n.sector * SECTOR, n.bytes, n.path.string()});
            next = n.sector + sectors(n.bytes);
        }
    }
    void write_tables(const node &directory) {
        if (directory.bytes) table(directory).write(directory, made->head.data() + directory.sector * SECTOR);
        for (const node &n : directory.inside)
            if (n.directory) write_tables(n);
    }
    bool read_file(size_t n, u64 at, u8 *to, u64 bytes) const {
        std::shared_ptr<raw_file> f;
        {
            const std::lock_guard held(opening);
            const auto have = std::find_if(open_files.begin(), open_files.end(), [&](const auto &e) { return e.first == n; });
            if (have != open_files.end()) {
                open_files.splice(open_files.begin(), open_files, have);
            } else {
                auto opened = std::make_shared<raw_file>();
                if (!opened->open(made->files[n].path.c_str())) return false;
                open_files.emplace_front(n, std::move(opened));
                if (open_files.size() > MOST_OPEN) open_files.pop_back();
            }
            f = open_files.front().second;
        }
        return f->read(at, to, bytes);
    }
};
} // namespace

std::unique_ptr<disc_image> open_folder_disc(const fs::path &folder, std::string &error) {
    auto disc = std::make_unique<folder_disc>();
    if (!disc->open(folder, error)) return nullptr;
    return disc;
}

static bool starts_a_game(const fs::path &file) {
    const std::string n = capitals(file.filename().string());
    return n == "DEFAULT.XEX" || n == "DEFAULT.XBE";
}

fs::path game_program(const fs::path &folder) {
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
        if (starts_a_game(it->path()) && it->is_regular_file(ec)) return it->path();
    return {};
}

fs::path game_files_folder(const fs::path &picked) {
    std::error_code ec;
    if (fs::is_regular_file(picked, ec)) return starts_a_game(picked) ? picked.parent_path() : fs::path{};
    return fs::is_directory(picked, ec) && !game_program(picked).empty() ? picked : fs::path{};
}

// One folder's name and another's: on Windows the same in capitals and small letters, a drive's letter too.
static bool same_name(const fs::path &a, const fs::path &b) {
#ifdef _WIN32
    return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
#else
    return a == b;
#endif
}

std::string folder_game_name(const fs::path &folder, const std::vector<std::string> &games_folders) {
    const auto whole = [](const fs::path &p) {
        std::error_code ec;
        const fs::path a = fs::absolute(p, ec).lexically_normal();
        return a.has_filename() ? a : a.parent_path(); // (without a last separator)
    };
    const fs::path game = whole(folder);
    std::string name = game.filename().generic_string();
    for (const std::string &root : games_folders) {
        const fs::path above = whole(root);
        auto at = game.begin(), part = above.begin();
        while (at != game.end() && part != above.end() && same_name(*at, *part)) ++at, ++part;
        if (part != above.end() || at == game.end()) continue; // not in it, or it itself
        fs::path under;
        for (; at != game.end(); ++at) under /= *at;
        if (std::string longer = under.generic_string(); longer.size() > name.size()) name = std::move(longer);
    }
    return name;
}
