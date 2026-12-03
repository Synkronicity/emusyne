// The host interface's conformance suite (PLAN.md 3.7): each case through one host's table
// (services.h's host), nothing of the host's own. A host backend is done when this passes on it.
// usage: host-conformance-tests resident|process [not-ours]  (resident: this build's VM host, HVF, WHP or KVM)
//   capabilities; a backing mapped at two window addresses; a read-only page written, opened by the
//   fault handler, retried; a fault the handler disowns, reported by the host (a child process); a
//   resume elsewhere; the checkpoint; the timer; a host service; code memory that runs.
#include "helpers/host_memory/code_memory.h"
#include "helpers/host_memory/mapping.h"
#include "helpers/host_memory/process_host.h"
#include "helpers/host_memory/services.h"
#include "el1_host.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#if defined(_WIN32)
#include <process.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

namespace {
using host_memory::fault_access;
using host_memory::fault_result;
using context = host_memory::host_fault_context;

int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

const host_memory::host *pick(const char *name) {
    if (!std::strcmp(name, "process")) return &host_memory::process_host();
    if (!std::strcmp(name, "resident") && el1::host_table().capabilities().resident) return &el1::host_table();
    return nullptr;
}

// The code the resume case runs: a store through the first argument, then return 1; a second
// return 2 after it, where the fault handler moves pc. And a function returning 42.
#if defined(__aarch64__) || defined(_M_ARM64)
constexpr uint32_t store_then_return[] = {0xB9000001, 0x52800020, 0xD65F03C0, 0x52800040, 0xD65F03C0};
constexpr uint64_t skip_to_second = 12;
constexpr uint32_t return_42[] = {0x52800540, 0xD65F03C0};
uint64_t &pc_of(context &c) { return c.pc; }
#else
#if defined(_WIN32)
constexpr uint8_t store_then_return[] = {0x89, 0x11, 0xB8, 1, 0, 0, 0, 0xC3, 0xB8, 2, 0, 0, 0, 0xC3}; // mov [rcx],edx
#else
constexpr uint8_t store_then_return[] = {0x89, 0x37, 0xB8, 1, 0, 0, 0, 0xC3, 0xB8, 2, 0, 0, 0, 0xC3}; // mov [rdi],esi
#endif
constexpr uint64_t skip_to_second = 8;
constexpr uint8_t return_42[] = {0xB8, 42, 0, 0, 0, 0xC3};
uint64_t &pc_of(context &c) { return c.pc; }
#endif

struct suite {
    const host_memory::host *host{};
    host_memory::capabilities caps{};
    host_memory::mapping_service mapping;
    size_t page{};
    int fd{-1};
    uint8_t *view{};      // the process's own view of the backing (4 pages)
    uint8_t *window{};    // 64 pages: page 0 and page 16 map the backing's first page; 32 is never mapped
    // What the fault handler saw.
    unsigned write_faults{}, unowned_faults{}, resumes{}, checkpoints{};
    fault_access last_access{fault_access::unknown};
    uint64_t code{}, code_bytes{};
    // Timer.
    volatile bool fired{};
    uint64_t fired_at{};
    // Results from inside the run.
    uint32_t mirrored{}, after_protect{}, resumed{}, forty_two{}, checkpoint_store{};
    int service_result{-1}, service_value{};
    uint64_t timer_start{}, timer_wait{};
    bool not_ours_case{};
} s;

uint8_t *page_at(unsigned n) { return s.window + n * s.page; }

fault_result on_fault(void *, uint64_t address, fault_access access, context &c) {
    const auto *at = reinterpret_cast<uint8_t *>(address);
    if (at >= page_at(0) && at < page_at(1)) { // the read-only page: open it, run the store again
        s.write_faults++;
        s.last_access = access;
        if (s.mapping.protect(page_at(0), s.page, PROT_READ | PROT_WRITE)) return fault_result::not_ours;
        return fault_result::retry;
    }
    if (at >= page_at(32) && at < page_at(33)) {
        if (s.not_ours_case) {
            s.unowned_faults++;
            return fault_result::not_ours;
        }
        if (pc_of(c) - s.code < s.code_bytes) { // the store in the resume case: on to the second return
            s.resumes++;
            pc_of(c) += skip_to_second;
            return fault_result::resume;
        }
    }
    return fault_result::not_ours;
}

fault_result on_checkpoint(void *, uint64_t, fault_access, context &) {
    s.checkpoints++;
    s.host->disarm_checkpoint();
    return fault_result::retry;
}

uint64_t on_timer(void *, uint64_t counter) {
    s.fired_at = counter;
    s.fired = true;
    return 0;
}

struct service_request { int value; };
int on_service(void *, void *request) {
    static_cast<service_request *>(request)->value++;
    return 0;
}

// Where guest code runs.
int body(void *) {
    // One backing page at two window addresses.
    if (s.mapping.map(page_at(0), s.page, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_SHARED, s.fd, 0) == MAP_FAILED ||
        s.mapping.map(page_at(16), s.page, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_SHARED, s.fd, 0) == MAP_FAILED)
        return 1;
    auto *first = reinterpret_cast<volatile uint32_t *>(page_at(0));
    auto *second = reinterpret_cast<volatile uint32_t *>(page_at(16));
    *first = 0x5eed0001;
    s.mirrored = *second;
    // Read-only: the store faults, the handler opens the page, the store runs again.
    if (s.mapping.protect(page_at(0), s.page, PROT_READ)) return 2;
    *first = 0x5eed0002;
    s.after_protect = *second;
    // Code memory.
    MIR_code_alloc *code = s.host->code_memory ? s.host->code_memory() : nullptr;
    if (code) {
        auto *at = static_cast<uint8_t *>(host_memory::map_code(code, s.page));
        if (at && host_memory::write_code(code, at, store_then_return, sizeof store_then_return) &&
            host_memory::write_code(code, at + 64, return_42, sizeof return_42)) {
            s.code = reinterpret_cast<uint64_t>(at);
            s.code_bytes = sizeof store_then_return;
            s.forty_two = reinterpret_cast<uint32_t (*)()>(at + 64)();
            // The store faults; the handler moves pc to the second return.
            s.resumed = reinterpret_cast<uint32_t (*)(volatile uint32_t *, uint32_t)>(at)(
                reinterpret_cast<volatile uint32_t *>(page_at(32)), 7);
        }
    }
    // The checkpoint: armed here, a store traps once.
    if (s.host->set_checkpoint && s.host->arm_checkpoint()) {
        auto *checkpoint = reinterpret_cast<volatile uint32_t *>(s.view + 3 * s.page);
        *checkpoint = 0x5eed0003;
        s.checkpoint_store = *checkpoint;
        s.host->disarm_checkpoint();
    }
    // A host service.
    if (s.host->call_service) {
        service_request request{41};
        s.service_result = s.host->call_service(3, &request);
        s.service_value = request.value;
    }
    // The timer, 10 ms ahead; given a second.
    if (s.host->set_timer) {
        const uint64_t hz = s.host->counter_frequency();
        s.timer_start = s.host->counter();
        s.host->schedule_timer(s.timer_start + hz / 100);
        while (!s.fired && s.host->counter() - s.timer_start < hz) {}
        s.timer_wait = s.host->counter() - s.timer_start;
    }
    return 0;
}

int not_ours_body(void *) {
    *reinterpret_cast<volatile uint32_t *>(page_at(32)) = 1;
    return 0;
}

bool set_up(const host_memory::host &host) {
    s.host = &host;
    if (host.prepare && !host.prepare()) return false;
    s.caps = host.capabilities();
    s.page = s.caps.host_page_bytes;
    s.fd = host_memory::create_backing(4 * s.page, "conformance");
    if (s.fd < 0) return false;
    // The process's own view first; a resident host's backend then registers it.
    s.view = static_cast<uint8_t *>(s.mapping.map(nullptr, 4 * s.page, PROT_READ | PROT_WRITE, MAP_SHARED, s.fd, 0));
    s.window = static_cast<uint8_t *>(host.reserve(64 * s.page));
    if (s.view == MAP_FAILED || !s.window) return false;
    if (host.mapping) {
        const host_memory::mapping_service::backing_range backing{s.fd, 0, s.view, 4 * s.page};
        if (!s.mapping.install(host.mapping(), &backing, 1, nullptr, 0)) return false;
    }
    if (!host.set_fault_handler || !host.set_fault_handler(s.window, 64 * s.page, &on_fault, nullptr)) return false;
    if (host.set_checkpoint && !host.set_checkpoint(s.view + 3 * s.page, &on_checkpoint, nullptr)) return false;
    if (host.set_timer && !host.set_timer(&on_timer, nullptr)) return false;
    if (host.set_service && !host.set_service(3, sizeof(service_request), &on_service, nullptr)) return false;
    return true;
}

// The case in a child of its own: its exit status, or 128 + the signal that ended it.
int run_child(const char *self, const char *host, const char *which) {
#if defined(_WIN32)
    return static_cast<int>(_spawnl(_P_WAIT, self, self, host, which, nullptr));
#else
    char *const args[] = {const_cast<char *>(self), const_cast<char *>(host), const_cast<char *>(which), nullptr};
    pid_t pid{};
    if (posix_spawn(&pid, self, nullptr, nullptr, args, environ)) return -2;
    int status{};
    if (waitpid(pid, &status, 0) != pid) return -2;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
#endif
}

// A fault the handler disowns: a resident host ends the run and names it; the process host passes it
// on, and the process dies of it.
int not_ours(const host_memory::host &host) {
    s.not_ours_case = true;
    if (!set_up(host)) return 1;
    const int rc = host.run(&not_ours_body, nullptr);
    const char *why = host.abandoned_reason ? host.abandoned_reason() : nullptr;
    std::printf("not ours: run=%d, %u disowned, reason: %s\n", rc, s.unowned_faults, why ? why : "(none)");
    std::fflush(stdout);
    char address[32];
    std::snprintf(address, sizeof address, "%llx", static_cast<unsigned long long>(reinterpret_cast<uint64_t>(page_at(32))));
    // Reported: the run ended, with a reason; better still if the reason names the address.
    const bool named = why && std::strstr(why, address);
    std::printf("not ours: the address %s named\n", named ? "is" : "is not");
    std::fflush(stdout);
    _exit(rc == -1 && why && *why ? 3 : 4); // a guest left mid-run must not leave through exit()
}
} // namespace

