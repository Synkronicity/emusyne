#pragma once

// Direct verification of the Mac floppy raw-bitstream write path: drives the real IWM bus-register
// interface (the actual production code, not a reimplementation) to write a known byte pattern and
// confirms it lands bit-for-bit in the track's encoded_data, with correct track_pos wraparound and
// dirty/write_active bookkeeping. Returns true if all checks pass.
bool test_mac_disk_write();
