#pragma once

#include <atomic>
#include <cstring>
#include "helpers/int.h"

namespace NET {

struct link {
    // An Ethernet frame without its FCS is at most 1514 bytes.
    static constexpr u32 frame_limit = 1536, slots = 256;

    struct ring {
        bool push(const u8 *frame, size_t size) {
            const u32 at = head.load(std::memory_order_relaxed);
            if (size > frame_limit || at - tail.load(std::memory_order_acquire) == slots) return false;
            slot &s = slot_array[at % slots];
            s.size = static_cast<u32>(size);
            std::memcpy(s.data, frame, size);
            head.store(at + 1, std::memory_order_release);
            return true;
        }

        const u8 *front(u32 &size) const {
            const u32 at = tail.load(std::memory_order_relaxed);
            if (head.load(std::memory_order_acquire) == at) return nullptr;
            const slot &s = slot_array[at % slots];
            size = s.size;
            return s.data;
        }

        void pop() { tail.store(tail.load(std::memory_order_relaxed) + 1, std::memory_order_release); }
        [[nodiscard]] bool empty() const {
            return head.load(std::memory_order_acquire) == tail.load(std::memory_order_acquire);
        }

    private:
        struct slot {
            u32 size;
            u8 data[frame_limit];
        };
        alignas(64) std::atomic<u32> head{};
        alignas(64) std::atomic<u32> tail{};
        slot slot_array[slots]{};
    };
    ring to_host, to_guest;
    std::atomic<bool> plugged{};
    std::atomic<u32> dns_server{};
};

} // namespace NET
