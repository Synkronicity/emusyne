/*
 * Emusyne - Host-Agnostic Pure-C99 Entry Wrapper for Xemu Symphony MCPX APU
 *
 * Implements the 512 KB (0xFE800000..0xFE87FFFF) BAR MMIO decode, interrupt
 * evaluation, Sequencer Engine status, single-threaded 32-sample subframe
 * stepping, and f32 binaural / Pro Logic II spatialization entry points.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "symphony_core_api.h"
#include "apu_int.h"

#define SYMPHONY_APU_BAR_SIZE 0x80000u

struct SymphonyCoreState {
    MCPXAPUState apu;
    SymphonyHostBus bus;
};

static void symphony_update_irq(SymphonyCoreState *s)
{
    MCPXAPUState *d = &s->apu;

    if (d->regs[NV_PAPU_FECTL] & NV_PAPU_FECTL_FEMETHMODE_TRAPPED) {
        qatomic_or(&d->regs[NV_PAPU_ISTS], NV_PAPU_ISTS_FETINTSTS);
    }

    bool new_irq = false;
    if ((d->regs[NV_PAPU_IEN] & NV_PAPU_ISTS_GINTSTS) &&
        ((d->regs[NV_PAPU_ISTS] & ~NV_PAPU_ISTS_GINTSTS) &
         d->regs[NV_PAPU_IEN])) {
        qatomic_or(&d->regs[NV_PAPU_ISTS], NV_PAPU_ISTS_GINTSTS);
        new_irq = true;
    } else {
        qatomic_and(&d->regs[NV_PAPU_ISTS], ~NV_PAPU_ISTS_GINTSTS);
        new_irq = false;
    }

    d->set_irq = false;
    if (new_irq != d->irq_asserted) {
        d->irq_asserted = new_irq;
        if (s->bus.set_irq) {
            s->bus.set_irq(s->bus.opaque, new_irq);
        }
    }
}

static uint32_t symphony_top_read32(MCPXAPUState *d, uint32_t aligned_addr)
{
    uint32_t r = 0u;
    switch (aligned_addr) {
    case NV_PAPU_XGSCNT:
        r = (uint32_t)d->ep_frame_div * NUM_SAMPLES_PER_FRAME;
        break;
    default:
        if (aligned_addr < 0x20000u) {
            r = qatomic_read(&d->regs[aligned_addr]);
        }
        break;
    }
    trace_mcpx_apu_reg_read(aligned_addr, 4u, r, 0);
    return r;
}

static void symphony_top_write32(MCPXAPUState *d, uint32_t aligned_addr, uint32_t val)
{
    trace_mcpx_apu_reg_write(aligned_addr, 4u, val, 0);

    switch (aligned_addr) {
    case NV_PAPU_ISTS:
        /* Write-1-to-clear interrupt status bits */
        qatomic_and(&d->regs[NV_PAPU_ISTS], ~val);
        break;
    case NV_PAPU_FEMEMDATA:
        /* Magic front-end memory data write to guest physical FEMEMADDR */
        symphony_stl_le_phys(d->host_bus, d->regs[NV_PAPU_FEMEMADDR], val);
        qatomic_set(&d->regs[NV_PAPU_FEMEMDATA], val);
        break;
    default:
        if (aligned_addr < 0x20000u) {
            qatomic_set(&d->regs[aligned_addr], val);
        }
        break;
    }
}

static uint32_t symphony_read_word_aligned(SymphonyCoreState *s, uint32_t aligned_offset,
                                           uint32_t raw_offset, uint8_t width)
{
    MCPXAPUState *d = &s->apu;

    if (aligned_offset < 0x20000u) {
        return symphony_top_read32(d, aligned_offset);
    }
    if (aligned_offset < 0x30000u) {
        return (uint32_t)mcpx_apu_vp_read(d, aligned_offset - 0x20000u, 4u);
    }
    if (aligned_offset < 0x40000u) {
        return (uint32_t)mcpx_apu_gp_read(d, aligned_offset - 0x30000u, 4u);
    }
    if (aligned_offset >= 0x50000u && aligned_offset < 0x60000u) {
        return (uint32_t)mcpx_apu_ep_read(d, aligned_offset - 0x50000u, 4u);
    }

    SYMPHONY_LOG("MMIO read from unmapped APU window [0x%05x] (w=%u)", raw_offset, width);
    return 0u;
}

