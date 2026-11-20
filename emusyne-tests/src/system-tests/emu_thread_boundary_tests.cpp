#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <condition_variable>
#include "emu_thread.h"

int main() {
    EmuThread thread;
    std::mutex mutex;
    std::condition_variable cv;
    bool pending = false, completed = false;
    std::atomic<bool> produced{}, serviced{};
    thread.start([&] {
        if (produced.exchange(true)) return;
        std::unique_lock lock(mutex);
        pending = true; cv.notify_all();
        cv.wait(lock, [&] { return completed; });
    }, {}, [&] {
        std::lock_guard lock(mutex);
        if (pending) { completed = true; serviced = true; cv.notify_all(); }
    });
    {
        std::unique_lock lock(mutex);
        cv.wait(lock, [&] { return pending; });
    }
    // Parking must finish a frontend request already waiting on the UI thread;
    // otherwise pause/save/reset could deadlock while a guest LFB call waits.
    {
        EmuThread::Guard guard(thread);
        if (!thread.gui_has_core() || !serviced) std::abort();
    }
    thread.stop();
    std::puts("UI park services the pending guest request before taking core ownership.");
}
