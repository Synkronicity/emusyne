/*
 * Emusyne - Xemu Symphony MCPX APU Standalone Core Public C99/C++23 ABI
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
bool symphony_apu_se_running(const SymphonyCoreState *s);
void symphony_apu_step_subframe(SymphonyCoreState *s, float out_ch6[32][6]);

void symphony_binaural_downmix_f32(SymphonyCoreState *s, const float ch6[32][6], float out_stereo[32][2]);
void symphony_prologic_downmix_f32(SymphonyCoreState *s, const float ch6[32][6], float out_stereo[32][2]);

#ifdef __cplusplus
}
#endif

#endif /* EMUSYNE_SYMPHONY_CORE_API_H */
