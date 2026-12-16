// No Hypervisor framework is linked and no VM can be created by this test.
#include "el1_physical.h"
#include "el1_stage1.h"
#include "el1_mapping_audit.h"
#include "el1_code_memory.h"
#include "el1_identity_memory.h"
#include "dc_el1_mmu.h"
#include "mir-code-alloc.h"
#undef MAP_FAILED
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <crt_externs.h>
#include <string>
#include <sys/mman.h>

static unsigned hv_calls{};
static thread_local volatile unsigned char tls_probe[32768];
static uintptr_t allocator_test_page{};
static bool allocator_test_owns(const void *pointer) {
    const auto address = reinterpret_cast<uintptr_t>(pointer);
    // Model mimalloc's (p - 1) segment lookup, including the excluded exact
    // base, without linking an allocator or creating a VM in this test.
    return address > allocator_test_page && address < allocator_test_page + 16384;
}

extern "C" hv_return_t hv_vm_map(void *, hv_ipa_t, size_t, hv_memory_flags_t) {
    ++hv_calls; // test double; never enters Apple's framework/kernel
    return HV_SUCCESS;
}

int main() {
    unsigned checks = 0, failures = 0;
    auto check = [&](bool ok, const char *what) {
        ++checks;
        if (!ok) { ++failures; std::fprintf(stderr, "FAIL: %s\n", what); }
    };
    auto allocate = [](size_t size) {
        void *p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (p == MAP_FAILED) std::abort();
        return p;
    };
    // On a chunk's boundary: a table pool's chunks are its own (stage1_tables::initialize).
    auto allocate_chunks = [&](size_t size) {
        const auto at = reinterpret_cast<uintptr_t>(allocate(size + el1::physical_memory::chunk));
        return reinterpret_cast<void *>((at + el1::physical_memory::chunk - 1) & ~(el1::physical_memory::chunk - 1));
    };
    {
        using namespace el1::physical_memory;
        constexpr uint64_t high = 0xe012345000ull;
        check(of(high) == (high & (chunk - 1)) && of(1ull << 41) < chunk, "an address with no place is nowhere");
        check(place(high, 3 * chunk) && of(high) >= chunk && of(high) % chunk == high % chunk, "a place keeps the offset");
        check(run(high, 3 * chunk) == 3 * chunk, "chunks placed together are one run");
        const uint64_t before = of(high);
        const uint64_t taken = take(chunk + 1);
        check(taken && !(taken & (chunk - 1)) && place(high - chunk, 8 * chunk) && of(high) == before, "a place is kept");
        check(run(high - chunk, 8 * chunk) < 8 * chunk, "a run ends where the places part");
        check(used_bytes() < limit && !take(limit) && !place(process_limit, chunk), "the VM's space has an end");
        check(!place(0, process_limit), "more than the VM's space is refused");
        reset();
        check(of(high) < chunk && used_bytes() == chunk, "nothing placed after the VM is gone");
    }
    el1::stage1_tables tables[2];
    auto *ownership = static_cast<unsigned char *>(allocate(4 * 16384));
    using namespace el1::identity_memory;
    check(capture_thread(), "capture owner thread and dyld TLS templates");
    check(contains(reinterpret_cast<uintptr_t>(&tls_probe[0]), sizeof(tls_probe)),
          "complete multi-page TLS storage is owned before first use");
    check(!contains(reinterpret_cast<uintptr_t>(ownership), 16384), "readable anonymous memory not automatically owned");
    check(add(ownership + 4096, 4096), "register subpage with containing-host-page ownership");
    check(contains(reinterpret_cast<uintptr_t>(ownership), 16384), "registered containing page");
    check(!contains(reinterpret_cast<uintptr_t>(ownership + 16384), 16384), "neighbor remains unregistered");
    check(add(ownership + 32768, 16384), "register separated second range");
    check(intersections(reinterpret_cast<uintptr_t>(ownership), 65536).size() == 2, "two disjoint owned intersections");
    check(!contains(reinterpret_cast<uintptr_t>(ownership), 49152), "hole cannot become accessible by merging");
    check(!add(reinterpret_cast<void *>(1ull << 40), 16384), "reject unrepresentable identity address");
    check(add(ownership + 16384, 16384), "register gap explicitly");
    check(contains(reinterpret_cast<uintptr_t>(ownership), 49152), "explicit adjacent coverage merges");
    check(!contains(reinterpret_cast<uintptr_t>(ownership), 65536), "merge does not admit fourth page");
    allocator_test_page = reinterpret_cast<uintptr_t>(ownership + 49152);
    check(capture_allocator(&allocator_test_owns), "capture allocator interior ownership");
    check(contains(allocator_test_page, 16384), "allocator metadata page includes exact segment base");
    check(!contains(allocator_test_page + 16384, 16384), "allocator capture does not admit unowned neighbor");
    const std::string environment_probe(32768, 'q');
    check(setenv("EL1_PREFLIGHT_ENV_TEST", environment_probe.c_str(), 1) == 0,
          "create environment value spanning host pages");
    check(capture_environment(), "capture settled environment storage");
    char **environment = *_NSGetEnviron();
    size_t environment_count = 0;
    while (environment[environment_count]) ++environment_count;
    check(contains(reinterpret_cast<uintptr_t>(environment),
                   (environment_count + 1) * sizeof(*environment)),
          "environment pointer array and terminator are owned");
    check(contains(reinterpret_cast<uintptr_t>(getenv("EL1_PREFLIGHT_ENV_TEST")),
                   environment_probe.size() + 1),
          "complete environment value and terminator are owned");
    void *roots[2], *pools[2];
    constexpr size_t pool_bytes = 32u << 20;
    constexpr uint64_t window = 192ull << 30, ipa_base = 32ull << 30;
    constexpr uint64_t early = 0x11c988000ull, late = 0x8802000000ull;
    check(el1::physical_memory::place(early, 16384), "place memory before the tables are made");
    for (unsigned n = 0; n < 2; ++n) {
        roots[n] = allocate(16384); pools[n] = allocate_chunks(pool_bytes);
        auto &t = tables[n];
        check(t.initialize(static_cast<uint64_t *>(roots[n]), pools[n], pool_bytes, n ? 48 : 39), "initialize");
        for (uint64_t address : {uint64_t{0}, early, (1ull << 39) - 1, reinterpret_cast<uint64_t>(pools[n]) + 5 * 4096}) {
            uint64_t ipa{}, pte{};
            check(t.translate(address, ipa, pte) && ipa == el1::physical_memory::of(address), "initial places");
        }
        check(t.root_physical() == el1::physical_memory::of(reinterpret_cast<uint64_t>(roots[n])), "the root's place");
        for (uint64_t address : {1ull << 39, late, (1ull << 40) - 1}) {
            uint64_t ipa{}, pte{};
            const bool mapped = t.translate(address, ipa, pte);
            check(mapped == (n == 1) && (!mapped || ipa == el1::physical_memory::of(address)),
                  "48-bit tables cover every process address");
        }
        uint64_t outside_ipa{}, outside_pte{};
        check(!t.translate(1ull << 40, outside_ipa, outside_pte),
              "no entries past the process addresses");
        check(t.unmap(window, 128ull << 30, false), "clear PC reservation");
        uint64_t ipa{}, pte{};
        check(!t.translate(window, ipa, pte), "window inaccessible");
        check(t.map(window, ipa_base + 12288, 4096, false, false), "read-only alias");
        check(t.map(window + 4096, ipa_base + 4096, 4096, true, false), "neighbor independent alias");
        check(t.translate(window + 15, ipa, pte) && ipa == ipa_base + 12303 && (pte & 0x80), "read-only translation");
        check(t.translate(window + 4096, ipa, pte) && ipa == ipa_base + 4096 && !(pte & 0x80), "writable neighbor");
        check(t.protect(window, 4096, false, false, false), "NONE");
        check(!t.translate(window, ipa, pte), "NONE inaccessible");
        check(t.protect(window, 4096, true, true, false), "restore binding");
        check(t.translate(window, ipa, pte) && ipa == ipa_base + 12288 && !(pte & 0x80), "same binding RW");
        const auto size = t.used_bytes();
        for (unsigned k = 0; k < 4096; k++) {
            check(t.unmap(window, 4096, false), "repeated unmap");
            check(!t.translate(window, ipa, pte), "unmapped leaf");
            check(t.map(window, ipa_base + 12288, 4096, false, false), "repeated refill");
        }
        check(t.used_bytes() == size, "stable table footprint");
        check(!t.map(window, el1::physical_memory::limit, 4096, false, false), "reject IPA overflow");
        check(!t.map(window + 1, ipa_base, 4096, false, false), "reject misalignment");
    }
    {
        // A place given after the tables are made: as a block, as pages, and over a page made unreadable.
        uint64_t ipa{}, pte{};
        auto &t = tables[1];
        constexpr uint64_t chunk = el1::physical_memory::chunk;
        check(t.prepare_process_memory(late + chunk, 4096) && t.protect(late + chunk + 8192, 4096, false, false, false),
              "split a chunk with no place");
        check(t.translate(late + chunk, ipa, pte) && ipa < chunk, "its pages are nowhere");
        check(el1::physical_memory::place(late, 2 * chunk), "place it");
        t.placed(late, 2 * chunk);
        for (uint64_t address : {late + 123, late + chunk + 4096 + 5})
            check(t.translate(address, ipa, pte) && ipa == el1::physical_memory::of(address), "its entries follow");
        check(!t.translate(late + chunk + 8192, ipa, pte) && t.protect(late + chunk + 8192, 4096, true, true, false) &&
              t.translate(late + chunk + 8192, ipa, pte) && ipa == el1::physical_memory::of(late + chunk + 8192),
              "an unreadable page comes back in its place");
        t.placed(late, 2 * chunk);
        check(t.translate(late + 123, ipa, pte) && ipa == el1::physical_memory::of(late + 123), "placed once");
    }
    for (uint64_t address : {early, window, window + 4096, window + 8192, (1ull << 39) - 1}) {
        uint64_t a{}, b{}, pa{}, pb{};
        const bool va = tables[0].translate(address, a, pa), vb = tables[1].translate(address, b, pb);
        check(va == vb && (!va || (a == b && pa == pb)), "39/48 same low-address output and permissions");
    }
    const uint64_t high = (1ull << 41) - 4096;
    check(!tables[0].map(high, ipa_base, 8192, false, false), "39-bit rejects high alias");
    check(tables[1].map(high, ipa_base, 8192, false, false), "48-bit crosses L0 boundary");
    uint64_t ipa{}, pte{};
    check(tables[1].translate(high + 4096, ipa, pte) && ipa == ipa_base + 4096, "high alias output");
    check(tables[1].unmap(high, 8192, false) && !tables[1].translate(high, ipa, pte), "high unmap");

    // Run the DC policy against the real table builder, not only fake leaves.
    constexpr uint64_t dc_pool = 320ull << 30;
    auto *dc_ram = static_cast<unsigned char *>(allocate(el1::dc_flat_mmu::ram_bytes));
    struct dc_mapping { el1::stage1_tables *tables; unsigned char *ram; } dc{&tables[1], dc_ram};
    el1::dc_flat_mmu mmu;
    mmu.initialize(dc_pool, dc_ram, &dc,
        [](void *opaque, uint64_t va, const void *backing, size_t bytes, bool rw) {
            auto &d = *static_cast<dc_mapping *>(opaque);
            const auto offset = static_cast<const unsigned char *>(backing) - d.ram;
            return d.tables->map(va, ipa_base + offset, bytes, rw, false);
        }, [](void *opaque, uint64_t va, size_t bytes) {
            return static_cast<dc_mapping *>(opaque)->tables->unmap(va, bytes, false);
        });
    check(mmu.flush(), "clear DC flat aperture identity leaves");
    check(mmu.select(1) && mmu.map(0x1000, 0x2000, 2, 4096), "DC first ASID mapping");
    const auto a1 = mmu.base();
    check(tables[1].translate(a1 + 0x1123, ipa, pte) && ipa == ipa_base + 0x2123 && !(pte & 0x80),
          "DC flat VA indexes contiguous RAM bytes");
    check(mmu.map(0x1000, 0x3000, 0, 4096) &&
          tables[1].translate(a1 + 0x1000, ipa, pte) && ipa == ipa_base + 0x3000 && (pte & 0x80),
          "DC remap and read-only downgrade replace real PTE");
    check(mmu.select(17) && mmu.map(0x1000, 0x4000, 2, 4096), "DC colliding old modulo ASID");
    const auto a17 = mmu.base();
    check(a1 != a17 && tables[1].translate(a1 + 0x1000, ipa, pte) && ipa == ipa_base + 0x3000,
          "DC ASID switch retains independent old mapping");
    check(mmu.unmap(0x1400, 1024) && !tables[1].translate(a1 + 0x1000, ipa, pte) &&
          !tables[1].translate(a17 + 0x1000, ipa, pte), "DC subpage invalidation revokes both ASIDs");
    check(!mmu.map(0x1400, 0x2400, 2, 1024) && !tables[1].translate(a17 + 0x1000, ipa, pte),
          "DC rejected 1KB map exposes no sibling");
    const auto dc_tables = tables[1].used_bytes();
    for (unsigned pass = 0; pass < 128; ++pass) {
        check(mmu.map(0x1000, 0x2000, 2, 4096) && mmu.flush(), "DC repeated full-pool flush and refill");
    }
    check(tables[1].used_bytes() == dc_tables, "DC flush reuses page-table storage");
    munmap(dc_ram, el1::dc_flat_mmu::ram_bytes);

    check(el1::mapping_audit::begin(), "initialize mapping validation");
    auto *host = static_cast<unsigned char *>(allocate(32768));
    using namespace el1::mapping_audit;
    check(map(host, no_address, 0x10000000, 16384, HV_MEMORY_READ, "test-good") == HV_SUCCESS && hv_calls == 1, "valid map calls test double");
    check(map(host, no_address, 0x10000000, 16384, HV_MEMORY_READ, "test-duplicate") == HV_SUCCESS && hv_calls == 1, "identical map no duplicate API call");
    check(map(host + 4096, no_address, 0x20000000, 4096, HV_MEMORY_READ, "test-4k") != HV_SUCCESS, "reject sub-host-page map");
    check(map(host, no_address, 0x20000000, 16384, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC, "test-WX") != HV_SUCCESS, "reject unverified WX");
    check(map(host, no_address, el1::physical_memory::limit, 16384, HV_MEMORY_READ, "test-overflow") != HV_SUCCESS, "reject high IPA");
    check(map(host, no_address, 0, 16384, HV_MEMORY_READ, "test-nowhere") != HV_SUCCESS, "nothing is mapped nowhere");
    check(map(host + 16384, no_address, 0x10000000, 16384, HV_MEMORY_READ, "test-overlap") != HV_SUCCESS, "reject rebind overlap");
    check(hv_calls == 1, "rejected mappings never called API");
    check(el1::code_memory::initialize(), "ordinary code pool initialized");
    auto *ca = el1::code_memory::allocator();
    void *code = ca->mem_map(32768, ca->user_data);
    check(code && el1::code_memory::contains(reinterpret_cast<uintptr_t>(code), 32768), "pool allocation");
    if (code && code != MAP_FAILED) {
        auto *instructions = static_cast<uint32_t *>(code);
        instructions[0] = 0xd2800540; // mov x0, #42; read/disassemble only on host
        instructions[1] = 0xd65f03c0; // ret
        check(ca->mem_protect(code, 32768, PROT_READ_EXEC, ca->user_data) == 0, "publish cache maintenance");
        check(map(code, no_address, 0x30000000, 32768, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC,
                  "test-ordinary-code-pool") == HV_SUCCESS && hv_calls == 2,
              "explicit ordinary-RW code backing accepted by test double");
        check(el1::code_memory::allocated_bytes() == 32768, "pool accounting");
        check(ca->mem_unmap(code, 32768, ca->user_data) == 0, "pool release without host unmap");
        check(ca->mem_unmap(code, 32768, ca->user_data) != 0, "reject double free");
        check(el1::code_memory::allocated_bytes() == 0, "released accounting");
        void *reused = ca->mem_map(32768, ca->user_data);
        check(reused == code, "reuse identical stable backing");
        check(instructions[0] == 0xd2800540, "release did not replace physical storage");
        check(map(reused, no_address, 0x30000000, 32768, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC,
                  "test-code-reuse") == HV_SUCCESS && hv_calls == 2, "code reuse needs no stage-2 remap");
        check(ca->mem_unmap(reused, 32768, ca->user_data) == 0, "reused pool release");
    }
    check(ca->mem_map(4096, ca->user_data) == MAP_FAILED, "reject sub-host-page code allocation");
    check(ca->mem_map(el1::code_memory::capacity + 16384, ca->user_data) == MAP_FAILED, "pool exhaustion cannot fallback to MAP_JIT");
    void *jit = mmap(nullptr, 16384, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    check(jit != MAP_FAILED, "create non-executed MAP_JIT test backing");
    if (jit != MAP_FAILED) {
        // Deliberately request only READ: rejection must inspect the backing's
        // kernel JIT flag, not merely reject a stage-2 RWX request.
        bool policy_rejected{};
        check(map(jit, no_address, 0x40000000, 16384, HV_MEMORY_READ, "test-JIT-read-only", &policy_rejected) != HV_SUCCESS,
              "reject MAP_JIT backing even for read-only VM access");
        check(policy_rejected, "unsafe backing cannot use anonymous-copy fallback");
        check(inventory() && !inventory_safe_for_vm(), "MAP_JIT inventory prevents VM creation");
        munmap(jit, 16384);
    }
    check(hv_calls == 2, "unsafe backing never reaches map API");
    const auto libc_page = reinterpret_cast<uintptr_t>(&puts) & ~uintptr_t{16383};
    check(map(reinterpret_cast<void *>(libc_page), no_address, 0x50000000, 16384, HV_MEMORY_READ,
              "test-shared-cache-submap-query") == HV_SUCCESS && hv_calls == 3,
          "query inside shared-cache submap retains requested address");
    for (unsigned n = 0; n < 2; ++n) { munmap(roots[n], 16384); }
    munmap(host, 32768);
    std::printf("EL1 offline preflight: %u checks, %u failures; real Hypervisor calls=0\n", checks, failures);
    return failures ? 1 : 0;
}
