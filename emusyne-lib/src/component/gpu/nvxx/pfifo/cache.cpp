#include "cache.h"

namespace NVxx {
bool fifo_cache::read(u32 offset, u32 &value) const {
    switch (offset) {
        case 0x410: value = runout_put; return true;
        case 0x420: value = runout_get; return true;
        case 0x400: value = 0x10; return true; // runout low-mark empty
        case 0x500: value = caches; return true;
        case 0x504: value = channel_mode; return true;
        case 0x508: value = execution; return true;
        case 0x50c: value = channel_size; return true;
        case 0x1058: value = hash0; return true;
        case 0x1000: value = cache0_push; return true;
        case 0x1050: value = cache0_pull; return true;
        case 0x1230: value = dma_ctl; return true;
        case 0x1234: value = dma_limit; return true;
        case 0x1248: value = ref; return true;
        case 0x1260: value = acquire0; return true;
        case 0x1264: value = acquire1; return true;
        case 0x1268: value = acquire2; return true;
        case 0x126c: value = semaphore; return true;
        case 0x12a0: value = dcount; return true;
        case 0x1200: value = push0; return true;
        case 0x1204: value = push1; return true;
        case 0x1210: value = put; return true;
        case 0x1214: value = (status & ~0x10u) | (get == put ? 0x10u : 0u); return true;
        // DMA_PUSH: EMPTY (bit 8), BUSY (bit 4). The NV20 RM's idle check requires
        // EMPTY and not BUSY.
        case 0x1220: value = (dma_push & ~0x110u) | (dma_get == dma_put ? 0x100u : 0u); return true;
        case 0x1224: value = dma_fetch; return true;
        case 0x1228: value = dma_state; return true;
        case 0x122c: value = dma_instance; return true;
        case 0x1240: value = dma_put; return true;
        case 0x1244: value = dma_get; return true;
        case 0x124c: value = subroutine; return true;
        case 0x1250: value = pull0; return true;
        case 0x1254: value = pull1; return true;
        case 0x1258: value = hash1; return true;
        case 0x1270: value = get; return true;
        case 0x1280: value = engine; return true;
        case 0x12a4: value = jmp_shadow; return true;
        default:
            if (offset >= 0x1800 && offset < 0x2000) {
                const u32 slot = ((offset - 0x1800) >> 3) & 0xff;
                value = (offset & 4) ? cache_data[slot] : cache_method[slot];
                return true;
            }
            value = 0;
            return true;
    }
}

bool fifo_cache::write(u32 offset, u32 value) {
    switch (offset) {
        case 0x410: if (value & ~0x1ff8u) return false; runout_put = value; return true;
        case 0x420: if (value & ~0x3ff8u) return false; runout_get = value; return true;
        case 0x500: if (value & ~0x11u) return false; caches = value; return true;
        case 0x504: channel_mode = value; return true;
        case 0x508: execution = value; return true; // per-channel DMA enable mask
        case 0x50c: channel_size = value; return true;
        case 0x1058: if (value & ~0x1ffffu) return false; hash0 = value; return true;
        case 0x1000: if (value & ~1u) return false; cache0_push = value; return true;
        case 0x1050: if (value & ~1u) return false; cache0_pull = value; return true;
        case 0x1230: if (value & ~0x80033ffdu) return false; dma_ctl = value; return true;
        case 0x1234: dma_limit = value; return true;
        case 0x1248: ref = value; return true;
        case 0x1260: acquire0 = value; return true;
        case 0x1264: acquire1 = value; return true;
        case 0x1268: acquire2 = value; return true;
        case 0x126c: if (value & ~0x1fdu) return false; semaphore = value; return true;
        case 0x12a0: if (value & ~0x1ffcu) return false; dcount = value; return true;
        case 0x1200: if (value & ~1u) return false; push0 = value; return true;
        case 0x1204: if (value & ~0x11fu) return false; push1 = value; return true; // DMA mode, channel
        case 0x1210: if (value & ~0x3fcu) return false; put = value; return true;
        case 0x1214: if (value & ~0x110u) return false; status = value; return true;
        case 0x1220: if (value & ~0x10111u) return false; dma_push = value; return true;
        case 0x1224: if (value & ~0x1fe0f8u) return false; dma_fetch = value; return true;
        case 0x1228: if (value & ~0xfffcfffdu) return false; dma_state = value; return true;
        case 0x122c:
            if (value & ~0xffffu) return false;
            if (value != dma_instance) dma_ctl &= ~dma_ctl_valid;
            dma_instance = value;
            return true;
        case 0x1240: if (value & ~0x1ffffffcu) return false; dma_put = value; return true;
        case 0x1244: if (value & ~0x1ffffffcu) return false; dma_get = value; return true;
        case 0x124c: if (value & ~0x1ffffffdu) return false; subroutine = value; return true;
        case 0x1250: if (value & ~1u) return false; pull0 = value; return true;
        case 0x1254: if (value & ~3u) return false; pull1 = value; return true;
        case 0x1258: if (value & ~0x1ffffu) return false; hash1 = value; return true;
        case 0x1270: if (value & ~0x3fcu) return false; get = value; return true;
        case 0x1280: engine = value; return true; // four bits per subchannel: 0 software, 1 PGRAPH
        default:
            if (offset >= 0x1800 && offset < 0x2000) {
                const u32 slot = ((offset - 0x1800) >> 3) & 0xff;
                ((offset & 4) ? cache_data[slot] : cache_method[slot]) = value;
                return true;
            }
            return false;
    }
}
}