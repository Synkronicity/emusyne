#include "profiler.h"

#if DC_JIT_PROFILE
#include <vector>
#include <mutex>
#include <atomic>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <string>
#include <map>
#if defined(_WIN32)
  #ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
  #endif
  #ifndef NOMINMAX
  #define NOMINMAX
  #endif
  #include <windows.h>
  #include <dbghelp.h>
  #include <tlhelp32.h>
#else
  #include <dlfcn.h>
  #include <csignal>
  #include <sys/time.h>
  #include <execinfo.h>
  #if defined(__APPLE__)
    #include <sys/ucontext.h>
  #else
    #include <ucontext.h>
  #endif
#endif

namespace SH4 { namespace sh4_jitprof {
namespace {
struct blk_rec { uintptr_t addr; uint32_t pc; uint16_t n; uint64_t samples; };
std::vector<blk_rec> g_recs;
std::mutex g_mtx;
std::atomic<bool> g_started{false};

constexpr size_t SAMP_CAP = 1u << 18;
constexpr i32 MAXF = 48;
uintptr_t *g_frames = nullptr;
uint8_t *g_flen = nullptr;
uint32_t *g_stid = nullptr;
std::atomic<size_t> g_samp_n{0};
uintptr_t g_module_base = 0;
uintptr_t g_module_end = 0;

constexpr uint32_t TARGET_PCS[] = {
    0x8c2247f8, 0x8c224800, 0x8c224818, 0x8c03cc68, 0x8c0ba50e,
    0x8c03aa46, 0x8c009e30, 0x8c075200, 0x8c0084f0, 0x8c24145c,
    0x8c02ae98,
};
std::vector<uint32_t> g_ir_dumped;

#if defined(_WIN32)
std::atomic<bool> g_stop{false};
HANDLE g_emu = nullptr, g_sampler = nullptr;
DWORD WINAPI sampler_main(LPVOID) {
#if DC_PROF_DELAY_MS > 0
    Sleep(static_cast<DWORD>(DC_PROF_DELAY_MS));
#endif
    constexpr i32 MAXT = 64;
    HANDLE thread_handles[MAXT];
    DWORD thread_ids[MAXT];
    i32 thread_count = 0;
    DWORD self_id = GetCurrentThreadId(), process_id = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 entry;
        entry.dwSize = sizeof entry;
        for (BOOL ok = Thread32First(snap, &entry); ok && thread_count < MAXT; ok = Thread32Next(snap, &entry)) {
            if (entry.th32OwnerProcessID != process_id || entry.th32ThreadID == self_id) continue;
            HANDLE thread_handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, entry.th32ThreadID);
            if (thread_handle) {
                thread_handles[thread_count] = thread_handle;
                thread_ids[thread_count] = entry.th32ThreadID;
                thread_count++;
            }
        }
        CloseHandle(snap);
    }
    while (!g_stop.load(std::memory_order_relaxed)) {
        Sleep(1);
        for (i32 t = 0; t < thread_count && !g_stop.load(std::memory_order_relaxed); t++) {
            size_t idx = g_samp_n.load(std::memory_order_relaxed);
            if (idx >= SAMP_CAP) {
                g_stop.store(true);
                break;
            }
            if (SuspendThread(thread_handles[t]) == (DWORD)-1) continue;
            CONTEXT context;
            context.ContextFlags = CONTEXT_FULL;
            i32 frame_count = 0;
            if (GetThreadContext(thread_handles[t], &context)) {
                uintptr_t *slot = &g_frames[idx * MAXF];
                CONTEXT unwound = context;
                while (frame_count < MAXF) {
                    uintptr_t pc = static_cast<uintptr_t>(unwound.Rip);
                    if (!pc) break;
                    slot[frame_count++] = pc;
                    DWORD64 base = 0;
                    PRUNTIME_FUNCTION function_entry = RtlLookupFunctionEntry(unwound.Rip, &base, nullptr);
                    if (!function_entry) break;
                    PVOID handler_data = nullptr;
                    DWORD64 establisher_frame = 0;
                    KNONVOLATILE_CONTEXT_POINTERS nonvolatile_ptrs{};
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, unwound.Rip, function_entry, &unwound, &handler_data, &establisher_frame, &nonvolatile_ptrs);
                    if (!unwound.Rip || unwound.Rip == pc) break;
                }
            }
            ResumeThread(thread_handles[t]);
            if (frame_count) {
                g_flen[idx] = static_cast<uint8_t>(frame_count);
                g_stid[idx] = thread_ids[t];
                g_samp_n.store(idx + 1, std::memory_order_release);
            }
        }
    }
    for (i32 t = 0; t < thread_count; t++) CloseHandle(thread_handles[t]);
    return 0;
}

