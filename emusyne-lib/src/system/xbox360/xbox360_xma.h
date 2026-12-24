#pragma once
// The XMA decoder's contexts (PCI 1:0.0): 320 of them, 64 bytes each in RAM at the address the
// kernel writes to BAR0 +0x0. A kick (+0x140, ten words, a bit a context) sets one running, a
// lock (+0x240) or clear (+0x280) stops it. While one runs and its output buffer is valid, the
// decoder takes XMA frames from its input buffers and writes 16-bit big-endian samples to its
// output ring, a subframe (128 samples a channel) at a time, as room appears.
//
// A context, in big-endian words (field names from Xenia's xma_context.h and the XMA2 notes in
// Microsoft's xma2defs.h, documentation only; bit 0 the least significant):
//   0: input buffer 0's packets (0-11), loops left (12-19, 255 for ever), input buffers 0 and 1
//      valid (20, 21), the output ring's 256-byte blocks (22-26), its write offset in blocks (27-31)
//   1: input buffer 1's packets (0-11), loop subframes (12-19), subframes to decode (20-23) and to
//      skip (24-26), the sample rate (27-28: 24, 32, 44.1, 48 kHz), stereo (29), output valid (31)
//   2: the input read offset in bits, into the current input buffer (0-25)
//   3: the loop's start (0-25), 4: its end (0-25), bits in the current buffer; 4 bit 31 the
//      current input buffer
//   5, 6: input buffers 0 and 1, 7: the output ring, 8: a work buffer (physical addresses)
//   9: the output ring's read offset in blocks (0-4); stop when done (30), interrupt when done (31)
// An input buffer is whole 2048-byte packets: a 32-bit header (frames that begin in it, bits 26-31;
// where the first frame begins, past the header, 11-25; the packets of other streams to skip to
// reach this stream's next, 0-7), then frames, which may run on into this stream's next packet.
//
// How the hardware times its work is not known: here a context is served as it is kicked, then with every other running one
// each millisecond of machine time, between slices, so the CPU never sees one mid-decode. (The millisecond's alone, until
// 2026-12-16: Rise of the Tomb Raider's render thread locks, looks at and kicks a stream until its samples are there, 36,000
// times a second on its ridge, up to 40 ms at a time with the rest of the game waiting for it.) The decoder's
// own state (each stream's overlap, a frame's samples not yet written) is kept here, not in the
// context's work buffer as the hardware may.
#include <array>
#include <cstddef>
#include <functional>
#include <memory>
#include <vector>

#include "component/audio/xma/xma_cache.h"
#include "component/audio/xma/xma_frame.h"
#include "helpers/int.h"

namespace XBOX360 {

struct xma_decoder {
    static constexpr u32 CONTEXTS = 320, CONTEXT_BYTES = 64, PACKET_BYTES = 2048;

    // The contexts kicked and not stopped since, a bit each.
    std::array<u32, 10> running{};
    void kick(u32 word, u32 bits);
    // A lock or a clear: the contexts stop, their decoding kept (xbox360_xma.cpp, serve; the
    // dashboard clears its context between frames). A clear (`ram` and the context array given) also
    // lets go of their buffers in the context itself: input buffers 0 and 1 and the output buffer no
    // longer valid, the output ring's write and read offsets 0 (Xenia's notes, documentation:
    // XmaContext::Clear).
    void stop(u32 word, u32 bits, bool clear, u8 *ram = nullptr, u64 ram_size = 0, u32 context_array = 0);

