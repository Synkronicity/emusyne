#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <cerrno>
#include <mutex>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "simplebuf.h"
#include "buf.h"
#include "disc_layout.h"

#ifdef _WIN32
static bool map_temp(size_t insz, u8 *&ptr, i32 &, void *&base, size_t &len, void *&h0, void *&h1)
{
    char dir[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, dir)) return false;
    if (!GetTempFileNameA(dir, "jds", 0, path)) return false;
    HANDLE f = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD hi = static_cast<DWORD>(static_cast<unsigned long long>(insz) >> 32), lo = static_cast<DWORD>(insz);
    HANDLE m = CreateFileMappingA(f, nullptr, PAGE_READWRITE, hi, lo, nullptr);
    if (!m) { CloseHandle(f); return false; }
    void *v = MapViewOfFile(m, FILE_MAP_WRITE, 0, 0, insz);
    if (!v) { CloseHandle(m); CloseHandle(f); return false; }
    base = v; len = insz; ptr = static_cast<u8 *>(v); h0 = f; h1 = m;
    return true;
}
#else
static bool map_temp(size_t insz, u8 *&ptr, i32 &fd, void *&base, size_t &len, void *&, void *&)
{
    char tmpl[] = "/tmp/emusyne_disc_XXXXXX";
    fd = mkstemp(tmpl);
    if (fd < 0) return false;
    unlink(tmpl);
    if (ftruncate(fd, static_cast<off_t>(insz)) != 0) { close(fd); fd = -1; return false; }
    void *m = mmap(nullptr, insz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) { close(fd); fd = -1; return false; }
    base = m; len = insz; ptr = static_cast<u8 *>(m);
    return true;
}
#endif

bool simplebuf8::map_file(const char *path, bool writable, bool exclusive, std::string &error) {
    return map_file(path, 0, 0, writable, exclusive, error);
}

bool simplebuf8::map_file(const char *path, u64 offset, u64 length, bool writable, bool exclusive,
    std::string &error) {
    release();
    error.clear();
    if (!path || !path[0]) {
        error = "mapped-file path is empty";
        return false;
    }

#ifdef _WIN32
    const DWORD access = GENERIC_READ | (writable ? GENERIC_WRITE : 0);
    const DWORD sharing = exclusive ? 0 : (FILE_SHARE_READ | (writable ? FILE_SHARE_WRITE : 0));
    HANDLE file = CreateFileA(path, access, sharing, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = "could not open mapped file";
        return false;
    }
    LARGE_INTEGER file_size;
    if (!GetFileSizeEx(file, &file_size) || file_size.QuadPart <= 0) {
        CloseHandle(file);
        error = "mapped file is empty or too large";
        return false;
    }
    const u64 physical_size = static_cast<u64>(file_size.QuadPart);
    if (offset > physical_size || (!length && offset == physical_size) || length > physical_size - offset) {
        CloseHandle(file);
        error = "mapped-file range is outside the file";
        return false;
    }
    const u64 mapped_length = length ? length : physical_size - offset;
    SYSTEM_INFO system_info;
    GetSystemInfo(&system_info);
    if (offset % system_info.dwAllocationGranularity || mapped_length > SIZE_MAX) {
        CloseHandle(file);
        error = "mapped-file range is not supported";
        return false;
    }
    const DWORD protection = writable ? PAGE_READWRITE : PAGE_READONLY;
    HANDLE mapping = CreateFileMappingA(file, nullptr, protection, 0, 0, nullptr);
    if (!mapping) {
        CloseHandle(file);
        error = "could not create file mapping";
        return false;
    }
    const DWORD map_access = writable ? FILE_MAP_WRITE : FILE_MAP_READ;
    const DWORD offset_high = static_cast<DWORD>(offset >> 32);
    const DWORD offset_low = static_cast<DWORD>(offset);
    void *mapped = MapViewOfFile(mapping, map_access, offset_high, offset_low, static_cast<SIZE_T>(mapped_length));
    if (!mapped) {
        CloseHandle(mapping);
        CloseHandle(file);
        error = "could not map file";
        return false;
    }
    map_h0 = file;
    map_h1 = mapping;
    map_base = mapped;
    map_len = static_cast<size_t>(mapped_length);
#else
    const i32 flags = writable ? O_RDWR : O_RDONLY;
    const i32 descriptor = ::open(path, flags);
    if (descriptor < 0) {
        error = std::string("could not open mapped file: ") + std::strerror(errno);
        return false;
    }
    if (exclusive && flock(descriptor, LOCK_EX | LOCK_NB) != 0) {
        error = std::string("could not lock mapped file: ") + std::strerror(errno);
        ::close(descriptor);
        return false;
    }
    struct stat info{};
    if (fstat(descriptor, &info) != 0 || info.st_size <= 0) {
        error = "mapped file is empty or too large";
        if (exclusive) flock(descriptor, LOCK_UN);
        ::close(descriptor);
        return false;
    }
    const u64 physical_size = static_cast<u64>(info.st_size);
    if (offset > physical_size || (!length && offset == physical_size) || length > physical_size - offset) {
        error = "mapped-file range is outside the file";
        if (exclusive) flock(descriptor, LOCK_UN);
        ::close(descriptor);
        return false;
    }
    const u64 mapped_length = length ? length : physical_size - offset;
    const long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0 || offset % static_cast<u64>(page_size) || mapped_length > SIZE_MAX) {
        error = "mapped-file range is not supported";
        if (exclusive) flock(descriptor, LOCK_UN);
        ::close(descriptor);
        return false;
    }
    const i32 protection = PROT_READ | (writable ? PROT_WRITE : 0);
    void *mapped = mmap(nullptr, static_cast<size_t>(mapped_length), protection, MAP_SHARED, descriptor,
        static_cast<off_t>(offset));
    if (mapped == MAP_FAILED) {
        error = std::string("could not map file: ") + std::strerror(errno);
        if (exclusive) flock(descriptor, LOCK_UN);
        ::close(descriptor);
        return false;
    }
    map_fd = descriptor;
    map_locked = exclusive;
    map_base = mapped;
    map_len = static_cast<size_t>(mapped_length);
