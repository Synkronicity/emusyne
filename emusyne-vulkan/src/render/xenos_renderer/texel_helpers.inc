// Threads that turn textures' bytes into the host's texels while the render thread records the batch that draws with them: each
// fills a staging buffer of its own, all of them done before the batch is submitted (finish, which works on them too).
// XBOX360_DECODE_THREADS=n (2 where the host has 8 threads or more, else none: the render thread does them as it comes to them).
struct xenos_renderer::texel_helpers {
    std::mutex lock;
    std::condition_variable work, idle;
    std::deque<std::function<void()>> queue;
    u32 running{};
    bool over{};
    std::vector<std::thread> threads;
    u64 jobs{};
    explicit texel_helpers(u32 n) {
        for (u32 i = 0; i < n; ++i)
            threads.emplace_back([this] {
                std::unique_lock held(lock);
                for (;;) {
                    work.wait(held, [&] { return over || !queue.empty(); });
                    if (over) return;
                    one(held);
                }
            });
    }
    ~texel_helpers() {
        {
            const std::lock_guard held(lock);
            over = true;
        }
        work.notify_all();
        for (auto &t : threads) t.join();
    }
    void one(std::unique_lock<std::mutex> &held) {
        const auto f = std::move(queue.front());
        queue.pop_front();
        ++running;
        held.unlock();
        f();
        held.lock();
        if (!--running && queue.empty()) idle.notify_all();
    }
    void put(std::function<void()> f) {
        if (threads.empty()) return f();
        {
            const std::lock_guard held(lock);
            queue.push_back(std::move(f));
            ++jobs;
        }
        work.notify_one();
    }
    bool busy() {
        const std::lock_guard held(lock);
        return running || !queue.empty();
    }
    void finish() {
        std::unique_lock held(lock);
        while (!queue.empty()) one(held);
        idle.wait(held, [&] { return !running && queue.empty(); });
    }
};
