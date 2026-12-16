#include <cstdio>
#include <filesystem>
#include <string>

#include "tests.h"

// The qcow2 library's tests, one suite per run:
//   fault-io      the fault-injecting in-memory file on its own
//   unit          images this test builds, their reads, refusals, read errors and checks
//   oracle DIR    images qemu-img and qemu-io make in DIR, read and checked against qemu's own
//   hostile DIR   mutated images: refused cleanly or read, never out of bounds
//   write         writes and snapshot changes against a model, power losses during them, and new images
//   write-oracle DIR  images qemu made, written here, then checked, compared and written by qemu; new
//                 images made here against qemu-img create's
//   frontend DIR  a machine's disk as the frontend attaches and makes one: read, written,
//                 flushed, locked against other openers, read only when marked corrupt; new ones made
//                 under a temporary name; the NVRAM file beside one written in place
//   chd DIR       Xbox discs in CHDs made in DIR, read back byte for byte (also part of frontend)
//   bench DIR     write and read rates on a file in DIR (not a ctest)
// The -long modes run the exhaustive versions.
int main(int argc, char **argv) {
    const std::string mode = argc > 1 ? argv[1] : "";
    const std::string work = argc > 2 ? argv[2] : (std::filesystem::temp_directory_path() / "emusyne-qcow2-tests").string();
    if (mode == "fault-io") return qcow2_test::run_fault_io();
    if (mode == "unit") return qcow2_test::run_unit();
    if (mode == "oracle") return qcow2_test::run_oracle(work, false);
    if (mode == "oracle-long") return qcow2_test::run_oracle(work, true);
    if (mode == "hostile") return qcow2_test::run_hostile(work, false);
    if (mode == "hostile-long") return qcow2_test::run_hostile(work, true);
    if (mode == "write") return qcow2_test::run_write(false);
    if (mode == "write-long") return qcow2_test::run_write(true);
    if (mode == "write-oracle") return qcow2_test::run_write_oracle(work, false);
    if (mode == "write-oracle-long") return qcow2_test::run_write_oracle(work, true);
    if (mode == "frontend") return qcow2_test::run_frontend(work, false);
    if (mode == "frontend-long") return qcow2_test::run_frontend(work, true);
    if (mode == "chd") return qcow2_test::run_chd(work);
    if (mode == "bench") return qcow2_test::run_bench(work);
    std::fprintf(stderr, "usage: %s fault-io | unit | write[-long] | oracle[-long] DIR | hostile[-long] DIR | write-oracle[-long] DIR | frontend[-long] DIR | chd DIR | bench DIR\n", argv[0]);
    return 2;
}
