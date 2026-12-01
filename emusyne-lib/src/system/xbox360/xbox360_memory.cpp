#include <bit>
#include <cstdio>

#include "helpers/report_unmodelled.h"
#include "xbox360_bus.h"

namespace XBOX360 {
namespace {

// The I/O window's address for a physical one in either of its two places.
bool io_window(u64 physical, u32 size, u32 &io) {
    u64 low = physical;
    if (physical >= IO_ALIAS + IO_LOW && physical < IO_ALIAS + IO_HIGH) low = physical - IO_ALIAS;
    if (low < IO_LOW || low + size > IO_HIGH) return false;
    io = static_cast<u32>(low);
    return true;
}

// The CPU's view of a little-endian register: its bytes in the opposite order.
u64 swap_lanes(u64 v, u32 size) {
    switch (size) {
        case 2: return std::byteswap(static_cast<u16>(v));
        case 4: return std::byteswap(static_cast<u32>(v));
        case 8: return std::byteswap(v);
        default: return v;
    }
}

} // namespace

// Hypervisor real mode only; translation with MSR IR/DR set is not modelled yet. A top bit set
// names the low 42 bits as the physical address. Otherwise the address is ORed with HRMOR (CB 8192
// sets HRMOR to 0x17A03000000 and rfids to 0x030036C0, where it has copied itself at +0x36C0).
// While HRMOR is zero, the stand-in boot ROM's page maps BOOT_PAGE_EA to its RAM.
bool core::translate(u64 ea, u64 &physical) const {
    // Callers report the failure: with IR or DR set, addresses go through the SLB and TLB.
    if (cpu.regs.msr & (PPC::MSR_IR | PPC::MSR_DR)) return false;
    if (ea >> 63) {
        physical = ea & 0x3ffffffffffull;
        return true;
    }
    const u64 hrmor = cpu.regs.hrmor;
    if (!hrmor && ea >= BOOT_PAGE_EA && ea < BOOT_PAGE_EA + SRAM_SIZE) {
        report_unmodelled("xbox360 memory", "the stand-in boot ROM's page: its RAM mapped without a TLB");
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
        report_unmodelled("xbox360 memory", "a protected RAM view (by its mode byte) read as plain RAM",
                          (physical >> 32) & 0xff);
        if (address + size <= RAM_SIZE) return ram ? ram.get() + address : nullptr;
    }
    if (physical >= SRAM_BASE && physical + size <= SRAM_BASE + SRAM_SIZE) return sram.data() + (physical - SRAM_BASE);
    // The flash window reads the logical bytes; writes go through the controller's registers.
    if (u32 io{}; !writing && io_window(physical, size, io) && io >= NAND_IO && io + size <= NAND_IO + nand.size())
        return nand.data() + (io - NAND_IO);
    return nullptr;
}

// An access to a modelled device behind a BAR: true when one took it, false with the machine stopped
// where the device refused it, false and running where no modelled device is there.
bool core::bar_access(u32 io, u32 size, bool writing, u64 &value) {
    u32 bar{}, offset{};
    const PCI::function *f = pci.nearest_bar(io, bar, offset);
    if (!f || bar != 0) return false;
    enum { bridge, gpu, smc_bar } device;
    if (f->bus == 0 && f->device == 1 && f->fn == 0) device = bridge;
    else if (f->bus == 0 && f->device == 2 && f->fn == 0) device = gpu;
    else if (f->bus == 1 && f->device == 10 && f->fn == 0) device = smc_bar;
    else return false;
    if (f->bus == 1) report_unmodelled("xbox360 PCI", "bus 1 reached without the host bridge's address windows");
    char why[200];
    if (size != 4) {
        cpu.stop("a %u-byte %s at I/O %08x: PCI %s BAR0 +0x%x takes 32-bit accesses only here", size,
                 writing ? "write" : "read", io, f->name, offset);
        return false;
    }
    bool ok;
    if (writing) {
        const u32 reg = static_cast<u32>(swap_lanes(value, 4));
        ok = device == bridge ? xenos_bridge.write(offset, reg, why, sizeof why)
             : device == gpu  ? xenos_gpu.write(offset, reg, why, sizeof why)
                              : smc.write(offset, reg, why, sizeof why);
    } else {
        u32 reg{};
        ok = device == bridge ? xenos_bridge.read(offset, reg, why, sizeof why)
             : device == gpu  ? xenos_gpu.read(offset, reg, why, sizeof why)
                              : smc.read(offset, reg, why, sizeof why);
        if (ok) value = swap_lanes(reg, 4);
    }
    if (!ok) cpu.stop("%s at I/O %08x: %s", writing ? "write" : "read", io, why);
    return ok;
}

// An I/O-window access the flash window did not take: PCI configuration space, or a device behind a
// BAR. Anything not modelled stops the machine, naming the PCI function and BAR it falls in.
bool core::io_read(u32 io, u32 size, u64 &value) {
    char why[200];
    if (io >= PCI::CONFIG_BASE && io < PCI::CONFIG_END) {
        u32 le{};
        if (size > 4 || !pci.config_read(io - PCI::CONFIG_BASE, size, le, why, sizeof why)) {
            cpu.stop("%s", size > 4 ? "a configuration read wider than a dword" : why);
            return false;
        }
        value = swap_lanes(le, size);
        return true;
    }
    if (bar_access(io, size, false, value)) return true;
    if (cpu.stopped) return false;
    u32 bar{}, offset{};
    if (const PCI::function *f = pci.nearest_bar(io, bar, offset))
        cpu.stop("read of %u bytes at I/O %08x: PCI %s BAR%u +0x%x, not modelled", size, io, f->name, bar, offset);
    else
        cpu.stop("read of %u bytes at I/O %08x: no device there is modelled", size, io);
    return false;
}

bool core::io_write(u32 io, u32 size, u64 value_in) {
    u64 value = value_in;
    char why[200];
    if (io >= PCI::CONFIG_BASE && io < PCI::CONFIG_END) {
        if (size > 4 ||
            !pci.config_write(io - PCI::CONFIG_BASE, size, static_cast<u32>(swap_lanes(value, size)), why, sizeof why)) {
            cpu.stop("%s", size > 4 ? "a configuration write wider than a dword" : why);
            return false;
        }
        return true;
    }
    if (bar_access(io, size, true, value)) return true;
    if (cpu.stopped) return false;
    u32 bar{}, offset{};
    if (const PCI::function *f = pci.nearest_bar(io, bar, offset))
        cpu.stop("write of %u bytes (%llx) at I/O %08x: PCI %s BAR%u +0x%x, not modelled", size,
                 static_cast<unsigned long long>(value), io, f->name, bar, offset);
    else
        cpu.stop("write of %u bytes (%llx) at I/O %08x: no device there is modelled", size,
                 static_cast<unsigned long long>(value), io);
    return false;
}

u64 core::read(u64 ea, u32 size) {
    u64 physical{};
    if (!translate(ea, physical)) {
        cpu.stop("read of %u bytes at %016llx: MSR IR/DR set, and translation is not modelled", size, static_cast<unsigned long long>(ea));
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
    if (u32 io{}; io_window(physical, size, io)) {
        u64 v{};
        io_read(io, size, v);
        return v;
    }
    cpu.stop("read of %u bytes at %016llx (physical %011llx): unmodelled", size, static_cast<unsigned long long>(ea),
             static_cast<unsigned long long>(physical));
    return 0;
}

void core::write(u64 ea, u32 size, u64 value) {
    u64 physical{};
    if (!translate(ea, physical)) {
        cpu.stop("write of %u bytes at %016llx: MSR IR/DR set, and translation is not modelled", size, static_cast<unsigned long long>(ea));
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
    if (u32 io{}; io_window(physical, size, io)) {
        io_write(io, size, value);
        return;
    }
    cpu.stop("write of %u bytes (%016llx) at %016llx (physical %011llx): unmodelled", size,
             static_cast<unsigned long long>(value), static_cast<unsigned long long>(ea),
             static_cast<unsigned long long>(physical));
}

u32 core::fetch(u64 ea) {
    return static_cast<u32>(read(ea, 4));
}

} // namespace XBOX360
