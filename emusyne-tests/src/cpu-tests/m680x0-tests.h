#pragma once

void test_m680x0();
void test_m680x0_speed();
void test_m68010();
void test_m68020();
void test_m68040();
void test_m68040_mmu();

// Dumps `opcode,family_name,size` for every decodable opcode of the cpukind named by
// JOC_M68X_DUMP_OPCODE_MAP (68010/68020/68040) and exits -- feeds the corpus re-bucketing
// tool (group tests by instruction family, matching the 68000 corpus's own per-mnemonic file
// layout, instead of raw numeric opcode-space chunks). No-op (returns immediately) if unset.
void dump_opcode_family_map_if_requested();

// Corpus coverage audit for the cpukind named by JOC_M68X_COVERAGE_AUDIT (68010/68020/68040):
// reports every (family, EA-mode) combination jocasta's own decode table implements but that
// NO subtest in that generation's corpus actually exercises, plus any family with zero corpus
// subtests at all. Prints and exits. No-op (returns immediately) if unset.
void coverage_audit_if_requested();
