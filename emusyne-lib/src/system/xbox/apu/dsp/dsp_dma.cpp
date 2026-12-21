#include "component/cpu/dsp56300/dsp56300.h"
#include "helpers/report_unmodelled.h"
#include <algorithm>
#include <bitset>

namespace DSP56300 {
namespace {
constexpr u32 frozen = 8, running = 16, stopped = 32, eol = 0x4000;
}

bool core::read_dma(u32 address, u32 &value) const {
    switch (address) {
        case 0xffffd4: value = dma.next; return true;
        case 0xffffd5: value = dma.start; return true;
        case 0xffffd6: value = dma.control; return true;
        case 0xffffd7: value = dma.configuration; return true;
        default: return false;
    }
}

bool core::write_dma(u32 address, u32 value) {
    const auto started = [&] {
        if (dma.pending && (dma.control & running) && !(dma.control & frozen)) ++dma.starts;
        return true;
    };
    switch (address) {
        case 0xffffd4:
            if (value & ~0x7fffu) return false;
            dma.next = value;
            dma.pending = true;
            return started();
        case 0xffffd5:
            if (value & ~0x7fffu) return false;
            dma.start = value;
            return true;
        case 0xffffd7:
            if (value) return false;
            dma.configuration = value;
            return true;
        case 0xffffd6:
            switch (value) {
                case 0: return true;
                case 1: dma.control = (dma.control & ~stopped) | running; dma.pending = true; return started();
                case 2: dma.control = (dma.control & ~running) | stopped; dma.in_flight = false; return true;
                case 3: dma.control |= frozen; return true;
                case 4: dma.control &= ~frozen; return started();
                default: return false;
            }
        default: return false;
    }
}

bool core::dma_word(u32 address, u32 &value, bool write) {
    u32 host;
    if (address < 0x1800) host = address * 4;
    else if (address < 0x2800) host = 0x6000 + (address - 0x1800) * 4;
    else if (address < 0x3800) host = 0xa000 + (address - 0x2800) * 4;
    // Bit 14 set: no memory. An outward node reads zeros from it: the Dolby EP's loader sets it for
    // the IEC 61937 stuffing, the zero fill around each AC-3 burst on the S/PDIF FIFO, a node with a
    // count and no source.
    else if (address >= 0x4000 && address < 0x8000) {
        if (write) return false;
        value = 0;
        return true;
    } else return false;
    return write ? write_memory(host, value) : read_memory(host, value);
}

// A chain takes time, as a bus transfer does: RUN reads set while it runs and clears when it
// finishes, with EOL. The GP's and the Dolby EP's start routines wait for RUN to read set after
// START, and the EP waits for RUN to clear before building its next chain.
void core::retire_dma(bool force) {
    if (!dma.in_flight || (dma.control & frozen) || (!force && cpu.instructions < dma.done_at)) return;
    dma.in_flight = false;
    dma.control = (dma.control & ~running) | stopped;
    cpu.peripheral_status |= 0x80;
}

bool core::run_dma(void *context, dma_transfer transfer) {
    if (!dma.pending || !(dma.control & running) || (dma.control & frozen)) return true;
    struct deferred_invalidation {
        core &dsp;
        explicit deferred_invalidation(core &owner) : dsp(owner) { dsp.jit_deferring = true; }
        ~deferred_invalidation() {
            dsp.jit_deferring = false;
            if (dsp.jit_changed.any()) dsp.jit_program_words_changed();
        }
    } deferred{*this};
    const u64 words_before = dma.words;
    std::bitset<0x4000> visited;
    while (!(dma.next & eol)) {
        const u32 node = dma.next;
        if (node >= 0x4000 || visited.test(node)) return false;
        visited.set(node);
        std::array<u32, 7> descriptor{};
        for (u32 i = 0; i < descriptor.size(); ++i) if (!dma_word(node + i, descriptor[i], false)) return false;
        const u32 control = descriptor[1], format = (control >> 10) & 7, buffer = (control >> 5) & 15, step = control >> 14;
        const bool outward = control & 2, interleaved = control & 1, fifo_buffer = buffer < 4;
        // Bit 13 and the reserved unk2 pair (bits 2-3)
        if ((control & 0x200c) || (descriptor[0] & ~0x7fffu) || (format != 1 && format != 2 && format != 6) ||
            (!fifo_buffer && buffer != 14 && buffer != 15) || (!outward && fifo_buffer && buffer >= 2)) return false;
        const u32 channels = interleaved ? (descriptor[2] & 15) + 1 : 1;
        const u32 count = interleaved ? (descriptor[2] >> 4) * channels : descriptor[2];
        const u32 bytes_per_word = format == 1 ? 2 : 4;
        if (format == 1 && (count & 1)) return false;
        fifo *buffer_fifo = fifo_buffer ? &fifos[buffer + (outward ? 0 : 4)] : nullptr;
        bool parameter_block = false;
        // A circular buffer is a ring of doublewords whatever the item: its base drops its low two bits, its
        // last byte (word 6) raises them. The offset is signed, 24 bits, and goes back to 0 only by stepping
        // past the ring's last doubleword: one that starts outside the ring runs straight on from there (the
        // startup environment DirectSound's I3DL2 reverb sets up starts four of its taps far before their lines).
        const bool circular = buffer == 14;
        // The bytes lie from `base`; stepping to `end` goes back to `back`.
        u64 base = descriptor[5], offset = descriptor[4], end = ~0ull, back = 0;
        bool outside = false;
        if (buffer_fifo) {
            if (buffer_fifo->end <= buffer_fifo->base || buffer_fifo->current >= buffer_fifo->end) return false;
            base = 0;
            offset = std::max(buffer_fifo->current, buffer_fifo->base);
            end = buffer_fifo->end;
            back = buffer_fifo->base;
        } else if (circular) {
            base &= ~u64{3};
            offset &= 0x1000000 - bytes_per_word;
            end = static_cast<u64>(descriptor[6] | 3) + 1;
            outside = offset >= end;
            if (outside) end = offset < 0x800000 ? 0x800000 : 0x1000000;
        } else base = 0; // A straight run of the scratch pages starts at word 4 alone (voice probe v47).
        const auto bus = [&](u8 *bytes, u32 length) {
            if (!transfer) return false;
            while (length) {
                const u64 address = outside && end == 0x1000000 ? (base + offset) & 0xffffff : base + offset;
                const u32 part = static_cast<u32>(std::min(static_cast<u64>(length), end - offset));
                if (!part || address + part > 0x100000000ull) return false;
                if (!transfer(context, fifo_buffer, static_cast<u32>(address), bytes, part, outward)) {
                    if (!outside) return false;
                    report_unmodelled("Xbox APU", "a circular DMA buffer's offset outside it, past the scratch pages: zeros");
                    if (!outward) std::fill_n(bytes, part, u8{0});
                }
                bytes += part;
                length -= part;
                offset += part;
                if (offset != end) continue;
                if (!outside) offset = back;
                else if (end == 0x800000) end = 0x1000000;
                else {
                    offset = 0;
                    end = static_cast<u64>(descriptor[6] | 3) + 1;
                    outside = false;
                }
            }
            return true;
        };
        for (u32 done = 0; done < count;) {
            const u32 chunk = std::min(64u, count - done);
            std::array<u8, 256> bytes{};
            std::array<u32, 64> addresses{}, words{};
            for (u32 i = 0; i < chunk; ++i) {
                const u32 sample = done + i;
                const u64 address = static_cast<u64>(descriptor[3]) + (interleaved ? static_cast<u64>(sample / channels) + static_cast<u64>(sample % channels) * step : static_cast<u64>(sample) * step);
                u32 word{};
                if (address >= 0x8000 || !dma_word(static_cast<u32>(address), word, false)) return false;
                addresses[i] = static_cast<u32>(address);
                if (outward) {
                    words[i] = word;
                    if (format == 1) word >>= 8;
                    else if (format == 2) word <<= 8;
                    for (u32 j = 0; j < bytes_per_word; ++j) bytes[i * bytes_per_word + j] = word >> (j * 8);
                }
            }
            if (!bus(bytes.data(), chunk * bytes_per_word)) return false;
            if (outward && observer.node) observer.node(observer.opaque, control, descriptor[5], descriptor[6], count, done, words.data(), chunk);
            if (!outward) for (u32 i = 0; i < chunk; ++i) {
                u32 word = 0;
                for (u32 j = 0; j < bytes_per_word; ++j) word |= static_cast<u32>(bytes[i * bytes_per_word + j]) << (j * 8);
                if (format == 1) word <<= 8;
                else if (format == 2) word >>= 8;
                if (!dma_word(addresses[i], word, true)) return false;
                parameter_block |= addresses[i] == 0xbc2;
            }
#if XBOX_BOOT_DIAG
            if (dma_counter.moved) {
                u32 nonzero_words = 0;
                for (u32 i = 0; i < chunk; ++i) {
                    bool nonzero = false;
                    for (u32 j = 0; j < bytes_per_word; ++j) nonzero |= bytes[i * bytes_per_word + j] != 0;
                    if (nonzero) ++nonzero_words;
                }
                dma_counter.moved(dma_counter.opaque, outward, buffer, chunk, nonzero_words);
            }
#endif
            done += chunk;
            dma.words += chunk;
            if (buffer_fifo) buffer_fifo->current = static_cast<u32>(offset);
        }
        if (!buffer_fifo && (control & 16)) {
            u32 writeback = static_cast<u32>(offset);
            if (!dma_word(node + 4, writeback, true)) return false;
        }
        if (parameter_block && skip_ac3_encoder && model == kind::encoder) {
            u32 length = 0, encode = 0;
            if (dma_word(0xbc0, length, false) && length == 0x18 && dma_word(0xbc2, encode, false) && encode) {
                u32 off = 0;
                if (!dma_word(0xbc2, off, true)) return false;
                ++ac3_encoder_skips;
                report_unmodelled("Xbox APU", "Dolby Digital (AC-3) encoder not run: it feeds only the optical "
                                             "output, which the host does not play");
            }
        }
        dma.next = descriptor[0];
        ++dma.nodes;
    }
    if (observer.chain_end) observer.chain_end(observer.opaque);
    dma.pending = false;
    dma.in_flight = true;
    dma.done_at = cpu.instructions + std::max<u64>(1, dma.words - words_before);
    return true;
}
}
