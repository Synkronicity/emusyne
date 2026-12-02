// The resident PC adapters' shared mapping backend and DSP window (emusyne-host/boards/x86_resident.h),
// over a host that records its calls instead of editing a VM's page tables.
#include "x86_resident.h"
#include <array>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

namespace {
using el1::x86_resident::alias_bytes;
using el1::x86_resident::alias_capacity;
using el1::x86_resident::alias_span;
using el1::x86_resident::file_span;

int failures = 0;
void check(bool ok, const char *what) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", what); ++failures; }
}

struct call { std::string verb; uint64_t va; const void *host; size_t bytes; bool a, b; };
struct recording_host {
    static constexpr const char *tag = "[test-pc]";
    static inline std::vector<call> calls;
    static inline bool refuse{};
    static inline bool refuse_reserve{};
    static inline uint64_t next_reserve = 0x7000'0000'0000ull;
    static bool note(const char *verb, uint64_t va, const void *host, size_t bytes, bool a = false, bool b = false) {
        calls.push_back({verb, va, host, bytes, a, b});
        return !refuse;
    }
    static bool resident() { return true; }
    static bool register_backing(void *address, size_t bytes) {
        return note("backing", reinterpret_cast<uint64_t>(address), nullptr, bytes);
    }
    static bool register_window(void *address, size_t bytes) {
        return note("window", reinterpret_cast<uint64_t>(address), nullptr, bytes);
    }
    static bool register_reserved(void *address, size_t bytes) {
        return note("reserved", reinterpret_cast<uint64_t>(address), nullptr, bytes);
    }
    static void *reserve(size_t bytes) {
        if (refuse_reserve) return MAP_FAILED;
        const uint64_t at = next_reserve;
        next_reserve += bytes;
        calls.push_back({"reserve", at, nullptr, bytes, false, false});
        return reinterpret_cast<void *>(at);
    }
    static void *reserve_at(size_t bytes, void *at) {
        if (refuse_reserve) return MAP_FAILED;
        calls.push_back({"reserve_at", reinterpret_cast<uint64_t>(at), nullptr, bytes, false, false});
        return at ? at : reinterpret_cast<void *>(next_reserve);
    }
    static bool map(uint64_t va, const void *host, size_t bytes, bool writable) {
        return note("map", va, host, bytes, writable);
    }
    static bool protect(uint64_t va, size_t bytes, bool readable, bool writable) {
        return note("protect", va, nullptr, bytes, readable, writable);
    }
    static bool unmap(uint64_t va, size_t bytes) { return note("unmap", va, nullptr, bytes); }
};

// The WHP and KVM shape: eight backings at most.
struct bounded_adapter {
    std::array<file_span, 8> files{};
    size_t files_used{};
    uint8_t *alias_pool{};
    std::array<alias_span, alias_capacity> aliases{};
    size_t aliases_used{};
    std::array<uint16_t, alias_capacity> free_slots{};
    size_t free_count{};
    bool add_file(const file_span &f) {
        if (files_used == files.size()) return false;
        files[files_used++] = f;
        return true;
    }
    std::span<const file_span> file_list() const { return {files.data(), files_used}; }
};
using mapper = el1::x86_resident::mappings<recording_host, bounded_adapter>;

const call &last() { return recording_host::calls.back(); }

