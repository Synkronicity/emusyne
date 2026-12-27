#include "xenos_dump.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#define XXH_INLINE_ALL
#include "vendor/xxhash/xxhash.h"

namespace XBOX360::XENOS {

thread_local read_log *g_reads = nullptr;

namespace {
constexpr char MAGIC[8] = {'X', 'D', 'U', 'M', 'P', '3', '6', '0'};

void put32(std::vector<u8> &to, u32 v) {
    for (u32 i = 0; i < 4; ++i) to.push_back(static_cast<u8>(v >> (8 * i)));
}
void put64(std::vector<u8> &to, u64 v) {
    put32(to, static_cast<u32>(v));
    put32(to, static_cast<u32>(v >> 32));
}

// Ranges joined where they overlap or touch, in address order: each byte stored once an event.
std::vector<std::pair<u32, u32>> joined(std::vector<std::pair<u32, u32>> ranges) {
    std::sort(ranges.begin(), ranges.end());
    std::vector<std::pair<u32, u32>> out;
    for (const auto &[at, bytes] : ranges) {
        const u64 end = u64{at} + bytes;
        if (!out.empty() && at <= u64{out.back().first} + out.back().second) {
            auto &last = out.back();
            last.second = static_cast<u32>(std::max<u64>(u64{last.first} + last.second, end) - last.first);
        } else {
            out.emplace_back(at, bytes);
        }
    }
    return out;
}
} // namespace

bool picture_ends::finishing(const resolve &r) const {
    return r.bytes == last.bytes && r.how == last.how &&
           std::any_of(displays.begin(), displays.end(), [&](u32 d) { return r.base - d == last.base; });
}

void picture_ends::flipped(u64 count, u32 display, u32 display_bytes) {
    if (known || count == flips) return;
    const bool first = flips == ~0ull;
    flips = count;
    const bool again = std::find(displays.begin(), displays.end(), display) != displays.end();
    if (first || (again && display == displays.back())) { // (`displays` ends with the one on display)
        if (first) displays = {display};
        return;
    }
    std::erase(displays, display);
    displays.push_back(display);
    size_t end = seen.size();
    while (end && seen[end - 1].base - display >= display_bytes) --end;
    if (!end) return seen.clear(), void(whole = false);
    if (again && whole) {
        last = seen[end - 1];
        last.base -= display;
        nth = static_cast<u32>(std::count_if(seen.begin(), seen.begin() + static_cast<long>(end), [&](const resolve &r) { return finishing(r); }));
        matched = static_cast<u32>(std::count_if(seen.begin() + static_cast<long>(end), seen.end(), [&](const resolve &r) { return finishing(r); })) % nth;
        known = true;
    }
    seen.erase(seen.begin(), seen.begin() + static_cast<long>(end));
    whole = true;
}

bool picture_ends::resolved(const resolve &r) {
    if (!known) {
        if (seen.size() < 65536) seen.push_back(r);
        return false;
    }
    if (!finishing(r) || ++matched < nth) return false;
    matched = 0;
    return true;
}

dump_writer::~dump_writer() {
    if (file) std::fclose(file);
}

// The spec's fields from the right: a path may hold commas (a game's file name: "Mass Effect (USA,
// Europe) (En,Es,Pl)"), the frame fields never do. Taken from the left, such a path was cut at its
// first comma and the frames read from the rest of the name: a frontend's one-frame capture became a
// dump until the machine stopped, gigabytes a minute under a cut-off name.
bool dump_writer::open(const std::string &spec, u32 register_count, std::string &error) {
    const auto number = [](const std::string &t) { return !t.empty() && t.find_first_not_of("0123456789") == std::string::npos; };
    std::string rest = spec, first_text, count_text;
    if (const size_t last = rest.rfind(','); last != std::string::npos) {
        const std::string tail = rest.substr(last + 1);
        if (number(tail)) {
            const size_t before = rest.rfind(',', last ? last - 1 : 0);
            const std::string middle = before != std::string::npos && before < last ? rest.substr(before + 1, last - before - 1) : std::string{};
            if (before != std::string::npos && before < last && (number(middle) || middle.starts_with('@'))) {
                first_text = middle, count_text = tail, rest = rest.substr(0, before);
            } else {
                first_text = tail, rest = rest.substr(0, last);
            }
        } else if (tail.starts_with('@')) {
            first_text = tail, rest = rest.substr(0, last);
        }
    }
    u64 from = 0, frames = 0;
    std::string trigger_file;
    if (first_text.starts_with('@')) trigger_file = first_text.substr(1), from = ~0ull;
    else if (!first_text.empty()) from = std::strtoull(first_text.c_str(), nullptr, 10);
    if (!count_text.empty()) frames = std::strtoull(count_text.c_str(), nullptr, 10);
    return open(rest, from, frames, trigger_file, register_count, error);
}

bool dump_writer::open(const std::string &file_path, u64 first_frame, u64 frames, const std::string &trigger_file, u32 register_count,
                       std::string &error) {
    path = file_path;
    first = first_frame;
    count = frames;
    trigger = trigger_file;
    file = std::fopen(path.c_str(), "wb");
    if (!file) {
        error = "xenos dump: " + path + " could not be opened for writing";
        return false;
    }
    std::vector<u8> header(MAGIC, MAGIC + 8);
    put32(header, DUMP_VERSION);
    put32(header, register_count);
    std::fwrite(header.data(), 1, header.size(), file);
    std::fflush(file);
    shadow.assign(register_count, 0);
    return true;
}

void dump_writer::frame_ended(u64 frame) {
    if (trigger.empty() || first.load(std::memory_order_relaxed) != ~0ull) return;
    if (FILE *f = std::fopen(trigger.c_str(), "rb")) {
        std::fclose(f);
        first.store(frame + 1, std::memory_order_relaxed);
        std::fprintf(stderr, "[xbox360] %s appeared: dumping from frame %llu\n", trigger.c_str(),
                     static_cast<unsigned long long>(frame + 1));
    }
}

void dump_writer::record(u32 tag, const std::vector<u8> &payload) {
    std::vector<u8> head;
    put32(head, tag);
    put32(head, static_cast<u32>(payload.size()));
    std::fwrite(head.data(), 1, head.size(), file);
    std::fwrite(payload.data(), 1, payload.size(), file);
}

void dump_writer::seed_ram(const u8 *ram, u64 ram_size) {
    if (!file || !ram) return;
    std::vector<u8> payload;
    put32(payload, DUMP_RAM_PAGE);
    const size_t count_at = payload.size();
    put32(payload, 0);
    u32 pages = 0;
    for (u64 at = 0; at + DUMP_RAM_PAGE <= ram_size; at += DUMP_RAM_PAGE) {
        const u8 *p = ram + at;
        bool zero = true;
        for (u32 i = 0; i < DUMP_RAM_PAGE && zero; i += 8) {
            u64 w;
            std::memcpy(&w, p + i, 8);
            zero = w == 0;
        }
        if (zero) continue;
        put32(payload, static_cast<u32>(at));
        put64(payload, blob(p, DUMP_RAM_PAGE));
        ++pages;
    }
    for (u32 i = 0; i < 4; ++i) payload[count_at + i] = static_cast<u8>(pages >> (8 * i));
    record(DUMP_RAM, payload);
    std::fprintf(stderr, "[xenos dump] RAM as the dump begins: %u pages of 64 KB not all zeros (%llu MB of blobs so far)\n", pages,
                 static_cast<unsigned long long>(blob_bytes >> 20));
}

u64 dump_writer::blob(const void *data, size_t size) {
    const u64 hash = XXH3_64bits(data, size) | 1; // never 0 (none)
    if (written.insert(hash).second) {
        std::vector<u8> payload;
        payload.reserve(size + 8);
        put64(payload, hash);
        const auto *bytes = static_cast<const u8 *>(data);
        payload.insert(payload.end(), bytes, bytes + size);
        record(DUMP_BLOB, payload);
        blob_bytes += size;
    }
    return hash;
}

void dump_writer::begin(u64 frame, const u32 *registers, std::span<const u32> vs_words, std::span<const u32> ps_words, u32 initiator,
                        u32 dma_base, u32 dma_size, u32 front) {
    pending = {};
    pending.frame = frame;
    pending.initiator = initiator;
    pending.dma_base = dma_base;
    pending.dma_size = dma_size;
    pending.front = front;
    pending.vs = vs_words.empty() ? 0 : blob(vs_words.data(), vs_words.size_bytes());
    pending.ps = ps_words.empty() ? 0 : blob(ps_words.data(), ps_words.size_bytes());
    for (u32 i = 0; i < shadow.size(); ++i)
        if (registers[i] != shadow[i]) {
            pending.registers.emplace_back(i, registers[i]);
            shadow[i] = registers[i];
        }
    reads.ranges.clear();
    reads.by_key.clear();
    reads.keyed_copies.clear();
    g_reads = &reads;
}

void dump_writer::finish(const u8 *ram, u64 ram_size, bool ran, const char *why, const std::vector<std::pair<u32, u32>> &owned) {
    g_reads = nullptr;
    pending.ran = ran;
    if (!ran && why) pending.why = why;
    const auto owned_joined = joined(std::vector<std::pair<u32, u32>>(owned));
    // Those with a key: each a read of its own, its bytes written once. One that meets a pending resolve's destination goes
    // with the rest below (its parts outside it alone), its bytes as RAM holds them now where they were not copied.
    const auto is_owned = [&](u32 at, u32 bytes) {
        return std::any_of(owned_joined.begin(), owned_joined.end(),
                           [&](const auto &o) { return u64{o.first} < u64{at} + bytes && u64{at} < u64{o.first} + o.second; });
    };
    size_t copied = 0;
    for (const auto &k : reads.by_key) {
        const u8 *const copy = k.blob ? nullptr : reads.keyed_copies.data() + copied;
        if (copy) copied += k.bytes;
        if (is_owned(k.address, k.bytes)) {
            reads.ranges.emplace_back(k.address, k.bytes);
            const u8 *const from = copy ? copy : ram + k.address;
            reads.copies.insert(reads.copies.end(), from, from + k.bytes);
            continue;
        }
        const u64 hash = copy ? blob(copy, k.bytes) : k.blob;
        if (copy) reads.known.insert_or_assign({u64{k.address} << 32 | k.bytes, k.key}, hash);
        pending.reads.push_back({k.address, k.bytes, hash});
        ++reads_total;
    }
    reads.by_key.clear();
    reads.keyed_copies.clear();
    // The bytes as the capture read them: each range's first read wins (later reads, after a guest write, saw
    // newer bytes; the first is what the packet's first use of them drew with). Laid over RAM's bytes now.
    std::vector<std::pair<u32, u32>> noted = reads.ranges;
    std::vector<std::pair<u32, u32>> spans = joined(std::move(reads.ranges));
    std::vector<std::vector<u8>> as_read(spans.size());
    for (size_t i = 0; i < spans.size(); ++i)
        if (u64{spans[i].first} + spans[i].second <= ram_size) as_read[i].assign(ram + spans[i].first, ram + spans[i].first + spans[i].second);
    if (reads.ram && reads.copies.size()) {
        size_t off = reads.copies.size();
        for (size_t k = noted.size(); k-- > 0;) {
            const auto [a, n] = noted[k];
            if (u64{a} + n > ram_size) continue;
            off -= n;
            const auto it = std::upper_bound(spans.begin(), spans.end(), std::pair<u32, u32>{a, ~0u}) - 1;
            const size_t i = static_cast<size_t>(it - spans.begin());
            std::memcpy(as_read[i].data() + (a - spans[i].first), reads.copies.data() + off, n);
        }
        for (size_t i = 0; i < spans.size(); ++i) {
            ++reads_total;
            if (!as_read[i].empty() && std::memcmp(as_read[i].data(), ram + spans[i].first, as_read[i].size()) != 0) {
                ++reads_changed;
                static u32 said = 0;
                if (said < 40) {
                    ++said;
                    std::fprintf(stderr, "[xenos dump] frame %llu: %08x+%x changed between the capture's read and the packet's end: dumped as read\n",
                                 static_cast<unsigned long long>(pending.frame), spans[i].first, spans[i].second);
                }
            }
        }
    }
    reads.copies.clear();
    for (size_t i = 0; i < spans.size(); ++i) {
        const auto [at, bytes] = spans[i];
        if (u64{at} + bytes > ram_size) continue;
        const auto src = [&](u64 a) { return as_read[i].data() + (a - at); }; // its bytes as read, by address
        // Its parts outside the pending resolves' destinations.
        u64 from = at;
        const u64 to = u64{at} + bytes;
        for (const auto &[ob, on] : owned_joined) {
            const u64 oe = u64{ob} + on;
            if (oe <= from || ob >= to) continue;
            if (ob > from) pending.reads.push_back({static_cast<u32>(from), static_cast<u32>(ob - from), blob(src(from), ob - from)});
            from = std::max(from, oe);
            if (from >= to) break;
        }
        if (from < to) pending.reads.push_back({static_cast<u32>(from), static_cast<u32>(to - from), blob(src(from), to - from)});
    }
    std::vector<u8> payload;
    put64(payload, pending.frame);
    for (u32 v : {pending.initiator, pending.dma_base, pending.dma_size, pending.front}) put32(payload, v);
    put64(payload, pending.vs);
    put64(payload, pending.ps);
    put32(payload, static_cast<u32>(pending.registers.size()));
    for (const auto &[index, value] : pending.registers) put32(payload, index), put32(payload, value);
    put32(payload, static_cast<u32>(pending.reads.size()));
    for (const auto &r : pending.reads) put32(payload, r.address), put32(payload, r.bytes), put64(payload, r.blob);
    put32(payload, pending.ran ? 1u : 0u);
    put32(payload, static_cast<u32>(pending.why.size()));
    payload.insert(payload.end(), pending.why.begin(), pending.why.end());
    put64(payload, pending.retired);
    put32(payload, pending.pending);
    put32(payload, pending.picture);
    record(DUMP_EVENT, payload);
    std::fflush(file);
    ++events;
}

bool dump_file::load(const std::string &path, std::string &error) {
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) {
        error = "xenos dump: " + path + " could not be opened";
        return false;
    }
    std::vector<u8> all;
    u8 chunk[1 << 16];
    for (size_t got; (got = std::fread(chunk, 1, sizeof chunk, f)) > 0;) all.insert(all.end(), chunk, chunk + got);
    std::fclose(f);
    size_t at = 0;
    const auto have = [&](size_t n) { return at + n <= all.size(); };
    const auto get32 = [&] {
        u32 v = 0;
        for (u32 i = 0; i < 4; ++i) v |= u32{all[at + i]} << (8 * i);
        at += 4;
        return v;
    };
    const auto get64 = [&] {
        const u64 lo = get32();
        return lo | u64{get32()} << 32;
    };
    if (!have(16) || std::memcmp(all.data(), MAGIC, 8) != 0) {
        error = "xenos dump: " + path + " is not a dump";
        return false;
    }
    at = 8;
    if (const u32 version = get32(); version != DUMP_VERSION) {
        error = "xenos dump: " + path + " is version " + std::to_string(version) + ", not " + std::to_string(DUMP_VERSION);
        return false;
    }
    register_count = get32();
    while (have(8)) {
        const u32 tag = get32(), size = get32();
        if (!have(size)) break; // cut short: the records before it stand
        const size_t end = at + size;
        if (tag == DUMP_BLOB && size >= 8) {
            const u64 hash = get64();
            blobs[hash].assign(all.begin() + static_cast<long>(at), all.begin() + static_cast<long>(end));
        } else if (tag == DUMP_EVENT) {
            dump_event e;
            e.frame = get64();
            e.initiator = get32(), e.dma_base = get32(), e.dma_size = get32(), e.front = get32();
            e.vs = get64(), e.ps = get64();
            const u32 changed = get32();
            for (u32 n = 0; n < changed; ++n) {
                const u32 index = get32();
                e.registers.emplace_back(index, get32());
            }
            const u32 read_count = get32();
            for (u32 n = 0; n < read_count; ++n) {
                dump_event::read r;
                r.address = get32(), r.bytes = get32(), r.blob = get64();
                e.reads.push_back(r);
            }
            e.ran = get32() != 0;
            const u32 why_size = get32();
            e.why.assign(reinterpret_cast<const char *>(all.data() + at), why_size);
            at += why_size;
            if (at + 8 <= end) e.retired = get64();
            if (at + 4 <= end) e.pending = get32();
            if (at + 4 <= end) e.picture = get32();
            events.push_back(std::move(e));
        } else if (tag == DUMP_RAM && size >= 8) {
            ram_page_bytes = get32();
            const u32 count = get32();
            for (u32 n = 0; n < count && have(12); ++n) {
                const u32 address = get32();
                ram_pages.emplace_back(address, get64());
            }
        }
        at = end;
    }
    return true;
}

} // namespace XBOX360::XENOS

