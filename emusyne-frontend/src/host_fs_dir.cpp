#include "host_fs_dir.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::string to_83(const std::string &in, u32 dupe)
{
    std::string stem = in, ext;
    size_t dot = in.find_last_of('.');
    if (dot != std::string::npos && dot != 0) { stem = in.substr(0, dot); ext = in.substr(dot + 1); }
    auto clean = [](const std::string &s, size_t n) {
        std::string o;
        for (char c : s) {
            if (o.size() >= n) break;
            u8 u = static_cast<u8>(c);
            if (u >= 'a' && u <= 'z') u = static_cast<u8>(u - 32);
            else if (!((u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || strchr("!#$%&'()-@^_`{}~", u)))
                u = '_';
            o.push_back(static_cast<char>(u));
        }
        return o;
    };
    std::string s = clean(stem, 8), e = clean(ext, 3);
    if (dupe) {
        char tail[8];
        snprintf(tail, sizeof tail, "~%u", dupe);
        size_t keep = s.size() > 8 - strlen(tail) ? 8 - strlen(tail) : s.size();
        s = s.substr(0, keep) + tail;
    }
    return e.empty() ? s : s + "." + e;
}

// DOS wildcards: '*' swallows the rest of the field, '?' matches one character. Matched against the
// 8.3 name with the dot split out, which is how DOS itself does it.
bool wildcard_match(const std::string &name, const std::string &pat)
{
    auto split = [](const std::string &s, std::string &a, std::string &b) {
        size_t d = s.find('.');
        if (d == std::string::npos) { a = s; b = ""; } else { a = s.substr(0, d); b = s.substr(d + 1); }
    };
    // In a DOS template '?' is padding as much as a wildcard: it matches one character OR the end
    // of the field, which is why "HELLO" matches "????????".
    auto field = [](const std::string &n, const std::string &p) {
        size_t i = 0;
        for (size_t j = 0; j < p.size(); j++) {
            if (p[j] == '*') return true;
            if (i >= n.size()) {
                if (p[j] == '?') continue;
                return false;
            }
            if (p[j] != '?' && p[j] != n[i]) return false;
            i++;
        }
        return i == n.size();
    };
    std::string ns, ne, ps, pe;
    split(name, ns, ne);
    split(pat, ps, pe);
    if (pat.find('.') == std::string::npos && pat.find('*') != std::string::npos) return true;
    return field(ns, ps) && field(ne, pe);
}

void fat_stamp(const fs::path &p, u32 &date, u32 &time)
{
    std::error_code ec;
    auto ft = fs::last_write_time(p, ec);
    if (ec) { date = time = 0; return; }
    auto sys = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        ft - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
    std::time_t t = std::chrono::system_clock::to_time_t(sys);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    if (tm.tm_year < 80) { date = time = 0; return; }
    date = static_cast<u32>(((tm.tm_year - 80) << 9) | ((tm.tm_mon + 1) << 5) | tm.tm_mday);
    time = static_cast<u32>((tm.tm_hour << 11) | (tm.tm_min << 5) | (tm.tm_sec / 2));
}

struct find_iter {
    std::vector<host_fs_entry> entries;
    size_t pos{};
};

} // namespace

bool host_fs_dir::resolve(const char *rel, std::string &out) const
{
    fs::path p = fs::path(root) / (rel ? rel : "");
    std::error_code ec;
    fs::path norm = fs::weakly_canonical(p, ec);
    if (ec) norm = p.lexically_normal();
    fs::path base = fs::weakly_canonical(fs::path(root), ec);
    if (ec) base = fs::path(root).lexically_normal();
    auto b = base.string(), n = norm.string();
    if (n.compare(0, b.size(), b) != 0) return false;
    out = n;
    return true;
}

