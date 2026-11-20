// Hardware experiment: observe, rather than assume, cross-page store behavior.
// Only stage 1 has independent 4 KiB pages. Registered stage-2 backing always
// consists of complete 16 KiB host pages. No disk image or PC replay is used.
#include "el1_host.h"
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

extern "C" {
void probe_strh(void *, uint64_t);
void probe_strw(void *, uint64_t);
void probe_strx(void *, uint64_t);
void probe_strd(void *, uint64_t);
void probe_strq(void *, uint64_t);
void probe_stpx(void *, uint64_t);
void probe_stpq(void *, uint64_t);
extern const uint32_t probe_strh_pc, probe_strw_pc, probe_strx_pc, probe_strd_pc;
extern const uint32_t probe_strq_pc, probe_stpx_pc, probe_stpq_pc;
}

// Each exported *_pc names exactly one store with no address writeback. The
// fault handler skips only that instruction, preserving any bytes the hardware
// already wrote so they can be observed after a DSB. No C++ unaligned access.
asm(".text\n"
    ".p2align 2\n.globl _probe_strh\n.globl _probe_strh_pc\n"
    "_probe_strh:\n_probe_strh_pc:\nstrh w1, [x0]\nret\n"
    ".p2align 2\n.globl _probe_strw\n.globl _probe_strw_pc\n"
    "_probe_strw:\n_probe_strw_pc:\nstr w1, [x0]\nret\n"
    ".p2align 2\n.globl _probe_strx\n.globl _probe_strx_pc\n"
    "_probe_strx:\n_probe_strx_pc:\nstr x1, [x0]\nret\n"
    ".p2align 2\n.globl _probe_strd\n.globl _probe_strd_pc\n"
    "_probe_strd:\nfmov d0, x1\n_probe_strd_pc:\nstr d0, [x0]\nret\n"
    ".p2align 2\n.globl _probe_strq\n.globl _probe_strq_pc\n"
    "_probe_strq:\ndup v0.2d, x1\n_probe_strq_pc:\nstr q0, [x0]\nret\n"
    ".p2align 2\n.globl _probe_stpx\n.globl _probe_stpx_pc\n"
    "_probe_stpx:\nmov x2, x1\n_probe_stpx_pc:\nstp x1, x2, [x0]\nret\n"
    ".p2align 2\n.globl _probe_stpq\n.globl _probe_stpq_pc\n"
    "_probe_stpq:\ndup v0.2d, x1\n_probe_stpq_pc:\nstp q0, q0, [x0]\nret\n");

namespace {
constexpr uint64_t window = 0x02000000;
constexpr size_t backing_bytes = 32768;
constexpr uint8_t untouched = 0x3c, written = 0xa5;
constexpr uint64_t store_value = 0xa5a5a5a5a5a5a5a5ull;
struct operation {
    const char *name;
    unsigned bytes;
    void (*store)(void *, uint64_t);
    const uint32_t *pc;
};
const operation operations[] = {
    {"strh", 2, probe_strh, &probe_strh_pc},
    {"str_w", 4, probe_strw, &probe_strw_pc},
    {"str_x", 8, probe_strx, &probe_strx_pc},
    {"str_d", 8, probe_strd, &probe_strd_pc},
    {"str_q", 16, probe_strq, &probe_strq_pc},
    {"stp_x", 16, probe_stpx, &probe_stpx_pc},
    {"stp_q", 32, probe_stpq, &probe_stpq_pc},
};
struct layout {
    const char *name;
    unsigned first, second;
    uint64_t base;
};
const layout layouts[] = {
    {"contiguous_inside_16k", 0, 4096, window},
    {"contiguous_across_16k", 12288, 16384, window + 12288},
    {"scattered_inside_16k", 0, 12288, window},
};
enum protection { writable, read_only, unmapped };
constexpr const char *protection_names[] = {"rw_control", "read_only", "unmapped"};
struct row {
    const operation *op{};
    const layout *mapping{};
    protection prot{};
    unsigned split{}, trials{}, faults{}, partial_trials{}, first_min{999}, first_max{};
    unsigned second_min{999}, second_max{}, invalid_bytes{}, bad_faults{};
    uint64_t syndrome{}, far{};
};
struct state {
    unsigned char *backing{};
    row *active{};
    volatile bool armed{};
    volatile unsigned faults{}, bad_faults{};
    volatile uint64_t syndrome{}, far{};
    unsigned repetitions{}, count{}, failures{};
    std::array<row, 711> rows{};
};

bool fault(void *opaque, uint64_t address, uint64_t syndrome, el1::fault_context &context) {
    auto &s = *static_cast<state *>(opaque);
    const row *r = s.active;
    if (!s.armed || !r || context.pc != reinterpret_cast<uint64_t>(r->op->pc))
        return false; // an unexpected fault never gets silently skipped
    s.faults = s.faults + 1;
    s.far = address;
    s.syndrome = syndrome;
    const unsigned dfsc = syndrome & 63;
    const bool expected_class = r->prot == read_only ? dfsc == 15 : dfsc == 7;
    if (!(syndrome & (1u << 6)) || address < r->mapping->base + 4096 ||
        address >= r->mapping->base + 4096 + r->op->bytes - r->split || !expected_class)
        s.bad_faults = s.bad_faults + 1;
    context.pc += 4;
    return true;
}

int payload(void *opaque) {
    auto &s = *static_cast<state *>(opaque);
    for (unsigned i = 0; i < s.count; ++i) {
        auto &r = s.rows[i];
        const auto &m = *r.mapping;
        s.active = &r;
        for (unsigned trial = 0; trial < s.repetitions; ++trial) {
            auto *first = s.backing + m.first + 4096 - r.split;
            auto *second = s.backing + m.second;
            // Include sentinels outside the entire store footprint.
            std::memset(s.backing + m.first + 4096 - 64, untouched, 64);
            std::memset(second, untouched, 64);
            asm volatile("dsb sy" ::: "memory");
            if (!el1::map_resident_memory(m.base, s.backing + m.first, 4096, true) ||
                !el1::map_resident_memory(m.base + 4096, second, 4096, true)) return 1;
            if (r.prot == read_only &&
                !el1::protect_resident_memory(m.base + 4096, 4096, true, false)) return 1;
            if (r.prot == unmapped && !el1::unmap_resident_memory(m.base + 4096, 4096)) return 1;
            s.faults = 0;
            s.bad_faults = 0;
            s.syndrome = 0;
            s.far = 0;
            s.armed = true;
            r.op->store(reinterpret_cast<void *>(m.base + 4096 - r.split), store_value);
            asm volatile("dsb sy" ::: "memory");
            s.armed = false;
            unsigned first_changed = 0, second_changed = 0, invalid = 0;
            for (unsigned b = 0; b < r.split; ++b) {
                const uint8_t value = static_cast<volatile uint8_t *>(first)[b];
                first_changed += value != untouched;
                invalid += value != untouched && value != written;
            }
            for (unsigned b = 0; b < r.op->bytes - r.split; ++b) {
                const uint8_t value = static_cast<volatile uint8_t *>(second)[b];
                second_changed += value != untouched;
                invalid += value != untouched && value != written;
            }
            for (unsigned b = 0; b < 64 - r.split; ++b)
                invalid += s.backing[m.first + 4096 - 64 + b] != untouched;
            for (unsigned b = r.op->bytes - r.split; b < 64; ++b)
                invalid += second[b] != untouched;
            r.trials++;
            r.faults += s.faults;
            r.bad_faults += s.bad_faults;
            r.syndrome = s.syndrome;
            r.far = s.far;
            r.invalid_bytes += invalid;
            r.partial_trials += s.faults && first_changed;
            if (first_changed < r.first_min) r.first_min = first_changed;
            if (first_changed > r.first_max) r.first_max = first_changed;
            if (second_changed < r.second_min) r.second_min = second_changed;
            if (second_changed > r.second_max) r.second_max = second_changed;
            const bool valid = r.prot == writable
                ? !s.faults && first_changed == r.split && second_changed == r.op->bytes - r.split
                : s.faults == 1 && !s.bad_faults && !second_changed;
            s.failures += !valid || invalid;
        }
    }
    s.active = nullptr;
    return s.failures ? 1 : 0;
}
}

