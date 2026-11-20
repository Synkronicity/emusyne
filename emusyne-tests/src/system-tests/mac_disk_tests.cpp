#include <cstdio>
#include <cstring>
#include <vector>

#include "mac_disk_tests.h"
#include "system/mac/mac_bus.h"
#include "helpers/buf.h"

// Register addresses for APPLE_IWM::IWM<mac,...>::access(): reg = (addr>>9)&15, so addr = reg<<9
// selects register `reg` regardless of base offset (do_write/do_read only ever look at those
// bits). See apple_iwm.h access()'s reg 0-15 table.
static constexpr u32 IWM_REG_ENABLE_1 = 9u << 9;
static constexpr u32 IWM_REG_Q6_1     = 13u << 9;
static constexpr u32 IWM_REG_Q7_0     = 14u << 9;
static constexpr u32 IWM_REG_Q7_1     = 15u << 9;

bool test_mac_disk_write()
{
    bool all_ok = true;
    auto check = [&](bool cond, const char *what) {
        if (!cond) { printf("\nFAIL: %s", what); all_ok = false; }
    };

    mac::core c(mac::mac512k);
    c.describe_io(); // registers keyboard/mouse/audio/floppy_store etc. (real startup sequence)

    // Seed a synthetic 400K plain disk image (arbitrary content -- the raw-bitstream write path
    // doesn't interpret sector contents at all, so real Mac filesystem data isn't needed to
    // exercise it) and insert it exactly the way a real host does: through the registered
    // disc_drive.insert_disc callback (mac::macJ_IO_insert_disk), which is also what populates
    // floppy_store/floppy_init_snapshot.
    static constexpr size_t DISK_SIZE = 400 * 1024;
    std::vector<u8> disk_image(DISK_SIZE, 0x55);
    multi_file_set mfs;
    mfs.add_from_buf("synthetic.img", "", disk_image.data(), disk_image.size());
    // core::disc_drive (a cvec_ptr member) is never bound via .make() in describe_io() -- find the
    // disc-drive PIO by kind instead of relying on it.
    physical_io_device *disc_pio = nullptr;
    for (auto &pio : c.IOs) if (pio.kind == HID_DISC_DRIVE) { disc_pio = &pio; break; }
    check(disc_pio != nullptr, "disc drive PIO found in IOs");
    if (!disc_pio) return false;
    check(disc_pio->disc_drive.insert_disc != nullptr, "disc_drive.insert_disc callback registered");
    disc_pio->disc_drive.insert_disc(&c, *disc_pio, mfs);
    bool loaded = c.iwm.drive[0].disc != nullptr;
    check(loaded, "disk image loaded");
    if (!loaded) return false;

    auto &drive = c.iwm.drive[0];
    drive.motor_on = true;          // bypass write_motor_on()'s flux-timing setup -- not needed,
                                     // writes don't use the read clock at all (see write_active)
    drive.head.track_num = 10;      // arbitrary in-range track
    auto &track = drive.disc->disc.tracks[10];
    u32 num_bits = track.encoded_data.num_bits;
    check(num_bits > 0, "track has encoded bits after load");

    u64 start_pos = 500; // arbitrary starting bit position, away from 0 to also exercise wraparound math
    drive.track_pos = start_pos;

    // Snapshot the track's bits OUTSIDE the region we're about to write, to confirm the write
    // doesn't touch anything beyond the intended range.
    std::vector<u8> before(track.encoded_data.data.begin(), track.encoded_data.data.end());

    static constexpr u8 test_bytes[] = {0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0xFF, 0x3C};
    static constexpr u32 n_bytes = sizeof(test_bytes);

    check(!drive.write_active, "write_active false before entering write mode");

    c.iwm.do_write(IWM_REG_ENABLE_1, 0xFFFF, 0);       // ENABLE=1 (q67e=0b001, no data yet)
    c.iwm.do_write(IWM_REG_Q6_1, 0xFFFF, 0);           // Q6=1    (q67e=0b101, no data yet)
    // The Q7=1 access is ALSO the first data-carrying write: q67e becomes 0b111 the instant this
    // access() call sets Q7, so do_write's case 0b111 fires within this same call using `val`.
    c.iwm.do_write(IWM_REG_Q7_1, 0xFFFF, test_bytes[0]);
    check(drive.write_active, "write_active true during write burst");

    for (u32 i = 1; i < n_bytes; i++)
        c.iwm.do_write(IWM_REG_Q7_1, 0xFFFF, test_bytes[i]); // reg unchanged (still Q7=1), carries byte i

    c.iwm.do_write(IWM_REG_Q7_0, 0xFFFF, 0);            // leave write mode
    check(!drive.write_active, "write_active false after leaving write mode");
    check(drive.disc->dirty, "disc marked dirty after a write");

    u64 expected_pos = (start_pos + 8ull * n_bytes) % num_bits;
    check(drive.track_pos == expected_pos, "track_pos advanced by exactly 8 bits per byte, with wraparound");

    // Verify every written bit, MSB-first per byte, matches what was sent.
    bool bits_ok = true;
    u64 pos = start_pos;
    for (u32 i = 0; i < n_bytes && bits_ok; i++) {
        for (i32 bit = 7; bit >= 0; bit--) {
            u8 expected = (test_bytes[i] >> bit) & 1;
            u8 actual = track.encoded_data.data[pos];
            if (actual != expected) {
                printf("\nFAIL: bit mismatch at track_pos=%llu (byte %u bit %d): expected %u got %u",
                       (unsigned long long)pos, i, bit, expected, actual);
                bits_ok = false;
                break;
            }
            pos = (pos + 1) % num_bits;
        }
    }
    check(bits_ok, "all written bits match the source bytes, MSB-first");

    // Confirm nothing outside [start_pos, start_pos + 8*n_bytes) was touched.
    bool untouched_ok = true;
    for (u32 i = 0; i < num_bits; i++) {
        bool in_range;
        if (start_pos + 8ull * n_bytes <= num_bits)
            in_range = (i >= start_pos && i < start_pos + 8ull * n_bytes);
        else
            in_range = (i >= start_pos) || (i < (start_pos + 8ull * n_bytes) % num_bits);
        if (!in_range && track.encoded_data.data[i] != before[i]) {
            printf("\nFAIL: bit %u outside the written range changed (was %u, now %u)",
                   i, before[i], track.encoded_data.data[i]);
            untouched_ok = false;
            break;
        }
    }
    check(untouched_ok, "bits outside the written range are unchanged");

    // A second disc, never written, must NOT be marked dirty (dirty is per-DISC, not global).
    BUF b2(400 * 1024);
    memset(b2.ptr, 0xAA, b2.size);
    floppy::mac::DISC other_disc;
    other_disc.load("other.img", b2);
    check(!other_disc.dirty, "an untouched disc is not marked dirty");

    // snapshot_bits()/restore_bits() round-trip: confirm a full disc's bitstream can be captured
    // and restored exactly (this is the persistence mechanism's core operation).
    u64 total_bits = drive.disc->total_encoded_bits();
    check(total_bits > 0, "total_encoded_bits() is nonzero");
    std::vector<u8> snap(total_bits);
    drive.disc->snapshot_bits(snap.data());
    // Corrupt track 10's live bits, then restore from the snapshot and confirm it comes back.
    u8 saved_bit = track.encoded_data.data[start_pos];
    track.encoded_data.data[start_pos] = saved_bit ^ 1;
    drive.disc->restore_bits(snap.data());
    check(track.encoded_data.data[start_pos] == saved_bit,
          "restore_bits() after snapshot_bits() exactly reproduces prior content");

    // ---- End-to-end persistence wiring: mac_bus.h's apply_disk_binding()/sync_persistent_stores()
    // via the REAL public API (mirrors what macJ_IO_insert_disk + a headless/GUI host actually do),
    // not just the low-level DISC methods exercised above. Drive 0 only here (see the separate
    // 2nd-drive coverage below); floppy_store/floppy_init_snapshot/floppy_bound are per-drive arrays.
    {
        persistent_store &ps = c.floppy_store[0].get().nvram.store;
        check(ps.requested_size == drive.disc->total_encoded_bits(),
              "floppy_store[0].requested_size set at insert-disk time matches the disc's bitstream size");
        check(ps.init_data == c.floppy_init_snapshot[0].data() && ps.init_data_size == total_bits,
              "floppy_store[0].init_data points at the pristine snapshot taken at insert-disk time");

        // Simulate the host: allocate the store and seed it from init_data (mirrors headless's
        // ready_store()/the GUI's finish_setup_ps() for the "no save file yet" case).
        ps.data = malloc(ps.requested_size);
        memcpy(ps.data, ps.init_data, ps.init_data_size);
        ps.actual_size = ps.requested_size;
        ps.ready_to_use = true;

        check(!c.floppy_bound[0], "floppy_bound[0] false before the first apply_disk_binding()");
        c.apply_disk_binding();
        check(c.floppy_bound[0], "floppy_bound[0] true after apply_disk_binding() sees a ready store");

        // A second call must be a no-op (bound already) -- corrupt the store and confirm the live
        // disc does NOT get clobbered by a redundant restore.
        u8 live_bit_before = track.encoded_data.data[start_pos];
        static_cast<u8 *>(ps.data)[0] ^= 1;
        c.apply_disk_binding();
        check(track.encoded_data.data[start_pos] == live_bit_before,
              "apply_disk_binding() is a one-time bind, not re-applied on later calls");
        static_cast<u8 *>(ps.data)[0] ^= 1; // undo the corruption for the next check

        // Now do a REAL write (through the IWM again, at a different track/position) and confirm
        // sync_persistent_stores() reflects it into the store buffer, byte-for-byte against a
        // fresh snapshot -- this is the exact step a host calls just before flushing to a file.
        drive.head.track_num = 20;
        auto &track20 = drive.disc->disc.tracks[20];
        drive.track_pos = 100;
        c.iwm.do_write(IWM_REG_ENABLE_1, 0xFFFF, 0);
        c.iwm.do_write(IWM_REG_Q6_1, 0xFFFF, 0);
        c.iwm.do_write(IWM_REG_Q7_1, 0xFFFF, 0x77);
        c.iwm.do_write(IWM_REG_Q7_0, 0xFFFF, 0);

        c.sync_persistent_stores();
        std::vector<u8> post_write_snap(total_bits);
        drive.disc->snapshot_bits(post_write_snap.data());
        check(memcmp(ps.data, post_write_snap.data(), total_bits) == 0,
              "sync_persistent_stores() copies the live (post-write) bitstream into the store buffer");
        (void)track20;

        free(ps.data);
        ps.data = nullptr;
        ps.ready_to_use = false;
    }

    // ---- Second drive (macplus_1mb only -- mac_iwm_num_drives() gates it): each physical drive
    // must get its OWN independent persistent store, not share the first drive's.
    {
        mac::core c2(mac::macplus_1mb);
        c2.describe_io();
        check(c2.iwm.drive[1].connected, "macplus_1mb's 2nd drive is connected");

        physical_io_device *disc_pio1 = nullptr;
        u32 disc_pio_count = 0;
        for (auto &pio : c2.IOs) if (pio.kind == HID_DISC_DRIVE) { if (++disc_pio_count == 2) disc_pio1 = &pio; }
        check(disc_pio_count == 2, "macplus_1mb registers 2 disc-drive PIOs");
        check(disc_pio1 != nullptr, "2nd disc-drive PIO found");
        if (disc_pio1) {
            // drive[0].disc is never null -- the IWM ctor always points it at an unloaded
            // placeholder DISC (whose static_bitbuf members default num_bits to full CAPACITY, not
            // 0, so "0 bits" isn't a valid untouched-check either). Capture the pointer up front and
            // confirm it's the exact same object afterward, instead.
            auto *drive0_disc_before = c2.iwm.drive[0].disc;
            std::vector<u8> disk_image2(DISK_SIZE, 0xAA); // different fill than drive 0's, to distinguish
            multi_file_set mfs2;
            mfs2.add_from_buf("synthetic2.img", "", disk_image2.data(), disk_image2.size());
            disc_pio1->disc_drive.insert_disc(&c2, *disc_pio1, mfs2);
            check(c2.iwm.drive[1].disc != nullptr, "disk image loaded into drive 1");
            check(c2.iwm.drive[0].disc == drive0_disc_before,
                  "drive 0's disc object is untouched (same pointer) by inserting into drive 1");

            if (c2.iwm.drive[1].disc) {
                check(c2.floppy_store[1].get().nvram.store.requested_size ==
                          c2.iwm.drive[1].disc->total_encoded_bits(),
                      "floppy_store[1] sized from drive 1's disc, independent of drive 0's");
                check(c2.floppy_init_snapshot[0].empty(),
                      "floppy_init_snapshot[0] untouched -- inserting into drive 1 doesn't touch drive 0's state");
            }
        }
    }

    if (all_ok) printf("\nmac disk write test: ALL CHECKS PASSED");
    return all_ok;
}