bool host_fs_dir::host_of(const char *rel, std::string &out) const
{
    std::string full;
    if (!resolve(rel, full)) return false;
    if (fs::exists(full)) { out = full; return true; }
    fs::path want = fs::path(rel ? rel : "");
    std::string leaf = want.filename().string();
    std::string dir;
    if (!resolve(want.parent_path().string().c_str(), dir)) return false;
    std::error_code ec;
    u32 dupe = 0;
    std::vector<std::string> seen;
    for (const auto &de : fs::directory_iterator(dir, ec)) {
        if (ec) break;
        std::string nm = de.path().filename().string();
        if (!nm.empty() && nm[0] == '.') continue;
        std::string m = to_83(nm, 0);
        if (std::find(seen.begin(), seen.end(), m) != seen.end()) m = to_83(nm, ++dupe);
        seen.push_back(m);
        std::string up = leaf;
        for (auto &c : up) c = static_cast<char>(toupper(static_cast<u8>(c)));
        if (m == up) { out = de.path().string(); return true; }
    }
    return false;
}

void *host_fs_dir::cb_open_find(void *ctx, const char *dir, const char *pattern)
{
    auto *self = static_cast<host_fs_dir *>(ctx);
    std::string full;
    if (!self->resolve(dir, full)) return nullptr;
    std::error_code ec;
    if (!fs::is_directory(full, ec)) return nullptr;
    auto *it = new find_iter();
    std::string pat = pattern && pattern[0] ? pattern : "*.*";
    for (auto &c : pat) c = static_cast<char>(toupper(static_cast<u8>(c)));
    u32 dupe = 0;
    std::vector<std::string> seen;
    for (const auto &de : fs::directory_iterator(full, ec)) {
        if (ec) break;
        std::string nm = de.path().filename().string();
        if (!nm.empty() && nm[0] == '.') continue;
        std::string m = to_83(nm, 0);
        if (std::find(seen.begin(), seen.end(), m) != seen.end()) m = to_83(nm, ++dupe);
        seen.push_back(m);
        if (!wildcard_match(m, pat)) continue;
        host_fs_entry e{};
        snprintf(e.name, sizeof e.name, "%s", m.c_str());
        e.st.is_dir = de.is_directory(ec);
        e.st.size = e.st.is_dir ? 0 : static_cast<u64>(fs::file_size(de.path(), ec));
        e.st.read_only = self->read_only;
        fat_stamp(de.path(), e.st.date, e.st.time);
        it->entries.push_back(e);
    }
    return it;
}

bool host_fs_dir::cb_next_find(void *, void *itv, host_fs_entry *out)
{
    auto *it = static_cast<find_iter *>(itv);
    if (!it || it->pos >= it->entries.size()) return false;
    *out = it->entries[it->pos++];
    return true;
}

void host_fs_dir::cb_close_find(void *, void *itv) { delete static_cast<find_iter *>(itv); }

bool host_fs_dir::cb_stat(void *ctx, const char *path, host_fs_stat *out)
{
    auto *self = static_cast<host_fs_dir *>(ctx);
    std::string full;
    if (!self->host_of(path, full)) return false;
    std::error_code ec;
    out->is_dir = fs::is_directory(full, ec);
    out->size = out->is_dir ? 0 : static_cast<u64>(fs::file_size(full, ec));
    out->read_only = self->read_only;
    u32 d = 0, t = 0;
    fat_stamp(full, d, t);
    out->date = d;
    out->time = t;
    return true;
}

i32 host_fs_dir::cb_open(void *ctx, const char *path, bool writable)
{
    auto *self = static_cast<host_fs_dir *>(ctx);
    if (writable && self->read_only) return -1;
    std::string full;
    if (!self->host_of(path, full)) return -1;
    FILE *f = fopen(full.c_str(), writable ? "r+b" : "rb");
    if (!f) return -1;
    for (u32 i = 0; i < max_handles; i++)
        if (!self->handles[i]) { self->handles[i] = f; return static_cast<i32>(i); }
    fclose(f);
    return -1;
}

i32 host_fs_dir::cb_create(void *ctx, const char *path)
{
    auto *self = static_cast<host_fs_dir *>(ctx);
    if (self->read_only) return -1;
    std::string full;
    if (!self->resolve(path, full)) return -1;
    FILE *f = fopen(full.c_str(), "w+b");
    if (!f) return -1;
    for (u32 i = 0; i < max_handles; i++)
        if (!self->handles[i]) { self->handles[i] = f; return static_cast<i32>(i); }
    fclose(f);
    return -1;
}

