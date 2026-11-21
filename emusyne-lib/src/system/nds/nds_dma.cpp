#include <cassert>
#include "nds_dma.h"
#include "nds_bus.h"
#include "nds_irq.h"
#include "nds_debugger.h"

// TODO
// 1. make gbatek DMA9 noted changes
// 3. make them execute during CPU execute parts
// 4. add registers
// 5. add interrupt registers
// 6. add timers/registers
namespace NDS {

void core::DMA_init() {
    for (u32 i = 0; i < 4; i++) {
        dma7[i].num = i;
        dma9[i].num = i;
    }
}

template <bool do_debug>
static void dma7_irq(void *ptr, u64 key, u64 cur_time, u32 jitter)
{
    auto *th = static_cast<core *>(ptr);
    th->update_IF7<do_debug>(IRQ_DMA0 + key);
}

void core::register_dma_scheduler_callbacks(scheduler_t &s)
{
    s.register_callback(this, &dma7_irq<false>, &dma7_irq<true>, nullptr);
    s.register_callback(this, &core::dma9_irq<false>, &core::dma9_irq<true>, nullptr);
}

template <bool do_debug>
void core::dma7_go_ch(DMA_ch &ch) {
    u32 num_transfer = 0;
    u32 ct = waitstates.current_transaction;
    ch.active = 1;
    while((ch.io.enable) && (ch.op.started)) {
        if (ch.op.sz == 2) {
            u16 value;
            if (ch.op.src_addr >= 0x02000000) {
                value = mainbus_read7<2, do_debug, false>(this, ch.op.src_addr, ch.op.src_access);
                ch.io.open_bus = (value << 16) | value;
            } else {
                if (ch.op.dest_addr & 2) {
                    value = ch.io.open_bus >> 16;
                } else {
                    value = ch.io.open_bus & 0xFFFF;
                }
                waitstates.current_transaction++;
            }

            mainbus_write7<2, do_debug>(this, ch.op.dest_addr, ch.op.dest_access, value);
            num_transfer++;
        }
        else {
            if (ch.op.src_addr >= 0x02000000)
                ch.io.open_bus = mainbus_read7<4, do_debug, false>(this, ch.op.src_addr, ch.op.src_access);
            else
                waitstates.current_transaction++;
            mainbus_write7<4, do_debug>(this, ch.op.dest_addr, ch.op.dest_access, ch.io.open_bus);
            num_transfer++;
        }

        ch.op.src_access = ARM32P_sequential | ARM32P_dma;
        ch.op.dest_access = ARM32P_sequential | ARM32P_dma;

        switch(ch.io.src_addr_ctrl) {
            case 0: // increment
                ch.op.src_addr = (ch.op.src_addr + ch.op.sz) & 0x0FFFFFFF;
                if (ch.num == 0) ch.op.src_addr &= 0x07FFFFFF;
                break;
            case 1: // decrement
                ch.op.src_addr = (ch.op.src_addr - ch.op.sz) & 0x0FFFFFFF;
                if (ch.num == 0) ch.op.src_addr &= 0x07FFFFFF;
                break;
            case 2: // constant
                break;
            case 3: // prohibited
                printf("\nPROHIBITED!");
                break;
        }

        switch(ch.io.dest_addr_ctrl) {
            case 0: // increment
                ch.op.dest_addr = (ch.op.dest_addr + ch.op.sz) & 0x0FFFFFFF;
                if (ch.num < 3) ch.op.dest_addr &= 0x07FFFFFF;
                break;
            case 1: // decrement
                ch.op.dest_addr = (ch.op.dest_addr - ch.op.sz) & 0x0FFFFFFF;
                if (ch.num < 3) ch.op.dest_addr &= 0x07FFFFFF;
                break;
            case 2: // constant
                break;
            case 3: // increment & reload on repeat
                ch.op.dest_addr = (ch.op.dest_addr + ch.op.sz) & 0x0FFFFFFF;
                if (ch.num < 3) ch.op.dest_addr &= 0x07FFFFFF;
                break;
        }

        ch.op.word_count = (ch.op.word_count - 1) & ch.op.word_mask;
        if (ch.op.word_count == 0) {
            ch.op.started = 0; // Disable
            ch.op.first_run = 0;
            if (ch.io.irq_on_end) {
                scheduler.add_or_run_abs<do_debug>(clock.current7() + num_transfer, ch.num, this, &dma7_irq<false>, &dma7_irq<true>, nullptr);
                //dma7_irq(ch.num, 0, 0);
            }

            if (!ch.io.repeat) {
                ch.io.enable = 0;
            }
        }
    }
    waitstates.current_transaction = ct;
    ch.active = 0;
}

template void core::dma7_start<true>(DMA_ch &ch, u32 i);
template void core::dma7_start<false>(DMA_ch &ch, u32 i);
template <bool do_debug>
void core::dma7_start(DMA_ch &ch, u32 i)
{
    if (ch.active) return;
    if constexpr (do_debug) dbgloglog7(NDS_CAT_DMA_START, DBGLS_INFO, "DMA7 %d start", i);
    ch.op.started = 1;
    u32 mask = ch.io.transfer_size ? ~3 : ~1;
    mask &= 0x0FFFFFFF;
    //u32 mask = 0x0FFFFFFF;
    if (ch.op.first_run) {
        ch.op.dest_addr = ch.io.dest_addr & mask;
        ch.op.src_addr = ch.io.src_addr & mask;
    }
    else if (ch.io.dest_addr_ctrl == 3) {
        ch.op.dest_addr = ch.io.dest_addr & mask;
    }
    ch.op.word_count = ch.io.word_count;
    ch.op.sz = ch.io.transfer_size ? 4 : 2;
    ch.op.word_mask = i == 3 ? 0xFFFF : 0x3FFF;
    ch.op.dest_access = ARM32P_nonsequential | ARM32P_dma;
    ch.op.src_access = ARM32P_nonsequential | ARM32P_dma;
    dma7_go_ch<do_debug>(ch);
}

template<bool do_debug>
void core::dma9_irq(void *ptr, u64 key, u64 cur_time, u32 jitter)
{
    auto *th = static_cast<core *>(ptr);
    th->update_IF9<do_debug>(IRQ_DMA0 + key);
}

template <bool do_debug>
void core::dma9_go_ch(DMA_ch &ch) {
    ch.active = 1;
    u32 num_transfer = 0;
    u32 ct = waitstates.current_transaction;
    while ((ch.io.enable) && (ch.op.started)) {
        if (ch.op.sz == 2) {
            u16 value;
            if (ch.op.src_addr >= 0x02000000) {
                value = mainbus_read9<2, do_debug, false>(this, ch.op.src_addr, ch.op.src_access);
                ch.io.open_bus = (value << 16) | value;
            } else {
                if (ch.op.dest_addr & 2) {
                    value = ch.io.open_bus >> 16;
                } else {
                    value = ch.io.open_bus & 0xFFFF;
                }
                waitstates.current_transaction++;
            }

            mainbus_write9<2, do_debug>(this, ch.op.dest_addr, ch.op.dest_access, value);
            num_transfer++;
        }
        else {
            if (ch.op.src_addr >= 0x02000000)
                ch.io.open_bus = mainbus_read9<4, do_debug, false>(this, ch.op.src_addr, ch.op.src_access);
            else {
                waitstates.current_transaction++;
            }
            mainbus_write9<4, do_debug>(this, ch.op.dest_addr, ch.op.dest_access, ch.io.open_bus);
            num_transfer++;
        }

        ch.op.src_access = ARM32P_sequential | ARM32P_dma;
        ch.op.dest_access = ARM32P_sequential | ARM32P_dma;
        switch(ch.io.src_addr_ctrl) {
            case 0: // increment
                ch.op.src_addr = (ch.op.src_addr + ch.op.sz) & 0x0FFFFFFF;
                break;
            case 1: // decrement
                ch.op.src_addr = (ch.op.src_addr - ch.op.sz) & 0x0FFFFFFF;
                break;
            case 2: // constant
                break;
            case 3: // prohibited
                printf("\nPROHIBITED!");
                break;
        }

        switch(ch.io.dest_addr_ctrl) {
            case 0: // increment
                ch.op.dest_addr = (ch.op.dest_addr + ch.op.sz) & 0x0FFFFFFF;
                break;
            case 1: // decrement
                ch.op.dest_addr = (ch.op.dest_addr - ch.op.sz) & 0x0FFFFFFF;
                break;
            case 2: // constant
                break;
            case 3: // increment & reload on repeat
                ch.op.dest_addr = (ch.op.dest_addr + ch.op.sz) & 0x0FFFFFFF;
                break;
        }

        ch.op.word_count = (ch.op.word_count - 1) & ch.op.word_mask;
        ch.op.chunks = (ch.op.chunks - 1);
        if ((ch.io.start_timing == DMA_GE_FIFO) && (ch.op.chunks <= 0) && (ch.op.word_count != 0)) {
            ch.op.started = 0;
        }
        if (ch.op.word_count == 0) {
            ch.op.started = 0; // Disable
            ch.op.first_run = 0;
            if (ch.io.irq_on_end) {
                scheduler.add_or_run_abs<do_debug>(clock.current9() + num_transfer, ch.num, this, &dma9_irq<false>, &dma9_irq<true>, nullptr);
                //dma9_irq(ch.num, 0, 0);
            }

            if (!ch.io.repeat) {
                ch.io.enable = 0;
            }
        }
    }
    waitstates.current_transaction = ct;
    ch.active = 0;
}


template void core::dma9_start<true>(DMA_ch &ch, u32 i);
template void core::dma9_start<false>(DMA_ch &ch, u32 i);
template <bool do_debug>
void core::dma9_start(DMA_ch &ch, u32 i)
{
    if (ch.active) return;
    if constexpr(do_debug) dbgloglog(NDS_CAT_DMA_START, DBGLS_INFO, "DMA9 %d start", i);
    if (ch.io.start_timing == DMA_GE_FIFO) {
        ch.op.started = 1;
        if (ch.op.first_run) {
            ch.op.first_run = 0;
            u32 mask = ch.io.transfer_size ? ~3 : ~1;
            mask &= 0x0FFFFFFF;
            ch.op.dest_addr = ch.io.dest_addr & mask;
            ch.op.src_addr = ch.io.src_addr & mask;
            ch.op.word_count = ch.io.word_count;
            ch.op.sz = 4;
            ch.op.word_mask = 0x1FFFFF;
        }
        if (ch.op.word_count == 0) {
            ch.op.started = 0;
            printf("\nABT GE FIFO!");
            return;
        }
        ch.op.dest_access = ARM32P_nonsequential | ARM32P_dma;
        ch.op.src_access = ARM32P_nonsequential | ARM32P_dma;

        ch.op.chunks = 112;
        dma9_go_ch<do_debug>(ch);
        return;
    }

    ch.op.started = 1;
    u32 mask = ch.io.transfer_size ? ~3 : ~1;
    mask &= 0x0FFFFFFF;
    if (ch.op.first_run) {
        ch.op.dest_addr = ch.io.dest_addr & mask;
        ch.op.src_addr = ch.io.src_addr & mask;
    }
    else if (ch.io.dest_addr_ctrl == 3) { // increment + reload: restore dest each repeat
        ch.op.dest_addr = ch.io.dest_addr & mask;
    }
    ch.op.word_count = ch.io.word_count;
    ch.op.sz = ch.io.transfer_size ? 4 : 2;
    if ((ch.io.start_timing == DMA_START_OF_DISPLAY) && clock.ppu.y == 194) {
        ch.io.enable = 0;
        return;
    }
    ch.op.word_mask = 0x1FFFFF;
    ch.op.dest_access = ARM32P_nonsequential | ARM32P_dma;
    ch.op.src_access = ARM32P_nonsequential | ARM32P_dma;
    dma9_go_ch<do_debug>(ch);
}

template void core::check_dma7_at_vblank<true>();
template void core::check_dma7_at_vblank<false>();

template <bool do_debug>
void core::check_dma7_at_vblank()
{
    // Check if any DMA channels are at enabled=1, started=0, time=hblank
    for (u32 i = 0; i < 4; i++) {
        DMA_ch &ch = dma7[i];
        if ((ch.io.enable) && (!ch.op.started) && (ch.io.start_timing == DMA_VBLANK)) {
            dma7_start<do_debug>(ch, i);
        }
    }
}

template void core::check_dma9_at_vblank<true>();
template void core::check_dma9_at_vblank<false>();
template <bool do_debug>
void core::check_dma9_at_vblank()
{
    // Check if any DMA channels are at enabled=1, started=0, time=hblank
    for (u32 i = 0; i < 4; i++) {
        DMA_ch &ch = dma9[i];
        if ((ch.io.enable) && (!ch.op.started) && (ch.io.start_timing == 1)) {
            dma9_start<do_debug>(ch, i);
        }
    }
}

template void core::check_dma9_at_hblank<true>();
template void core::check_dma9_at_hblank<false>();

template <bool do_debug>
void core::check_dma9_at_hblank()
{
    if (clock.ppu.y >= 192) return;
    for (u32 i = 0; i < 4; i++) {
        DMA_ch &ch = dma9[i];
        if (ch.io.enable && !ch.op.started && (ch.io.start_timing == DMA_HBLANK)) {
            dma9_start<do_debug>(ch, i);
        }
    }
}

template void core::trigger_dma7_if<true>(u32 start_timing);
template void core::trigger_dma7_if<false>(u32 start_timing);

template <bool do_debug>
void core::trigger_dma7_if(u32 start_timing)
{
    assert(start_timing <= 3);
    if (start_timing >= 3) {
        static int a = 1;
        if (a) {
            a = 0;
            printf("\nWARN DMA MODE %d for ARM7 NOT IMPLEMENTED", start_timing);
        }
        return;
    }
    for (u32 i = 0; i < 4; i++) {
        DMA_ch &ch = dma7[i];
        if (ch.io.enable && ch.io.start_timing == start_timing)
            dma7_start<do_debug>(ch, i);
    }
}

template void core::trigger_dma9_if<true>(u32 start_timing);
template void core::trigger_dma9_if<false>(u32 start_timing);
template <bool do_debug>
void core::trigger_dma9_if(u32 start_timing)
{
    for (u32 i = 0; i < 4; i++) {
        DMA_ch &ch = dma9[i];
        if (ch.io.enable && ch.io.start_timing == start_timing)
            dma9_start<do_debug>(ch, i);
    }
}
}