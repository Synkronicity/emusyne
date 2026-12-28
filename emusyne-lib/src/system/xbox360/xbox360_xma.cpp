// The XMA decoder's contexts (xbox360_xma.h).
#include "xbox360_xma.h"
#include "helpers/ram_write_log.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"

namespace XBOX360 {
namespace {

constexpr u32 PACKET_BITS = xma_decoder::PACKET_BYTES * 8;
constexpr u32 HEADER_BITS = 32;
// The frame length that marks the end of a stream's frames.
constexpr u32 FINAL_FRAME = 0x7FFF;

u32 be32(const u8 *p) { return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3]; }
void put_be32(u8 *p, u32 v) {
    p[0] = static_cast<u8>(v >> 24);
    p[1] = static_cast<u8>(v >> 16);
    p[2] = static_cast<u8>(v >> 8);
    p[3] = static_cast<u8>(v);
}
u32 field(u32 w, u32 at, u32 bits) { return (w >> at) & ((1u << bits) - 1); }
void set_field(u32 &w, u32 at, u32 bits, u32 v) {
    const u32 mask = ((1u << bits) - 1) << at;
    w = (w & ~mask) | ((v << at) & mask);
}

// An input buffer: its packets in RAM.
struct input {
    const u8 *data;
    u32 packets;
    u32 bit(u64 pos) const { return (data[pos >> 3] >> (7 - (pos & 7))) & 1; }
    // n bits (1-25) from bit pos, which with them lie inside the buffer.
    u32 bits(u64 pos, u32 n) const {
        const u64 byte = pos >> 3, size = u64(packets) * xma_decoder::PACKET_BYTES;
        u32 w = 0;
        for (u32 i = 0; i < 4; ++i) w = (w << 8) | (byte + i < size ? data[byte + i] : 0);
        return (w << (pos & 7)) >> (32 - n);
    }
    // Where the packet's first frame begins (bits into the buffer), or ~0 where none begins in it.
    u32 first_frame(u32 packet) const {
        const u8 *h = data + u64(packet) * xma_decoder::PACKET_BYTES;
        const u32 offset = ((h[0] & 3u) << 13) | (u32(h[1]) << 5) | (h[2] >> 3);
        if (offset >= PACKET_BITS - HEADER_BITS) return ~0u;
        return packet * PACKET_BITS + HEADER_BITS + offset;
    }
    // The bits at the start of the packet's data that finish a frame begun in an earlier packet.
    u32 continued(u32 packet) const {
        const u8 *h = data + u64(packet) * xma_decoder::PACKET_BYTES;
        return ((h[0] & 3u) << 13) | (u32(h[1]) << 5) | (h[2] >> 3);
    }
    u32 bits15(u64 pos) const {
        u32 v = 0;
        for (u32 i = 0; i < 15; ++i) v = (v << 1) | bit(pos + i);
        return v;
    }
    // This stream's packet after `packet`: past the other streams' the header says to skip.
    u32 next_packet(u32 packet) const { return packet + 1 + data[u64(packet) * xma_decoder::PACKET_BYTES + 3]; }
};

// Bits gathered from a buffer's packets: across a packet's end to this stream's next packet,
// past its header. False where the buffer ends first.
struct gatherer {
    const input &in;
    u64 pos;
    u32 packet;
    bool gather(u8 *dst, u32 &dst_bit, u32 n) {
        while (n) {
            const u64 end = u64(packet + 1) * PACKET_BITS;
            if (pos >= end) {
                packet = in.next_packet(packet);
                if (packet >= in.packets) return false;
                pos = u64(packet) * PACKET_BITS + HEADER_BITS;
                continue;
            }
            const u32 take = static_cast<u32>(std::min<u64>(n, end - pos));
            // 25 bits at a time, ORed in: `dst` starts zeroed, and its 4 bytes past the frame's
            // last are there to spare.
            for (u32 done = 0; done < take;) {
                const u32 k = std::min(take - done, 25u);
                const u32 v = in.bits(pos + done, k) << (32 - k) >> (dst_bit & 7);
                u8 *d = dst + (dst_bit >> 3);
                d[0] |= static_cast<u8>(v >> 24);
                d[1] |= static_cast<u8>(v >> 16);
                d[2] |= static_cast<u8>(v >> 8);
                d[3] |= static_cast<u8>(v);
                dst_bit += k;
                done += k;
            }
            pos += take;
            n -= take;
        }
        return true;
    }
};

const u32 RATES[4] = {24000, 32000, 44100, 48000};

} // namespace

