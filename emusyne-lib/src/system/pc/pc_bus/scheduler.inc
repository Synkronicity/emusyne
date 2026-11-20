void core::ev_rtc(void *ptr, u64, u64 current_cycle, u32 jitter) { // 1Hz battery clock
    auto *th = static_cast<core *>(ptr);
    th->cmos.tick_second();
    const u64 scheduled_cycle = current_cycle - jitter;
    th->scheduler.only_add_abs(static_cast<i64>(scheduled_cycle + th->clock.timing_hz()),
                               0, th, &ev_rtc, &th->ev_rtc_live);
}

void core::ev_frame(void *ptr, u64, u64 current_cycle, u32 jitter) {
    auto *th = static_cast<core *>(ptr);
    const u64 scheduled_cycle = current_cycle - jitter;
    if (th->clock.dynamic) {
        const u64 late_us = (th->clock.now() - scheduled_cycle) / 1000;
        u32 bucket = 0;
        for (const u64 bound : {1000u, 2000u, 4000u, 8000u, 16000u, 33000u, 100000u})
            bucket += late_us >= bound;
        th->dynamic_service.frame_late[bucket]++;
    }
#if !PC_AUDIO_PER_SAMPLE
    th->audio_catchup(scheduled_cycle, 1);
#endif
#if PC_AUDIO_STATE_PROFILE
    th->profile_audio_frame();
#endif
    th->clock.crt.vpos = 0;
    th->clock.line_start_cycle = scheduled_cycle;
    th->clock.master_frame++;
    th->glide.present_swaps(th->clock.master_frame);
    if (th->agp_card) th->agp_card->vblank();
    if (th->cur_output && !th->skip_frame_output) {
        auto &disp = th->pios.display.display;
        u32 *meta = static_cast<u32 *>(disp.output_debug_metadata[disp.active_draw_buffer]);
        u32 vbe_w = 0, vbe_h = 0;
        if (th->agp_card && th->agp_card->extended_mode()) [[unlikely]] {
            // The card's CRTC scans VRAM itself in the modes CR28 selects.
            memset(th->cur_output, 0, static_cast<size_t>(VGA_STRIDE) * VGA_MAX_ROWS * 4);
            u32 bpp = 0;
            if (th->agp_card->render_scanout(th->cur_output, VGA_STRIDE, VGA_STRIDE, VGA_MAX_ROWS,
                                             vbe_w, vbe_h, bpp)) {
                if (meta && bpp == 8) { meta[0] = 1; th->agp_card->build_palette(meta + 1); }
                else if (meta) meta[0] = 2;
                disp.cur_output_bpp = bpp;
                th->set_display_size(vbe_w, vbe_h, true);
            }
        } else if (th->vga.dispi.on()) {
            // A VBE mode: the CRTC still holds whatever the last VGA mode left behind.
            memset(th->cur_output, 0, static_cast<size_t>(VGA_STRIDE) * VGA_MAX_ROWS * 4);
            if (th->vga.render_dispi(th->cur_output, VGA_STRIDE, VGA_STRIDE, VGA_MAX_ROWS,
                                     vbe_w, vbe_h)) {
                if (meta) { meta[0] = 1; th->vga.build_pal256(meta + 1); }
                disp.cur_output_bpp = 8;
                th->set_display_size(vbe_w, vbe_h, true);
            } else if (th->vga.render_dispi_direct(th->cur_output, VGA_STRIDE, VGA_STRIDE, VGA_MAX_ROWS,
                                                   vbe_w, vbe_h)) {
                if (meta) meta[0] = 2;
                disp.cur_output_bpp = th->vga.dispi.bpp;
                th->set_display_size(vbe_w, vbe_h, true);
            } else {
                th->vbe_unsupported_depth();
            }
        } else if (th->vga.gfx256()) {
            th->vga.render_gfx13(th->cur_output, VGA_STRIDE);
            if (meta) { meta[0] = 1; th->vga.build_pal256(meta + 1); }
            disp.cur_output_bpp = 8;
            th->set_display_size(720, 400, true);
        } else if (th->vga.gfx16()) {
            u32 w, h;
            th->vga.mode_dims(w, h);
            memset(th->cur_output, 0, static_cast<size_t>(VGA_STRIDE) * VGA_MAX_ROWS);
            th->vga.render_gfx16(th->cur_output, VGA_STRIDE, w, h);
            if (meta) { meta[0] = 1; th->vga.build_pal256(meta + 1); }
            disp.cur_output_bpp = 8;
            th->set_display_size(w, h, true);
        } else {
            // Bit 5 gives an approximately half-second cursor phase at VGA's common 60/70 Hz
            // text timings.
            u32 width, height;
            th->vga.bounded_text_dimensions(VGA_STRIDE, VGA_MAX_ROWS, width, height);
            th->vga.render_text(th->cur_output, VGA_STRIDE, width, height,
                                (th->clock.master_frame & 0x20) == 0);
            if (meta) meta[0] = 0;
            disp.cur_output_bpp = 8;
            th->set_display_size(width, height, false);
        }
        disp.active_draw_buffer ^= 1;
        th->cur_output = static_cast<u8 *>(disp.output[disp.active_draw_buffer]);
    }
    th->update_dynamic_clock_governor();
    th->scheduler.only_add_abs_w_tag(static_cast<i64>(scheduled_cycle + th->clock.cycles_per_frame),
                                     0, th, &ev_frame, &th->ev_frame_live, 1);
}

