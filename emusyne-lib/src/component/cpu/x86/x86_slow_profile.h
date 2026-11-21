#pragma once
#include <array>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <map>
#include <tuple>
#include <string>

namespace X86 {
struct slow_profile {
    static constexpr unsigned reasons = 9, modes = 256, families = 16, width = 49;
    enum lane : unsigned { native = 0, ci = 16, resume = 32, resolver = 48 };
    std::array<std::uint64_t, reasons * modes * width> counts{};
    std::array<std::uint64_t, width> hot_counts{};
    std::FILE *file{};
    std::FILE *keys_file{}, *bits_file{}, *hot_file{};
    using key_identity = std::tuple<unsigned, unsigned, unsigned, std::uint64_t, std::uint64_t>;
    std::map<key_identity, std::array<std::uint64_t, width>> key_counts;
    std::uint64_t frame{};
    explicit slow_profile(const char *path) : file(std::fopen(path, "w")) {
        if (!file) throw std::runtime_error("cannot open SLOW census output");
        keys_file = std::fopen((std::string(path) + ".keys.csv").c_str(), "w");
        bits_file = std::fopen((std::string(path) + ".bits.csv").c_str(), "w");
        hot_file = std::fopen((std::string(path) + ".hot.csv").c_str(), "w");
        if (!keys_file || !bits_file || !hot_file) {
            if (keys_file) std::fclose(keys_file);
            if (bits_file) std::fclose(bits_file);
            if (hot_file) std::fclose(hot_file);
            std::fclose(file);
            throw std::runtime_error("cannot open SLOW key census output");
        }
        std::fputs("frame,reason,mode,lane,family,count\n", file);
        std::fputs("frame,reason,mode,hot_mode,hot_key,current_key,lane,family,count\n", keys_file);
        std::fputs("mask,name\n", bits_file);
        std::fputs("frame,native,ci,resume,resolver\n", hot_file);
    }

    ~slow_profile() {
        if (file) std::fclose(file);
        if (keys_file) std::fclose(keys_file);
        if (bits_file) std::fclose(bits_file);
        if (hot_file) std::fclose(hot_file);
    }

    void label(const char *name, std::uint64_t mask) {
        std::fprintf(bits_file, "%016llx,%s\n", (unsigned long long)mask, name);
    }

    std::uint64_t *select_key(unsigned reason, unsigned mode, unsigned hot_mode,
                             std::uint64_t hot_key, std::uint64_t current_key) {
        return key_counts[{reason, mode, hot_mode, hot_key, current_key}].data();
    }

    std::uint64_t *select(unsigned reason, unsigned mode) {
        return counts.data() + ((reason * modes + mode) * width);
    }

    template<class Cell> static unsigned family(const Cell *cells, unsigned count) {
        unsigned bits = 0;
        for (unsigned i = 0; i < count; ++i) {
            const auto &c = cells[i];
            if (c.opcode >= 0xd8 && c.opcode <= 0xdf) bits |= 1;
            if (c.rep) bits |= 4;
            if (c.opcode == 0x0f) {
                const unsigned op = c.opcode2;
                const bool mmx = (op >= 0x60 && op <= 0x77) || op == 0x7e || op == 0x7f ||
                    (op >= 0xd1 && op <= 0xd5) || (op >= 0xd8 && op <= 0xe5) ||
                    (op >= 0xe8 && op <= 0xf5) || (op >= 0xf8 && op <= 0xfe);
                bits |= mmx ? 2 : 8;
            }
        }
        return bits;
    }

    void finish_frame() {
        std::uint64_t totals[4]{};
        for (unsigned b = 0; b < width; ++b) totals[b / families] += hot_counts[b];
        std::fprintf(hot_file, "%llu,%llu,%llu,%llu,%llu\n", (unsigned long long)frame,
            (unsigned long long)totals[0], (unsigned long long)totals[1],
            (unsigned long long)totals[2], (unsigned long long)totals[3]);
        hot_counts.fill(0);
        for (auto &[identity, bins] : key_counts) {
            const auto [r, m, hm, hk, ck] = identity;
            for (unsigned b = 0; b < width; ++b) {
                if (!bins[b]) continue;
                std::fprintf(keys_file, "%llu,%u,%u,%u,%016llx,%016llx,%s,%u,%llu\n",
                    (unsigned long long)frame, r, m, hm, (unsigned long long)hk,
                    (unsigned long long)ck, b == resolver ? "resolver" : b >= resume ? "resume" :
                    b >= ci                                                    ? "ci" : "native", b == resolver ? 0 : b % families,
                    (unsigned long long)bins[b]);
                select(r, m)[b] += bins[b];
                bins[b] = 0;
            }
        }
        std::fprintf(file, "%llu,-1,0,frame,0,0\n", (unsigned long long)frame);
        for (unsigned r = 0; r < reasons; ++r)
            for (unsigned m = 0; m < modes; ++m)
                for (unsigned b = 0; b < width; ++b) {
                    auto &value = select(r, m)[b];
                    if (!value) continue;
                    std::fprintf(file, "%llu,%u,%u,%s,%u,%llu\n",
                        (unsigned long long)frame, r, m,
                        b == resolver ? "resolver" : b >= resume ? "resume" :
                        b >= ci                            ? "ci" : "native", b == resolver ? 0 : b % families,
                        (unsigned long long)value);
                    value = 0;
                }
        ++frame;
        if (std::ferror(file) || std::ferror(keys_file) || std::ferror(bits_file) ||
            std::ferror(hot_file))
            throw std::runtime_error("SLOW census write failed");
    }
};
}
