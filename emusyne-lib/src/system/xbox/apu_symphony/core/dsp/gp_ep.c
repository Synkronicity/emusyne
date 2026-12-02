/*
 * QEMU MCPX Audio Processing Unit implementation
 *
 * Copyright (c) 2012 espes
 * Copyright (c) 2018-2019 Jannik Vogel
 * Copyright (c) 2019-2025 Matt Borgerson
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

#include "apu_int.h"
#include "interp/dsp_cpu.h"
#include "ep_yrom.h"
#include "hle_freeverb.h"
#include "hle_binaural.h"

#define EP_SUBFRAME_CYCLES 12800
#define GP_MAX_SUBFRAME_CYCLES 100000
#define GP_LLE_FX_GAIN 0.35f

_Static_assert(DSP_MIXBUFFER_BASE == GP_DSP_MIXBUF_BASE &&
               DSP_MIXBUFFER_SIZE == NUM_MIXBINS * NUM_SAMPLES_PER_FRAME,
               "GP mixbuffer layout mismatch");

static uint8_t ep_silence[sizeof(int16_t[256][6])] = { 0 };

#ifndef EMUSYNE_SYMPHONY_BUILD
static HleFreeverbState s_freeverb;
static HleBinauralState s_binaural;
static int s_gp_handshake_subframes = 64;
static EpLfeBiquadState s_lfe_biquads[4];
static bool s_prev_5_1_active;
static bool s_prev_lfe_lpf_enabled;
#endif

static inline float clampf(float v, float min_val, float max_val)
{
    if (v < min_val) {
        return min_val;
    }
    if (v > max_val) {
        return max_val;
    }
    return v;
}

static inline double q23_to_double(uint32_t w)
{
    int32_t s = (int32_t)(w << 8) >> 8;
    return (double)s * (1.0 / 8388608.0);
}

static void ep_lfe_filter_reset(MCPXAPUState *d)
{
#ifdef EMUSYNE_SYMPHONY_BUILD
    memset(d->lfe_biquads, 0, sizeof(d->lfe_biquads));
    d->prev_5_1_active = false;
    d->prev_lfe_lpf_enabled = false;
#else
    (void)d;
    memset(s_lfe_biquads, 0, sizeof(s_lfe_biquads));
    s_prev_5_1_active = false;
    s_prev_lfe_lpf_enabled = false;
#endif
}

static void ep_lfe_filter_subframe(MCPXAPUState *d, float ch6[NUM_SAMPLES_PER_FRAME][6])
{
    double a1[4], a2[4], b0[4], b1[4], b2[4];
    for (int s = 0; s < 4; s++) {
        a1[s] = 2.0 * q23_to_double(ep_yrom[s * 5 + 0]);
        a2[s] =       q23_to_double(ep_yrom[s * 5 + 1]);
        b0[s] =       q23_to_double(ep_yrom[s * 5 + 2]);
        b1[s] = 2.0 * q23_to_double(ep_yrom[s * 5 + 3]);
        b2[s] =       q23_to_double(ep_yrom[s * 5 + 4]);
    }

#ifdef EMUSYNE_SYMPHONY_BUILD
    EpLfeBiquadState *biquads = d->lfe_biquads;
#else
    (void)d;
    EpLfeBiquadState *biquads = s_lfe_biquads;
#endif

    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        double x = isfinite(ch6[i][3]) ? (double)ch6[i][3] : 0.0;
        for (int s = 0; s < 4; s++) {
            EpLfeBiquadState *st = &biquads[s];
            double y = b0[s] * x + b1[s] * st->x1 + b2[s] * st->x2
                       - a1[s] * st->y1 - a2[s] * st->y2;
            if (!isfinite(y)) {
                y = 0.0;
            } else if (fabs(y) < 1.0e-20) {
                y = 0.0;
            }
            st->x2 = st->x1;
            st->x1 = x;
            st->y2 = st->y1;
            st->y1 = y;
            x = y;
        }
        ch6[i][3] = clampf((float)x, -1.0f, 1.0f);
    }
}

static inline int16_t float_to_s16(float v)
{
    if (v >= 1.0f) {
        return 32767;
    } else if (v <= -1.0f) {
        return -32768;
    }
    return (int16_t)lrintf(v * 32767.0f);
}

static inline uint32_t float_to_24b_clamped(float v)
{
    if (isnan(v)) {
        return 0;
    }
    v = clampf(v, -1.0f, 1.0f);
    double scaled = (double)v * 8388607.0; /* 0x7FFFFF */
    int32_t int24;
    if (scaled >= 8388607.0) {
        int24 = 0x7FFFFF;
    } else if (scaled <= -8388608.0) {
        int24 = -8388608;
    } else {
        int24 = (int32_t)lrint(scaled);
    }
    return (uint32_t)int24 & 0x00FFFFFF;
}
#undef float_to_24b
#define float_to_24b(v) float_to_24b_clamped(v)

void mcpx_apu_update_dsp_preference(MCPXAPUState *d)
{
#ifdef EMUSYNE_SYMPHONY_BUILD
    bool effective_lle = d->opt_use_lle_dsp || !d->ep_ever_unreset;
    int use_dsp = effective_lle ? 1 : 0;
    d->is_5_1_active = d->opt_is_5_1_eeprom;
    if (d->last_known_dsp_pref != use_dsp) {
        d->monitor.point = MCPX_APU_DEBUG_MON_GP_OR_EP;
        d->gp.realtime = effective_lle;
        d->ep.realtime = true;
        d->last_known_dsp_pref = use_dsp;
    }
#else
    static int last_known_dsp_pref = -1;

    if (last_known_dsp_pref != (int)g_config.audio.use_dsp) {
        d->monitor.point = MCPX_APU_DEBUG_MON_GP_OR_EP;
        if (g_config.audio.use_dsp) {
            d->gp.realtime = true;
            d->ep.realtime = true;
        } else {
            d->gp.realtime = false;
            d->ep.realtime = true;
        }
        last_known_dsp_pref = g_config.audio.use_dsp;
    }
#endif
}