void start_sampler() {
    g_sampler = CreateThread(nullptr, 0, sampler_main, nullptr, 0, nullptr);
}

void stop_sampler() {
    g_stop.store(true);
    if (g_sampler) {
        WaitForSingleObject(g_sampler, 2000);
        CloseHandle(g_sampler);
        g_sampler = nullptr;
    }
}
#else
void on_sigprof(i32, siginfo_t *, void *) {
    size_t idx = g_samp_n.load(std::memory_order_relaxed);
    if (idx >= SAMP_CAP) return;
    void *return_addrs[MAXF];
    i32 frame_count = backtrace(return_addrs, MAXF); // leaf-first; async-signal-safe on macOS/Linux
    if (frame_count <= 0) return;
    uintptr_t *slot = &g_frames[idx * MAXF];
    for (i32 k = 0; k < frame_count && k < MAXF; k++) slot[k] = reinterpret_cast<uintptr_t>(return_addrs[k]);
    g_flen[idx] = static_cast<uint8_t>(frame_count < MAXF ? frame_count : MAXF);
    g_samp_n.store(idx + 1, std::memory_order_release);
}

void start_sampler() {
    struct sigaction action;
    std::memset(&action, 0, sizeof action);
    action.sa_sigaction = on_sigprof;
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&action.sa_mask);
    sigaction(SIGPROF, &action, nullptr);
    struct itimerval timer;
    std::memset(&timer, 0, sizeof timer);
    timer.it_interval.tv_usec = 1000;
    timer.it_value.tv_usec = 1000;
    setitimer(ITIMER_PROF, &timer, nullptr);
}

void stop_sampler() {
    struct itimerval disarmed;
    std::memset(&disarmed, 0, sizeof disarmed);
    setitimer(ITIMER_PROF, &disarmed, nullptr);
}
#endif

