/* SPDX-License-Identifier: LGPL-2.0-or-later */

#ifndef HW_XBOX_MCPX_APU_VP_SGE_H
#define HW_XBOX_MCPX_APU_VP_SGE_H

#include "symphony_qemu_shim.h"

typedef struct MCPXAPUSGETranslationCache {
    const SymphonyHostBus *bus;
} MCPXAPUSGETranslationCache;

static inline void mcpx_apu_sge_cache_clear(MCPXAPUSGETranslationCache *cache)
{
    (void)cache;
}

static inline uint32_t
mcpx_apu_sge_read_descriptor(MCPXAPUSGETranslationCache *cache,
                             hwaddr descriptor)
{
    return symphony_ldl_le_phys(cache ? cache->bus : NULL, descriptor);
}

#endif
