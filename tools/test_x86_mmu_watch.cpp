// clang++ -std=c++17 -DPC_LOCKSTEP_DIAG=1 tools/test_x86_mmu_watch.cpp -o <test>
#include "../emusyne-lib/src/component/cpu/x86/mmu_watch.h"
#include <cassert>
#include <cstring>
#include <unistd.h>

int main() {
    using namespace X86::mmu_watch;
    FILE *capture = std::tmpfile();
    assert(capture);
    const int saved = dup(STDERR_FILENO);
    assert(saved >= 0 && dup2(fileno(capture), STDERR_FILENO) >= 0);
    config() = {};
    const auto emit = [](uint32_t address, uint64_t cycle, bool collision = false) {
        note("test", address, 0x12000, 42, 0x2010, 7, 3, cycle, 0x1234, false, collision);
    };
    emit(0, 10); // unconfigured: silence, including address zero
    config().page = 0x5bf0;
    config().from = 10; config().to = 20;
    emit(0x05bf0004, 9); // before window
    emit(0x05bf0004, 10); // inclusive lower bound
    emit(0x05bf0fff, 19); // whole selected page
    emit(0x05bf0004, 20); // exclusive upper bound
    emit(0x053f0004, 11); // colliding slot isn't the selected page
    emit(0x053f0004, 11, true); // explicit collision tracing
    emit(0x053f1004, 11, true); // different slot
    assert(config().count == 3);
    config().count = 2047;
    emit(0x05bf0000, 10);
    emit(0x05bf0000, 10); // bounded log: no 2049th row
    assert(config().count == 2048);
    std::fflush(stderr);
    assert(dup2(saved, STDERR_FILENO) >= 0); close(saved);
    std::rewind(capture);
    char line[512];
    unsigned rows = 0;
    while (std::fgets(line, sizeof line, capture)) {
        assert(std::strstr(line, "event=test"));
        assert(std::strstr(line, "physical=00012000 tag=0000002a"));
        ++rows;
    }
    std::fclose(capture);
    assert(rows == 4);
    std::puts("MMU watch selection/window/collision/cap: PASS");
}
