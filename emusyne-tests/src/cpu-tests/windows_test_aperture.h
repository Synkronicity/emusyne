#pragma once
#define NTDDI_VERSION 0x0A000005
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <map>
#include <cstdlib>
#include <io.h>

// This fixture owns each descriptor on one thread. Read without flushing the
// FILE buffer or changing the descriptor position, matching POSIX pread.
static int pread(int descriptor, void *buffer, unsigned bytes, int64_t offset) {
    const auto previous = _lseeki64(descriptor, 0, SEEK_CUR);
    if (previous < 0 || _lseeki64(descriptor, offset, SEEK_SET) < 0) return -1;
    const int result = _read(descriptor, buffer, bytes);
    if (_lseeki64(descriptor, previous, SEEK_SET) < 0) return -1;
    return result;
}

// Standalone test equivalent of the resident page-table aliases. Each 4 KiB
// view aliases the same section as the writable physical backing. Placeholders
// keep both exact-EIP reservations owned across replacement and reset.
class windows_test_aperture {
    using alloc_fn = decltype(&VirtualAlloc2);
    using map_fn = decltype(&MapViewOfFile3);
    using unmap_fn = decltype(&UnmapViewOfFile2);
    alloc_fn allocate_{};
    map_fn map_{};
    unmap_fn unmap_{};
    HANDLE section_{};
    size_t page_{}, aperture_bytes_{}, hot_bytes_{};
    std::map<uintptr_t, bool> views_;

    [[noreturn]] static void fail(const char *operation) {
        fprintf(stderr, "Windows test aperture: %s failed (%lu)\n", operation, GetLastError());
        std::abort();
    }

    void isolate(uintptr_t address) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<void *>(address), &info, sizeof(info)) ||
            info.State != MEM_RESERVE) fail("query placeholder");
        // VirtualQuery starts its reported span at the queried page, even
        // inside a larger placeholder. Splitting must use the allocation base.
        const auto first = reinterpret_cast<uintptr_t>(info.AllocationBase);
        const auto end = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
        if (address != first && !VirtualFree(reinterpret_cast<void *>(first), address - first,
                MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) fail("split prefix");
        if (end - address != page_ && !VirtualFree(reinterpret_cast<void *>(address), page_,
                MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) fail("split page");
    }

    void release(uint8_t *base, size_t bytes) {
        if (!base) return;
        revoke(base, bytes);
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(base, &info, sizeof(info))) fail("query release");
        if (info.RegionSize != bytes &&
            !VirtualFree(base, bytes, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS))
            fail("coalesce placeholders");
        if (!VirtualFree(base, 0, MEM_RELEASE)) fail("release reservation");
    }