void dump() {
    stop_sampler();
    std::lock_guard<std::mutex> lock(g_mtx);
    size_t taken = std::min(g_samp_n.load(), SAMP_CAP);
    if (!taken || g_recs.empty()) {
        std::fflush(stderr);
        return;
    }

    std::vector<uintptr_t> block_addrs;
    block_addrs.reserve(g_recs.size());
    for (auto &r : g_recs) block_addrs.push_back(r.addr);
    std::sort(block_addrs.begin(), block_addrs.end());
    auto is_jit = [&](uintptr_t pc) -> bool {
        auto it = std::upper_bound(block_addrs.begin(), block_addrs.end(), pc);
        return it != block_addrs.begin() && pc - *(it - 1) < (1u << 16);
    };
    auto frame_token = [&](uintptr_t pc) -> std::string {
        if (is_jit(pc)) return "[JIT]";
#if defined(_WIN32)
        if (pc >= g_module_base && pc < g_module_end) {
            char rva_text[24];
            std::snprintf(rva_text, sizeof rva_text, "0x%llx", (unsigned long long)(pc - g_module_base));
            return rva_text;
        }
        return "[ext]";
#else
        Dl_info info;
        if (dladdr(reinterpret_cast<void *>(pc), &info) && info.dli_sname && *info.dli_sname) return info.dli_sname;
        return "[ext]";
#endif
    };

    std::map<std::string, uint64_t> folded;
    std::map<uint32_t, uint64_t> thread_samples, thread_jit_leaves;
    uint64_t leaf_in_jit = 0;
    for (size_t s = 0; s < taken; s++) {
        i32 frame_count = g_flen[s];
        if (frame_count <= 0) continue;
        uintptr_t *frames = &g_frames[s * MAXF];
        uint32_t thread_id = g_stid ? g_stid[s] : 0;
        thread_samples[thread_id]++;
        bool leaf_in_jit_block = is_jit(frames[0]);
        if (leaf_in_jit_block) {
            leaf_in_jit++;
            thread_jit_leaves[thread_id]++;
        }
        char thread_tag[16];
        std::snprintf(thread_tag, sizeof thread_tag, "T%u", thread_id);
        std::string key = thread_tag, prev;
        for (i32 k = frame_count - 1; k >= 0; k--) {
            std::string token = frame_token(frames[k]);
            if (token == prev) continue;
            prev = token;
            key += ';';
            key += token;
        }
        folded[key]++;
    }

    const char *out_path = "jitprof_folded.txt";
    if (FILE *out_file = std::fopen(out_path, "wb")) {
        for (auto &kv : folded) std::fprintf(out_file, "%s %llu\n", kv.first.c_str(), (unsigned long long)kv.second);
        std::fclose(out_file);
    }
    std::fprintf(stderr,
        "\n[jitprof] %zu stack samples -- leaf in JIT block %llu (%.1f%%), elsewhere %llu (%.1f%%)\n"
        "          folded -> %s  (%zu unique stacks)   exe base=0x%llx size=0x%llx\n"
        "          symbolize (Windows): llvm-symbolizer --obj=<exe>  on each 0x<RVA> token\n",
        taken, (unsigned long long)leaf_in_jit, 100.0 * (f64)leaf_in_jit / (f64)taken,
        (unsigned long long)(taken - leaf_in_jit), 100.0 * (f64)(taken - leaf_in_jit) / (f64)taken,
        out_path, folded.size(), (unsigned long long)g_module_base, (unsigned long long)(g_module_end - g_module_base));
    for (auto &kv : thread_samples)
        std::fprintf(stderr, "          T%-6u %7llu samples (%.1f%%)  leaf-in-JIT %.1f%%\n",
                     kv.first, (unsigned long long)kv.second, 100.0 * (f64)kv.second / (f64)taken,
                     kv.second ? 100.0 * (f64)thread_jit_leaves[kv.first] / (f64)kv.second : 0.0);
    std::fflush(stderr);
}
} // anonymous namespace

void register_block(void *code, uint32_t guest_pc, uint16_t n_insns) {
    std::lock_guard<std::mutex> lock(g_mtx);
    g_recs.push_back(blk_rec{reinterpret_cast<uintptr_t>(code), guest_pc, n_insns, 0});
}

bool want_ir_dump(uint32_t guest_pc) {
    bool is_target = false;
    for (uint32_t t : TARGET_PCS) if (t == guest_pc) {
        is_target = true;
        break;
    }
    if (!is_target) return false;
    std::lock_guard<std::mutex> lock(g_mtx);
    if (std::find(g_ir_dumped.begin(), g_ir_dumped.end(), guest_pc) != g_ir_dumped.end()) return false;
    g_ir_dumped.push_back(guest_pc);
    return true;
}

void start() {
    if (g_started.exchange(true)) return;
    g_frames = new uintptr_t[SAMP_CAP * MAXF];
    g_flen = new uint8_t[SAMP_CAP];
    g_stid = new uint32_t[SAMP_CAP];
#if defined(_WIN32)
    g_module_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    {
        auto dos_header = reinterpret_cast<IMAGE_DOS_HEADER *>(g_module_base);
        auto nt_headers = reinterpret_cast<IMAGE_NT_HEADERS *>(g_module_base + dos_header->e_lfanew);
        g_module_end = g_module_base + nt_headers->OptionalHeader.SizeOfImage;
    }
#else
    {
        Dl_info info;
        if (dladdr(reinterpret_cast<void *>(&start_sampler), &info)) g_module_base = reinterpret_cast<uintptr_t>(info.dli_fbase);
    }
#endif
    start_sampler();
    std::atexit(dump);
}
} } // namespace SH4::sh4_jitprof
#endif // DC_JIT_PROFILE