static void scatter_gather_rw(MCPXAPUState *d, hwaddr sge_base,
                              unsigned int max_sge, uint8_t *ptr, uint32_t addr,
                              size_t len, bool dir)
{
    unsigned int page_entry = addr / TARGET_PAGE_SIZE;
    unsigned int offset_in_page = addr % TARGET_PAGE_SIZE;
    unsigned int bytes_to_copy = TARGET_PAGE_SIZE - offset_in_page;

    while (len > 0) {
        if (page_entry > max_sge) {
            SYMPHONY_LOG("scatter-gather entry %u beyond max %u (addr 0x%x, %zu bytes)",
                         page_entry, max_sge, addr, len);
            if (!dir) {
                memset(ptr, 0, len);
            }
            return;
        }

#ifdef EMUSYNE_SYMPHONY_BUILD
        uint32_t prd_address = symphony_ldl_le_phys(d->host_bus,
                                                    sge_base + (hwaddr)page_entry * 8 + 0);
        hwaddr paddr = (hwaddr)(prd_address & 0xFFFFF000u) + offset_in_page;

        if (bytes_to_copy > len) {
            bytes_to_copy = (unsigned int)len;
        }

        while (bytes_to_copy < len && (page_entry + 1u) <= max_sge) {
            uint32_t next_prd = symphony_ldl_le_phys(
                d->host_bus, sge_base + (hwaddr)(page_entry + 1u) * 8 + 0);
            if ((hwaddr)(next_prd & 0xFFFFF000u) != paddr + bytes_to_copy) {
                break;
            }
            page_entry += 1u;
            size_t rem = len - bytes_to_copy;
            bytes_to_copy += (unsigned int)((rem < TARGET_PAGE_SIZE) ? rem : TARGET_PAGE_SIZE);
        }

        uint64_t ram_size = d->host_bus ? d->host_bus->ram_size : 0;
        if (paddr > ram_size || bytes_to_copy > (ram_size - paddr)) {
            SYMPHONY_LOG("scatter-gather address 0x%" HWADDR_PRIx " outside RAM", paddr);
            if (!dir) {
                memset(ptr, 0, len);
            }
            return;
        }

        if (dir) {
            symphony_dma_write(d->host_bus, paddr, ptr, bytes_to_copy);
        } else {
            symphony_dma_read(d->host_bus, paddr, ptr, bytes_to_copy);
        }
#else
        uint32_t prd_address = ldl_le_phys(&address_space_memory,
                                           sge_base + page_entry * 8 + 0);
        hwaddr paddr = prd_address + offset_in_page;

        if (bytes_to_copy > len) {
            bytes_to_copy = len;
        }

        if (paddr + bytes_to_copy >= memory_region_size(d->ram)) {
            static int warned_ram;
            if (warned_ram++ < 4) {
                fprintf(stderr,
                        "mcpx-apu: scatter-gather address 0x%" HWADDR_PRIx
                        " outside RAM, ignoring\n", paddr);
            }
            if (!dir) {
                memset(ptr, 0, len);
            }
            return;
        }

        if (dir) {
            memcpy(&d->ram_ptr[paddr], ptr, bytes_to_copy);
            memory_region_set_dirty(d->ram, paddr, bytes_to_copy);
        } else {
            memcpy(ptr, &d->ram_ptr[paddr], bytes_to_copy);
        }
#endif

        ptr += bytes_to_copy;
        len -= bytes_to_copy;

        /* After the first iteration, we are page aligned */
        page_entry += 1;
        bytes_to_copy = TARGET_PAGE_SIZE;
        offset_in_page = 0;
    }
}

#ifdef EMUSYNE_SYMPHONY_BUILD
static void gp_surround_tap_cb(void *opaque, const float ch6[32][6])
{
    MCPXAPUState *d = opaque;
    if (!d) {
        return;
    }
    memcpy(d->gp_surround_tap, ch6, sizeof(d->gp_surround_tap));
    d->gp_surround_valid = true;
}
#endif

static void gp_scratch_rw(void *opaque, uint8_t *ptr, uint32_t addr, size_t len,
                          bool dir)
{
    MCPXAPUState *d = opaque;
    // fprintf(stderr, "GP %s scratch 0x%x bytes (0x%x words) at %x (0x%x words)\n", dir ? "writing to" : "reading from", len, len/4, addr, addr/4);
    scatter_gather_rw(d, d->regs[NV_PAPU_GPSADDR], d->regs[NV_PAPU_GPSMAXSGE],
                      ptr, addr, len, dir);
}

static void ep_scratch_rw(void *opaque, uint8_t *ptr, uint32_t addr, size_t len,
                          bool dir)
{
    MCPXAPUState *d = opaque;
    // fprintf(stderr, "EP %s scratch 0x%x bytes (0x%x words) at %x (0x%x words)\n", dir ? "writing to" : "reading from", len, len/4, addr, addr/4);
    scatter_gather_rw(d, d->regs[NV_PAPU_EPSADDR], d->regs[NV_PAPU_EPSMAXSGE],
                      ptr, addr, len, dir);
}

static uint32_t circular_scatter_gather_rw(MCPXAPUState *d, hwaddr sge_base,
                                           unsigned int max_sge, uint8_t *ptr,
                                           uint32_t base, uint32_t end,
                                           uint32_t cur, size_t len, bool dir)
{
    if (sge_base == 0) {
        cur += len;
        if (cur >= end) {
            cur = base + ((cur - base) % (end - base));
        }
        return cur;
    }

    while (len > 0) {
        unsigned int bytes_to_copy = end - cur;

        if (bytes_to_copy > len) {
            bytes_to_copy = len;
        }

        DPRINTF("circular scatter gather %s in range 0x%x - 0x%x at 0x%x of "
                "length 0x%x / 0x%lx bytes\n",
                dir ? "write" : "read", base, end, cur, bytes_to_copy, len);

        if (cur < base || cur >= end || (cur + bytes_to_copy) > end) {
            cur = base;
            break;
        }
        scatter_gather_rw(d, sge_base, max_sge, ptr, cur, bytes_to_copy, dir);

        ptr += bytes_to_copy;
        len -= bytes_to_copy;

        /* After the first iteration we might have to wrap */
        cur += bytes_to_copy;
        if (cur >= end) {
            cur = base;
        }
    }

    return cur;
}

static void gp_fifo_rw(void *opaque, uint8_t *ptr, unsigned int index,
                       size_t len, bool dir)
{
    MCPXAPUState *d = opaque;
    uint32_t base;
    uint32_t end;
    hwaddr cur_reg;
    if (dir) {
        if (index >= GP_OUTPUT_FIFO_COUNT) {
            return;
        }
        base = GET_MASK(d->regs[NV_PAPU_GPOFBASE0 + 0x10 * index],
                        NV_PAPU_GPOFBASE0_VALUE);
        end = GET_MASK(d->regs[NV_PAPU_GPOFEND0 + 0x10 * index],
                       NV_PAPU_GPOFEND0_VALUE);
        cur_reg = NV_PAPU_GPOFCUR0 + 0x10 * index;
    } else {
        if (index >= GP_INPUT_FIFO_COUNT) {
            return;
        }
        base = GET_MASK(d->regs[NV_PAPU_GPIFBASE0 + 0x10 * index],
                        NV_PAPU_GPOFBASE0_VALUE);
        end = GET_MASK(d->regs[NV_PAPU_GPIFEND0 + 0x10 * index],
                       NV_PAPU_GPOFEND0_VALUE);
        cur_reg = NV_PAPU_GPIFCUR0 + 0x10 * index;
    }

    uint32_t cur = GET_MASK(d->regs[cur_reg], NV_PAPU_GPOFCUR0_VALUE);

    // fprintf(stderr, "GP %s fifo #%d, base = %x, end = %x, cur = %x, len = %x\n",
    //     dir ? "writing to" : "reading from", index,
    //     base, end, cur, len);

    if (end <= base) {
        return;
    }
#ifdef EMUSYNE_SYMPHONY_BUILD
    if (dir && index == 0 && !d->ep_ever_unreset && ptr != NULL && len >= 4u) {
        d->gp_fifo0_active = true;
        size_t pairs = len / 4u;
        for (size_t k = 0; k < pairs; k++) {
            if ((uint16_t)(d->gp_fifo0_w - d->gp_fifo0_r) >= 512u) {
                d->gp_fifo0_r = (uint16_t)(d->gp_fifo0_w - 511u);
            }
            int16_t s_l = (int16_t)((uint16_t)ptr[4u * k + 0u] |
                                    ((uint16_t)ptr[4u * k + 1u] << 8u));
            int16_t s_r = (int16_t)((uint16_t)ptr[4u * k + 2u] |
                                    ((uint16_t)ptr[4u * k + 3u] << 8u));
            uint16_t dst = d->gp_fifo0_w & 511u;
            d->gp_fifo0_tap[dst][0] = (float)s_l * (1.0f / 32768.0f);
            d->gp_fifo0_tap[dst][1] = (float)s_r * (1.0f / 32768.0f);
            d->gp_fifo0_w++;
        }
    }
#endif
    if (cur >= end) {
        cur = base + ((cur - base) % (end - base));
    }
    if (cur < base) {
        cur = base;
    }

    cur = circular_scatter_gather_rw(d,
        d->regs[NV_PAPU_GPFADDR], d->regs[NV_PAPU_GPFMAXSGE],
        ptr, base, end, cur, len, dir);

    SET_MASK(d->regs[cur_reg], NV_PAPU_GPOFCUR0_VALUE, cur);
}

