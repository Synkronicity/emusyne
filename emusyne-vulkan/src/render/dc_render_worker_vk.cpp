#include "render/dc_render_worker_vk.h"

#ifdef JSM_VULKAN
template struct render_worker<dc_renderer>;

bool dc_render_worker::start(vk_context *context) {
    if (running()) return true;
    if (!renderer.setup(context, 640, 480)) return false;
    launch("dc-render");
    return true;
}
#endif
