#include "../emusyne-lib/src/component/cpu/x86/x86_slow_profile.h"
#include <cassert>
#include <fstream>
#include <iterator>
#include <string>

struct cell { unsigned opcode, opcode2, rep; };
int main(int argc, char **argv) {
    assert(argc == 2);
    using P = X86::slow_profile;
    cell cells[] = {{0x90, 0, 0}, {0xd9, 0, 0}, {0x0f, 0x6f, 0},
                    {0xa4, 0, 1}, {0x0f, 0x22, 0}};
    assert(P::family(cells, 1) == 0);
    assert(P::family(cells, 2) == 1);
    assert(P::family(cells, 3) == 3);
    assert(P::family(cells, 4) == 7);
    assert(P::family(cells, 5) == 15);
    {
        P p(argv[1]);
        p.select(8, 127)[P::native + 15] = 7;
        p.select(8, 255)[P::native + 15] = 13;
        p.select(1, 3)[P::ci] = 2;
        p.select(1, 3)[P::resume + 4] = 1;
        p.select(1, 3)[P::resolver] = 9;
        p.hot_counts[P::native + 7] = 31;
        p.hot_counts[P::ci + 2] = 5;
        p.hot_counts[P::resume] = 3;
        p.hot_counts[P::resolver] = 17;
        p.finish_frame();
        assert(p.select(8, 127)[P::native + 15] == 0);
        assert(p.select(8, 255)[P::native + 15] == 0);
        p.finish_frame();
        auto *original = p.select_key(6, 3, 27, 0x12, 0x34);
        original[P::native] = 11;
        for (unsigned n = 0; n < 100; ++n) p.select_key(6, 3, 27, 0x12, n + 256);
        assert(original == p.select_key(6, 3, 27, 0x12, 0x34));
        p.select_key(6, 3, 27, 0x12, 0x35)[P::ci] = 3;
        p.label("test-bit", 0x20);
        p.finish_frame();
        assert(original[P::native] == 0);
    }
    std::ifstream in(argv[1]);
    std::string text((std::istreambuf_iterator<char>(in)), {});
    assert(text.find("0,8,127,native,15,7") != std::string::npos);
    assert(text.find("0,8,255,native,15,13") != std::string::npos);
    assert(text.find("0,1,3,ci,0,2") != std::string::npos);
    assert(text.find("0,1,3,resume,4,1") != std::string::npos);
    assert(text.find("0,1,3,resolver,0,9") != std::string::npos);
    assert(text.find("1,-1,0,frame,0,0") != std::string::npos);
    assert(text.find("2,6,3,native,0,11") != std::string::npos);
    assert(text.find("2,6,3,ci,0,3") != std::string::npos);
    std::ifstream keys(std::string(argv[1]) + ".keys.csv");
    std::string key_text((std::istreambuf_iterator<char>(keys)), {});
    assert(key_text.find("2,6,3,27,0000000000000012,0000000000000034,native,0,11") != std::string::npos);
    assert(key_text.find("2,6,3,27,0000000000000012,0000000000000035,ci,0,3") != std::string::npos);
    std::ifstream hot(std::string(argv[1]) + ".hot.csv");
    std::string hot_text((std::istreambuf_iterator<char>(hot)), {});
    assert(hot_text.find("0,31,5,3,17\n") != std::string::npos);
    assert(hot_text.find("1,0,0,0,0\n") != std::string::npos);
    std::puts("SLOW profile family/bounds/lanes/reset/zero-frame tests passed");
}
