// NCR 53C96 SCSI controller, the 53C94 programming model, as the Quadra wires it behind
// DAFB's "TurboSCSI" decode. The chip reports the bus phase in the low 3 bits of its status
// register. Selecting an empty ID must time out and raise DISCONNECT, which is how the Mac
// decides an ID is empty and moves on. Bytes move through the FIFO or through DAFB's
// pseudo-DMA window.
#pragma once

#include <vector>

#include "helpers/int.h"
#include "component/scsi/scsi_device.h"

namespace SCSI {
struct ncr53c96 {
    static constexpr u32 NUM_IDS = 8;

    void reset();
    void reset_chip();

    u8 read(u32 reg, bool has_effect);
    void write(u32 reg, u8 val);

    u8 dma_read();
    void dma_write(u8 v);
    bool dma_ready() const { return drq; }

    void tick(i64 cycles);

    device targets[NUM_IDS]{};
    u8 host_id{7};

    // IRQ out. The Quadra routes this to VIA2 CB2.
    struct {
        void *ptr{};
        void (*func)(void *ptr, u8 level){};
    } irq_out{};

    bool irq{};

private:
    u8 status{}; // low 3 bits are the live bus phase
    u8 istatus{}; // interrupt status; reading it clears it
    u8 seq_step{};
    u8 config1{}, config2{}, config3{};
    u8 clock_conv{}, sync_period{}, sync_offset{}, timeout{};
    u8 bus_id{};
    u8 command{};
    u32 tcount{}, tcounter{};

    u8 fifo[16]{};
    u32 fifo_pos{};

    phase cur_phase{phase::bus_free};
    device *sel_target{};
    u8 cdb[12]{};
    u32 cdb_len{};
    std::vector<u8> data_in{};
    std::vector<u8> data_out{};
    u32 data_pos{};
    u8 scsi_status{};
    bool drq{};

    // The selection timeout is a real elapsed time, not an instant answer: the Mac times its own
    // probe loop against it.
    i64 sel_timer{};

    void fifo_clear() { fifo_pos = 0; }
    void fifo_push(u8 v) { if (fifo_pos < sizeof(fifo)) fifo[fifo_pos++] = v; }
    u8 fifo_pop();
    void set_irq(u8 flags);
    void clear_irq();
    void do_command(u8 cmd);
    void start_select(bool with_atn);
    void push_command_byte(u8 v);
    void run_command_phase();
    void step_phase();
    void finish_data_out();
    void set_phase(phase p);
};
} // namespace SCSI
