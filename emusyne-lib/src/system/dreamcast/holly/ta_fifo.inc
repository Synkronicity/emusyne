void core::TA_FIFO_DMA(u32 src_addr, u32 tx_len, void *src, u32 src_len)
{
    if (tx_len == 0) {
        printf("\nHOLLY TA DMA TRANSFER SIZE 0!?");
        return;
    }
    TA_FIFO_load(src_addr & 0xFFFFFF, tx_len, bus->RAM);
    bus->cpu.dmac.channels[2].SAR = src_addr + tx_len;
    bus->cpu.dmac.channels[2].CHCR.u &= 0xFFFFFFFE;
    bus->cpu.dmac.channels[2].DMATCR = 0x00000000;

    bus->sb.io.SB_C2DST = 0x00000000;
    bus->sb.io.SB_C2DLEN = 0x00000000;
}

void core::TA_FIFO_load(u32 src_addr, u32 tx_len, void *src)
{
#if DC_TA_PROF || DC_RENDLOG
    u64 start_ns = static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count());
    u64 start_tsc = emu_rdtsc();
    {
        dbg_ta_dmas++;
        dbg_ta_bursts += tx_len >> 5;
    }
#endif
    u32 bytes_tx = 0;
    auto *src_u8 = static_cast<u8 *>(src);
    for (u32 i = 0; i < tx_len; i += 32) {
        ta_bytes += 32; // render-done cost model
        if (ta_async_on) {
            ta_async_submit(src_u8 + (src_addr + i));
            bytes_tx += 32;
            if ((i & 0x1FFFu) == 0x1FE0u) ta_q.publish(); // publish every 256 bursts -> worker starts on big
            continue; // DMAs before they're fully submitted (shrinks drain)
        }
        if (ta.cmd_buffer_index >= 64) {
            printf("\nWARNING TOO BIG!");
            NOGOHERE;
        }
        memcpy(ta.cmd_buffer + ta.cmd_buffer_index, src_u8 + (src_addr + i), 32);
        ta.cmd_buffer_index += 32;
        bytes_tx += 32;
        TA_cmd();
    }
    if (ta_async_on) ta_q.publish(); // make this DMA's bursts visible to the worker now (mid-frame overlap)
    if (bytes_tx < tx_len) {
        printf("\nREVISIT THIS FOOL");
        printf("\nREVISIT THIS FOOL");
        printf("\nREVISIT THIS FOOL");
        printf("\nREVISIT THIS FOOL");
        printf("\nREVISIT THIS FOOL");
        printf("\nREVISIT THIS FOOL");
    }
#if DC_TA_PROF || DC_RENDLOG
    {
        dbg_ta_fifo_ns += static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count()) - start_ns;
        dbg_ta_tsc += emu_rdtsc() - start_tsc;
    }
#endif
}

    void core::write_ta_fifo(u32 addr, u8 size, u64 val, bool *success) {
    auto push32 = [&](u32 word) {
#if DC_RENDLOG
        ta_hash32(word);
#endif
        ta_bytes += 4; // render-done cost model
        if (ta_async_on) {
            // Stage into a producer-local 32-byte burst, hand off to the worker on each full burst.
            cW32(ta_stage, ta_stage_idx, word);
            ta_stage_idx += 4;
            if (ta_stage_idx == 32) {
#if DC_TA_PROF || DC_RENDLOG
                dbg_ta_wr_bursts++;
#endif
                ta_async_submit(ta_stage);
                ta_q.publish();
                ta_stage_idx = 0;
            }
            return;
        }
        cW32(ta.cmd_buffer, ta.cmd_buffer_index, word);
        ta.cmd_buffer_index += 4;

        if ((ta.cmd_buffer_index & 0x1F) == 0) {
            TA_cmd();
        }

        assert(ta.cmd_buffer_index < sizeof(ta.cmd_buffer));
    };

    if (size == 4) {
        push32(static_cast<u32>(val));
        return;
    }

    if (size == 8) {
        push32(static_cast<u32>(val));
        push32(static_cast<u32>(val >> 32));
        return;
    }

    printf("\nWARN TA FIFO write size %d addr=%08x val=%08llx", size, addr, val);
}

void core::ta_fifo_burst32(const u8 *data) {
#if DC_TA_PROF || DC_RENDLOG
    dbg_ta_sq_bursts++;
    u64 start_tsc = emu_rdtsc();
#endif
#if DC_RENDLOG
    for (u32 i = 0; i < 32; i += 4) {
        u32 word;
        memcpy(&word, data + i, 4);
        ta_hash32(word);
    }
#endif
    ta_bytes += 32; // render-done cost model
    if (ta_async_on) { ta_async_submit(data);
        if (++ta_sq_pub_ctr >= 32) { // batch: one head store per 32 SQ bursts
            ta_q.publish();
            ta_sq_pub_ctr = 0;
        }
#if DC_TA_PROF || DC_RENDLOG
        dbg_ta_tsc += emu_rdtsc() - start_tsc;
#endif
        return;
    }
    ta_process_burst(data);
#if DC_TA_PROF || DC_RENDLOG
    dbg_ta_tsc += emu_rdtsc() - start_tsc;
#endif
}

