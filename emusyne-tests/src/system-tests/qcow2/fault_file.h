#pragma once
#include <memory>
#include <span>
#include <vector>

#include "helpers/int.h"
#include "helpers/qcow2/qcow2_io.h"

namespace qcow2_test {

enum op_kinds {
    OK_write,
    OK_set_size,
    OK_punch,
    OK_flush,
    OK_barrier,
};

// One operation on a fault_file, as recorded.
struct op_record {
    u64 serial{}; // the operation's number among all of the file's operations
    op_kinds kind{};
    u64 offset{}; // OK_set_size: the new size
    u64 bytes{}; // what reached the file: a short write's prefix, 0 for a failed one
    u64 requested{};
    u64 epoch{}; // flushes completed before it
    u64 order{}; // barriers completed since the last flush before it
    bool failed{};
};

// The state of an in-memory file, shared by its fault_file and the test that made it, so the test
// sees it after an image takes the file.
struct fault_state {
    std::vector<u8> durable; // the contents as of the last completed flush
    std::vector<u8> current; // what reads see
    std::vector<op_record> history; // every write, set_size, punch_hole and flush
    std::vector<op_record> pending; // the writes, sizes and punches since the last completed flush
    u64 barriers{}; // barriers completed since the last completed flush
    // Each pending write's (and punch's) sectors as they read just after it: a write to part of a
    // sector reaches the disk as the whole sector the file holds then, as a page cache writes it.
    std::vector<std::vector<std::pair<u64, std::vector<u8>>>> pending_sectors;
    u64 reads{};
    u64 writes{};
    u64 flushes{};
    u64 epoch{};
    u64 serial{};
    u64 out_of_bounds_reads{}; // reads that pass the end of the file

    // Faults, by 1-based count of that operation; 0 for none.
    u64 fail_write{}; // the write fails and changes nothing
    u64 short_write{}; // the write puts only its first short_bytes bytes, then fails
    u64 short_bytes{};
    u64 fail_read{};
    u64 fail_flush{}; // the flush or barrier (counted together) fails; nothing more becomes durable
    bool fail_reads_from{}; // fail_read and every read after it fail
    bool die_on_fault{}; // after an injected write or flush fault, every write and flush fails
    bool dead{};
    bool punch_zeroes{true}; // punched ranges read as zeros (else they keep their bytes)

    // The file's contents after a power loss now: everything flushed, then the pending operations
    // before a random barrier since (or none; half the time the last), in order, then a random subset
    // (each kept with probability keep) of the sectors of those after it up to the next barrier,
    // applied in a random order, so each sector ends as one of its versions. The same seed gives the
    // same contents.
    [[nodiscard]] std::vector<u8> power_loss(u64 seed, f64 keep = 0.5) const;
    // A power loss's contents with every pending piece applied in order (current) or none (durable).
    [[nodiscard]] std::vector<u8> power_loss_all() const { return current; }
    [[nodiscard]] std::vector<u8> power_loss_none() const { return durable; }
    // The contents become `bytes`, durable, with nothing pending (a restart after a power loss).
    void restart(std::vector<u8> bytes);
};

// A qcow2::file_io over a fault_state.
struct fault_file final : qcow2::file_io {
    explicit fault_file(std::shared_ptr<fault_state> shared) : state(std::move(shared)) {}
    bool read_at(u64 offset, std::span<u8> out) override;
    bool write_at(u64 offset, std::span<const u8> in) override;
    bool flush() override;
    bool barrier() override;
    [[nodiscard]] u64 size() const override { return state->current.size(); }
    bool set_size(u64 bytes) override;
    bool punch_hole(u64 offset, u64 bytes) override;
    std::shared_ptr<fault_state> state;

private:
    op_record &record(op_kinds kind, u64 offset, u64 requested);
    void apply_write(u64 offset, std::span<const u8> in);
    void injected_fault();
};

// A new fault_file holding bytes (durable), and its state.
std::unique_ptr<fault_file> make_fault_file(std::vector<u8> bytes, std::shared_ptr<fault_state> *state = nullptr);

} // namespace qcow2_test
