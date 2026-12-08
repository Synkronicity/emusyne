#pragma once

// A function run on the host, outside the VM: where a machine runs at EL1 it cannot start a thread
// or free host memory itself (cpu_workers.h). The host's runner sets the hook when it runs one at
// EL1; null in process mode, where the function is called directly.
inline void (*g_host_call)(int (*fn)(void *), void *context){};
inline void host_call(int (*fn)(void *), void *context) {
    if (g_host_call) g_host_call(fn, context);
    else fn(context);
}
// The host's per-vCPU sampler (el1::vcpu_sampling) where the runner has one: on with a machine's
// profile, off as it ends.
inline void (*g_vcpu_sampling)(bool on){};
