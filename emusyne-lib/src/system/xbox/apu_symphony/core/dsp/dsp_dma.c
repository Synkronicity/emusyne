/*
 * MCPX DSP DMA
 *
 * Copyright (c) 2015 espes
 * Copyright (c) 2020-2021 Matt Borgerson
 * Copyright (c) 2026 Will Bonnett
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "symphony_qemu_shim.h"
#include "debug.h"
#include "dsp_dma.h"
#include "dsp_dma_regs.h"
#include "interp/dsp_cpu.h"
#include "interp/dsp_cpu_regs.h"

static inline uint32_t *dsp_dma_direct_ptr(dsp_core_t *core, int space,
                                           uint32_t addr, uint32_t count)
{
    if (!core || count == 0u) {
        return NULL;
    }
    if (space == DSP_SPACE_X) {
        /* Mixbuffer windows (X:$1400..$17FF and alias X:$0C00..$0FFF) take
         * precedence over core->xram (DSP_XRAM_SIZE == 0x1000), matching
         * dsp56k_read_memory / write_memory_raw in dsp_cpu.c. */
        if (addr >= DSP_MIXBUFFER_BASE &&
            (uint64_t)addr + count <= DSP_MIXBUFFER_BASE + DSP_MIXBUFFER_SIZE) {
            return &core->mixbuffer[addr - DSP_MIXBUFFER_BASE];
        }
        if (addr >= 0x0C00u &&
            (uint64_t)addr + count <= 0x0C00u + DSP_MIXBUFFER_SIZE) {
            return &core->mixbuffer[addr - 0x0C00u];
        }
        if (addr < 0x0C00u && (uint64_t)addr + count <= 0x0C00u &&
            (uint64_t)addr + count <= DSP_XRAM_SIZE) {
            return &core->xram[addr];
        }
        if (addr >= (0x0C00u + DSP_MIXBUFFER_SIZE) &&
            addr < DSP_MIXBUFFER_BASE &&
            (uint64_t)addr + count <= DSP_MIXBUFFER_BASE &&
            (uint64_t)addr + count <= DSP_XRAM_SIZE) {
            return &core->xram[addr];
        }
    } else if (space == DSP_SPACE_Y) {
        uint32_t yram_limit = core->is_gp
            ? (uint32_t)DSP_YRAM_SIZE
            : (uint32_t)MIN((uint32_t)DSP_YRAM_SIZE, 0x0800u);
        if (addr < yram_limit && (uint64_t)addr + count <= yram_limit) {
            return &core->yram[addr];
        }
    }
    return NULL;
}

#if defined(DEBUG) && DEBUG_DSP

static const char *const buffer_names[] = {
    "fifo0",            /* 0x0 */
    "fifo1",            /* 0x1 */
    "fifo2",            /* 0x2 */
    "fifo3",            /* 0x3 */
    "<unknown-0x4>",    /* 0x4 */
    "<unknown-0x5>",    /* 0x5 */
    "<unknown-0x6>",    /* 0x6 */
    "<unknown-0x7>",    /* 0x7 */
    "<unknown-0x8>",    /* 0x8 */
    "<unknown-0x9>",    /* 0x9 */
    "<unknown-0xa>",    /* 0xA */
    "<unknown-0xb>",    /* 0xB */
    "<unknown-0xc>",    /* 0xC */
    "<unknown-0xd>",    /* 0xD */
    "scratch-circular", /* 0xE */
    "scratch"           /* 0xF */
};

static const char *const format_names[] = {
    "8 bit",         /* 0x0 */
    "16 bit",        /* 0x1 */
    "24 bit msb",    /* 0x2 */
    "32 bit",        /* 0x3 */
    "<invalid-0x4>", /* 0x4 */
    "<invalid-0x5>", /* 0x5 */
    "24 bit lsb",    /* 0x6 */
    "<invalid-0x7>"  /* 0x7 */
};

static const char *const space_names[] = {
    "x", /* DSP_SPACE_X, 0x0 */
    "y", /* DSP_SPACE_Y, 0x1 */
    "p"  /* DSP_SPACE_P, 0x2 */
};

#endif

