#include <cinttypes>
#include <cstdio>
#include <set>

#include "fault_file.h"
#include "support.h"
#include "tests.h"

namespace qcow2_test {

namespace {

std::vector<u8> bytes_of(u64 count, u8 value) {
    return std::vector<u8>(count, value);
}

void basics() {
    std::shared_ptr<fault_state> st;
    auto f = make_fault_file(bytes_of(1000, 0x11), &st);
    check(f->size() == 1000 && st->durable.size() == 1000 && st->pending.empty(), "fault: initial contents durable");
    std::vector<u8> out(10);
    check(f->read_at(990, out) && out[9] == 0x11, "fault: read to the end");
    check(!f->read_at(991, out) && st->out_of_bounds_reads == 1, "fault: read past the end fails and is counted");
    check(f->read_at(1000, std::span<u8>()) && st->out_of_bounds_reads == 1, "fault: empty read at the end");
    check(f->write_at(1500, bytes_of(4, 0x22)) && f->size() == 1504, "fault: write past the end grows the file");
    check(f->read_at(1000, std::span(out.data(), 10)) && out[0] == 0 && out[9] == 0, "fault: the gap reads zeros");
    check(st->pending.size() == 1 && st->durable.size() == 1000, "fault: an unflushed write is pending");
    check(f->set_size(1200) && f->size() == 1200 && st->pending.size() == 2, "fault: set_size shrinks, pending");
    check(f->punch_hole(0, 600) && f->read_at(0, out) && out[0] == 0 && st->current[600] == 0x11,
          "fault: a punched range reads zeros");
    check(f->flush() && st->pending.empty() && st->durable == st->current && st->epoch == 1, "fault: flush makes durable");
    check(st->history.size() == 4 && st->history[0].kind == OK_write && st->history[1].kind == OK_set_size &&
              st->history[2].kind == OK_punch && st->history[3].kind == OK_flush,
          "fault: history records every operation");
    u64 serial = 0;
    bool ordered = true;
    for (const op_record &r : st->history) {
        ordered = ordered && r.serial > serial;
        serial = r.serial;
    }
    check(ordered && st->history.back().kind == OK_flush, "fault: history in order, ending with the flush");
    check(st->power_loss(1) == st->durable && st->power_loss(99, 1.0) == st->durable, "fault: nothing pending, nothing lost");
}

void write_faults() {
    std::shared_ptr<fault_state> st;
    auto f = make_fault_file(bytes_of(4096, 0), &st);
    st->fail_write = 2;
    check(f->write_at(0, bytes_of(10, 1)), "fault: first write");
    check(!f->write_at(100, bytes_of(10, 2)) && st->current[100] == 0, "fault: the Nth write fails, changing nothing");
    check(f->write_at(200, bytes_of(10, 3)) && st->current[200] == 3, "fault: later writes go on");
    check(st->history[1].failed && st->history[1].bytes == 0 && st->pending.size() == 2,
          "fault: the failed write is recorded, not pending");

    auto g = make_fault_file(bytes_of(4096, 0), &st);
    st->short_write = 1;
    st->short_bytes = 700;
    check(!g->write_at(300, bytes_of(1024, 9)), "fault: a short write reports failure");
    check(st->current[300] == 9 && st->current[999] == 9 && st->current[1000] == 0, "fault: a short write's prefix lands");
    check(st->pending.size() == 1 && st->pending[0].bytes == 700, "fault: the prefix is pending");
    const std::vector<u8> all = st->power_loss(7, 1.0);
    check(all[999] == 9 && all[1000] == 0 && all[1023] == 0, "fault: a torn sector keeps its old tail");

    auto h = make_fault_file(bytes_of(4096, 0), &st);
    st->fail_write = 1;
    st->die_on_fault = true;
    check(!h->write_at(0, bytes_of(1, 1)) && st->dead, "fault: a fault can kill the device");
    check(!h->write_at(0, bytes_of(1, 1)) && !h->flush() && !h->set_size(10), "fault: a dead device writes nothing");

    auto r = make_fault_file(bytes_of(4096, 5), &st);
    st->fail_read = 2;
    std::vector<u8> out(16);
    check(r->read_at(0, out) && !r->read_at(0, out) && r->read_at(0, out), "fault: the Nth read fails once");
    st->fail_read = 4;
    st->fail_reads_from = true;
    check(!r->read_at(0, out) && !r->read_at(0, out), "fault: reads fail from the Nth on");

    auto fl = make_fault_file(bytes_of(4096, 0), &st);
    st->fail_flush = 1;
    check(fl->write_at(0, bytes_of(512, 4)) && !fl->flush(), "fault: the Nth flush fails");
    check(st->durable[0] == 0 && st->pending.size() == 1 && st->epoch == 0, "fault: a failed flush keeps nothing");
    check(fl->flush() && st->durable[0] == 4, "fault: the next flush completes");
}

void power_loss() {
    std::shared_ptr<fault_state> st;
    auto f = make_fault_file(bytes_of(8 * 512, 0xd0), &st);
    check(f->write_at(0, bytes_of(512, 0xa0)) && f->flush(), "fault: flushed write");
    // Three pending writes: sectors 1-3; sector 2 again; and 100 bytes across the 4/5 boundary.
    check(f->write_at(512, bytes_of(3 * 512, 0xa1)), "fault: pending write 1");
    check(f->write_at(1024, bytes_of(512, 0xa2)), "fault: pending write 2");
    check(f->write_at(5 * 512 - 50, bytes_of(100, 0xa3)), "fault: pending write 3");
    check(f->set_size(9 * 512), "fault: pending growth");
    std::set<u8> sector1;
    std::set<u8> sector2;
    std::set<u64> sizes;
    std::set<std::pair<u8, u8>> boundary;
    bool flushed_kept = true;
    bool valid = true;
    for (u64 seed = 0; seed < 4000; ++seed) {
        const std::vector<u8> after = st->power_loss(seed);
        flushed_kept = flushed_kept && after[0] == 0xa0 && after[511] == 0xa0;
        sector1.insert(after[512]);
        sector2.insert(after[1024]);
        sizes.insert(after.size());
        boundary.insert({after[5 * 512 - 1], after[5 * 512]});
        for (u64 sector = 0; sector < after.size() / 512; ++sector) {
            for (u64 n = 1; n < 512; ++n) {
                const u64 at = sector * 512 + n;
                const bool piece_edge = at == 5 * 512 - 50 || at == 5 * 512 + 50;
                valid = valid && (after[at] == after[at - 1] || piece_edge);
            }
        }
        if (seed < 20) valid = valid && st->power_loss(seed) == after;
    }
    check(flushed_kept, "power loss: flushed data always survives");
    check(valid, "power loss: whole sectors from one write, the same seed the same contents");
    check(sector1 == std::set<u8>{0xd0, 0xa1}, "power loss: a pending sector is old or new");
    check(sector2 == std::set<u8>{0xd0, 0xa1, 0xa2}, "power loss: an overwritten sector can end as any version");
    check(sizes == std::set<u64>{8 * 512, 9 * 512}, "power loss: pending growth may or may not survive");
    check(boundary.count({0xa3, 0xa3}) && boundary.count({0xa3, 0xd0}) && boundary.count({0xd0, 0xa3}) &&
              boundary.count({0xd0, 0xd0}),
          "power loss: a write across a sector boundary splits at it");
    check(st->power_loss(5, 0.0) == st->durable, "power loss: keeping nothing is the durable file");
    check(st->power_loss_all() == st->current && st->power_loss_none() == st->durable, "power loss: all or none");
    // Two writes to parts of one sector: it ends as one of its versions, never as the second write
    // without the first.
    std::shared_ptr<fault_state> part;
    auto g = make_fault_file(bytes_of(1024, 0x10), &part);
    check(g->write_at(10, bytes_of(10, 0x20)) && g->write_at(100, bytes_of(10, 0x30)), "power loss: two part-sector writes");
    std::set<std::pair<u8, u8>> seen;
    for (u64 seed = 0; seed < 500; ++seed) {
        const std::vector<u8> after = part->power_loss(seed);
        seen.insert({after[10], after[100]});
    }
    check(seen == std::set<std::pair<u8, u8>>{{0x10, 0x10}, {0x20, 0x10}, {0x20, 0x30}},
          "power loss: a sector written in parts ends as one of its versions");
    // Barriers: what came before one reaches the file ahead of what came after, none of it durable.
    std::shared_ptr<fault_state> ordered;
    auto b = make_fault_file(bytes_of(4 * 512, 0), &ordered);
    check(b->write_at(0, bytes_of(512, 0x0a)) && b->barrier() && b->write_at(512, bytes_of(512, 0x0b)) && b->barrier() &&
              b->write_at(1024, bytes_of(512, 0x0c)),
          "barrier: three writes between two barriers");
    check(ordered->durable == bytes_of(4 * 512, 0) && ordered->pending.size() == 3 && ordered->barriers == 2,
          "barrier: nothing is durable");
    std::set<std::vector<u8>> prefixes;
    for (u64 seed = 0; seed < 2000; ++seed) {
        const std::vector<u8> after = ordered->power_loss(seed);
        prefixes.insert({after[0], after[512], after[1024]});
    }
    check(prefixes == std::set<std::vector<u8>>{{0, 0, 0}, {0x0a, 0, 0}, {0x0a, 0x0b, 0}, {0x0a, 0x0b, 0x0c}},
          "barrier: a power loss keeps the writes up to some point of their order");
    check(b->flush() && ordered->durable == ordered->current && !ordered->barriers && ordered->pending.empty(),
          "barrier: a flush makes them durable");
    std::shared_ptr<fault_state> counted;
    auto c = make_fault_file(bytes_of(512, 0), &counted);
    counted->fail_flush = 2;
    check(c->barrier() && !c->flush() && counted->barriers == 1 && c->barrier() && counted->barriers == 2,
          "barrier: barriers and flushes count together toward an injected failure");
    const std::vector<u8> crashed = st->power_loss(3);
    st->restart(crashed);
    check(st->current == crashed && st->durable == crashed && st->pending.empty(), "power loss: restart from the result");
}

} // namespace

int run_fault_io() {
    basics();
    write_faults();
    power_loss();
    std::printf("qcow2 fault-io checks=%" PRIu64 " failures=%" PRIu64 "\n", totals.checks,
                totals.failures);
    return totals.failures ? 1 : 0;
}

} // namespace qcow2_test
