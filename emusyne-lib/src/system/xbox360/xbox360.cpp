#include <set>
#include <optional>
#include <algorithm>
#include "helpers/host_call.h"
#include "helpers/ram_write_log.h"
#include "helpers/wall_stamp.h"
#include <chrono>
#include <thread>
#include <cmath>
#include <numeric>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "helpers/report_unmodelled.h"
#include "helpers/emu_rdtsc.h"
#include "xenos_tiling.h"
#include "helpers/sha1.h"
#include "helpers/test_env.h"
#include "xbox360.h"
#include "xbox360_bus.h"
#include "xbox360_patches.h"
#include "helpers/hardware_session.h"
#include "helpers/host_language.h"
#include "helpers/cpu_workers.h"
#include "helpers/host_debug.h"
#include "helpers/jit_guards.h"
#include "helpers/host_time_zone.h"
#include <ctime>
#if !defined(_WIN32)
#if !defined(_WIN32)
#include <unistd.h>
#endif
#endif
#include "component/cpu/ppc/host_mmu/ppc_host_mmu.h"
#include "component/cpu/ppc/jit/ppc_jit.h"
#if !defined(_WIN32)
#include <dlfcn.h>
#else
// Windows has no dladdr: code addresses print without a symbol's name.
namespace {
struct Dl_info { const char *dli_sname = nullptr; void *dli_saddr = nullptr; };
[[maybe_unused]] int dladdr(const void *, Dl_info *) { return 0; }
} // namespace
#endif

void xbox360_set_host_timer(jsm_system *machine, const DYNAMIC::host_timer &timer) {
    auto &c = *static_cast<XBOX360::core *>(machine);
    c.host_clock = timer;
    c.host_clock_rates();
    if (c.real_time) c.real_time_start();
}

jsm_system *xbox360_new() {
    return new XBOX360::core();
}

// The host's page size (x86-64 Windows: always 4 KB).
static long host_page_bytes() {
#if defined(_WIN32)
    return 4096;
#else
    return getpagesize();
#endif
}

