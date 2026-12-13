#include <algorithm>
#include <cstring>

#include "helpers/xbe_patch.h"
#include "support.h"

// XBE patches (helpers/xbe_patch): IPS and BPS applied, checked and refused, and their changes to a default.xbe
// turned into RAM sites through its section table. Every patch here is made by the test itself.
namespace fatx_test {

namespace {

void put32(std::vector<u8> &b, u64 at, u32 v) {
    for (int n = 0; n < 4; ++n) b[at + n] = static_cast<u8>(v >> (8 * n));
}

// A small default.xbe: headers 1000h at base 10000h, the certificate at 10200h (title 4D530004), and three
// sections: .text (preload, file 1000h, at 11000h), .rdata (preload, file 3000h, at 14000h) and $$XTIMAGE (loaded
// by the title, file 4000h, at 16000h).
std::vector<u8> make_xbe() {
    std::vector<u8> x(0x5000);
    for (size_t n = 0; n < x.size(); ++n) x[n] = static_cast<u8>(n * 13 + (n >> 8));
    std::memcpy(x.data(), "XBEH", 4);
    put32(x, 0x104, 0x10000);
    put32(x, 0x108, 0x1000);
    put32(x, 0x10c, 0x8000);
    put32(x, 0x110, 0x178);
    put32(x, 0x118, 0x10200);
    put32(x, 0x11c, 3);
    put32(x, 0x120, 0x10300);
    put32(x, 0x124, 4); // limited to 64 MB
    put32(x, 0x200 + 8, 0x4d530004);
    const struct {
        u32 flags, va, vsize, raw, rsize, name;
        const char *text;
    } s[3] = {{6, 0x11000, 0x2000, 0x1000, 0x2000, 0x10400, ".text"},
              {2, 0x14000, 0x1000, 0x3000, 0x1000, 0x10410, ".rdata"},
              {0, 0x16000, 0x1000, 0x4000, 0x1000, 0x10420, "$$XTIMAGE"}};
    for (int n = 0; n < 3; ++n) {
        const u64 at = 0x300 + n * 0x38;
        put32(x, at, s[n].flags);
        put32(x, at + 4, s[n].va);
        put32(x, at + 8, s[n].vsize);
        put32(x, at + 12, s[n].raw);
        put32(x, at + 16, s[n].rsize);
        put32(x, at + 20, s[n].name);
        std::memset(x.data() + (s[n].name - 0x10000), 0, 16);
        std::memcpy(x.data() + (s[n].name - 0x10000), s[n].text, std::strlen(s[n].text));
    }
    return x;
}

// An IPS patch of records (offset, bytes), each run of one repeated byte longer than 3 as an RLE record.
std::vector<u8> make_ips(const std::vector<std::pair<u32, std::vector<u8>>> &records, i64 cut = -1) {
    std::vector<u8> p{'P', 'A', 'T', 'C', 'H'};
    for (const auto &[offset, bytes] : records) {
        p.insert(p.end(), {static_cast<u8>(offset >> 16), static_cast<u8>(offset >> 8), static_cast<u8>(offset)});
        const bool run = bytes.size() > 3 && std::all_of(bytes.begin(), bytes.end(), [&](u8 b) { return b == bytes[0]; });
        if (run) {
            p.insert(p.end(), {0, 0, static_cast<u8>(bytes.size() >> 8), static_cast<u8>(bytes.size()), bytes[0]});
        } else {
            p.insert(p.end(), {static_cast<u8>(bytes.size() >> 8), static_cast<u8>(bytes.size())});
            p.insert(p.end(), bytes.begin(), bytes.end());
        }
    }
    p.insert(p.end(), {'E', 'O', 'F'});
    if (cut >= 0) p.insert(p.end(), {static_cast<u8>(cut >> 16), static_cast<u8>(cut >> 8), static_cast<u8>(cut)});
    return p;
}

void put_number(std::vector<u8> &out, u64 v) {
    for (;;) {
        const u8 x = v & 0x7f;
        v >>= 7;
        if (!v) {
            out.push_back(0x80 | x);
            return;
        }
        out.push_back(x);
        v--;
    }
}

// A BPS patch from source to target: the source's bytes where they agree, the target's where not, a source copy
// for the first stretch a few bytes later in the source, and a target copy for a run.
std::vector<u8> make_bps(const std::vector<u8> &source, const std::vector<u8> &target, bool copies = true) {
    std::vector<u8> p{'B', 'P', 'S', '1'};
    put_number(p, source.size());
    put_number(p, target.size());
    const std::string meta = "made by the test";
    put_number(p, meta.size());
    p.insert(p.end(), meta.begin(), meta.end());
    u64 at = 0;
    i64 source_at = 0, target_at = 0;
    const auto action = [&](u64 cmd, u64 length) { put_number(p, ((length - 1) << 2) | cmd); };
    while (at < target.size()) {
        u64 same = 0;
        while (at + same < target.size() && at + same < source.size() && target[at + same] == source[at + same]) same++;
        if (same) {
            action(0, same);
            at += same;
            continue;
        }
        u64 run = 1;
        while (at + run < target.size() && target[at + run] == target[at] && run < 64) run++;
        if (copies && run >= 4) {
            if (at == 0 || target[at - 1] != target[at]) {
                action(1, 1);
                p.push_back(target[at]);
                at++;
                run--;
            }
            action(3, run);
            const i64 to = static_cast<i64>(at - 1), by = to - target_at;
            put_number(p, (static_cast<u64>(by < 0 ? -by : by) << 1) | (by < 0 ? 1 : 0));
            target_at = to + static_cast<i64>(run);
            at += run;
            continue;
        }
        u64 differ = 0;
        while (at + differ < target.size() && (at + differ >= source.size() || target[at + differ] != source[at + differ])) differ++;
        if (copies && differ >= 8 && at + 8 <= source.size() && at >= 16 &&
            !std::memcmp(target.data() + at, source.data() + at - 16, 8)) {
            action(2, 8);
            const i64 to = static_cast<i64>(at - 16), by = to - source_at;
            put_number(p, (static_cast<u64>(by < 0 ? -by : by) << 1) | (by < 0 ? 1 : 0));
            source_at = to + 8;
            at += 8;
            continue;
        }
        action(1, differ);
        p.insert(p.end(), target.begin() + static_cast<long>(at), target.begin() + static_cast<long>(at + differ));
        at += differ;
    }
    for (u32 crc : {xbe_patch::crc32(source), xbe_patch::crc32(target)})
        for (int n = 0; n < 4; ++n) p.push_back(static_cast<u8>(crc >> (8 * n)));
    const u32 own = xbe_patch::crc32(p);
    for (int n = 0; n < 4; ++n) p.push_back(static_cast<u8>(own >> (8 * n)));
    return p;
}

void ips_and_bps() {
    check(xbe_patch::crc32(std::vector<u8>{'1', '2', '3', '4', '5', '6', '7', '8', '9'}) == 0xcbf43926u, "CRC-32 of 123456789");
    const std::vector<u8> xbe = make_xbe();
    std::vector<u8> target = xbe;
    for (u64 n = 0; n < 6; ++n) target[0x1100 + n] = static_cast<u8>(0x90);
    target[0x3010] = 0x39;
    target[0x3011] = 0x8e;
    std::fill(target.begin() + 0x1800, target.begin() + 0x1820, u8{0xcc});
    std::memcpy(target.data() + 0x1900, xbe.data() + 0x1900 - 16, 8);

    const auto ips = make_ips({{0x1100, std::vector<u8>(6, 0x90)}, {0x3010, {0x39, 0x8e}}, {0x1800, std::vector<u8>(0x20, 0xcc)},
                               {0x1900, std::vector<u8>(xbe.begin() + 0x1900 - 16, xbe.begin() + 0x1900 - 8)}});
    check(xbe_patch::kind_of(ips) == xbe_patch::kind::ips, "an IPS patch is known as one");
    const auto a = xbe_patch::apply(xbe, ips);
    check(a.ok && a.bytes == target, "IPS: records and a run make the target: " + a.error);
    const auto grown = xbe_patch::apply(xbe, make_ips({{0x5000, {1, 2, 3}}}));
    check(!grown.ok && grown.error.find("longer") != std::string::npos, "IPS: a record past the end is refused: " + grown.error);
    const auto far = xbe_patch::apply(xbe, make_ips({{0xfffff0, std::vector<u8>(0xffff, 1)}}));
    check(!far.ok && far.error.find("longer") != std::string::npos, "IPS: a record 16 MB on is refused, not grown to: " + far.error);
    const auto cut = xbe_patch::apply(xbe, make_ips({}, 0x4000));
    check(cut.ok && cut.bytes.size() == 0x4000, "IPS: the length after EOF cuts the file");
    auto short_ips = ips;
    short_ips.resize(short_ips.size() - 3);
    check(!xbe_patch::apply(xbe, short_ips).ok, "IPS: no EOF is refused");

    const auto bps = make_bps(xbe, target);
    check(xbe_patch::kind_of(bps) == xbe_patch::kind::bps, "a BPS patch is known as one");
    const auto h = xbe_patch::read_bps_header(bps);
    check(h.ok && h.source_size == xbe.size() && h.metadata == "made by the test", "BPS: the header reads");
    const auto b = xbe_patch::apply(xbe, bps);
    check(b.ok && b.bytes == target, "BPS: reads, copies and the target's run make the target: " + b.error);
    const auto plain = xbe_patch::apply(xbe, make_bps(xbe, target, false));
    check(plain.ok && plain.bytes == target, "BPS: source and patch reads alone");
    std::vector<u8> other = xbe;
    other[0x2000] ^= 1;
    const auto refused = xbe_patch::apply(other, bps);
    check(!refused.ok && refused.error.find("another release") != std::string::npos, "BPS: another release is refused: " + refused.error);
    other = xbe;
    other.push_back(0);
    check(!xbe_patch::apply(other, bps).ok, "BPS: a source of another size is refused");
    auto damaged = bps;
    damaged[damaged.size() / 2] ^= 0x40;
    const auto d = xbe_patch::apply(xbe, damaged);
    check(!d.ok && d.error.find("damaged") != std::string::npos, "BPS: a damaged patch is refused: " + d.error);
    check(!xbe_patch::apply(xbe, std::vector<u8>{'B', 'P', 'S', '1', 0x80}).ok, "BPS: a cut-short patch is refused");
    // A header declaring a target of about 2^62 bytes, for this very source, refused before anything is allocated.
    std::vector<u8> huge{'B', 'P', 'S', '1'};
    put_number(huge, xbe.size());
    put_number(huge, u64{1} << 62);
    put_number(huge, 0);
    for (u32 crc : {xbe_patch::crc32(xbe), 0u})
        for (int n = 0; n < 4; ++n) huge.push_back(static_cast<u8>(crc >> (8 * n)));
    const u32 own = xbe_patch::crc32(huge);
    for (int n = 0; n < 4; ++n) huge.push_back(static_cast<u8>(own >> (8 * n)));
    const auto big = xbe_patch::apply(xbe, huge);
    check(!big.ok && big.error.find("changes default.xbe's size") != std::string::npos,
          "BPS: a target size other than the source's is refused before allocating: " + big.error);
    check(xbe_patch::kind_of(std::vector<u8>{'n', 'o', 'p', 'e', 0, 0, 0, 0}) == xbe_patch::kind::unknown, "other files");
}

void sites() {
    const std::vector<u8> xbe = make_xbe();
    const auto l = xbe_patch::read_layout(xbe);
    check(l.ok && l.base == 0x10000 && l.title_id == 0x4d530004 && l.sections.size() == 3 && l.sections[0].name == ".text" &&
              l.sections[0].preload() && !l.sections[2].preload(),
          "the layout reads: " + l.error);

    std::vector<u8> t = xbe;
    for (u64 n = 0; n < 4; ++n) t[0x1100 + n] = 0x90;
    t[0x1106] = 0x90; // 2 bytes on: one site
    t[0x1200] = 0x90; // far: a site of its own
    t[0x3010] = 0x39; // .rdata
    t[0x0150] ^= 1; // a header byte the kernel does not act on (the debug path's address)
    t[0x0010] ^= 1; // the signature
    t[0x300 + 0x24] ^= 1; // .text's digest
    const auto p = xbe_patch::plan_sites(xbe, t);
    check(p.ok, "a patch in .text, .rdata and the header plans: " + p.error);
    check(p.sites.size() == 4, "4 sites: " + std::to_string(p.sites.size()));
    bool text = false, far = false, rdata = false, header = false;
    for (const auto &s : p.sites) {
        if (s.address == 0x11100 && s.now.size() == 7 && s.now[6] == 0x90 && s.was[4] == xbe[0x1104]) text = true;
        if (s.address == 0x11200 && s.now.size() == 1) far = true;
        if (s.address == 0x14010 && s.now == std::vector<u8>{0x39} && s.was == std::vector<u8>{xbe[0x3010]}) rdata = true;
        if (s.address == 0x10150) header = true;
    }
    check(text && far && rdata && header, "the sites' addresses and bytes");
    check(p.ignored_bytes == 2 && p.header_bytes == 1 && p.sections.size() == 2, "the signature and digest are left, one header byte");

    const auto refuse = [&](u64 at, const char *what, const char *word) {
        std::vector<u8> r = xbe;
        r[at] ^= 2;
        const auto q = xbe_patch::plan_sites(xbe, r);
        check(!q.ok && q.sites.empty() && q.error.find(word) != std::string::npos, std::string(what) + " is refused: " + q.error);
    };
    refuse(0x128, "the entry point", "image header");
    refuse(0x159, "the kernel thunk", "image header");
    refuse(0x11c, "the section count", "image header");
    refuse(0x300 + 4, "a section's address", "section table");
    refuse(0x4010, "a section the title loads later", "loads itself");
    std::vector<u8> mem = xbe;
    put32(mem, 0x124, 0);
    const auto m = xbe_patch::plan_sites(xbe, mem);
    check(!m.ok && m.wants_128mb && m.sites.empty(), "lifting the 64 MB limit alone changes nothing the game runs");
    mem[0x1100] = 0x90;
    const auto m2 = xbe_patch::plan_sites(xbe, mem);
    check(m2.ok && m2.wants_128mb && m2.sites.size() == 1 && m2.ignored_bytes == 1, "a 128 MB patch's other bytes apply");
    put32(mem, 0x124, 1 | 4);
    const auto m3 = xbe_patch::plan_sites(xbe, mem);
    check(!m3.ok && m3.error.find("init flags") != std::string::npos, "another init flag is refused: " + m3.error);
    std::vector<u8> longer = xbe;
    longer.push_back(0);
    check(!xbe_patch::plan_sites(xbe, longer).ok, "a patch that changes the size is refused");
    check(!xbe_patch::plan_sites(xbe, xbe).ok, "a patch that changes nothing is refused");
    std::vector<u8> pad = xbe;
    std::fill(pad.begin() + 0x1a00, pad.begin() + 0x1a10, u8{0xcc});
    std::vector<u8> pad_patched = pad;
    pad_patched[0x1a08] = 0x01;
    const auto padded = xbe_patch::plan_sites(pad, pad_patched);
    check(!padded.ok && padded.error.find("another release") != std::string::npos, "a change in INT3 padding is refused: " + padded.error);
    std::vector<u8> sig = xbe;
    sig[0x20] ^= 1;
    check(!xbe_patch::plan_sites(xbe, sig).ok, "a patch of the signature alone is refused");

    const auto via_ips = xbe_patch::plan_patch(xbe, make_ips({{0x1100, std::vector<u8>(4, 0x90)}}));
    check(via_ips.ok && via_ips.sites.size() == 1 && via_ips.sites[0].address == 0x11100, "an IPS patch plans");
    check(xbe_patch::name_says_widescreen("Halo 16-9.ips") && xbe_patch::name_says_widescreen("Widescreen fix.bps") &&
              xbe_patch::name_says_widescreen("game_16x9_480p.ips") && !xbe_patch::name_says_widescreen("60fps.ips"),
          "widescreen names");
}

} // namespace

int run_patches() {
    ips_and_bps();
    sites();
    return finish("patches");
}

} // namespace fatx_test
