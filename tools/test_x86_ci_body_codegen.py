import unittest
from tools.x86_ci_body_codegen import (CI_HANDLERS, CI_ENTRIES, method, symbol_addresses,
                                      inspect_disassembly, inspect_terminal_contract)


PREFIX = '__ZN3X864coreILNS_8variantsE7EE'
HANDLER = PREFIX + '15cached_dispatchIXdummyEEv'
BODY = PREFIX + '9ins_in_dxEPS2_'
SERVICE = PREFIX + '6io_r32Ej'


class CodegenTests(unittest.TestCase):
    def test_method_uses_encoded_length(self):
        self.assertEqual(method(HANDLER, 7), 'cached_dispatch')
        self.assertEqual(method(BODY, 7), 'ins_in_dx')
        self.assertIsNone(method(BODY, 6))

    def test_stub_is_not_misclassified_as_write(self):
        symbols = symbol_addresses(f'00000100 T {HANDLER}\n', f'0x00002000 44 {BODY}\n')
        text = f'00000100 <{HANDLER}>:\n100: 940007c0 bl 0x2000 <_write+0x2000>\n'
        row = inspect_disassembly(text, symbols, 7)[HANDLER]
        self.assertEqual(row['body_calls'][0]['method'], 'ins_in_dx')

    def test_direct_tail_call_is_also_rejected(self):
        symbols = symbol_addresses(f'00002000 T {BODY}\n', '')
        text = f'00000100 <{HANDLER}>:\n100: 140007c0 b 0x2000\n'
        self.assertEqual(len(inspect_disassembly(text, symbols, 7)[HANDLER]['body_calls']), 1)

    def test_service_and_next_cell_dispatch_are_not_instruction_body(self):
        symbols = symbol_addresses(f'00002000 T {SERVICE}\n', '')
        text = (f'00000100 <{HANDLER}>:\n100: 940007c0 bl 0x2000\n'
                '104: d63f0100 blr x8\n108: d61f0000 br x0\n')
        row = inspect_disassembly(text, symbols, 7)[HANDLER]
        self.assertEqual(row['body_calls'], [])
        self.assertEqual(row['indirect_calls'], 1)
        self.assertEqual(row['instructions'], 3)

    def test_every_direct_family_is_inspected(self):
        for family in CI_HANDLERS:
            with self.subTest(family=family):
                handler = PREFIX + str(len(family)) + family + 'IdummyEEv'
                symbols = symbol_addresses(f'00002000 T {BODY}\n', '')
                text = f'00000100 <{handler}>:\n  100: 940007c0 bl 0x2000\n'
                row = inspect_disassembly(text, symbols, 7)[handler]
                self.assertEqual(len(row['body_calls']), 1)
                self.assertEqual(row['instructions'], 1)

    def test_cold_and_diagnostic_entries_cannot_wrap_ordinary_cells(self):
        for name in ('execute_decoded_cell_once', 'step', 'step_unchecked',
                     'step_unchecked_impl', 'run_virtual_block', 'run_cached_chain',
                     'run_cached_ci'):
            for branch in ('b', 'bl'):
                with self.subTest(entry=name, branch=branch):
                    entry = PREFIX + str(len(name)) + name + 'IdummyEEv'
                    symbols = symbol_addresses('', f'0x00002000 44 {entry}\n')
                    text = f'00000100 <{HANDLER}>:\n100: 140007c0 {branch} 0x2000\n'
                    row = inspect_disassembly(text, symbols, 7)[HANDLER]
                    self.assertEqual(row['body_calls'][0]['method'], name)

    def test_shared_direct_semantics_must_be_inlined(self):
        handler = PREFIX + '13cached_systemIdummyEEv'
        for name in ('cpuid_impl', 'div286_impl', 'div386_32_impl', 'far_transfer',
                     'far_transfer_body', 'pm_ret_far', 'pm_ret_far_body',
                     'ret_far_body', 'iret_body', 'esc_387_body', 'fpu_env_store',
                     'fpu_env_load', 'fpu_bcd_load', 'fpu_bcd_store', 'sse_body', 'mmx_body'):
            with self.subTest(body=name):
                body = PREFIX + str(len(name)) + name + 'IdummyEEv'
                symbols = symbol_addresses('', f'0x00002000 44 {body}\n')
                text = f'00000100 <{handler}>:\n100: 140007c0 b 0x2000\n'
                row = inspect_disassembly(text, symbols, 7)[handler]
                self.assertEqual(row['body_calls'][0]['method'], name)

    def test_common_entries_cannot_run_instruction_or_interrupt_prologues(self):
        for family in CI_ENTRIES:
            handler = PREFIX + str(len(family)) + family + 'IdummyEEv'
            for name in ('begin_instruction', 'service_pending_interrupt',
                         'prepare_cached_ci_entry', 'debugger_step_unchecked'):
                for branch in ('b', 'bl'):
                    with self.subTest(entry=family, forbidden=name, branch=branch):
                        target = PREFIX + str(len(name)) + name + 'IdummyEEv'
                        symbols = symbol_addresses(f'00002000 T {target}\n', '')
                        text = f'00000100 <{handler}>:\n100: 940007c0 {branch} 0x2000\n'
                        row = inspect_disassembly(text, symbols, 7, CI_ENTRIES)[handler]
                        self.assertEqual(row['body_calls'][0]['method'], name)

    @staticmethod
    def terminal_text(extra=''):
        return ('fc: f9000288 str x8, [x20]\n'
                '100: eb09011f cmp x8, x9\n104: 540000e2 b.hs 0x140\n'
                '108: f94b6a88 ldr x8, [x20, #0x16d0]\n'
                '10c: b9402e89 ldr w9, [x20, #0x2c]\n'
                '110: 8b090d08 add x8, x8, x9, lsl #3\n' + extra +
                '114: f8bfc115 ldapr x21, [x8]\n'
                '118: f85f82a0 ldur x0, [x21, #-0x8]\n'
                '11c: d61f0000 br x0\n140: d65f03c0 ret\n')

    def test_hot_entry_cannot_repeat_cold_setup(self):
        for guard in (0, 1):
            for region in (0, 1):
                handler = PREFIX + f'25cached_block_prefix_entryILb0ELb{guard}ELb{region}ELb0ELb0EEv'
                for name in ('note_cached_block_entry', 'note_cached_fetch_page_miss',
                             'native_note_entry', 'native_resident_relinquish',
                             'qualify_ci_hot_policy', 'cached_native_ci_entry',
                             'begin_ci_clock', 'end_ci_clock'):
                    target = PREFIX + str(len(name)) + name + 'Ev'
                    symbols = symbol_addresses(f'00002000 T {target}\n', '')
                    text = f'00000100 <{handler}>:\n100: 940007c0 bl 0x2000\n'
                    row = inspect_disassembly(text, symbols, 7, CI_ENTRIES)[handler]
                    self.assertEqual(row['body_calls'][0]['method'], name)

    def test_tracked_entry_keeps_native_warmup(self):
        handler = PREFIX + '25cached_block_prefix_entryILb0ELb1ELb0ELb0ELb1EEv'
        target = PREFIX + '17native_note_entryEv'
        symbols = symbol_addresses(f'00002000 T {target}\n', '')
        text = f'00000100 <{handler}>:\n100: 940007c0 bl 0x2000\n'
        row = inspect_disassembly(text, symbols, 7, CI_ENTRIES)[handler]
        self.assertEqual(row['body_calls'], [])

    def test_terminal_is_direct_after_deadline(self):
        row = inspect_terminal_contract(self.terminal_text())
        self.assertTrue(row['passed'])

    def test_terminal_rejects_duplicate_accounting_store(self):
        one = self.terminal_text()
        self.assertTrue(inspect_terminal_contract(one)['passed'])
        two = 'f4: f9000289 str x9, [x20]\n' + one
        row = inspect_terminal_contract(two)
        self.assertFalse(row['passed'])
        self.assertEqual(row['accounting_stores'], 2)

    def test_terminal_rejects_missing_accounting_store(self):
        zero = self.terminal_text().replace('fc: f9000288 str x8, [x20]\n', '')
        row = inspect_terminal_contract(zero)
        self.assertFalse(row['passed'])
        self.assertEqual(row['accounting_stores'], 0)
        self.assertEqual(row['post_deadline_instructions'], 6)

    def test_terminal_rejects_intermediate_work(self):
        for extra in ('112: 94000000 bl 0x200\n', '112: f9000120 str x0, [x9]\n',
                      '112: b4000100 cbz x0, 0x140\n', '112: 910003ff add sp, sp, #0x10\n',
                      '112: f940004c ldr x12, [x2]\n',
                      '112: eb0d019f cmp x12, x13\n113: 540000e2 b.hs 0x140\n'):
            with self.subTest(extra=extra):
                self.assertFalse(inspect_terminal_contract(self.terminal_text(extra))['passed'])

    def test_terminal_requires_acquired_pointer_prefix_and_same_branch(self):
        for old, new in (('#-0x8', '#-0x10'), ('br x0', 'br x1'),
                         ('ldapr x21', 'ldr x21'), ('[x21, #-0x8]', '[x22, #-0x8]'),
                         ('add x8, x8, x9', 'add x8, x8, x10'),
                         ('add x8, x8, x9', 'add x8, x10, x9'),
                         ('[x8]', '[x10]'), ('lsl #3', 'lsl #2'),
                         ('w9, [x20', 'w9, [x22')):
            with self.subTest(change=(old,new)):
                self.assertFalse(inspect_terminal_contract(self.terminal_text().replace(old,new))['passed'])


if __name__ == '__main__':
    unittest.main()
