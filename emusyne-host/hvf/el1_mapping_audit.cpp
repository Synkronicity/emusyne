#include "el1_mapping_audit.h"
#include "el1_code_memory.h"
#include "el1_identity_memory.h"
#include "el1_physical.h"
#if defined(__APPLE__) && defined(__aarch64__)
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <algorithm>
#include <unistd.h>
#include <libproc.h>
#ifdef EL1_MAPPING_JOURNAL_DIAGNOSTICS
#include <fcntl.h>
#include <libproc.h>
#endif
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mutex>

namespace el1::mapping_audit {
namespace {
bool initialized{};
bool inventory_safe{};
#ifdef EL1_MAPPING_JOURNAL_DIAGNOSTICS
FILE *journal{};
bool failed{};
bool run_checkpoint_current{};
#endif
// address: the process address the runtime has the memory at, the memory's own or the one it is a copy of, or
// no_address. process: it goes when the memory at that address leaves the process.
struct binding { uintptr_t host; uint64_t address, ipa; size_t bytes; hv_memory_flags_t flags; bool process; };
std::vector<binding> bindings;
// Bindings change from the vCPUs' threads and from any thread that unmaps memory (unmap_process_memory).
std::recursive_mutex bindings_lock;
const char *backing_rejection(uintptr_t host, size_t bytes, hv_memory_flags_t flags) {
    const uintptr_t end = host + bytes;
    while (host < end) {
        mach_vm_address_t address = host;
        mach_vm_size_t size{};
        uint32_t depth = 0;
        vm_region_submap_short_info_data_64_t info{};
        kern_return_t rc;
        do {
            // A submap query may return its base, before the requested page.
            address = host;
            mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
            rc = mach_vm_region_recurse(mach_task_self(), &address, &size, &depth,
                reinterpret_cast<vm_region_recurse_info_t>(&info), &count);
            if (rc == KERN_SUCCESS && info.is_submap) ++depth;
            else break;
        } while (true);
        if (rc != KERN_SUCCESS || address > host || !size || address + size <= host)
            return "missing-host-backing";
        if (info.flags & VM_REGION_FLAG_JIT_ENABLED) return "MAP_JIT-backing";
        if (info.flags & VM_REGION_FLAG_TPRO_ENABLED) return "TPRO-backing";
        if ((info.protection & (VM_PROT_WRITE | VM_PROT_EXECUTE)) ==
            (VM_PROT_WRITE | VM_PROT_EXECUTE)) return "host-WX-backing";
        // File/cache-backed executable host pages may not be staged directly: SPTM panics
        // on the type mismatch instead of failing the call.
        if ((flags & HV_MEMORY_EXEC) && info.external_pager) return "exec-file-backing";
        if (!(info.protection & VM_PROT_READ)) return "unreadable-host-backing";
        if ((flags & HV_MEMORY_WRITE) && !(info.protection & VM_PROT_WRITE))
            return "host-backing-not-writable";
        host = std::min<uintptr_t>(end, address + size);
    }
    return nullptr;
}
#ifdef EL1_MAPPING_JOURNAL_DIAGNOSTICS
bool persist() {
    if (!journal || failed) return false;
    // fsync alone does not promise that a drive's write cache has reached stable storage.
    if (std::fflush(journal) || fcntl(fileno(journal), F_FULLFSYNC)) {
        std::perror("[el1-audit] durable journal");
        failed = true;
    }
    return !failed;
}
#endif
}

bool begin() {
#ifdef EL1_MAPPING_JOURNAL_DIAGNOSTICS
    if (failed) return false;
#endif
    if (initialized) return true;
    initialized = true;
    bindings.reserve(1024);
#ifdef EL1_MAPPING_JOURNAL_DIAGNOSTICS
    const char *path = std::getenv("EL1_MAPPING_JOURNAL");
    if (!path || !*path) return true;
    if (path[0] != '/') {
        failed = true;
        std::fprintf(stderr, "[el1-audit] EL1_MAPPING_JOURNAL must name a new absolute path; VM not started\n");
        return false;
    }
    journal = std::fopen(path, "wx");
    if (!journal) { failed = true; std::perror("[el1-audit] create journal"); return false; }
    std::fprintf(journal, "EL1 mapping journal v1 pid=%d host-page=%d\n", getpid(), getpagesize());
    return persist();
#else
    return true;
#endif
}

#ifdef EL1_MAPPING_JOURNAL_DIAGNOSTICS
bool checkpoint(const char *event) {
    if (!initialized || failed) return false;
    if (!journal) return true;
    run_checkpoint_current = false;
    std::fprintf(journal, "checkpoint %s\n", event);
    return persist();
}
#endif

bool before_run() {
    if (!initialized) return false;
#ifdef EL1_MAPPING_JOURNAL_DIAGNOSTICS
    if (failed) return false;
    if (!journal) return true;
    if (run_checkpoint_current) return true;
    if (!checkpoint("before-vcpu-run")) return false;
    run_checkpoint_current = true;
#endif
    return true;
}

#ifdef EL1_MAPPING_JOURNAL_DIAGNOSTICS
bool record(const char *kind, uint64_t host, uint64_t ipa, size_t bytes, uint64_t flags) {
    if (!initialized || failed) return false;
    if (!journal) return true;
    run_checkpoint_current = false;
    std::fprintf(journal, "%s host=%#llx ipa=%#llx bytes=%#zx flags=%#llx\n", kind,
        static_cast<unsigned long long>(host), static_cast<unsigned long long>(ipa), bytes,
        static_cast<unsigned long long>(flags));
    return persist();
}
#endif

bool inventory() {
#ifdef EL1_MAPPING_JOURNAL_DIAGNOSTICS
    if (!checkpoint("inventory-begin-no-VM-created")) return false;
#endif
    mach_vm_address_t cursor = 0;
    uint32_t depth = 0;
    size_t writable_executable = 0, jit = 0;
#ifdef EL1_MAPPING_JOURNAL_DIAGNOSTICS
    size_t count_regions = 0;
#endif
    for (;;) {
        mach_vm_address_t address = cursor;
        mach_vm_size_t bytes{};
        vm_region_submap_short_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
        const auto rc = mach_vm_region_recurse(mach_task_self(), &address, &bytes, &depth,
            reinterpret_cast<vm_region_recurse_info_t>(&info), &count);
        if (rc == KERN_INVALID_ADDRESS) break;
        if (rc != KERN_SUCCESS || !bytes || address + bytes <= address) return false;
        if (info.is_submap) { depth++; continue; }
        const bool wx = (info.protection & (VM_PROT_WRITE | VM_PROT_EXECUTE)) ==
                        (VM_PROT_WRITE | VM_PROT_EXECUTE);
        writable_executable += wx;
        jit += !!(info.flags & VM_REGION_FLAG_JIT_ENABLED);
        if (std::getenv("EL1_TRACE_INVENTORY") &&
            (wx || (info.flags & VM_REGION_FLAG_JIT_ENABLED))) {
            char file[PROC_PIDPATHINFO_MAXSIZE]{};
            proc_regionfilename(getpid(), address, file, sizeof file);
            std::fprintf(stderr,
                         "[el1-audit] region host=%#llx bytes=%#llx prot=%x max=%x flags=%x share=%u submap=%u ext=%u tag=%u file=%s\n",
                         static_cast<unsigned long long>(address),
                         static_cast<unsigned long long>(bytes), info.protection,
                         info.max_protection, info.flags, info.share_mode, info.is_submap,
                         info.external_pager, info.user_tag,
                         file[0] ? file : "<anonymous-or-unidentified>");
        }
#ifdef EL1_MAPPING_JOURNAL_DIAGNOSTICS
        count_regions++;
        if (journal) {
            char file[PROC_PIDPATHINFO_MAXSIZE]{};
            if (info.external_pager && proc_regionfilename(getpid(), address, file, sizeof file) <= 0)
                file[0] = '\0';
            size_t eligible_bytes = 0;
            for (const auto &span : identity_memory::intersections(address, bytes)) eligible_bytes += span.bytes;
            std::fprintf(journal, "region host=%#llx bytes=%#llx prot=%x max=%x tag=%u "
                         "share=%u external=%u object=%u offset=%#llx region-flags=%x%s%s eligible=%#zx file=%s\n",
                         address, bytes, info.protection, info.max_protection, info.user_tag,
                         info.share_mode, info.external_pager, info.object_id,
                         static_cast<unsigned long long>(info.offset), info.flags,
                         wx ? " REJECT-WX" : "", info.flags & VM_REGION_FLAG_JIT_ENABLED ? " MAP_JIT" : "",
                         eligible_bytes,
                         file[0] ? file : "<anonymous-or-unidentified>");
        }
#endif
        cursor = address + bytes;
    }
    inventory_safe = !jit && !writable_executable;
#ifdef EL1_MAPPING_JOURNAL_DIAGNOSTICS
    if (!journal) return true;
    std::fprintf(journal, "inventory-end regions=%zu writable-executable=%zu MAP_JIT=%zu\n",
                 count_regions, writable_executable, jit);
    std::fprintf(stderr, "[el1-audit] inventory: %zu regions, %zu writable/executable regions; no VM created\n",
                 count_regions, writable_executable);
    return persist();
#else
    return true;
#endif
}

bool inventory_safe_for_vm() {
    if (!inventory_safe) {
        std::fprintf(stderr, "[el1-audit] unsafe executable backing in inventory; refusing VM creation\n");
#ifdef EL1_MAPPING_JOURNAL_DIAGNOSTICS
        checkpoint("VM-refused-unsafe-executable-backing");
#endif
    }
#ifdef EL1_MAPPING_JOURNAL_DIAGNOSTICS
    if (failed) return false;
#endif
    return initialized && inventory_safe;
}

void reset() {
    const std::lock_guard held(bindings_lock);
    bindings.clear();
}

size_t unmap_process_memory(uint64_t address, size_t bytes) {
    if (!bytes || address + bytes < address) return 0;
    const uint64_t end = address + bytes;
    const std::lock_guard held(bindings_lock);
    size_t unmapped = 0;
    std::vector<binding> kept;
    kept.reserve(bindings.size() + 2);
    for (const binding &b : bindings) {
        const uint64_t b_end = b.address + b.bytes;
        if (!b.process || b_end <= address || b.address >= end) { kept.push_back(b); continue; }
        const uint64_t lo = std::max<uint64_t>(address, b.address), hi = std::min<uint64_t>(end, b_end);
        if (hv_vm_unmap(b.ipa + (lo - b.address), hi - lo) != HV_SUCCESS) { kept.push_back(b); continue; }
        unmapped += hi - lo;
        if (b.address < lo) kept.push_back({b.host, b.address, b.ipa, lo - b.address, b.flags, true});
        if (hi < b_end) {
            const uint64_t past = hi - b.address;
            kept.push_back({b.host + past, hi, b.ipa + past, b_end - hi, b.flags, true});
        }
    }
    bindings = std::move(kept);
    return unmapped;
}

bool shared_process_range(uint64_t address, size_t bytes, bool writable) {
    if (!bytes || address + bytes < address) return false;
    const std::lock_guard held(bindings_lock);
    const uint64_t end = address + bytes;
    while (address < end) {
        bool found = false;
        for (const auto &b : bindings) {
            if (b.host != b.address || address < b.address || address - b.address >= b.bytes ||
                !(b.flags & HV_MEMORY_READ) || (writable && !(b.flags & HV_MEMORY_WRITE))) continue;
            address = std::min(end, b.address + b.bytes);
            found = true;
            break;
        }
        if (!found) return false;
    }
    return true;
}

bool bound(uint64_t address, size_t bytes, hv_memory_flags_t needed) {
    if (!bytes || address + bytes < address) return false;
    const std::lock_guard held(bindings_lock);
    const uint64_t end = address + bytes;
    while (address < end) {
        bool found = false;
        for (const auto &b : bindings) {
            if (b.address == no_address || address < b.address || address - b.address >= b.bytes ||
                (b.flags & needed) != needed) continue;
            address = std::min(end, b.address + b.bytes);
            found = true;
            break;
        }
        if (!found) return false;
    }
    return true;
}

hv_return_t map(void *pointer, uint64_t address, uint64_t ipa, size_t bytes, hv_memory_flags_t flags,
                const char *purpose, bool *policy_rejected) {
    const auto host = reinterpret_cast<uintptr_t>(pointer);
    const auto granule = static_cast<uint64_t>(getpagesize());
    const char *reason = nullptr;
    if (policy_rejected) *policy_rejected = true;
    if (!initialized) return HV_ERROR;
#ifdef EL1_MAPPING_JOURNAL_DIAGNOSTICS
    if (failed) return HV_ERROR;
#endif
    if (!host || !bytes || granule < 4096 || (granule & (granule - 1)) ||
        ((host | ipa | bytes) & (granule - 1))) reason = "alignment";
    else if (host + bytes < host || ipa < physical_memory::chunk || ipa >= physical_memory::limit ||
             bytes > physical_memory::limit - ipa)
        reason = "range";
    else if ((flags & (HV_MEMORY_WRITE | HV_MEMORY_EXEC)) == (HV_MEMORY_WRITE | HV_MEMORY_EXEC) &&
             !code_memory::contains(host, bytes))
        reason = "unverified-writable-executable-backing";
    else if (!(flags & HV_MEMORY_READ) || (flags & ~(HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC)))
        reason = "permissions";
    if (!reason) reason = backing_rejection(host, bytes, flags);
    const std::lock_guard held(bindings_lock);
    for (const auto &b : bindings) {
        if (reason) break;
        if (ipa >= b.ipa && bytes <= b.bytes && ipa - b.ipa <= b.bytes - bytes &&
            host == b.host + (ipa - b.ipa) && flags == b.flags &&
            address == (b.address == no_address ? no_address : b.address + (ipa - b.ipa))) return HV_SUCCESS;
        if (ipa < b.ipa + b.bytes && b.ipa < ipa + bytes) reason = "overlapping-IPA";
    }
#ifdef EL1_MAPPING_JOURNAL_DIAGNOSTICS
    if (!record(reason ? reason : purpose, host, ipa, bytes, flags)) return HV_ERROR;
#endif
    if (reason) {
        std::fprintf(stderr, "[el1-audit] rejected %s: %s host=%p ipa=%#llx bytes=%zu\n",
                     purpose, reason, pointer, static_cast<unsigned long long>(ipa), bytes);
        return HV_BAD_ARGUMENT;
    }
    const auto result = hv_vm_map(pointer, ipa, bytes, flags);
#ifdef EL1_MAPPING_JOURNAL_DIAGNOSTICS
    if (!record("map-result", host, ipa, bytes, result)) return HV_ERROR;
#endif
    if (policy_rejected) *policy_rejected = false;
    if (result == HV_SUCCESS)
        bindings.push_back({host, address, ipa, bytes, flags, std::strncmp(purpose, "process", 7) == 0});
    return result;
}
}
#endif
