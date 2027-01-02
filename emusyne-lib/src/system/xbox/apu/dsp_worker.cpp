#include "../xbox_bus.h"
#include "component/cpu/dsp56300/jit.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include "helpers/ram_write_log.h"
#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "helpers/work_pool.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace XBOX {
namespace {
constexpr u32 dsp_worker_spin_us = 200;

void relax() {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
}
}

// The DSPs' registers and memories, their tables and FIFOs, and the sample clock they run by.
bool core::apu_offset_of_dsps(u32 offset) {
    return (offset >= 0x30000 && offset < 0x60000) || (offset >= 0x3024 && offset <= 0x307c) ||
           (offset >= 0x4024 && offset <= 0x407c) || (offset >= 0x2040 && offset <= 0x204c) ||
           (offset >= 0x20d4 && offset <= 0x20e0) || offset == APU::reg::se_control || offset == APU::reg::sample_count;
}

void core::start_dsp_worker() {
    auto &w = apu_host.dsps;
    if (w.enabled || dynamic.enabled || !apu_host.thread.wait || dsp_frame_start || DSP56300::core::host_logging()) return;
    const char *v = test_env("XBOX_DSP_WORKER");
    if (v && *v ? !std::strcmp(v, "0") : WorkPool::performance_cores() < 4) return;
    reset_dsp_code();
    w.quit.store(false, std::memory_order_relaxed);
    w.sleeping.store(false, std::memory_order_relaxed);
    w.sleeps = w.wakes = 0;
    w.posted.store(0, std::memory_order_relaxed);
    w.done.store(0, std::memory_order_relaxed);
    w.frames_done.store(0, std::memory_order_relaxed);
    w.frames_posted = w.frames_run = 0;
    w.posted_to = w.due = 0;
    w.fed = false;
    w.stale = true;
    w.in_step = false;
    w.enabled = true;
    w.thread = std::thread([this] { dsp_worker_main(); });
    if (console_diagnostics) std::fprintf(stderr, "[xbox-apu] the DSPs run on their own thread\n");
}

void core::stop_dsp_worker() {
    auto &w = apu_host.dsps;
    w.stale = true;
    if (!w.enabled) return;
    dsp_join();
    w.quit.store(true, std::memory_order_seq_cst);
    if (w.sleeping.load(std::memory_order_seq_cst)) apu_host.thread.wake(reinterpret_cast<const volatile u64 *>(&w.posted));
    w.thread.join();
    w.enabled = false;
    w.reached.clear();
    w.trapped.clear();
    w.open.clear();
    if (console_diagnostics)
        std::fprintf(stderr, "[xbox-apu] DSP thread: jobs %llu, sleeps %llu, wakes %llu, waits for it %llu, its pages opened to the CPU %llu and closed %llu, tables read %llu\n",
                     static_cast<unsigned long long>(w.posted.load(std::memory_order_relaxed)), static_cast<unsigned long long>(w.sleeps),
                     static_cast<unsigned long long>(w.wakes), static_cast<unsigned long long>(w.waits),
                     static_cast<unsigned long long>(w.touches), static_cast<unsigned long long>(w.closes), static_cast<unsigned long long>(w.refreshes));
    reset_dsp_code();
}

void core::dsp_worker_main() {
    apu_thread_is_this();
    if (apu_host.thread.setup) apu_host.thread.setup();
    auto &w = apu_host.dsps;
    u64 done = w.done.load(std::memory_order_relaxed);
    while (!w.quit.load(std::memory_order_acquire)) {
        const u64 posted = w.posted.load(std::memory_order_acquire);
        if (done == posted) {
            dsp_worker_idle(posted);
            continue;
        }
        run_dsp_job(w.jobs[done % w.queue]);
        w.done.store(++done, std::memory_order_release);
    }
}

void core::dsp_worker_idle(u64 seen) {
    auto &w = apu_host.dsps;
    auto &t = apu_host.thread;
    const auto *word = reinterpret_cast<const volatile u64 *>(&w.posted);
    if (!t.sleep) {
        t.wait(word, seen, 1000);
        return;
    }
    t.wait(word, seen, dsp_worker_spin_us);
    if (w.posted.load(std::memory_order_acquire) != seen) return;
    w.sleeping.store(true, std::memory_order_seq_cst);
    if (w.posted.load(std::memory_order_seq_cst) == seen && !w.quit.load(std::memory_order_seq_cst)) {
        ++w.sleeps;
        t.sleep(word, seen, 4000);
    }
    w.sleeping.store(false, std::memory_order_relaxed);
}

