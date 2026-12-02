// Memory the VM did not own when it was made, first touched by a guest. A regular file mapped after
// the VM was made, unlinked at once as a disc image's temporary file is: the guest reads and writes
// it, and the host sees its writes. An exit handler the guest registers after the process's static
// initializers registered enough to need a block of libc's own, and a block those initializers
// allocated through the typed entry point: mimalloc's, which the VM owns, since mimalloc takes over
// before them. Memory nothing owns, the system allocator's
// included: the guest is left there holding a lock exit()'s handler needs, and the process names why
// and leaves with its own status, without hanging. And a file mapping the VM has mapped leaving the
// process, then another mapped at its address: the guest must see the new file, never the old pages,
// whether the host's own mapping goes (simplebuf8) or the guest unmaps and maps over it itself. Each
// case runs in a child process of its own, under a time limit.
#include "el1_host.h"
#include "helpers/simplebuf.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <fcntl.h>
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

void no_op() {}

// As the process's own static initializers do before main: more exit handlers than libc keeps in
// its own first block (32), so it allocates one.
const int registered_at_start = [] {
    int n = 0;
    while (n < 40 && std::atexit(no_op) == 0) ++n;
    return n;
}();

int register_at_exit(void *) { return std::atexit(no_op); }

// Allocated as the process's static initializers allocate, through the typed entry point libc++'s
// new and libc use: the system zone's, which the VM does not own, unless mimalloc took over first.
extern "C" void *malloc_type_malloc(size_t bytes, unsigned long long type);
// Large enough that the word written, in its middle, is on a page nothing else shares.
constexpr size_t early_bytes = 256 << 10;
uint64_t *const early_block = static_cast<uint64_t *>(malloc_type_malloc(early_bytes, 0x5eed));

int write_early_block(void *) {
    volatile uint64_t *const word = early_block + early_bytes / 2 / sizeof(uint64_t);
    *word = marker;
    return *word == marker ? 0 : 2;
}

int early_block_case() {
    if (el1::enter(nothing, nullptr)) return 1;
    const int rc = el1::enter(write_early_block, nullptr);
    std::printf("early block: rc=%d\n", rc);
    if (el1::abandoned_reason()) el1::leave(1);
    return el1::shutdown() && rc == 0 ? 0 : 1;
}

int atexit_case() {
    if (el1::enter(nothing, nullptr)) return 1;
    const int rc = el1::enter(register_at_exit, nullptr);
    std::printf("atexit: rc=%d, after static initialization registered %d\n", rc, registered_at_start);
    if (el1::abandoned_reason()) el1::leave(1); // libc's atexit lock is the abandoned guest's
    return el1::shutdown() && rc == 0 ? 0 : 1;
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
    unlink(path); // at once, as a disc image's temporary file is
    uint64_t words[2048]{};
    for (unsigned n = 0; n < 512; n++) words[n * 4] = n;
    if (write(fd, words, sizeof words) != static_cast<ssize_t>(sizeof words)) return 1;
    void *mapped = mmap(nullptr, sizeof words, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapped == MAP_FAILED) return 1;
    file_view view{static_cast<volatile uint64_t *>(mapped)};
    const int rc = el1::enter(read_and_write_file, &view);
    uint64_t written{};
    const bool seen = pread(fd, &written, sizeof written, sizeof written) == sizeof written && written == marker;
    std::printf("file: rc=%d, the file holds the guest's write: %s\n", rc, seen ? "yes" : "no");
    return el1::shutdown() && rc == 0 && seen ? 0 : 1;
}

// A file of 16 KiB (one host page) whose every word is value; the path, for simplebuf8.
int value_file(uint64_t value, char (&path)[32]) {
    std::snprintf(path, sizeof path, "/tmp/el1-swap-XXXXXX");
    const int fd = mkstemp(path);
    if (fd < 0) return -1;
    uint64_t words[2048];
    for (uint64_t &w : words) w = value;
    return write(fd, words, sizeof words) == static_cast<ssize_t>(sizeof words) ? fd : -1;
}

struct swap_view { volatile uint64_t *word; uint64_t seen; int new_fd; };

