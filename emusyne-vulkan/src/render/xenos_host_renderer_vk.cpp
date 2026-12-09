#include "render/xenos_host_renderer_vk.h"

#ifdef JSM_VULKAN
#include <algorithm>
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
    if (!worker->start(vk.get(), core.shader_pack_folder)) {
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
    cp->renderer.write_later = &write_later_hook;
    cp->renderer.times = &times_hook;
    cp->renderer.retired_serial = &retired_serial_hook;
    cp->renderer.finished = &finished_hook;
    cp->renderer.recorded = &recorded_hook;
    cp->renderer.snapshot = &snapshot_hook;
    return true;
}

bool xenos_host_renderer::run_waited(std::function<bool(xenos_renderer &, std::string &)> job, std::string &error) {
    if (!worker) {
        error = "xenos renderer: not attached";
        return false;
    }
    struct outcome {
        bool ok{};
        std::string error;
    };
    auto result = std::make_shared<outcome>();
    const u64 number = ++queued;
    const u64 ran = worker->run([this, number, result, job = std::move(job)](xenos_renderer &renderer) {
        result->ok = job(renderer, result->error);
        std::lock_guard guard(results_lock);
        results[number] = job_result{true, {}, {}};
    });
    worker->wait_for(ran);
    if (!result->ok) error = result->error;
    return result->ok;
}

bool xenos_host_renderer::seed(std::shared_ptr<const X::edram_seeds> seeds, std::string &error) {
    return run_waited([seeds](xenos_renderer &renderer, std::string &e) { return renderer.seed_edram(*seeds, e); }, error);
}

void xenos_host_renderer::set_wireframe(bool on) {
    std::string unused;
    run_waited([on](xenos_renderer &renderer, std::string &) {
        renderer.wireframe = on;
        return true;
    }, unused);
}

bool xenos_host_renderer::snapshot_hook(void *context, const char *path, char *why, size_t why_size) {
    auto &self = *static_cast<xenos_host_renderer *>(context);
    // On the host, as settle: only this plain request crosses.
    struct request {
        xenos_host_renderer *self;
        const char *path;
        bool ok;
        char error[240];
    } r{&self, path, false, {}};
    self.host(+[](void *p) {
        auto &q = *static_cast<request *>(p);
        std::string error;
        const std::string where = q.path;
        q.ok = q.self->run_waited([where](xenos_renderer &renderer, std::string &e) { return renderer.snapshot_edram(where, e); }, error);
        if (!q.ok) std::snprintf(q.error, sizeof q.error, "%s", error.c_str());
        return 0;
    }, &r);
    if (!r.ok) std::snprintf(why, why_size, "%s", r.error);
    return r.ok;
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
        q.job = s->worker->run([s, batch = q.batch, number, core = s->cp](xenos_renderer &renderer) {
            job_result result;
            const auto from = std::chrono::steady_clock::now();
            // Its resolves reach RAM when the batch retires, on this thread (a GPU's writes land on
            // their own; the CP waits for them where it must: settle).
            renderer.memory = &core->port;
            renderer.retired_out = &s->retired_serial;
            result.ok = renderer.draw(*batch, result.stores, result.error);
            s->busy_ns.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now() - from).count()), std::memory_order_relaxed);
            s->jobs_done.fetch_add(1, std::memory_order_relaxed);
            std::lock_guard guard(s->results_lock);
            s->results[number] = std::move(result);
        });
        if (q.job != number) std::fprintf(stderr, "xenos renderer: job %llu numbered %llu by the worker\n",
                                          static_cast<unsigned long long>(number), static_cast<unsigned long long>(q.job));
        return 0;
    }, &r);
    return r.job;
}

void xenos_host_renderer::times_hook(void *context, u64 &busy, u64 &jobs, u64 &queue_wait) {
    auto &self = *static_cast<xenos_host_renderer *>(context);
    busy = self.busy_ns.load(std::memory_order_relaxed);
    jobs = self.jobs_done.load(std::memory_order_relaxed);
    queue_wait = self.worker ? self.worker->waited_ns() : 0;
}

u64 xenos_host_renderer::retired_serial_hook(void *context) {
    return static_cast<xenos_host_renderer *>(context)->retired_serial.load(std::memory_order_acquire);
}

