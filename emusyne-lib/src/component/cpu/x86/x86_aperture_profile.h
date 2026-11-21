#pragma once
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>

namespace X86 {
class aperture_profile {
    std::shared_ptr<std::FILE> stream;
    std::FILE *file{};
    std::uintptr_t owner{};
    unsigned previous{255};
    std::uint64_t rows{};
    static std::uint64_t now() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()) .count();
    }

    static std::shared_ptr<std::FILE> open(const char *path) {
        static std::mutex mutex;
        static std::map<std::string, std::weak_ptr<std::FILE>> streams;
        std::lock_guard<std::mutex> lock(mutex);
        auto &slot = streams[path];
        if (auto live = slot.lock()) return live;
        auto *f = std::fopen(path, "a");
        if (!f) throw std::runtime_error("cannot open aperture state timeline");
        auto result = std::shared_ptr<std::FILE>(f, [](std::FILE *p) {
            if (std::fclose(p)) std::fputs("aperture timeline close failed\n", stderr);
        });
        std::fseek(f, 0, SEEK_END);
        if (std::ftell(f) == 0) {
            std::fputs("wall_unix_ns,core,event,domain\n", f);
            std::fflush(f);
        }
        slot = result;
        return result;
    }

public:
    aperture_profile(const char *path, const void *cpu)
        : stream(open(path)), file(stream.get()), owner(reinterpret_cast<std::uintptr_t>(cpu)) {
    }

    ~aperture_profile() {
        if (!file) return;
        std::fprintf(file, "%llu,%llx,end,%u\n", (unsigned long long)now(),
                     (unsigned long long)owner, previous);
    }

    [[gnu::noinline]] void select(unsigned domain) {
        if (previous == domain || rows > 5000000) return;
        previous = domain;
        ++rows;
        std::fprintf(file, "%llu,%llx,%s,%u\n", (unsigned long long)now(),
                     (unsigned long long)owner, rows > 5000000 ? "overflow" : "select", domain);
    }
};
}
