#pragma once

#ifdef JSM_VULKAN
#include "render/nvxx_renderer_vk.h"
#include "render/render_worker.h"

struct NVxx_render_worker : render_worker<NVxx_renderer> {
    NVxx_render_worker();
    bool start(vk_context *context, bool precise_math = false, bool stereo = false, const std::string &shader_pack = {});
    void set_exact_edges(bool on) { renderer.set_exact_edges(on); } // before start()
    ~NVxx_render_worker() { stop(); }

    [[nodiscard]] const NVxx::report_ring &report_results() const { return reports; }
    void render(NVxx::render_batch &&batch);
    u32 prebuild_progress(u32 &total) const { return renderer.prebuild_progress(total); }
    [[nodiscard]] size_t shader_pack_left() const { return renderer.shader_pack_left(); }
    [[nodiscard]] u64 gpu_wait_ns() const { return renderer.gpu_wait_ns.load(); }
    [[nodiscard]] u64 gpu_busy_ns() const { return renderer.gpu_busy_ns.load(); }
    [[nodiscard]] u64 gpu_timed_renders() const { return renderer.gpu_timed_renders.load(); }

private:
    NVxx::report_ring reports;
};

extern template struct render_worker<NVxx_renderer>;
#endif