public:
    uint8_t *hot{}, *slow{}, *physical{}, *fallback{};
    // hot_banks: HOT is one contiguous run of per-bank apertures, like a production context.
    size_t initialize(size_t aperture_bytes, size_t physical_bytes, size_t hot_banks = 1) {
        HMODULE kernel = GetModuleHandleW(L"kernelbase.dll");
        allocate_ = reinterpret_cast<alloc_fn>(GetProcAddress(kernel, "VirtualAlloc2"));
        map_ = reinterpret_cast<map_fn>(GetProcAddress(kernel, "MapViewOfFile3"));
        unmap_ = reinterpret_cast<unmap_fn>(GetProcAddress(kernel, "UnmapViewOfFile2"));
        if (!allocate_ || !map_ || !unmap_) fail("placeholder APIs");
        SYSTEM_INFO info{};
        GetSystemInfo(&info);
        page_ = info.dwPageSize;
        aperture_bytes_ = aperture_bytes;
        hot_bytes_ = aperture_bytes * hot_banks;
        if (page_ != 4096) fail("unsupported page size");
        const uint64_t bytes = physical_bytes + page_;
        section_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
            static_cast<DWORD>(bytes >> 32), static_cast<DWORD>(bytes), nullptr);
        if (!section_) fail("create section");
        physical = static_cast<uint8_t *>(MapViewOfFile(section_, FILE_MAP_READ | FILE_MAP_WRITE,
            0, 0, bytes));
        if (!physical) fail("physical backing");
        fallback = physical + physical_bytes;
        hot = static_cast<uint8_t *>(allocate_(GetCurrentProcess(), nullptr, hot_bytes_,
            MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
        slow = static_cast<uint8_t *>(allocate_(GetCurrentProcess(), nullptr, aperture_bytes,
            MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
        if (!hot || !slow) fail("reserve apertures");
        return page_;
    }

    bool map(void *destination, size_t bytes, uint64_t offset) {
        const auto first = reinterpret_cast<uintptr_t>(destination);
        for (size_t n = 0; n < bytes; n += page_) {
            const uintptr_t address = first + n;
            auto found = views_.find(address);
            if (found != views_.end()) {
                if (!unmap_(GetCurrentProcess(), reinterpret_cast<void *>(address),
                            MEM_PRESERVE_PLACEHOLDER)) fail("replace view");
                views_.erase(found);
            } else {
                isolate(address);
            }
            if (!map_(section_, GetCurrentProcess(), reinterpret_cast<void *>(address),
                      offset + n, page_, MEM_REPLACE_PLACEHOLDER, PAGE_READONLY, nullptr, 0)) {
                fprintf(stderr, "Windows test aperture: map address=%p offset=%llu page=%zu error=%lu\n",
                    reinterpret_cast<void *>(address), static_cast<unsigned long long>(offset+n), page_, GetLastError());
                MEMORY_BASIC_INFORMATION info{};
                VirtualQuery(reinterpret_cast<void *>(address), &info, sizeof(info));
                fprintf(stderr, "placeholder base=%p allocation=%p size=%zu state=%lx\n",
                    info.BaseAddress, info.AllocationBase, info.RegionSize, info.State);
                return false;
            }
            views_.emplace(address, true);
        }
        return true;
    }

    void revoke(void *base, size_t bytes) {
        const auto first = reinterpret_cast<uintptr_t>(base);
        auto it = views_.lower_bound(first);
        while (it != views_.end() && it->first - first < bytes) {
            if (!unmap_(GetCurrentProcess(), reinterpret_cast<void *>(it->first),
                        MEM_PRESERVE_PLACEHOLDER)) fail("revoke view");
            it = views_.erase(it);
        }
    }

    ~windows_test_aperture() {
        release(hot, hot_bytes_);
        release(slow, aperture_bytes_);
        if (physical) UnmapViewOfFile(physical);
        if (section_) CloseHandle(section_);
    }
};

// Guest RAM seen through the production host MMU's permission projections: one section mapped
// `views` times, `bytes` apart (user read/write, supervisor read, supervisor write WP/!WP).
// CPL0 and real-mode raw windows exist only with these projections.
class windows_test_projected_memory {
    HANDLE section_{};
    uint8_t *base_{};
    size_t bytes_{};
    unsigned views_{};
    [[noreturn]] static void fail(const char *operation) {
        fprintf(stderr, "Windows projected memory: %s failed (%lu)\n", operation, GetLastError());
        std::abort();
    }

public:
    uint8_t *base() const { return base_; }
    size_t span() const { return bytes_; }
    void initialize(size_t bytes, unsigned views) {
        HMODULE kernel = GetModuleHandleW(L"kernelbase.dll");
        const auto allocate = reinterpret_cast<decltype(&VirtualAlloc2)>(GetProcAddress(kernel, "VirtualAlloc2"));
        const auto map = reinterpret_cast<decltype(&MapViewOfFile3)>(GetProcAddress(kernel, "MapViewOfFile3"));
        if (!allocate || !map) fail("placeholder APIs");
        bytes_ = bytes; views_ = views;
        section_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
            static_cast<DWORD>(static_cast<uint64_t>(bytes) >> 32), static_cast<DWORD>(bytes), nullptr);
        if (!section_) fail("create section");
        base_ = static_cast<uint8_t *>(allocate(GetCurrentProcess(), nullptr, bytes * views,
            MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
        if (!base_) fail("reserve views");
        for (unsigned v = 0; v + 1 < views; ++v)
            if (!VirtualFree(base_ + v * bytes, bytes, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER))
                fail("split views");
        for (unsigned v = 0; v < views; ++v)
            if (!map(section_, GetCurrentProcess(), base_ + v * bytes, 0, bytes,
                     MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0)) fail("map view");
    }

    ~windows_test_projected_memory() {
        for (unsigned v = 0; v < views_; ++v) UnmapViewOfFile(base_ + v * bytes_);
        if (section_) CloseHandle(section_);
    }
};