static bool ep_sink_samples(MCPXAPUState *d, uint8_t *ptr, size_t len)
{
#ifdef EMUSYNE_SYMPHONY_BUILD
    (void)d;
    (void)ptr;
    (void)len;
    return true;
#else
    if (d->monitor.point == MCPX_APU_DEBUG_MON_AC97) {
        return false;
    } else if ((d->monitor.point == MCPX_APU_DEBUG_MON_EP) ||
        (d->monitor.point == MCPX_APU_DEBUG_MON_GP_OR_EP)) {
        assert(len == sizeof(d->monitor.frame_buf));
        if (d->is_5_1_active) {
            memcpy(d->monitor.frame_buf, ptr, len);
        }
    }

    return true;
#endif
}

static void ep_drain_output_fifo0(MCPXAPUState *d)
{
    uint32_t base = GET_MASK(d->regs[NV_PAPU_EPOFBASE0] |
                             d->ep.regs[NV_PAPU_EPOFBASE0],
                             NV_PAPU_GPOFBASE0_VALUE);
    uint32_t end = GET_MASK(d->regs[NV_PAPU_EPOFEND0] |
                            d->ep.regs[NV_PAPU_EPOFEND0],
                            NV_PAPU_GPOFEND0_VALUE);
    if (end <= base) {
        return;
    }

    uint32_t cur = GET_MASK(d->regs[NV_PAPU_EPOFCUR0] |
                            d->ep.regs[NV_PAPU_EPOFCUR0],
                            NV_PAPU_GPOFCUR0_VALUE);
    if (cur < base || cur >= end) {
        cur = base;
    }
    cur = base + ((cur - base + 128u) % (end - base));

    SET_MASK(d->regs[NV_PAPU_EPOFCUR0], NV_PAPU_GPOFCUR0_VALUE, cur);
    SET_MASK(d->ep.regs[NV_PAPU_EPOFCUR0], NV_PAPU_GPOFCUR0_VALUE, cur);
}

static void ep_fifo_rw(void *opaque, uint8_t *ptr, unsigned int index,
                       size_t len, bool dir)
{
    MCPXAPUState *d = opaque;
    uint32_t base;
    uint32_t end;
    hwaddr cur_reg;
    if (dir) {
        if (index >= EP_OUTPUT_FIFO_COUNT) {
            return;
        }
        base = GET_MASK(d->regs[NV_PAPU_EPOFBASE0 + 0x10 * index] |
                        d->ep.regs[NV_PAPU_EPOFBASE0 + 0x10 * index],
                        NV_PAPU_GPOFBASE0_VALUE);
        end = GET_MASK(d->regs[NV_PAPU_EPOFEND0 + 0x10 * index] |
                       d->ep.regs[NV_PAPU_EPOFEND0 + 0x10 * index],
                       NV_PAPU_GPOFEND0_VALUE);
        cur_reg = NV_PAPU_EPOFCUR0 + 0x10 * index;
    } else {
        if (index >= EP_INPUT_FIFO_COUNT) {
            return;
        }
        base = GET_MASK(d->regs[NV_PAPU_EPIFBASE0 + 0x10 * index] |
                        d->ep.regs[NV_PAPU_EPIFBASE0 + 0x10 * index],
                        NV_PAPU_GPOFBASE0_VALUE);
        end = GET_MASK(d->regs[NV_PAPU_EPIFEND0 + 0x10 * index] |
                       d->ep.regs[NV_PAPU_EPIFEND0 + 0x10 * index],
                       NV_PAPU_GPOFEND0_VALUE);
        cur_reg = NV_PAPU_EPIFCUR0 + 0x10 * index;
    }

    if (end <= base) {
        return;
    }

    uint32_t cur = GET_MASK(d->regs[cur_reg] | d->ep.regs[cur_reg], NV_PAPU_GPOFCUR0_VALUE);

    if (dir && index == 0) {
        bool did_sink = ep_sink_samples(d, ptr, len);
        if (did_sink && len <= sizeof(ep_silence)) {
            /* Since we are sinking, push silence out */
            ptr = ep_silence;
        }
    }

    /* Circular modulo boundary wrapping relative to base */
    if (cur >= end) {
        cur = base + ((cur - base) % (end - base));
    }
    if (cur < base) {
        cur = base;
    }

    hwaddr sge_base = d->regs[NV_PAPU_EPFADDR] | d->ep.regs[NV_PAPU_EPFADDR];
    unsigned int max_sge = d->regs[NV_PAPU_EPFMAXSGE] | d->ep.regs[NV_PAPU_EPFMAXSGE];

    cur = circular_scatter_gather_rw(d,
        sge_base, max_sge,
        ptr, base, end, cur, len, dir);

    SET_MASK(d->regs[cur_reg], NV_PAPU_GPOFCUR0_VALUE, cur);
    SET_MASK(d->ep.regs[cur_reg], NV_PAPU_GPOFCUR0_VALUE, cur);
}

static void proc_rst_write(DSPState *dsp, uint32_t oldval, uint32_t val)
{
    if (!(val & NV_PAPU_GPRST_GPRST) || !(val & NV_PAPU_GPRST_GPDSPRST)) {
        dsp_reset(dsp);
    } else if (
        (!(oldval & NV_PAPU_GPRST_GPRST) || !(oldval & NV_PAPU_GPRST_GPDSPRST))
        && ((val & NV_PAPU_GPRST_GPRST) && (val & NV_PAPU_GPRST_GPDSPRST))) {
        dsp_bootstrap(dsp);
    }
}

