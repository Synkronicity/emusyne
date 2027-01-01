void xenos_renderer::submit_start() {
    const char *on = test_env("XBOX360_SUBMIT_THREAD");
    if ((on && on[0] == '0') || submits) return;
    submits = std::make_unique<submitter>();
    submitter &s = *submits;
    const VkQueue queue = vk->queue;
    if (const char *r = test_env("XBOX360_RECORD_THREAD"); !r || r[0] != '0') {
        recorder = std::make_unique<command_recorder>();
        recorder->hand_context = &s;
        recorder->hand = [](void *context, VkCommandBuffer cb, const command_recorder::chunk *c) {
            submitter &to = *static_cast<submitter *>(context);
            {
                const std::lock_guard held(to.lock);
                to.queue.push_back({cb, VK_NULL_HANDLE, c, {}, {}});
            }
            to.wake.notify_one();
        };
        if (!command_recording::add(recorder.get())) recorder.reset();
    }
    s.thread = std::thread([this, &s, queue] {
#if defined(__APPLE__)
        pthread_setname_np("xenos-submit");
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#elif defined(__linux__)
        pthread_setname_np(pthread_self(), "xenos-submit");
#endif
        std::unique_lock held(s.lock);
        for (;;) {
            s.wake.wait(held, [&s] { return s.stop || !s.queue.empty(); });
            if (s.queue.empty()) return;
            submitter::item next = std::move(s.queue.front());
            s.queue.pop_front();
            s.busy = true;
            held.unlock();
            if (next.run) {
                command_recorder::run(next.cb, *next.run);
                held.lock();
                s.busy = false;
                if (s.queue.empty()) s.idle.notify_all();
                continue;
            }
            if (!next.done.empty()) recorder->give_back(std::move(next.done));
            for (auto &k : next.kept)
                if (let_go) let_go(std::move(k));
            next.kept.clear();
            const VkCommandBuffer cb = next.cb;
            const VkFence fence = next.fence;
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1;
            si.pCommandBuffers = &cb;
            VkResult r;
            {
                const std::lock_guard queue_held(queue_lock);
                r = vkQueueSubmit(queue, 1, &si, fence);
                // Failed: the fence signalled by an empty submission where it can be (retire waits on
                // it), the error reported at the next batch. (Not on a lost device: wait_fence.)
                if (r != VK_SUCCESS && !vk->lost(r, "vkQueueSubmit")) vkQueueSubmit(queue, 0, nullptr, fence);
            }
            submitted.fetch_add(1);
            if (fences->passed) fences->passed();
            held.lock();
            s.busy = false;
            if (r != VK_SUCCESS && s.error.empty())
                s.error = "xenos renderer: a batch's submission failed (VkResult " + std::to_string(static_cast<int>(r)) + ")";
            s.idle.notify_all(); // (await_submitted waits for this batch alone)
        }
    });
}

void xenos_renderer::submit_stop() {
    if (!submits) return;
    {
        const std::lock_guard held(submits->lock);
        submits->stop = true;
    }
    submits->wake.notify_all();
    submits->thread.join();
    if (recorder) command_recording::remove(recorder.get());
    recorder.reset();
    submits.reset();
}

bool xenos_renderer::fence_lost(VkFence fence) {
    if (vk->lost(vkGetFenceStatus(device, fence), "vkGetFenceStatus")) return true;
    const std::lock_guard queue_held(queue_lock);
    return vk->lost(vkQueueSubmit(vk->queue, 0, nullptr, VK_NULL_HANDLE), "vkQueueSubmit");
}

void xenos_renderer::end_oneshot(VkCommandBuffer cb) {
    const std::lock_guard queue_held(queue_lock);
    vk->end_oneshot(cb);
}

bool xenos_renderer::wait_fence(VkFence fence) {
    for (;;) {
        const VkResult r = vkWaitForFences(device, 1, &fence, VK_TRUE, 250'000'000);
        if (r == VK_SUCCESS) return true;
        if (vk->lost(r, "vkWaitForFences") || r != VK_TIMEOUT) return false;
        if (fence_lost(fence)) return false;
    }
}

void xenos_renderer::helpers_finish() {
    const auto from = std::chrono::steady_clock::now();
    helpers->finish();
    job_now.helpers_ns += ns_since(from);
}

void xenos_renderer::queue_idle() {
    const auto from = std::chrono::steady_clock::now();
    submit_drain();
    {
        const std::lock_guard queue_held(queue_lock);
        if (const VkResult r = vkQueueSubmit(vk->queue, 0, nullptr, idle_fence); r != VK_SUCCESS) {
            vk->lost(r, "vkQueueSubmit");
            return;
        }
    }
    if (wait_fence(idle_fence)) vkResetFences(device, 1, &idle_fence);
    job_now.parts_ns += ns_since(from);
}