namespace XBOX360 {
#include "xbox360/constructor.inc" // fold_gate_counts; the picture's sizes; the constructor: the threads' callbacks; describe_io

#include "xbox360/reset.inc" // host_pause_ns; reset: power-on: threads and devices as they start, the test switches read, RAM, the JIT

#include "xbox360/destructor.inc" // the destructor: the sampler, the stall watch and the workers stopped, the host memory layer torn down

#include "xbox360/workers.inc" // stop_workers; parallel_ready, threads_may_split; host threads' names; worker_loop; ensure_workers

#include "xbox360/host_work.inc" // work_one, run_shared: shared jobs; in_gpu_vcpu's errands; helper_loop, compiler_loop; wake_compiler

#include "xbox360/run_parallel.inc" // run_parallel: the fixed clock's threaded mode: a quantum of the six threads on host threads

#include "xbox360/idle_loop.inc" // the kernel's idle loop: its five words and where each kernel seen has them; idle_top_of

#include "xbox360/free_ready.inc" // free_ready: whether free running may start; jitter: XBOX360_JITTER's random pauses before turns

#include "xbox360/rt_tally.inc" // rt_tally: a thread's cycles emulated so far, its idle time counted in (the cycle tally)

#include "xbox360/probe_page.inc" // probe_page: a page the TLB does not hold (a memory dump's), by the hypervisor's own miss handler

#include "xbox360/get_perf.inc" // smt_mark, smt_both: a core's time with both its threads running; get_perf: the on-screen stats

#include "xbox360/hw_watch.inc" // XBOX360_HW_WATCH: a watchpoint's hit, by its guest pc; the hits' report

#include "xbox360/free_turn.inc" // microsleep_arm, microsleep_after; free_turn: a free-running thread's turn: parks, interrupts, a chunk

#include "xbox360/free_debug.inc" // XBOX360_FREE_DEBUG: each thread's state and commonest PCs; free_watchdog: the timeline stood still

#include "xbox360/decrementer.inc" // dec_counter, arm_dec: a thread's own decrementer on its vCPU's timer, free running; live_time_base

#include "xbox360/free_bells.inc" // free_wake: a thread's bell rung, its host woken; free_wait: asleep until its bell, a deadline or work

#include "xbox360/free_stop.inc" // free_stop: free running's threads stopped and waited for, its timers put away; then the run's report

#include "xbox360/run_free.inc" // free_collect; run_free: free running's start; a frame's budget: thread 0's chunks, the timeline's steps

#include "xbox360/take_ram_into_layer.inc" // RAM in the host memory layer where it can take it; the RAM write log attached

#include "xbox360/print_census.inc" // print_census: XBOX360_CENSUS's instructions by kind

#include "xbox360/take_external.inc" // take_external: the External interrupt, or the Decrementer, taken by a thread with MSR[EE] set

#include "xbox360/setup_ci.inc" // setup_ci: the cached interpreter's and the JIT's callbacks: code and data pages, keys, faults, devices

#include "xbox360/stopped_thread.inc" // stopped_thread; stopped_why: why the machine stopped, once its frame has reported it

#include "xbox360/state_hash.inc" // SLICE: the fixed clock's turn; XBOX360_STATE_HASH's hashes of a thread's state and of memory; log_state


#include "xbox360/idle_parked.inc" // idle_parked: a thread in the idle loop with nothing to wake it; next_event: when something next can

#include "xbox360/host_clock.inc" // the process's clock where no board gave one; real_time_start; set_wait_ticks; machine time at a counter

#include "xbox360/reboot.inc" // reboot: the machine powered on again at the SMC's ask, the flash as this run wrote it (XBOX360_FLASH_DUMP)

#include "xbox360/pause.inc" // play, pause (the frontend's); begin_hold, end_hold, hold_here: the threads held meanwhile; log_time_bases

#include "xbox360/run_cpu.inc" // run_cpu: a frame's budget: the real-time clock anchored, then free running or the fixed clock's slices

#include "xbox360/audio_service.inc" // the XMA decoder served, the audio engines played on, each millisecond; free running, as shared jobs

#include "xbox360/device_threads.inc" // gpu_steps: the GPU's steps the timeline owes; device_loop, gpu_loop: the device and GPU threads

#include "xbox360/flips.inc" // the game's pictures: a surface's scan-out for the renderer, a flip timed, a kept resolve shown, note_flip

#include "xbox360/clock_display.inc" // clock_display: the display's events due at the timeline's time; XBOX360_VBLANK_LOG's late blanks

#include "xbox360/device_timeline.inc" // device_timeline_step: the device thread brings the machine's events up to the host clock's time

#include "xbox360/late_interrupts.inc" // XBOX360_LATE_IRQ: a thread with an interrupt deliverable for too long, its state printed

#include "xbox360/device_turn.inc" // device_turn: the device or GPU thread's turn under the GPU's lock: owed steps, the posted ring, polls

#include "xbox360/advance_machine.inc" // advance_machine: the devices through a step: a millisecond's work, the GPU's steps, the time base

#include "xbox360/ctrl_written.inc" // ctrl_written: a CTRL write suspends the thread, resumes its sibling; wake_thread: at the reset vector

#include "xbox360/report_stop.inc" // the guest's threads, a back chain, a stack's code words, generation causes, each printed; report_stop

#include "xbox360/guest_patches.inc" // apply_guest_patches: each guest patch once its words hold and the boot chain has handed over

#include "xbox360/sha_bytes.inc" // ram_span: whether a run of guest addresses is RAM; guest bytes for the native SHA-1, in place or loaded

#include "xbox360/core_loop.inc" // core_loop: a Xenon core's two threads' turns on one host thread; asked_in_place; its hold, wait, timer

#include "xbox360/park.inc" // note_event: an event ends every park; slept: a sleep credited as cycles; park: D3D's wait for the GPU parked

#include "xbox360/scan_code_page.inc" // scan_code_page: a code page at first use: title fixes; spin barriers and D3D's GPU wait by pattern

#include "xbox360/poll_store_wake.inc" // poll_word: the word a parked thread polls; poll_store_wake: a store-conditional to it wakes them

#include "xbox360/wait_park.inc" // park_drop; wait_park: a thread that only waits parked; wait_call at its site; wait_round; wait_report

#include "xbox360/poll_loop_words.inc" // a polling loop known by the words round a return address; whether it goes round again; its load

#include "xbox360/yield_has_taker.inc" // yield_has_taker: whether the 17559 kernel has another thread to run on this thread's processor

#include "xbox360/poll_park.inc" // poll_find: at a zero-length yield a polling loop up the stack gets the park's call; poll_call: the park

#include "xbox360/arm_traps.inc" // arm_traps: XBOX360_TRAP's host calls put over its addresses, looked at again each frame

#include "xbox360/run_host_call.inc" // run_host_call: poll, wait, trap, barrier sites, the GPU wait, halt, yields, SHA-1; print_host_calls

#include "xbox360/gpu_interrupts.inc" // graphics_interrupt: the vertical blank's, by the Xenos bridge's routing; gpu_interrupt: the CP's

#include "xbox360/profile_begin.inc" // XBOX360_GUEST_PROFILE: profile_start, profile_begin: the counters as they stand, the sampler started

#include "xbox360/profile_end.inc" // profile_stop, profile_end: the sampler stopped, the profile's report

#include "xbox360/stall_watch.inc" // dec_us; stall_report: where each thread is and what ends its turns; XBOX360_STALL_WATCH's thread

#include "xbox360/rt_hitch.inc" // rt_hitch: XBOX360_HITCH_MS: a gap between the game's pictures logged, with what was done in it

#include "xbox360/finish_frame.inc" // finish_frame: the machine run to the display's next frame; its test hooks and reports; the picture

#include "xbox360/scan_out.inc" // scale_axis: the scaler's taps; scan_out: the picture, composed by the renderer or drawn from RAM

#include "xbox360/frontend.inc" // step_master, get_framevars; populate_hardware_session: a wired controller in the first front USB port

#include "xbox360/options.inc" // option_changed; apply_poll_park, apply_drive_timing, apply_refresh; apply_console_options: into the flash

} // namespace XBOX360
