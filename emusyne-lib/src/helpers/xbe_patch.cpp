#include "xbe_patch.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>

namespace xbe_patch {
namespace {

u32 le32(std::span<const u8> b, u64 at) {
    return u32(b[at]) | u32(b[at + 1]) << 8 | u32(b[at + 2]) << 16 | u32(b[at + 3]) << 24;
}

applied failed(std::string why) {
    applied out;
    out.error = std::move(why);
    return out;
}

// BPS's numbers: seven bits a byte, low first, the top bit ending one; each byte past the first adds the weight
// it would have had at zero, so no number has two spellings.
bool read_number(std::span<const u8> patch, u64 &at, u64 end, u64 &value) {
    value = 0;
    u64 shift = 1;
    for (;;) {
        if (at >= end || shift > (u64{1} << 56)) return false;
        const u8 x = patch[at++];
        value += (x & 0x7fu) * shift;
        if (x & 0x80u) return true;
        shift <<= 7;
        value += shift;
    }
}

std::string hex(u64 v) {
    char text[24];
    std::snprintf(text, sizeof text, "%llx", static_cast<unsigned long long>(v));
    return text;
}

// Only bytes changed in place can be written in the game's memory: a patch changing the file's size is refused, as
// soon as that is known, before any memory is set aside for a file of another size.
std::string size_change(u64 from, u64 to) {
    return "The patch changes default.xbe's size (" + std::to_string(from) + " to " + std::to_string(to) +
           " bytes). Only a patch that changes bytes in place can be put in the game's memory.";
}

std::string grows(u64 from) {
    return "The patch makes default.xbe longer than its " + std::to_string(from) +
           " bytes. Only a patch that changes bytes in place can be put in the game's memory.";
}
} // namespace

kind kind_of(std::span<const u8> patch) {
    if (patch.size() >= 8 && !std::memcmp(patch.data(), "PATCH", 5)) return kind::ips;
    if (patch.size() >= 4 + 3 + 12 && !std::memcmp(patch.data(), "BPS1", 4)) return kind::bps;
    return kind::unknown;
}

u32 crc32(std::span<const u8> bytes, u32 crc) {
    static const std::array<u32, 256> table = [] {
        std::array<u32, 256> t{};
        for (u32 n = 0; n < 256; ++n) {
            u32 c = n;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
            t[n] = c;
        }
        return t;
    }();
    crc = ~crc;
    for (u8 b : bytes) crc = table[(crc ^ b) & 0xff] ^ (crc >> 8);
    return ~crc;
}

applied apply_ips(std::span<const u8> source, std::span<const u8> patch) {
    if (kind_of(patch) != kind::ips) return failed("This is not an IPS patch (it does not start with PATCH).");
    applied out;
    out.bytes.assign(source.begin(), source.end());
    u64 at = 5;
    const auto need = [&](u64 n) { return at + n <= patch.size(); };
    for (;;) {
        if (!need(3)) return failed("The IPS patch is cut short: it has no EOF mark.");
        if (!std::memcmp(patch.data() + at, "EOF", 3)) {
            at += 3;
            if (need(3)) {
                const u64 length = u64(patch[at]) << 16 | u64(patch[at + 1]) << 8 | patch[at + 2];
                if (length < out.bytes.size()) out.bytes.resize(length);
            }
            break;
        }
        const u64 offset = u64(patch[at]) << 16 | u64(patch[at + 1]) << 8 | patch[at + 2];
        at += 3;
        if (!need(2)) return failed("The IPS patch is cut short in a record.");
        const u64 size = u64(patch[at]) << 8 | patch[at + 1];
        at += 2;
        if (size) {
            if (!need(size)) return failed("The IPS patch is cut short in a record's bytes.");
            if (offset + size > out.bytes.size()) return failed(grows(source.size()));
            std::memcpy(out.bytes.data() + offset, patch.data() + at, size);
            at += size;
        } else {
            if (!need(3)) return failed("The IPS patch is cut short in a run.");
            const u64 count = u64(patch[at]) << 8 | patch[at + 1];
            const u8 value = patch[at + 2];
            at += 3;
            if (offset + count > out.bytes.size()) return failed(grows(source.size()));
            std::memset(out.bytes.data() + offset, value, count);
        }
    }
    out.ok = true;
    return out;
}

bps_header read_bps_header(std::span<const u8> patch) {
    bps_header h;
    if (kind_of(patch) != kind::bps) return h;
    const u64 end = patch.size() - 12;
    u64 at = 4, metadata = 0;
    if (!read_number(patch, at, end, h.source_size) || !read_number(patch, at, end, h.target_size) ||
        !read_number(patch, at, end, metadata) || metadata > end - at)
        return h;
    h.metadata.assign(reinterpret_cast<const char *>(patch.data() + at), metadata);
    h.source_crc = le32(patch, end);
    h.target_crc = le32(patch, end + 4);
    h.ok = true;
    return h;
}

applied apply_bps(std::span<const u8> source, std::span<const u8> patch) {
    if (kind_of(patch) != kind::bps) return failed("This is not a BPS patch (it does not start with BPS1).");
    const u64 end = patch.size() - 12;
    if (crc32(patch.first(patch.size() - 4)) != le32(patch, patch.size() - 4))
        return failed("The BPS patch is damaged: its own checksum does not match.");
    const bps_header h = read_bps_header(patch);
    if (!h.ok) return failed("The BPS patch's header cannot be read.");
    if (h.source_size != source.size())
        return failed("The patch was made for a default.xbe of " + std::to_string(h.source_size) + " bytes; this game's has " +
                      std::to_string(source.size()) + ": it is for another release or region.");
    if (crc32(source) != h.source_crc)
        return failed("The patch was made for another release or region of this game: default.xbe's checksum differs.");
    if (h.target_size != source.size()) return failed(size_change(source.size(), h.target_size));
    u64 at = 4, skip = 0;
    (void)read_number(patch, at, end, skip);
    (void)read_number(patch, at, end, skip);
    (void)read_number(patch, at, end, skip);
    at += skip;
    applied out;
    out.bytes.resize(h.target_size);
    u64 written = 0;
    i64 source_at = 0, target_at = 0;
    while (at < end) {
        u64 action = 0;
        if (!read_number(patch, at, end, action)) return failed("The BPS patch is damaged: an action cannot be read.");
        const u64 length = (action >> 2) + 1;
        if (length > h.target_size - written) return failed("The BPS patch is damaged: it writes past its target's end.");
        switch (action & 3) {
        case 0: // the source's bytes at the same place
            if (written + length > source.size()) return failed("The BPS patch is damaged: it reads past the source's end.");
            std::memcpy(out.bytes.data() + written, source.data() + written, length);
            break;
        case 1: // bytes from the patch
            if (length > end - at) return failed("The BPS patch is damaged: its bytes are cut short.");
            std::memcpy(out.bytes.data() + written, patch.data() + at, length);
            at += length;
            break;
        case 2: case 3: { // the source's or the target's bytes from a moved place
            u64 move = 0;
            if (!read_number(patch, at, end, move)) return failed("The BPS patch is damaged: a copy cannot be read.");
            const i64 by = static_cast<i64>(move >> 1) * ((move & 1) ? -1 : 1);
            i64 &from = (action & 3) == 2 ? source_at : target_at;
            from += by;
            if ((action & 3) == 2) {
                if (from < 0 || static_cast<u64>(from) + length > source.size())
                    return failed("The BPS patch is damaged: a copy reads outside the source.");
                std::memcpy(out.bytes.data() + written, source.data() + from, length);
                from += static_cast<i64>(length);
            } else {
                for (u64 n = 0; n < length; ++n) {
                    if (from < 0 || static_cast<u64>(from) >= written + n)
                        return failed("The BPS patch is damaged: a copy reads target bytes not yet written.");
                    out.bytes[written + n] = out.bytes[static_cast<u64>(from++)];
                }
            }
            break;
        }
        }
        written += length;
    }
    if (written != h.target_size) return failed("The BPS patch is damaged: it leaves its target short.");
    if (crc32(out.bytes) != h.target_crc) return failed("The BPS patch's result does not match its checksum.");
    out.ok = true;
    return out;
}

applied apply(std::span<const u8> source, std::span<const u8> patch) {
    switch (kind_of(patch)) {
    case kind::ips: return apply_ips(source, patch);
    case kind::bps: return apply_bps(source, patch);
    default: return failed("This is neither an IPS nor a BPS patch.");
    }
}

layout read_layout(std::span<const u8> xbe) {
    layout l;
    if (xbe.size() < 0x178 || std::memcmp(xbe.data(), "XBEH", 4)) {
        l.error = "This is not an XBE (no XBEH at its start).";
        return l;
    }
    l.base = le32(xbe, 0x104);
    l.headers_size = le32(xbe, 0x108);
    const u32 certificate = le32(xbe, 0x118), count = le32(xbe, 0x11c), table = le32(xbe, 0x120);
    if (l.headers_size > xbe.size() || l.headers_size < 0x178 || count > 256 || table < l.base ||
        u64(table - l.base) + u64(count) * 0x38 > l.headers_size || certificate < l.base ||
        u64(certificate - l.base) + 12 > l.headers_size) {
        l.error = "The XBE's image header is damaged.";
        return l;
    }
    l.section_table = table - l.base;
    l.title_id = le32(xbe, certificate - l.base + 8);
    for (u32 n = 0; n < count; ++n) {
        const u64 at = l.section_table + u64(n) * 0x38;
        section s;
        s.flags = le32(xbe, at);
        s.virtual_address = le32(xbe, at + 4);
        s.virtual_size = le32(xbe, at + 8);
        s.raw_address = le32(xbe, at + 12);
        s.raw_size = le32(xbe, at + 16);
        const u32 name = le32(xbe, at + 20);
        if (name >= l.base && name - l.base < l.headers_size)
            for (u64 c = name - l.base; c < l.headers_size && xbe[c] && s.name.size() < 16; ++c)
                s.name += std::isprint(xbe[c]) ? static_cast<char>(xbe[c]) : '?';
        if (u64(s.raw_address) + s.raw_size > xbe.size()) {
            l.error = "The XBE's section " + s.name + " lies outside the file.";
            return l;
        }
        l.sections.push_back(std::move(s));
    }
    l.ok = true;
    return l;
}

plan plan_sites(std::span<const u8> xbe, std::span<const u8> patched) {
    plan p;
    if (patched.size() != xbe.size()) {
        p.error = size_change(xbe.size(), patched.size());
        return p;
    }
    const layout l = read_layout(xbe);
    if (!l.ok) {
        p.error = l.error;
        return p;
    }
    // The init flags' 64 MB limit lifted and nothing else in them changed: on a 64 MB console, as this one and a
    // retail one, the limit does nothing either way, so that change is left out and the rest applies.
    const u32 flags_before = le32(xbe, 0x124), flags_after = le32(patched, 0x124);
    const bool lifts_64mb_only = flags_before != flags_after && (flags_before ^ flags_after) == 4u && (flags_before & 4u);
    p.wants_128mb = lifts_64mb_only;
    // Where each file byte is in RAM, or why it cannot be put there: 0 the header, 1 + n section n, -1 ignored.
    enum : int { refuse_kernel = -2, ignored = -1, header = 0 };
    std::vector<std::string> names;
    const auto region_of = [&](u64 f, std::string &why) -> int {
        if (f < l.headers_size) {
            if (f >= 0x004 && f < 0x104) return ignored; // the signature
            if (f >= 0x124 && f < 0x128 && lifts_64mb_only) return ignored; // see wants_128mb
            if ((f >= 0x104 && f < 0x114) || (f >= 0x118 && f < 0x12c) || (f >= 0x158 && f < 0x15c)) {
                why = f >= 0x124 && f < 0x128 ? "init" : "kernel";
                return refuse_kernel;
            }
            if (f >= l.section_table && f < l.section_table + u64(l.sections.size()) * 0x38) {
                if ((f - l.section_table) % 0x38 >= 0x24) return ignored; // a section's digest
                why = "table";
                return refuse_kernel;
            }
            return header;
        }
        for (size_t n = 0; n < l.sections.size(); ++n) {
            const section &s = l.sections[n];
            if (f >= s.raw_address && f < u64(s.raw_address) + s.raw_size) return static_cast<int>(n) + 1;
        }
        why = "outside";
        return refuse_kernel;
    };
    const auto address_of = [&](int region, u64 f) -> u32 {
        return region == header ? static_cast<u32>(l.base + f)
                                : static_cast<u32>(l.sections[region - 1].virtual_address + (f - l.sections[region - 1].raw_address));
    };
    int run_region = 0;
    u64 run_start = 0, run_last = 0;
    bool in_run = false;
    // A change inside the INT3 (CCh) padding between a section's functions: the patch was made for another release,
    // whose code lies elsewhere. IPS carries no check of its source, so this is the one sign of it.
    bool in_padding = false;
    const auto close = [&] {
        if (!in_run) return;
        if (run_region != header && (l.sections[run_region - 1].flags & 4u)) {
            const section &sec = l.sections[run_region - 1];
            const u64 from = std::max<u64>(sec.raw_address, run_start >= 2 ? run_start - 2 : 0);
            const u64 to = std::min<u64>(u64(sec.raw_address) + sec.raw_size, run_last + 3);
            bool all = true;
            for (u64 f = from; f < to && all; ++f) all = xbe[f] == 0xcc;
            in_padding |= all;
        }
        site s;
        s.address = address_of(run_region, run_start);
        s.was.assign(xbe.begin() + static_cast<long>(run_start), xbe.begin() + static_cast<long>(run_last + 1));
        s.now.assign(patched.begin() + static_cast<long>(run_start), patched.begin() + static_cast<long>(run_last + 1));
        p.sites.push_back(std::move(s));
        in_run = false;
    };
    for (u64 f = 0; f < xbe.size(); ++f) {
        if (xbe[f] == patched[f]) continue;
        std::string why;
        const int region = region_of(f, why);
        if (region == ignored) {
            p.ignored_bytes++;
            continue;
        }
        if (region == refuse_kernel) {
            if (why == "init") {
                p.error = "The patch changes the XBE's init flags (the utility drive or the hard disk's setup), which "
                          "the kernel acts on as it loads the game: it cannot be put in memory afterwards.";
            } else if (why == "table") {
                p.error = "The patch changes the XBE's section table, which the kernel reads as it loads the game: it "
                          "cannot be put in memory afterwards.";
            } else if (why == "outside") {
                p.error = "The patch changes bytes outside the XBE's header and sections (file offset " + hex(f) +
                          "h): they are never loaded.";
            } else {
                p.error = "The patch changes the XBE's image header (file offset " + hex(f) +
                          "h: base, sizes, certificate, entry point or kernel thunk), which the kernel reads as it "
                          "loads the game: it cannot be put in memory afterwards.";
            }
            p.sites.clear();
            return p;
        }
        if (region != header && !l.sections[region - 1].preload()) {
            p.error = "The patch changes the section " + l.sections[region - 1].name +
                      ", which the game loads itself later: it would load the disc's bytes over the patch.";
            p.sites.clear();
            return p;
        }
        p.changed_bytes++;
        if (region == header) p.header_bytes++;
        else if (std::find(p.sections.begin(), p.sections.end(), l.sections[region - 1].name) == p.sections.end())
            p.sections.push_back(l.sections[region - 1].name);
        if (in_run && region == run_region && f - run_last <= 8) {
            run_last = f;
            continue;
        }
        close();
        in_run = true;
        run_region = region;
        run_start = run_last = f;
    }
    close();
    if (in_padding) {
        p.sites.clear();
        p.error = "The patch changes the padding between this game's functions (INT3 bytes), not its code: it was "
                  "made for another release or region of the game.";
        return p;
    }
    if (p.sites.empty()) {
        p.error = p.ignored_bytes ? "The patch changes nothing the game runs (only the XBE's signature, digests or 64 MB "
                                    "limit)."
                                  : "The patch changes nothing in this game's default.xbe: it is probably for another "
                                    "release or region.";
        return p;
    }
    p.ok = true;
    return p;
}

plan plan_patch(std::span<const u8> xbe, std::span<const u8> patch) {
    const applied a = apply(xbe, patch);
    if (!a.ok) {
        plan p;
        p.error = a.error;
        return p;
    }
    return plan_sites(xbe, a.bytes);
}

bool name_says_widescreen(std::string_view file_name) {
    std::string lower;
    for (char c : file_name) lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (const char *mark : {"16-9", "16x9", "16_9", "16:9", "16.9", "16 9", "widescreen", "wide screen"})
        if (lower.find(mark) != std::string::npos) return true;
    return false;
}

} // namespace xbe_patch
