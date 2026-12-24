#pragma once
// Every host service id, the machines' and the resident runtimes' own. What a duplicate does and
// how a request is checked are each runtime's (set_host_service, call_host_service).
namespace host_memory::service_id {
// The machines' requests, el1::host_service: 0 to 3.
inline constexpr unsigned glide_lfb = 0, nvxx_flush = 1, shot_png = 2, host_call = 3;
inline constexpr unsigned machine_count = 4;
// The resident runtimes' own, 11 to 23: WHP's, and KVM's 15, 18 to 20 and 23.
inline constexpr unsigned runtime_first = 11, runtime_last = 23;
inline constexpr unsigned crt_lifetime = 11, time = 12, code_publish = 13, stdio = 14, reserve = 15,
                          sync = 16, unwind = 17, dynamic = 18, fill = 19, commit = 20,
                          backing_commit = 21, host_commit = 22, host_function = 23;
static_assert(machine_count <= runtime_first);
} // namespace host_memory::service_id
