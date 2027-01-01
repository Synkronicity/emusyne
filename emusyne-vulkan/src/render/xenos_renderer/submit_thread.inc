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