/* Global Processor - programmable DSP */
static uint64_t gp_read(void *opaque, hwaddr addr, unsigned int size)
{
    MCPXAPUState *d = opaque;
    (void)size;
    addr &= ~3ULL;
    if (addr >= 0x10000) {
        return 0;
    }

#ifdef EMUSYNE_SYMPHONY_BUILD
    if (!d->opt_use_lle_dsp && d->gp_handshake_subframes < 8) {
        d->gp_handshake_subframes = 8;
    }
#else
    if (!g_config.audio.use_dsp && s_gp_handshake_subframes < 8) {
        s_gp_handshake_subframes = 8;
    }
#endif

    uint64_t r = 0;
    if (addr < NV_PAPU_GPXMEM + 0x1000 * 4) {
        uint32_t xaddr = (uint32_t)(addr - NV_PAPU_GPXMEM) / 4;
        r = dsp_read_memory(d->gp.dsp, 'X', xaddr);
    } else if (addr >= NV_PAPU_GPMIXBUF && addr < NV_PAPU_GPMIXBUF + 0x400 * 4) {
        uint32_t xaddr = (uint32_t)(addr - NV_PAPU_GPMIXBUF) / 4;
        r = dsp_read_memory(d->gp.dsp, 'X', GP_DSP_MIXBUF_BASE + xaddr);
    } else if (addr >= NV_PAPU_GPYMEM && addr < NV_PAPU_GPYMEM + 0x800 * 4) {
        uint32_t yaddr = (uint32_t)(addr - NV_PAPU_GPYMEM) / 4;
        r = dsp_read_memory(d->gp.dsp, 'Y', yaddr);
    } else if (addr >= NV_PAPU_GPPMEM && addr < NV_PAPU_GPPMEM + 0x1000 * 4) {
        uint32_t paddr = (uint32_t)(addr - NV_PAPU_GPPMEM) / 4;
        r = dsp_read_memory(d->gp.dsp, 'P', paddr);
    } else {
        r = d->gp.regs[addr];
    }
    DPRINTF("mcpx apu GP: read [0x%" HWADDR_PRIx "] -> 0x%lx\n", addr, r);

    return r;
}

static void gp_write(void *opaque, hwaddr addr, uint64_t val, unsigned int size)
{
    MCPXAPUState *d = opaque;
    (void)size;
    addr &= ~3ULL;
    if (addr >= 0x10000) {
        return;
    }

    qemu_mutex_lock(&d->lock);

    DPRINTF("mcpx apu GP: [0x%" HWADDR_PRIx "] = 0x%lx\n", addr, val);

    if (addr != NV_PAPU_GPRST) {
#ifdef EMUSYNE_SYMPHONY_BUILD
        if (!d->opt_use_lle_dsp && d->gp_handshake_subframes < 8) {
            d->gp_handshake_subframes = 8;
        }
#else
        if (!g_config.audio.use_dsp && s_gp_handshake_subframes < 8) {
            s_gp_handshake_subframes = 8;
        }
#endif
    }

    if (addr < NV_PAPU_GPXMEM + 0x1000 * 4) {
        uint32_t xaddr = (uint32_t)(addr - NV_PAPU_GPXMEM) / 4;
        dsp_write_memory(d->gp.dsp, 'X', xaddr, (uint32_t)val & 0x00FFFFFFu);
    } else if (addr >= NV_PAPU_GPMIXBUF && addr < NV_PAPU_GPMIXBUF + 0x400 * 4) {
        uint32_t xaddr = (uint32_t)(addr - NV_PAPU_GPMIXBUF) / 4;
        dsp_write_memory(d->gp.dsp, 'X', GP_DSP_MIXBUF_BASE + xaddr, (uint32_t)val & 0x00FFFFFFu);
    } else if (addr >= NV_PAPU_GPYMEM && addr < NV_PAPU_GPYMEM + 0x800 * 4) {
        uint32_t yaddr = (uint32_t)(addr - NV_PAPU_GPYMEM) / 4;
        dsp_write_memory(d->gp.dsp, 'Y', yaddr, (uint32_t)val & 0x00FFFFFFu);
    } else if (addr >= NV_PAPU_GPPMEM && addr < NV_PAPU_GPPMEM + 0x1000 * 4) {
        uint32_t paddr = (uint32_t)(addr - NV_PAPU_GPPMEM) / 4;
        dsp_write_memory(d->gp.dsp, 'P', paddr, (uint32_t)val & 0x00FFFFFFu);
    } else if (addr == NV_PAPU_GPRST) {
        if ((val & NV_PAPU_GPRST_GPRST) && (val & NV_PAPU_GPRST_GPDSPRST)) {
#ifdef EMUSYNE_SYMPHONY_BUILD
            d->gp_handshake_subframes = 64;
#else
            s_gp_handshake_subframes = 64;
#endif
        }
        proc_rst_write(d->gp.dsp, d->gp.regs[NV_PAPU_GPRST], (uint32_t)val);
        d->gp.regs[NV_PAPU_GPRST] = (uint32_t)val;
    } else {
        d->gp.regs[addr] = (uint32_t)val;
    }

    qemu_mutex_unlock(&d->lock);
}

/* Encode Processor - encoding DSP */
static uint64_t ep_read(void *opaque, hwaddr addr, unsigned int size)
{
    MCPXAPUState *d = opaque;
    (void)size;
    addr &= ~3ULL;
    if (addr >= 0x10000) {
        return 0;
    }

    uint64_t r = 0;
    if (addr < NV_PAPU_EPXMEM + 0xC00 * 4) {
        uint32_t xaddr = (uint32_t)(addr - NV_PAPU_EPXMEM) / 4;
        r = dsp_read_memory(d->ep.dsp, 'X', xaddr);
    } else if (addr >= NV_PAPU_EPYMEM && addr < NV_PAPU_EPYMEM + 0x100 * 4) {
        uint32_t yaddr = (uint32_t)(addr - NV_PAPU_EPYMEM) / 4;
        r = dsp_read_memory(d->ep.dsp, 'Y', yaddr);
    } else if (addr >= NV_PAPU_EPPMEM && addr < NV_PAPU_EPPMEM + 0x1000 * 4) {
        uint32_t paddr = (uint32_t)(addr - NV_PAPU_EPPMEM) / 4;
        r = dsp_read_memory(d->ep.dsp, 'P', paddr);
    } else {
        r = d->ep.regs[addr];
    }
    DPRINTF("mcpx apu EP: read [0x%" HWADDR_PRIx "] -> 0x%lx\n", addr, r);

    return r;
}