namespace XBOX360::XENOS {

namespace {
constexpr char SEEDS_MAGIC[8] = {'X', 'S', 'E', 'E', 'D', '3', '6', '0'};
}

bool edram_seeds::save(const std::string &path, std::string &error) const {
    std::vector<u8> head(SEEDS_MAGIC, SEEDS_MAGIC + 8);
    put32(head, SEEDS_VERSION);
    put32(head, host_depth_format);
    put32(head, static_cast<u32>(targets.size()));
    FILE *f = std::fopen(path.c_str(), "wb");
    if (!f) {
        error = "xenos seeds: " + path + " could not be opened for writing";
        return false;
    }
    bool ok = std::fwrite(head.data(), 1, head.size(), f) == head.size();
    for (const target &t : targets) {
        std::vector<u8> fields;
        for (const u32 v : {u32{t.depth}, t.base, t.pitch, t.format, t.depth_format, t.width, t.rows, t.bytes_per_pixel}) put32(fields, v);
        ok = ok && std::fwrite(fields.data(), 1, fields.size(), f) == fields.size();
        ok = ok && std::fwrite(t.pixels.data(), 1, t.pixels.size(), f) == t.pixels.size();
        if (t.depth) ok = ok && std::fwrite(t.stencil.data(), 1, t.stencil.size(), f) == t.stencil.size();
    }
    std::vector<u8> owners;
    for (const u32 o : owner) put32(owners, o);
    ok = ok && std::fwrite(owners.data(), 1, owners.size(), f) == owners.size();
    ok = std::fclose(f) == 0 && ok;
    if (!ok) error = "xenos seeds: " + path + " could not be written whole";
    return ok;
}

bool edram_seeds::load(const std::string &path, std::string &error) {
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) {
        error = "xenos seeds: " + path + " could not be opened";
        return false;
    }
    std::vector<u8> all;
    u8 chunk[1 << 16];
    for (size_t got; (got = std::fread(chunk, 1, sizeof chunk, f)) > 0;) all.insert(all.end(), chunk, chunk + got);
    std::fclose(f);
    size_t at = 0;
    const auto have = [&](size_t n) { return at + n <= all.size(); };
    const auto get32 = [&] {
        u32 v = 0;
        for (u32 i = 0; i < 4; ++i) v |= u32{all[at + i]} << (8 * i);
        at += 4;
        return v;
    };
    const auto cut = [&] {
        error = "xenos seeds: " + path + " is cut short";
        return false;
    };
    if (!have(20) || std::memcmp(all.data(), SEEDS_MAGIC, 8) != 0) {
        error = "xenos seeds: " + path + " is not seeds";
        return false;
    }
    at = 8;
    if (const u32 version = get32(); version != SEEDS_VERSION) {
        error = "xenos seeds: " + path + " is version " + std::to_string(version) + ", not " + std::to_string(SEEDS_VERSION);
        return false;
    }
    host_depth_format = get32();
    const u32 count = get32();
    targets.clear();
    for (u32 i = 0; i < count; ++i) {
        if (!have(32)) return cut();
        target t;
        t.depth = get32() != 0;
        t.base = get32(), t.pitch = get32(), t.format = get32(), t.depth_format = get32();
        t.width = get32(), t.rows = get32(), t.bytes_per_pixel = get32();
        const size_t pixels = size_t{t.width} * t.rows;
        if (t.width > 16384 || t.rows > 32768 || t.bytes_per_pixel > 16 || !have(pixels * t.bytes_per_pixel + (t.depth ? pixels : 0))) return cut();
        t.pixels.assign(all.begin() + static_cast<long>(at), all.begin() + static_cast<long>(at + pixels * t.bytes_per_pixel));
        at += pixels * t.bytes_per_pixel;
        if (t.depth) {
            t.stencil.assign(all.begin() + static_cast<long>(at), all.begin() + static_cast<long>(at + pixels));
            at += pixels;
        }
        targets.push_back(std::move(t));
    }
    if (!have(4 * owner.size())) return cut();
    for (u32 &o : owner) {
        o = get32();
        if (o > targets.size()) o = 0;
    }
    return true;
}

} // namespace XBOX360::XENOS
