#pragma once
#include <string>

namespace qcow2_test {

int run_fault_io();
int run_unit();
int run_oracle(const std::string &work, bool long_run);
int run_hostile(const std::string &work, bool long_run);
int run_write(bool long_run);
int run_write_oracle(const std::string &work, bool long_run);
int run_bench(const std::string &work);
int run_frontend(const std::string &work, bool long_run);
// Part of run_frontend: Xbox discs in CHDs.
void chd_discs(const std::string &work);
int run_chd(const std::string &work);

} // namespace qcow2_test