int main(int argc, char **argv) {
    const host_memory::host *host = argc >= 2 ? pick(argv[1]) : nullptr;
    if (!host) {
        std::fprintf(stderr, "usage: %s resident|process [not-ours]\n", argv[0]);
        return 2;
    }
    if (argc == 3 && !std::strcmp(argv[2], "not-ours")) return not_ours(*host);

    CHECK(set_up(*host));
    if (failures) return 1;
    const auto &caps = s.caps;
    std::printf("%s: page %u, granule %u, resident %d, direction %d, isa %s\n", host->name, caps.host_page_bytes,
                caps.granule_bytes, caps.resident, caps.fault_direction,
                caps.isa == host_memory::instruction_set::aarch64 ? "aarch64" : "x86_64");
    CHECK(caps.host_page_bytes >= 4096 && !(caps.host_page_bytes & (caps.host_page_bytes - 1)));
#if defined(__aarch64__) || defined(_M_ARM64)
    CHECK(caps.isa == host_memory::instruction_set::aarch64);
#else
    CHECK(caps.isa == host_memory::instruction_set::x86_64);
#endif
    CHECK(caps.resident == (host->mapping != nullptr));

    const int rc = host->run(&body, nullptr);
    CHECK(rc == 0);
    std::printf("mirror %08x, after protect %08x (%u write faults, access %d), code %u / %u (%u resumes)\n",
                s.mirrored, s.after_protect, s.write_faults, static_cast<int>(s.last_access), s.forty_two, s.resumed,
                s.resumes);
    CHECK(s.mirrored == 0x5eed0001);
    CHECK(s.after_protect == 0x5eed0002 && s.write_faults == 1);
    CHECK(s.last_access == (caps.fault_direction ? fault_access::write : fault_access::unknown));
    CHECK(s.forty_two == 42);
    CHECK(s.resumed == 2 && s.resumes == 1);
    if (host->set_checkpoint) {
        std::printf("checkpoint: %u traps, store %08x\n", s.checkpoints, s.checkpoint_store);
        CHECK(s.checkpoints == 1 && s.checkpoint_store == 0x5eed0003);
    } else std::printf("checkpoint: not offered\n");
    if (host->call_service) {
        std::printf("service: rc %d, 41 -> %d\n", s.service_result, s.service_value);
        CHECK(s.service_result == 0 && s.service_value == 42);
    } else std::printf("service: not offered\n");
    if (host->set_timer) {
        const uint64_t hz = host->counter_frequency();
        const double ms = hz ? 1000.0 * static_cast<double>(s.fired_at - s.timer_start) / static_cast<double>(hz) : -1;
        std::printf("timer: fired %d after %.2f ms (asked 10)\n", s.fired ? 1 : 0, ms);
        CHECK(s.fired && s.fired_at - s.timer_start >= hz / 100 && s.fired_at - s.timer_start < hz);
    } else std::printf("timer: not offered\n");

    const int child = run_child(argv[0], argv[1], "not-ours");
    if (caps.resident) {
        std::printf("not ours: the child exited %d (3: its run ended, with a reason)\n", child);
        CHECK(child == 3);
    } else {
        std::printf("not ours: the child ended with %d (128 + SIGSEGV or SIGBUS: passed on)\n", child);
#if defined(_WIN32)
        CHECK(static_cast<unsigned>(child) == 0xC0000005u);
#else
        CHECK(child == 128 + SIGSEGV || child == 128 + SIGBUS);
#endif
    }
    std::printf("host conformance %s: %s\n", host->name, failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
