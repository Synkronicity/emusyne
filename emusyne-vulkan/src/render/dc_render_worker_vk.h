#pragma once

#ifdef JSM_VULKAN
#include "render/dc_renderer_vk.h"
#include "render/render_worker.h"

struct vk_context;

struct dc_render_worker : render_worker<dc_renderer> {
    dc_render_worker() : render_worker(4) {}
    bool start(vk_context *context);
    ~dc_render_worker() { stop(); }
};
extern template struct render_worker<dc_renderer>;
#endif
