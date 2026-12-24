#pragma once

#include <mutex>

#if defined(__linux__) && defined(__x86_64__)
#include <immintrin.h>
#endif

// A lock held for microseconds and wanted by several threads at once, for which sleeping is dear: inside KVM's VM a mutex's sleep
// and its wake each leave the VM (some 10 us, and the holder pays for the wake). Tried for about as long first. Elsewhere it is
// the mutex as it is: WHP's runtime has mutexes of its own, and macOS's spin by themselves.
template<class M> struct patient_lock {
    void lock() {
#if defined(__linux__) && defined(__x86_64__)
        for (unsigned n = 0; n < 600; ++n) { // (a PAUSE is some 65 cycles on Zen 2, 140 on later Intel)
            if (inner.try_lock()) return;
            _mm_pause();
            _mm_pause();
        }
#endif
        inner.lock();
    }
    bool try_lock() { return inner.try_lock(); }
    void unlock() { inner.unlock(); }
    M inner;
};
