// Exercise UI/owner handoff in a real VM, without a guest disk, and that sampling (forced exits from a
// thread of the profiler's own) leaves the guest's VTimer alone.
#include "el1_host.h"
#include "el1_profile.h"
#include "el1_heap_memory.h"
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <unistd.h>

namespace {
unsigned failures{};
void require(bool ok, const char *message) {
    if (!ok) { ++failures; std::fprintf(stderr, "profile test failed: %s\n", message); }
}

struct probe { uint64_t ctl{}, cval{}, checksum{}; };
int payload(void *opaque) {
    auto &p = *static_cast<probe *>(opaque);
    uint64_t start, now, frequency;
    asm volatile("mrs %0, cntv_ctl_el0" : "=r"(p.ctl));
    asm volatile("mrs %0, cntv_cval_el0" : "=r"(p.cval));
    asm volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    asm volatile("mrs %0, cntvct_el0" : "=r"(start));
    do {
        p.checksum = p.checksum * 1664525 + 1013904223;
        asm volatile("mrs %0, cntvct_el0" : "=r"(now));
    } while (now - start < frequency / 30); // ~33ms, enough for several samples
    return 42;
}

std::string read(const std::filesystem::path &path) {
    std::ifstream f(path);
    return {std::istreambuf_iterator<char>(f), {}};
}
}

int main(int argc, char **argv) {
    namespace fs = std::filesystem;
    const fs::path directory = argc > 1 ? fs::absolute(argv[1]) :
        fs::temp_directory_path() / ("emusyne-profile-test-" + std::to_string(getpid()));
    fs::create_directories(directory);
    if (!el1::heap_memory::initialize()) return 1;
    probe p;
    require(el1::enter(payload, &p) == 42, "unprofiled payload runs");
    const auto original_ctl = p.ctl, original_cval = p.cval;
    require(el1::get_profile_status().state == el1::profile_state::idle, "off by default");
    require(!el1::start_profile("relative.csv"), "reject relative paths");
    require(!el1::start_profile((directory / "invalid.csv").string(), 0), "reject zero Hz");

    const auto cancelled = directory / "cancelled.csv";
    require(el1::start_profile(cancelled.string()), "arm capture");
    el1::stop_profile();
    el1::poll_profile(); // paused owner, no guest instructions
    require(el1::get_profile_status().state == el1::profile_state::idle, "cancel before first frame");
    require(!fs::exists(cancelled), "cancel creates no output");

    uint64_t prior_last{};
    for (unsigned run = 0; run < 2; ++run) {
        const auto path = directory / ("capture-" + std::to_string(run) + ".csv");
        bool accepted{};
        std::thread ui([&] { accepted = el1::start_profile(path.string()); });
        ui.join();
        require(accepted, "UI thread can request a fresh capture");
        require(!el1::start_profile(path.string()), "reject overlapping capture");
        require(el1::enter(payload, &p) == 42, "profiled payload runs");
        require(p.ctl == original_ctl && p.cval == original_cval, "VTimer untouched inside selected payload");
        require(el1::enter(payload, &p) == 42, "second profiled payload runs");
        auto status = el1::get_profile_status();
        require(status.state == el1::profile_state::recording && status.samples > 2, "live sample count published");
        require(run == 0 || status.first_frame > prior_last, "fresh frame interval on repeated capture");
        prior_last = status.last_frame;
        require(!fs::exists(path), "no capture file I/O while recording");
        std::thread stop_ui([] { el1::stop_profile(); el1::poll_profile(); });
        stop_ui.join();
        require(el1::get_profile_status().state == el1::profile_state::stopping, "non-owner cannot operate vCPU");
        el1::poll_profile(); // paused owner can stop without executing another frame
        status = el1::get_profile_status();
        require(status.state == el1::profile_state::complete, "owner saves capture while paused");
        require(status.last_frame == prior_last, "stop does not execute another payload");
        const auto csv = read(path);
        require(csv.starts_with("frame,unix_ns,pc,lr,sp,pstate,late_ns,callers\n"), "raw capture format preserved");
        require(read(path.string() + ".json").find("\"samples\":" + std::to_string(status.samples)) != std::string::npos,
                "metadata sample count matches UI");
        require(!read(path.string() + ".symbols.tsv").empty(), "symbol sidecar saved");
        require(!read(path.string() + ".mapping.json").empty(), "mapping sidecar saved");
        require(el1::enter(payload, &p) == 42, "execution resumes after capture");
        require(p.ctl == original_ctl && p.cval == original_cval, "VTimer untouched after capture");
        require(el1::get_profile_status().samples == status.samples, "sampling remains off after Stop");
    }

    const auto collision = directory / "collision.csv";
    { std::ofstream file(collision); file << "keep me"; }
    require(el1::start_profile(collision.string()), "arm collision test");
    require(el1::enter(payload, &p) == 42, "capture before save failure");
    el1::stop_profile(); el1::poll_profile();
    require(el1::get_profile_status().state == el1::profile_state::failed, "save error reported without aborting emulator");
    require(read(collision) == "keep me", "existing files never overwritten");
    require(el1::enter(payload, &p) == 42 && p.ctl == original_ctl && p.cval == original_cval,
            "VTimer untouched when saving fails");

    require(el1::start_profile((directory / "bounded.csv").string(), 1000, 1), "start bounded capture after failure");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline &&
           el1::get_profile_status().state != el1::profile_state::complete)
        require(el1::enter(payload, &p) == 42, "bounded capture payload runs");
    require(el1::get_profile_status().state == el1::profile_state::complete, "automatic duration limit stops capture");
    require(el1::shutdown(), "owner shutdown succeeds");
    std::printf("EL1 manual profile: failures=%u output=%s\n", failures, directory.c_str());
    return failures ? 1 : 0;
}
