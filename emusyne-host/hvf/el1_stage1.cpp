#include "el1_stage1.h"
#include "el1_mapping_profile.h"
#include "el1_physical.h"
#include <algorithm>
#include <cstring>

#if defined(__APPLE__) && defined(__aarch64__)
namespace el1 {
namespace {
constexpr uint64_t address_mask = ((1ull << 40) - 1) & ~4095ull;
}

bool stage1_tables::valid_range(uint64_t address, size_t bytes) const {
    return bytes && !((address | bytes) & 4095) &&
           address < va_limit_ && bytes <= va_limit_ - address;
}

bool stage1_tables::initialize(uint64_t *root, void *pool, size_t bytes, unsigned va_bits) {
    if (va_bits != 39 && va_bits != 48) return false;
    va_limit_ = 1ull << va_bits;
    const uint64_t process_limit = std::min(va_limit_, physical_memory::process_limit);
    const auto root_address = reinterpret_cast<uintptr_t>(root), pool_address = reinterpret_cast<uintptr_t>(pool);
    if (!root || !pool || (root_address & 4095) || ((pool_address | bytes) & 4095) || !bytes ||
        root_address >= process_limit || pool_address >= process_limit ||
        bytes > process_limit - pool_address) return false;
    // The pool is one run in the VM, so that a table's address there gives its address here.
    if (!physical_memory::place(root_address, 4096) || !physical_memory::place(pool_address, bytes) ||
        physical_memory::run(pool_address, bytes) != bytes) return false;
    root_physical_ = physical_memory::of(root_address);
    pool_physical_ = physical_memory::of(pool_address);
    root_ = root;
    pool_ = static_cast<uint64_t *>(pool);
    capacity_ = bytes / 4096;
    used_ = 0;
    std::memset(root_, 0, 4096);
    // In 48-bit mode a valid mmap can sit above the first 512 GiB.
    for (uint64_t bank = 0; bank < process_limit >> 39; ++bank) {
        auto *l1 = root_;
        if (va_bits == 48) {
            l1 = allocate();
            if (!l1) return false;
            root_[bank] = physical(l1) | 3;
        }
        for (uint64_t n = 0; n < 512; n++) {
            auto *l2 = allocate();
            if (!l2) return false;
            for (uint64_t k = 0; k < 512; k++)
                l2[k] = physical_memory::of((bank << 39) | (n << 30) | (k << 21)) | 0x701;
            l1[n] = physical(l2) | 3;
        }
    }
    return prepare_process_memory(root_address, 4096) && prepare_process_memory(pool_address, bytes);
}

void stage1_tables::placed(uint64_t address, size_t bytes) {
    constexpr uint64_t chunk = physical_memory::chunk;
    const uint64_t end = std::min(address + bytes, std::min(va_limit_, physical_memory::process_limit));
    for (address &= ~(chunk - 1); address < end; address += chunk) {
        const uint64_t to = physical_memory::of(address);
        auto *l1 = level1(address, false, false);
        auto *l2 = l1 && (l1[(address >> 30) & 511] & 1) ? table(l1[(address >> 30) & 511]) : nullptr;
        if (!l2 || to < chunk) continue;
        uint64_t &entry = l2[(address >> 21) & 511];
        const auto move = [to](uint64_t &e) {
            if (e && (e & address_mask) < physical_memory::chunk) e += to; // a page made unreadable keeps its address
        };
        if ((entry & 3) != 3) move(entry);
        else for (uint64_t n = 0; n < 512; ++n) move(table(entry)[n]);
    }
}

uint64_t *stage1_tables::table(uint64_t entry) const {
    return pool_ + ((entry & address_mask) - pool_physical_) / sizeof(uint64_t);
}

bool stage1_tables::prepare_process_memory(uint64_t address, size_t bytes) {
    const uint64_t process_limit = std::min(va_limit_, physical_memory::process_limit);
    if (!valid_range(address, bytes) || address >= process_limit ||
        bytes > process_limit - address) return false;
    for (uint64_t next = address; next < address + bytes;) {
        if (!leaf(next, true, false)) return false;
        next = std::min(address + bytes, ((next >> 21) + 1) << 21);
    }
    return true;
}

uint64_t *stage1_tables::allocate() {
    if (used_ == capacity_) return nullptr;
    if (mapping_profile::active) ++mapping_profile::data.allocations;
    auto *table = pool_ + used_++ * 512;
    std::memset(table, 0, 4096);
    return table;
}

void stage1_tables::sync(uint64_t address, bool large, bool resident) {
    if (!resident) return;
    if (mapping_profile::active)
        ++(large ? mapping_profile::data.tlbi_all : mapping_profile::data.tlbi_page);
    if (large) {
        if (broadcast) asm volatile("dsb ishst\n tlbi vmalle1is\n dsb ish\n isb" ::: "memory");
        else asm volatile("dsb ishst\n tlbi vmalle1\n dsb ish\n isb" ::: "memory");
    } else if (broadcast) {
        asm volatile("dsb ishst\n tlbi vae1is, %0\n dsb ish\n isb" ::"r"(address >> 12) : "memory");
    } else {
        asm volatile("dsb ishst\n tlbi vae1, %0\n dsb ish\n isb"
                     ::"r"(address >> 12) : "memory");
    }
}

void stage1_tables::sync_range(uint64_t address, size_t bytes, bool resident) {
    if (!resident) return;
    if (bytes > 16 * 4096) {
        sync(address, true, resident);
        return;
    }
    if (mapping_profile::active) mapping_profile::data.tlbi_page += bytes / 4096;
    asm volatile("dsb ishst" ::: "memory");
    if (broadcast)
        for (size_t n = 0; n < bytes; n += 4096)
            asm volatile("tlbi vae1is, %0" ::"r"((address + n) >> 12) : "memory");
    else
        for (size_t n = 0; n < bytes; n += 4096)
            asm volatile("tlbi vae1, %0" ::"r"((address + n) >> 12) : "memory");
    asm volatile("dsb ish\n isb" ::: "memory");
}

void stage1_tables::replace(uint64_t *entry, uint64_t value, uint64_t address,
                           bool large, bool resident) {
    const uint64_t old = *entry;
    if (resident && mapping_profile::active) {
        auto &p = mapping_profile::data;
        if (old == value) ++p.noop;
        else if (large) ++p.table;
        else if (!(old & 1)) ++p.install;
        else if (!(value & 1)) ++p.revoke;
        else if (((old ^ value) & ~0x80ull) == 0) ++p.permission;
        else ++p.rebind;
    }
    if (old == value) return;
    // AP[2] (bit 7) may change in a live leaf without break-before-make.
    // Revocation also needs only the final invalid descriptor and one TLBI.
    // Keep full BBM for physical/attribute changes and block/table replacement.
    const bool break_first = (old & value & 1) &&
                             (large || ((old ^ value) & ~0x80ull));
    if (break_first) {
        *entry = 0;
        sync(address, large, resident);
    }
    *entry = value;
    // Installing over an invalid descriptor needs no TLBI: the architecture never caches an
    // invalid entry, at any level.
    if (!(old & 1)) {
        if (resident) asm volatile("dsb ishst\n isb" ::: "memory");
        return;
    }
    sync(address, large, resident);
}

uint64_t *stage1_tables::child(uint64_t *entry, uint64_t address, unsigned shift,
                             bool create, bool resident) {
    const uint64_t old = *entry;
    if ((old & 3) == 3) return table(old);
    if (!create) return nullptr;
    auto *fresh = allocate();
    if (!fresh) return nullptr;
    if (old & 1) {
        const uint64_t base = (old & address_mask) & ~((1ull << shift) - 1);
        const uint64_t attrs = old & ~address_mask & ~3ull;
        const unsigned child_shift = shift - 9;
        const uint64_t type = child_shift == 12 ? 3 : 1;
        for (uint64_t n = 0; n < 512; n++)
            fresh[n] = (base + (n << child_shift)) | attrs | type;
    }
    if (resident) asm volatile("dsb ishst" ::: "memory");
    // Above one vCPU a block becomes its equivalent table in place. A break first would fault
    // every vCPU using the block, the editing one too when its own code or stack lies inside.
    if (broadcast && (old & 1)) {
        *entry = physical(fresh) | 3;
        sync(address, true, resident);
        return fresh;
    }
    replace(entry, physical(fresh) | 3, address, true, resident);
    return fresh;
}

uint64_t *stage1_tables::level1(uint64_t address, bool create, bool resident) {
    if (!root_ || address >= va_limit_) return nullptr;
    if (va_limit_ == (1ull << 39)) return root_;
    return child(root_ + (address >> 39), address, 39, create, resident);
}

uint64_t *stage1_tables::leaf(uint64_t address, bool create, bool resident) {
    if (resident && mapping_profile::active) ++mapping_profile::data.leaf_walks;
    auto *l1 = level1(address, create, resident);
    if (!l1) return nullptr;
    auto *l2 = child(l1 + ((address >> 30) & 511), address, 30, create, resident);
    if (!l2) return nullptr;
    auto *l3 = child(l2 + ((address >> 21) & 511), address, 21, create, resident);
    return l3 ? l3 + ((address >> 12) & 511) : nullptr;
}

bool stage1_tables::translate(uint64_t address, uint64_t &ipa, uint64_t &descriptor) const {
    if (!root_ || address >= va_limit_) return false;
    const uint64_t *level = root_;
    for (unsigned shift = va_limit_ == (1ull << 39) ? 30 : 39;; shift -= 9) {
        const auto entry = level[(address >> shift) & 511];
        if (!(entry & 1)) return false;
        if (shift == 12 || ((entry & 3) == 1 && shift < 39)) {
            const auto mask = (1ull << shift) - 1;
            ipa = (entry & address_mask & ~mask) | (address & mask);
            descriptor = entry;
            return true;
        }
        if ((entry & 3) != 3) return false;
        const auto pointer = entry & address_mask;
        if (pointer < pool_physical_ || pointer - pool_physical_ >= used_ * 4096) return false;
        level = table(entry);
    }
}

bool stage1_tables::map(uint64_t address, uint64_t ipa, size_t bytes, bool writable,
                        bool resident) {
    mapping_profile::scope profile(mapping_profile::data.map, bytes, resident);
    if (!valid_range(address, bytes) || (ipa & 4095) || ipa >= physical_memory::limit ||
        bytes > physical_memory::limit - ipa) return false;
    for (size_t n = 0; n < bytes; n += 4096) {
        auto *pte = leaf(address + n, true, resident);
        if (!pte) return false;
        // non-executable at stage 1
        const uint64_t attrs = (writable ? 0x703ull : 0x783ull) | (3ull << 53);
        replace(pte, (ipa + n) | attrs, address + n, false, resident);
    }
    return true;
}

bool stage1_tables::protect(uint64_t address, size_t bytes, bool readable, bool writable,
                            bool resident) {
    mapping_profile::scope profile(mapping_profile::data.protect, bytes, resident);
    if (!valid_range(address, bytes) || (writable && !readable)) return false;
    for (size_t n = 0; n < bytes; n += 4096) {
        auto *pte = leaf(address + n, true, resident);
        if (!pte || !*pte) return false;
        uint64_t value = *pte;
        if (!readable) value &= ~1ull;
        else value = (value | 1) & ~0x80ull;
        if (readable && !writable) value |= 0x80;
        replace(pte, value, address + n, false, resident);
    }
    return true;
}

bool stage1_tables::unmap(uint64_t address, size_t bytes, bool resident) {
    mapping_profile::scope profile(mapping_profile::data.unmap, bytes, resident);
    if (!root_ || !valid_range(address, bytes)) return false;
    const uint64_t initial_address = address;
    const uint64_t end = address + bytes;
    bool changed = false;
    while (address < end) {
        auto *l1 = level1(address, false, resident);
        if (!l1) {
            address = std::min(end, ((address >> 39) + 1) << 39);
            continue;
        }
        const uint64_t l1_end = std::min(end, ((address >> 30) + 1) << 30);
        auto *l1pte = l1 + ((address >> 30) & 511);
        if (!(*l1pte & 1)) { address = l1_end; continue; }
        if (((*l1pte & 3) == 1) && !(address & ((1ull << 30) - 1)) &&
            l1_end - address == (1ull << 30)) {
            *l1pte = 0;
            changed = true;
            address = l1_end;
            continue;
        }
        auto *l2 = child(l1pte, address, 30, true, resident);
        if (!l2) { sync(address, true, resident); return false; }
        while (address < l1_end) {
            const uint64_t l2_end = std::min(l1_end, ((address >> 21) + 1) << 21);
            auto *l2pte = l2 + ((address >> 21) & 511);
            if (!(*l2pte & 1)) { address = l2_end; continue; }
            if (((*l2pte & 3) == 1) && !(address & ((1ull << 21) - 1)) &&
                l2_end - address == (1ull << 21)) {
                *l2pte = 0;
                changed = true;
                address = l2_end;
                continue;
            }
            auto *l3 = child(l2pte, address, 21, true, resident);
            if (!l3) { sync(address, true, resident); return false; }
            for (; address < l2_end; address += 4096) {
                auto &pte = l3[(address >> 12) & 511];
                changed |= pte != 0;
                pte = 0;
            }
        }
    }
    if (changed) sync_range(initial_address, bytes, resident);
    return true;
}
} // namespace el1
#endif
