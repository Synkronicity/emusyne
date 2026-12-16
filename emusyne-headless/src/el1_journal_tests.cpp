#ifndef EL1_MAPPING_JOURNAL_DIAGNOSTICS
#error Journal tests require an explicit diagnostic build
#endif

// Offline dependency doubles: no Hypervisor framework and no real VM calls.
// CMake renames fcntl only for this executable, including the audit source.
#include "el1_mapping_audit.h"
#include "el1_code_memory.h"
#include "el1_identity_memory.h"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/mman.h>
#include <unistd.h>

static unsigned checks{}, failures{}, sync_calls{}, fail_sync{}, map_calls{};
static std::string durable;
static bool journal_enabled{true};
static void check(bool ok, const char *what) {
    ++checks;
    if (!ok) { ++failures; std::fprintf(stderr, "FAIL: %s\n", what); }
}

extern "C" int el1_test_fcntl(int, int command, ...) {
    check(command == F_FULLFSYNC, "request stable-storage sync");
    ++sync_calls;
    if (sync_calls == fail_sync) { errno = EIO; return -1; }
    // A separate reader must see all records before the durability operation.
    FILE *f = std::fopen(std::getenv("EL1_MAPPING_JOURNAL"), "r");
    check(f != nullptr, "journal exists before sync");
    if (!f) return -1;
    durable.clear();
    char buffer[4096];
    while (const auto n = std::fread(buffer, 1, sizeof buffer, f)) durable.append(buffer, n);
    check(!std::ferror(f), "journal flushed before sync");
    std::fclose(f);
    return 0;
}

extern "C" hv_return_t hv_vm_map(void *, hv_ipa_t, size_t, hv_memory_flags_t) {
    ++map_calls;
    if (!journal_enabled) return HV_SUCCESS;
    check(durable.find("test-map host=") != std::string::npos,
          "mapping request durable before Hypervisor call");
    check(durable.find("map-result") == std::string::npos,
          "mapping result cannot precede Hypervisor call");
    return HV_SUCCESS;
}

namespace el1::code_memory {
bool contains(uintptr_t, size_t) { return false; }
}

namespace el1::identity_memory {
std::vector<span> intersections(uint64_t, size_t) { return {}; }
}