    // Every running context served: as many frames decoded and subframes written as its input and
    // its output ring's room allow. `ram` is physical memory (guest byte order). The contexts are
    // served apart, each reading RAM as it was before the service, on `run_jobs` where there are
    // several; their writes then land in context order, so the bytes never depend on threads.
    void service(u8 *ram, u64 ram_size, u32 context_array, u64 now = 0);
    // Those a kick has just started (`bits` of `word`), served there and then, on the thread that kicked them: as many
    // frames as their rings have room for, as at any service.
    void serve_kicked(u32 word, u32 bits, u8 *ram, u64 ram_size, u32 context_array, u64 now);
    // Or left for a job beside the CPU, as the hardware's decoding is: a kick's contexts pending (true where one of them has a
    // frame to decode; the others are served at once, there is next to nothing to do), each served by whoever comes first, the
    // job (serve_next, one at a time: false when none is left), the millisecond's service, or a lock or clear of it (stop's
    // caller: serve_pending), so the CPU never holds a context whose kick is still owed.
    bool leave_kicked(u32 word, u32 bits, u8 *ram, u64 ram_size, u32 context_array, u64 now);
    bool serve_next(u8 *ram, u64 ram_size, u32 context_array, u64 now);
    void serve_pending(u32 word, u32 bits, u8 *ram, u64 ram_size, u32 context_array, u64 now);
    std::array<u32, 10> pending{};
    u64 left{}, left_to_job{}, left_to_cpu{}; // kicks left pending; contexts of theirs the job served, and a lock or clear did
    // Hands jobs to the machine's workers and returns when all are done (core::run_shared);
    // unset, the contexts are served on the calling thread.
    std::function<void(std::vector<std::function<void()>> &&)> run_jobs;
    // Before it reads or writes RAM from `physical` (`bytes`): the machine puts bytes the GPU holds
    // newer there into RAM first (resolves kept on the GPU, core::settle_kept). Unset: nothing.
    void (*settle_ram)(void *context, u32 physical, u32 bytes){};
    void *settle_context{};
    void settle(u64 physical, u64 bytes) const {
        if (settle_ram) settle_ram(settle_context, static_cast<u32>(physical), static_cast<u32>(bytes));
    }
    void reset();

    // XBOX360_XMA_TRACE: kicks, stops, frames and their troubles; XBOX360_XMA_DUMP=dir: each input
    // buffer as first decoded from, as dir/ctxNNN_ADDRESS_RATE_CHANNELS.xma (raw packets).
    bool trace{};
    // XBOX360_XMA_TRACE=seconds: traced from that much machine time on (1 or empty: from the start).
    u64 trace_from{};
    [[nodiscard]] bool tracing() const { return trace && now >= trace_from; }
    const char *dump_dir{};
    u64 frames{}, broken{}, subframes{}, hits{};

    // Frames decoded before (xma_cache.h): up to XBOX360_XMA_CACHE_MB megabytes (128), kept
    // across resets. XBOX360_XMA_CACHE_TRACE prints its counts each second of machine time.
    std::unique_ptr<::XMA::cache> frame_cache;
    bool cache_trace{};
    u64 cache_printed{};
    // The test's planted fault (xma_tests.cpp): frames keyed by where they lie, not by their bits,
    // which serves old samples when a buffer is rewritten in place. Never set otherwise.
    bool planted_stale_key{};
    // The machine time of the service under way (for the trace).
    u64 now{};

    struct staged_block {
        u64 address;
        u8 bytes[256];
    };
    struct context {
        ::XMA::stream stream;
        u32 rate{}, channels{};
        bool configured{};
        // The decoded frame's samples (big-endian, interleaved), and the subframes still to write.
        u8 pcm[::XMA::FRAME_SAMPLES * 2 * 2]{};
        u32 pending{}, next_subframe{};
        // Where the decoder left the read offset and current buffer, to tell a stream carried on
        // from one started again.
        bool left{};
        u32 left_offset{}, left_current{};
        u64 traced{};
        // The identity of the decoder's state (xma_cache.h), and a kept frame's state not yet
        // loaded into the decoder (only a decode needs it).
        ::XMA::key128 state_id{};
        std::shared_ptr<const ::XMA::cache::entry> deferred;
        // This service's counts and output-ring writes, gathered after it.
        u64 frames{}, broken{}, subframes{}, hits{};
        std::vector<staged_block> staged;
        u32 dumped_address{};
    };
    std::array<std::unique_ptr<context>, CONTEXTS> contexts;

private:
    void service_those(const std::array<u32, 10> &which, bool alone, u8 *ram, u64 ram_size, u32 context_array);
    // One context's work; its words read and written back by service.
    void serve(u32 index, u32 w[16], u8 *ram, u64 ram_size);
    // Whether a service of it would decode a frame: input, and room in the ring past the subframes decoded already.
    [[nodiscard]] bool decodes(u32 index, const u8 *ram, u64 ram_size, u32 context_array) const;
    bool next_frame(u32 index, context &c, u32 w[16], u8 *ram, u64 ram_size);
};

} // namespace XBOX360