#endif

    ptr = static_cast<u8 *>(map_base);
    sz = map_len;
    mask = sz - 1;
    return true;
}

#ifdef _WIN32
namespace {
// A file's view placed inside memory reserved for all of them: the calls that can (Windows 10 version 1803) are looked up, as the
// import libraries of older kits do not have them.
constexpr ULONG REPLACE_PLACEHOLDER = 0x4000, RESERVE_PLACEHOLDER = 0x40000, PRESERVE_PLACEHOLDER = 0x2;
using virtual_alloc2 = PVOID(WINAPI *)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
using map_view3 = PVOID(WINAPI *)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
enum file_state : u8 { SHUT, MAPPED, REFUSED }; // (REFUSED: said so once, and tried again at the next read)
} // namespace

struct simplebuf8::files_later {
    explicit files_later(const disc_layout &layout) : files(layout.files), state(layout.files.size()) {}
    std::vector<disc_layout::file> files;
    std::vector<std::atomic<u8>> state;
    size_t placed{}; // the files that have their place: a view or a placeholder
    u64 page{};
    map_view3 view{};
    std::mutex opening;

    [[nodiscard]] u64 whole(size_t n) const { return (files[n].bytes + page - 1) / page * page; }
    // The first file whose place ends behind this one.
    [[nodiscard]] size_t first(u64 offset) const {
        size_t n = static_cast<size_t>(std::upper_bound(files.begin(), files.end(), offset, [](u64 at, const disc_layout::file &f) { return at < f.at; }) - files.begin());
        if (n && files[n - 1].at + whole(n - 1) > offset) --n;
        return n;
    }
    bool open(size_t n, u8 *all) {
        const std::lock_guard held(opening);
        if (state[n].load(std::memory_order_relaxed) == MAPPED) return true; // another thread's, meanwhile
        const disc_layout::file &f = files[n];
        const HANDLE file = CreateFileA(f.path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        DWORD why = file == INVALID_HANDLE_VALUE ? GetLastError() : 0;
        LARGE_INTEGER size{};
        const bool same = !why && GetFileSizeEx(file, &size) && static_cast<u64>(size.QuadPart) == f.bytes;
        const HANDLE mapping = same ? CreateFileMappingA(file, nullptr, PAGE_READONLY, 0, 0, nullptr) : nullptr;
        // The view's size in bytes: one in whole pages, past the file's end, is refused (ERROR_ACCESS_DENIED). It fills its last page.
        const bool ok = mapping && view(mapping, nullptr, all + f.at, 0, static_cast<SIZE_T>(f.bytes), REPLACE_PLACEHOLDER, PAGE_READONLY, nullptr, 0);
        if (same && !ok) why = GetLastError();
        // (The view keeps the file open.)
        if (mapping) CloseHandle(mapping);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        if (!ok && state[n].load(std::memory_order_relaxed) != REFUSED)
            std::fprintf(stderr, "[disc] %s %s (Windows error %lu): what the game reads of it fails\n", f.path.c_str(),
                         same || why ? "cannot be read" : "is not as long as it was", why);
        state[n].store(ok ? MAPPED : REFUSED, std::memory_order_release);
        return ok;
    }
};

bool simplebuf8::open_files(u64 offset, u64 length) const {
    if (offset > sz || length > sz - offset) return false;
    bool all = true;
    for (size_t n = length ? later->first(offset) : later->files.size(); n < later->files.size() && later->files[n].at < offset + length; ++n)
        if (later->state[n].load(std::memory_order_acquire) != MAPPED) all &= later->open(n, ptr);
    return all;
}

u64 simplebuf8::file_after(u64 offset) const {
    const auto n = std::upper_bound(later->files.begin(), later->files.end(), offset, [](u64 at, const disc_layout::file &f) { return at < f.at; });
    return n == later->files.end() ? sz : n->at;
}

bool simplebuf8::map_layout(const disc_layout &layout, std::string &error) {
    release();
    error.clear();
    const HMODULE base = GetModuleHandleA("kernelbase.dll");
    const auto alloc2 = base ? reinterpret_cast<virtual_alloc2>(reinterpret_cast<void *>(GetProcAddress(base, "VirtualAlloc2"))) : nullptr;
    const auto view3 = base ? reinterpret_cast<map_view3>(reinterpret_cast<void *>(GetProcAddress(base, "MapViewOfFile3"))) : nullptr;
    if (!alloc2 || !view3) {
        error = "this Windows cannot show a folder as a disc (Windows 10 version 1803 or later can)";
        return false;
    }
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    const u64 page = info.dwPageSize;
    const auto up = [](u64 v, u64 to) { return (v + to - 1) / to * to; };
    const u64 total = up(layout.bytes, disc_layout::ALIGNMENT);
    auto *const all = static_cast<u8 *>(alloc2(nullptr, nullptr, static_cast<SIZE_T>(total), MEM_RESERVE | RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
    if (!all) {
        error = "no room in memory for the disc";
        return false;
    }
    // Zeros for what lies between the files, one page file's section for all of it.
    const HANDLE zeros = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READONLY, 0, static_cast<DWORD>(disc_layout::ALIGNMENT), nullptr);
    u64 at = 0; // mapped up to here; what follows is one placeholder
    const auto cut = [&](u64 bytes) { return at + bytes == total || VirtualFree(all + at, static_cast<SIZE_T>(bytes), MEM_RELEASE | PRESERVE_PLACEHOLDER); };
    const auto gap = [&](u64 to) {
        while (at < to) {
            const u64 n = std::min(to - at, disc_layout::ALIGNMENT);
            if (!zeros || !cut(n) || !view3(zeros, nullptr, all + at, 0, static_cast<SIZE_T>(n), REPLACE_PLACEHOLDER, PAGE_READONLY, nullptr, 0)) return false;
            pieces.push_back({all + at, false});
            at += n;
        }
        return true;
    };
    later = std::make_shared<files_later>(layout);
    later->page = page;
    later->view = view3;
    bool ok = true;
    if (const u64 head = up(layout.head.size(), page); head) {
        ok = cut(head) && alloc2(nullptr, all, static_cast<SIZE_T>(head), MEM_RESERVE | MEM_COMMIT | REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
        if (ok) {
            std::memcpy(all, layout.head.data(), layout.head.size());
            pieces.push_back({all, true});
            at = head;
        }
    }
    for (size_t n = 0; n < layout.files.size() && ok; ++n) {
        const disc_layout::file &f = layout.files[n];
        ok = gap(f.at) && cut(later->whole(n));
        if (!ok) break;
        later->placed = n + 1;
        at += later->whole(n);
    }
    ok = ok && gap(total);
    if (zeros) CloseHandle(zeros);
    map_base = all;
    map_len = static_cast<size_t>(total);
    kept_head = layout.head.size();
    if (!ok) {
        error = "the disc could not be put together in memory (Windows error " + std::to_string(GetLastError()) + ")";
        if (at < total) VirtualFree(all + at, 0, MEM_RELEASE);
        release();
        return false;
    }
    ptr = static_cast<u8 *>(map_base);
    sz = static_cast<size_t>(layout.bytes);
    mask = sz - 1;
    return true;
}
#else
bool simplebuf8::map_layout(const disc_layout &layout, std::string &error) {
    release();
    error.clear();
    const auto page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || disc_layout::ALIGNMENT % static_cast<u64>(page) || layout.head.size() > layout.bytes || layout.bytes > SIZE_MAX) {
        error = "this computer's memory pages are too large for it";
        return false;
    }
    // Zeros everywhere first, which take no memory until they are read; then the head, and each file over its place.
    void *const all = mmap(nullptr, static_cast<size_t>(layout.bytes), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (all == MAP_FAILED) {
        error = std::string("no room in memory for the disc: ") + std::strerror(errno);
        return false;
    }
    map_base = all;
    map_len = static_cast<size_t>(layout.bytes);
    kept_head = layout.head.size();
    if (!layout.head.empty()) std::memcpy(all, layout.head.data(), layout.head.size());
    for (const disc_layout::file &f : layout.files) {
        const i32 file = ::open(f.path.c_str(), O_RDONLY | O_CLOEXEC);
        struct stat info{};
        // (A file shorter than it was: what lies past its end is no memory, a fault where it is read.)
        const bool same = file >= 0 && fstat(file, &info) == 0 && static_cast<u64>(info.st_size) == f.bytes;
        const bool mapped = same && mmap(static_cast<u8 *>(all) + f.at, static_cast<size_t>(f.bytes), PROT_READ, MAP_SHARED | MAP_FIXED, file, 0) != MAP_FAILED;
        if (file >= 0) ::close(file);
        if (!mapped) {
            error = f.path + (same ? " could not be mapped" : " cannot be read, or has changed");
            release();
            return false;
        }
    }
    ptr = static_cast<u8 *>(map_base);
    sz = map_len;
    mask = sz - 1;
    return true;
}

// (Every file is mapped at the start here.)
struct simplebuf8::files_later {};
bool simplebuf8::open_files(u64, u64) const { return true; }
u64 simplebuf8::file_after(u64) const { return sz; }
#endif

bool simplebuf8::flush(u64 offset, u64 length) {
    if (!map_base || offset > map_len || length > map_len - offset) return false;
    if (!length) return true;
#ifdef _WIN32
    return FlushViewOfFile(static_cast<u8 *>(map_base) + offset, static_cast<SIZE_T>(length)) != 0;
#else
    const auto page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) return false;
    const u64 page_mask = static_cast<u64>(page_size) - 1;
    const u64 aligned_offset = offset & ~page_mask;
    const u64 end = offset + length;
    return msync(static_cast<u8 *>(map_base) + aligned_offset, static_cast<size_t>(end - aligned_offset), MS_SYNC) == 0;
#endif
}

void simplebuf8::forget(u64 offset, u64 length) const {
    if (!map_base || offset >= map_len) return;
    if (length > map_len - offset) length = map_len - offset;
    if (offset < kept_head) {
        if (offset + length <= kept_head) return;
        length -= kept_head - offset;
        offset = kept_head;
    }
#ifdef _WIN32
    // A view's pages stay in the working set until Windows wants them. Unlocking pages that are not locked takes them out of
    // it (the call then says ERROR_NOT_LOCKED): they go to the standby list, still the file's, and are there again at a touch.
    // (The scan of a 7.2 GB disc on a 16 GB host, each piece let go once looked through: the working set 4.9 GB at most and
    // 2.7 GB of memory left available through it, where all of the disc's pages stayed: 7.3 GB and 164 MB.)
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    const u64 page_mask = static_cast<u64>(info.dwPageSize) - 1;
    const u64 from = (offset + page_mask) & ~page_mask, to = (offset + length) & ~page_mask;
    if (to > from) VirtualUnlock(static_cast<u8 *>(map_base) + from, static_cast<SIZE_T>(to - from));
#else
    const auto page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) return;
    const u64 page_mask = static_cast<u64>(page_size) - 1;
    const u64 from = (offset + page_mask) & ~page_mask, to = (offset + length) & ~page_mask;
    if (to > from) madvise(static_cast<u8 *>(map_base) + from, static_cast<size_t>(to - from), MADV_DONTNEED);
#endif
}

void simplebuf8::release()
{
    if (map_base) {
#ifdef _WIN32
        if (pieces.empty()) UnmapViewOfFile(map_base);
        for (const auto &[piece, memory] : pieces) memory ? VirtualFree(piece, 0, MEM_RELEASE) : UnmapViewOfFile(piece);
        pieces.clear();
        for (size_t n = 0; later && n < later->placed; ++n) {
            void *const place = static_cast<u8 *>(map_base) + later->files[n].at;
            later->state[n].load(std::memory_order_acquire) == MAPPED ? UnmapViewOfFile(place) : VirtualFree(place, 0, MEM_RELEASE);
        }
        later.reset();
        if (map_h1) CloseHandle(static_cast<HANDLE>(map_h1));
        if (map_h0) CloseHandle(static_cast<HANDLE>(map_h0));
#else
        munmap(map_base, map_len);
        if (after_unmap) after_unmap(map_base, map_len);
        if (map_fd >= 0) {
            if (map_locked) flock(map_fd, LOCK_UN);
            close(map_fd);
        }
#endif
    } else if (ptr) {
        free(ptr);
    }
    ptr = nullptr; sz = 0; mask = 0;
    map_base = nullptr; map_len = 0; map_fd = -1; map_h0 = nullptr; map_h1 = nullptr;
    map_locked = false;
    kept_head = 0;
}

simplebuf8::~simplebuf8()
{
    release();
}

void simplebuf8::steal(simplebuf8 &o)
{
    release();
    ptr = o.ptr; sz = o.sz; mask = o.mask;
    prefer_file_backed = o.prefer_file_backed;
    map_base = o.map_base; map_len = o.map_len; map_fd = o.map_fd; map_h0 = o.map_h0; map_h1 = o.map_h1;
    map_locked = o.map_locked;
    kept_head = std::exchange(o.kept_head, 0);
    pieces = std::exchange(o.pieces, {});
    later = std::exchange(o.later, {});
    o.ptr = nullptr; o.sz = 0; o.mask = 0;
    o.map_base = nullptr; o.map_len = 0; o.map_fd = -1; o.map_h0 = nullptr; o.map_h1 = nullptr;
    o.map_locked = false;
}

void simplebuf8::clear()
{
    if (ptr == nullptr) return;
    if (map_base) return;
    memset(ptr, 0, sz);
}

i32 popcount(u64 n)
{
    i32 c = 0;
    for (; n; ++c)
        n &= n - 1;
    return c;
}

void simplebuf8::allocate(size_t insz)
{
    release();
    if (insz == 0) return;
    if (prefer_file_backed && map_temp(insz, ptr, map_fd, map_base, map_len, map_h0, map_h1)) {
        sz = insz;
        mask = sz - 1;
        return;
    }
    ptr = static_cast<u8 *>(malloc(insz));
    if (!ptr) {
        if (map_temp(insz, ptr, map_fd, map_base, map_len, map_h0, map_h1)) {
            sz = insz;
            mask = sz - 1;
            return;
        }
        sz = 0; mask = 0;
        return;
    }
    sz = insz;
    mask = sz - 1; // only use if we're a power of 2
}

void simplebuf8::copy_from_buf(BUF &src)
{
    if (src.ptr == nullptr) {
        release();
        return;
    }

    allocate(src.size);
    if (src.size > 0)
        memcpy(ptr, src.ptr, src.size);
    sz = src.size;
    mask = sz - 1;
}
