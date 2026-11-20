#include "render/dc_host_renderer_vk.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include "render/vk_context.h"

template struct render_worker<dc_gpu_renderer>;

namespace {
u64 now_ns() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()) .count());
}

constexpr u32 display_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
constexpr u32 rtt_max = 2048;
constexpr u32 vram_size = 0x80'0000;
}

bool dc_render_worker::start(vk_context *context) {
    if (running()) return true;
    if (!renderer.setup(context, 640, 480)) return false;
    launch("dc-render");
    return true;
}

dc_host_renderer::~dc_host_renderer() {
    detach();
    worker.stop();
    if (vk) {
        vk->destroy();
        delete vk;
    }
}

bool dc_host_renderer::attach(DREAMCAST::HOLLY::core &machine) {
    if (holly == &machine) return true;
    detach();
    if (!started) {
        started = true;
        vk = new vk_context();
        if (!vk->init(nullptr, false) || !worker.start(vk)) {
            std::fprintf(stderr, "[dc] no Vulkan renderer for Holly; the display shows VRAM\n");
            worker.stop();
            vk->destroy();
            delete vk;
            vk = nullptr;
        }
    }
    if (!worker.running()) return false;
    holly = &machine;
    handed_versions.assign(DREAMCAST::HOLLY::core::VRAM_NPAGES, ~0ull);
    forget_due = true;
    present_due = false;
    holly->capture_hw_snap = true;
    holly->skip_software_raster = true;
    holly->host_renderer = {this, &dc_host_renderer::hand_over_hook, &dc_host_renderer::vblank_hook,
                            &dc_host_renderer::frame_end_hook, &dc_host_renderer::touch_hook};
    return true;
}

void dc_host_renderer::detach() {
    if (!holly) return;
    settle();
    std::fprintf(stderr,
                 "[dc] host renderer so far: renders=%llu rtt=%llu blits=%llu stores=%llu touches=%llu dropped=%llu "
                 "views=%llu pages=%llu\n",
                 static_cast<unsigned long long>(stats.renders), static_cast<unsigned long long>(stats.rtt_renders),
                 static_cast<unsigned long long>(stats.blits), static_cast<unsigned long long>(stats.stores), static_cast<unsigned long long>(stats.touches),
                 static_cast<unsigned long long>(stats.dropped), static_cast<unsigned long long>(stats.views), static_cast<unsigned long long>(stats.pages));
    holly->host_renderer = {};
    holly = nullptr;
    targets = target_copies{};
    std::vector<u64>().swap(pending_pages);
    std::vector<std::pair<u32, u32>>().swap(pending_ranges);
    std::deque<job *>().swap(handed);
    std::vector<job *>().swap(held);
    std::vector<job *>().swap(free_jobs);
    std::vector<std::unique_ptr<job>>().swap(jobs);
    worker.release_queue();
}

void dc_host_renderer::configure(const settings &wanted) {
    std::lock_guard guard(settings_lock);
    wanted_settings = wanted;
}

dc_host_renderer::settings dc_host_renderer::configured() const {
    std::lock_guard guard(settings_lock);
    return wanted_settings;
}

void dc_host_renderer::hand_over_hook(void *context, snapshot &pass) {
    static_cast<dc_host_renderer *>(context)->hand_over(pass);
}

void dc_host_renderer::vblank_hook(void *context) {
    static_cast<dc_host_renderer *>(context)->vblank();
}

void dc_host_renderer::frame_end_hook(void *context) {
    static_cast<dc_host_renderer *>(context)->frame_end();
}

void dc_host_renderer::touch_hook(void *context, u32 begin, u32 end) {
    static_cast<dc_host_renderer *>(context)->touch(begin, end);
}

dc_host_renderer::job &dc_host_renderer::new_job(job::kind what) {
    job *j;
    if (free_jobs.empty()) {
        jobs.push_back(std::make_unique<job>());
        j = jobs.back().get();
        j->id = static_cast<u32>(jobs.size() - 1);
    } else {
        j = free_jobs.back();
        free_jobs.pop_back();
    }
    j->what = what;
    j->pages.clear();
    j->versions.clear();
    j->seed.clear();
    j->views.clear();
    j->drawing = 0;
    j->store = false;
    j->store_x = j->store_y = 0;
    j->holds = false;
    j->copy = false;
    j->forget = forget_due;
    forget_due = false;
    return *j;
}