static constexpr u64 MOUSE_REPORT_DELAY_NS = 20'000'000;

void core::ev_mouse_report(void *ptr, u64, u64 current_cycle, u32 jitter) {
    auto *th = static_cast<core *>(ptr);
    if (!th->timed_mouse_reports()) return;
    const u64 scheduled_cycle = current_cycle - jitter;
    const u64 board = th->clock.now();
    if (th->input_host_ns && board >= th->input_board) {
        const u64 host_ns = th->input_host_ns + (board - th->input_board);
        if (host_ns > MOUSE_REPORT_DELAY_NS &&
            th->attached_ps2_mouse.tick_until(host_ns - MOUSE_REPORT_DELAY_NS))
            th->kbc_kick(KBC8042::core::PS2_BYTE_NS);
    }
    // The guest's F3 sample rate (reports per second); a PS/2 mouse starts at 100.
    const u32 rate = th->kbc.aux_rates[2] ? std::clamp<u32>(th->kbc.aux_rates[2], 10, 200) : 100;
    th->scheduler.only_add_abs(static_cast<i64>(scheduled_cycle + CLOCK::BOARD_HZ / rate), 0, th,
                               &ev_mouse_report, &th->ev_mouse_report_live);
}

void core::ev_kbc(void *ptr, u64, u64, u32) {
    auto *th = static_cast<core *>(ptr);
    const bool irq = th->kbc.pump();
    if (irq) {
        PIC8259::core &pic = th->kbc.last_pump_aux ? th->pic[1] : th->pic[0];
        u8 line = th->kbc.last_pump_aux ? 4 : 1; // PS/2 mouse IRQ12, keyboard IRQ1
        pic.raise(line, true);
        pic.raise(line, false);
        th->update_intr();
    }
}

void core::ev_ata(void *ptr, u64, u64, u32) {
    auto *th = static_cast<core *>(ptr);
    th->ev_ata_id = 0;
    th->ata.next_sector_ready();
    if (!(th->ata.devctl & 2) && th->ata.consume_irq()) th->ata_irq();
}

void core::ev_card_poll(void *ptr, u64, u64, u32) {
    auto *th = static_cast<core *>(ptr);
    if (th->agp_card) th->agp_card->poll();
}

void core::ev_bx6_smbus(void *ptr, u64, u64, u32) {
    auto *th = static_cast<core *>(ptr);
    th->ev_bx6_smbus_id = 0;
    th->bx6.smbus.advance(th->bx6_now_ns());
    th->bx6_smbus_update_irq();
}

