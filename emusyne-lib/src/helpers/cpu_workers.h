#pragma once

// Host threads for a machine's CPUs, where the machine cannot start its own: at EL1 a thread
// enters the VM from outside it (pthread_create from inside faults), so the host adapter starts
// them before the VM exists, and the machine runs its workers on them. Elsewhere (process mode)
// `start` stays null and the machine uses std::thread.
struct cpu_workers {
    void *host{};
    // How many workers the host can start (0: none).
    unsigned available{};
    // The machine runs inside a VM (a resident adapter set it): no thread may be started from it, whether or not the
    // adapter gives workers.
    bool resident{};
    // Starts `count` workers: worker(arg, index) on host threads of their own, index 1..count, each
    // on its own vCPU, until it returns. Once per run.
    bool (*start)(void *host, unsigned count, int (*worker)(void *arg, unsigned index), void *arg){};
    // The calling thread waits until woken (a vCPU's WFI). A wake that came first ends it at once.
    void (*sleep)(void *host){};
    // Wakes worker `index`, or the machine's own thread (index 0).
    void (*wake)(void *host, unsigned index){};
    // Stops worker `index` (or the machine's own thread, 0) out of the code it runs: its kick
    // handler arms its JIT event pages (jit_guards.h), so its next native block entry leaves for
    // its loop. Optional; it does not end a sleep (wake does).
    void (*kick)(void *host, unsigned index){};
    // Names the calling thread by what it runs, for the host's tools (sample, Instruments, a debugger) and its own
    // sampler: the 360's in Microsoft's numbering ("Xenon core 1 (hardware threads 2-3)"). Optional; at most 63 bytes.
    void (*name)(void *host, const char *name){};
    // The calling thread runs the machine's CPU core `index` of `count` from now on (-1: none any more), which share memory
    // all the time: for the host to put them where that is cheap. Optional.
    void (*place)(void *host, int index, unsigned count){};
    // The machine's hardware threads go on a worker each here unless it is asked otherwise, not two on one.
    bool thread_each{};
    // The calling thread's timed waits may end late (its deadlines are polls, not timers): the host need not spin to
    // meet them. Optional.
    void (*lax_sleep)(void *host, bool lax){};
    // Sets up a thread the machine starts on the host, outside the VM (started from a host call), for the VM: its heap
    // registered, so the vCPUs can read what it allocates. Optional; where it is set, the machine may run work there.
    void (*host_thread_setup)(){};
    // Set by the machine: asks its workers to return. The host calls it before the run ends.
    void (*stop)(void *arg){};
    void *stop_arg{};
};
inline cpu_workers g_cpu_workers{};
// The calling thread named (cpu_workers::name) where the host can, once for each change of name.
inline void name_host_thread(const char *name) {
    static thread_local const char *named = nullptr;
    if (!g_cpu_workers.name || named == name) return;
    named = name;
    g_cpu_workers.name(g_cpu_workers.host, name);
}
// The calling thread placed as core `index` of `count` (cpu_workers::place), once for each change.
inline void place_host_thread(int index, unsigned count) {
    static thread_local int placed = -1;
    if (!g_cpu_workers.place || placed == index) return;
    placed = index;
    g_cpu_workers.place(g_cpu_workers.host, index, count);
}
// The host's VM left its guest mid-run (a fault it cannot follow, or a stop whose frame could not end):
// why, else null. The threads that were inside never return, so nothing waits for them. Set by the
// host adapter once and never cleared (the hooks above are, as its VM ends).
inline const char *(*g_guest_abandoned)() = nullptr;