u32 host_fs_dir::cb_read(void *ctx, i32 h, u64 off, u8 *dst, u32 len)
{
    auto *self = static_cast<host_fs_dir *>(ctx);
    if (h < 0 || h >= static_cast<i32>(max_handles) || !self->handles[h]) return 0;
    if (fseeko(self->handles[h], static_cast<off_t>(off), SEEK_SET) != 0) return 0;
    return static_cast<u32>(fread(dst, 1, len, self->handles[h]));
}

u32 host_fs_dir::cb_write(void *ctx, i32 h, u64 off, const u8 *src, u32 len)
{
    auto *self = static_cast<host_fs_dir *>(ctx);
    if (self->read_only) return 0;
    if (h < 0 || h >= static_cast<i32>(max_handles) || !self->handles[h]) return 0;
    if (fseeko(self->handles[h], static_cast<off_t>(off), SEEK_SET) != 0) return 0;
    return static_cast<u32>(fwrite(src, 1, len, self->handles[h]));
}

bool host_fs_dir::cb_truncate(void *, i32, u64) { return false; }

void host_fs_dir::cb_close(void *ctx, i32 h)
{
    auto *self = static_cast<host_fs_dir *>(ctx);
    if (h < 0 || h >= static_cast<i32>(max_handles) || !self->handles[h]) return;
    fclose(self->handles[h]);
    self->handles[h] = nullptr;
}

bool host_fs_dir::cb_unlink(void *ctx, const char *path)
{
    auto *self = static_cast<host_fs_dir *>(ctx);
    if (self->read_only) return false;
    std::string full;
    if (!self->host_of(path, full)) return false;
    std::error_code ec;
    return fs::remove(full, ec);
}

bool host_fs_dir::cb_rename(void *ctx, const char *from, const char *to)
{
    auto *self = static_cast<host_fs_dir *>(ctx);
    if (self->read_only) return false;
    std::string a, b;
    if (!self->host_of(from, a) || !self->resolve(to, b)) return false;
    std::error_code ec;
    fs::rename(a, b, ec);
    return !ec;
}

bool host_fs_dir::cb_mkdir(void *ctx, const char *path)
{
    auto *self = static_cast<host_fs_dir *>(ctx);
    if (self->read_only) return false;
    std::string full;
    if (!self->resolve(path, full)) return false;
    std::error_code ec;
    return fs::create_directory(full, ec);
}

bool host_fs_dir::cb_rmdir(void *ctx, const char *path)
{
    auto *self = static_cast<host_fs_dir *>(ctx);
    if (self->read_only) return false;
    std::string full;
    if (!self->host_of(path, full)) return false;
    std::error_code ec;
    return fs::remove(full, ec);
}

bool host_fs_dir::cb_space(void *ctx, u64 *free_bytes, u64 *total_bytes)
{
    auto *self = static_cast<host_fs_dir *>(ctx);
    std::error_code ec;
    auto si = fs::space(self->root, ec);
    if (ec) return false;
    // DOS returns cluster counts in 16-bit registers, so with 32KB clusters, 65535 clusters is the
    // ceiling: just under 2GB, DOS's practical limit.
    constexpr u64 kCap = 65535ull * 32768ull;
    *free_bytes = si.available > kCap ? kCap : si.available;
    *total_bytes = si.capacity > kCap ? kCap : si.capacity;
    return true;
}

host_fs host_fs_dir::iface()
{
    host_fs f{};
    f.ctx = this;
    f.open_find = &cb_open_find;
    f.next_find = &cb_next_find;
    f.close_find = &cb_close_find;
    f.stat = &cb_stat;
    f.open = &cb_open;
    f.create = &cb_create;
    f.read = &cb_read;
    f.write = &cb_write;
    f.truncate = &cb_truncate;
    f.close = &cb_close;
    f.unlink = &cb_unlink;
    f.rename = &cb_rename;
    f.mkdir = &cb_mkdir;
    f.rmdir = &cb_rmdir;
    f.space = &cb_space;
    return f;
}

host_fs_dir::~host_fs_dir()
{
    for (u32 i = 0; i < max_handles; i++)
        if (handles[i]) fclose(handles[i]);
}