static void ep_write(void *opaque, hwaddr addr, uint64_t val, unsigned int size)
{
    MCPXAPUState *d = opaque;
    (void)size;
    addr &= ~3ULL;
    if (addr >= 0x10000) {
        return;
    }

    qemu_mutex_lock(&d->lock);

    DPRINTF("mcpx apu EP: [0x%" HWADDR_PRIx "] = 0x%lx\n", addr, val);

    if (addr < NV_PAPU_EPXMEM + 0xC00 * 4) {
        uint32_t xaddr = (uint32_t)(addr - NV_PAPU_EPXMEM) / 4;
        dsp_write_memory(d->ep.dsp, 'X', xaddr, (uint32_t)val & 0x00FFFFFFu);
    } else if (addr >= NV_PAPU_EPYMEM && addr < NV_PAPU_EPYMEM + 0x100 * 4) {
        uint32_t yaddr = (uint32_t)(addr - NV_PAPU_EPYMEM) / 4;
        dsp_write_memory(d->ep.dsp, 'Y', yaddr, (uint32_t)val & 0x00FFFFFFu);
    } else if (addr >= NV_PAPU_EPPMEM && addr < NV_PAPU_EPPMEM + 0x1000 * 4) {
        uint32_t paddr = (uint32_t)(addr - NV_PAPU_EPPMEM) / 4;
        dsp_write_memory(d->ep.dsp, 'P', paddr, (uint32_t)val & 0x00FFFFFFu);
    } else if (addr == NV_PAPU_EPRST) {
        proc_rst_write(d->ep.dsp, d->ep.regs[NV_PAPU_EPRST], (uint32_t)val);
        d->ep.regs[NV_PAPU_EPRST] = (uint32_t)val;
#ifdef EMUSYNE_SYMPHONY_BUILD
        if ((val & NV_PAPU_GPRST_GPRST) && (val & NV_PAPU_GPRST_GPDSPRST)) {
            d->ep_ever_unreset = true;
        }
#endif
        if (!(val & NV_PAPU_GPRST_GPRST) || !(val & NV_PAPU_GPRST_GPDSPRST)) {
            ep_lfe_filter_reset(d);
        }
        d->ep_frame_div = 0;
    } else {
        d->ep.regs[addr] = (uint32_t)val;
    }

    qemu_mutex_unlock(&d->lock);
}

#ifdef EMUSYNE_SYMPHONY_BUILD
uint64_t mcpx_apu_gp_read(MCPXAPUState *d, hwaddr addr, unsigned int size)
{
    return gp_read(d, addr, size);
}

void mcpx_apu_gp_write(MCPXAPUState *d, hwaddr addr, uint64_t val, unsigned int size)
{
    gp_write(d, addr, val, size);
}

uint64_t mcpx_apu_ep_read(MCPXAPUState *d, hwaddr addr, unsigned int size)
{
    return ep_read(d, addr, size);
}

void mcpx_apu_ep_write(MCPXAPUState *d, hwaddr addr, uint64_t val, unsigned int size)
{
    ep_write(d, addr, val, size);
}
#else
const MemoryRegionOps gp_ops = {
    .read = gp_read,
    .write = gp_write,
};

const MemoryRegionOps ep_ops = {
    .read = ep_read,
    .write = ep_write,
};
#endif

