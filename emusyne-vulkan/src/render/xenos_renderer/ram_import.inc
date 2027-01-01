void xenos_renderer::write_now(u32 at, u32 stored) {
    if (!memory || !memory->ram || u64{at} + 4 > memory->ram_size) {
        if (deferred_error.empty()) deferred_error = "xenos renderer: a write after the batches is outside RAM";
        return;
    }
    std::memcpy(memory->ram + at, &stored, 4);
    jsm::g_ram_write_log.note(memory->ram + at, 4);
}

// Guest RAM as one storage buffer (VK_EXT_external_memory_host), for the query blocks the GPU writes.
// Made once (again where the machine's RAM moved, the batches in flight finished first); where it
// cannot be, the CPU's path from the start (never both: the running count is one or the other's).
bool xenos_renderer::import_ram() {
    if (!memory || !memory->ram || !memory->ram_size) return false;
    if (ram_import.buffer && ram_import.base == memory->ram && ram_import.size == memory->ram_size) return true;
    const auto give_up = [&](const char *why) {
        report_unmodelled("xenos renderer", why);
        std::fprintf(stderr, "[xenos renderer] occlusion query blocks: %s; written by the CPU at retirement\n", why);
        ram_import.failed = true;
        counts_on_gpu = false;
        if (zpd_running.handle) {
            // Counted on the GPU till now (every batch done: the re-import's wait): the CPU's
            // from here.
            complete(true);
            vmaInvalidateAllocation(vk->allocator, zpd_running.allocation, 0, VK_WHOLE_SIZE);
            std::memcpy(&zpass_count, zpd_running.mapped, 8);
        }
        return false;
    };
    if (ram_import.failed) return false;
    if (ram_import.buffer) {
        complete(true);
        release_ram_import();
    }
    const VkDeviceSize align = vk->host_pointer_alignment;
    const auto at = reinterpret_cast<uintptr_t>(memory->ram);
    if (!align || at % align || memory->ram_size % align) return give_up("guest RAM not aligned for a host pointer import");
    if (vk->props.limits.maxStorageBufferRange < memory->ram_size) return give_up("guest RAM larger than one storage buffer may be");
    const auto host_pointer_properties =
        reinterpret_cast<PFN_vkGetMemoryHostPointerPropertiesEXT>(vkGetDeviceProcAddr(device, "vkGetMemoryHostPointerPropertiesEXT"));
    if (!host_pointer_properties) return give_up("vkGetMemoryHostPointerPropertiesEXT missing");
    VkMemoryHostPointerPropertiesEXT hp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (host_pointer_properties(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, memory->ram, &hp) != VK_SUCCESS ||
        !hp.memoryTypeBits)
        return give_up("guest RAM's host pointer refused by the device");
    VkExternalMemoryBufferCreateInfo eb{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    eb.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.pNext = &eb;
    bi.size = memory->ram_size;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device, &bi, nullptr, &ram_import.buffer) != VK_SUCCESS) return give_up("guest RAM's buffer could not be made");
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(device, ram_import.buffer, &req);
    const u32 types = hp.memoryTypeBits & req.memoryTypeBits;
    if (!types) {
        release_ram_import();
        return give_up("no memory type for guest RAM's import");
    }
    VkImportMemoryHostPointerInfoEXT imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
    imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    imp.pHostPointer = memory->ram;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.pNext = &imp;
    ai.allocationSize = memory->ram_size;
    ai.memoryTypeIndex = static_cast<u32>(std::countr_zero(types));
    if (vkAllocateMemory(device, &ai, nullptr, &ram_import.memory) != VK_SUCCESS ||
        vkBindBufferMemory(device, ram_import.buffer, ram_import.memory, 0) != VK_SUCCESS) {
        release_ram_import();
        return give_up("guest RAM could not be imported");
    }
    if (!zpd_running.handle) {
        if (!make_buffer(ZPD_RUNNING_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, zpd_running)) {
            release_ram_import();
            return give_up("the running count's buffer could not be made");
        }
        std::memset(zpd_running.mapped, 0, ZPD_RUNNING_BYTES);
        vmaFlushAllocation(vk->allocator, zpd_running.allocation, 0, VK_WHOLE_SIZE);
    }
    ram_import.base = memory->ram;
    ram_import.size = memory->ram_size;
    std::fprintf(stderr, "[xenos renderer] occlusion query blocks written by the GPU: guest RAM imported (%llu MB)\n",
                 static_cast<unsigned long long>(memory->ram_size >> 20));
    return true;
}

void xenos_renderer::release_ram_import() {
    if (ram_import.buffer) vkDestroyBuffer(device, ram_import.buffer, nullptr);
    if (ram_import.memory) vkFreeMemory(device, ram_import.memory, nullptr);
    ram_import.buffer = {};
    ram_import.memory = {};
    ram_import.base = nullptr;
    ram_import.size = 0;
}