void core::run_dsp_job(const APU::dsp_worker::job &job) {
    auto &w = apu_host.dsps;
    run_dsps(job.end);
    if (!job.frame) return;
    if (apu_host.surround.age < ~0u) ++apu_host.surround.age;
    if (job.mixed) apu.gp.commit_voice_mix(job.valid_mask, w.mixes[w.frames_run % w.mixes_kept]);
#ifdef EMUSYNE_AUDIO_CAPTURE
    apu_host.watch.mixed_now = job.mixed;
#endif
    ++w.frames_run;
    start_dsp_frame(job.end, job.ep_frame);
    w.frames_done.store(w.frames_run, std::memory_order_release);
}

void core::push_dsp_job(const APU::dsp_worker::job &job) {
    auto &w = apu_host.dsps;
    const u64 at = w.posted.load(std::memory_order_relaxed);
    while (at - w.done.load(std::memory_order_acquire) >= w.queue) {
        dsp_joined();
        relax();
    }
    w.jobs[at % w.queue] = job;
    w.posted_to = w.due = job.end;
    w.posted.store(at + 1, std::memory_order_seq_cst);
    if (w.sleeping.load(std::memory_order_seq_cst)) {
        ++w.wakes;
        apu_host.thread.wake(reinterpret_cast<const volatile u64 *>(&w.posted));
    }
}

void core::post_dsps(u64 end) {
    auto &w = apu_host.dsps;
    if (end <= w.due) return;
    const auto runs = [](const DSP56300::core &dsp) { return dsp.reset_control == 3 && dsp.cpu.booted; };
    if (!runs(apu.gp) && !runs(apu.ep)) return;
    check_dsp_tables();
    close_dsp_pages();
    w.due = end;
    if (w.in_step || apu.se_control != 0x0f) dsp_join();
}

void core::post_dsp_frame(u64 end, bool ep_frame, [[maybe_unused]] bool rendering) {
    auto &w = apu_host.dsps;
    check_dsp_tables();
    close_dsp_pages();
    find_dsp_ring();
#ifdef EMUSYNE_AUDIO_CAPTURE
    u64 watch_waited = 0;
#endif
    while (w.frames_posted - w.frames_done.load(std::memory_order_acquire) >= w.mixes_kept) {
#ifdef EMUSYNE_AUDIO_CAPTURE
        if (!watch_waited) watch_waited = audio_watch::now_ns();
#endif
        dsp_joined();
        relax();
    }
    const bool mixed = apu.voice_output_ready;
#ifdef EMUSYNE_AUDIO_CAPTURE
    if (auto &watch = apu_host.watch; watch_waited && watch.wait_lines.pass())
        audio_watch::note("xbox: the DSP thread was %u frames behind: the CPU thread waited %.2f ms to post frame %llu "
                          "(%u more waits since the last line)", w.mixes_kept,
                          static_cast<f64>(audio_watch::now_ns() - watch_waited) * 1e-6,
                          static_cast<unsigned long long>(w.frames_posted), watch.wait_lines.take_held());
    watch_voice_mix(w.frames_posted, mixed, rendering);
#endif
    u32 valid_mask = 0;
    if (mixed) {
        w.mixes[w.frames_posted % w.mixes_kept] = apu.voice_output;
        valid_mask = apu.voice_output_valid_mask;
        apu.voice_output_ready = false;
    }
    ++w.frames_posted;
    push_dsp_job({end, true, ep_frame, mixed, valid_mask});
    if (w.in_step) dsp_join();
}

void core::dsp_join() {
    auto &w = apu_host.dsps;
    if (!w.enabled || on_apu_thread()) return;
    if (w.due > w.posted_to) push_dsp_job({w.due, false, false, false, 0});
    const u64 posted = w.posted.load(std::memory_order_relaxed);
    if (w.done.load(std::memory_order_acquire) != posted) {
        ++w.waits;
        while (w.done.load(std::memory_order_acquire) != posted && !apu_host.thread.failed.load(std::memory_order_relaxed)) {
            dsp_joined();
            relax();
        }
    }
    dsp_joined();
}

