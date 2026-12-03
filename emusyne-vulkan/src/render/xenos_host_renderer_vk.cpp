#include "render/xenos_host_renderer_vk.h"

#ifdef JSM_VULKAN
#include <cstdio>

#include "render/vk_context.h"

namespace X = XBOX360::XENOS;

xenos_host_renderer::~xenos_host_renderer() { detach(); }

void xenos_host_renderer::host(int (*fn)(void *), void *context) {
    if (call_host) call_host(fn, context);
    else fn(context);
}

bool xenos_host_renderer::attach(X::core &core, void (*host_call)(int (*fn)(void *), void *context)) {
    detach();
    vk = std::make_unique<vk_context>();
    if (!vk->init(nullptr, vk_validation)) {
        std::fprintf(stderr, "xenos renderer: no Vulkan device; draws are reported, not drawn\n");
        vk.reset();
        return false;
    }
    worker = std::make_unique<xenos_render_worker>();
    if (!worker->start(vk.get())) {
        std::fprintf(stderr, "xenos renderer: the renderer could not be set up; draws are reported, not drawn\n");
        worker.reset();
        vk->destroy();
        vk.reset();
        return false;
    }
    cp = &core;
    call_host = host_call;
    queued = 0;
    cp->renderer.context = this;
    cp->renderer.flush = &flush_hook;
    cp->renderer.settle = &settle_hook;
    return true;
}

void xenos_host_renderer::detach() {
    if (cp) cp->renderer = {};
    cp = nullptr;
    worker.reset();
    if (vk) vk->destroy();
    vk.reset();
    results.clear();
}

u64 xenos_host_renderer::flush_hook(void *context, std::vector<X::render_command> &commands) {
    auto &self = *static_cast<xenos_host_renderer *>(context);
    struct request {
        xenos_host_renderer *self;
        std::shared_ptr<std::vector<X::render_command>> batch;
        u64 job;
    } r{&self, std::make_shared<std::vector<X::render_command>>(std::move(commands)), 0};
    commands.clear();
    self.host(+[](void *p) {
        auto &q = *static_cast<request *>(p);
        xenos_host_renderer *s = q.self;
        const u64 number = ++s->queued;
        q.job = s->worker->run([s, batch = q.batch, number](xenos_renderer &renderer) {
            job_result result;
            result.ok = renderer.draw(*batch, result.stores, result.error);
            std::lock_guard guard(s->results_lock);
            s->results[number] = std::move(result);
        });
        if (q.job != number) std::fprintf(stderr, "xenos renderer: job %llu numbered %llu by the worker\n",
                                          static_cast<unsigned long long>(number), static_cast<unsigned long long>(q.job));
        return 0;
    }, &r);
    return r.job;
}

bool xenos_host_renderer::settle_hook(void *context, u64 job, std::vector<X::ram_store> &stores, char *why, size_t why_size) {
    auto &self = *static_cast<xenos_host_renderer *>(context);
    struct request {
        xenos_host_renderer *self;
        u64 job;
        job_result result;
    } r{&self, job, {}};
    self.host(+[](void *p) {
        auto &q = *static_cast<request *>(p);
        q.self->worker->wait_for(q.job);
        std::lock_guard guard(q.self->results_lock);
        // This job's result; earlier jobs' (hand-overs nobody settled) failed or not, are dropped
        // with it, their first failure kept.
        for (auto it = q.self->results.begin(); it != q.self->results.end() && it->first <= q.job;) {
            if (it->first == q.job) q.result = std::move(it->second);
            else if (!it->second.ok && q.result.error.empty()) q.result.error = it->second.error;
            it = q.self->results.erase(it);
        }
        return 0;
    }, &r);
    if (!r.result.ok || !r.result.error.empty()) {
        std::snprintf(why, why_size, "%s", r.result.error.empty() ? "xenos renderer: a job's result is missing" : r.result.error.c_str());
        return false;
    }
    stores = std::move(r.result.stores);
    return true;
}
#endif
