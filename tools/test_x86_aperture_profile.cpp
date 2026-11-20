#include "../emusyne-lib/src/component/cpu/x86/x86_aperture_profile.h"
#include <cassert>
#include <fstream>
#include <iterator>
#include <string>
int main(int argc, char **argv) {
    assert(argc == 2);
    std::remove(argv[1]); // this test owns the explicitly supplied output path
    {
        X86::aperture_profile trace(argv[1], reinterpret_cast<void *>(0x1234));
        trace.select(0); trace.select(0);
        trace.select(2); trace.select(2);
        trace.select(1);
    }
    {
        X86::aperture_profile trace(argv[1], reinterpret_cast<void *>(0x5678));
        trace.select(2);
    }
    std::ifstream in(argv[1]);
    std::string text((std::istreambuf_iterator<char>(in)), {});
    unsigned rows = 0;
    for (char c : text) rows += c == '\n';
    assert(rows == 7); // one header, four selections, two closes
    assert(text.find(",1234,select,2") != std::string::npos);
    assert(text.find(",5678,end,2") != std::string::npos);
    in.close();
    // Keep an idle CPU alive while another crosses many stdio buffer boundaries, then
    // destroy the idle CPU while the active CPU has a partially filled buffer.
    {
        X86::aperture_profile active(argv[1], reinterpret_cast<void *>(0xaaaa));
        {
            X86::aperture_profile idle(argv[1], reinterpret_cast<void *>(0xbbbb));
            idle.select(0);
            for (unsigned i = 0; i < 10001; ++i) active.select(1 + (i & 1));
        }
        active.select(2);
    }
    std::ifstream parsed(argv[1]);
    std::string line;
    std::getline(parsed, line); // header
    unsigned parsed_rows = 0;
    while (std::getline(parsed, line)) {
        unsigned long long timestamp = 0, core = 0;
        unsigned domain = 255;
        char event[16]{};
        int consumed = 0;
        assert(std::sscanf(line.c_str(), "%llu,%llx,%15[^,],%u%n",
                           &timestamp, &core, event, &domain, &consumed) == 4);
        assert(consumed == int(line.size()));
        assert(timestamp > 1000000000000000000ull && timestamp < 4000000000000000000ull);
        assert(domain <= 2);
        assert(std::string(event) == "select" || std::string(event) == "end");
        ++parsed_rows;
    }
    assert(parsed_rows == 10011);
    std::puts("Aperture timeline deduplication and multi-core append tests passed");
}