static void scratch_circular_copy(
    DSPDMAState *s,
    uint32_t     scratch_base,
    uint32_t    *scratch_offset,
    uint32_t     scratch_size,
    uint32_t     transfer_size,
    uint8_t     *scratch_buf,
    int          direction)
{
    if (*scratch_offset >= scratch_size) {
        // fprintf(stderr, "Initial scratch offset exceeds scratch size! Wrapping\n");
        *scratch_offset = 0;
    }

    uint32_t buf_offset = 0;

    while (transfer_size > 0) {
        size_t bytes_until_wrap = scratch_size - *scratch_offset;
        size_t chunk_size = MIN(transfer_size, bytes_until_wrap);
        uint32_t scratch_addr = scratch_base + *scratch_offset;

        // R/W to scratch memory from chunk in buffer
        s->scratch_rw(s->rw_opaque, &scratch_buf[buf_offset], scratch_addr, chunk_size, direction);

        // Advance scratch pointer, wrap if we've reached the end
        *scratch_offset += chunk_size;
        if (*scratch_offset >= scratch_size) {
            *scratch_offset = 0;
        }

        transfer_size -= chunk_size;
        buf_offset += chunk_size;
    }
}

static void dsp_dma_run(DSPDMAState *s)
{
    if (!(s->control & DMA_CONTROL_RUNNING)
        || (s->control & DMA_CONTROL_FROZEN)) {
        return;
    }

#ifdef EMUSYNE_SYMPHONY_BUILD
    uint32_t tap_nodes = 0u;
    uint32_t tap_bases[6] = { 0 };
    float tap_words[6][32];
#endif

    while (!(s->next_block & NODE_POINTER_EOL)) {
        uint32_t addr = s->next_block & NODE_POINTER_VAL;
        uint32_t block_addr = 0;
        int block_space = DSP_SPACE_X;

        if (addr + 6 < 0x1800) {
            block_space = DSP_SPACE_X;
            block_addr = addr;
        } else if (addr >= 0x1800 && addr + 6 < 0x2000) {
            block_space = DSP_SPACE_Y;
            block_addr = addr - 0x1800;
        } else if (addr >= 0x2800 && addr + 6 < 0x3800) {
            block_space = DSP_SPACE_P;
            block_addr = addr - 0x2800;
        } else {
            s->eol = true;
            break;
        }

        uint32_t next_block, control, count, dsp_offset, scratch_offset, scratch_base, raw_scratch_size;
        const uint32_t *hdr_ptr = dsp_dma_direct_ptr(s->fast_core, block_space, block_addr, 7u);
        if (hdr_ptr) {
            next_block     = hdr_ptr[0];
            control        = hdr_ptr[1];
            count          = hdr_ptr[2];
            dsp_offset     = hdr_ptr[3];
            scratch_offset = hdr_ptr[4];
            scratch_base   = hdr_ptr[5];
            raw_scratch_size = hdr_ptr[6];
        } else {
            next_block     = s->mem_read(s->mem_opaque, block_space, block_addr);
            control        = s->mem_read(s->mem_opaque, block_space, block_addr+1);
            count          = s->mem_read(s->mem_opaque, block_space, block_addr+2);
            dsp_offset     = s->mem_read(s->mem_opaque, block_space, block_addr+3);
            scratch_offset = s->mem_read(s->mem_opaque, block_space, block_addr+4);
            scratch_base   = s->mem_read(s->mem_opaque, block_space, block_addr+5);
            raw_scratch_size = s->mem_read(s->mem_opaque, block_space, block_addr+6);
        }
        uint32_t scratch_size = raw_scratch_size + 1u;

        s->next_block = next_block;
        if (s->next_block & NODE_POINTER_EOL) {
            s->eol = true;
        }

        /* Decode control word */
        bool     dsp_interleave          = (control >> 0) & 1;
        bool     direction               = control & NODE_CONTROL_DIRECTION;
        uint32_t unk2                    = (control >>  2) & 0x3;
        bool     buffer_offset_writeback = (control >>  4) & 1;
        uint32_t buf_id                  = (control >>  5) & 0xf;
        // bool     unk9                    = (control >>  9) & 1; /* FIXME: What does this do? */
        uint32_t format                  = (control >> 10) & 0x7;
        bool     unk13                   = (control >> 13) & 1;
        // uint32_t dsp_step                = (control >> 14) & 0x3FF; // FIXME

        /* Decode count for interleaved mode */
        uint32_t channel_count = (count & 0xF) + 1;
        uint32_t block_count = count >> 4;
        uint32_t total_items = dsp_interleave ? (block_count * channel_count) : count;
        (void)unk2;
        (void)unk13;

        unsigned int item_size = 4;
        uint32_t item_mask = 0xffffffff;
        // bool lsb = (format == 6); // FIXME

        switch(format) {
        case 0:
            item_size = 1;
            item_mask = 0x000000ff;
            break;
        case 1:
            item_size = 2;
            item_mask = 0x0000ffff;
            break;
        case 2:
        case 6:
            item_size = 4;
            item_mask = 0x00ffffff;
            break;
        default:
#ifdef EMUSYNE_SYMPHONY_BUILD
            SYMPHONY_LOG("Unknown DSP DMA format: 0x%x", format);
            continue;
#else
            fprintf(stderr, "Unknown dsp dma format: 0x%x\n", format);
            assert(!"Unknown dsp dma format");
            break;
#endif
        }

        uint32_t item_align_mask = ~(item_size - 1);
        uint32_t aligned_scratch_base = scratch_base & item_align_mask;
        uint32_t aligned_scratch_offset = scratch_offset & item_align_mask;
        uint32_t aligned_scratch_size = scratch_size & item_align_mask;
        if (aligned_scratch_size < item_size) {
            aligned_scratch_size = item_size;
        }
        size_t scratch_addr = aligned_scratch_base + aligned_scratch_offset;
        uint32_t mem_address = 0;
        int mem_space = DSP_SPACE_X;
        bool is_zero_generator = ((dsp_offset & 0x4000) != 0 || dsp_offset >= 0x4000);

        if (dsp_offset + total_items <= 0x1800) {
            mem_space = DSP_SPACE_X;
            mem_address = dsp_offset;
        } else if (dsp_offset >= 0x1800 && dsp_offset + total_items <= 0x2000) {
            mem_space = DSP_SPACE_Y;
            mem_address = dsp_offset - 0x1800;
        } else if (dsp_offset >= 0x2800 && dsp_offset + total_items <= 0x3800) {
            mem_space = DSP_SPACE_P;
            mem_address = dsp_offset - 0x2800;
        } else if (is_zero_generator) {
            mem_space = DSP_SPACE_X;
            mem_address = dsp_offset;
        } else {
            continue;
        }

        size_t transfer_size = (size_t)total_items * item_size;

        if (transfer_size > s->scratch_buf_size) {
            s->scratch_buf_size = MAX(transfer_size, (size_t)16384u);
            s->scratch_buf = g_realloc(s->scratch_buf, s->scratch_buf_size);
        }
        uint8_t *scratch_buf = s->scratch_buf;

        if (direction) {
            const uint32_t *direct_src = is_zero_generator
                ? NULL
                : dsp_dma_direct_ptr(s->fast_core, mem_space, mem_address, total_items);
            if (dsp_interleave) {
                transfer_size = (size_t)block_count * item_size * channel_count;

                // Interleave samples
                for (uint32_t i = 0; i < block_count; i++) {
                    for (uint32_t ch = 0; ch < channel_count; ch++) {
                        uint32_t idx = ch * block_count + i;
                        uint32_t v = is_zero_generator
                            ? 0u
                            : (direct_src ? direct_src[idx]
                                          : s->mem_read(s->mem_opaque, mem_space, mem_address + idx));
                        switch(item_size) {
                        case 1:
                            scratch_buf[i * channel_count + ch] = (uint8_t)(v >> 16);
                            break;
                        case 2:
                            stw_le_p(scratch_buf + i*2*channel_count + ch*2, (uint16_t)(v >> 8));
                            break;
                        case 4:
                            stl_le_p(scratch_buf + i*4*channel_count + ch*4, v);
                            break;
                        default:
#ifdef EMUSYNE_SYMPHONY_BUILD
                            SYMPHONY_LOG("Invalid DSP DMA item size %u", item_size);
#else
                            assert(!"Invalid dsp dma item size for interleaved samples");
#endif
                            break;
                        }
                    }
                }
            } else if (is_zero_generator) {
                memset(scratch_buf, 0, transfer_size);
            } else if (direct_src && item_size == 4u) {
                for (uint32_t i = 0; i < count; i++) {
                    stl_le_p(scratch_buf + i * 4u, direct_src[i]);
                }
            } else {
                for (uint32_t i = 0; i < count; i++) {
                    uint32_t v = direct_src
                        ? direct_src[i]
                        : s->mem_read(s->mem_opaque, mem_space, mem_address+i);
                    switch(item_size) {
                    case 1:
                        scratch_buf[i] = (uint8_t)(v >> 16);
                        break;
                    case 2:
                        stw_le_p(scratch_buf + i*2, (uint16_t)(v >> 8));
                        break;
                    case 4:
                        stl_le_p(scratch_buf + i*4, v);
                        break;
                    default:
#ifdef EMUSYNE_SYMPHONY_BUILD
                        SYMPHONY_LOG("Invalid DSP DMA item size %u", item_size);
#else
                        assert(!"Invalid dsp dma item size");
#endif
                        break;
                    }
                }
            }

#ifdef EMUSYNE_SYMPHONY_BUILD
            if (s->surround_tap != NULL) {
                bool is_surr_node = !is_zero_generator && !dsp_interleave &&
                                    buf_id == 0xEu && format == 6u &&
                                    raw_scratch_size == 0x7FFu && count == 32u;
                if (is_surr_node) {
                    tap_bases[tap_nodes] = aligned_scratch_base;
                    for (uint32_t k = 0u; k < 32u; k++) {
                        uint32_t w = ldl_le_p(scratch_buf + k * 4u);
                        int32_t q23 = (int32_t)(w << 8u) >> 8;
                        tap_words[tap_nodes][k] = (float)q23 * (1.0f / 8388608.0f);
                    }
                    tap_nodes++;
                    if (tap_nodes == 6u) {
                        uint32_t first = tap_bases[0];
                        for (uint32_t n = 1u; n < 6u; n++) {
                            if (tap_bases[n] < first) {
                                first = tap_bases[n];
                            }
                        }
                        int slot[6] = { -1, -1, -1, -1, -1, -1 };
                        bool valid_set = true;
                        for (uint32_t n = 0u; n < 6u; n++) {
                            uint32_t step = tap_bases[n] - first;
                            if ((step & 0x7FFu) != 0u || (step >> 11u) >= 6u ||
                                slot[step >> 11u] >= 0) {
                                valid_set = false;
                                break;
                            }
                            slot[step >> 11u] = (int)n;
                        }
                        if (valid_set) {
                            /* GP 6-ring order: 0=FL, 1=FC, 2=FR, 3=RL, 4=RR, 5=LFE
                             * Symphony SMPTE ch6: 0=FL, 1=FR, 2=FC, 3=LFE, 4=RL, 5=RR */
                            float ch6_tap[32][6];
                            for (uint32_t k = 0u; k < 32u; k++) {
                                ch6_tap[k][0] = tap_words[slot[0]][k];
                                ch6_tap[k][1] = tap_words[slot[2]][k];
                                ch6_tap[k][2] = tap_words[slot[1]][k];
                                ch6_tap[k][3] = tap_words[slot[5]][k];
                                ch6_tap[k][4] = tap_words[slot[3]][k];
                                ch6_tap[k][5] = tap_words[slot[4]][k];
                            }
                            s->surround_tap(s->rw_opaque, ch6_tap);
                            tap_nodes = 0u;
                        } else {
                            for (uint32_t n = 0u; n < 5u; n++) {
                                tap_bases[n] = tap_bases[n + 1u];
                                memcpy(tap_words[n], tap_words[n + 1u], sizeof(tap_words[0]));
                            }
                            tap_nodes = 5u;
                        }
                    }
                } else {
                    tap_nodes = 0u;
                }
            }
#endif

            /* FIXME: Move to function; then reuse for both directions */
            switch (buf_id) {
            case 0x0:
            case 0x1:
            case 0x2:
            case 0x3:
                s->fifo_rw(s->rw_opaque, scratch_buf, buf_id, transfer_size, 1);
                break;
            case 0xE:
                scratch_circular_copy(s, aligned_scratch_base, &aligned_scratch_offset, aligned_scratch_size, transfer_size, scratch_buf, 1);
                break;
            case 0xF:
                s->scratch_rw(s->rw_opaque, scratch_buf, scratch_addr, transfer_size, 1);
                break;
            default:
#ifdef EMUSYNE_SYMPHONY_BUILD
                SYMPHONY_LOG("Unknown DSP DMA write buffer: 0x%x", buf_id);
#else
                fprintf(stderr, "Unknown DSP DMA buffer: 0x%x\n", buf_id);
                assert(!"Unknown dsp dma buffer");
#endif
                break;
            }
        } else {
#ifdef EMUSYNE_SYMPHONY_BUILD
            tap_nodes = 0u;
            if (dsp_interleave) {
                SYMPHONY_LOG("Unsupported interleaved DSP DMA read ignored");
                continue;
            }
#else
            assert(!dsp_interleave);
#endif

            if (buf_id == 0xe) {
                scratch_circular_copy(s, aligned_scratch_base, &aligned_scratch_offset, aligned_scratch_size, transfer_size, scratch_buf, 0);
            } else if (buf_id == 0xf) {
                s->scratch_rw(s->rw_opaque, scratch_buf, scratch_addr, transfer_size, 0);
            } else {
#ifdef EMUSYNE_SYMPHONY_BUILD
                SYMPHONY_LOG("Unhandled DSP DMA read buffer: 0x%x", buf_id);
                memset(scratch_buf, 0, transfer_size);
#else
                fprintf(stderr, "Unhandled DSP DMA buffer: 0x%x\n", buf_id);
                assert(!"Unhandled dsp dma buffer");
#endif
            }

            if (!is_zero_generator) {
                uint32_t *direct_dst = dsp_dma_direct_ptr(s->fast_core, mem_space, mem_address, count);
                if (direct_dst && item_size == 4u) {
                    for (uint32_t i = 0; i < count; i++) {
                        direct_dst[i] = ldl_le_p(scratch_buf + i * 4u) & item_mask;
                    }
                } else {
                    for (uint32_t i = 0; i < count; i++) {
                        uint32_t v;
                        switch(item_size) {
                        case 1:
                            v = ((uint32_t)scratch_buf[i] << 16) & 0x00ffffffu;
                            break;
                        case 2:
                            v = ((uint32_t)lduw_le_p(scratch_buf + i*2)) << 8;
                            break;
                        case 4:
                            v = ldl_le_p(scratch_buf + i*4) & item_mask;
                            break;
                        default:
                            v = 0;
#ifdef EMUSYNE_SYMPHONY_BUILD
                            SYMPHONY_LOG("Invalid DSP DMA item size %u", item_size);
#else
                            assert(!"Invalid dsp dma item size");
#endif
                            break;
                        }

                        if (direct_dst) {
                            direct_dst[i] = v;
                        } else {
                            s->mem_write(s->mem_opaque, mem_space, mem_address+i, v);
                        }
                    }
                }
            }
        }

        if (buffer_offset_writeback) {
            uint32_t *wb_ptr = dsp_dma_direct_ptr(s->fast_core, block_space, block_addr + 4u, 1u);
            if (wb_ptr) {
                *wb_ptr = aligned_scratch_offset;
            } else {
                s->mem_write(s->mem_opaque, block_space, block_addr+4, aligned_scratch_offset);
            }
        }

    }
}

