// RAM's 512 MB are GPU addresses 0 up. An address in the memory hub's PG or WRITEBACK aperture (set
// by Direct3D through the ring, REG::PG_START) is taken as its low 29 bits, as Xenia takes every GPU
// address (its TranslatePhysical): no source says where those apertures lead. 1888's bootanim writes
// a fence into the WRITEBACK aperture (C0000282), which lands so at 0x280, a gap between the
// hypervisor's interrupt vectors that nothing else uses.
bool core::physical(u32 address, u32 &at, char *why, size_t why_size) const {
    const u32 a = address & ~3u;
    if (port.ram && u64{a} + 4 <= port.ram_size) {
        at = a;
        return true;
    }
    const auto in = [&](u32 start, u32 size) { return file[size] && a >= file[start] && u64{a} + 4 <= u64{file[start]} + file[size]; };
    if (port.ram && (in(REG::PG_START, REG::PG_SIZE) || in(REG::WRITEBACK_START, REG::WRITEBACK_SIZE)) &&
        u64{a & 0x1fffffffu} + 4 <= port.ram_size) {
        report_unmodelled("xenos CP", "an address in the memory hub's PG or WRITEBACK aperture: its low 29 bits (Xenia's rule, inferred)");
        at = a & 0x1fffffffu;
        return true;
    }
    std::snprintf(why, why_size, "Xenos CP: GPU address %08x is in no known aperture (RAM's 512 MB, PG, WRITEBACK)", address);
    return false;
}

bool core::ram_read(u32 address, u32 &value, char *why, size_t why_size) const {
    u32 at = 0;
    if (!physical(address, at, why, why_size)) return false;
    const u8 *p = port.ram + at;
    value = gpu_swap(u32{p[0]} | u32{p[1]} << 8 | u32{p[2]} << 16 | u32{p[3]} << 24, address);
    return true;
}
