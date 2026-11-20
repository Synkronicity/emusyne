#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
#ifndef _WIN32
namespace {
volatile std::sig_atomic_t frame_gate_releases{};
frame_gate *active_frame_gate{};
void frame_gate_release(i32) {
    frame_gate_releases = frame_gate_releases + 1;
}
}
#endif

void frame_gate::close() {
    if (!ready) return;
#ifndef _WIN32
    if (active_frame_gate == this) {
        if (sigaction(SIGUSR1, &previous_action, nullptr) != 0) {
            perror("[pc-frame-gate] restore signal handler");
            std::abort();
        }
        active_frame_gate = nullptr;
    }
#endif
    fclose(ready);
    ready = nullptr;
    hash_ram = false;
}

frame_gate::~frame_gate() { close(); }

void frame_gate::configure(const std::string &path, bool ram_hash) {
    close();
    if (path.empty()) {
        if (ram_hash) {
            std::fprintf(stderr, "[pc-frame-gate] RAM hashing requires a ready-stream path\n");
            std::abort();
        }
        return;
    }
#ifdef _WIN32
    std::fprintf(stderr, "[pc-frame-gate] unsupported on Windows\n");
    std::abort();
#else
    if (active_frame_gate) {
        std::fprintf(stderr, "[pc-frame-gate] only one PC may own the process signal gate\n");
        std::abort();
    }
    struct sigaction action{};
    action.sa_handler = frame_gate_release;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    frame_gate_releases = consumed = 0;
    if (sigaction(SIGUSR1, &action, &previous_action) != 0) {
        perror("[pc-frame-gate] sigaction");
        std::abort();
    }
    active_frame_gate = this;
    ready = fopen(path.c_str(), "w");
    if (!ready) {
        perror("[pc-frame-gate] ready stream");
        std::abort();
    }
    setvbuf(ready, nullptr, _IOLBF, 0);
    hash_ram = ram_hash;
#endif
}

void frame_gate::wait(u64 frame, u64 master_cycles) {
    if (!ready) return;
#ifndef _WIN32
    const std::sig_atomic_t wanted = consumed + 1;
    fprintf(ready, "frame=%llu mcyc=%llu\n",
            static_cast<unsigned long long>(frame),
            static_cast<unsigned long long>(master_cycles));
    fflush(ready);
    while (frame_gate_releases < wanted)
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    consumed = wanted;
#endif
}
#endif

