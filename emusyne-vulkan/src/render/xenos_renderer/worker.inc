template struct render_worker<xenos_renderer>;

bool xenos_render_worker::start(vk_context *context, const std::string &shader_pack, bool background) {
    if (running()) return true;
    renderer.set_shader_pack(shader_pack);
    if (!renderer.setup(context)) return false;
    renderer.copies_ahead();
    if (!background) renderer.wait_pack(), renderer.wait_interp();
    launch("xenos-render");
    return true;
}