uint32_t dsp_dma_read(DSPDMAState *s, DSPDMARegister reg)
{
    switch (reg) {
    case DMA_CONFIGURATION:
        return s->configuration;
    case DMA_CONTROL:
        if (s->control & DMA_CONTROL_RUNNING) {
            s->dma_read_count++;
            if (s->dma_read_count > 2) {
                s->control &= ~DMA_CONTROL_RUNNING;
                s->control |= DMA_CONTROL_STOPPED;
                s->dma_read_count = 0;
            }
        }
        return s->control;
    case DMA_START_BLOCK:
        return s->start_block;
    case DMA_NEXT_BLOCK:
        return s->next_block;
    default:
        assert(!"Invalid register for dsp_dma_read");
    }
    return 0;
}

void dsp_dma_write(DSPDMAState *s, DSPDMARegister reg, uint32_t v)
{
    switch (reg) {
    case DMA_CONFIGURATION:
        s->configuration = v;
        break;
    case DMA_CONTROL:
        switch(v & DMA_CONTROL_ACTION) {
        case DMA_CONTROL_ACTION_START:
            s->control |= DMA_CONTROL_RUNNING;
            s->control &= ~DMA_CONTROL_STOPPED;
            s->dma_read_count = 0;
            break;
        case DMA_CONTROL_ACTION_STOP:
            s->control |= DMA_CONTROL_STOPPED;
            s->control &= ~DMA_CONTROL_RUNNING;
            break;
        case DMA_CONTROL_ACTION_FREEZE:
            s->control |= DMA_CONTROL_FROZEN;
            break;
        case DMA_CONTROL_ACTION_UNFREEZE:
            s->control &= ~DMA_CONTROL_FROZEN;
            break;
        default:
#ifdef EMUSYNE_SYMPHONY_BUILD
            SYMPHONY_LOG("Invalid DMA_CONTROL action: 0x%x", v & DMA_CONTROL_ACTION);
#else
            assert(!"Invalid DMA_CONTROL action");
#endif
            break;
        }
        dsp_dma_run(s);

        // IDK about this, but need to stop somehow?
        // s->control |= DMA_CONTROL_STOPPED;
        break;
    case DMA_START_BLOCK:
        s->start_block = v;
        break;
    case DMA_NEXT_BLOCK:
        s->next_block = v;
        break;
    default:
        assert(!"Invalid dma write register");
    }
}

