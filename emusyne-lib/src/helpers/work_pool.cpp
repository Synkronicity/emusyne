#include "helpers/work_pool.h"

WorkPool g_work_pool;

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOGDI
#define NOMINMAX
#include <windows.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#endif

#ifdef _WIN32
static bool core_allowed(const PROCESSOR_RELATIONSHIP &core) {
    static const DWORD_PTR allowed = [] {
        DWORD_PTR process = 0, system = 0;
        if (GetActiveProcessorGroupCount() != 1 || !GetProcessAffinityMask(GetCurrentProcess(), &process, &system) ||
            !process)
            return ~DWORD_PTR{0};
        return process;
    }();
    return core.GroupCount == 0 || (core.GroupMask[0].Mask & allowed) != 0;
}
#endif

static i32 count_physical_cores() {
#ifdef _WIN32
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (len) {
        std::vector<char> buf(len);
        if (GetLogicalProcessorInformationEx(RelationProcessorCore,
                reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len)) {
            i32 cores = 0; char *p = buf.data();
            while (p < buf.data() + len) {
                auto *info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(p);
                if (info->Relationship == RelationProcessorCore && core_allowed(info->Processor)) cores++;
                p += info->Size;
            }
            if (cores > 0) return cores;
        }
    }
#elif defined(__APPLE__)
    // Apple silicon has no SMT; an Intel Mac's hyperthreads are left out.
    i32 cores = 0;
    size_t size = sizeof cores;
    if (sysctlbyname("hw.physicalcpu", &cores, &size, nullptr, 0) == 0 && cores > 0) return cores;
#elif defined(__aarch64__)
    // No arm64 core we run on has SMT: each hardware thread is a core.
    if (u32 lc = std::thread::hardware_concurrency(); lc > 0) return static_cast<i32>(lc);
#endif
    u32 lc = std::thread::hardware_concurrency();
    return lc > 1 ? static_cast<i32>(lc / 2) : 1;
}

i32 WorkPool::physical_cores() {
    static const i32 cores = count_physical_cores();
    return cores;
}

static i32 count_performance_cores() {
    // On Intel hybrid, E-cores report a lower EfficiencyClass than P-cores. On AMD / any non-hybrid
    // part every core reports class 0.
#ifdef _WIN32
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (len) {
        std::vector<char> buf(len);
        if (GetLogicalProcessorInformationEx(RelationProcessorCore,
                reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len)) {
            i32 counts[256] = {0}; i32 maxcls = 0; char *p = buf.data();
            while (p < buf.data() + len) {
                auto *info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(p);
                if (info->Relationship == RelationProcessorCore && core_allowed(info->Processor)) {
                    i32 cls = info->Processor.EfficiencyClass; // 0..255; higher = more performant
                    counts[cls]++; if (cls > maxcls) maxcls = cls;
                }
                p += info->Size;
            }
            if (counts[maxcls] > 0) return counts[maxcls];
        }
    }
#endif
    return WorkPool::physical_cores();
}

i32 WorkPool::performance_cores() {
    static const i32 cores = count_performance_cores();
    return cores;
}

void WorkPool::set_below_normal(std::thread::native_handle_type h) {
#ifdef _WIN32
    SetThreadPriority(reinterpret_cast<HANDLE>(h), THREAD_PRIORITY_BELOW_NORMAL);
#else
#endif
}
