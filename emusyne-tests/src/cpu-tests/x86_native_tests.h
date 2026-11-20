#pragma once

// Return a process-compatible status so a reported regression also fails automated runs.
int test_x86_native();
// macOS and WHP: before entry, the heap, code pool, fault router and every window the suite maps.
bool prepare_x86_native_el1();
