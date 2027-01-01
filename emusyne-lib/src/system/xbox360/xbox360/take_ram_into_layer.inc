// The host memory layer takes RAM when it can: on EL1, where the adapter prepared its windows
// (el1::prepare_x360_memory), or in a process with 4 KB pages. It refuses elsewhere (16 KB pages
// in process), and RAM is an allocation of the machine's own.
bool core::take_ram_into_layer() {
    if (test_env("XBOX360_NO_HOST_LAYER")) return false;
    PPC::host_mmu::client c{};
    c.host_dispatch = true;
    c.opaque = this;
    c.fallback = [](void *, u8) -> void * { return PPC::ci::engine::miss_p(); };
    // A window fault: the cached interpreter's (a RAM page it maps, or an exit at the instruction).
    c.fault = [](void *opaque, u32 linear, bool write, bool outside, const u64 *gprs, const u64 *simd, u64 pc, u64 *) {
        return static_cast<core *>(opaque)->ci.window_fault(linear, write, outside, gprs, simd, pc);
    };
    // The layer copies the RAM it is given; fresh RAM is zero.
    std::unique_ptr<u8[], free_deleter> zero(static_cast<u8 *>(std::calloc(RAM_SIZE, 1)));
    u8 *layer_ram{};
    if (!zero || !PPC::host_mmu::setup(c, zero.get(), static_cast<u32>(RAM_SIZE), &layer_ram)) return false;
    ram = layer_ram;
    ram_in_layer = true;
    // The RAM write log (helpers/ram_write_log.h): pages the GPU's command processor read from (its
    // textures) armed read-only where the guest writes them, so a later read knows unchanged memory
    // without hashing it again. Stores from inside the VM are caught by the layer; the renderer's
    // own (host-thread) stores are noted. XBOX360_RAM_WRITE_LOG=0: off.
    const char *log_setting = test_env("XBOX360_RAM_WRITE_LOG");
    if (!(log_setting && log_setting[0] == '0') && !jsm::g_ram_write_log.active()) {
        jsm::g_ram_write_log.attach(ram, RAM_SIZE,
            {this,
             [](void *, uint64_t *bits, size_t pages, bool *all) {
                 // Another thread's stores to an armed page are folded in as written, page by page.
                 (void)PPC::host_mmu::write_log_take_foreign();
                 *all = false;
                 return PPC::host_mmu::write_log_fetch(bits, pages);
             },
             // Its re-arm edits the VM's page tables: from the command processor's host thread, by its vCPU (in_gpu_vcpu).
             [](void *self, const uint64_t *bits, size_t pages) {
                 return static_cast<core *>(self)->in_gpu_vcpu(+[](const u64 *a) {
                     return PPC::host_mmu::write_log_reprotect(reinterpret_cast<const uint64_t *>(a[0]), static_cast<size_t>(a[1]));
                 }, reinterpret_cast<u64>(bits), pages);
             },
             true}); // armed marks: a page trusted only while armed (in effect on every vCPU) and unwritten
    }
    return true;
}
