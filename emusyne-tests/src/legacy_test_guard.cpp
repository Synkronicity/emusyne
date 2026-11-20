// Legacy process tests are an explicit exception to macOS EL1 execution.
// Consume the override before each test's existing argument parser runs.
#if defined(__APPLE__)
#include <crt_externs.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

__attribute__((constructor)) static void require_legacy_test_override() {
    int &argc = *_NSGetArgc();
    char **argv = *_NSGetArgv();
    bool allowed = false;
    for (int n = 1; n < argc;) {
        if (std::strcmp(argv[n], "--legacy")) { ++n; continue; }
        allowed = true;
        for (int k = n; k < argc; ++k) argv[k] = argv[k + 1];
        --argc;
    }
    if (!allowed) {
        std::fprintf(stderr, "Legacy process test: %s requires --legacy. "
                             "Normal tests use the check-el1 target.\n", argv[0]);
        std::_Exit(2);
    }
}
#endif
