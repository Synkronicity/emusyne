/*
 * Emusyne - Symphony MCPX APU Standalone Core Public C99/C++23 ABI
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef EMUSYNE_SYMPHONY_CORE_API_H
#define EMUSYNE_SYMPHONY_CORE_API_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SymphonyHostBus {
    void *opaque;
    uint32_t ram_size;
    bool (*ram_read)(void *opaque, uint32_t phys_addr, void *dst, uint32_t len);
    bool (*ram_write)(void *opaque, uint32_t phys_addr, const void *src, uint32_t len);
    void (*set_irq)(void *opaque, bool level);
} SymphonyHostBus;

typedef struct SymphonyCoreState SymphonyCoreState;

SymphonyCoreState *symphony_apu_create(const SymphonyHostBus *bus);
void symphony_apu_destroy(SymphonyCoreState *s);
void symphony_apu_reset(SymphonyCoreState *s);
void symphony_apu_set_mode(SymphonyCoreState *s,
                           bool use_lle_dsp,
                           bool is_5_1_eeprom,
                           bool is_headphones,
                           uint8_t legacy_mode,
                           float hle_room,
                           float hle_damping,
                           float hle_wet);
bool symphony_apu_mmio_read(SymphonyCoreState *s, uint32_t offset, uint8_t width, uint32_t *out);
bool symphony_apu_mmio_write(SymphonyCoreState *s, uint32_t offset, uint8_t width, uint32_t value);
bool symphony_apu_irq_level(const SymphonyCoreState *s);
uint32_t symphony_apu_ists(const SymphonyCoreState *s);
bool symphony_apu_se_running(const SymphonyCoreState *s);
bool symphony_apu_fe_halted(const SymphonyCoreState *s);
uint32_t symphony_apu_xcntmode(const SymphonyCoreState *s);
void symphony_apu_advance_xgscnt(SymphonyCoreState *s, uint32_t samples);
bool symphony_apu_get_fifo0_ranges(const SymphonyCoreState *s,
                                   uint32_t *gp_phys, uint32_t *gp_len,
                                   uint32_t *ep_phys, uint32_t *ep_len);
void symphony_apu_get_gp_perf(const SymphonyCoreState *s,
                              uint64_t *gp_cycles_sum,
                              uint64_t *gp_cap_hits);
void symphony_apu_step_subframe(SymphonyCoreState *s, float out_ch6[32][6]);

void symphony_binaural_downmix_f32(SymphonyCoreState *s, const float ch6[32][6], float out_stereo[32][2]);
void symphony_prologic_downmix_f32(SymphonyCoreState *s, const float ch6[32][6], float out_stereo[32][2]);

#ifdef __cplusplus
}
#endif

#endif /* EMUSYNE_SYMPHONY_CORE_API_H */
