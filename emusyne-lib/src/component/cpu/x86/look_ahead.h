#pragma once
// The units a title's earlier plays made, made again before the game comes to them. A scene that starts brings hundreds of new
// units at once (NCAA Football 2005: 776 in one frame, 108 ms on an i9-10885H); known beforehand, each is made in time the CPU
// thread has left over. (Following every jump of the units made so far instead made three times what the game uses: late
// frames 500 -> 520, 0.5 to 1.3 GB more memory.)
//
// A place is a unit's linear address, a check over its first bytes and the frame it was first made in. The check keeps a place
// from being made while other code, or none yet, is at its address: a title's images share addresses, and sections load late.

#include <algorithm>
#include <array>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "helpers/int.h"

namespace X86 {

struct look_ahead {
    struct place {
        u32 linear, check, frame;
    };
    static constexpr size_t most = 1u << 17;
    static constexpr u32 check_bytes = 16;

    bool on{};              // (places are noted and made; the machine sets it before the first frame)
    bool noting{};          // the title runs: its units are noted
    bool making{};          // inside make_ahead
    u32 frame{};            // the machine's frame, for the places noted
    std::vector<place> list{}, later{}; // an earlier play's places by frame, those before `at` done; those whose bytes were not there
    size_t at{};
    std::vector<place> met{}; // made in play, this time
    u64 made{}, known{}, ns{};

    [[nodiscard]] bool waiting() const { return at < list.size(); }

    static u32 check_of(const u8 *bytes, u32 count) {
        u32 h = 0x811c9dc5u;
        for (u32 n = 0; n < count; ++n) h = (h ^ bytes[n]) * 0x01000193u;
        return h;
    }
    static u64 key(const place &p) { return static_cast<u64>(p.linear) << 32 | p.check; }
    std::unordered_map<u64, u32> done{}; // places made or found in this pass through the list, and their frame in it
    u32 repeats{}, repeat_frame{};       // of those, how many the game had to make again, and the last one's
    static constexpr u32 repeats_most = 8;

    // A unit made in play. One the list has made already: the title's image was loaded again, into other pages.
    void met_in_play(const place &p) {
        if (met.size() < most) met.push_back(p);
        if (const auto it = done.find(key(p)); it != done.end()) {
            repeats++;
            repeat_frame = it->second;
        }
    }
    // Once in a while: the whole list again where the image moved, from where the game is in it (what is there already is found
    // and passed quickly), else the places whose bytes were not there yet.
    void again() {
        if (repeats >= repeats_most) {
            list = given;
            const auto here = std::lower_bound(list.begin(), list.end(), repeat_frame,
                                               [](const place &p, u32 frame) { return p.frame < frame; });
            std::rotate(list.begin(), here, list.end());
            list.insert(list.end(), met.begin(), met.end());
            later.clear();
            done.clear();
            repeats = 0;
            at = 0;
            passes++;
        } else if (!waiting() && !later.empty()) {
            list = std::move(later);
            later.clear();
            at = 0;
        }
    }
    u32 passes{};

    // The file's bytes: a header, then the places. It is data from anywhere: its length and check are looked at before use.
    struct header {
        u32 magic, version, count, check;
    };
    static constexpr u32 file_magic = 0x4c433658u /* X6CL */, file_version = 1;
    std::vector<place> given{}; // the file's places as they came

    bool take(const u8 *bytes, size_t size) {
        header h;
        if (size < sizeof h) return false;
        std::memcpy(&h, bytes, sizeof h);
        if (h.magic != file_magic || h.version != file_version || h.count > most || size != sizeof h + h.count * sizeof(place) ||
            h.check != check_of(bytes + sizeof h, static_cast<u32>(size - sizeof h))) return false;
        given.resize(h.count);
        if (h.count) std::memcpy(given.data(), bytes + sizeof h, h.count * sizeof(place));
        list = given;
        later.clear();
        later.reserve(given.size());
        at = 0;
        return true;
    }
    // This play's places and the earlier ones', by the frame each was first made in; empty where this play met none.
    [[nodiscard]] std::vector<u8> give() const {
        if (met.empty()) return {};
        std::vector<place> all;
        all.reserve(given.size() + met.size());
        std::unordered_set<u64> seen;
        for (const auto *from : {&given, &met})
            for (const place &p : *from)
                if (seen.insert(key(p)).second) all.push_back(p);
        std::stable_sort(all.begin(), all.end(), [](const place &a, const place &b) { return a.frame < b.frame; });
        if (all.size() > most) all.resize(most);
        std::vector<u8> bytes(sizeof(header) + all.size() * sizeof(place));
        std::memcpy(bytes.data() + sizeof(header), all.data(), all.size() * sizeof(place));
        const header h{file_magic, file_version, static_cast<u32>(all.size()),
                       check_of(bytes.data() + sizeof(header), static_cast<u32>(bytes.size() - sizeof(header)))};
        std::memcpy(bytes.data(), &h, sizeof h);
        return bytes;
    }
};

} // namespace X86
