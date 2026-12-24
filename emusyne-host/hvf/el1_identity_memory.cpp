#include "el1_identity_memory.h"
#if defined(__APPLE__) && defined(__aarch64__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/vm_statistics.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <libproc.h>
#include <dlfcn.h>
#include <malloc/malloc.h>
#include <pthread.h>
#include <crt_externs.h>
#include <cstring>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <climits>
#include <cstdlib>
#include <string>
#include <cstdio>
#include <mutex>

// Exported by dyld since macOS 10.13, declared in Apple's dyld_priv.h.
// The shared cache also owns stub/GOT tables outside per-image Mach-O segments.
extern "C" const void *_dyld_get_shared_cache_range(size_t *) __attribute__((weak_import));

namespace el1::identity_memory {
namespace {
std::mutex owned_lock;
std::vector<span> owned;
bool started{};
// Each range added, with the code that added it (its caller and that caller's), for describe(): which registration made a
// page the VM's when the host has since put something else there.
// What the host had there when it was added (its region's tag and file), for audit(): a range the host has since unmapped
// and put something else in is still the VM's, where the host does not hold it.
struct host_region {
    bool mapped;
    unsigned tag;
    char file[128];
};
host_region region_at(uint64_t address) {
    host_region r{};
    mach_vm_address_t q = address;
    mach_vm_size_t size = 0;
    uint32_t depth = 0;
    for (;;) {
        vm_region_submap_short_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
        q = address;
        if (mach_vm_region_recurse(mach_task_self(), &q, &size, &depth, reinterpret_cast<vm_region_recurse_info_t>(&info),
                                   &count) != KERN_SUCCESS || q > address || address - q >= size)
            return r;
        if (info.is_submap) {
            ++depth;
            continue;
        }
        r.mapped = true;
        r.tag = info.user_tag;
        break;
    }
    proc_regionfilename(getpid(), address, r.file, sizeof r.file);
    return r;
}
struct added_range {
    uint64_t address, bytes;
    const void *by, *by_caller;
    host_region was;
    bool reported;
};
std::vector<added_range> added_log;
template<class Visit> bool regions(Visit visit) {
    mach_vm_address_t cursor = 0;
    while (true) {
        mach_vm_address_t address = cursor;
        mach_vm_size_t bytes{};
        vm_region_submap_short_info_data_64_t info{};
        uint32_t depth = 0;
        kern_return_t rc;
        do {
            address = cursor;
            mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
            rc = mach_vm_region_recurse(mach_task_self(), &address, &bytes, &depth,
                reinterpret_cast<vm_region_recurse_info_t>(&info), &count);
            if (rc == KERN_SUCCESS && info.is_submap) ++depth;
            else break;
        } while (true);
        if (rc == KERN_INVALID_ADDRESS) return true;
        if (rc != KERN_SUCCESS || !bytes || address + bytes <= cursor) return false;
        if (!visit(address, bytes, info)) return false;
        cursor = address + bytes;
    }
}

bool add_containing(void *pointer) {
    const auto wanted = reinterpret_cast<uint64_t>(pointer);
    bool found = false;
    const bool ok = regions([&](uint64_t address, size_t bytes, const auto &info) {
        if (wanted >= address && wanted - address < bytes && (info.protection & VM_PROT_READ)) {
            found = add(reinterpret_cast<void *>(address), bytes);
        }
        return true;
    });
    return ok && found;
}

// dyld allocates Mach-O TLS lazily using its own allocator. It remains alive until thread exit.
bool capture_tls() {
    for (uint32_t i = 0, count = _dyld_image_count(); i < count; ++i) {
        const auto *header = reinterpret_cast<const mach_header_64 *>(_dyld_get_image_header(i));
        if (!header || header->magic != MH_MAGIC_64) return false;
        if (!(header->flags & MH_HAS_TLV_DESCRIPTORS)) continue;
        const auto slide = _dyld_get_image_vmaddr_slide(i);
        const auto *command = reinterpret_cast<const load_command *>(header + 1);
        const auto *limit = reinterpret_cast<const char *>(command) + header->sizeofcmds;
        uint64_t begin = UINT64_MAX, end = 0;
        tlv_descriptor *descriptor = nullptr;
        for (uint32_t c = 0; c < header->ncmds; ++c) {
            if (command->cmdsize < sizeof(load_command) ||
                reinterpret_cast<const char *>(command) + command->cmdsize > limit) return false;
            if (command->cmd == LC_SEGMENT_64) {
                if (command->cmdsize < sizeof(segment_command_64)) return false;
                const auto *segment = reinterpret_cast<const segment_command_64 *>(command);
                if (segment->nsects > (command->cmdsize - sizeof(*segment)) / sizeof(section_64)) return false;
                const auto *sections = reinterpret_cast<const section_64 *>(segment + 1);
                for (uint32_t s = 0; s < segment->nsects; ++s) {
                    const auto &section = sections[s];
                    const auto type = section.flags & SECTION_TYPE;
                    if (type == S_THREAD_LOCAL_VARIABLES && section.size >= sizeof(tlv_descriptor))
                        descriptor = reinterpret_cast<tlv_descriptor *>(section.addr + slide);
                    if ((type == S_THREAD_LOCAL_REGULAR || type == S_THREAD_LOCAL_ZEROFILL) && section.size) {
                        if (section.addr + section.size < section.addr) return false;
                        begin = std::min(begin, section.addr);
                        end = std::max(end, section.addr + section.size);
                    }
                }
            }
            command = reinterpret_cast<const load_command *>(reinterpret_cast<const char *>(command) + command->cmdsize);
        }
        if (!descriptor) continue;
        if (!descriptor->thunk || end <= begin) return false;
        const auto address = reinterpret_cast<uintptr_t>(descriptor->thunk(descriptor));
        // Both old descriptors and dyld's Spring-2025 TLV_Thunkv2 store the pthread key in the
        // low 32 bits of this word. The offset moved.
        // https://github.com/apple-oss-distributions/dyld/blob/main/libdyld/ThreadLocalVariables.h
        void *storage = pthread_getspecific(static_cast<uint32_t>(descriptor->key));
        const auto base = reinterpret_cast<uintptr_t>(storage);
        if (!base || address < base || address - base >= end - begin ||
            !add(storage, end - begin)) return false;
    }
    return true;
}
}

bool add(void *pointer, size_t bytes) {
    const auto address = reinterpret_cast<uintptr_t>(pointer);
    const auto granule = static_cast<uintptr_t>(getpagesize());
    if (!address || !bytes || address + bytes < address || address + bytes > (1ull << 40)) return false;
    const auto begin = address & ~(granule - 1);
    const auto end = (address + bytes + granule - 1) & ~(granule - 1);
    if (end > (1ull << 40)) return false;
    std::lock_guard lock(owned_lock);
    added_log.push_back({begin, end - begin, __builtin_return_address(0), __builtin_return_address(1), region_at(begin), false});
    owned.push_back({begin, end - begin});
    std::sort(owned.begin(), owned.end(), [](auto a, auto b) { return a.address < b.address; });
    size_t out = 0;
    for (auto s : owned) {
        if (out && s.address <= owned[out - 1].address + owned[out - 1].bytes) {
            auto &previous = owned[out - 1];
            previous.bytes = std::max(previous.address + previous.bytes, s.address + s.bytes) - previous.address;
        } else owned[out++] = s;
    }
    owned.resize(out);
    return true;
}

bool capture_thread() {
    char stack;
    return add_containing(&stack) && add_containing(pthread_self()) && capture_tls();
}

bool capture_environment() {
    // libc may keep setenv's array/strings in its own allocator.
    char **environment = *_NSGetEnviron();
    if (!environment) return true;
    size_t count = 0;
    while (environment[count]) {
        if (!add(environment[count], std::strlen(environment[count]) + 1)) return false;
        ++count;
    }
    return add(environment, (count + 1) * sizeof(*environment));
}

// Whether a mapped file is in the user's cache folder (confstr's _CS_DARWIN_USER_CACHE_DIR, its real path).
static bool in_user_caches(const char *path) {
    static const std::string caches = [] {
        char dir[PATH_MAX]{}, real[PATH_MAX]{};
        if (!confstr(_CS_DARWIN_USER_CACHE_DIR, dir, sizeof dir) || !realpath(dir, real)) return std::string();
        std::string s = real;
        if (!s.empty() && s.back() != '/') s += '/';
        return s;
    }();
    return !caches.empty() && !std::strncmp(path, caches.c_str(), caches.size());
}

bool capture_images_and_files() {
    size_t cache_bytes = 0;
    const auto cache_begin = reinterpret_cast<uintptr_t>(
        _dyld_get_shared_cache_range ? _dyld_get_shared_cache_range(&cache_bytes) : nullptr);
    if (cache_begin && (cache_begin >= (1ull << 40) || cache_bytes > (1ull << 40) - cache_begin)) return false;
    for (uint32_t i = 0, count = _dyld_image_count(); i < count; ++i) {
        const auto *header = reinterpret_cast<const mach_header_64 *>(_dyld_get_image_header(i));
        if (!header || header->magic != MH_MAGIC_64) return false;
        const auto slide = _dyld_get_image_vmaddr_slide(i);
        const auto *command = reinterpret_cast<const load_command *>(header + 1);
        const auto *limit = reinterpret_cast<const char *>(command) + header->sizeofcmds;
        for (uint32_t c = 0; c < header->ncmds; ++c) {
            if (command->cmdsize < sizeof(load_command) ||
                reinterpret_cast<const char *>(command) + command->cmdsize > limit) return false;
            if (command->cmd == LC_SEGMENT_64 && command->cmdsize >= sizeof(segment_command_64)) {
                const auto *segment = reinterpret_cast<const segment_command_64 *>(command);
                if (segment->vmsize && (segment->initprot & VM_PROT_READ) &&
                    !add(reinterpret_cast<void *>(segment->vmaddr + slide), segment->vmsize)) return false;
            }
            command = reinterpret_cast<const load_command *>(reinterpret_cast<const char *>(command) + command->cmdsize);
        }
    }
    // File inputs have normal filesystem backing, unlike IOKit/IOSurface/device allocations.
    unsigned left_out = 0;
    uint64_t left_bytes = 0;
    const bool ok = regions([&](uint64_t address, size_t bytes, const auto &info) {
        if (!info.external_pager || !(info.protection & VM_PROT_READ) ||
            info.flags & (VM_REGION_FLAG_JIT_ENABLED | VM_REGION_FLAG_TPRO_ENABLED)) return true;
        char path[PROC_PIDPATHINFO_MAXSIZE]{};
        const bool named = proc_regionfilename(getpid(), address, path, sizeof path) > 0;
        // The user's cache folder first (below): the shared cache's range has holes, and the kernel maps other files into them.
        // Metal's cache (functions.data at 0x1EA658000, inside 0x1885F0000-0x354BF4000) was taken for the shared cache and kept
        // the VM's, and the boot crash below went on (one boot in about twenty, 2026-12-23 evening).
        if (named && in_user_caches(path)) {
            ++left_out, left_bytes += bytes;
            return true;
        }
        // dyld attests ownership of this mapped cache range even when Mach cannot name its
        // backing file.
        if (cache_begin && address >= cache_begin && bytes <= cache_bytes &&
            address - cache_begin <= cache_bytes - bytes)
            return add(reinterpret_cast<void *>(address), bytes);
        struct stat st{};
        if (!named || stat(path, &st) || !S_ISREG(st.st_mode)) return true;
        // Not the frameworks' own caches (the user's cache folder: Metal's shader caches above all). Metal maps its cache file
        // and, compiling, grows it and maps it again elsewhere, on its own threads, which forget_memory never hears of: the old
        // range stayed the VM's, read-only, and the host's heap given those addresses next faulted at its first write inside the
        // VM (a vector's emplace_back, as a game began where Metal compiled new shaders, 2026-12-23). Nothing in the VM reads
        // them.
        // (Left out above.)
        return add(reinterpret_cast<void *>(address), bytes);
    });
    if (left_out)
        std::fprintf(stderr, "[el1-identity] %u mapped files of the user's cache folder (%.1f MB) left to the host\n", left_out,
                     static_cast<double>(left_bytes) / 1048576.0);
    return ok;
}

bool adopt(uint64_t address) {
    mach_vm_address_t start = address;
    mach_vm_size_t bytes{};
    vm_region_submap_short_info_data_64_t info{};
    uint32_t depth = 0;
    for (;;) {
        start = address;
        mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
        if (mach_vm_region_recurse(mach_task_self(), &start, &bytes, &depth,
                                   reinterpret_cast<vm_region_recurse_info_t>(&info), &count) != KERN_SUCCESS ||
            start > address || address - start >= bytes) return false;
        if (!info.is_submap) break;
        ++depth;
    }
    if (!(info.protection & VM_PROT_READ) ||
        info.flags & (VM_REGION_FLAG_JIT_ENABLED | VM_REGION_FLAG_TPRO_ENABLED)) return false;
    if (info.external_pager) {
        // The region's own vnode: a disc image's temporary file is unlinked as soon as it is mapped.
        proc_regionwithpathinfo region{};
        if (proc_pidinfo(getpid(), PROC_PIDREGIONPATHINFO, address, &region, sizeof region) != sizeof region ||
            region.prp_prinfo.pri_address > address ||
            address - region.prp_prinfo.pri_address >= region.prp_prinfo.pri_size ||
            !S_ISREG(region.prp_vip.vip_vi.vi_stat.vst_mode)) return false;
        return add(reinterpret_cast<void *>(start), bytes);
    }
    return false;
}

bool forget(uint64_t address, size_t bytes) {
    if (!bytes || address + bytes < address) return false;
    const uint64_t end = address + bytes;
    std::lock_guard lock(owned_lock);
    bool any = false;
    std::vector<span> kept;
    kept.reserve(owned.size() + 1);
    for (const span s : owned) {
        const uint64_t s_end = s.address + s.bytes;
        if (s_end <= address || s.address >= end) { kept.push_back(s); continue; }
        any = true;
        if (s.address < address) kept.push_back({s.address, address - s.address});
        if (s_end > end) kept.push_back({end, s_end - end});
    }
    if (any) owned = std::move(kept);
    return any;
}

bool in_shared_cache(uint64_t address, size_t bytes) {
    size_t cache_bytes = 0;
    const auto begin = reinterpret_cast<uint64_t>(
        _dyld_get_shared_cache_range ? _dyld_get_shared_cache_range(&cache_bytes) : nullptr);
    return begin && bytes <= cache_bytes && address >= begin && address - begin <= cache_bytes - bytes;
}

bool capture_startup() {
    if (started) return true;
    const bool ok = capture_thread() && capture_images_and_files();
    if (ok) started = true;
    return ok;
}

bool capture_allocator(bool (*owns)(const void *)) {
    if (!owns) return false;
    // Modern libc's malloc_type_* entrypoints consult libmalloc's zone list before dispatching
    // to our registered default zone. The list itself is an OS-allocated, read-only metadata page.
    vm_address_t *zones = nullptr;
    unsigned zone_count = 0;
    if (malloc_get_all_zones(mach_task_self(), nullptr, &zones, &zone_count) != KERN_SUCCESS ||
        !zones || !zone_count || !add(zones, zone_count * sizeof(*zones))) return false;
    if (!add(reinterpret_cast<void *>(zones[0]), sizeof(malloc_zone_t))) return false;
    const size_t granule = static_cast<size_t>(getpagesize());
    return regions([&](uint64_t address, size_t bytes, const auto &info) {
        // macOS 27 sets an SPI flag bit (0x8) on every ordinary anonymous mapping.
        if (info.external_pager || info.protection != (VM_PROT_READ | VM_PROT_WRITE) ||
            info.flags & (VM_REGION_FLAG_JIT_ENABLED | VM_REGION_FLAG_TPRO_ENABLED)) return true;
        if (contains(address, bytes)) return true;
        uint64_t begin = 0;
        for (uint64_t page = address; page < address + bytes; page += granule) {
            // mimalloc classifies an exact segment boundary as belonging to the preceding segment:
            // large aligned allocations can end there.
            const bool eligible = owns(reinterpret_cast<const void *>(page + 1)) &&
                                  owns(reinterpret_cast<const void *>(page + granule - 1));
            if (eligible && !begin) begin = page;
            if (!eligible && begin) {
                if (!add(reinterpret_cast<void *>(begin), page - begin)) return false;
                begin = 0;
            }
        }
        return !begin || add(reinterpret_cast<void *>(begin), address + bytes - begin);
    });
}

void *reserve(size_t bytes, uint64_t preferred) {
    // The kernel places anywhere-mappings upward from the end of its 64..448 GiB reservation.
    // Mach FIXED without OVERWRITE refuses an occupied range, unlike POSIX MAP_FIXED; the
    // protections and inheritance are mmap's for MAP_ANON | MAP_PRIVATE.
    mach_vm_address_t fixed = preferred;
    if (mach_vm_map(mach_task_self(), &fixed, bytes, 0, VM_FLAGS_FIXED, MEMORY_OBJECT_NULL, 0, false,
                    VM_PROT_READ | VM_PROT_WRITE, VM_PROT_ALL, VM_INHERIT_COPY) == KERN_SUCCESS)
        return reinterpret_cast<void *>(fixed);
    void *memory = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (memory == MAP_FAILED) return nullptr;
    const auto address = reinterpret_cast<uintptr_t>(memory);
    if (address >= (1ull << 40) || bytes > (1ull << 40) - address) {
        munmap(memory, bytes);
        return nullptr;
    }
    return memory;
}

std::vector<span> intersections(uint64_t address, size_t bytes) {
    std::vector<span> result;
    if (!bytes || address + bytes < address) return result;
    std::lock_guard lock(owned_lock);
    for (auto s : owned) {
        const auto start = std::max(address, s.address);
        const auto end = std::min(address + bytes, s.address + s.bytes);
        if (start < end) result.push_back({start, end - start});
    }
    return result;
}

bool contains(uint64_t address, size_t bytes) {
    if (!bytes) return false;
    std::lock_guard lock(owned_lock);
    for (auto s : owned)
        if (address >= s.address && bytes <= s.bytes && address - s.address <= s.bytes - bytes) return true;
    return false;
}

void describe(uint64_t address) {
    std::lock_guard lock(owned_lock);
    for (const auto &s : owned)
        if (address - s.address < s.bytes)
            std::fprintf(stderr, "[el1-identity]   %#llx in the VM's span %#llx + %#llx\n", static_cast<unsigned long long>(address),
                         static_cast<unsigned long long>(s.address), static_cast<unsigned long long>(s.bytes));
    for (const auto &a : added_log) {
        if (address - a.address >= a.bytes) continue;
        Dl_info by{}, caller{};
        dladdr(a.by, &by);
        dladdr(a.by_caller, &caller);
        std::fprintf(stderr, "[el1-identity]   added as %#llx + %#llx by %s (from %s)\n", static_cast<unsigned long long>(a.address),
                     static_cast<unsigned long long>(a.bytes), by.dli_sname ? by.dli_sname : "?",
                     caller.dli_sname ? caller.dli_sname : "?");
    }
}

size_t audit(const char *when) {
    std::lock_guard lock(owned_lock);
    size_t changed = 0;
    for (auto &a : added_log) {
        if (a.reported) continue;
        const host_region now = region_at(a.address);
        if (now.mapped == a.was.mapped && now.tag == a.was.tag && !std::strcmp(now.file, a.was.file)) continue;
        a.reported = true;
        ++changed;
        Dl_info by{}, caller{};
        dladdr(a.by, &by);
        dladdr(a.by_caller, &caller);
        std::fprintf(stderr, "[el1-identity] %s: the VM's %#llx + %#llx (added by %s from %s) was the host's %s tag %u %s, now %s tag %u %s\n",
                     when, static_cast<unsigned long long>(a.address), static_cast<unsigned long long>(a.bytes),
                     by.dli_sname ? by.dli_sname : "?", caller.dli_sname ? caller.dli_sname : "?",
                     a.was.mapped ? "mapped" : "unmapped", a.was.tag, a.was.file[0] ? a.was.file : "(anonymous)",
                     now.mapped ? "mapped" : "unmapped", now.tag, now.file[0] ? now.file : "(anonymous)");
    }
    return changed;
}

std::vector<span> snapshot() {
    std::lock_guard lock(owned_lock);
    return owned;
}

void restore(std::vector<span> inventory) {
    std::lock_guard lock(owned_lock);
    owned = std::move(inventory);
}
}
#else
namespace el1::identity_memory {
bool capture_startup() { return false; }
bool capture_allocator(bool (*)(const void *)) { return false; }
bool capture_images_and_files() { return false; }
bool capture_thread() { return false; }
bool capture_environment() { return false; }
bool add(void *, size_t) { return false; }
bool adopt(uint64_t) { return false; }
bool forget(uint64_t, size_t) { return false; }
void *reserve(size_t, uint64_t) { return nullptr; }
std::vector<span> snapshot() { return {}; }
void describe(uint64_t) {}
size_t audit(const char *) { return 0; }
void restore(std::vector<span>) {}
std::vector<span> intersections(uint64_t, size_t) { return {}; }
bool contains(uint64_t, size_t) { return false; }
}
#endif
