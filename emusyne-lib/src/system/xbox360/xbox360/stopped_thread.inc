PPC::core *core::stopped_thread() {
    for (auto &c : threads)
        if (c.stopped) return &c;
    return nullptr;
}

const char *core::stopped_why() {
    if (!std::atomic_ref<bool>(stop_reported).load(std::memory_order_acquire)) return nullptr;
    const PPC::core *c = stopped_thread();
    return c ? c->stop_reason : nullptr;
}