SymphonyCoreState *symphony_apu_create(const SymphonyHostBus *bus)
{
    SymphonyCoreState *s = (SymphonyCoreState *)calloc(1u, sizeof(SymphonyCoreState));
    if (!s) {
        return NULL;
    }

    if (bus) {
        s->bus = *bus;
    }
    s->apu.host_bus = &s->bus;
    s->apu.irq_asserted = false;

    /* Default runtime mode until symphony_apu_set_mode() is called */
    s->apu.opt_use_lle_dsp = true;
    s->apu.opt_is_5_1_eeprom = false;
    s->apu.opt_is_headphones = false;
    s->apu.opt_legacy_mode = 0u;
    s->apu.opt_hle_room = 0.50f;
    s->apu.opt_hle_damping = 0.50f;
    s->apu.opt_hle_wet = 0.25f;
    s->apu.last_known_dsp_pref = -1;
    s->apu.is_5_1_active = false;

    mcpx_apu_vp_init(&s->apu);
    mcpx_apu_dsp_init(&s->apu);
    mcpx_apu_vp_reset(&s->apu);

    return s;
}

void symphony_apu_destroy(SymphonyCoreState *s)
{
    if (!s) {
        return;
    }

    mcpx_apu_vp_finalize(&s->apu);
    mcpx_apu_dsp_destroy(&s->apu);
    free(s);
}

void symphony_apu_reset(SymphonyCoreState *s)
{
    if (!s) {
        return;
    }

    memset(s->apu.regs, 0, sizeof(s->apu.regs));
    s->apu.ep_frame_div = 0;
    s->apu.set_irq = false;

    mcpx_apu_vp_reset(&s->apu);
    mcpx_apu_dsp_reset(&s->apu);

    symphony_update_irq(s);
}

void symphony_apu_set_mode(SymphonyCoreState *s,
                           bool use_lle_dsp,
                           bool is_5_1_eeprom,
                           bool is_headphones,
                           uint8_t legacy_mode,
                           float hle_room,
                           float hle_damping,
                           float hle_wet)
{
    if (!s) {
        return;
    }

    s->apu.opt_use_lle_dsp = use_lle_dsp;
    s->apu.opt_is_5_1_eeprom = is_5_1_eeprom;
    s->apu.opt_is_headphones = is_headphones;
    s->apu.opt_legacy_mode = legacy_mode;
    s->apu.opt_hle_room = hle_room;
    s->apu.opt_hle_damping = hle_damping;
    s->apu.opt_hle_wet = hle_wet;
    s->apu.is_5_1_active = is_5_1_eeprom;

    mcpx_apu_update_dsp_preference(&s->apu);
}

bool symphony_apu_mmio_read(SymphonyCoreState *s, uint32_t offset, uint8_t width, uint32_t *out)
{
    if (out) {
        *out = 0u;
    }
    if (!s || !out || offset >= SYMPHONY_APU_BAR_SIZE) {
        return false;
    }

    if (width != 1u && width != 2u && width != 4u) {
        SYMPHONY_LOG("MMIO read unsupported width %u at [0x%05x]", width, offset);
        return true;
    }

    uint32_t aligned = offset & ~3u;
    uint32_t shift = (offset & 3u) * 8u;
    uint32_t word = symphony_read_word_aligned(s, aligned, offset, width);

    switch (width) {
    case 1u:
        *out = (word >> shift) & 0xFFu;
        break;
    case 2u:
        *out = (word >> shift) & 0xFFFFu;
        break;
    case 4u:
    default:
        *out = (shift == 0u) ? word : (word >> shift);
        break;
    }

    return true;
}

