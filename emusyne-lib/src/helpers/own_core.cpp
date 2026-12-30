#include "helpers/own_core.h"

#if defined(__linux__) && !defined(__ANDROID__)
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <vector>

#include "helpers/int.h"
#include "helpers/test_env.h"

namespace {
// A small file's text, its length (0: none).
size_t read_file(const char *path, char *text, size_t size) {
    const int f = ::open(path, O_RDONLY | O_CLOEXEC);
    if (f < 0) return 0;
    const ssize_t n = ::read(f, text, size - 1);
    ::close(f);
    text[n > 0 ? n : 0] = 0;
    return n > 0 ? static_cast<size_t>(n) : 0;
}

// The core to keep and the rest, of the processors this process may use: false where they are not ones to do this on.
bool choose_core(cpu_set_t &whole, cpu_set_t &kept, cpu_set_t &others) {
    CPU_ZERO(&whole);
    if (sched_getaffinity(0, sizeof whole, &whole)) return false;
    std::vector<cpu_set_t> cores;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, &whole)) continue;
        if (std::any_of(cores.begin(), cores.end(), [&](const cpu_set_t &c) { return CPU_ISSET(cpu, &c); })) continue;
        char path[96], list[64];
        std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", cpu);
        if (!read_file(path, list, sizeof list)) return false;
        cpu_set_t core;
        CPU_ZERO(&core);
        for (const char *at = list; *at && *at != '\n';) { // "0-1" or "0,4"
            char *end;
            const long a = std::strtol(at, &end, 10);
            if (end == at) return false;
            long b = a;
            if (*end == '-') at = end + 1, b = std::strtol(at, &end, 10);
            for (long k = a; k <= b && k < CPU_SETSIZE; ++k) CPU_SET(static_cast<int>(k), &core);
            at = *end == ',' ? end + 1 : end;
        }
        cpu_set_t ours;
        CPU_AND(&ours, &core, &whole);
        if (CPU_COUNT(&core) != 2 || CPU_COUNT(&ours) != 2) return false;
        cores.push_back(core);
    }
    if (cores.size() < 3 || cores.size() > 6) return false;
    kept = cores.front();
    CPU_XOR(&others, &whole, &kept);
    return true;
}

struct task {
    char name[32]{};
    u64 ticks{};    // its processor time so far
    double share{}; // of one processor, over the last round
};

// This process's threads and their processor time.
void read_tasks(std::map<pid_t, task> &tasks, double seconds) {
    static const double tick = 1.0 / static_cast<double>(::sysconf(_SC_CLK_TCK));
    std::map<pid_t, task> now;
    DIR *const d = ::opendir("/proc/self/task");
    if (!d) return;
    while (const dirent *e = ::readdir(d)) {
        const pid_t id = static_cast<pid_t>(std::atol(e->d_name));
        if (id <= 0) continue;
        char path[64], text[512];
        std::snprintf(path, sizeof path, "/proc/self/task/%d/stat", id);
        if (!read_file(path, text, sizeof text)) continue;
        // id (name) state, ten fields, then its time in user mode (a guest's too) and in the kernel
        const char *open = std::strchr(text, '('), *close = std::strrchr(text, ')');
        unsigned long long user = 0, system = 0;
        if (!open || !close || std::sscanf(close + 1, " %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &user, &system) != 2) continue;
        task t;
        std::snprintf(t.name, sizeof t.name, "%.*s", static_cast<int>(std::min<ptrdiff_t>(close - open - 1, 31)), open + 1);
        t.ticks = user + system;
        if (const auto was = tasks.find(id); was != tasks.end() && t.ticks >= was->second.ticks) t.share = static_cast<double>(t.ticks - was->second.ticks) * tick / seconds;
        now.emplace(id, t);
    }
    ::closedir(d);
    tasks.swap(now);
}
} // namespace

void own_core::start(std::string name) {
    stop();
    const char *const e = test_env("EMUSYNE_OWN_CORE");
    const bool always = e && e[0] == '1';
    cpu_set_t whole, kept, others;
    if ((e && e[0] == '0') || !choose_core(whole, kept, others)) return;
    quit = false;
    thread = std::thread([this, name = std::move(name), always, whole, kept, others] {
        pthread_setname_np(pthread_self(), "own-core");
        using clock = std::chrono::steady_clock;
        std::map<pid_t, task> tasks;
        const auto is_it = [&](const task &t) { return !std::strncmp(t.name, name.c_str(), std::min<size_t>(name.size(), 15)); };
        // Every thread's processors: those started since too.
        const auto place = [&](bool apart) {
            for (const auto &[id, t] : tasks) sched_setaffinity(id, sizeof(cpu_set_t), !apart ? &whole : is_it(t) ? &kept : &others);
        };
        bool on = false;
        u32 rounds = 0; // those in a row that said to change
        u64 times = 0;
        auto last = clock::now();
        for (;;) {
            {
                std::unique_lock guard(lock);
                if (wake.wait_for(guard, std::chrono::seconds(1), [this] { return quit; })) break;
            }
            const auto now = clock::now();
            read_tasks(tasks, std::max(0.01, std::chrono::duration<double>(now - last).count()));
            last = now;
            double its = -1, most = 0;
            for (const auto &[id, t] : tasks)
                if (is_it(t)) its = std::max(its, t.share);
                else most = std::max(most, t.share);
            // Apart it is quicker, and those that wait for it have more to do: only a thread with no time left of its own counts then.
            const bool wanted = its >= 0 && (always || (on ? its >= 0.5 && !(most > 0.95 && most > its + 0.1) : its >= 0.7 && its >= most));
            rounds = wanted == on ? 0 : rounds + 1;
            if (rounds >= 2) {
                on = wanted, rounds = 0;
                if (++times <= 8)
                    std::fprintf(stderr, "[own core] %s: %s (busy %.0f%%, the next %.0f%%)%s\n", name.c_str(), on ? "a core to itself" : "none", 100 * its, 100 * most,
                                 times == 8 ? "; no more of these said" : "");
                if (!on) place(false);
            }
            if (on) place(true);
        }
        if (on) read_tasks(tasks, 1), place(false);
    });
}

void own_core::stop() {
    {
        const std::lock_guard guard(lock);
        quit = true;
    }
    wake.notify_all();
    if (thread.joinable()) thread.join();
}
#else
void own_core::start(std::string) {}
void own_core::stop() {}
#endif
