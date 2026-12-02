// Memory the VM did not own when it was made, first touched by a guest. The system allocator's (a
// block of its default zone, where libc's atexit blocks are, and one of a private zone) and a
// regular file mapped after the VM was made: the guest reads and writes them, and the host sees
// its writes. Memory nothing owns: the guest is left there holding a lock exit()'s handler needs,
// and the process names why and leaves with its own status, without hanging. Each case runs in a
// child process of its own, under a time limit.
#include "el1_host.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <fcntl.h>
#include <malloc/malloc.h>
#include <mach/mach.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace {
constexpr uint64_t marker = 0x5eed'f00d'cafe'0001ull;
constexpr int abandoned_status = 3;

int nothing(void *) { return 0; }

struct blocks { volatile uint64_t *at[2]; };

int write_blocks(void *opaque) {
    for (volatile uint64_t *p : static_cast<blocks *>(opaque)->at) {
        if (!p) continue;
        *p = marker;
        if (*p != marker) return 2;
    }
    return 0;
}

malloc_zone_t *system_default_zone() {
    vm_address_t *zones = nullptr;
    unsigned count = 0;
    if (malloc_get_all_zones(mach_task_self(), nullptr, &zones, &count) != KERN_SUCCESS) return nullptr;
    for (unsigned i = 0; i < count; i++) {
        auto *zone = reinterpret_cast<malloc_zone_t *>(zones[i]);
        if (zone && zone->zone_name && !std::strcmp(zone->zone_name, "DefaultMallocZone")) return zone;
    }
    return nullptr;
}

int allocator_case() {
    malloc_zone_t *system = system_default_zone();
    blocks b{};
    b.at[0] = system ? static_cast<uint64_t *>(malloc_zone_malloc(system, 64)) : nullptr;
    b.at[1] = static_cast<uint64_t *>(malloc_zone_malloc(malloc_create_zone(0, 0), 1100));
    const int rc = el1::enter(write_blocks, &b);
    const bool seen = (!b.at[0] || *b.at[0] == marker) && b.at[1] && *b.at[1] == marker;
    std::printf("allocator: system zone %s, rc=%d, host sees the guest's writes: %s\n",
                system ? "found" : "absent", rc, seen ? "yes" : "no");
    return el1::shutdown() && rc == 0 && seen ? 0 : 1;
}

struct file_view { volatile uint64_t *words; };

int read_and_write_file(void *opaque) {
    volatile uint64_t *w = static_cast<file_view *>(opaque)->words;
    for (unsigned n = 0; n < 512; n++)
        if (w[n * 4] != n) return 2;
    w[1] = marker;
    return 0;
}

int file_case() {
    if (el1::enter(nothing, nullptr)) return 1; // the VM is made here
    char path[] = "/tmp/el1-unowned-XXXXXX";
    const int fd = mkstemp(path);
    if (fd < 0) return 1;
    uint64_t words[2048]{};
    for (unsigned n = 0; n < 512; n++) words[n * 4] = n;
    if (write(fd, words, sizeof words) != static_cast<ssize_t>(sizeof words)) return 1;
    void *mapped = mmap(nullptr, sizeof words, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapped == MAP_FAILED) return 1;
    file_view view{static_cast<volatile uint64_t *>(mapped)};
    const int rc = el1::enter(read_and_write_file, &view);
    uint64_t written{};
    const bool seen = pread(fd, &written, sizeof written, sizeof written) == sizeof written && written == marker;
    unlink(path); // a file still on disk, as a disc image is: a deleted one is not adopted
    std::printf("file: rc=%d, the file holds the guest's write: %s\n", rc, seen ? "yes" : "no");
    return el1::shutdown() && rc == 0 && seen ? 0 : 1;
}

std::mutex exit_lock;

struct stray { volatile uint64_t *page; };

int store_holding_the_lock(void *opaque) {
    exit_lock.lock();
    *static_cast<stray *>(opaque)->page = marker; // nobody's memory: the guest is left here
    exit_lock.unlock();
    return 0;
}

int abandon_case() {
    if (el1::enter(nothing, nullptr)) return 1;
    // exit() runs this; another thread takes the lock, so it waits rather than failing as a relock.
    std::atexit([] { std::thread([] { const std::lock_guard held(exit_lock); }).join(); });
    void *page = mmap(nullptr, 16384, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (page == MAP_FAILED) return 1;
    stray s{static_cast<volatile uint64_t *>(page)};
    const int rc = el1::enter(store_holding_the_lock, &s);
    const char *why = el1::abandoned_reason();
    std::printf("abandon: rc=%d, reason: %s\n", rc, why ? why : "(none)");
    const bool stopped = el1::shutdown();
    std::printf("abandon: shutdown %s\n", stopped ? "clean" : "failed");
    const int status = rc == -1 && why && std::strstr(why, "write") ? abandoned_status : 4;
    if (why) el1::leave(status); // as the runners do
    return status;               // through exit(): its handler waits on the lock
}

// The case in a child of its own; -1 when it outlives the limit (killed).
int run_case(const char *self, const char *name, int seconds) {
    char *const args[] = {const_cast<char *>(self), const_cast<char *>(name), nullptr};
    pid_t pid{};
    if (posix_spawn(&pid, self, nullptr, nullptr, args, environ)) return -2;
    for (int waited = 0; waited < seconds * 20; waited++) {
        int status{};
        if (waitpid(pid, &status, WNOHANG) == pid)
            return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        usleep(50'000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
    return -1;
}
}

int main(int argc, char **argv) {
    if (argc == 2 && !std::strcmp(argv[1], "allocator")) return allocator_case();
    if (argc == 2 && !std::strcmp(argv[1], "file")) return file_case();
    if (argc == 2 && !std::strcmp(argv[1], "abandon")) return abandon_case();
    int failed = 0;
    const auto check = [&](const char *name, int expected, const char *what) {
        const int got = run_case(argv[0], name, 60);
        const bool ok = got == expected;
        std::printf("%s %s", ok ? "ok  " : "FAIL", what);
        if (!ok) std::printf(got == -1 ? " (hung: killed after 60 s)" : " (exit %d)", got);
        std::printf("\n");
        std::fflush(stdout);
        failed += !ok;
    };
    check("allocator", 0, "the system allocator's memory, first touched by a guest, is the VM's");
    check("file", 0, "a file mapped after the VM was made, first touched by a guest, is the VM's");
    check("abandon", abandoned_status, "a guest left in memory nobody owns: named, and the process leaves");
    std::printf("unowned memory %s\n", failed ? "FAIL" : "PASS");
    return failed ? 1 : 0;
}