bool symphony_apu_mmio_write(SymphonyCoreState *s, uint32_t offset, uint8_t width, uint32_t value)
{
    if (!s || offset >= SYMPHONY_APU_BAR_SIZE) {
        return false;
    }

    if (width != 1u && width != 2u && width != 4u) {
        SYMPHONY_LOG("MMIO write unsupported width %u at [0x%05x] = 0x%x",
                     width, offset, value);
        return true;
    }

    MCPXAPUState *d = &s->apu;
    uint32_t aligned = offset & ~3u;
    uint32_t shift = (offset & 3u) * 8u;
    uint32_t word_val = value;

    if (width != 4u || shift != 0u) {
        uint32_t mask = (width == 1u) ? 0xFFu : ((width == 2u) ? 0xFFFFu : 0xFFFFFFFFu);
        if (aligned == NV_PAPU_ISTS || (aligned >= 0x20000u && aligned < 0x30000u)) {
            word_val = (value & mask) << shift;
        } else if (aligned < 0x20000u ||
                   (aligned >= 0x30000u && aligned < 0x40000u) ||
                   (aligned >= 0x50000u && aligned < 0x60000u)) {
            uint32_t cur = symphony_read_word_aligned(s, aligned, offset, 4u);
            uint32_t shifted_mask = mask << shift;
            word_val = (cur & ~shifted_mask) | ((value & mask) << shift);
        }
    }

    if (aligned < 0x20000u) {
        symphony_top_write32(d, aligned, word_val);
    } else if (aligned < 0x30000u) {
        mcpx_apu_vp_write(d, aligned - 0x20000u, word_val, 4u);
    } else if (aligned < 0x40000u) {
        mcpx_apu_gp_write(d, aligned - 0x30000u, word_val, 4u);
    } else if (aligned >= 0x50000u && aligned < 0x60000u) {
        mcpx_apu_ep_write(d, aligned - 0x50000u, word_val, 4u);
    } else {
        SYMPHONY_LOG("MMIO write to unmapped APU window [0x%05x] = 0x%x (w=%u)",
                     offset, value, width);
    }

    symphony_update_irq(s);
    return true;
}

bool symphony_apu_irq_level(const SymphonyCoreState *s)
{
    return s ? s->apu.irq_asserted : false;
}

bool symphony_apu_se_running(const SymphonyCoreState *s)
{
    if (!s) {
        return false;
    }

    const MCPXAPUState *d = &s->apu;
    uint32_t xcntmode = GET_MASK(d->regs[NV_PAPU_SECTL], NV_PAPU_SECTL_XCNTMODE);
    uint32_t fectl = d->regs[NV_PAPU_FECTL];

    if (xcntmode == NV_PAPU_SECTL_XCNTMODE_OFF) {
        return false;
    }
    if (fectl & (NV_PAPU_FECTL_FEMETHMODE_TRAPPED | NV_PAPU_FECTL_FEMETHMODE_HALTED)) {
        return false;
    }

    return true;
}

void symphony_apu_step_subframe(SymphonyCoreState *s, float out_ch6[32][6])
{
    if (!s) {
        if (out_ch6) {
            memset(out_ch6, 0, sizeof(float) * NUM_SAMPLES_PER_FRAME * 6u);
        }
        return;
    }

    if (!symphony_apu_se_running(s)) {
        if (out_ch6) {
            memset(out_ch6, 0, sizeof(float) * NUM_SAMPLES_PER_FRAME * 6u);
        }
        symphony_update_irq(s);
        return;
    }

    mcpx_apu_update_dsp_preference(&s->apu);

    float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    memset(mixbins, 0, sizeof(mixbins));

    float local_ch6[NUM_SAMPLES_PER_FRAME][6];
    float (*dst_ch6)[6] = out_ch6 ? out_ch6 : local_ch6;

    mcpx_apu_vp_frame(&s->apu, mixbins);
    mcpx_apu_dsp_frame_f32(&s->apu, mixbins, dst_ch6);

    s->apu.ep_frame_div++;
    symphony_update_irq(s);
}

void symphony_binaural_downmix_f32(SymphonyCoreState *s,
                                   const float ch6[32][6],
                                   float out_stereo[32][2])
{
    if (!out_stereo) {
        return;
    }
    if (!s || !ch6) {
        memset(out_stereo, 0, sizeof(float) * 32u * 2u);
        return;
    }

    hle_binaural_downmix_subframe_f32(&s->apu.binaural, ch6, out_stereo);
}

void symphony_prologic_downmix_f32(SymphonyCoreState *s,
                                   const float ch6[32][6],
                                   float out_stereo[32][2])
{
    if (!out_stereo) {
        return;
    }
    if (!s || !ch6) {
        memset(out_stereo, 0, sizeof(float) * 32u * 2u);
        return;
    }

    hle_prologic_ltrt_downmix_subframe_f32(&s->apu.binaural, ch6, out_stereo);
}
