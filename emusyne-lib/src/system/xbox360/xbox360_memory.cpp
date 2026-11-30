#include <cstdio>

#include "xbox360_bus.h"

namespace XBOX360 {

// Hypervisor real mode only; translation with MSR IR/DR set is not modelled yet. A top bit set
// names the low 42 bits as the physical address. Otherwise the address is ORed with HRMOR (CB 8192
// sets HRMOR to 0x17A03000000 and rfids to 0x030036C0, where it has copied itself at +0x36C0).
// While HRMOR is zero, the stand-in boot ROM's page maps BOOT_PAGE_EA to its RAM.
bool core::translate(u64 ea, u64 &physical) const {
    if (ea >> 63) {
        physical = ea & 0x3ffffffffffull;
        return true;
    }
    const u64 hrmor = cpu.regs.hrmor;
    if (!hrmor && ea >= BOOT_PAGE_EA && ea < BOOT_PAGE_EA + SRAM_SIZE) {
        physical = SRAM_BASE + (ea - BOOT_PAGE_EA);
        return true;
    }
    physical = (ea & 0x3ffffffffffull) | hrmor;
    return true;
}

// The bytes of a plain-memory region, or nullptr for registers and unmapped space.
u8 *core::bytes_at(u64 physical, u32 size, bool writing) {
    if (physical + size <= RAM_SIZE) return ram ? ram.get() + physical : nullptr;
    // RAM's protected views: bit 40 marks one, bits 32-39 choose how it is encrypted or hashed and
    // with which key, and the low word is the RAM address. CB 8192 clears and copies itself to
    // 0x17A03000000 (RAM 0x03000000). The split is inferred from that use. Encryption and hashing are
    // identity here, as software cannot see them, so every view is the RAM itself.
    if ((physical >> 40) == 1) {
        const u64 address = physical & 0xffffffffull;
        if (address + size <= RAM_SIZE) return ram ? ram.get() + address : nullptr;
    }
    if (physical >= SRAM_BASE && physical + size <= SRAM_BASE + SRAM_SIZE) return sram.data() + (physical - SRAM_BASE);
    // The flash window reads the logical bytes; writes go through the controller's registers.
    if (!writing && physical >= NAND_BASE && physical + size <= NAND_BASE + nand.size())
        return nand.data() + (physical - NAND_BASE);
    return nullptr;
}

u64 core::read(u64 ea, u32 size) {
    u64 physical{};
    if (!translate(ea, physical)) {
        cpu.stop("read of %u bytes at %016llx: no translation", size, static_cast<unsigned long long>(ea));
        return 0;
    }
    if (const u8 *p = bytes_at(physical, size, false)) {
        u64 v = 0;
        for (u32 i = 0; i < size; ++i) v = (v << 8) | p[i];
        return v;
    }
    // Fuse lines read as whole doublewords.
    if (physical >= FUSE_BASE && physical < FUSE_BASE + FUSE_LINES * 0x200 && size == 8 &&
        ((physical - FUSE_BASE) & 0x1ff) == 0)
        return fuses[(physical - FUSE_BASE) / 0x200];
    if (u64 v{}; physical >= SOC::BASE && physical < SOC::END && soc.read(physical, size, v)) return v;
    cpu.stop("read of %u bytes at %016llx (physical %011llx): unmodelled", size, static_cast<unsigned long long>(ea),
             static_cast<unsigned long long>(physical));
    return 0;
}

void core::write(u64 ea, u32 size, u64 value) {
    u64 physical{};
    if (!translate(ea, physical)) {
        cpu.stop("write of %u bytes at %016llx: no translation", size, static_cast<unsigned long long>(ea));
        return;
    }
    if (u8 *p = bytes_at(physical, size, true)) {
        for (u32 i = 0; i < size; ++i) p[i] = static_cast<u8>(value >> (8 * (size - 1 - i)));
        return;
    }
    if (physical == POST_REG && size == 8) {
        const u8 code = static_cast<u8>(value >> 56);
        if (code != post) std::fprintf(stderr, "[xbox360] POST %02x\n", code);
        post = code;
        return;
    }
    if (physical >= SOC::BASE && physical < SOC::END && soc.write(physical, size, value)) return;
    cpu.stop("write of %u bytes (%016llx) at %016llx (physical %011llx): unmodelled", size,
             static_cast<unsigned long long>(value), static_cast<unsigned long long>(ea),
             static_cast<unsigned long long>(physical));
}

u32 core::fetch(u64 ea) {
    return static_cast<u32>(read(ea, 4));
}

} // namespace XBOX360