void backings_and_windows() {
    static bounded_adapter s;
    static uint8_t host[8][0x4000];
    recording_host::calls.clear();
    check(mapper::backing(&s, 5, 0, host[0], sizeof host[0]), "a backing registers");
    check(last().verb == "backing" && last().va == reinterpret_cast<uint64_t>(host[0]), "the backing's host memory is registered");
    for (int n = 1; n < 8; ++n) check(mapper::backing(&s, 5 + n, 0, host[n], sizeof host[n]), "eight backings fit");
    check(!mapper::backing(&s, 20, 0, host[0], sizeof host[0]), "a ninth backing is refused");
    recording_host::refuse = true;
    check(!mapper::backing(&s, 21, 0, host[0], sizeof host[0]), "a backing the host refuses is refused");
    check(!mapper::window(&s, reinterpret_cast<void *>(0x1000'0000), 0x10000), "a window the host refuses is refused");
    recording_host::refuse = false;
    check(mapper::window(&s, reinterpret_cast<void *>(0x1000'0000), 0x10000), "a window registers");
    check(last().verb == "window" && last().va == 0x1000'0000 && last().bytes == 0x10000, "the window is the host's");
}

void file_maps() {
    static bounded_adapter s;
    static uint8_t ram[0x10000];
    recording_host::calls.clear();
    check(mapper::backing(&s, 3, 0x20000, ram, sizeof ram), "RAM registers");
    void *at = reinterpret_cast<void *>(0x2000'0000);
    check(mapper::map(&s, at, 0x1000, PROT_READ, MAP_FIXED | MAP_SHARED, 3, 0x21000) == at, "a page of a backing maps");
    check(last().verb == "map" && last().host == ram + 0x1000 && !last().a, "read-only, at the backing's offset");
    check(mapper::map(&s, at, 0x1000, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_SHARED, 3, 0x2f000) == at, "the last page maps");
    check(last().host == ram + 0xf000 && last().a, "writable");
    check(mapper::map(&s, at, 0x2000, PROT_READ, MAP_FIXED | MAP_SHARED, 3, 0x2f000) == MAP_FAILED, "a span past the backing does not");
    check(mapper::map(&s, at, 0x1000, PROT_READ, MAP_FIXED | MAP_SHARED, 3, 0x1f000) == MAP_FAILED, "an offset before it does not");
    check(mapper::map(&s, at, 0x1000, PROT_READ, MAP_FIXED | MAP_SHARED, 4, 0x20000) == MAP_FAILED, "another file does not");
    check(mapper::map(&s, at, 0x1000, PROT_NONE, MAP_FIXED, -1, 0) == at && last().verb == "unmap", "PROT_NONE unmaps");
    check(mapper::protect(&s, at, 0x1000, PROT_READ) == 0 && last().verb == "protect" && last().a && !last().b, "protect read-only");
    check(mapper::protect(&s, at, 0x1000, PROT_READ | PROT_WRITE) == 0 && last().b, "protect writable");
    recording_host::refuse = true;
    check(mapper::protect(&s, at, 0x1000, PROT_READ) == -1, "a refused protect fails");
    check(mapper::unmap(&s, at, 0x1000) == -1, "a refused unmap fails");
    recording_host::refuse = false;
}

void context_reservations() {
    static bounded_adapter s;
    recording_host::calls.clear();
    void *got = mapper::map(&s, nullptr, 0x100000, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    check(got != MAP_FAILED && recording_host::calls.size() == 2 && recording_host::calls[0].verb == "reserve" &&
          recording_host::calls[1].verb == "reserved" && recording_host::calls[1].va == reinterpret_cast<uint64_t>(got),
          "a context window is reserved, then registered");
    check(mapper::map(&s, reinterpret_cast<void *>(0x1000), 0x1000, PROT_NONE, MAP_PRIVATE, -1, 0) == MAP_FAILED, "not at an address");
    check(mapper::map(&s, nullptr, 0x1000, PROT_READ, MAP_PRIVATE, -1, 0) == MAP_FAILED, "not accessible");
    check(mapper::map(&s, nullptr, 0x1000, PROT_NONE, MAP_PRIVATE, 3, 0) == MAP_FAILED, "not of a file");
    recording_host::refuse_reserve = true;
    check(mapper::map(&s, nullptr, 0x1000, PROT_NONE, MAP_PRIVATE, -1, 0) == MAP_FAILED, "a failed reservation fails");
    recording_host::refuse_reserve = false;
}

void aliases() {
    static bounded_adapter s;
    static uint8_t pool[alias_bytes * 4];
    s.alias_pool = pool;
    el1::x86_resident::free_every_alias_slot(s);
    check(s.free_count == alias_capacity && s.free_slots[alias_capacity - 1] == alias_capacity - 1, "every slot free");
    recording_host::calls.clear();
    const uint64_t a = 0x3000'0000, b = 0x3000'0000 - alias_bytes;
    auto alias = [&](uint64_t va) {
        return mapper::map(&s, reinterpret_cast<void *>(va), alias_bytes, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_ANON, -1, 0);
    };
    check(alias(a) == reinterpret_cast<void *>(a), "an alias maps");
    const call taken = last();
    check(taken.verb == "map" && taken.host == pool + (alias_capacity - 1) * alias_bytes && taken.a, "from the last free slot, writable");
    check(alias(b) == reinterpret_cast<void *>(b), "a second alias below it");
    check(s.aliases_used == 2 && s.aliases[0].address == b && s.aliases[1].address == a, "kept in address order");
    check(mapper::map(&s, reinterpret_cast<void *>(a), alias_bytes, PROT_READ, MAP_FIXED | MAP_ANON, -1, 0) == MAP_FAILED, "an alias is read-write");
    check(mapper::map(&s, reinterpret_cast<void *>(a), 0x1000, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_ANON, -1, 0) == MAP_FAILED, "an alias is 32 KiB");
    const size_t free_before = s.free_count;
    check(mapper::unmap(&s, reinterpret_cast<void *>(a), 0x1000) == 0, "part of an alias unmaps");
    check(s.free_count == free_before && s.aliases_used >= 1, "the slot stays while a page lives");
    check(mapper::unmap(&s, reinterpret_cast<void *>(b), alias_bytes) == 0 && s.free_count == free_before + 1, "a whole alias frees its slot");
    recording_host::refuse = true;
    const size_t free_now = s.free_count;
    check(alias(0x5000'0000) == MAP_FAILED && s.free_count == free_now, "a refused alias gives its slot back");
    recording_host::refuse = false;
}

void dsp_window() {
    recording_host::calls.clear();
    const host_memory::window_backend w = el1::x86_resident::dsp_window<recording_host>();
    check(w.resident && w.resident(), "resident");
    void *at = reinterpret_cast<void *>(0x6000'0000);
    check(w.reserve(0x8000, at) == at && last().verb == "reserved" && last().va == 0x6000'0000, "reserved at, then registered");
    recording_host::refuse = true;
    check(w.reserve(0x8000, at) == nullptr, "a reservation the host will not register is null");
    recording_host::refuse = false;
    recording_host::refuse_reserve = true;
    check(w.reserve(0x8000, at) == nullptr, "a failed reservation is null");
    recording_host::refuse_reserve = false;
    static uint8_t x[0x3000];
    check(w.map(0x6000'0000, x, sizeof x) && last().verb == "map" && last().host == x && last().a, "maps writable");
    check(w.unmap(0x6000'0000, sizeof x) && last().verb == "unmap", "unmaps");
}
} // namespace

int main() {
    backings_and_windows();
    file_maps();
    context_reservations();
    aliases();
    dsp_window();
    if (failures) return 1;
    std::printf("resident mappings: backings, windows, file maps, context reservations, aliases and the DSP window as expected\n");
    return 0;
}
