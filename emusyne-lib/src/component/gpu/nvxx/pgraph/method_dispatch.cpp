#include "../nvxx.h"
#include "helpers/report_unmodelled.h"

namespace NVxx {
template<bool observed>
void core::pgraph_method_as(u32 subchannel, u32 method, u32 parameter) {
    ++pgraph.evidence.methods;
    if (g2d.pending && !continues_waiting_upload(subchannel, method)) draw_waiting_upload();
    // Each method runs with its subchannel's object as the current one, as a trap's handler reads
    // it back.
    pgraph.load_object(subchannel);
    const u32 object_class = pgraph.context_cache[subchannel & 7][0] & 0xfff;
    const bool two_d = method && is_2d_class(object_class);
    const bool implemented = two_d ? pgraph_2d_method(subchannel, object_class, method, parameter)
                                 : pgraph_apply(subchannel, method, parameter);
    if (two_d || !vertex_method(method)) ++draw_state_serial;
    if (!method) pgraph.load_object(subchannel);
    // SET_CONTEXT_DMA_NOTIFY binds the object's notifier in the object itself (NV4+ PGRAPH binds DMA
    // objects on its own and updates the pointers in RAMIN): NOTIFY_INST, word 1 bits 31:16, the
    // DMA object's instance >> 4. An interrupt handler finds the notifier there - NVIDIA's resource
    // manager takes a NOTIFY-and-awaken on an object without one as an error and resets the channel.
    if (method == 0x180) bind_notifier(subchannel, parameter);
    // As on the 2D objects, the 3D object's NOTIFY writes its notifier, slot 0 of DMA_NOTIFIES, once
    // the next method completes, and type 1 also interrupts. The OpenGL driver fences its channel
    // this way: NOTIFY, NOP 0.
    if (!two_d && method != 0x104 && pgraph.notify_pending) {
        pgraph.notify_pending = false;
        if (pgraph.notify_type == 1) {
            write_notifier(pgraph.dma_notifies, 0);
            notify_interrupt(subchannel, method, parameter);
        } else {
            deferred_completion notifier{deferred_completion::kind::notifier, 0, pgraph.dma_notifies, 0, 0};
            place(notifier, 16);
            if (!defer_completion(notifier)) complete(notifier);
            pgraph.notify = 0;
        }
    }
    if (!implemented) report_unmodelled(model.name, "PGRAPH method or its parameter not modelled (class << 16 | method)", static_cast<u64>(object_class) << 16 | method);
    if constexpr (observed) {
        if (port.method_observed) port.method_observed(port.context, subchannel, method, parameter, implemented);
    }
}

template void core::pgraph_method_as<false>(u32 subchannel, u32 method, u32 parameter);
template void core::pgraph_method_as<true>(u32 subchannel, u32 method, u32 parameter);
void core::bind_notifier(u32 subchannel, u32 handle) {
    u32 notifier_instance = 0, engine = 0;
    if (handle && !ramht_lookup(handle, pfifo.cache.push1 & 0x1f, notifier_instance, engine)) notifier_instance = 0;
    auto &object = pgraph.context_cache[subchannel & 7];
    object[1] = (object[1] & 0xffffu) | ((notifier_instance >> 4) << 16);
    if (object[4] && object[4] + 8 <= regs::instance_bytes) instance_write_dword(object[4] + 4, object[1]);
    pgraph.load_object(subchannel);
}

bool core::pgraph_apply(u32 subchannel, u32 method, u32 parameter) {
    u8 &owner = method_owner[(method >> 2) & 0x7ff];
    method_outcome outcome = method_outcome::not_mine;
    switch (owner) {
        case 1: outcome = draw_method(method, parameter); break;
        case 2: outcome = transform_method(method, parameter); break;
        case 3: outcome = raster_method(method, parameter); break;
        case 4: outcome = channel_method(subchannel, method, parameter); break;
        default: break;
    }
    if (outcome == method_outcome::not_mine && owner != 5) {
        owner = 1;
        outcome = draw_method(method, parameter);
        if (outcome == method_outcome::not_mine) {
            owner = 2;
            outcome = transform_method(method, parameter);
        }
        if (outcome == method_outcome::not_mine) {
            owner = 3;
            outcome = raster_method(method, parameter);
        }
        if (outcome == method_outcome::not_mine) {
            owner = 4;
            outcome = channel_method(subchannel, method, parameter);
        }
        if (outcome == method_outcome::not_mine) owner = 5;
    }
    if (outcome != method_outcome::not_mine) return outcome == method_outcome::applied;
    if (apply_fixed_function(pgraph.fixed_function, method, parameter,
                             {pgraph.transform_constants, pgraph.constant_blocks.written})) {
        pgraph.fixed_blocks.written = true;
        return true;
    }
    pgraph.evidence.last_method = method;
    pgraph.evidence.last_subchannel = subchannel;
    return false;
}

core::method_outcome core::channel_method(u32 subchannel, u32 method, u32 parameter) {
    if (method == 0) {
        // SET_OBJECT: bind the subchannel to the context instance in RAMIN.
        const u32 instance = parameter;
        if (instance + 20 > regs::instance_bytes) return method_outcome::applied;
        for (u32 i = 0; i < 4; ++i) pgraph.context_cache[subchannel & 7][i] = instance_dword(instance + i * 4);
        pgraph.context_cache[subchannel & 7][4] = instance;
        return method_outcome::applied;
    }
    if (method == 0x100 || method == 0x12c) present_passed = false;
    if (method == 0x100) {
        // NOP. With a parameter it traps: ERROR, with NSOURCE naming a notification. nxdk's pbkit
        // acknowledges exactly ERROR for a trapped NOP, so the trap cannot be NOTIFY.
        if (parameter) {
            const u32 chid = pfifo.cache.push1 & 0x1f;
            pgraph.trapped_addr = (chid << 20) | ((subchannel & 7) << 16) | (method & 0x1fff);
            pgraph.trapped_data = parameter;
            pgraph.nsource = 1;
            pgraph.pending |= graphics::intr_error;
        }
        return method_outcome::applied;
    }
    if (method == 0x104) {
        // NOTIFY: a notifier write for the end of the next method.
        if (parameter > 1) return method_outcome::rejected;
        pgraph.notify_pending = true;
        pgraph.notify_type = parameter;
        pgraph.notify = graphics::notify_armed | (parameter == 1 ? graphics::notify_awaken : 0u);
        return method_outcome::applied;
    }
    if (method == 0x110) return method_outcome::applied; // WAIT_FOR_IDLE
    // Flip counters: FLIP_READ, FLIP_WRITE, FLIP_MODULO, FLIP_INCREMENT_WRITE, FLIP_STALL.
    switch (method) {
        case 0x0120: pgraph.flip_read = parameter & 7; return method_outcome::applied;
        case 0x0124: pgraph.flip_write = parameter & 7; return method_outcome::applied;
        case 0x0128: pgraph.flip_modulo = parameter & 7; return method_outcome::applied;
        case 0x012c: pgraph.flip_write = pgraph.next_flip(pgraph.flip_write); ++guest_flips; return method_outcome::applied;
        case 0x0130: return method_outcome::applied;
        default: break;
    }
    if (method == 0x180 || method == 0x1a4) {
        // SET_CONTEXT_DMA_NOTIFIES / _SEMAPHORE: the parameter is a RAMHT
        // handle resolved to the DMA object's RAMIN instance.
        auto &evidence = pgraph.evidence;
        if (method == 0x1a4) {
            evidence.semaphore_handle = parameter;
            if (evidence.semaphore_handle_count < evidence.semaphore_handles.size())
                evidence.semaphore_handles[evidence.semaphore_handle_count++] = parameter;
        }
        else evidence.notifies_handle = parameter;
        u32 instance, engine;
        if (!ramht_lookup(parameter, pfifo.cache.push1 & 0x1f, instance, engine)) return method_outcome::applied;
        (method == 0x180 ? pgraph.dma_notifies : pgraph.dma_semaphore) = instance;
        pgraph.context_dma[(method - 0x180) / 4] = instance;
        return method_outcome::applied;
    }
    if (method > 0x180 && method <= 0x1a8) {
        // The other context DMAs: resolved like the notifies, for the draws to address
        // textures, surfaces and vertices through.
        u32 instance, engine;
        pgraph.context_dma[(method - 0x180) / 4] = parameter && ramht_lookup(parameter, pfifo.cache.push1 & 0x1f, instance, engine) ? instance : 0;
        return method_outcome::applied;
    }
    // Visibility tests: with SET_ZPASS_PIXEL_COUNT_ENABLE on, the draws count the samples that pass
    // the depth and stencil tests; CLEAR_REPORT_VALUE zeroes the count and GET_REPORT writes it into
    // the report DMA object, SET_CONTEXT_DMA_REPORT, at the offset in its low 24 bits. Both take the
    // report type (GET_REPORT in bits 31:24): z-pass pixel count 1, the only one.
    if (method == 0x17cc) {
        pgraph.zpass_pixel_count_enable = parameter & 1;
        return method_outcome::applied;
    }
    if (method == 0x17c8 || method == 0x17d0) {
        const bool clear = method == 0x17c8;
        if ((clear ? parameter : parameter >> 24) != 1) return method_outcome::rejected;
        const u32 serial = clear ? 0 : ++host.report_serial;
        if (host.capture_render_commands)
            host.render_commands.emplace_back(graphics::report_capture_t{pgraph.surface, serial});
        if (!clear) {
            deferred_completion report{deferred_completion::kind::report, 0, pgraph.context_dma[10], parameter & 0xffffff, serial};
            place(report, 16);
            if (!defer_completion(report)) complete(report);
        }
        return method_outcome::applied;
    }
    if (method == 0x1d6c) {
        pgraph.semaphore_offset = parameter;
        return method_outcome::applied;
    }
    if (method == 0x1d70) {
        // BACK_END_WRITE_SEMAPHORE_RELEASE: store the parameter at the stored offset in the
        // semaphore's DMA object once the draws before it are done. The desktop Direct3D driver's
        // semaphore is in system memory; it releases a rising count every few draws and throttles
        // on the value.
        deferred_completion release{deferred_completion::kind::semaphore, 0, pgraph.dma_semaphore, pgraph.semaphore_offset,
                                    parameter};
        place(release, 4);
        if (!defer_completion(release)) complete(release);
        return method_outcome::applied;
    }
    return method_outcome::not_mine;
}

// A report as a notifier is written: the PTIMER time, then the count, then a zero status, which
// Direct3D polls for; it sets FFFFFFFFh there first.
void core::write_report(const deferred_completion &report) {
    if (!report.placed) return;
    u32 words[4]{};
    if (report.fenced) {
        words[0] = report.time[0];
        words[1] = report.time[1];
    } else {
        if (!ptimer.read(0x400, words[0])) words[0] = 0;
        if (!ptimer.read(0x410, words[1])) words[1] = 0;
    }
    if (!host.renderer.reports || !host.renderer.reports->read(report.value, words[2])) words[2] = 0;
    const dma_address &at = report.at;
    dma_store(at, words, sizeof words);
}
}
