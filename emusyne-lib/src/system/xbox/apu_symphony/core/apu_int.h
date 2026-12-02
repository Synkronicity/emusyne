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
#ifndef HW_XBOX_MCPX_APU_INT_H
#define HW_XBOX_MCPX_APU_INT_H

#include "symphony_qemu_shim.h"
#include "apu.h"
#include "apu_regs.h"
#include "apu_debug.h"
#include "fpconv.h"
#include "vp/vp.h"
#include "dsp/gp_ep.h"

#ifndef GET_MASK
#define GET_MASK(v, mask) (((v) & (mask)) >> ctz32(mask))
#endif

#ifndef SET_MASK
#define SET_MASK(v, mask, val)                                       \
    do {                                                             \
        (v) &= ~(mask);                                              \
        (v) |= (((uint32_t)(val)) << ctz32(mask)) & (mask);          \
    } while (0)
#endif

#define CASE_4(v, step)                                              \
    case (v):                                                        \
    case (v)+(step):                                                 \
    case (v)+(step)*2:                                               \
    case (v)+(step)*3

// #define DEBUG_MCPX

#ifndef DPRINTF
#ifdef DEBUG_MCPX
#define DPRINTF(...) \
    do { fprintf(stderr, __VA_ARGS__); } while (0)
#else
#define DPRINTF(...) \
    do { } while (0)
#endif
#endif

#ifndef EMUSYNE_SYMPHONY_BUILD
#define MCPX_APU_DEVICE(obj) \
    OBJECT_CHECK(MCPXAPUState, (obj), "mcpx-apu")
#endif

typedef struct MCPXAPUState {
#ifdef EMUSYNE_SYMPHONY_BUILD
    const SymphonyHostBus *host_bus;
    bool irq_asserted;
    uint32_t xgscnt;
    bool logged_gp_unreset;
    bool logged_ep_unreset;
    bool logged_first_irq;
    bool ep_ever_unreset;
    bool gp_fifo0_active;
    uint16_t gp_fifo0_r;
    uint16_t gp_fifo0_w;
    float gp_fifo0_tap[512][2];
    bool gp_surround_valid;
    float gp_surround_tap[32][6];
    uint64_t gp_cycles_sum;
    uint64_t gp_cap_hits;

    /* Runtime audio mode options configured by symphony_apu_set_mode() */
    bool opt_use_lle_dsp;
    bool opt_is_5_1_eeprom;
    bool opt_is_headphones;
    uint8_t opt_legacy_mode;
    float opt_hle_room;
    float opt_hle_damping;
    float opt_hle_wet;

    /* Per-instance DSP & filter state */
    int gp_handshake_subframes;
    int last_known_dsp_pref;
    bool ep_litmus_logged;
    bool prev_5_1_active;
    bool prev_lfe_lpf_enabled;
    EpLfeBiquadState lfe_biquads[4];
    HleFreeverbState freeverb;
    HleBinauralState binaural;
#else
    /*< private >*/
    PCIDevice parent_obj;
    /*< public >*/
#endif

    bool exiting;
    bool set_irq;

    QemuThread apu_thread;
    QemuMutex lock;
    QemuCond cond;
    QemuCond idle_cond;
    bool pause_requested;
    bool is_idle;
    bool is_5_1_active;

#ifndef EMUSYNE_SYMPHONY_BUILD
    MemoryRegion *ram;
    uint8_t *ram_ptr;
    MemoryRegion mmio;
#endif

    MCPXAPUVPState vp;
    MCPXAPUGPState gp;
    MCPXAPUEPState ep;

    uint32_t regs[0x20000];

    int ep_frame_div;
    int frame_work_acc_us;
    int frame_count;
    int64_t frame_count_time_us;
    int64_t next_frame_time_us;

    struct {
        struct {
            int backoff, ok, speedup;
        } pacing;
        struct {
            int64_t last_us;
            int64_t min_us, max_us, sum_us;
            int count;
        } deviation;
        int queued_bytes_min, queued_bytes_max;
        int64_t queued_bytes_sum;
        int queued_bytes_count;
    } throttle;

    struct {
        McpxApuDebugMonitorPoint point;
        int16_t frame_buf[256][2]; // 1 EP frame (0x400 bytes)
        int16_t surround_buf[256][6]; // 1 EP 5.1 frame (0xC00 bytes)
#ifndef EMUSYNE_SYMPHONY_BUILD
        void *stream;
#endif
        int queued_bytes_low, queued_bytes_high;
    } monitor;
} MCPXAPUState;

#ifndef EMUSYNE_SYMPHONY_BUILD
extern MCPXAPUState *g_state; // Used via debug handlers
extern struct McpxApuDebug g_dbg, g_dbg_cache;
extern int g_dbg_voice_monitor;
extern uint64_t g_dbg_muted_voices[4];

void mcpx_debug_begin_frame(void);
void mcpx_debug_end_frame(void);

void mcpx_apu_monitor_init(MCPXAPUState *d, void **errp);
void mcpx_apu_monitor_finalize(MCPXAPUState *d);
void mcpx_apu_monitor_frame(MCPXAPUState *d);
#endif

#endif