static void mcpx_apu_dsp_frame_internal(MCPXAPUState *d,
                                        float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME],
                                        float out_ch6[NUM_SAMPLES_PER_FRAME][6])
{
#ifdef EMUSYNE_SYMPHONY_BUILD
    bool boot_gp_lle = !d->ep_ever_unreset;
    bool lle_dsp = d->opt_use_lle_dsp || boot_gp_lle;
    bool run_gp_handshake = (!lle_dsp &&
        (d->gp_handshake_subframes > 0 || (d->ep_frame_div & 31) == 0));
#else
    bool boot_gp_lle = false;
    bool lle_dsp = g_config.audio.use_dsp;
    bool is_headphones = (g_config.audio.endpoint_mode == 1);
    bool run_gp_handshake = (!lle_dsp &&
        (s_gp_handshake_subframes > 0 || (d->ep_frame_div & 31) == 0));
#endif

    uint32_t orig_mixbuf[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME] = { 0 };

    /* Write VP results to the GP DSP MIXBUF if GP DSP will execute this frame */
    if ((lle_dsp || run_gp_handshake) && d->gp.dsp && d->gp.dsp->c_core) {
        uint32_t *mixbuf = d->gp.dsp->c_core->mixbuffer;
        for (int mixbin = 0; mixbin < NUM_MIXBINS; mixbin++) {
            uint32_t base = (uint32_t)(mixbin * NUM_SAMPLES_PER_FRAME);
            for (int sample = 0; sample < NUM_SAMPLES_PER_FRAME; sample++) {
                uint32_t w = float_to_24b(mixbins[mixbin][sample]);
                orig_mixbuf[mixbin][sample] = w;
                mixbuf[base + (uint32_t)sample] = w;
            }
        }
    }

    bool ep_enabled = (d->ep.regs[NV_PAPU_EPRST] & NV_PAPU_GPRST_GPRST) &&
                      (d->ep.regs[NV_PAPU_EPRST] & NV_PAPU_GPRST_GPDSPRST);

    float wet_fl[NUM_SAMPLES_PER_FRAME] = { 0 };
    float wet_fr[NUM_SAMPLES_PER_FRAME] = { 0 };
    float wet_rl[NUM_SAMPLES_PER_FRAME] = { 0 };
    float wet_rr[NUM_SAMPLES_PER_FRAME] = { 0 };

    bool gp_ran = false;
#ifdef EMUSYNE_SYMPHONY_BUILD
    d->gp_surround_valid = false;
#endif

    /* Step A — GP DSP vs. HLE Freeverb Execution */
    if (lle_dsp) {
        if ((d->gp.regs[NV_PAPU_GPRST] & NV_PAPU_GPRST_GPRST) &&
            (d->gp.regs[NV_PAPU_GPRST] & NV_PAPU_GPRST_GPDSPRST)) {
            dsp_start_frame(d->gp.dsp);
            dsp_set_halt_requested(d->gp.dsp, false);
            dsp_set_cycle_count(d->gp.dsp, 0);
            while (!dsp_get_halt_requested(d->gp.dsp) && d->gp.realtime &&
                   dsp_get_cycle_count(d->gp.dsp) < GP_MAX_SUBFRAME_CYCLES) {
                dsp_run(d->gp.dsp, 1000);
            }
#ifdef EMUSYNE_SYMPHONY_BUILD
            uint32_t ran_cyc = dsp_get_cycle_count(d->gp.dsp);
            d->gp_cycles_sum += ran_cyc;
            if (ran_cyc >= GP_MAX_SUBFRAME_CYCLES) {
                d->gp_cap_hits++;
            }
#else
            g_dbg.gp.cycles = dsp_get_cycle_count(d->gp.dsp);
#endif
            gp_ran = true;
        }
    } else {
        if (run_gp_handshake &&
            (d->gp.regs[NV_PAPU_GPRST] & NV_PAPU_GPRST_GPRST) &&
            (d->gp.regs[NV_PAPU_GPRST] & NV_PAPU_GPRST_GPDSPRST)) {
#ifdef EMUSYNE_SYMPHONY_BUILD
            if (d->gp_handshake_subframes > 0) {
                d->gp_handshake_subframes--;
            }
#else
            if (s_gp_handshake_subframes > 0) {
                s_gp_handshake_subframes--;
            }
#endif
            dsp_start_frame(d->gp.dsp);
            dsp_set_halt_requested(d->gp.dsp, false);
            dsp_set_cycle_count(d->gp.dsp, 0);
            while (!dsp_get_halt_requested(d->gp.dsp) &&
                   dsp_get_cycle_count(d->gp.dsp) < GP_MAX_SUBFRAME_CYCLES) {
                dsp_run(d->gp.dsp, 1000);
            }
#ifdef EMUSYNE_SYMPHONY_BUILD
            uint32_t ran_cyc = dsp_get_cycle_count(d->gp.dsp);
            d->gp_cycles_sum += ran_cyc;
            if (ran_cyc >= GP_MAX_SUBFRAME_CYCLES) {
                d->gp_cap_hits++;
            }
#else
            g_dbg.gp.cycles = dsp_get_cycle_count(d->gp.dsp);
#endif
        }

        /* Skip dsp_run(d->gp.dsp) in steady-state: zero GP CPU overhead */
#ifdef EMUSYNE_SYMPHONY_BUILD
        hle_freeverb_set_params(&d->freeverb, d->opt_hle_room,
                                d->opt_hle_damping,
                                d->opt_hle_wet, 1.0f);
        hle_freeverb_process_subframe(&d->freeverb, mixbins, wet_fl, wet_fr,
                                      wet_rl, wet_rr);
#else
        hle_freeverb_set_params(&s_freeverb, g_config.audio.freeverb_roomsize,
                                g_config.audio.freeverb_damp,
                                g_config.audio.freeverb_wet, 1.0f);
        hle_freeverb_process_subframe(&s_freeverb, mixbins, wet_fl, wet_fr,
                                      wet_rl, wet_rr);
#endif
    }

    bool gp_modified_bin[NUM_MIXBINS] = { false };
    bool gp_has_audio[6] = { false };
    float gp_ch[6][NUM_SAMPLES_PER_FRAME] = { 0 };
#ifdef EMUSYNE_SYMPHONY_BUILD
    bool use_boot_fifo0 = boot_gp_lle && gp_ran && d->gp_fifo0_active;
    bool use_gp_surround_tap = !use_boot_fifo0 && !boot_gp_lle && lle_dsp &&
                               d->is_5_1_active && gp_ran && d->gp_surround_valid;
#else
    bool use_boot_fifo0 = false;
    bool use_gp_surround_tap = false;
    (void)boot_gp_lle;
#endif

    if (lle_dsp && gp_ran && !use_boot_fifo0 && !use_gp_surround_tap &&
        d->gp.dsp && d->gp.dsp->c_core) {
        const uint32_t *mixbuf = d->gp.dsp->c_core->mixbuffer;
        for (int m = 0; m < NUM_MIXBINS; m++) {
            uint32_t base = (uint32_t)(m * NUM_SAMPLES_PER_FRAME);
            for (int s = 0; s < NUM_SAMPLES_PER_FRAME; s++) {
                uint32_t cur_val = mixbuf[base + (uint32_t)s];
                if (cur_val != orig_mixbuf[m][s]) {
                    gp_modified_bin[m] = true;
                }
                if (m < 6) {
                    float f = int24_to_float((int32_t)cur_val);
                    gp_ch[m][s] = f;
                    if (fabsf(f) > 1e-6f) {
                        gp_has_audio[m] = true;
                    }
                }
            }
        }
    }

    /* Step B — Assemble the 6-Channel Internal Frame ch6[32][6] (FL, FR, FC, LFE, RL, RR) */
    float ch6[NUM_SAMPLES_PER_FRAME][6];
#ifdef EMUSYNE_SYMPHONY_BUILD
    if (use_boot_fifo0) {
        /* During the BIOS boot animation (before any game unresets EP), GP
         * synthesizes the complete stereo master output into GP Output FIFO 0.
         * Only pop when a full 32-sample subframe is buffered so partial startup
         * bursts never inject mid-subframe zero-padding or shift phase. */
        float fifo_peak = 0.0f;
        bool has_full_subframe =
            (uint16_t)(d->gp_fifo0_w - d->gp_fifo0_r) >= NUM_SAMPLES_PER_FRAME;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            if (has_full_subframe) {
                uint16_t src = d->gp_fifo0_r & 511u;
                float sl = d->gp_fifo0_tap[src][0];
                float sr = d->gp_fifo0_tap[src][1];
                ch6[i][0] = sl;
                ch6[i][1] = sr;
                if (fabsf(sl) > fifo_peak) fifo_peak = fabsf(sl);
                if (fabsf(sr) > fifo_peak) fifo_peak = fabsf(sr);
                d->gp_fifo0_r++;
            } else {
                ch6[i][0] = 0.0f;
                ch6[i][1] = 0.0f;
            }
            ch6[i][2] = 0.0f;
            ch6[i][3] = 0.0f;
            ch6[i][4] = 0.0f;
            ch6[i][5] = 0.0f;
        }
        if (fifo_peak > 1e-5f && d->gp.dsp && d->gp.dsp->c_core &&
            !d->gp.dsp->c_core->logged_flubber_fifo0) {
            d->gp.dsp->c_core->logged_flubber_fifo0 = true;
            fprintf(stderr,
                    "[symphony] First non-zero Flubber GP FIFO0 audio (peak=%.4f)\n",
                    (double)fifo_peak);
        }
    } else if (use_gp_surround_tap) {
        memcpy(ch6, d->gp_surround_tap, sizeof(ch6));
        if (d->gp.dsp && d->gp.dsp->c_core &&
            !d->gp.dsp->c_core->logged_surround_tap) {
            float surr_peak = 0.0f;
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                for (int c = 0; c < 6; c++) {
                    float a = fabsf(ch6[i][c]);
                    if (a > surr_peak) surr_peak = a;
                }
            }
            if (surr_peak > 1e-5f) {
                d->gp.dsp->c_core->logged_surround_tap = true;
                fprintf(stderr,
                        "[symphony] First non-zero GP 6-ring surround tap (peak=%.4f)\n",
                        (double)surr_peak);
            }
        }
    } else
#endif
    if (lle_dsp && gp_ran) {
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            for (int b = 0; b < 6; b++) {
                if (b < 2 && gp_modified_bin[b] && gp_has_audio[b]) {
                    float orig_dry = int24_to_float((int32_t)orig_mixbuf[b][i]);
                    float gp_fx = clampf(gp_ch[b][i] - orig_dry, -1.0f, 1.0f);
                    ch6[i][b] = mixbins[b][i] + GP_LLE_FX_GAIN * gp_fx;
                } else {
                    ch6[i][b] = mixbins[b][i];
                }
            }
        }
#ifdef EMUSYNE_SYMPHONY_BUILD
        if (!boot_gp_lle && d->gp.dsp && d->gp.dsp->c_core &&
            !d->gp.dsp->c_core->logged_lle_fallback) {
            float fb_peak = 0.0f;
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                for (int c = 0; c < 6; c++) {
                    float a = fabsf(ch6[i][c]);
                    if (a > fb_peak) fb_peak = a;
                }
            }
            if (fb_peak > 1e-5f) {
                d->gp.dsp->c_core->logged_lle_fallback = true;
                fprintf(stderr,
                        "[symphony] First non-zero GP LLE mixbuffer fallback (peak=%.4f)\n",
                        (double)fb_peak);
            }
        }