int main(int argc, char **argv) {
    if (argc != 2 || (std::strcmp(argv[1], "0") && std::strcmp(argv[1], "1"))) {
        std::fprintf(stderr, "usage: el1-store-fault-probe 0|1  (TSO off|on)\n");
        return 2;
    }
    if (getpagesize() != 16384) return 2;
    state s{};
    s.repetitions = 64;
    for (const auto &op : operations)
        for (const auto &mapping : layouts)
            for (auto prot : {writable, read_only, unmapped})
                for (unsigned split = 1; split < op.bytes; ++split) {
                    if (s.count >= s.rows.size()) return 2;
                    auto &r = s.rows[s.count++];
                    r.op = &op; r.mapping = &mapping; r.prot = prot; r.split = split;
                }
    s.backing = static_cast<unsigned char *>(mmap(nullptr, backing_bytes,
        PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0));
    if (s.backing == MAP_FAILED || !el1::set_tso_memory_model(argv[1][0] == '1') ||
        !el1::add_resident_memory_backing(s.backing, backing_bytes) ||
        !el1::add_resident_memory_window(reinterpret_cast<void *>(window), 65536)) return 1;
    const el1::resident_memory_backend backend{&s, &fault};
    if (!el1::set_resident_memory_backend(&backend)) return 1;
    const int rc = el1::enter(payload, &s);
    const bool closed = el1::shutdown();
    std::puts("tso,op,bytes,layout,second_page,first_bytes,trials,faults,partial_trials,first_changed_min,first_changed_max,second_changed_min,second_changed_max,invalid_bytes,bad_faults,esr,far,opcode");
    unsigned trials = 0, faults = 0, partial = 0;
    for (unsigned i = 0; i < s.count; ++i) {
        const auto &r = s.rows[i];
        std::printf("%s,%s,%u,%s,%s,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%llx,%llx,%08x\n",
            argv[1], r.op->name, r.op->bytes, r.mapping->name, protection_names[r.prot],
            r.split, r.trials, r.faults, r.partial_trials, r.first_min, r.first_max,
            r.second_min, r.second_max, r.invalid_bytes, r.bad_faults,
            static_cast<unsigned long long>(r.syndrome), static_cast<unsigned long long>(r.far), *r.op->pc);
        trials += r.trials; faults += r.faults; partial += r.partial_trials;
    }
    std::fprintf(stderr, "STORE-FAULT-PROBE tso=%s cases=%u trials=%u faults=%u partial=%u failures=%u payload=%d closed=%d\n",
        argv[1], s.count, trials, faults, partial, s.failures, rc, closed);
    // Backing remains owned until process exit, after explicit vCPU/VM teardown.
    return rc || !closed || s.failures;
}