void xenos_renderer::part_done(u32 which) {
    if (!std::exchange(part_fence_used[which], false)) return;
    const auto from = std::chrono::steady_clock::now();
    await_submitted(part_handed[which], UINT64_MAX);
    if (wait_fence(part_fences[which])) vkResetFences(device, 1, &part_fences[which]);
    job_now.parts_ns += ns_since(from);
}

// Every batch handed over submitted: before anything else is submitted to the queue.
void xenos_renderer::submit_drain() {
    if (!submits) return;
    std::unique_lock held(submits->lock);
    submits->idle.wait(held, [this] { return submits->queue.empty() && !submits->busy; });
}

// What was handed over up to that number submitted, waited for up to that long; false: not yet. Before it is, a submission's fence
// is vkQueueSubmit's alone, on the submissions' thread (Vulkan has the fence given to a submission synchronised by the caller): neither asked nor waited on.
bool xenos_renderer::await_submitted(u64 number, u64 timeout_ns) {
    const auto there = [&] { return submitted.load() >= number; };
    if (!submits || there()) return true;
    if (!timeout_ns) return false;
    std::unique_lock held(submits->lock);
    if (timeout_ns != UINT64_MAX) return submits->idle.wait_for(held, std::chrono::nanoseconds(timeout_ns), there);
    submits->idle.wait(held, there);
    return true;
}

VkCommandBuffer xenos_renderer::begin_batch(in_flight &slot, u32 part) {
    const auto begin = [](VkCommandBuffer to) {
        vkResetCommandBuffer(to, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(to, &bi);
    };
    const VkCommandBuffer cb = part ? slot.more[part - 1] : slot.cb;
    if (!part) drop_batch(); // (one left by a failure)
    if (recorder) recorder->begin(cb), recorder->put(begin);
    else begin(cb);
    return cb;
}

xenos_renderer::side_thread::~side_thread() {
    {
        const std::lock_guard held(lock);
        stopping = true;
    }
    wake.notify_one();
    if (thread.joinable()) thread.join();
}

void xenos_renderer::side_thread::run(std::function<void()> &&what) {
    if (!thread.joinable())
        thread = std::thread([this] {
#if defined(__APPLE__)
            pthread_setname_np("xenos-beside");
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#elif !defined(_WIN32)
            pthread_setname_np(pthread_self(), "xenos-beside");
#endif
            std::unique_lock held(lock);
            for (;;) {
                wake.wait(held, [this] { return stopping || job; });
                if (!job) return;
                const std::function<void()> mine = std::exchange(job, nullptr);
                busy = true;
                held.unlock();
                mine();
                held.lock();
                busy = false;
                done.notify_one();
            }
        });
    {
        const std::lock_guard held(lock);
        job = std::move(what);
    }
    wake.notify_one();
}

// (Not begun yet: done here.)
void xenos_renderer::side_thread::wait() {
    std::unique_lock held(lock);
    if (const std::function<void()> mine = std::exchange(job, nullptr)) {
        held.unlock();
        mine();
        return;
    }
    done.wait(held, [this] { return !busy; });
}

void xenos_renderer::drop_batch() {
    if (!recorder || !recorder->recording()) return;
    auto chunks = recorder->end();
    submit_drain();
    recorder->give_back(std::move(chunks));
    kept_for_batch.clear();
}

bool xenos_renderer::submit(VkCommandBuffer cb, VkFence fence, std::string &error) {
    if (!submits) {
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        VkResult r;
        {
            const std::lock_guard queue_held(queue_lock);
            r = vkQueueSubmit(vk->queue, 1, &si, fence);
        }
        if (r == VK_SUCCESS) return true;
        error = vk->lost(r, "vkQueueSubmit") ? "xenos renderer: " + vk->lost_message() : "xenos renderer: a batch's submission failed";
        return false;
    }
    command_recorder::chunk_list chunks;
    if (recorder && recorder->records(cb)) chunks = recorder->end();
    {
        std::unique_lock held(submits->lock);
        if (!submits->error.empty()) {
            error = submits->error;
            submits->idle.wait(held, [this] { return submits->queue.empty() && !submits->busy; });
            kept_for_batch.clear();
            return false;
        }
        submits->queue.push_back({cb, fence, nullptr, std::move(chunks), std::exchange(kept_for_batch, {})});
    }
    ++handed;
    submits->wake.notify_one();
    return true;
}
