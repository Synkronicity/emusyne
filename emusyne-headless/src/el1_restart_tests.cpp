// The resident VM made again in one process (el1::mark_process_layout, restartable): after the process's own
// layout is marked, each session registers what a machine would (a backing, a window over it, a resident
// fault handler and a host service), runs a payload in the VM that faults its window in and reads the
// session's own bytes there, allocates on the heap and calls the host service, then shuts down, and the
// machine's memory goes. The next session must be able to register the same anew and see its own bytes. The first also arms
// a hardware watchpoint, which a store in its payload hits; no later session may find it armed.
#include "el1_host.h"
#include "pc_el1.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sys/mman.h>
#include <vector>

namespace {
constexpr size_t backing_bytes = 32768, window_bytes = 65536;
struct session {
    unsigned number{};
    uint8_t *backing{};
    uint8_t *window{};
    unsigned faults{};
    uint8_t seen{};
    int service{};
    size_t allocated{};
    unsigned watch_hits{};
};
alignas(8) uint64_t watched;

// A fault in the window maps its page to the backing's and retries the access.
bool fault(void *opaque, uint64_t address, uint64_t, el1::fault_context &) {
    auto &s = *static_cast<session *>(opaque);
    const uint64_t base = reinterpret_cast<uint64_t>(s.window);
    if (address < base || address >= base + backing_bytes) return false;
    const uint64_t page = address & ~uint64_t(4095);
    if (!el1::map_resident_memory(page, s.backing + (page - base), 4096, true)) return false;
    ++s.faults;
    return true;
}

int payload(void *opaque) {
    auto &s = *static_cast<session *>(opaque);
    s.seen = *static_cast<volatile uint8_t *>(s.window + 4096 + 17);
    std::vector<int> made(4096, int(s.number));
    s.allocated = made.size();
    el1::host_call_request request{+[](void *context) { return 40 + int(static_cast<session *>(context)->number); }, &s};
    *const_cast<volatile uint64_t *>(&watched) = s.number;
    s.service = el1::call_host_service(el1::host_service::host_call, &request);
    return 0;
}

bool run(unsigned number) {
    session s;
    s.number = number;
    s.backing = static_cast<uint8_t *>(mmap(nullptr, backing_bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0));
    s.window = static_cast<uint8_t *>(mmap(nullptr, window_bytes, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0));
    if (s.backing == MAP_FAILED || s.window == MAP_FAILED) return false;
    std::memset(s.backing, int(0x10 + number), backing_bytes);
    const el1::resident_memory_backend backend{&s, &fault};
    const el1::host_service_handler service{nullptr, sizeof(el1::host_call_request), +[](void *, void *request) noexcept {
        const auto &call = *static_cast<el1::host_call_request *>(request);
        return call.fn(call.context);
    }};
    const bool installed = el1::add_resident_memory_backing(s.backing, backing_bytes) &&
                           el1::add_resident_memory_window(s.window, window_bytes) &&
                           el1::set_resident_memory_backend(&backend) &&
                           el1::set_host_service(el1::host_service::host_call, service);
    const bool watches = el1::watchpoint_count() != 0;
    el1::set_watch_handler([](void *context, unsigned, uint64_t, uint64_t, bool) { ++static_cast<session *>(context)->watch_hits; }, &s);
    if (watches && number == 1) el1::set_watchpoint(0, reinterpret_cast<uint64_t>(&watched), 8, false, true);
    const int rc = installed ? el1::enter(payload, &s) : -2;
    const bool closed = el1::shutdown();
    const bool again = el1::restartable();
    // The machine's memory goes, as a core's would once its VM is gone.
    munmap(s.backing, backing_bytes);
    munmap(s.window, window_bytes);
    const bool ok = installed && rc == 0 && closed && again && s.seen == uint8_t(0x10 + number) && s.faults >= 1 &&
                    s.service == int(40 + number) && s.allocated == 4096 && s.watch_hits == (watches && number == 1 ? 1u : 0u);
    std::fprintf(stderr, "EL1-RESTART session %u: installed=%d payload=%d closed=%d restartable=%d seen=%02x faults=%u service=%d watch-hits=%u %s\n",
                 number, installed, rc, closed, again, s.seen, s.faults, s.service, s.watch_hits, ok ? "ok" : "FAILED");
    return ok;
}
}

int main() {
    if (!el1::prepare_cpu_memory()) {
        std::fprintf(stderr, "EL1-RESTART cannot prepare the process's memory\n");
        return 1;
    }
    el1::mark_process_layout();
    bool ok = true;
    for (unsigned number = 1; number <= 3 && ok; ++number) ok = run(number);
    std::fprintf(stderr, "EL1-RESTART %s\n", ok ? "passed" : "FAILED");
    return ok ? 0 : 1;
}