u64 dc_host_renderer::run(job &j) {
    job *const handed_job = &j;
    j.number = worker.run([this, handed_job](dc_gpu_renderer &r) {
        job &w = *handed_job;
        if (w.forget) r.forget_textures();
        if (!w.pages.empty()) r.apply_pages(w.pages.data(), w.pages.size(), w.bytes.data(), w.versions.data());
        const auto configure = [&] {
            r.force_32bit = w.config.force_32bit;
            r.oit_mode = w.config.oit ? dc_gpu_renderer::oit_t::abuffer : dc_gpu_renderer::oit_t::sorted;
            r.set_ssaa(w.config.ssaa);
            r.set_render_size(w.config.width, w.config.height);
        };
        switch (w.what) {
        case job::kind::draw:
            r.views.assign(w.views.begin(), w.views.end());
            if (w.pass.rtt()) {
                r.render_rtt(w.pass, w.pixels.data(), w.id, w.drawing);
                break;
            }
            configure();
            r.render_display(w.pass, w.seed.empty() ? nullptr : w.seed.data(), w.store ? w.pixels.data() : nullptr,
                             w.id, w.drawing);
            break;
        case job::kind::blit:
            configure();
            r.blit_scanout(w.pixels.data(), w.width, w.height);
            break;
        case job::kind::present: {
            const u32 slot = w.slot;
            const u64 sequence = w.sequence;
            const bool share = share_display.load(std::memory_order_relaxed);
            u32 *const copy = w.copy ? w.pixels.data() : nullptr;
            if (!r.present(slot, share, [this, &r, slot, sequence, copy] {
                    const auto image = r.display_info(slot);
                    if (copy && image.pixels) std::memcpy(copy, image.pixels, static_cast<size_t>(640) * 480 * 4);
                    publish_display(slot, sequence, image);
                })) {
                std::lock_guard guard(display_lock);
                displays[slot].presenting = false;
            }
            break;
        }
        }
    });
    handed.push_back(&j);
    return j.number;
}

void dc_host_renderer::recycle() {
    const u64 finished = worker.finished_jobs().load(std::memory_order_acquire);
    while (!handed.empty() && handed.front()->number <= finished) {
        job *j = handed.front();
        handed.pop_front();
        if (j->holds) held.push_back(j);
        else free_jobs.push_back(j);
    }
}

void dc_host_renderer::settle() {
    if (!worker.running()) return;
    worker.settle();
    recycle();
    touch(0, vram_size);
}

template<typename Add> void dc_host_renderer::spans_of(const target_key &key, Add add) {
    const u32 bytes = DREAMCAST::HOLLY::core::framebuffer_bytes(key.width, key.height, key.stride, key.packmode);
    if (!bytes) return;
    // Whole words: 24-bit pixels straddle them.
    const u32 at = key.fb_addr & 0x7F'FFFCu, end = ((key.fb_addr & 0x7F'FFFFu) + bytes + 3) & ~3u;
    if (key.fb_addr & 0x0100'0000u) DREAMCAST::HOLLY::core::for_area32_spans(at, end, add);
    else add(at, std::min(end, vram_size));
}

void dc_host_renderer::pend(const target_key &key, job &j, u32 kval) {
    target_record &record = targets[key];
    if (record.pending) {
        release(record);
        ++stats.dropped;
    }
    record.drawn = &j;
    record.drawing = j.drawing;
    record.kval = kval;
    record.pending = 1;
    j.holds = true;
    targets.mark_drawn(record);
    target_copies::batch drawn{};
    drawn.job = j.number;
    drawn.keys.push_back(key);
    spans_of(key, [&](u32 from, u32 to) { drawn.ranges.emplace_back(from, to); });
    targets.hand_over(std::move(drawn), true);
    publish_pending();
}

void dc_host_renderer::release(target_record &record) {
    job *const j = record.drawn;
    record.drawn = nullptr;
    record.pending = 0;
    if (!j) return;
    j->holds = false;
    if (const auto it = std::find(held.begin(), held.end(), j); it != held.end()) {
        held.erase(it);
        free_jobs.push_back(j);
    }
}

