// Exercise the production async queue with host workers and a resident consumer.
#include "whp_runtime.h"
#include "whp_heap_memory.h"
#include "whp_code_memory.h"
#include "mir-code-alloc.h"
#include "helpers/work_pool.h"
#include "helpers/diagnostic_fd.h"
#include "mimalloc.h"
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace {
char diagnostic_path[512]{};
WorkPool pool;
std::mutex completion_mutex;
std::condition_variable completion_cv;
bool completed;
void *published;
int worker_error;
unsigned completed_jobs;
std::array<void *, 2048> worker_blocks{};
unsigned char *worker_huge{};
constexpr size_t huge_bytes = 32u << 20;
int payload(void *) {
    if (!whp::resident()) return 1;
    {
        std::unique_lock<std::mutex> held(completion_mutex, std::defer_lock);
        if (!held.try_lock()) return 5;
        // A timed-out wait must still own the lock and preserve the timeout
        // result through the host run-loop's own Windows API calls.
        if (completion_cv.wait_for(held, std::chrono::milliseconds(1), [] { return false; })) return 6;
        if (!held.owns_lock()) return 7;
        completion_cv.notify_all();
    }
    for (unsigned n = 0; n < 64; ++n) {
        completed = false;
        const unsigned expected = 0x12340000u + n;
        pool.submit_low([expected](int worker) {
            worker_huge = static_cast<unsigned char *>(mi_malloc(huge_bytes));
            if (!worker_huge) worker_error = 4;
            else { worker_huge[0] = 0x56; worker_huge[huge_bytes - 1] = 0xa9; }
            // Fill small-object pages so cross-thread free must access the
            // worker's delayed-free heap descriptor, not just page metadata.
            for (size_t i = 0; i < worker_blocks.size(); ++i) {
                worker_blocks[i] = mi_malloc(64);
                if (!worker_blocks[i]) { worker_error = 3; break; }
                *static_cast<unsigned *>(worker_blocks[i]) = expected;
            }
            auto *allocator = whp::code_memory::allocator();
            auto *code = static_cast<unsigned char *>(MIR_mem_map(allocator, 4096));
            if (!code) worker_error = 1;
            else {
                // Host compilation/publication, followed by execution in the VM.
                code[0] = 0xb8; std::memcpy(code + 1, &expected, 4); code[5] = 0xc3;
                if (MIR_mem_protect(allocator, code, 4096, PROT_READ_EXEC)) worker_error = 2;
            }
            {
                std::lock_guard<std::mutex> held(completion_mutex);
                published = code;
                completed_jobs++;
                completed = true;
            }
            completion_cv.notify_one();
        });
        std::unique_lock<std::mutex> held(completion_mutex);
        if (!completion_cv.wait_for(held, std::chrono::seconds(5), [] { return completed; })) return 2;
        if (worker_error || !published || reinterpret_cast<unsigned (*)()>(published)() != expected)
            return 3;
        if (MIR_mem_unmap(whp::code_memory::allocator(), published, 4096)) return 4;
        for (void *block : worker_blocks) {
            if (!block || *static_cast<unsigned *>(block) != expected) return 12;
            mi_free(block);
        }
        if (!worker_huge || worker_huge[0] != 0x56 || worker_huge[huge_bytes - 1] != 0xa9) return 13;
        mi_free(worker_huge); // must not issue MEM_RESET against registered backing
    }
    if (diagnostic_path[0]) {
        FILE *stream = std::fopen(diagnostic_path, "wb");
        if (!stream) return 8;
        if (std::fprintf(stream, "stdio=%u\n", completed_jobs) != 9 || std::fflush(stream)) return 9;
        if (emusyne_dprintf(2, "WHP descriptor output: jobs=%u\n", completed_jobs) < 0) return 10;
        if (std::fclose(stream)) return 11;
    }
    return 0;
}
}

int main(int argc, char **argv) {
    if (argc > 1) {
        if (std::strlen(argv[1]) >= sizeof(diagnostic_path)) return 4;
        std::strcpy(diagnostic_path, argv[1]);
    }
    if (!whp::heap_memory::initialize() || !whp::initialize() || !whp::add_runtime_modules() || !whp::code_memory::initialize()) return 2;
    pool.start(2);
    if (!whp::heap_memory::register_allocations()) return 3;
    const int result = whp::enter(payload, nullptr);
    // A fault can strand a mutex in an abandoned resident frame. Report it
    // without attempting to join a worker waiting on that abandoned lock.
    if (result != 0) { std::fprintf(stderr, "WHP work pool: resident failure=%d\n", result); std::_Exit(1); }
    // Join only after residency has ended.
    pool.stop();
    const bool stopped = whp::shutdown();
    bool file_ok = true;
    if (diagnostic_path[0]) {
        char text[32]{};
        FILE *stream = std::fopen(diagnostic_path, "rb");
        file_ok = stream && std::fread(text, 1, sizeof(text), stream) == 9 && !std::strcmp(text, "stdio=64\n");
        if (stream) std::fclose(stream);
        if (file_ok) std::remove(diagnostic_path);
    }
    const bool ok = file_ok && result == 0 && stopped && completed_jobs == 64 && !worker_error &&
        whp::code_memory::allocated_bytes() == 0;
    std::printf("WHP work pool: jobs=%u cross-thread-frees=131072 huge-frees=64 result=%d worker-error=%d %s\n",
                completed_jobs, result, worker_error, ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