#endif
    } else if (lle_dsp && !gp_ran) {
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            for (int b = 0; b < 6; b++) {
                ch6[i][b] = mixbins[b][i];
            }
        }
    } else {
        /* HLE Mode */
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            ch6[i][0] = mixbins[0][i] + wet_fl[i];
            ch6[i][1] = mixbins[1][i] + wet_fr[i];
            ch6[i][2] = mixbins[2][i];
            ch6[i][3] = mixbins[3][i];
            ch6[i][4] = mixbins[4][i] + wet_rl[i];
            ch6[i][5] = mixbins[5][i] + wet_rr[i];
        }
    }

    /* Unify 3D HRTF Submix Accumulation when not already mixed by GP DMA tap */
    if (!use_boot_fifo0 && !use_gp_surround_tap) {
        static const int corner_to_ch6[4] = { 0, 4, 1, 5 }; /* 0=FL, 1=RL, 2=FR, 3=RR */
        for (int k = 0; k < 4; k++) {
            uint8_t sb = d->vp.hrtf_submix[k] & 0x1F;
            if (sb >= 6 && sb < 31) {
                /* If rear channels share the same submix bin as front channels,
                 * skip rear accumulation to avoid double-summing into the same stereo stage */
                if ((k == 1 && sb == (d->vp.hrtf_submix[0] & 0x1F)) ||
                    (k == 3 && sb == (d->vp.hrtf_submix[2] & 0x1F))) {
                    continue;
                }
                int ch = corner_to_ch6[k];
                float submix_gain = (lle_dsp && gp_ran && ch < 2 &&
                                     gp_modified_bin[ch] && gp_has_audio[ch])
                                        ? (1.0f - GP_LLE_FX_GAIN)
                                        : 1.0f;
                for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                    ch6[i][ch] += submix_gain * mixbins[sb][i];
                }
            }
        }
    }

    bool lfe_lpf_enabled = false;
    if (d->is_5_1_active) {
        if (d->ep.dsp && ep_enabled &&
            dsp_read_memory(d->ep.dsp, 'X', 0x0BC0) == 0x18) {
            lfe_lpf_enabled = (dsp_read_memory(d->ep.dsp, 'X', 0x0BCA) & 1) != 0;
        } else {
            lfe_lpf_enabled = true;
        }
    }

#ifdef EMUSYNE_SYMPHONY_BUILD
    if ((d->is_5_1_active && !d->prev_5_1_active) ||
        (lfe_lpf_enabled && !d->prev_lfe_lpf_enabled)) {
        memset(d->lfe_biquads, 0, sizeof(d->lfe_biquads));
    }
    d->prev_5_1_active = d->is_5_1_active;
    d->prev_lfe_lpf_enabled = lfe_lpf_enabled;
#else
    if ((d->is_5_1_active && !s_prev_5_1_active) ||
        (lfe_lpf_enabled && !s_prev_lfe_lpf_enabled)) {
        memset(s_lfe_biquads, 0, sizeof(s_lfe_biquads));
    }
    s_prev_5_1_active = d->is_5_1_active;
    s_prev_lfe_lpf_enabled = lfe_lpf_enabled;
#endif

    if (lfe_lpf_enabled) {
        ep_lfe_filter_subframe(d, ch6);
    }

    if (out_ch6) {
        memcpy(out_ch6, ch6, sizeof(ch6));
    }

    int off = (d->ep_frame_div % 8) * NUM_SAMPLES_PER_FRAME;

#ifndef EMUSYNE_SYMPHONY_BUILD
    /* Step C — Route to Output Buffer (surround_buf vs. frame_buf) */
    if (d->is_5_1_active && !is_headphones && !g_config.audio.dolby_surround_ltrt) {
        /* Case 1: EEPROM = Surround + Speakers -> Discrete 6-channel LPCM */
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            d->monitor.surround_buf[off + i][0] = float_to_s16(clampf(ch6[i][0], -1.0f, 1.0f));
            d->monitor.surround_buf[off + i][1] = float_to_s16(clampf(ch6[i][1], -1.0f, 1.0f));
            d->monitor.surround_buf[off + i][2] = float_to_s16(clampf(ch6[i][2], -1.0f, 1.0f));
            d->monitor.surround_buf[off + i][3] = float_to_s16(clampf(ch6[i][3], -1.0f, 1.0f));
            d->monitor.surround_buf[off + i][4] = float_to_s16(clampf(ch6[i][4], -1.0f, 1.0f));
            d->monitor.surround_buf[off + i][5] = float_to_s16(clampf(ch6[i][5], -1.0f, 1.0f));
        }
    } else if (d->is_5_1_active && is_headphones) {
        /* Case 2: EEPROM = Surround + Headphones -> Binaural HRTF 3D Downmix */
        hle_binaural_downmix_subframe(&s_binaural, ch6, &d->monitor.frame_buf[off]);
    } else if (d->is_5_1_active && !is_headphones && g_config.audio.dolby_surround_ltrt) {
        /* Case 3: EEPROM = Surround + Speakers + Dolby Surround Lt/Rt Matrix */
        hle_prologic_ltrt_downmix_subframe(&s_binaural, ch6, &d->monitor.frame_buf[off]);
    } else {
        /* Case 4: EEPROM = Stereo (Speakers or Headphones) */
        if (lle_dsp) {
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                float l = ch6[i][0] + 0.7071f * ch6[i][2] + 0.7071f * ch6[i][4];
                float r = ch6[i][1] + 0.7071f * ch6[i][2] + 0.7071f * ch6[i][5];
                d->monitor.frame_buf[off + i][0] = float_to_s16(clampf(l, -1.0f, 1.0f));
                d->monitor.frame_buf[off + i][1] = float_to_s16(clampf(r, -1.0f, 1.0f));
            }
        } else {
            hle_stereo_pure_downmix_subframe(ch6, &d->monitor.frame_buf[off]);
        }
    }
#else
    (void)float_to_s16;
