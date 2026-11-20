import collections
from pathlib import Path
import unittest
from unittest.mock import patch

import el1_cfg_coverage as coverage
import x86_jit_profile as jit


class CoverageTest(unittest.TestCase):
    def record(self, topology=2, source=b'\x90\x01\xc0'):
        return jit.Record(1, 0, 0, 'block', 0x8000, 0x8100, 0x100, 0,
            2, 0x12, 0x1b, 0, 0, 0, 0, guest_code=source, cfg_blocks=topology,
            cells={0: jit.Cell(0x100, 0x90, 0, 0, 1),
                   1: jit.Cell(0x110, 1, 0, 0xc0, 2)})

    def audit(self, record, body_hits=1, wanted=None):
        selection = dict(selected_percent_all_el1=31, selected=[dict(
            guest_eip='00000110', mode=0x1b, percent_all_el1=31,
            instructions=wanted or {'00000110': '01c0'})])
        captures = ([record], collections.Counter({1: 7}),
                    {1: collections.Counter({0x110: body_hits})}, 100)
        with patch.object(coverage, 'capture', return_value=captures):
            return coverage.audit(Path('/capture'), selection)['all_selected_join_sampled_cfg']

    def test_curve_pools_variants_and_keeps_denominators(self):
        a, b, linear, unknown = (self.record(n) for n in (3, 3, 1, None))
        b.sequence, b.fp_variant = 2, 3
        linear.sequence, unknown.sequence = 3, 4
        hits = collections.Counter({1: 20, 2: 10, 3: 25, 4: 5})
        with patch.object(coverage, 'capture', return_value=([a, b, linear, unknown], hits, {}, 100)):
            result = coverage.coverage_curve(Path('/capture'))
        self.assertEqual(result['logical_graph_count'], 1)
        self.assertEqual(result['graph_samples'], 30)
        self.assertEqual(result['linear_samples'], 25)
        self.assertEqual(result['unknown_topology_samples'], 5)
        self.assertEqual(result['other_el1_samples'], 40)
        self.assertEqual(result['curve'], [dict(graphs=1, percent_all_el1=30,
            percent_native_owners=50, sampled_artifacts=2, sampled_artifact_body_bytes=512)])

    def test_curve_handles_no_sampled_graphs(self):
        linear = self.record(1)
        with patch.object(coverage, 'capture', return_value=([linear], collections.Counter({1: 3}), {}, 100)):
            result = coverage.coverage_curve(Path('/capture'))
        self.assertEqual(result['curve'], [])
        self.assertEqual(result['linear_samples'], 3)

    def test_graph_holes_follow_cells(self):
        self.assertEqual(coverage.instruction_bytes(self.record()), {0x100: '90', 0x110: '01c0'})
        self.assertTrue(self.audit(self.record()))

    def test_entry_match_is_not_body_match(self):
        self.assertFalse(self.audit(self.record(source=b'\x90\x01\xc1')))
        self.assertFalse(self.audit(self.record(), wanted={'00000110': '01c0', '00000112': '90'}))
        record = self.record()
        record.mode = 3
        self.assertFalse(self.audit(record))

    def test_linear_unknown_and_unsampled_do_not_qualify(self):
        for topology in (None, 0, 1):
            self.assertFalse(self.audit(self.record(topology)))
        self.assertFalse(self.audit(self.record(), body_hits=0))


    def test_connections_require_actual_internal_edges(self):
        r = self.record()
        graph = dict(blocks=2, cells={0: dict(pc=0x100, bb=0, length=1),
            1: dict(pc=0x110, bb=1, length=2)},
            bbs={0: dict(first=0, count=1), 1: dict(first=1, count=1)},
            edges=[dict(bb=0, pc=0x110, target=1, stop=0, checkpoint=True)])
        wanted = [dict(source='00000100', target='00000110', kind='jump')]
        self.assertTrue(coverage.internal_connections(r, graph, wanted)[0]['checkpoint'])
        graph['edges'][0]['target'] = 0xffffffff
        self.assertIsNone(coverage.internal_connections(r, graph, wanted))
        graph['edges'][0]['target'] = 1
        graph['edges'][0]['stop'] = 1
        self.assertIsNone(coverage.internal_connections(r, graph, wanted))

    def test_backward_connection_requires_checkpoint(self):
        r = self.record()
        graph = dict(blocks=2, cells={0: dict(pc=0x100, bb=0, length=1),
            1: dict(pc=0x110, bb=1, length=2)},
            bbs={0: dict(first=0, count=1), 1: dict(first=1, count=1)},
            edges=[dict(bb=1, pc=0x100, target=0, stop=0, checkpoint=False)])
        wanted = [dict(source='00000110', target='00000100', kind='jump')]
        self.assertIsNone(coverage.internal_connections(r, graph, wanted))
        graph['edges'][0]['checkpoint'] = True
        self.assertTrue(coverage.internal_connections(r, graph, wanted))

    def test_private_driver_call_argument_is_not_an_instruction(self):
        from unittest.mock import Mock
        decoder = Mock()
        self.assertIsNone(coverage.decode_neighbor_cell(decoder, 0x100, '0fff90'))
        self.assertIsNone(coverage.decode_neighbor_cell(decoder, 0x100, '0fffc3'))
        decoder.disasm.assert_not_called()
        decoder.disasm.return_value = []
        with self.assertRaisesRegex(ValueError, 'Incomplete instruction'):
            coverage.decode_neighbor_cell(decoder, 0x100, '0f')

    def test_compiled_log_stops_before_construction(self):
        import tempfile
        log = '''[x86-cfg-native] phase=compiled entry=00000100 phys=00000100 hash=0000000000000012 nodes=2 blocks=2 bytes=100 fp=0 slots=00 dual=0
[x86-cfg-cell] n=0 pc=00000100 bb=0 op=90/00 modrm=00 len=1
[x86-cfg-cell] n=1 pc=00000110 bb=1 op=01/00 modrm=c0 len=2
[x86-cfg-bb] bb=0 first=0 count=1 cycles=1 terminal=2
[x86-cfg-edge] bb=0 pc=00000110 target=1 stop=0 check=1
[x86-cfg-bb] bb=1 first=1 count=1 cycles=1 terminal=3
[x86-cfg-construct] entry=00000200 nodes=1 blocks=1 reason=native-coverage
[x86-cfg-cell] n=0 pc=00000200 bb=0 op=90/00 modrm=00 len=1
'''
        with tempfile.TemporaryDirectory() as root:
            path = Path(root) / 'console.log'
            path.write_text(log)
            graphs = coverage.load_cfg_log(path)
        self.assertEqual(len(graphs), 1)
        graph = graphs[(0x100, 0x12, 0, 0x100)]
        self.assertEqual(graph['cells'][0]['pc'], 0x100)
        self.assertEqual(len(graph['edges']), 1)


if __name__ == '__main__':
    unittest.main()
