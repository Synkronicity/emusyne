#pragma once

#include <atomic>
#include <memory>
#include <string>

// The Windows Hypervisor Platform when the PC and the Xbox cannot run without it: why it is not there, and Windows'
// own way to turn its feature on (DISM, elevated by UAC) when the feature is what is off.
namespace whp_setup {

enum class reason { feature_off, restart_pending, firmware_off, hypervisor_off, unknown };

struct facts {
    bool dll = false;             // WinHvPlatform.dll loads from System32
    bool firmware = false;        // virtualization on in the firmware (PF_VIRT_FIRMWARE_ENABLED)
    bool hypervisor = false;      // a hypervisor runs under Windows (CPUID 1, ECX bit 31)
    bool restart_pending = false; // DISM turned the feature on and Windows has not restarted since
};

// A Windows build with the Windows Hypervisor Platform host.
bool supported();
// Test env: EMUSYNE_TEST_WHP_CASE (feature_off, restart_pending, firmware_off or hypervisor_off) has the platform
// taken as unavailable for that reason; the enable and the restart are then only shown, never done.
bool test_unavailable();

// restart_asked_at: when DISM last asked for a restart (unix seconds; 0: never).
facts read_facts(long long restart_asked_at);
reason why(const facts &f);
std::string title(reason r);
// What needs the platform, by the cores this build has: "Xbox", "PC emulation", or both.
std::string heading();
std::string explanation(reason r, const facts &f);
// The button that turns the feature on; offered when the feature is off.
inline constexpr const char *enable_label = "Enable it for me (requires admin permissions)";
bool offers_enable(reason r, const facts &f);

// One line in the log: what the platform needs and what is there. The Windows features' states follow from a thread
// of their own (WMI), so the start does not wait for them.
void log_startup(bool available);

enum class job_state { idle, running, declined, restart_needed, failed };
struct job_status {
    std::atomic<job_state> state{job_state::idle};
    std::atomic<int> exit_code{0};
};
// The thread keeps its status alive: the program may end while Windows still works.
struct job {
    std::shared_ptr<job_status> status = std::make_shared<job_status>();
    job_state state() const { return status->state; }
    int exit_code() const { return status->exit_code; }
    void reset() { if (state() != job_state::running) status->state = job_state::idle; }
};
// UAC, then DISM turning the feature on, on a thread of its own.
void start_enable(job &j);
std::string failure_text(int exit_code);
// Windows restarts (the user chose to); false and why when it cannot.
bool restart_windows(std::string &error);

} // namespace whp_setup