void core::ev_bat(void *ptr, u64, u64, u32) {
    auto *th = static_cast<core *>(ptr);
    // A BIOS reaches its 8042 initialization long before the keyboard's power-on self-test ends;
    // Award's POST 05 fails on a full output buffer and halts.
    if (th->clock.dynamic && th->clock.cpu_cycles < th->bat_cpu_due) {
        const u64 behind = th->bat_cpu_due - th->clock.cpu_cycles;
        th->scheduler.only_add_abs(
            static_cast<i64>(th->clock.now() + th->clock.nominal_cpu_duration(behind)), 0, th,
            &ev_bat, &th->ev_bat_live);
        return;
    }
    if (th->kbc.deliver_power_on_bat()) th->kbc_kick(KBC8042::core::PS2_BYTE_NS);
}

void core::ev_noop(void *, u64, u64, u32) {}

void core::ev_cpu_boundary(void *ptr, u64, u64, u32) {
    auto *th = static_cast<core *>(ptr);
    const bool check_irq = th->ev_cpu_boundary_irq_check;
    th->ev_cpu_boundary_irq_check = false;
    if (!check_irq) return;

    // Interrupt-frame construction can page fault.
    const i32 reason = X86_FAULT_SETJMP(th->cpu.fault_context());
    if (reason && th->host_mmu_enabled) X86::host_mmu::unblock_fault_signals();
    u32 consumed = 0;
    if (reason == 1) {
        consumed = th->cpu.finish_fault_step();
    } else if (reason == 2) {
        consumed = th->cpu.interrupted_step_cycles();
    } else if (reason == 3) {
        th->cpu.visit([](auto &selected_cpu) { selected_cpu.native_finish_host_mmu_bail(); });
    } else if (!th->cpu.service_pending_interrupt()) {
        return;
    } else {
        consumed = th->cpu.interrupted_step_cycles();
    }
    th->clock.advance_cpu(consumed ? consumed : (reason == 3 ? 0 : 1));
}

void core::kbc_kick(u64 delay_ns) {
    if (!ev_kbc_live)
        scheduler.only_add_abs(static_cast<i64>(clock.now() + clock.duration_ns(delay_ns)), 0,
                               this, &ev_kbc, &ev_kbc_live);
}