bool dc_host_renderer::view_of(const job &j, const DREAMCAST::HOLLY::TCW &tcw, const DREAMCAST::HOLLY::TSP_WORD &tsp,
                               u32 base, u32 size, dc_gpu_renderer::rtt_view &view) {
    // Non-twiddled 16-bit texels.
    if (tcw.normal.pixel_format > 2 || tcw.normal.vq_compressed || tcw.normal.mipmapped || !tcw.normal.scan_order ||
        !size || targets.pending.empty())
        return false;
    std::array<std::pair<u32, u32>, 4> texture{};
    u32 spans = 0;
    DREAMCAST::HOLLY::core::for_area32_spans(base, base + size, [&](u32 from, u32 to) {
        if (spans < texture.size()) texture[spans++] = {from, to};
    });
    const target_key *found = nullptr;
    for (const target_key &key : targets.pending.back().keys) {
        bool meets = false;
        spans_of(key, [&](u32 from, u32 to) {
            for (u32 n = 0; n < spans; ++n) meets = meets || (from < texture[n].second && to > texture[n].first);
        });
        if (!meets) continue;
        if (found) return false;
        found = &key;
    }
    if (!found) return false;
    const target_key key = *found;
    // A render to a texture (64-bit order) in 16-bit pixels, its rows one after another.
    if (!(key.fb_addr & 0x0100'0000u) || key.packmode > 3 || key.stride != static_cast<u32>(key.width) * 2) return false;
    const u32 at = key.fb_addr & 0x7F'FFFFu, bytes = static_cast<u32>(key.width) * key.height * 2;
    if (at + bytes > vram_size || base < at || base + size > at + bytes || ((base - at) & 1)) return false;
    const target_record &record = targets[key];
    if (!record.drawn) {
        static bool reported;
        if (!reported) {
            reported = true;
            std::fprintf(stderr, "[dc] a pending render has no job holding it; its texture samples VRAM\n");
        }
        return false;
    }
    view = {};
    view.texture = (static_cast<u64>(tcw.normal.u) << 6) | (tsp.u & 0x3F);
    view.copy = record.drawn->id;
    view.drawing = record.drawing;
    view.first = (base - at) / 2;
    view.width = 8u << tsp.tex_u_size;
    view.height = 8u << tsp.tex_v_size;
    view.row_stride = tcw.normal.stride_select ? (j.pass.regs.text_control & 31) * 32 : view.width;
    view.format = static_cast<u8>(tcw.normal.pixel_format);
    view.packmode = key.packmode;
    view.kval = static_cast<u8>(record.kval);
    return true;
}

void dc_host_renderer::touch(u32 begin, u32 end) {
    const auto after = std::upper_bound(pending_ranges.begin(), pending_ranges.end(), begin,
                                        [](u32 at, const std::pair<u32, u32> &range) { return at < range.second; });
    if (after == pending_ranges.end() || after->first >= end) return;
    const auto spans = [](const target_key &key, auto add) { spans_of(key, add); };
    const std::vector<target_key> order = targets.closure_of_spans(begin, end, spans);
    if (order.empty()) return;
    u64 last = 0;
    for (const target_key &key : order) last = std::max(last, targets[key].drawn->number);
    if (worker.finished_jobs().load(std::memory_order_acquire) < last) worker.wait_for(last);
    for (const target_key &key : order) {
        target_record &record = targets[key];
        const job &drawn = *record.drawn;
        holly->store_framebuffer_rgba(drawn.pixels.data() + static_cast<size_t>(drawn.store_y) * drawn.width + drawn.store_x,
                                      key.width, key.height, key.fb_addr, key.stride, key.packmode, record.kval,
                                      drawn.width);
        ++stats.stores;
        release(record);
    }
    targets.leave_spans([&](const target_key &key) { return std::find(order.begin(), order.end(), key) != order.end(); },
                        spans, vram_size);
    ++stats.touches;
    publish_pending();
}

void dc_host_renderer::publish_pending() {
    u32 begin = 0, end = 0;
    targets.pending_memory(vram_size, pending_pages, pending_ranges, begin, end);
    holly->publish_vram_pending(pending_pages.data());
}

void dc_host_renderer::collect_pages(job &j) {
    const u32 text_control = j.pass.regs.text_control;
    u64 last_key = ~0ull;
    for (const auto &list : j.pass.lists)
        for (const auto &p : list) {
            if (!p.pcw.texture) continue;
            const u64 key = (static_cast<u64>(p.tcw.normal.u) << 6) | (p.tsp_word.u & 0x3F);
            if (key == last_key) continue;
            last_key = key;
            u32 base, size;
            DREAMCAST::HOLLY::texture_vram_range(text_control, p.tcw, p.tsp_word, base, size);
            if (holly->vram_pending) {
                bool pending = false;
                DREAMCAST::HOLLY::core::for_area32_spans(base, base + size, [&](u32 from, u32 to) {
                    for (u32 page = from >> 12; page <= (to - 1) >> 12 && !pending; ++page)
                        pending = holly->area32_page_pending(page << 12);
                });
                dc_gpu_renderer::rtt_view view;
                if (pending && !view_of(j, p.tcw, p.tsp_word, base, size, view)) {
                    holly->touch_linear(base, base + size);
                } else if (pending && std::none_of(j.views.begin(), j.views.end(), [&](const dc_gpu_renderer::rtt_view &v) {
                               return v.texture == view.texture;
                           })) {
                    j.views.push_back(view);
                    ++stats.views;
                }
            }
            DREAMCAST::HOLLY::core::for_vram_pages(base, size, [&](u32 page) {
                const u64 version = holly->vram_page_epoch[page].load(std::memory_order_relaxed);
                if (handed_versions[page] == version) return;
                handed_versions[page] = version;
                j.pages.push_back(static_cast<u16>(page));
                j.versions.push_back(version);
            });
        }
    if (j.bytes.size() < j.pages.size() * 4096) j.bytes.resize(j.pages.size() * 4096);
    for (size_t i = 0; i < j.pages.size(); ++i)
        std::memcpy(j.bytes.data() + i * 4096, holly->RAM + static_cast<size_t>(j.pages[i]) * 4096, 4096);
    stats.pages += j.pages.size();
}

void dc_host_renderer::hand_over(snapshot &pass) {
    recycle();
    const u64 start = now_ns(), waited = worker.waited_ns();
    const settings config = configured();
    const bool rtt = pass.rtt();
    if (!rtt && pass.empty()) {
        // A render for the scanout with no geometry clears the buffer the game is not showing yet;
        // Deep Fighter's loading bar alternates such renders.
        present_due = false;
        ++stats.holds;
        stats.hand_over_ns += now_ns() - start - (worker.waited_ns() - waited);
        return;
    }
    if (!rtt && pass.writes_nothing()) {
        stats.hand_over_ns += now_ns() - start - (worker.waited_ns() - waited);
        return;
    }
    job &j = new_job(job::kind::draw);
    j.pass.take(pass);
    j.config = config;
    const u32 fw = j.pass.fb_w ? j.pass.fb_w : 640, fh = j.pass.fb_h ? j.pass.fb_h : 480;
    u32 store_w = 0, store_h = 0;
    if (rtt) {
        j.store = true;
        j.width = std::clamp(j.pass.fb_w, 1u, rtt_max);
        j.height = std::clamp(j.pass.fb_h, 1u, rtt_max);
        store_w = j.width;
        store_h = j.height;
        j.pixels.resize(static_cast<size_t>(j.width) * j.height);
        ++stats.rtt_renders;
    } else {
        const snapshot &s = j.pass;
        const bool partial = s.clip_x0 > 0 || s.clip_y0 > 0 || s.clip_x1 + 1u < fw || s.clip_y1 + 1u < fh;
        if (partial) {
            j.seed.resize(static_cast<size_t>(fw) * fh);
            holly->read_framebuffer_rgba(j.seed.data(), fw, fh, s.fb_addr, s.fb_stride, s.fb_packmode);
        }
        if (config.full_fb && store_rect(s, j.store_x, j.store_y, store_w, store_h)) {
            j.store = true;
            j.width = 640;
            j.height = 480;
            j.pixels.resize(static_cast<size_t>(640) * 480);
        }
        present_due = true;
        ++stats.renders;
    }
    if (j.store) j.drawing = ++drawings;
    collect_pages(j);
    run(j);
    if (j.store) {
        const snapshot &s = j.pass;
        const u32 at = s.fb_addr + j.store_y * s.fb_stride + j.store_x * DREAMCAST::HOLLY::core::framebuffer_pixel_bytes(s.fb_packmode);
        pend({at, s.fb_stride, static_cast<u16>(store_w), static_cast<u16>(store_h), static_cast<u8>(s.fb_packmode)}, j, s.regs.fb_kval);
    }
    stats.hand_over_ns += now_ns() - start - (worker.waited_ns() - waited);
}

bool dc_host_renderer::store_rect(const snapshot &s, u32 &x, u32 &y, u32 &w, u32 &h) {
    // CORE writes back the region array's tiles inside the pixel clip. With no line stride every line
    // lands on the first: the last one drawn stays.
    const u32 x1 = std::min({s.clip_x1 + 1u, static_cast<u32>(s.region_w), 640u});
    const u32 y1 = std::min({s.clip_y1 + 1u, static_cast<u32>(s.region_h), 480u});
    x = s.clip_x0;
    y = s.clip_y0;
    if (x1 <= x || y1 <= y) return false;
    if (!s.fb_stride) y = y1 - 1;
    w = x1 - x;
    h = y1 - y;
    return true;
}

void dc_host_renderer::vblank() {
    recycle();
    const u64 start = now_ns(), waited = worker.waited_ns();
    const bool direct = holly->hw_snap.fb_direct;
    if (direct || want_scanout.load(std::memory_order_relaxed)) holly->copy_fb();
    else if (!copy_display.load(std::memory_order_relaxed)) holly->note_scanout_size();
    if (direct) {
        u32 w = 0, h = 0;
        const u32 *scanout = holly->scanout_buffer(w, h);
        if (scanout && w && h) {
            job &j = new_job(job::kind::blit);
            j.config = configured();
            j.width = w;
            j.height = h;
            j.pixels.resize(static_cast<size_t>(640) * h);
            std::memcpy(j.pixels.data(), scanout, static_cast<size_t>(640) * h * 4);
            run(j);
            present_due = true;
            ++stats.blits;
        }
    }
    stats.hand_over_ns += now_ns() - start - (worker.waited_ns() - waited);
}

void dc_host_renderer::frame_end() {
    const u64 start = now_ns(), waited = worker.waited_ns();
    if (present_due) {
        const i32 slot = claim_display();
        if (slot >= 0) {
            job &j = new_job(job::kind::present);
            j.slot = static_cast<u32>(slot);
            j.sequence = ++frames;
            j.copy = copy_display.load(std::memory_order_relaxed);
            if (j.copy) j.pixels.resize(static_cast<size_t>(640) * 480);
            last_present_job = run(j);
            present_due = false;
            ++stats.presents;
            if (j.copy) {
                worker.wait_for(last_present_job);
                std::memcpy(holly->cur_output, j.pixels.data(), static_cast<size_t>(640) * 480 * 4);
                holly->display->cur_output_width = 640;
                holly->display->cur_output_height = 480;
            }
        }
    }
    stats.hand_over_ns += now_ns() - start - (worker.waited_ns() - waited);
}

i32 dc_host_renderer::claim_display() {
    std::lock_guard guard(display_lock);
    i32 chosen = -1;
    for (i32 n = 0; n < static_cast<i32>(displays.size()); ++n) {
        const auto &d = displays[n];
        if (d.held || d.presenting || n == newest_display) continue;
        if (chosen < 0 || d.sequence < displays[chosen].sequence) chosen = n;
    }
    if (chosen >= 0) displays[chosen].presenting = true;
    return chosen;
}

void dc_host_renderer::publish_display(u32 slot, u64 sequence, const dc_gpu_renderer::display_image &image) {
    {
        std::lock_guard guard(display_lock);
        auto &d = displays[slot];
        d.presenting = false;
        d.sequence = sequence;
        d.image = image;
        newest_display = static_cast<i32>(slot);
        newest_sequence.store(sequence, std::memory_order_release);
    }
    display_published.notify_all();
}

bool dc_host_renderer::acquire_display(host_shown_display &shown) {
    std::lock_guard guard(display_lock);
    if (newest_display < 0) return false;
    auto &d = displays[newest_display];
    ++d.held;
    shown.slot = static_cast<u32>(newest_display);
    shown.sequence = d.sequence;
    shown.generation = d.image.generation;
    shown.texture = d.image.texture;
    shown.memory_fd = d.image.memory_fd;
    shown.memory_size = d.image.memory_size;
    shown.memory_type = d.image.memory_type;
    shown.device_uuid = d.image.device_uuid;
    shown.width = d.image.width;
    shown.height = d.image.height;
    shown.sixths = std::max(1u, d.image.height * 6 / 480);
    shown.usage = display_usage;
    return true;
}

void dc_host_renderer::release_display(u32 slot) {
    std::lock_guard guard(display_lock);
    if (slot < displays.size() && displays[slot].held) --displays[slot].held;
}

bool dc_host_renderer::take_display(u32 *out, u64 *sequence, bool finished) {
    if (!worker.running()) return false;
    if (finished && last_present_job) worker.wait_for(last_present_job);
    std::lock_guard guard(display_lock);
    if (newest_display < 0) return false;
    const auto &d = displays[newest_display];
    if (!d.image.pixels) return false;
    std::memcpy(out, d.image.pixels, static_cast<size_t>(640) * 480 * 4);
    if (sequence) *sequence = d.sequence;
    return true;
}

bool dc_host_renderer::wait_display_since(u64 since, std::chrono::steady_clock::time_point until) {
    std::unique_lock guard(display_lock);
    return display_published.wait_until(guard, until, [&] {
        return newest_sequence.load(std::memory_order_relaxed) > since;
    });
}
#endif
