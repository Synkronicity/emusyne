#include "render/nvxx_render_worker_vk.h"
#include "helpers/test_env.h"

#ifdef JSM_VULKAN
#include <cstdlib>
#include <memory>

template struct render_worker<NVxx_renderer>;

static size_t render_depth() {
    static const size_t depth = [] {
        const char *v = test_env("NVXX_RENDER_DEPTH");
        const unsigned long n = v ? std::strtoul(v, nullptr, 10) : 0;
        return n >= 2 ? static_cast<size_t>(n) : static_cast<size_t>(4);
    }();
    return depth;
}

NVxx_render_worker::NVxx_render_worker() : render_worker(render_depth()) {}

bool NVxx_render_worker::start(vk_context *context, bool precise_math, bool stereo, const std::string &shader_pack) {
    if (running()) return true;
    renderer.set_precise_math(precise_math);
    renderer.set_stereo(stereo);
    renderer.set_shader_pack(shader_pack);
    if (!renderer.setup(context)) return false;
    renderer.publish_reports_to(&reports);
    launch("nvxx-render");
    return true;
}

void NVxx_render_worker::render(NVxx::render_batch &&batch) {
    auto shared = std::make_shared<NVxx::render_batch>(std::move(batch));
    run([shared](NVxx_renderer &r) { r.render(*shared); });
}
#endif
