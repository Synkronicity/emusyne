#include "../xbox_bus.h"
#include "helpers/scaled.h"
#include <algorithm>
#include <cstring>
#include <limits>

namespace XBOX {
namespace {
constexpr u64 word_rate = 96'000;
struct transfer { core &board; u8 stream; bool suppress_symphony_aci{false}; };
bool memory_read(void *opaque, u64 address, u8 *out, u32 size) {
    auto &t = *static_cast<transfer *>(opaque);
    auto &b = t.board;
    if (address + size > 0x100000000ull) return false;
    const bool samples = address - b.aci.streams[t.stream].descriptor_base >= 32 * 8;
    while (size) {
        const u32 physical = b.ram_backing_address(static_cast<u32>(address));
        const u32 count = std::min(size, 4096 - (static_cast<u32>(address) & 4095));
        if (physical > core::ram_size - count) return false;
        if (samples && !b.use_symphony_apu && b.dsp_output_unread(t.stream, physical, count)) std::memset(out, 0, count);
        else {
            b.apu_settle(physical, count, false);
            std::memcpy(out, b.ram_data() + physical, count);
        }
        address += count;
        out += count;
        size -= count;
    }
    return true;
}

void output_words(void *opaque, const i16 *samples, u32 count) {
    auto &t = *static_cast<transfer *>(opaque);
    auto &b = t.board;
    auto &out = b.aci.outputs[t.stream];
    for (u32 n = 0; n < count; ++n) {
#if XBOX_BOOT_DIAG
        ++out.words;
        if (samples[n]) ++out.nonzero_words;
        const i32 signed_sample = samples[n];
        out.peak = std::max(out.peak, static_cast<u32>(signed_sample < 0 ? -signed_sample : signed_sample));
#endif
        if (!out.have_left) {
            out.left = samples[n];
            out.have_left = true;
        } else {
            if (t.stream == ACI::core::pcm_out) {
                const f32 l = static_cast<f32>(out.left) / 32768.0f;
                const f32 r = static_cast<f32>(samples[n]) / 32768.0f;
                if (b.use_symphony_apu) {
                    if (!t.suppress_symphony_aci) b.symphony_apu.push_aci_pcm(l, r);
                }
                else if (b.audio_ring && !b.apu_host.aci_apu_fed && !b.dsps_off) b.push_audio(l, r);
            }
            out.have_left = false;
        }
    }
}
}

bool core::aci_pcm_ring_contains(u32 physical, u32 bytes) const {
    const auto &s = aci.streams[ACI::core::pcm_out];
    if (!(s.control & 1) || !(aci_pci.command & 4) || !aci.link.ready()) return false;
    for (u32 index = 0; index <= s.last && index < 32; ++index) {
        const u64 entry = static_cast<u64>(s.descriptor_base) + static_cast<u64>(index) * 8;
        if (entry + 8 > 0x100000000ull) return false;
        const u32 at = ram_backing_address(static_cast<u32>(entry));
        if (at > ram_size - 8) return false;
        u32 address, flags;
        std::memcpy(&address, ram_data() + at, 4);
        std::memcpy(&flags, ram_data() + at + 4, 4);
        const u32 start = ram_backing_address(address & ~1u);
        const u64 end = static_cast<u64>(start) + static_cast<u64>(flags & 0xffff) * 2;
        if (physical >= start && static_cast<u64>(physical) + bytes <= end) return true;
    }
    return false;
}

void core::aci_tap(u32 physical, const u8 *bytes, u32 count) {
    if (use_symphony_apu || !aci_pcm_ring_contains(physical, count)) return;
    apu_host.aci_apu_fed = true;
    push_dsp_output(bytes, count);
}

void core::push_dsp_output(const u8 *bytes, u32 count) {
    if (!audio_ring || dsps_off) return;
    for (u32 n = 0; n + 1 < count; n += 2) {
        const i16 sample = static_cast<i16>(static_cast<u16>(bytes[n]) | static_cast<u16>(bytes[n + 1]) << 8);
        if (!apu_host.aci_tap_pair.have_left) {
            apu_host.aci_tap_pair.left = sample;
            apu_host.aci_tap_pair.have_left = true;
            continue;
        }
        push_audio(static_cast<f32>(apu_host.aci_tap_pair.left) / 32768.0f, static_cast<f32>(sample) / 32768.0f);
        apu_host.aci_tap_pair.have_left = false;
    }
}

bool core::service_aci() {
    if (!use_symphony_apu) dsp_join();
    if (!(aci.streams[ACI::core::pcm_out].control & 1)) {
        apu_host.dsps.fed = false;
        apu_host.aci_apu_fed = false;
        apu_host.aci_tap_pair = {};
    }
    if ((aci_pci.command & 4) && aci.link.ready()) {
        for (u8 n : {static_cast<u8>(ACI::core::pcm_out), static_cast<u8>(ACI::core::spdif_out)}) {
            transfer context{*this, n};
            if (!aci.streams[n].prepare(&context, memory_read)) return false;
        }
    }
    if (on_apu_thread()) return true;
    update_aci_irq();
    const u64 due = aci_deadline();
    schedule_deadline(due);
    cpu.refresh_scheduler_deadline();
    return true;
}

u64 core::aci_deadline() const {
    return apu_host.thread.enabled ? static_cast<u64>(std::numeric_limits<i64>::max()) : aci_event();
}

u64 core::aci_event() const {
    u64 due = std::numeric_limits<i64>::max();
    if (!(aci_pci.command & 4) || !aci.link.ready()) return due;
    for (u8 n : {static_cast<u8>(ACI::core::pcm_out), static_cast<u8>(ACI::core::spdif_out)}) {
        const auto &stream = aci.streams[n];
        const auto &clock = aci.outputs[n];
        if (!(stream.control & 1)) continue;
        u32 words = stream.words_to_boundary();
        if (!words && stream.finished && !(stream.status & AC97::ICH::status::fifo_error)) words = 1;
        if (words) due = std::min(due, clock.ticks + (static_cast<u64>(words) * timing_hz - clock.fraction + word_rate - 1) / word_rate);
    }
    return due;
}

void core::advance_aci(u64 now) {
    if (auto &w = apu_host.dsps; !use_symphony_apu && w.enabled && !apu_host.aci_apu_fed) {
        dsp_join();
        if (w.fed) {
            advance_aci_streams(std::min(now, w.fed_at));
            w.fed = false;
            apu_host.aci_apu_fed = true;
        }
    }
    advance_aci_streams(now);
}

void core::advance_aci_streams(u64 now) {
    if (apu_stopped()) return;
    for (u8 n : {static_cast<u8>(ACI::core::pcm_out), static_cast<u8>(ACI::core::spdif_out)}) {
        auto &stream = aci.streams[n];
        auto &clock = aci.outputs[n];
        if (now <= clock.ticks) continue;
        const u64 elapsed = now - clock.ticks;
        clock.ticks = now;
        if (!(stream.control & 1) || !(aci_pci.command & 4) || !aci.link.ready()) continue;
        auto [words, fraction] = scaled(elapsed, word_rate, clock.fraction, timing_hz);
        clock.fraction = fraction;
        const bool suppress_symphony_aci =
            n == ACI::core::pcm_out && use_symphony_apu && symphony_apu.should_suppress_aci_pcm();
        transfer context{*this, n, suppress_symphony_aci};
        while (words) {
            const u32 count = static_cast<u32>(std::min(words, static_cast<u64>(0x10000)));
            // MCPX feeds ACI from a hardware-owned APU FIFO ring.  The Xbox
            // driver describes that ring with one last-valid descriptor and
            // leaves RUN asserted; reaching LVI wraps the shared FIFO instead
            // of stopping like an Intel ICH software-owned descriptor queue.
            if (!stream.consume(count, &context, memory_read, output_words, true)) {
                apu_fail(access_kind::device_transfer, stream.buffer_address, stream.remaining, 2);
                return;
            }
            words -= count;
        }
    }
    if (!on_apu_thread()) update_aci_irq();
}
}