// Worker-thread body (also the synchronous path): accumulate a 32-byte burst and run one TA command.
void core::ta_process_burst(const u8 *data) {
    memcpy(ta.cmd_buffer + ta.cmd_buffer_index, data, 32);
    ta.cmd_buffer_index += 32;
    TA_cmd();
    assert(ta.cmd_buffer_index < sizeof(ta.cmd_buffer));
}

// list_type -> list-complete IRQ, or hirq_render_done_video as the "no IRQ for this list" sentinel.
interruptmasks core::ta_list_irq(u32 list_type) {
    switch (list_type) {
        case HPL_opaque: return hirq_opaque_list;
        case HPL_opaque_mv: return hirq_opaque_modifier_list;
        case HPL_punchthru: return hirq_punchthru;
        case HPL_translucent: return hirq_translucent_list;
        case HPL_translucent_mv: return hirq_translucent_modifier_list;
        default: return hirq_render_done_video; // sentinel: no list-complete IRQ
    }
}

// TA_cmd_len, but resolved against the producer mirror (ta_prod) instead of the worker-owned ta.*.
u32 core::ta_prod_cmd_len(PCW cmd) {
    switch (cmd.para_type) {
        case 0: case 1: case 2: case 3: case 5: case 6: return 32;
        case 4: return poly_size(get_polygon_typenum(cmd.u & 0xFF));
        case 7:
            if (ta_prod.sprite) return 64;
            if (ta_prod.list_type == 1 || ta_prod.list_type == 3) return 64;
            return vertex_size(get_vertex_typenum(ta_prod.glob_lo8));
    }
    return 32; // garbage PCW: stay robust (don't crash the producer), worker will report the bad type
}

void core::ta_prod_reset() {
    ta_prod.bursts_left = 0;
    ta_prod.list_type = HPL_none;
    ta_prod.first_gp = true;
    ta_prod.sprite = false;
    ta_prod.glob_lo8 = 0;
}

// SH4-thread producer: track parameter boundaries as bursts are submitted and raise the list-complete
// IRQ the instant an END_OF_LIST parameter lands. Mirrors exactly the state TA_cmd/TA_cmd_len consult
// (first_gp/list_type/sprite/global low byte), so it agrees bit-for-bit with the worker's own parse.
void core::ta_producer_step(const u8 *burst32) {
    if (ta_prod.bursts_left) { // mid-parameter continuation chunk
        ta_prod.bursts_left--;
        return;
    }

    PCW cmd;
    memcpy(&cmd.u, burst32, 4); // at a boundary: this burst's first word is a real PCW
    const u32 para_type = cmd.para_type;

    if (para_type < 6 && ta_prod.first_gp) { // TA_cmd: first global param of a list establishes list_type
        ta_prod.first_gp = false;
        if (cmd.list_type <= HPL_punchthru) ta_prod.list_type = cmd.list_type;
    }
    if (para_type == 4) { // poly/MV header
        ta_prod.sprite = false;
        ta_prod.glob_lo8 = cmd.u & 0xFF;
    } else if (para_type == 5) { // sprite header
        ta_prod.sprite = true;
        ta_prod.glob_lo8 = cmd.u & 0xFF;
    } else if (para_type == 6) { ta_prod.glob_lo8 = cmd.u & 0xFF; } // reserved global

    if (para_type == 0) { // END_OF_LIST -- raise here, on the thread that owns the scheduler
        interruptmasks irqn = ta_list_irq(ta_prod.list_type);
        if (irqn != hirq_render_done_video) bus->sb.raise_interrupt(irqn, 200);
        ta_prod.list_type = HPL_none;
        ta_prod.first_gp = true;
        return; // control param is 32B -> bursts_left stays 0 (next burst is a boundary)
    }
    ta_prod.bursts_left = (ta_prod_cmd_len(cmd) >> 5) - 1;
}

void core::ta_async_submit(const u8 *burst32) {
    ta_producer_step(burst32); // detect END_OF_LIST + raise the IRQ before the worker even sees the burst
    ta_q.submit(burst32);
}

void core::set_ta_async(bool on) {
    if (on == ta_async_on) return;
    if (on) {
        ta_prod_reset();
        ta_q.start([this](const u8 *burst) {
            t_ta_worker = true;
            ta_process_burst(burst);
        });
        ta_async_on = true;
    } else {
        ta_q.drain();
        ta_async_on = false;
        ta_q.stop();
    }
}
