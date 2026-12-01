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
        ta_bytes += 32;
        if (ta.cmd_buffer_index >= 64) {
            printf("\nWARNING TOO BIG!");
            NOGOHERE;
        }
        memcpy(ta.cmd_buffer + ta.cmd_buffer_index, src_u8 + (src_addr + i), 32);
        ta.cmd_buffer_index += 32;
        bytes_tx += 32;
        TA_cmd();
    }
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
        ta_bytes += 4;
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
    ta_bytes += 32;
    ta_process_burst(data);
#if DC_TA_PROF || DC_RENDLOG
    dbg_ta_tsc += emu_rdtsc() - start_tsc;
#endif
}

void core::ta_process_burst(const u8 *data) {
    memcpy(ta.cmd_buffer + ta.cmd_buffer_index, data, 32);
    ta.cmd_buffer_index += 32;
    TA_cmd();
    assert(ta.cmd_buffer_index < sizeof(ta.cmd_buffer));
}

interruptmasks core::ta_list_irq(u32 list_type) {
    switch (list_type) {
        case HPL_opaque: return hirq_opaque_list;
        case HPL_opaque_mv: return hirq_opaque_modifier_list;
        case HPL_punchthru: return hirq_punchthru;
        case HPL_translucent: return hirq_translucent_list;
        case HPL_translucent_mv: return hirq_translucent_modifier_list;
        default: return hirq_render_done_video;
    }
}