#endif

    /* Step D: EP Execution (d->ep.dsp) */
    if (d->is_5_1_active && ep_enabled) {
#ifdef EMUSYNE_SYMPHONY_BUILD
        bool feed_ac3_aperture = (lle_dsp && d->opt_legacy_mode == 2);
#else
        bool feed_ac3_aperture = (lle_dsp && g_config.audio.dolby_digital_ac3);
#endif
        if (feed_ac3_aperture) {
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                int sample_idx = (off + i) * 2;
                /* Pair 0 (FL / FR): offset 0x0000 */
                dsp_write_memory(d->ep.dsp, 'X', 0x4000 + 0 * 0x0200 + sample_idx,
                                 float_to_24b(mixbins[0][i]));
                dsp_write_memory(d->ep.dsp, 'X', 0x4000 + 0 * 0x0200 + sample_idx + 1,
                                 float_to_24b(mixbins[1][i]));
                /* Pair 1 (FC / LFE): offset 0x0200 */
                dsp_write_memory(d->ep.dsp, 'X', 0x4000 + 1 * 0x0200 + sample_idx,
                                 float_to_24b(mixbins[2][i]));
                dsp_write_memory(d->ep.dsp, 'X', 0x4000 + 1 * 0x0200 + sample_idx + 1,
                                 float_to_24b(mixbins[3][i]));
                /* Pair 2 (RL / RR): offset 0x0400 */
                dsp_write_memory(d->ep.dsp, 'X', 0x4000 + 2 * 0x0200 + sample_idx,
                                 float_to_24b(mixbins[4][i]));
                dsp_write_memory(d->ep.dsp, 'X', 0x4000 + 2 * 0x0200 + sample_idx + 1,
                                 float_to_24b(mixbins[5][i]));
            }
        }

        uint32_t reset_vec =
            dsp_read_memory(d->ep.dsp, 'P', 0x0000) & 0x00ffffff;
        if (reset_vec != 0 && reset_vec != 0x00cacaca) {
#ifdef EMUSYNE_SYMPHONY_BUILD
            if (!d->ep_litmus_logged) {
                fprintf(stderr,
                        "[EP LITMUS] Guest DMA Detected! Reset vector P:0x0000 = 0x%06X (PC: 0x%06X)\n",
                        reset_vec, dsp_get_pc(d->ep.dsp));
                d->ep_litmus_logged = true;
            }
#else
            static bool detected = false;
            if (!detected) {
                fprintf(stderr,
                        "[EP LITMUS] Guest DMA Detected! Reset vector P:0x0000 = 0x%06X (PC: 0x%06X)\n",
                        reset_vec, dsp_get_pc(d->ep.dsp));
                detected = true;
            }
#endif

            dsp_start_frame(d->ep.dsp);
            d->ep.dsp->hsr |= DSP_HSR_HRDF;
            int cycle_budget = EP_SUBFRAME_CYCLES;
            dsp_set_cycle_count(d->ep.dsp, 0);
            dsp_set_halt_requested(d->ep.dsp, false);

            while (cycle_budget > 0 && !dsp_get_halt_requested(d->ep.dsp)) {
                int step_chunk = (cycle_budget > 1000) ? 1000 : cycle_budget;
                dsp_run(d->ep.dsp, step_chunk);
                cycle_budget -= step_chunk;
            }
#ifndef EMUSYNE_SYMPHONY_BUILD
            g_dbg.ep.cycles = dsp_get_cycle_count(d->ep.dsp);
#endif
        }
    } else if (!d->is_5_1_active) {
        ep_drain_output_fifo0(d);
    }
}

void mcpx_apu_dsp_frame(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    mcpx_apu_dsp_frame_internal(d, mixbins, NULL);
}

#ifdef EMUSYNE_SYMPHONY_BUILD
void mcpx_apu_dsp_frame_f32(MCPXAPUState *d,
                            float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME],
                            float out_ch6[NUM_SAMPLES_PER_FRAME][6])
{
    mcpx_apu_dsp_frame_internal(d, mixbins, out_ch6);
}

void mcpx_apu_dsp_destroy(MCPXAPUState *d)
{
    if (!d) {
        return;
    }
    if (d->gp.dsp) {
        dsp_destroy(d->gp.dsp);
        d->gp.dsp = NULL;
    }
    if (d->ep.dsp) {
        dsp_destroy(d->ep.dsp);
        d->ep.dsp = NULL;
    }
}
#endif

static void dsp_clear_memories(DSPState *dsp)
{
    if (!dsp || !dsp->c_core) {
        return;
    }
    for (int i = 0; i < DSP_PRAM_SIZE; i++) {
        dsp->c_core->pram[i] = 0x00CACACA;
    }
    memset(dsp->c_core->xram, 0, sizeof(dsp->c_core->xram));
    memset(dsp->c_core->yram, 0, sizeof(dsp->c_core->yram));
    memset(dsp->c_core->mixbuffer, 0, sizeof(dsp->c_core->mixbuffer));
    dsp->c_core->logged_flubber_fifo0 = false;
    dsp->c_core->logged_surround_tap = false;
    dsp->c_core->logged_lle_fallback = false;
    dsp_invalidate_opcache(dsp);
}

void mcpx_apu_dsp_reset(MCPXAPUState *d)
{
    ep_lfe_filter_reset(d);
#ifdef EMUSYNE_SYMPHONY_BUILD
    memset(d->gp.regs, 0, sizeof(d->gp.regs));
    memset(d->ep.regs, 0, sizeof(d->ep.regs));
    d->gp_handshake_subframes = 64;
    d->ep_litmus_logged = false;
    d->ep_ever_unreset = false;
    d->gp_fifo0_active = false;
    d->gp_fifo0_r = 0u;
    d->gp_fifo0_w = 0u;
    memset(d->gp_fifo0_tap, 0, sizeof(d->gp_fifo0_tap));
    d->gp_surround_valid = false;
    memset(d->gp_surround_tap, 0, sizeof(d->gp_surround_tap));
    if (d->freeverb.initialized) {
        hle_freeverb_reset(&d->freeverb);
    } else {
        hle_freeverb_init(&d->freeverb);
    }
    if (d->binaural.initialized) {
        hle_binaural_reset(&d->binaural);
    } else {
        hle_binaural_init(&d->binaural);
    }
    if (d->gp.dsp) {
        dsp_clear_memories(d->gp.dsp);
        dsp_reset(d->gp.dsp);
    }
    if (d->ep.dsp) {
        dsp_clear_memories(d->ep.dsp);
        dsp_reset(d->ep.dsp);
        dsp_bootstrap(d->ep.dsp);
    }
    d->last_known_dsp_pref = -1;
    mcpx_apu_update_dsp_preference(d);
#endif
}

void mcpx_apu_dsp_init(MCPXAPUState *d)
{
#ifdef EMUSYNE_SYMPHONY_BUILD
    d->last_known_dsp_pref = -1;
    d->gp_handshake_subframes = 64;
    hle_freeverb_init(&d->freeverb);
    hle_binaural_init(&d->binaural);
#else
    s_gp_handshake_subframes = 64;
#endif
    ep_lfe_filter_reset(d);

    d->gp.dsp = dsp_init(d, gp_scratch_rw, gp_fifo_rw, true);
#ifdef EMUSYNE_SYMPHONY_BUILD
    d->gp.dsp->dma.surround_tap = gp_surround_tap_cb;
#endif
    dsp_set_halt_requested(d->gp.dsp, false);
    dsp_set_cycle_count(d->gp.dsp, 0);

    d->ep.dsp = dsp_init(d, ep_scratch_rw, ep_fifo_rw, false);
    dsp_set_halt_requested(d->ep.dsp, false);
    dsp_set_cycle_count(d->ep.dsp, 0);
    dsp_bootstrap(d->ep.dsp);

    mcpx_apu_update_dsp_preference(d);
}