int read_word(void *opaque) {
    auto &s = *static_cast<swap_view *>(opaque);
    s.seen = *s.word;
    return 0;
}

constexpr uint64_t old_value = 0x01d0'01d0'01d0'01d0ull, new_value = 0x0e1e'0e1e'0e1e'0e1eull;

// The host's own file mapping goes and another file is mapped at its address.
int host_swap_case() {
    if (el1::enter(nothing, nullptr)) return 1;
    char old_path[32], new_path[32];
    const int old_fd = value_file(old_value, old_path), new_fd = value_file(new_value, new_path);
    if (old_fd < 0 || new_fd < 0) return 1;
    simplebuf8 buffer;
    std::string error;
    if (!buffer.map_file(old_path, true, false, error)) return 1;
    swap_view s{reinterpret_cast<volatile uint64_t *>(buffer.ptr), 0, new_fd};
    const int first = el1::enter(read_word, &s);
    const uint64_t before = s.seen;
    void *const address = buffer.ptr;
    buffer.release();
    if (mmap(address, 16384, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, new_fd, 0) != address) return 1;
    const int second = el1::enter(read_word, &s);
    unlink(old_path);
    unlink(new_path);
    std::printf("host swap: read %016llx, then %016llx after the host's mapping went\n",
                static_cast<unsigned long long>(before), static_cast<unsigned long long>(s.seen));
    return el1::shutdown() && !first && !second && before == old_value && s.seen == new_value ? 0 : 1;
}

int guest_swap(void *opaque) {
    auto &s = *static_cast<swap_view *>(opaque);
    if (*s.word != old_value) return 2;
    void *const address = const_cast<uint64_t *>(s.word);
    if (munmap(address, 16384)) return 3;
    if (mmap(address, 16384, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, s.new_fd, 0) != address) return 4;
    s.seen = *s.word;
    s.word[1] = marker;
    return 0;
}

// The guest unmaps a file mapping itself and maps another file over its address.
int guest_swap_case() {
    if (el1::enter(nothing, nullptr)) return 1;
    char old_path[32], new_path[32];
    const int old_fd = value_file(old_value, old_path), new_fd = value_file(new_value, new_path);
    if (old_fd < 0 || new_fd < 0) return 1;
    unlink(old_path);
    unlink(new_path);
    void *mapped = mmap(nullptr, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, old_fd, 0);
    if (mapped == MAP_FAILED) return 1;
    swap_view s{static_cast<volatile uint64_t *>(mapped), 0, new_fd};
    const int rc = el1::enter(guest_swap, &s);
    uint64_t written{};
    const bool landed = pread(new_fd, &written, sizeof written, sizeof written) == sizeof written && written == marker;
    std::printf("guest swap: rc=%d, read %016llx after its own remap, its write in the new file: %s\n", rc,
                static_cast<unsigned long long>(s.seen), landed ? "yes" : "no");
    return el1::shutdown() && !rc && s.seen == new_value && landed ? 0 : 1;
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
    if (argc == 2 && !std::strcmp(argv[1], "atexit")) return atexit_case();
    if (argc == 2 && !std::strcmp(argv[1], "early-block")) return early_block_case();
    if (argc == 2 && !std::strcmp(argv[1], "file")) return file_case();
    if (argc == 2 && !std::strcmp(argv[1], "abandon")) return abandon_case();
    if (argc == 2 && !std::strcmp(argv[1], "host-swap")) return host_swap_case();
    if (argc == 2 && !std::strcmp(argv[1], "guest-swap")) return guest_swap_case();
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
    check("atexit", 0, "an exit handler registered by a guest after static initialization registered 40");
    check("early-block", 0, "a block allocated during static initialization (typed), written by a guest");
    check("file", 0, "a file mapped after the VM was made, first touched by a guest, is the VM's");
    check("abandon", abandoned_status, "a guest left in memory nobody owns: named, and the process leaves");
    check("host-swap", 0, "the host's file mapping goes, another is mapped there: the guest sees the new one");
    check("guest-swap", 0, "the guest unmaps a file and maps another there itself: it sees the new one");
    std::printf("unowned memory %s\n", failed ? "FAIL" : "PASS");
    return failed ? 1 : 0;
}