void xma_decoder::reset() {
    running = {};
    pending = {};
    left = left_to_job = left_to_cpu = 0;
    for (auto &c : contexts) c.reset();
    frames = broken = subframes = hits = 0;
    trace = std::getenv("XBOX360_XMA_TRACE") != nullptr;
    trace_from = trace ? static_cast<u64>(std::strtod(std::getenv("XBOX360_XMA_TRACE"), nullptr) * 3.2e9) : 0;
    if (trace_from <= 3'200'000'000ull) trace_from = 0;
    dump_dir = std::getenv("XBOX360_XMA_DUMP");
    cache_trace = std::getenv("XBOX360_XMA_CACHE_TRACE") != nullptr;
    // The decoded frames are kept across resets: they are keyed by content, not by place.
    if (!frame_cache) {
        size_t limit = size_t{128} << 20;
        if (const char *mb = std::getenv("XBOX360_XMA_CACHE_MB")) limit = size_t{std::strtoull(mb, nullptr, 10)} << 20;
        frame_cache = std::make_unique<::XMA::cache>(limit);
    }
    cache_printed = 0;
}

void xma_decoder::kick(u32 word, u32 bits) {
    running[word] |= bits;
    if (tracing())
        for (u32 i = 0; i < 32; ++i)
            if (bits >> i & 1) std::fprintf(stderr, "[xma] context %u kicked\n", word * 32 + i);
}

void xma_decoder::stop(u32 word, u32 bits, bool clear, u8 *ram, u64 ram_size, u32 context_array) {
    running[word] &= ~bits;
    for (u32 i = 0; i < 32; ++i) {
        if (!(bits >> i & 1)) continue;
        const u32 index = word * 32 + i;
        if (tracing()) std::fprintf(stderr, "[xma] context %u %s\n", index, clear ? "cleared" : "locked");
        // The decoder's own state (the overlap, subframes not yet written) is kept: the dashboard
        // clears its context between frames and its sound carries on (xma_tests).
        if (!clear || index >= CONTEXTS) continue;
        // A clear leaves the context's words as the guest wrote them (the decoder's own state kept, as
        // above). The kernel's own enable (17559: 0x80132400) clears a context (+0x280) and kicks it
        // (+0x140) in one call, after the guest has written its buffers and offsets into it: Dead Space
        // 2's audio thread writes the context with input buffer 1 valid and calls it. A clear that
        // marked the inputs not valid (6ab1a9de3, as Xenia's notes) left the decoder no input, and the
        // thread locked, wrote, cleared and kicked its two contexts 1.3 million times while the picture
        // stopped at its title; one that zeroed the output ring's offsets (2fbb81be2) chopped its menu's
        // sound into 100 ms pieces with 50 ms of silence between (127 of 400 50 ms windows silent;
        // none with the words left). Tomb Raider's level-load hang that 6ab1a9de3 answered had its own
        // cause (71c77817f, the drain rule); Just Cause 2's cutscene dialogue moves on with the words left.
        // XBOX360_XMA_CLEAR (a bisecting aid): "none" (the default), "offsets" (the output ring's
        // offsets zeroed), "output" (and the output buffer not valid), "all" (the inputs too).
        static const int clear_words = [] {
            const char *v = test_env("XBOX360_XMA_CLEAR");
            return !v || !std::strcmp(v, "none") ? 0 : !std::strcmp(v, "all") ? 2 : !std::strcmp(v, "output") ? 1 : !std::strcmp(v, "offsets") ? 3 : 0;
        }();
        if (!clear_words) continue;
        const u64 at = u64(context_array) + u64(index) * CONTEXT_BYTES;
        if (!ram || !context_array || at + CONTEXT_BYTES > ram_size) continue;
        settle(at, CONTEXT_BYTES);
        u8 *p = ram + at;
        u32 w0 = be32(p), w1 = be32(p + 4), w9 = be32(p + 36);
        if (clear_words == 2) set_field(w0, 20, 2, 0); // input buffers 0 and 1 not valid
        set_field(w0, 27, 5, 0);  // the output ring's write offset
        if (clear_words != 3) set_field(w1, 31, 1, 0); // the output buffer not valid
        set_field(w9, 0, 5, 0);   // its read offset
        put_be32(p, w0);
        put_be32(p + 4, w1);
        put_be32(p + 36, w9);
        jsm::g_ram_write_log.note(p, CONTEXT_BYTES); // the emulator's store: the log's protection misses it
    }
}

void xma_decoder::service(u8 *ram, u64 ram_size, u32 context_array, u64 at_time) {
    now = at_time;
    pending = {}; // (all of them running: served here)
    service_those(running, false, ram, ram_size, context_array);
}

void xma_decoder::serve_kicked(u32 word, u32 bits, u8 *ram, u64 ram_size, u32 context_array, u64 at_time) {
    now = at_time;
    std::array<u32, 10> which{};
    which[word] = running[word] & bits;
    if (which[word]) service_those(which, true, ram, ram_size, context_array);
}

bool xma_decoder::decodes(u32 index, const u8 *ram, u64 ram_size, u32 context_array) const {
    const u64 at = u64(context_array) + u64(index) * CONTEXT_BYTES;
    if (index >= CONTEXTS || at + CONTEXT_BYTES > ram_size) return false;
    const u32 w0 = be32(ram + at), w1 = be32(ram + at + 4), w9 = be32(ram + at + 36), blocks = field(w0, 22, 5);
    if (!field(w1, 31, 1) || !blocks || !(field(w0, 20, 1) || field(w0, 21, 1))) return false;
    u32 room = (field(w9, 0, 5) % blocks + blocks - field(w0, 27, 5) % blocks) % blocks;
    if (!room) room = blocks;
    return room / (field(w1, 29, 1) + 1) > (contexts[index] ? contexts[index]->pending : 0);
}

bool xma_decoder::leave_kicked(u32 word, u32 bits, u8 *ram, u64 ram_size, u32 context_array, u64 at_time) {
    u32 later = 0;
    for (u32 b = bits & running[word]; b; b &= b - 1) {
        const u32 bit = static_cast<u32>(__builtin_ctz(b));
        if (decodes(word * 32 + bit, ram, ram_size, context_array)) later |= 1u << bit;
    }
    pending[word] = (pending[word] & ~bits) | later;
    if (const u32 at_once = bits & ~later) serve_kicked(word, at_once, ram, ram_size, context_array, at_time);
    left += static_cast<u32>(__builtin_popcount(later));
    return later != 0;
}

bool xma_decoder::serve_next(u8 *ram, u64 ram_size, u32 context_array, u64 at_time) {
    for (u32 word = 0; word < pending.size(); ++word) {
        if (!pending[word]) continue;
        const u32 bit = pending[word] & -pending[word];
        pending[word] &= ~bit;
        ++left_to_job;
        serve_kicked(word, bit, ram, ram_size, context_array, at_time);
        return true;
    }
    return false;
}

void xma_decoder::serve_pending(u32 word, u32 bits, u8 *ram, u64 ram_size, u32 context_array, u64 at_time) {
    const u32 owed = pending[word] & bits;
    if (!owed) return;
    pending[word] &= ~owed;
    left_to_cpu += static_cast<u32>(__builtin_popcount(owed));
    serve_kicked(word, owed, ram, ram_size, context_array, at_time);
}

// `alone`: on this thread, none of the machine's workers asked (the caller holds the machine's lock).
void xma_decoder::service_those(const std::array<u32, 10> &which, bool alone, u8 *ram, u64 ram_size, u32 context_array) {
    // The running contexts in order, their words read.
    struct job {
        u32 index;
        u64 at;
        u32 w[16], before[16];
    };
    std::vector<job> jobs;
    for (u32 word = 0; word < which.size(); ++word) {
        for (u32 bits = which[word]; bits; bits &= bits - 1) {
            const u32 index = word * 32 + static_cast<u32>(__builtin_ctz(bits));
            const u64 at = u64(context_array) + u64(index) * CONTEXT_BYTES;
            if (at + CONTEXT_BYTES > ram_size) {
                report_unmodelled("xbox360 XMA decoder", "a running context outside RAM: not served", at);
                continue;
            }
            job &j = jobs.emplace_back();
            j.index = index;
            j.at = at;
            settle(at, CONTEXT_BYTES);
            for (u32 i = 0; i < 16; ++i) j.w[i] = be32(ram + at + 4 * i);
            std::memcpy(j.before, j.w, sizeof j.w);
            if (!contexts[index]) contexts[index] = std::make_unique<context>();
        }
    }
    // Each served on its own, reading RAM as it was before any of them (their writes held), on
    // the workers where several run: the same bytes in any order. Traced or dumping: in order.
    auto serve_one = [&](job &j) { serve(j.index, j.w, ram, ram_size); };
    if (run_jobs && !alone && jobs.size() > 1 && !tracing() && !dump_dir) {
        std::vector<std::function<void()>> work;
        const size_t groups = std::min<size_t>(jobs.size(), 12);
        for (size_t g = 0; g < groups; ++g)
            work.push_back([&, g] {
                for (size_t k = g; k < jobs.size(); k += groups) serve_one(jobs[k]);
            });
        run_jobs(std::move(work));
    } else {
        for (job &j : jobs) serve_one(j);
    }
    // Their writes, in context order: the output rings, then the contexts' words.
    for (job &j : jobs) {
        context &c = *contexts[j.index];
        for (const staged_block &b : c.staged) {
            settle(b.address, sizeof b.bytes);
            std::memcpy(ram + b.address, b.bytes, sizeof b.bytes);
            jsm::g_ram_write_log.note(ram + b.address, sizeof b.bytes); // the emulator's store: the log's protection misses it
        }
        c.staged.clear();
        frames += c.frames;
        broken += c.broken;
        subframes += c.subframes;
        hits += c.hits;
        c.frames = c.broken = c.subframes = c.hits = 0;
        // Where the decoder left the stream, to know it again next time.
        c.left = true;
        c.left_offset = field(j.w[2], 0, 26);
        c.left_current = field(j.w[4], 31, 1);
        for (u32 i = 0; i < 16; ++i)
            if (j.w[i] != j.before[i]) put_be32(ram + j.at + 4 * i, j.w[i]);
    }
    if (cache_trace && frame_cache && now - cache_printed >= 3'200'000'000ull) {
        cache_printed = now;
        const ::XMA::cache::counts k = frame_cache->stats();
        std::fprintf(stderr,
                     "[xma cache] %llu: lookups %llu, hits %llu, misses %llu, inserts %llu, evictions %llu, %llu entries, %llu KB of %llu\n",
                     static_cast<unsigned long long>(now), static_cast<unsigned long long>(k.lookups),
                     static_cast<unsigned long long>(k.hits), static_cast<unsigned long long>(k.misses),
                     static_cast<unsigned long long>(k.inserts), static_cast<unsigned long long>(k.evictions),
                     static_cast<unsigned long long>(k.entries), static_cast<unsigned long long>(k.bytes >> 10),
                     static_cast<unsigned long long>(frame_cache->limit >> 10));
    }
}

void xma_decoder::serve(u32 index, u32 w[16], u8 *ram, u64 ram_size) {
    context &c = *contexts[index];
    const u32 rate = RATES[field(w[1], 27, 2)], channels = field(w[1], 29, 1) + 1;
    if (!c.configured || c.rate != rate || c.channels != channels) {
        c.stream.reset(rate, channels);
        c.rate = rate;
        c.channels = channels;
        c.configured = true;
        c.pending = 0;
        c.left = false;
        c.state_id = ::XMA::CLEAR_STATE;
        c.deferred.reset();
    }
    // The stream picks up where the decoder left it, or starts again: the guest moved the read
    // offset or the current buffer (a new sound, a seek), so the overlap and any subframes not
    // yet written are dropped. (The hardware keeps this state in the context's work buffer; a
    // lock keeps it.) Only where there is input to start again from: at a stream's end an XMA
    // library tidies its copy of the context (Deus Ex's, under its lock: the input addresses and
    // the current buffer cleared once neither buffer is valid) and writes it back, and the last
    // subframes, decoded and not yet written, had been dropped with it; its reader then waited for
    // ever for the samples it was owed (Deus Ex at ~frame 6,650, and in the owner's GUI).
    if (c.left && (field(w[0], 20, 1) || field(w[0], 21, 1)) &&
        (field(w[2], 0, 26) != c.left_offset || field(w[4], 31, 1) != c.left_current)) {
        c.stream.clear();
        c.state_id = ::XMA::CLEAR_STATE;
        c.deferred.reset();
        c.pending = 0;
    }
    if (tracing()) {
        u64 h = 0;
        for (u32 i = 0; i < 10; ++i) h = h * 1000003 + w[i];
        if (h != c.traced) {
            c.traced = h;
            std::fprintf(stderr, "[xma] %llu context %u:", static_cast<unsigned long long>(now), index);
            for (u32 i = 0; i < 10; ++i) std::fprintf(stderr, " %08x", w[i]);
            std::fprintf(stderr, "\n");
        }
    }
    if (field(w[9], 30, 2)) report_unmodelled("xbox360 XMA decoder", "a context to stop or interrupt when done: not modelled");
    if (field(w[1], 12, 8) || field(w[1], 24, 3))
        report_unmodelled("xbox360 XMA decoder", "loop or skip subframes set: whole frames decoded and written");
    // A service that finds no input and nothing left to write: the output buffer let go (no longer
    // valid), which tells the guest the stream has drained (as Xenia's notes have the decoder do at
    // a pass's start, documentation only). The pass that uses the input up keeps it valid where the
    // ring has room, so the guest reads the last samples first. Just Cause 2's voices wait for this
    // at a stream's end: with the buffer kept valid, its first cutscene stopped at full speed.
    // Only once the guest has read the ring (write and read offsets equal): an XMA library reads a
    // ring not valid as full, all its blocks, and Tomb Raider's (0x82246188) then took a drained
    // stream's last block for 31, its count of samples went wrong and it waited for ever (its
    // hardware context: write 0, read 30, not valid; its own copy: empty), at random, about one run in
    // five, at the opening's logos or its storm.
    if (field(w[1], 31, 1) && !c.pending && !field(w[0], 20, 1) && !field(w[0], 21, 1)) {
        const u32 blocks = field(w[0], 22, 5);
        if (!blocks || field(w[0], 27, 5) % blocks == field(w[9], 0, 5) % blocks) set_field(w[1], 31, 1, 0);
        return;
    }
    // At most a few frames a service: a ring holds at most 31 blocks, under four stereo frames.
    for (u32 guard = 0; guard < 64; ++guard) {
        if (!field(w[1], 31, 1)) return; // no output buffer
        const u32 blocks = field(w[0], 22, 5);
        if (!blocks) {
            report_unmodelled("xbox360 XMA decoder", "an output ring of no blocks: nothing written");
            return;
        }
        if (!c.pending) {
            if (!next_frame(index, c, w, ram, ram_size)) return;
            continue;
        }
        // A subframe out: 128 samples a channel, a 256-byte block a channel.
        const u32 write = field(w[0], 27, 5) % blocks, read = field(w[9], 0, 5) % blocks;
        u32 room = (read + blocks - write) % blocks;
        if (!room) room = blocks; // valid, and the offsets equal: empty
        if (room < channels) return;
        const u64 out = w[7];
        if (out + u64(blocks) * 256 > ram_size) {
            report_unmodelled("xbox360 XMA decoder", "an output ring outside RAM: nothing written", out);
            return;
        }
        const u8 *from = c.pcm + c.next_subframe * ::XMA::SUBFRAME_SAMPLES * 2 * channels;
        for (u32 b = 0; b < channels; ++b) {
            staged_block &sb = c.staged.emplace_back();
            sb.address = out + u64((write + b) % blocks) * 256;
            std::memcpy(sb.bytes, from + b * 256, 256);
        }
        const u32 written = (write + channels) % blocks;
        set_field(w[0], 27, 5, written);
        ++c.subframes;
        ++c.next_subframe;
        --c.pending;
        // The ring full: the output buffer no longer valid until the guest says so again.
        if (written == read) set_field(w[1], 31, 1, 0);
    }
}

bool xma_decoder::next_frame(u32 index, context &c, u32 w[16], u8 *ram, u64 ram_size) {
    for (u32 guard = 0; guard < 8; ++guard) {
        u32 current = field(w[4], 31, 1);
        if (!field(w[0], 20 + current, 1)) {
            if (!field(w[0], 20 + (current ^ 1), 1)) return false; // no input
            current ^= 1;
            set_field(w[4], 31, 1, current);
            set_field(w[2], 0, 26, 0);
        }
        const u32 packets = current ? field(w[1], 0, 12) : field(w[0], 0, 12);
        const u64 address = current ? w[6] : w[5];
        auto done_with_buffer = [&] {
            set_field(w[0], 20 + current, 1, 0);
            set_field(w[4], 31, 1, current ^ 1);
            set_field(w[2], 0, 26, 0);
        };
        if (!packets || address + u64(packets) * PACKET_BYTES > ram_size) {
            report_unmodelled("xbox360 XMA decoder", "an input buffer empty or outside RAM: passed over", address);
            done_with_buffer();
            continue;
        }
        settle(address, u64(packets) * PACKET_BYTES);
        const input in{ram + address, packets};
        if (dump_dir && c.dumped_address != address) {
            c.dumped_address = static_cast<u32>(address);
            char path[512];
            std::snprintf(path, sizeof path, "%s/ctx%03u_%08x_%u_%u.xma", dump_dir, index, static_cast<u32>(address), c.rate,
                          c.channels);
            if (FILE *f = std::fopen(path, "wb")) {
                std::fwrite(in.data, 1, u64(packets) * PACKET_BYTES, f);
                std::fclose(f);
            }
        }
        // The read offset: a frame's first bit; on a packet's start (where no frame can begin),
        // the first frame of that packet or of this stream's next packet with one. The same on the first bit
        // after its header: a frame begins there only where the header says so. Just Cause 2's library starts
        // a voice at bit 32 of a packet whose header has its first frame at bit 157, after the end of one of the
        // packet before, and that end was taken for two or three frames, each broken: silence, then a jump.
        u64 start = field(w[2], 0, 26);
        if (start % PACKET_BITS == 0 || start % PACKET_BITS == 32) {
            u32 packet = static_cast<u32>(start / PACKET_BITS);
            while (packet < packets && in.first_frame(packet) == ~0u) packet = in.next_packet(packet);
            if (packet >= packets) {
                done_with_buffer();
                continue;
            }
            start = in.first_frame(packet);
        }
        if (start >= u64(packets) * PACKET_BITS) {
            done_with_buffer();
            continue;
        }
        // The frame's bits gathered: its length first.
        u8 bits[4100]{};
        u32 got = 0;
        gatherer g{in, start, static_cast<u32>(start / PACKET_BITS)};
        if (!g.gather(bits, got, 15)) {
            done_with_buffer();
            continue;
        }
        const u32 length = (u32(bits[0]) << 7) | (bits[1] >> 1);
        if (length == FINAL_FRAME) {
            done_with_buffer();
            continue;
        }
        if (!length) {
            // Nothing more in this packet: zeros, which Just Cause 2's library gives a voice at times (120 buffers of one
            // packet each in one opening; the disc's English and French speech files hold no such packet).
            report_unmodelled("xbox360 XMA decoder", "a packet's zeros where a frame would begin: the buffer passed over");
            done_with_buffer();
            continue;
        }
        if (length < 16 || !g.gather(bits, got, length - 15)) {
            report_unmodelled("xbox360 XMA decoder", "a frame shorter than its header or past its buffer: the buffer passed over");
            ++c.broken;
            done_with_buffer();
            continue;
        }
        // Its last bit: whether another frame follows in this packet.
        bool more = (bits[(length - 1) >> 3] >> (7 - ((length - 1) & 7))) & 1;
        const u32 bytes = ::XMA::FRAME_SAMPLES * 2 * c.channels;
        // Decoded before from the same state: the same samples and state, kept (xma_cache.h).
        // The test's planted fault keys by place instead of content.
        ::XMA::key128 key{};
        std::shared_ptr<const ::XMA::cache::entry> kept;
        if (frame_cache) {
            if (planted_stale_key) {
                const u64 place[3] = {address, start, u64(c.rate) << 8 | c.channels};
                key = ::XMA::frame_key(reinterpret_cast<const u8 *>(place), 8 * sizeof place, c.rate, c.channels, c.state_id);
            } else {
                key = ::XMA::frame_key(bits, length, c.rate, c.channels, c.state_id);
            }
            kept = frame_cache->find(key);
        }
        if (kept) {
            std::memcpy(c.pcm, kept->samples.data(), bytes);
            c.state_id = kept->state_id;
            c.deferred = kept; // loaded into the decoder only if a later frame must be decoded
            ++c.frames;
            ++c.hits;
        } else {
            if (c.deferred) {
                c.stream.load(c.deferred->state);
                c.deferred.reset();
            }
            float pcm[2][::XMA::FRAME_SAMPLES];
            u32 decoded_length;
            char why[160];
            const bool ok = c.stream.decode(bits, 0, length, pcm, decoded_length, more, why, sizeof why);
            if (ok) {
                ++c.frames;
            } else {
                ++c.broken;
                report_unmodelled("xbox360 XMA decoder", "a broken frame: a frame of silence written");
                if (tracing()) std::fprintf(stderr, "[xma] context %u: frame at bit %llu broken: %s\n", index,
                                        static_cast<unsigned long long>(start), why);
                more = (bits[(length - 1) >> 3] >> (7 - ((length - 1) & 7))) & 1;
            }
            // To 16-bit big-endian, interleaved, clamped (rounded to the nearest: inferred).
            for (u32 i = 0; i < ::XMA::FRAME_SAMPLES; ++i)
                for (u32 ch = 0; ch < c.channels; ++ch) {
                    const float v = std::fmax(-1.0f, std::fmin(1.0f, pcm[ch][i])) * 32767.0f;
                    const i32 s = static_cast<i32>(std::lrintf(v));
                    u8 *p = c.pcm + (i * c.channels + ch) * 2;
                    p[0] = static_cast<u8>(s >> 8);
                    p[1] = static_cast<u8>(s);
                }
            if (!ok) {
                c.state_id = ::XMA::CLEAR_STATE; // the decoder cleared itself
            } else if (frame_cache) {
                auto e = std::make_shared<::XMA::cache::entry>();
                e->samples.assign(c.pcm, c.pcm + bytes);
                c.stream.save(e->state);
                e->state_id = ::XMA::state_key(e->state);
                c.state_id = e->state_id;
                frame_cache->insert(key, std::move(e));
            }
        }
        c.pending = 4;
        c.next_subframe = 0;
        if (tracing())
            std::fprintf(stderr, "[xma] %llu context %u: frame at bit %llu, %u bits, more %d\n", static_cast<unsigned long long>(now), index,
                         static_cast<unsigned long long>(start), length, more);
        // The next frame. One that ran on into a later packet is followed by that packet's first
        // (its last bit says nothing then). One that ended in its own packet is followed by
        // another there when its last bit says so and that one's length fits; otherwise the bits
        // left here begin a frame that runs on into this stream's next packet, whose header says
        // how many of its bits finish it, and where none do what is left is padding and the next
        // frame is that packet's first. (As libavcodec's wmaprodec.c reads XMA: documentation.)
        u64 next;
        const u64 end = u64(g.packet + 1) * PACKET_BITS, left = g.pos < end ? end - g.pos : 0;
        const u32 length_here = left > 15 ? in.bits15(g.pos) : 0;
        auto first_from = [&](u32 packet) {
            while (packet < packets && in.first_frame(packet) == ~0u) packet = in.next_packet(packet);
            return packet < packets ? u64(in.first_frame(packet)) : ~0ull;
        };
        if (g.packet != start / PACKET_BITS) {
            next = first_from(g.packet);
        } else if (more && length_here && length_here <= left) {
            next = g.pos;
        } else {
            const u32 packet = in.next_packet(g.packet);
            if (packet >= packets) next = ~0ull;
            else if (left && in.continued(packet)) next = g.pos;
            else next = first_from(packet);
        }
        // A loop: after the frame at its end, back to its start.
        const u32 loops = field(w[0], 12, 8);
        if (loops && start >= field(w[4], 0, 26) && field(w[3], 0, 26) < field(w[4], 0, 26)) {
            next = field(w[3], 0, 26);
            if (loops != 255) set_field(w[0], 12, 8, loops - 1);
        }
        if (next == ~0ull) done_with_buffer();
        else set_field(w[2], 0, 26, static_cast<u32>(next));
        return true;
    }
    return false;
}

} // namespace XBOX360
