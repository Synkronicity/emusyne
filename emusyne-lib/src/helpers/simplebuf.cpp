#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <cerrno>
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
        UnmapViewOfFile(map_base);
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
