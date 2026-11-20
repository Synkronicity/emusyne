// Consecutive linear pages are not consecutive physical ones.

#include <cstring>

#include "pc_bus.h"

namespace PC {

bool core::guest_read(u32 lin, void *dst, u32 len) {
    if (len && lin > 0xFFFFFFFFu - (len - 1)) return false;
    for (u32 done = 0; done < len;) {
        u32 phys = 0;
        if (!cpu.peek_translate(lin + done, phys)) return false;
        const u32 page_left = 0x1000u - ((lin + done) & 0xFFFu);
        done += page_left < len - done ? page_left : len - done;
    }

    auto *out = static_cast<u8 *>(dst);
    u32 done = 0;
    while (done < len) {
        const u32 page_left = 0x1000u - ((lin + done) & 0xFFFu);
        const u32 n = page_left < len - done ? page_left : len - done;
        u32 phys = 0;
        if (!cpu.peek_translate(lin + done, phys)) return false;
        const bool ram_run = static_cast<u64>(phys) + n <= RAM_size &&
            (static_cast<u64>(phys) + n <= 0xA0000u || (phys >= 0x100000u && a20_enabled()));
#if PC_LOCKSTEP_DIAG
        if (ram_run && !lockstep_reads)
#else
        if (ram_run)
#endif
            memcpy(out + done, ram_at(phys), n);
        else
            for (u32 i = 0; i < n; i++) out[done + i] = mem_read8(phys + i);
        done += n;
    }
    return true;
}

bool core::guest_write(u32 lin, const void *src, u32 len) {
    const auto *in = static_cast<const u8 *>(src);
    for (u32 done = 0; done < len;) {
        u32 phys = 0;
        if (!cpu.peek_translate(lin + done, phys)) return false;
        const u32 page_left = 0x1000u - ((lin + done) & 0xFFFu);
        done += page_left < len - done ? page_left : len - done;
    }
    u32 done = 0;
    while (done < len) {
        const u32 page_left = 0x1000u - ((lin + done) & 0xFFFu);
        const u32 n = page_left < len - done ? page_left : len - done;
        u32 phys = 0;
        if (!cpu.peek_translate(lin + done, phys)) return false;
        for (u32 i = 0; i < n; i++) mem_write8(phys + i, in[done + i]);
        done += n;
    }
    return true;
}

} // namespace PC
