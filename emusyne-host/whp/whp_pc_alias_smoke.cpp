// Exercise the production adapter's private mapping callbacks inside WHP.
// Include the implementation in this test translation unit so no test-only
// entry points or branches are added to the frontend's resident fault path.
#include "pc_whp.cpp"

namespace {
constexpr size_t page = 4096;
whp::adapter fixture;
uint64_t base;
alignas(page) uint64_t replacement[page / sizeof(uint64_t)];
alignas(page) uint64_t revoked[page / sizeof(uint64_t)];
volatile unsigned faults;

void *at(size_t slot, size_t subpage = 0) {
    return reinterpret_cast<void *>(base + slot * whp::alias_bytes + subpage * page);
}

volatile uint64_t &value(size_t slot, size_t subpage = 0) {
    return *static_cast<volatile uint64_t *>(at(slot, subpage));
}

bool repair(void *, whp::fault_context &context) {
    if (context.address < base || context.address >= base + (whp::alias_capacity + 1) * whp::alias_bytes ||
        (context.error & 2)) return false;
    faults = faults + 1;
    return whp::map_memory(context.address & ~uint64_t(page - 1), revoked, page, false);
}

bool anonymous(size_t slot) {
    return whp::mapper::map(&fixture, at(slot), whp::alias_bytes, PROT_READ | PROT_WRITE,
                    MAP_FIXED | MAP_ANON, -1, 0) == at(slot);
}

int payload(void *) {
    // Fill every slot in non-address order, warming all eight translations.
    // The odd stride visits each slot in the power-of-two capacity once.
    for (size_t n = 0; n < whp::alias_capacity; ++n) {
        const size_t slot = (n * 13) % whp::alias_capacity;
        if (!anonymous(slot)) return 1;
        for (size_t p = 0; p < 8; ++p) value(slot, p) = 0x100000 + slot * 8 + p;
    }
    if (fixture.free_count || fixture.aliases_used != whp::alias_capacity ||
        anonymous(whp::alias_capacity)) return 2;

    // A partial unmap must retain the allocation until its last subpage dies.
    // Read the revoked address to prove that its previously hot TLB entry died.
    if (whp::mapper::unmap(&fixture, at(0), page) || fixture.free_count) return 3;
    const unsigned before = faults;
    if (value(0) != revoked[0] || faults != before + 1) return 4;
    for (size_t p = 1; p < 8; ++p)
        if (value(0, p) != 0x100000 + p) return 5;
    if (whp::mapper::unmap(&fixture, at(0, 1), 7 * page) || fixture.free_count != 1 ||
        !anonymous(whp::alias_capacity)) return 6;
    for (size_t p = 0; p < 8; ++p) value(whp::alias_capacity, p) = 0x200000 + p;
    // The repaired old alias must not suddenly reference a recycled slot.
    if (value(0) != revoked[0]) return 7;
    if (whp::mapper::unmap(&fixture, at(0), whp::alias_bytes)) return 8;

    // Replacing seven subpages with stable file backing still cannot recycle
    // the eighth. Replacing the last one releases exactly one slot.
    for (size_t p = 0; p < 8; ++p) {
        if (whp::mapper::map(&fixture, at(1, p), page, PROT_READ | PROT_WRITE,
                     MAP_FIXED, 123, 0) != at(1, p) || value(1, p) != replacement[0]) return 9;
        if (fixture.free_count != (p == 7 ? 1u : 0u)) return 10;
    }
    if (!anonymous(0)) return 11;
    value(0) = 0x300000;
    for (size_t p = 0; p < 8; ++p)
        if (value(1, p) != replacement[0]) return 12;

    // Many complete pool turnovers catch leaked slots, duplicate free-list
    // entries and incorrect sorted-range compaction. Surviving pages retain
    // independent contents even when their former neighbors are recycled.
    for (unsigned round = 0; round < 4; ++round) {
        if (whp::mapper::unmap(&fixture, at(0), (whp::alias_capacity + 1) * whp::alias_bytes) ||
            fixture.free_count != whp::alias_capacity || fixture.aliases_used) return 13;
        for (size_t n = 0; n < whp::alias_capacity; ++n) {
            const size_t slot = (n * 17) % whp::alias_capacity;
            if (!anonymous(slot)) return 14;
            value(slot) = 0x400000 + round * whp::alias_capacity + slot;
        }
        for (size_t slot = 0; slot < whp::alias_capacity; ++slot)
            if (value(slot) != 0x400000 + round * whp::alias_capacity + slot) return 15;
    }
    if (whp::mapper::unmap(&fixture, at(0), (whp::alias_capacity + 1) * whp::alias_bytes) ||
        fixture.free_count != whp::alias_capacity || fixture.aliases_used) return 16;
    return 0;
}
}

int main() {
    const size_t bytes = whp::alias_bytes * whp::alias_capacity;
    fixture.alias_pool = static_cast<uint8_t *>(VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    void *reservation = VirtualAlloc(nullptr, bytes + whp::alias_bytes, MEM_RESERVE, PAGE_NOACCESS);
    base = reinterpret_cast<uint64_t>(reservation);
    replacement[0] = 0xfeed0123;
    revoked[0] = 0xdeadcafe;
    for (size_t n = 0; n < whp::alias_capacity; ++n) fixture.free_slots[n] = static_cast<uint16_t>(n);
    fixture.free_count = whp::alias_capacity;
    const bool ready = fixture.alias_pool && reservation && whp::initialize() && whp::add_runtime_modules() &&
        whp::add_memory(fixture.alias_pool, bytes, true) && whp::add_memory(replacement, page, true) &&
        whp::add_memory(revoked, page, true) && whp::mapper::backing(&fixture, 123, 0, replacement, page) &&
        whp::set_fault_handler(nullptr, repair);
    const int result = ready ? whp::enter(payload, nullptr) : -1;
    const bool stopped = whp::shutdown();
    if (stopped) {
        if (fixture.alias_pool) VirtualFree(fixture.alias_pool, 0, MEM_RELEASE);
        if (reservation) VirtualFree(reservation, 0, MEM_RELEASE);
    }
    const bool pass = ready && result == 0 && faults == 1 && stopped;
    std::printf("WHP production aperture alias reuse: capacity=%zu turnovers=4 faults=%u result=%d %s\n",
                whp::alias_capacity, faults, result, pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}