// With the thread off the DSPs run at each of these points and their DMA reads the tables then: a table written since
// the last is read again here, after the work due before it.
void core::check_dsp_tables() {
    auto &w = apu_host.dsps;
    if (!w.stale && !dsp_tables_changed()) return;
    if (w.due > w.posted_to) push_dsp_job({w.due, false, false, false, 0});
    find_dsp_pages();
}

void core::dsp_joined() {
    auto &w = apu_host.dsps;
    auto &t = apu_host.thread;
    const u32 head = t.code_store_head.load(std::memory_order_acquire);
    for (u32 tail = t.code_store_tail.load(std::memory_order_relaxed); tail != head; ++tail) {
        const auto &s = t.code_stores[tail % t.code_stores.size()];
        cpu.device_code_was_written(s.physical, s.bytes);
        t.code_store_tail.store(tail + 1, std::memory_order_release);
    }
    if (t.failed.load(std::memory_order_acquire) && !stopped.valid) fail(t.failure.kind, t.failure.address, t.failure.value, t.failure.width);
}

void core::publish_pending_pages() {
    if (!recompute_pending_cpu()) return;
    cpu.pending_ram_changed();
    X86::host_mmu::revoke_pending_ram(pending_joined_begin, pending_joined_end, pending_cpu_joined, &pending_cpu_joined_writes);
}

bool core::dsp_tables_changed() {
    for (const auto &t : apu_host.dsps.tables) {
        if (t.bytes.empty()) continue;
        apu_settle(t.at, static_cast<u32>(t.bytes.size()), false);
        if (std::memcmp(ram_data() + t.at, t.bytes.data(), t.bytes.size())) return true;
    }
    return false;
}

// The pages the DSPs' DMA reaches through the four tables.
void core::find_dsp_pages() {
    auto &w = apu_host.dsps;
    dsp_join();
    ++w.refreshes;
    w.stale = w.in_step = false;
    w.reached.clear();
    w.trapped.clear();
    w.open.clear();
    for (u32 d = 0; const auto *dsp : {&apu.gp, &apu.ep}) {
        for (u32 fifo = 0; fifo < 2; ++fifo) {
            auto &list = w.pages[d][fifo];
            auto &copy = w.tables[d * 2 + fifo];
            list.clear();
            copy = {};
            const u32 table = fifo ? dsp->fifo_table : dsp->scratch_table;
            const u32 last = fifo ? dsp->fifo_max_sge : dsp->scratch_max_sge;
            if (!table) continue;
            const u32 at = ram_backing_address(table), bytes = (last + 1) * 8;
            if (last >= w.longest_table || (table & 3) || static_cast<u64>(table) + bytes > 0x100000000ull ||
                static_cast<u64>(at) + bytes > ram_size) {
                w.in_step = true;
                continue;
            }
            apu_settle(at, bytes, false);
            copy.at = at;
            copy.bytes.assign(ram_data() + at, ram_data() + at + bytes);
            for (u32 index = 0; index <= last; ++index) {
                u32 page;
                std::memcpy(&page, copy.bytes.data() + index * 8, 4);
                const u32 address = ram_backing_address(page & 0xfffff000);
                const bool known = address <= ram_size - 4096;
                list.push_back(known ? address : ~0u);
                // DirectSound's last entry is one past its pages, empty.
                if (!known || !(page & 0xfffff000)) continue;
                apu_settle(address, 4096, true);
                w.reached.add(address, static_cast<u64>(address) + 4096, ram_size);
            }
        }
        ++d;
    }
    if (w.in_step) w.reached.clear();
    w.trapped = w.reached;
    publish_pending_pages();
}

