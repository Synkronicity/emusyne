#pragma once
// A batch's Vulkan commands, put down by the render worker and made by the submissions' thread: the driver's part of a draw is
// a sixth of the worker's time where a picture has thousands (Red Dead Redemption's town: 6,400), and the one thread that needs
// it is the one the picture waits for.
//
// put() keeps a small callable and what it points at in chunks, in order; run() makes the calls. State set again to what it is
// already is left out (each draw sets all of it). The calls themselves: xenos_recorder_calls_vk.h.
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <vector>

#include "helpers/int.h"
#include "render/vk_dispatch.h"

class command_recorder {
public:
    static constexpr size_t CHUNK = 64 * 1024;
    struct chunk {
        alignas(16) u8 bytes[CHUNK];
        size_t used{};
    };
    using chunk_list = std::vector<std::unique_ptr<chunk>>;
    // A full chunk of the batch, to be run in order (called by put).
    void (*hand)(void *context, VkCommandBuffer cb, const chunk *c){};
    void *hand_context{};

    void begin(VkCommandBuffer buffer) {
        cb = buffer, state = {};
        next_chunk();
    }
    // The rest handed over: the batch's chunks, for whoever runs them to give back once run.
    chunk_list end() {
        if (now) hand(hand_context, cb, now);
        cb = VK_NULL_HANDLE, now = nullptr;
        return std::move(batch);
    }
    void give_back(chunk_list &&list) {
        const std::lock_guard held(spare_lock);
        for (auto &c : list)
            if (spare.size() < 256) spare.push_back(std::move(c));
        list.clear();
    }
    [[nodiscard]] bool records(VkCommandBuffer buffer) const { return cb && buffer == cb; }
    [[nodiscard]] bool recording() const { return cb != VK_NULL_HANDLE; }

    template <typename F> void put(const F &f) {
        static_assert(std::is_trivially_copyable_v<F> && alignof(F) <= 16);
        struct entry : head {
            F call;
        };
        auto *e = static_cast<entry *>(take(sizeof(entry)));
        e->size = round(sizeof(entry));
        e->run = [](VkCommandBuffer to, const head *h) { static_cast<const entry *>(h)->call(to); };
        std::memcpy(static_cast<void *>(&e->call), &f, sizeof f);
    }
    // `count` of what `from` points at, for a call put after it.
    template <typename T> const T *keep(const T *from, size_t count) {
        static_assert(std::is_trivially_copyable_v<T> && alignof(T) <= 16);
        if (!from || !count) return nullptr;
        const size_t bytes = sizeof(T) * count;
        auto *h = static_cast<head *>(take(sizeof(head) + bytes));
        h->run = nullptr, h->size = round(sizeof(head) + bytes);
        void *const to = h + 1;
        std::memcpy(to, from, bytes);
        return static_cast<const T *>(to);
    }
    static void run(VkCommandBuffer to, const chunk &c) {
        for (size_t at = 0; at < c.used;) {
            const auto *h = reinterpret_cast<const head *>(c.bytes + at);
            if (h->run) h->run(to, h);
            at += h->size;
        }
    }

    // What the batch's draws have set (each known once set; a pipeline of another kind forgets all of it).
    struct {
        VkPipeline pipeline{};
        VkBuffer indices{};
        VkViewport viewport{};
        VkRect2D scissor{};
        std::array<float, 4> blend{};
        std::array<float, 3> bias{};
        std::array<std::array<u32, 2>, 3> stencil{}; // reference, compare mask, write mask by face
        std::array<u8, 3> stencil_set{};
        bool viewport_set{}, scissor_set{}, blend_set{}, bias_set{};
    } state;
    void forget_state() { state = {}; }

private:
    struct alignas(16) head {
        void (*run)(VkCommandBuffer, const head *);
        size_t size;
    };
    static constexpr size_t round(size_t n) { return (n + 15) & ~size_t{15}; }
    void *take(size_t bytes) {
        bytes = round(bytes);
        if (bytes > CHUNK) std::abort(); // (no caller has as much: vkCmdUpdateBuffer's most is 64 KB, ours a few hundred bytes)
        if (now->used + bytes > CHUNK) {
            hand(hand_context, cb, now);
            next_chunk();
        }
        void *const at = now->bytes + now->used;
        now->used += bytes;
        return at;
    }
    void next_chunk() {
        std::unique_ptr<chunk> c;
        {
            const std::lock_guard held(spare_lock);
            if (!spare.empty()) c = std::move(spare.back()), spare.pop_back();
        }
        if (!c) c.reset(new chunk);
        c->used = 0;
        now = c.get();
        batch.push_back(std::move(c));
    }
    VkCommandBuffer cb{};
    chunk *now{};
    chunk_list batch;
    std::mutex spare_lock;
    chunk_list spare;
};
