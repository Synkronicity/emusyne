core::~core() {
    if (xenos_gpu.cp.stop_readers) xenos_gpu.cp.stop_readers();
    if (PPC::store_wake_ctx == this) {
        PPC::store_wake_mask = nullptr;
        PPC::store_wake_ctx = nullptr;
    }
    // A sampler still running (the run ended inside its window): stopped here, on the host.
    if (profile_thread.joinable()) {
        profile_running.store(false, std::memory_order_release);
        profile_thread.join();
    }
    if (stall_thread.joinable()) {
        stall_running.store(false, std::memory_order_release);
        stall_thread.join();
    }
    stop_workers();
    if (ram_in_layer) {
        jsm::g_ram_write_log.detach();
        PPC::host_mmu::teardown();
    }
}
