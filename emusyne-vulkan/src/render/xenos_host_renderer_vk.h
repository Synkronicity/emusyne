#pragma once

#ifdef JSM_VULKAN
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "render/xenos_renderer_vk.h"
#include "system/xbox360/xenos_cp.h"

struct vk_context;

// The Xbox 360's host renderer, as NV2X's (nvxx_host_renderer_vk.*): it owns its own Vulkan context
// and the render worker, and fills the command processor's renderer slots (XENOS::renderer_port).
// A hand-over queues the recorded commands as one job on the worker; a settle waits for the job and
// returns its resolves' bytes. Where the machine runs at EL1, each slot reaches the host through
// call_host (the host-call service), as NV2X's go through its flush service.
struct xenos_host_renderer {
    ~xenos_host_renderer();
    // False where there is no Vulkan device: the slots stay empty and draws are reported, not drawn.
    bool attach(XBOX360::XENOS::core &cp, void (*call_host)(int (*fn)(void *), void *context) = nullptr);
    void detach();
    [[nodiscard]] bool attached() const { return cp != nullptr; }
    bool vk_validation{};

private:
    struct job_result {
        bool ok{};
        std::string error;
        std::vector<XBOX360::XENOS::ram_store> stores;
    };
    static u64 flush_hook(void *context, std::vector<XBOX360::XENOS::render_command> &commands);
    static bool settle_hook(void *context, u64 job, std::vector<XBOX360::XENOS::ram_store> &stores, char *why, size_t why_size);
    void host(int (*fn)(void *), void *context);

    XBOX360::XENOS::core *cp{};
    void (*call_host)(int (*fn)(void *), void *context){};
    std::unique_ptr<vk_context> vk;
    std::unique_ptr<xenos_render_worker> worker;
    std::mutex results_lock;
    std::map<u64, job_result> results;
    u64 queued{};
};
#endif
