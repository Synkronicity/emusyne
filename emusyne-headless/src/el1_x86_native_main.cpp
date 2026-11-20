#include <cstdio>
#include <cstdlib>
#include <thread>

#include "el1_host.h"
#include "helpers/debug.h"
#include "cpu-tests/x86_native_tests.h"

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc > 1) {
        std::fprintf(stderr, "usage: %s (PC_NATIVE_SCENARIO=name selects one scenario)\n", argv[0]);
        return 2;
    }
    dbg_init();
    dbg.do_debug = 1;
#if defined(_WIN32)
    _putenv_s("PC_CI_PARA_STATS", "1");
#endif
    if (!prepare_x86_native_el1()) {
        std::fprintf(stderr, "x86 native resident: resident execution is unavailable\n");
        return 3;
    }
    i32 result = 1;
    std::thread worker([&] {
        result = el1::enter([](void *) { return test_x86_native(); }, nullptr);
        if (!el1::shutdown() && !result) result = 4;
    });
    worker.join();
    return result;
}