// The AC link's PCM ring, which the DSPs' FIFOs fill.
void core::find_dsp_ring() {
    auto &w = apu_host.dsps;
    std::array<std::pair<u64, u64>, 32> ring{};
    u32 spans = 0;
    const auto &s = aci.streams[ACI::core::pcm_out];
    if ((s.control & 1) && (aci_pci.command & 4) && aci.link.ready())
        for (u32 index = 0; index <= s.last && index < 32; ++index) {
            const u64 entry = static_cast<u64>(s.descriptor_base) + static_cast<u64>(index) * 8;
            if (entry + 8 > 0x100000000ull) break;
            const u32 at = ram_backing_address(static_cast<u32>(entry));
            if (at > ram_size - 8) break;
            u32 address, flags;
            std::memcpy(&address, ram_data() + at, 4);
            std::memcpy(&flags, ram_data() + at + 4, 4);
            const u64 start = ram_backing_address(address & ~1u);
            ring[spans++] = {start, start + static_cast<u64>(flags & 0xffff) * 2};
        }
    if (spans == w.ring_spans && ring == w.ring) return;
    dsp_join();
    w.ring = ring;
    w.ring_spans = spans;
}

bool core::dsp_page_touched(u32 physical, u32 bytes) {
    auto &w = apu_host.dsps;
    if (!w.enabled || on_apu_thread() || !w.trapped.overlaps(physical, static_cast<u64>(physical) + bytes)) return false;
    ++w.touches;
    dsp_join();
    for (u32 page = physical >> 12; page <= (physical + bytes - 1) >> 12; ++page) {
        u64 &word = w.trapped.bits[page >> 6];
        const u64 bit = static_cast<u64>(1) << (page & 63);
        if (!(word & bit)) continue;
        word &= ~bit;
        w.open.push_back(page);
    }
    publish_pending_pages();
    return true;
}

void core::close_dsp_pages() {
    auto &w = apu_host.dsps;
    if (w.open.empty()) return;
    ++w.closes;
    for (const u32 page : w.open) w.trapped.bits[page >> 6] |= static_cast<u64>(1) << (page & 63);
    w.open.clear();
    publish_pending_pages();
}

bool core::dsp_output_unread(u32 stream, u32 physical, u32 bytes) const {
    const auto &w = apu_host.dsps;
    return w.enabled && (stream == ACI::core::spdif_out || apu_host.aci_apu_fed || dsps_off || !audio_ring) &&
           w.reached.overlaps(physical, static_cast<u64>(physical) + bytes);
}

bool core::dsp_worker_transfer(DSP56300::core &dsp, bool fifo, u32 offset, u8 *bytes, u32 length, bool write, u64 ticks) {
    auto &w = apu_host.dsps;
    const auto &list = w.pages[&dsp == &apu.ep][fifo];
    const u32 table = fifo ? dsp.fifo_table : dsp.scratch_table;
    const u32 last = fifo ? dsp.fifo_max_sge : dsp.scratch_max_sge;
    if (!table || !(apu_pci.command & 4)) return false;
    while (length) {
        const u32 index = offset >> 12;
        if (index > last) return false;
        u32 page = ~0u;
        if (index < list.size()) page = list[index];
        else if (w.in_step) {
            const u64 entry = static_cast<u64>(table) + static_cast<u64>(index) * 8;
            if (entry > 0xffffffffu || (entry & 3)) return false;
            const u32 at = ram_backing_address(static_cast<u32>(entry));
            if (at > ram_size - 4) return false;
            std::memcpy(&page, ram_data() + at, 4);
            page = ram_backing_address(page & 0xfffff000);
        }
        if (page > ram_size - 4096) return false;
        if (!page) report_unmodelled("Xbox APU", "a DSP's DMA to RAM page 0, the CPU's too while the DSPs run on their own thread");
        const u32 address = page | (offset & 4095);
        const u32 count = std::min(length, 4096 - (offset & 4095));
        if (write) {
            std::memcpy(host_ram_data() + address, bytes, count);
            jsm::g_ram_write_log.note(ram_data() + address, count);
            if (cpu.physical_page_sourced(address & ~0xfffu))
                while (!apu_post_code_store(address, count) && !w.quit.load(std::memory_order_relaxed)) relax();
            if (fifo)
                for (u32 n = 0; n < w.ring_spans; ++n)
                    if (address >= w.ring[n].first && static_cast<u64>(address) + count <= w.ring[n].second) {
                        if (!w.fed) {
                            w.fed = true;
                            w.fed_at = ticks;
                        }
                        push_dsp_output(bytes, count);
                        break;
                    }
        } else std::memcpy(bytes, ram_data() + address, count);
        length -= count;
        bytes += count;
        offset += count;
    }
    return true;
}
}