void core::ata_kick(u64 delay_ns) {
    if (ev_ata_live || !ata.pending_next) return;
    u64 due = clock.now() + clock.duration_ns(delay_ns);
    if (ata.rotating_timing && ata.selected() && ata.present()) {
        const u64 hz = clock.timing_hz();
        const u64 now_ns = clock.now_ns();
        u64 wait_ns = 0;
        if (ata.writing) {
            for (u32 i = 0; i < ata.xfer_total; ++i) {
                wait_ns += ata.media_timing.phase_delay_ns(
                    now_ns + wait_ns, static_cast<u64>(ata.xfer_lba) + i,
                    i, ata.xfer_total, true, ata.transfer_mode, controller_waits_enabled());
            }
        } else {
            wait_ns = ata.media_timing.phase_delay_ns(
                now_ns, ata.xfer_lba, ata.xfer_index, ata.xfer_total,
                false, ata.transfer_mode, controller_waits_enabled());
        }
        const u64 wait_ticks = static_cast<u64>(
            (static_cast<unsigned __int128>(wait_ns) * hz + 999'999'999u) /
            1'000'000'000u);
        due = clock.now() + std::max<u64>(1, wait_ticks);
    }
    ev_ata_id = scheduler.only_add_abs(static_cast<i64>(due), 0, this,
                                      &ev_ata, &ev_ata_live);
}

void core::ata_cancel_event() {
    if (ev_ata_id) scheduler.delete_if_exist(ev_ata_id);
    ev_ata_id = 0;
    ev_ata_live = false;
}

void core::fdc_irq() {
    pic[0].raise(6, true);
    pic[0].raise(6, false);
    update_intr();
}

void core::ata_irq() { // hard disk -> IRQ14 (slave PIC line 6)
    io.ide_bm[0].status |= 4; // the bus-master status register latches the drive's interrupt
    pic[1].raise(6, true);
    pic[1].raise(6, false);
    update_intr();
}

// Stepping costs the SPECIFY step rate per cylinder: 16 - SRT ms at 500 kbit/s; twice that at
// 250, half at 1 Mbit/s. A data command waits for its first sector to come under the head, then
// takes one sector period per sector; the disc turns at 300 RPM, 360 for a 5.25" high-density
// disc. Motor spin-up and head settling are the BIOS's own waits, as on hardware.
static u64 fdc_command_ns(const FDC82077::core &f, u32 dma_bytes, u64 now_ns) {
    const u32 spt = f.media ? std::max<u32>(1, f.media->g.spt) : FDC82077::core::SPT;
    const u32 cyls = f.media ? f.media->g.cyls : 80;
    const u64 kbps = spt >= 36 ? 1000 : spt >= 15 ? 500 : 250;
    const u64 step_ns = (16u - (f.srt & 15u)) * 1'000'000ull * 500 / kbps;
    const u64 rotation_ns = spt == 15 && cyls == 80 ? 166'666'667 : 200'000'000;
    const u64 sector_ns = rotation_ns / spt;
    const u64 phase = now_ns % rotation_ns;
    const auto until = [&](u64 angle) { return (angle + rotation_ns - phase) % rotation_ns; };
    switch (f.fifo_in[0] & 0x1F) {
        case 0x07: return f.cyl * step_ns; // RECALIBRATE: step out to track 0
        case 0x0F: { // SEEK
            const u8 target = f.fifo_in[2];
            return (target > f.cyl ? target - f.cyl : f.cyl - target) * step_ns;
        }
        case 0x05: case 0x06: { // WRITE/READ DATA from sector R
            if (!f.media_present()) return 2 * rotation_ns; // no ID field in two revolutions
            const u32 r = std::clamp<u32>(f.fifo_in[4], 1, spt);
            const u64 sectors = std::max<u64>(1, (dma_bytes + 511) / 512);
            return until((r - 1) * sector_ns) + sectors * sector_ns;
        }
        case 0x0A: return sector_ns - phase % sector_ns; // READ ID: the next sector header
        case 0x0D: return until(0) + rotation_ns; // FORMAT: from the index, one turn
        default: return 0;
    }
}

void core::fdc_start_command() {
    u8 c = fdc.fifo_in[0] & 0x1F;
    if (c == 0x07 || c == 0x0F) fdc.seek_busy = 1 << (fdc.fifo_in[1] & 3); // drive seeking
    fdc.exec_pending = true;
    const u64 ns = fdc_command_ns(fdc, static_cast<u32>(dma[0].count[2]) + 1, clock.now_ns());
    scheduler.only_add_abs(static_cast<i64>(clock.now() + clock.duration_ns(ns)), 0, this,
                           &ev_fdc, &ev_fdc_live);
}

void core::ev_fdc(void *ptr, u64, u64, u32) {
    auto *th = static_cast<core *>(ptr);
    auto &f = th->fdc;
    if (!f.exec_pending) return;
    f.exec_pending = false;
    f.seek_busy = 0;
    u8 cmd = f.fifo_in[0] & 0x1F;
    f.fifo_out_n = f.fifo_out_pos = 0;
    switch (cmd) {
        case 0x07: // RECALIBRATE
            f.cyl = 0;
            f.st0 = 0x20; // seek end
            f.irq_pending = true;
            th->fdc_irq();
            break;
        case 0x0F: // SEEK
            f.cyl = f.fifo_in[2];
            f.st0 = 0x20 | (f.fifo_in[1] & 7);
            f.irq_pending = true;
            th->fdc_irq();
            break;
        case 0x06: case 0x05: { // READ/WRITE DATA: DMA ch2 until terminal count
            u8 C = f.fifo_in[2], H = f.fifo_in[3], R = f.fifo_in[4];
            auto &d = th->dma[0];
            u32 remain = static_cast<u32>(d.count[2]) + 1;
            u8 st1 = 0;
            u8 eC = C, eH = H, eR = R;
            d.set_drq(2, true);
            if (!d.ready(2, cmd == 0x06)) st1 = 0x10; // overrun: DMA unavailable/wrong direction
            while (remain && !st1) {
                th->drive_activity |= 1u;
                u8 *sec = f.media ? f.media->sector_data(eC, eH, eR) : nullptr;
                // ST1 bit 2 (ND): no such sector; bit 0 (MA): no ID field at all, as with no disk.
                if (!sec) { st1 = f.media_present() ? 0x04 : 0x01; break; }
                u32 n = remain < floppy::pc::PC_SECSZ ? remain : floppy::pc::PC_SECSZ;
                for (u32 i = 0; i < n; i++) {
                    if (!d.ready(2, cmd == 0x06)) { st1 = 0x10; break; }
                    const u32 addr = (static_cast<u32>(th->io.dma_page[1]) << 16) | d.addr[2];
                    if (cmd == 0x06) th->mem_write8(addr, sec[i]);
                    else sec[i] = th->mem_read8(addr);
                    const bool terminal = d.advance(2);
                    remain--;
                    if (terminal) { remain = 0; break; }
                }
                if (st1) break;
                u32 spt = f.media ? f.media->g.spt : 18, heads = f.media ? f.media->g.heads : 2;
                if (++eR > spt) {
                    eR = 1;
                    if (++eH >= heads) { eH = 0; eC++; }
                }
            }
            d.set_drq(2, false);
            f.st0 = (st1 ? 0x40 : 0x00) | (H << 2);
            f.fifo_out[0] = f.st0;
            f.fifo_out[1] = st1;
            f.fifo_out[2] = 0;
            f.fifo_out[3] = eC;
            f.fifo_out[4] = eH;
            f.fifo_out[5] = eR;
            f.fifo_out[6] = 2; // N=512
            f.fifo_out_n = 7;
            f.cyl = C;
            th->fdc_irq();
            break;
        }
        case 0x0A: // READ ID
            f.st0 = f.fifo_in[1] & 7;
            f.fifo_out[0] = f.st0;
            f.fifo_out[1] = 0;
            f.fifo_out[2] = 0;
            f.fifo_out[3] = f.cyl;
            f.fifo_out[4] = (f.fifo_in[1] >> 2) & 1;
            f.fifo_out[5] = 1;
            f.fifo_out[6] = 2;
            f.fifo_out_n = 7;
            th->fdc_irq();
            break;
        default:
            break;
    }
}

void core::schedule_events() {
    for (u8 n = 0; n < 3; n++) io.pit_last[n] = clock.master_cycles;
    io.sample_base = clock.master_cycles;
    io.sample_no = 0;
    if (!ev_sample_live
#if !PC_AUDIO_PER_SAMPLE
        && (io.port61 & 2)
#endif
    ) {
        const u64 first_batch = (io.port61 & 2) ? 1 : PC_AUDIO_EVENT_BATCH;
        scheduler.only_add_abs(static_cast<i64>(clock.master_cycles + first_batch * clock.timing_hz() / 44100),
                               0, this, &ev_sample, &ev_sample_live);
    }
    if (!ev_frame_live)
        scheduler.only_add_abs_w_tag(static_cast<i64>(clock.master_cycles + clock.cycles_per_frame),
                                     0, this, &ev_frame, &ev_frame_live, 1);
    if (!ev_bat_live) {
        // Keyboard power-on time is independent of the selected CPU clock.
        scheduler.only_add_abs(static_cast<i64>(clock.master_cycles + clock.timed_cycles(150, 1000)),
                               0, this, &ev_bat, &ev_bat_live);
        bat_cpu_due = clock.cpu_cycles + clock.nominal_cpu_hz * 150 / 1000;
    }
    if (!ev_rtc_live)
        scheduler.only_add_abs(static_cast<i64>(clock.master_cycles + clock.timing_hz()), 0, this,
                               &ev_rtc, &ev_rtc_live);
    sched_irq0();
}

template<bool do_debug>
void core::run_block(void *ptr, u64 num_cycles, u64, u32) {
    auto *th = static_cast<core *>(ptr);
    const bool separated_clock = th->clock.dynamic_cpu;
    if (th->dynamic_clock_governor.enabled)
        th->cpu.visit([&](auto &cpu) { cpu.set_timestamp_rate(th->clock.cpu_hz / 1'000'000); });
    if (separated_clock && th->dynamic_clock_governor.enabled &&
        th->dynamic_clock_governor.frame_work_started.time_since_epoch().count() == 0)
        th->dynamic_clock_governor.frame_work_started = std::chrono::steady_clock::now();
    const u64 requested_master_end = th->scheduler.next_event_tc >= 0
        ? std::max(th->clock.master_cycles, static_cast<u64>(th->scheduler.next_event_tc))
        : th->clock.master_cycles + num_cycles;
    if (separated_clock) th->clock.begin_cpu_slice(requested_master_end);
    const bool dynamic = th->clock.dynamic;
    if (dynamic) th->begin_dynamic_slice(requested_master_end);
    u64 &execution_cycles = separated_clock ? th->clock.cpu_cycles : th->clock.master_cycles;
    const i64 *execution_deadline = separated_clock ? &th->clock.cpu_slice.deadline
                                                     : &th->scheduler.next_event_tc;
    th->cpu.template select_bus_access<do_debug>();
    const u64 target = dynamic ? static_cast<u64>(th->clock.cpu_slice.deadline)
                     : separated_clock      ? th->clock.cpu_target_at(requested_master_end)
                                       : requested_master_end;
    const i32 jump_reason = X86_FAULT_SETJMP(th->cpu.fault_context());
    if (jump_reason && th->host_mmu_enabled)
        X86::host_mmu::unblock_fault_signals();
    if (jump_reason) th->cpu.visit([](auto &selected_cpu) { selected_cpu.host_work_abandoned(); });
    // Host FP control belongs to the thread.
    th->cpu.visit([](auto &selected_cpu) {
        selected_cpu.fpu.apply_host_control();
    });
    if (jump_reason) {
        u32 c = jump_reason == 1 ? th->cpu.finish_fault_step()
                                 : jump_reason == 2   ? th->cpu.interrupted_step_cycles() : 0;
        const u32 settled =
            th->cpu.settle_virtual_block_escape(c, jump_reason != 3);
        if (jump_reason == 3)
            th->cpu.visit([](auto &selected_cpu) {
                selected_cpu.native_finish_host_mmu_bail();
            });
        const bool indexed_code_write_resume = jump_reason == 3 &&
            th->cpu.visit([](auto &selected_cpu) {
                return selected_cpu.has_native_code_write_ci_resume();
            });
#if defined(PC_CI_RUNTIME_PROFILES)
        if (!indexed_code_write_resume)
            th->cpu.visit([&](auto &selected_cpu) {
                selected_cpu.close_block_onehit_fault(execution_cycles + settled);
            });
#endif
        if (!indexed_code_write_resume) th->cpu.end_virtual_block();
        if (jump_reason != 3)
            execution_cycles += settled ? settled : 1;
        else
            execution_cycles += settled;
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    const bool profile_ci = th->cpu.ci_profile_enabled();
    const auto profile_start = profile_ci ? std::chrono::steady_clock::now()
                                          : std::chrono::steady_clock::time_point{};

#endif
    bool virtual_block_open = th->cpu.visit([](auto &selected_cpu) {
        return selected_cpu.virtual_block_is_active();
    });
    bool dynamic_idle = false;
    if (!do_debug) {
        auto &regs = th->cpu.regs();
        if (th->glide_swap_stall &&
            th->glide.num_pending_swaps() < GLIDE_SWAP_PENDING_WAIT)
            th->glide_swap_stall = false;
        const bool idle_ok = !(th->cpu.pin_intr() && regs.F.IF) && !th->cpu.pin_nmi() &&
                             !virtual_block_open;
        if (dynamic && (th->cpu.halted() || th->glide_swap_stall) && idle_ok) {
            th->clock.host.wait_until(th->clock.dynamic_counter_at(th->dynamic_service.event_board));
            dynamic_idle = true;
        } else if (!dynamic && th->glide_swap_stall && idle_ok) {
            th->cpu.idle_until(&execution_cycles, target);
        } else if (!(dynamic && th->dynamic_service.paced &&
                     th->dynamic_service.event_board > th->clock.master_cycles &&
                     th->pace_dynamic_slice())) {
            th->cpu.run(&execution_cycles, execution_deadline, target);
        }
        virtual_block_open = false;
    } else {
    u32 virtual_block_instructions = 0;
    const u32 virtual_instruction_limit = th->cpu.virtual_block_instruction_limit();
    while (true) {
        if (!virtual_block_open) {
            const bool event_due = *execution_deadline >= 0 &&
                execution_cycles >= static_cast<u64>(*execution_deadline);
#if PC_EVENT_PROFILE
            if (event_due) th->profile_event_deadline();
#endif
            if (event_due || (!th->virtual_blocks_enabled && execution_cycles >= target) ||
                (*execution_deadline < 0 && execution_cycles >= target))
                break;
            if (th->virtual_blocks_enabled) {
                th->cpu.begin_virtual_block();
                virtual_block_open = true;
                virtual_block_instructions = 0;
            }
        }
        auto &regs = th->cpu.regs();
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if constexpr (do_debug) {
            if (th->cpu_breakpoints) {
                const u32 pc = th->cpu.visit(
                    [](auto &cpu) { return cpu.segd[X86::SEG_CS].base + cpu.regs.EIP; });
                if (th->cpu_breakpoints->hit(pc)) {
                    ::dbg.do_break = 1;
                    break;
                }
            }
        }
#endif
        if (th->cpu.halted()) {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (th->cpu.irq_replaying()) {
                const u64 wake = th->cpu.replay_next_cyc();
                const u64 own_event = th->scheduler.first_event
                    ? static_cast<u64>(th->scheduler.first_event->timecode) : target;
                if (wake < own_event && wake < target) {
                    th->cpu.idle_until(&execution_cycles, wake);
                } else {
                    th->cpu.idle_until(&execution_cycles, std::min(target, own_event));
                    break;
                }
            } else
#endif
            if (!(th->cpu.pin_intr() && regs.F.IF) && !th->cpu.pin_nmi()) {
                // Sleeping is not retired work, but the architectural TSC must advance.
                th->cpu.idle_until(&execution_cycles, target);
                break;
            }
        }

        const auto diagnostic_ci_cell = [&] {
            if (!virtual_block_open) {
                th->cpu.begin_virtual_block();
                virtual_block_open = true;
            }
            th->cpu.run_virtual_block(&execution_cycles, execution_deadline, target, 1);
        };
        if constexpr (do_debug) {
            if (th->cpu_breakpoints && th->cpu_breakpoints->step_requested) {
                const u32 c = th->cpu.template debugger_step_unchecked<do_debug>(&execution_cycles);
                execution_cycles += c ? c : 1;
                virtual_block_open = false;
            } else {
                diagnostic_ci_cell();
            }
        } else {
            diagnostic_ci_cell();
        }
        if (th->cpu.reset_requested()) [[unlikely]] {
            if (virtual_block_open) {
                th->cpu.end_virtual_block();
                virtual_block_open = false;
            }
            virtual_block_instructions = 0;
            th->cpu.service_requested_reset();
            continue;
        }
        if constexpr (do_debug) {
            if (th->cpu_breakpoints && th->cpu_breakpoints->step_fire())
                ::dbg.do_break = 1;
        }
        if (::dbg.do_break) break;

        if (th->virtual_blocks_enabled) {
            virtual_block_instructions++;
            if (th->cpu.ends_virtual_block() || virtual_block_instructions >= virtual_instruction_limit) {
                th->cpu.end_virtual_block();
                virtual_block_open = false;
            }
        }
    }
    if (virtual_block_open) th->cpu.end_virtual_block();
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    if (profile_ci) {
        const auto elapsed = std::chrono::steady_clock::now() - profile_start;
        th->cpu.add_ci_profile_host_ns(
            static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()));
    }

#endif
    if (dynamic) {
        th->end_dynamic_slice(dynamic_idle);
    } else if (separated_clock) {
        th->clock.end_cpu_slice();
    }
}