int main(int argc, char **argv) {
    using namespace el1::mapping_audit;
    const std::string mode = argc > 1 ? argv[1] : "normal";
    if (mode == "off") {
        journal_enabled = false;
        unsetenv("EL1_MAPPING_JOURNAL");
        check(!before_run() && map(nullptr, 0, 0, 0, 0, "uninitialized") != HV_SUCCESS,
              "initialization required even without diagnostics");
        check(begin() && begin(), "journal-free initialization is repeatable");
        for (unsigned i = 0; i < 1000; ++i)
            check(before_run() && record("quiet", 0, 0, 0, 0) && checkpoint("quiet"),
                  "journal-free runtime operations succeed");
        const auto granule = size_t(getpagesize());
        void *host = mmap(nullptr, granule, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANON, -1, 0);
        check(host != MAP_FAILED, "ordinary host backing");
        bool rejected = true;
        check(map(host, no_address, 0x1000000, granule, HV_MEMORY_READ, "test-map", &rejected) == HV_SUCCESS &&
              !rejected && map_calls == 1, "validated mapping works without journal");
        check(map(host, no_address, 0x1000000, granule, HV_MEMORY_READ, "duplicate") == HV_SUCCESS &&
              map_calls == 1, "duplicate mapping remains cached");
        check(map(host, no_address, 0x2000001, granule, HV_MEMORY_READ, "misaligned", &rejected) != HV_SUCCESS &&
              rejected, "alignment policy remains enforced");
        check(map(host, no_address, 0x2000000, granule, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC,
                  "unowned-code") != HV_SUCCESS, "code ownership policy remains enforced");
        check(map(host, no_address, 0x3000000, granule, HV_MEMORY_WRITE, "unreadable") != HV_SUCCESS,
              "permission policy remains enforced");
        mprotect(host, granule, PROT_NONE);
        check(map(host, no_address, 0x4000000, granule, HV_MEMORY_READ, "missing-backing") != HV_SUCCESS,
              "live backing policy remains enforced");
        check(before_run() && !sync_calls && map_calls == 1 && durable.empty(),
              "no journal creation, writes or syncs on normal paths");
        munmap(host, granule);
        std::printf("EL1 audit off: %u checks, %u failures; sync calls=%u\n", checks, failures, sync_calls);
        return failures ? 1 : 0;
    }
    check(mode == "normal" || mode == "fail-begin" || mode == "fail-checkpoint" ||
          mode == "fail-record" || mode == "fail-map-result", "known test mode");
    // Journal scenarios explicitly opt in and own their temporary output.
    // Standalone execution and CTest therefore exercise the same setup.
    struct journal_file {
        std::string path;
        ~journal_file() { if (!path.empty()) unlink(path.c_str()); }
    } journal;
    if (!std::getenv("EL1_MAPPING_JOURNAL")) {
        char path[] = "/tmp/emusyne-el1-audit-XXXXXX";
        const int fd = mkstemp(path);
        if (fd < 0) return 1;
        close(fd);
        unlink(path); // begin() deliberately creates a new journal with fopen("wx").
        journal.path = path;
        setenv("EL1_MAPPING_JOURNAL", path, 1);
    }
    check(!before_run() && !sync_calls, "no execution before initialization");
    if (mode == "fail-begin") fail_sync = 1;
    check(begin() == (mode != "fail-begin"), "initial durability result");
    if (mode != "fail-begin") {
        check(durable.find("EL1 mapping journal v1") != std::string::npos,
              "header persisted before use");
        if (mode == "fail-checkpoint") fail_sync = sync_calls + 1;
        check(before_run() == (mode != "fail-checkpoint"), "initial checkpoint result");
    }
    if (mode == "normal" || mode == "fail-record" || mode == "fail-map-result") {
        const auto count = sync_calls;
        const auto snapshot = durable;
        for (unsigned i = 0; i < 1000; ++i)
            check(before_run(), "unchanged frame remains runnable");
        check(sync_calls == count && durable == snapshot,
              "unchanged frames need neither writes nor repeated syncs");
        if (mode == "fail-record") fail_sync = sync_calls + 1;
        check(record("new-audit-record", 0, 0, 0, 0) == (mode != "fail-record"),
              "new record durability result");
    }
    if (mode == "normal" || mode == "fail-map-result") {
        const auto count = sync_calls;
        check(before_run() && sync_calls == count + 1, "new record needs fresh checkpoint");
        const auto granule = size_t(getpagesize());
        void *host = mmap(nullptr, granule, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANON, -1, 0);
        check(host != MAP_FAILED, "ordinary host backing");
        if (mode == "fail-map-result") fail_sync = sync_calls + 2;
        const auto rc = map(host, no_address, 0x1000000, granule, HV_MEMORY_READ, "test-map");
        check((rc == HV_SUCCESS) == (mode != "fail-map-result"), "mapping result persistence");
        check(map_calls == 1, "one mapping API call");
        if (mode == "normal") {
            check(durable.find("map-result") != std::string::npos,
                  "mapping result durable before map returns success");
            const auto after_map = sync_calls;
            check(before_run() && sync_calls == after_map + 1,
                  "mapping change requires pre-run checkpoint");
            check(map(host, no_address, 0x1000000, granule, HV_MEMORY_READ, "duplicate") == HV_SUCCESS &&
                  map_calls == 1 && before_run() && sync_calls == after_map + 1,
                  "duplicate mapping leaves durable state unchanged");
            check(checkpoint("explicit-checkpoint"), "explicit checkpoint persisted");
            const auto after_explicit = sync_calls;
            check(before_run() && sync_calls == after_explicit + 1,
                  "explicit checkpoint invalidates cached pre-run state");
            check(map(host, no_address, 0x2000001, granule, HV_MEMORY_READ, "reject-misaligned") != HV_SUCCESS,
                  "unsafe mapping rejected");
            const auto after_reject = sync_calls;
            check(map_calls == 1 && before_run() && sync_calls == after_reject + 1,
                  "rejection recorded without API call and followed by fresh checkpoint");
        }
        munmap(host, granule);
    }
    if (mode != "normal") {
        const auto count = sync_calls, maps = map_calls;
        check(!before_run() && !begin() && !checkpoint("after-failure") &&
              !record("after-failure", 0, 0, 0, 0), "durability failure stays fatal");
        check(map(nullptr, 0, 0, 0, 0, "after-failure") != HV_SUCCESS &&
              sync_calls == count && map_calls == maps,
              "failed audit cannot call Hypervisor or resume execution");
    }
    std::printf("EL1 audit %s: %u checks, %u failures; real Hypervisor calls=0\n",
                mode.c_str(), checks, failures);
    return failures ? 1 : 0;
}