bool xenos_host_renderer::finished_hook(void *context, u64 job) {
    const auto &self = *static_cast<xenos_host_renderer *>(context);
    return self.worker && self.worker->finished_jobs().load(std::memory_order_acquire) >= job;
}

bool xenos_host_renderer::recorded_hook(void *context, u64 job) {
    const auto &self = *static_cast<xenos_host_renderer *>(context);
    return self.worker && self.worker->recorded_jobs().load(std::memory_order_acquire) >= job;
}

u64 xenos_host_renderer::write_later_hook(void *context, u32 at, u32 stored) {
    auto &self = *static_cast<xenos_host_renderer *>(context);
    struct request {
        xenos_host_renderer *self;
        u32 at, stored;
        u64 job;
    } r{&self, at, stored, 0};
    self.host(+[](void *p) {
        auto &q = *static_cast<request *>(p);
        xenos_host_renderer *s = q.self;
        // The last job queued is a list of these not yet begun: one more on it.
        if (s->open_writes && s->open_writes_job == s->queued) {
            std::lock_guard guard(s->open_writes->lock);
            if (!s->open_writes->started) {
                s->open_writes->writes.emplace_back(q.at, q.stored);
                q.job = s->open_writes_job;
                return 0;
            }
        }
        auto list = std::make_shared<later_writes>();
        list->writes.emplace_back(q.at, q.stored);
        const u64 number = ++s->queued;
        s->open_writes = list;
        s->open_writes_job = number;
        q.job = s->worker->run([s, number, list, core = s->cp](xenos_renderer &renderer) {
            std::vector<std::pair<u32, u32>> writes;
            {
                std::lock_guard guard(list->lock);
                list->started = true;
                writes.swap(list->writes);
            }
            renderer.memory = &core->port;
            for (const auto &[at, stored] : writes) renderer.write_after(at, stored);
            std::lock_guard guard(s->results_lock);
            s->results[number] = job_result{true, {}, {}};
        });
        return 0;
    }, &r);
    return r.job;
}

bool xenos_host_renderer::settle_hook(void *context, u64 job, u8 *ram, u64 ram_size, char *why, size_t why_size) {
    auto &self = *static_cast<xenos_host_renderer *>(context);
    // Everything the host allocated stays on the host: the bytes are written into RAM there, and
    // only this plain request crosses (on EL1 the machine's thread cannot free host memory).
    struct request {
        xenos_host_renderer *self;
        u64 job;
        u8 *ram;
        u64 ram_size;
        bool ok;
        char error[240];
    } r{&self, job, ram, ram_size, false, {}};
    self.host(+[](void *p) {
        auto &q = *static_cast<request *>(p);
        const auto from = std::chrono::steady_clock::now();
        q.self->worker->wait_for(q.job);
        q.self->wait_ns.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now() - from).count()), std::memory_order_relaxed);
        job_result result;
        {
            std::lock_guard guard(q.self->results_lock);
            // This job's result; earlier jobs' (hand-overs nobody settled) are dropped with it,
            // their first failure kept.
            for (auto it = q.self->results.begin(); it != q.self->results.end() && it->first <= q.job;) {
                if (it->first == q.job) {
                    std::string earlier = std::move(result.error);
                    result = std::move(it->second);
                    if (!earlier.empty()) {
                        result.ok = false;
                        result.error = std::move(earlier);
                    }
                } else if (!it->second.ok && result.error.empty()) {
                    result.error = it->second.error;
                }
                it = q.self->results.erase(it);
            }
        }
        if (!result.ok) {
            std::snprintf(q.error, sizeof q.error, "%s", result.error.empty() ? "xenos renderer: a job's result is missing" : result.error.c_str());
            return 0;
        }
        for (const auto &st : result.stores) {
            if (u64{st.address} + st.bytes.size() > q.ram_size) {
                std::snprintf(q.error, sizeof q.error, "xenos renderer: a resolve writes %zu bytes at %08x, outside RAM", st.bytes.size(), st.address);
                return 0;
            }
            std::copy(st.bytes.begin(), st.bytes.end(), q.ram + st.address);
        }
        q.ok = true;
        return 0;
    }, &r);
    if (!r.ok) std::snprintf(why, why_size, "%s", r.error);
    return r.ok;
}
#endif
