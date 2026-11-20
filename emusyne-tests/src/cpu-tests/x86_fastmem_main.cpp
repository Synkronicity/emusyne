// The direct RAM window's equivalence suite on its own. Each case compares two bare cores and no
// generated code runs, so it is an ordinary process on every host.
#include "x86_fastmem_tests.h"

int main() { return test_x86_fastmem(); }
