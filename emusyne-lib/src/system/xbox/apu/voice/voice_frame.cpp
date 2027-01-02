#include "../../xbox_bus.h"
#include "voice_render.h"
#include <algorithm>
#include <bitset>
#include <cstdio>
#include <cstring>
#include <vector>

namespace XBOX {
namespace {
bool voice_store(void *opaque, u64 address, u32 value) {
    auto &b = *static_cast<core *>(opaque);
    if (address > 0xfffffffcu || (address & 3)) return false;
    const u32 physical = b.ram_backing_address(static_cast<u32>(address));
    if (physical > core::ram_size - 4) return false;
    b.apu_store(physical, &value, 4);
    return true;
}

bool voice_store_back(core &b, u64 address, u32 read, u32 value) {
    if (!core::on_apu_thread()) return voice_store(&b, address, value);
    if (address > 0xfffffffcu || (address & 3)) return false;
    const u32 physical = b.ram_backing_address(static_cast<u32>(address));
    if (physical > core::ram_size - 4) return false;
    b.apu_store_back(physical, read, value);
    return true;
}

bool sample_read(void *opaque, u64 address, u8 *bytes, u32 count) {
    auto &b = *static_cast<core *>(opaque);
    if (!b.apu.voice_tables[1] || (b.apu.voice_tables[1] & 3) || address + count > 0x100000000ull) return false;
    while (count) {
        const u64 entry = static_cast<u64>(b.apu.voice_tables[1]) + (address >> 12) * 8;
        if (entry > 0xfffffffcu) return false;
        const u32 table = b.ram_backing_address(static_cast<u32>(entry));
        if (table > core::ram_size - 4) return false;
        b.apu_settle(table, 4, false);
        u32 page;
        std::memcpy(&page, b.ram_data() + table, 4);
        const u32 physical = b.ram_backing_address((page & 0xfffff000) | static_cast<u32>(address & 4095));
        const u32 run = std::min(count, 4096 - static_cast<u32>(address & 4095));
        if (physical > core::ram_size - run) return false;
        b.apu_settle(physical, run, false);
        std::memcpy(bytes, b.ram_data() + physical, run);
        bytes += run;
        address += run;
        count -= run;
    }
    return true;
}

const u8 *physical_page(void *opaque, u64 page) {
    auto &b = *static_cast<core *>(opaque);
    if (page > 0xfffff000u) return nullptr;
    const u32 physical = b.ram_backing_address(static_cast<u32>(page));
    if (physical > core::ram_size - 4096) return nullptr;
    b.apu_settle(physical, 4096, false);
    return b.ram_data() + physical;
}

// A stream voice's SSL table and segments are physical memory, read without the SGE table.
bool physical_read(void *opaque, u64 address, u8 *bytes, u32 count) {
    auto &b = *static_cast<core *>(opaque);
    if (address + count > 0x100000000ull) return false;
    while (count) {
        const u32 run = std::min(count, 4096 - static_cast<u32>(address & 4095));
        const u32 physical = b.ram_backing_address(static_cast<u32>(address));
        if (physical > core::ram_size - run) return false;
        b.apu_settle(physical, run, false);
        std::memcpy(bytes, b.ram_data() + physical, run);
        bytes += run;
        address += run;
        count -= run;
    }
    return true;
}
}

namespace {
struct { u64 frames{}, voices{}, ticks{}; } voice_census;
struct { u64 walks{}, traps{}, resumed{}; } idle_census;
}

void report_voice_census() {
    if (!voice_census.frames) return;
    std::fprintf(stderr, "[voice-census] %llu frames, %.1f voices a frame, %.0f ticks a frame, %.0f ticks a voice\n",
                 static_cast<unsigned long long>(voice_census.frames), static_cast<f64>(voice_census.voices) / static_cast<f64>(voice_census.frames),
                 static_cast<f64>(voice_census.ticks) / static_cast<f64>(voice_census.frames),
                 voice_census.voices ? static_cast<f64>(voice_census.ticks) / static_cast<f64>(voice_census.voices) : 0.0);
    if (idle_census.walks)
        std::fprintf(stderr, "[voice-census] idle voices: %llu traps in %llu walks, %llu walks taken up again after "
                            "the driver's answer\n", static_cast<unsigned long long>(idle_census.traps),
                     static_cast<unsigned long long>(idle_census.walks), static_cast<unsigned long long>(idle_census.resumed));
}

bool core::walk_idle_voices(bool fresh) {
    auto &front_end = apu.front_end;
    auto &lists = front_end.voices.lists;
    const auto word = [&](u16 handle, u32 offset, u32 &value) {
        const u64 address = static_cast<u64>(apu.voice_tables[0]) + static_cast<u64>(handle) * 128 + offset;
        if ((address & 3) || address > 0xfffffffcu) return false;
        const u32 physical = ram_backing_address(static_cast<u32>(address));
        if (physical > ram_size - 4) return false;
        apu_settle(physical, 4, false);
        std::memcpy(&value, ram_data() + physical, 4);
        return true;
    };
    u32 index = fresh ? 0 : front_end.idle_list;
    // On from NEXT as the driver left it. DirectSound, taking a buffer's voices out of the list,
    // rewrites CURRENT/NEXT when they name them: to the next buffer's first voice and its link, or,
    // for the list's last buffer, CURRENT gone and NEXT the list's top as it found it.
    u16 handle = fresh ? lists[0].top : lists[index].next;
    if (fresh) front_end.idle_seen.reset();
    else ++idle_census.resumed;
    front_end.idle_walk = false;
    for (;;) {
        while (handle < 256 && !front_end.idle_seen[handle]) {
            front_end.idle_seen.set(handle);
            u32 state, link;
            if (!word(handle, 0x54, state) || !word(handle, 0x7c, link)) {
                apu_fail(access_kind::voice_execution, static_cast<u32>(static_cast<u64>(apu.voice_tables[0]) + static_cast<u64>(handle) * 128), handle, 4);
                return false;
            }
            if (!(state & (1u << 21))) {
                // SE2FE_IDLE_VOICE, the voice: the front end traps (reason 0xF00) for the handler.
                lists[index].current = handle;
                lists[index].next = static_cast<u16>(link);
                __atomic_fetch_or(&front_end.control, APU::reg::fe_trapped | 0xf00u, __ATOMIC_ACQ_REL);
                front_end.decoded_method = 0x8000;
                front_end.decoded_parameter = handle;
                __atomic_fetch_or(&apu.interrupt_status, static_cast<u32>(APU::FE::core::trap_interrupt), __ATOMIC_ACQ_REL);
                front_end.idle_list = static_cast<u8>(index);
                front_end.idle_walk = true;
                ++idle_census.traps;
                return true;
            }
            handle = static_cast<u16>(link);
        }
        lists[index].current = lists[index].next = 0xffff;
        if (++index >= lists.size()) return true;
        handle = lists[index].top;
    }
}

bool core::process_voice_frame() {
    struct timed {
        u64 t0 = DSP56300::census_ticks();
        ~timed() {
            voice_census.ticks += DSP56300::census_ticks() - t0;
            ++voice_census.frames;
        }
    } timing;
    auto &voices = apu.front_end.voices;
    if (!apu.voice_tables[0] || !(apu_pci.command & 4)) {
        if (apu.voice_output_valid_mask) apu.voice_output = {};
        apu.voice_output_valid_mask = 0;
        apu.voice_output_ready = true;
        return true;
    }
    const auto word = [&](u16 handle, u32 offset, u32 &value) {
        const u64 address = static_cast<u64>(apu.voice_tables[0]) + static_cast<u64>(handle) * 128 + offset;
        if ((address & 3) || address > 0xfffffffcu) return false;
        const u32 physical = ram_backing_address(static_cast<u32>(address));
        if (physical > ram_size - 4) return false;
        apu_settle(physical, 4, false);
        std::memcpy(&value, ram_data() + physical, 4);
        return true;
    };
    struct listed { u16 handle; u32 address; std::array<u32, 32> read; };
    thread_local std::vector<APU::VOICE::voice_job> jobs;
    thread_local std::vector<listed> order;
    jobs.clear();
    order.clear();
    std::bitset<256> seen;
    for (const auto &list : voices.lists) {
        u16 handle = list.top;
        while (handle != 0xffff) {
            const u32 address = static_cast<u32>(static_cast<u64>(apu.voice_tables[0]) + static_cast<u64>(handle) * 128);
            if (handle >= 256 || seen[handle]) {
                // The list as far as it goes: on the APU's own thread the driver may be in the middle of an edit.
                if (apu_host.thread.async.load(std::memory_order_relaxed)) apu_host.thread.broken_lists++;
                else apu_fail(access_kind::voice_execution, address, handle, 4);
                break;
            }
            seen.set(handle);
            u32 state, link;
            if (!word(handle, 0x54, state) || !word(handle, 0x7c, link)) {
                apu_fail(access_kind::voice_execution, address, handle, 4);
                break;
            }
            // A paused voice sits the frame out. A locked one plays on: the lock only brackets the
            // host's update of the record, and the hardware's voice processor waits for the unlock
            // rather than dropping the voice.
            if ((state & (1u << 21)) && !(state & (1u << 18))) {
                std::array<u32, 32> record{};
                bool whole = true;
                if (!(address & 3) && static_cast<u64>(address) + sizeof record <= ram_size) {
                    apu_settle(address, sizeof record, false);
                    std::memcpy(record.data(), ram_data() + address, sizeof record);
                } else for (u32 n = 0; n < record.size() && whole; ++n) if (!(whole = word(handle, n * 4, record[n])))
                    apu_fail(access_kind::voice_execution, address + n * 4, handle, 4);
                if (!whole) break;
                // One of the first 64 voices is a 3D voice, unless the 2D list holds it: Knockout
                // Kings 2002's DirectSound plays its stereo menu music through handles 52 and 55 on
                // the 2D list, routes 0 and 1 to bins 0 and 1 and no HRTF entry. DirectSound's 3D
                // submix on the multipass list, handles 0-3, is a 3D voice.
                const bool three_d = handle < 64 && &list != &voices.lists[0];
                jobs.push_back({record, &voices.states[handle], false, 0, three_d});
                order.push_back({handle, address, record});
            }
            handle = static_cast<u16>(link);
        }
    }
    // The engine stops at each idle voice of its lists for the driver, a trap at a time. A voice
    // the driver answers by leaving it listed: DirectSound does that for the first voices of a
    // buffer with several, ending the buffer at its last voice's trap.
    if (!apu.front_end.idle_walk && (apu.trap_force1 & 0x8000u) && !(apu.front_end.control & APU::reg::fe_method_mode)) {
        ++idle_census.walks;
        if (!walk_idle_voices(true)) return false;
    }
    std::array<i64, 1024> mix{};
    u32 touched_bins = 0;
    size_t failed = 0;
    // The voices play in list order. A multipass voice (CFG_FMT bit 21) takes its source from a bin
    // as the voices before it left it. A bin can serve several submixes in turn: Doom 3 pairs each
    // of its stream voices, all routed to bin 31, with the multipass voice that places it, reading
    // bin 31 and emptying it, CLEAR_MIX.
    const auto multipass = [](const APU::VOICE::voice_job &job) { return ((job.record[1] >> 21) & 1) != 0; };
    const APU::VOICE::three_d_setup three_d{apu.front_end.hrtf_submixes, apu.front_end.hrtf_headroom, apu.voice_tables[3]};
    const auto render = [&](size_t first, size_t count) {
        if (APU::VOICE::render_frame(std::span(jobs.data() + first, count), mix, apu.front_end.headroom, this, sample_read, failed,
                                    physical_read, apu.voice_tables[2], &three_d, physical_page, &touched_bins)) return true;
        failed += first;
        apu_fail(access_kind::voice_execution, order[failed].address + 4, jobs[failed].record[1], 4);
        return false;
    };
    // One that cannot be rendered is left out, and the others of its pass, nothing of which is mixed yet, start over.
    const auto render_rest = [&](size_t first, size_t count) {
        while (count && !render(first, count)) {
            jobs.erase(jobs.begin() + static_cast<std::ptrdiff_t>(failed));
            order.erase(order.begin() + static_cast<std::ptrdiff_t>(failed));
            --count;
            for (size_t n = first; n < first + count; ++n) jobs[n] = {order[n].read, jobs[n].state, false, 0, jobs[n].three_d};
        }
        return count;
    };
#ifdef EMUSYNE_AUDIO_CAPTURE
    const u64 voice_frame_number = ++apu_host.watch.voice_frames;
    // A stream the driver keeps on that ran out of packets was silent from where it ran dry: report each dry run
    // once it ends (a stream the driver paused stays dry and is reported when it plays again).
    for (auto it = apu_host.watch.dry.begin(); it != apu_host.watch.dry.end();) {
        const auto &run = it->second;
        if (run.last + 1 >= voice_frame_number) { ++it; continue; }
        if (run.frames <= 96 && apu_host.watch.starve_lines.pass())
            audio_watch::note("xbox: STREAM voice %u ran DRY for %llu frame%s from GP frame %llu (%u of 32 samples played in the "
                              "first) (%u more since the last line)", it->first, static_cast<unsigned long long>(run.frames),
                              run.frames == 1 ? "" : "s",
                              static_cast<unsigned long long>(apu_host.watch.frame - (voice_frame_number - run.first)),
                              run.played, apu_host.watch.starve_lines.take_held());
        it = apu_host.watch.dry.erase(it);
    }
#endif
    voice_census.voices += jobs.size();
    for (size_t first = 0, last; first < jobs.size(); first = last) {
        last = first + 1;
        if (!multipass(jobs[first])) while (last < jobs.size() && !multipass(jobs[last])) ++last;
        last = first + render_rest(first, last - first);
    }
    for (size_t n = 0; n < jobs.size(); ++n) {
        const auto &job = jobs[n];
        const auto &entry = order[n];
        const u16 handle = entry.handle;
        const u32 address = entry.address;
        const bool stream = (job.record[1] >> 24) & 1;
#ifdef EMUSYNE_AUDIO_CAPTURE
        // A stream the driver keeps on (it persists) ran out of packets: the rest of its frame is silent.
        if (job.starved) {
            auto &run = apu_host.watch.dry[handle];
            if (run.frames && run.last + 1 == voice_frame_number) {
                ++run.frames;
            } else {
                run = {voice_frame_number, voice_frame_number, 1, job.played};
            }
            run.last = voice_frame_number;
        }
#endif
        for (u32 offset : {0x34u, 0x54u, 0x58u, 0x5cu}) voice_store_back(*this, address + offset, entry.read[offset / 4], job.record[offset / 4]);
        if (stream) for (u32 offset : {0x20u, 0x24u}) voice_store_back(*this, address + offset, entry.read[offset / 4], job.record[offset / 4]);
        // A stream reports each SSL list it finishes on that list's notifier (and runs dry without
        // another); any other voice that ends by itself reports it on SSLA's.
        for (u32 list = 0; list < 2; ++list) {
            if (!(job.ssl_done & (1u << list))) continue;
            if (!apu.front_end.notify(handle, list ? APU::FE::core::notifier_sslb_done : APU::FE::core::notifier_ssla_done,
                                     1, this, voice_store))
                apu_fail(access_kind::voice_execution, address + 0x54, job.record[0x54 / 4], 4);
        }
        if (job.ended && !stream) {
            if (!apu.front_end.notify(handle, APU::FE::core::notifier_ssla_done, 1, this, voice_store))
                apu_fail(access_kind::voice_execution, address + 0x54, job.record[0x54 / 4], 4);
        }
        __atomic_fetch_or(&apu.interrupt_status, apu.front_end.pending_events, __ATOMIC_ACQ_REL);
        apu.front_end.pending_events = 0;
        ++voices.rendered_frames;
    }
#if XBOX_BOOT_DIAG
    bool nonzero_frame = false;
#endif
    for (u32 n = 0; n < mix.size(); ++n) {
        const i64 sample = std::clamp(mix[n], static_cast<i64>(-0x800000), static_cast<i64>(0x7fffff));
        apu.voice_output[n] = static_cast<u32>(sample) & 0xffffff;
#if XBOX_BOOT_DIAG
        if (sample) {
            nonzero_frame = true;
            ++apu.voice_stats.nonzero_words;
            const u32 magnitude = static_cast<u32>(sample < 0 ? -sample : sample);
            apu.voice_stats.peak = std::max(apu.voice_stats.peak, magnitude);
        }
#endif
    }
    apu.voice_output_valid_mask = touched_bins;
    apu.voice_output_ready = true;
#if XBOX_BOOT_DIAG
    ++apu.voice_stats.frames;
    if (nonzero_frame) ++apu.voice_stats.nonzero_frames;
#endif
    return true;
}

// DirectSound's bins, the XDK's DSMIXBIN order: 0-5 the speakers, front left, right, centre, LFE,
// back left, right; 6-9 the 3D voices' crosstalk-cancellation inputs for the front and back pairs,
// then the effect sends, I3DL2 reverb, FX sends, which only the GP's effects read.
void core::mix_without_dsps(bool rendered) {
    if (!audio_ring) return;
    const auto bin = [&](u32 b, u32 k) {
        if (!rendered) return 0.0f;
        return static_cast<f32>(static_cast<i32>(apu.voice_output[b * 32 + k] << 8) >> 8) * (1.0f / 8388608.0f);
    };
    std::array<f32, 32> wet_fl{}, wet_fr{}, wet_rl{}, wet_rr{};
    if (rendered && symphony_reverb.load(std::memory_order_relaxed)) freeverb.process_frame(apu.voice_output, wet_fl, wet_fr, wet_rl, wet_rr);
    constexpr f32 minus3 = 0.70710678f;
    if (audio_ring->channels == 6) {
        std::array<f32, 32 * 6> frames;
        for (u32 k = 0; k < 32; ++k) {
            f32 *f = &frames[k * 6]; // L C R Ls Rs LFE
            f[0] = bin(0, k) + bin(6, k) + wet_fl[k];
            f[1] = bin(2, k);
            f[2] = bin(1, k) + bin(7, k) + wet_fr[k];
            f[3] = bin(4, k) + bin(8, k) + wet_rl[k];
            f[4] = bin(5, k) + bin(9, k) + wet_rr[k];
            f[5] = bin(3, k);
        }
        lfe_lowpass_without_dsps(frames);
        for (f32 &sample : frames) sample = std::clamp(sample, -1.0f, 1.0f);
        audio_ring->push_frames(frames.data(), 32);
        return;
    }
    if (audio_ring->channels != 2) return;
    std::array<f32, 32 * 2> frames;
    for (u32 k = 0; k < 32; ++k) {
        const f32 centre = bin(2, k) * minus3;
        const f32 left = bin(0, k) + bin(6, k) + centre + (bin(4, k) + bin(8, k)) * minus3 +
                         wet_fl[k] + minus3 * wet_rl[k];
        const f32 right = bin(1, k) + bin(7, k) + centre + (bin(5, k) + bin(9, k)) * minus3 +
                          wet_fr[k] + minus3 * wet_rr[k];
        frames[k * 2 + 0] = std::clamp(left, -1.0f, 1.0f);
        frames[k * 2 + 1] = std::clamp(right, -1.0f, 1.0f);
    }
    audio_ring->push_frames(frames.data(), 32);
}

void core::publish_voice_frame() {
    if (!apu.voice_output_ready) return;
    apu.gp.commit_voice_mix(apu.voice_output_valid_mask, apu.voice_output);
    apu.voice_output_ready = false;
}
}
