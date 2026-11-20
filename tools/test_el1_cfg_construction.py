from pathlib import Path
import tempfile
import shutil
import subprocess
import unittest

import el1_cfg_construction as construction


LOG = '''[x86-cfg-construct] entry=00001fff nodes=2 blocks=1 mode=1b reason=single-block
[x86-cfg-cell] n=0 pc=00001fff bb=0 op=8b/00 modrm=45 len=3
[x86-cfg-source] n=0 pc=00001fff bytes=8b4508 physical=00005fff,00009000,00009001
[x86-cfg-cell] n=1 pc=00002002 bb=0 op=0f/31 modrm=00 len=2
[x86-cfg-source] n=1 pc=00002002 bytes=0f31 physical=00009002,00009003
[x86-cfg-edge] bb=0 pc=00002004 target=4294967295 stop=4 check=1
'''


class ConstructionTest(unittest.TestCase):
    def load(self, text):
        with tempfile.TemporaryDirectory() as root:
            path = Path(root) / 'console.log'
            path.write_text(text)
            return construction.load_constructions(path)

    def target(self, mode=0x1b, data='0f31'):
        return dict(selected=[dict(guest_eip='00002002', mode=mode,
            code_hash='1234', instructions={'00002002': data})])

    def test_cross_page_source_and_enclosing_entry(self):
        records = self.load(LOG)
        self.assertEqual(records[0]['cells'][0]['physical'], [0x5fff, 0x9000, 0x9001])
        self.assertTrue(records[0]['source_complete'])
        result = construction.match_bodies(records, self.target())
        self.assertEqual(result['selected'][0]['source_matches'], [dict(
            construction=0, entry='00001fff', nodes=2, blocks=1, reason='single-block')])
        self.assertFalse(result['native_membership_proven'])

    def test_mode_and_complete_bytes_are_required(self):
        records = self.load(LOG)
        for target in (self.target(mode=3), self.target(data='0f32')):
            self.assertFalse(construction.match_bodies(records, target)['selected'][0]['source_matches'])
        records = self.load(LOG.replace(' mode=1b', ''))
        self.assertFalse(construction.match_bodies(records, self.target())['selected'][0]['source_matches'])

    def test_old_and_truncated_logs_do_not_prove_source(self):
        old = '\n'.join(line for line in LOG.splitlines() if not line.startswith('[x86-cfg-source]'))
        for text in (old, LOG[:LOG.index('[x86-cfg-source] n=1')]):
            records = self.load(text)
            self.assertFalse(records[0]['source_complete'])
            self.assertFalse(construction.match_bodies(records, self.target())['selected'][0]['source_matches'])

    def test_unavailable_cells_are_explicit(self):
        text = LOG[:LOG.index('[x86-cfg-cell] n=1')]
        text += '[x86-cfg-cell] n=1 pc=00002002 bb=0 unavailable=1\n'
        records = self.load(text)
        self.assertEqual(records[0]['missing_source_nodes'], [1])
        self.assertFalse(records[0]['source_complete'])

    def test_rejected_nodes_without_exported_topology(self):
        records = self.load("""[x86-cfg-construct] entry=00001000 nodes=1 blocks=0 mode=1b reason=entry-policy
[x86-cfg-cell] n=0 pc=00001000 bb=4294967295 unavailable=1
""")
        self.assertFalse(records[0]['source_complete'])
        self.assertEqual(records[0]['missing_source_nodes'], [0])

    def test_snapshot_limits_are_preserved(self):
        records = self.load(LOG.replace('reason=single-block',
            'source_pages=2 instruction_limit=512 cycle_limit=181818 reason=single-block'))
        match = construction.match_bodies(records, self.target())['selected'][0]['source_matches'][0]
        self.assertEqual((match['source_pages'], match['instruction_limit'], match['cycle_limit']),
            (2, 512, 181818))

    def test_malformed_sources_fail(self):
        invalid = (
            LOG.replace('bytes=8b4508', 'bytes=8b45'),
            LOG.replace('bytes=8b4508', 'bytes=8bzz08'),
            LOG.replace('physical=00005fff,00009000,00009001', 'physical=00005fff,00009000'),
            LOG.replace('physical=00005fff', 'physical=00005ffe'),
            LOG.replace('physical=00009002,00009003', 'physical=0000a002,0000a003'),
            LOG.replace('[x86-cfg-source] n=1 pc=00002002', '[x86-cfg-source] n=1 pc=00002003'),
            LOG + '[x86-cfg-source] n=1 pc=00002002 bytes=0f31 physical=00009002,00009003\n',
            LOG.replace('len=3', 'len=16'),
            LOG.replace('n=1 pc=00002002 bb=0', 'n=0 pc=00002002 bb=0'),
        )
        for text in invalid:
            with self.subTest(text=text):
                with self.assertRaises(ValueError):
                    self.load(text)

    def test_actual_cpp_formatter_cross_page_and_maximum_length(self):
        compiler = shutil.which('clang++') or shutil.which('c++')
        if compiler is None:
            self.skipTest('C++ compiler required for the diagnostic formatter integration')
        source = r'''#include "emusyne-lib/src/component/cpu/x86/diagnostics/cfg_compile.h"
struct instruction {
    struct { unsigned length; } cell;
    std::array<unsigned char, 15> code_bytes;
    std::array<uint32_t, 15> physical_bytes;
};
int main() {
    instruction a{{3}, {0x8b, 0x45, 0x08}, {0x5fff, 0x9000, 0x9001}};
    X86::cfg_diagnostic::source(0, 0x1fff, a);
    instruction b{{15}, {}, {}};
    b.code_bytes.fill(0x66); b.code_bytes[14] = 0x90;
    for (unsigned n = 0; n < 15; ++n)
        b.physical_bytes[n] = n < 7 ? 0x8ff9 + n : 0xc000 + n - 7;
    X86::cfg_diagnostic::source(0, 0x2ff9, b);
}
'''
        with tempfile.TemporaryDirectory() as root:
            root = Path(root)
            (root / 'format.cpp').write_text(source)
            subprocess.run([compiler, '-std=c++20', '-I', str(Path(__file__).resolve().parents[1]),
                str(root / 'format.cpp'), '-o', str(root / 'format')], check=True, capture_output=True)
            output = subprocess.run([str(root / 'format')], check=True, capture_output=True, text=True)
        lines = output.stderr.splitlines()
        self.assertEqual(lines[0], '[x86-cfg-source] n=0 pc=00001fff bytes=8b4508 '
            'physical=00005fff,00009000,00009001')
        self.assertEqual(len(lines), 2)
        for pc, length, line, expected_bytes in ((0x1fff, 3, lines[0], '8b4508'),
                (0x2ff9, 15, lines[1], '66' * 14 + '90')):
            log = f'[x86-cfg-construct] entry={pc:08x} nodes=1 blocks=1 mode=1b reason=single-block\n'
            log += f'[x86-cfg-cell] n=0 pc={pc:08x} bb=0 len={length}\n' + line + '\n'
            records = self.load(log)
            self.assertTrue(records[0]['source_complete'])
            self.assertEqual(records[0]['cells'][0]['bytes'], expected_bytes)
            self.assertEqual(len(records[0]['cells'][0]['physical']), length)

    def test_stage_boundaries_and_large_unrelated_lines(self):
        text = LOG + '[x86-native] machine-code bytes:' + 'abcdef' * 200000 + '\n'
        text += '[x86-cfg-native] phase=compiled entry=00001fff\n'
        text += '[x86-cfg-cell] n=0 pc=00005555 bb=0 len=1\n'
        text += LOG.replace('reason=single-block', 'reason=selected')
        records = self.load(text)
        self.assertEqual(len(records), 2)
        self.assertTrue(all(r['source_complete'] for r in records))
        result = construction.match_bodies(records, self.target())
        self.assertEqual(len(result['selected'][0]['source_matches']), 2)
        self.assertFalse(result['native_membership_proven'])


if __name__ == '__main__':
    unittest.main()
