import importlib.util
from pathlib import Path
from types import SimpleNamespace as NS
import tempfile
import unittest
from unittest.mock import patch
import xml.etree.ElementTree as ET

spec=importlib.util.spec_from_file_location('flame',Path(__file__).with_name('render-whp-flamegraph.py'))
flame=importlib.util.module_from_spec(spec);spec.loader.exec_module(flame)

class FlameTests(unittest.TestCase):
    def test_stack_order_lifetimes_and_svg(self):
        records=[NS(start=0x200000,end=0x200100,born_unix_ns=lo,retired_unix_ns=hi,
                    guest_eip=guest,record_type='block',markers=[NS(offset=0,kind=0,name='para-entry')])
                 for lo,hi,guest in [(100,200,0x1000),(200,0,0x2000)]]
        with tempfile.TemporaryDirectory() as directory:
            path=Path(directory)/'samples.csv'
            path.write_text('# image_base=0x100000\nframe,rip,rsp,in_fault,unix_ns,stack_stop,stack_rips\n'
                '7300,0x101104,0x300000,0,150,root,0x101104;0x101100\n'
                '7301,0x200005,0x300000,0,150,generated-or-unknown-code,0x200005\n'
                '7302,0x200005,0x300000,0,250,generated-or-unknown-code,0x200005\n')
            with patch.object(flame.jit,'read_linker_map',return_value=({0x1000:'parent<&',0x1100:'child'},[0x1000,0x1100],0x1200)),patch.object(flame.jit,'load_manifest',return_value=records):
                folded,report=flame.aggregate(path,path,path)
            self.assertEqual(folded[('parent<&','child')],1)
            self.assertEqual(report['samples'],3)
            self.assertTrue(any('0x00001000' in chain[-1] for chain in folded))
            self.assertTrue(any('0x00002000' in chain[-1] for chain in folded))
            self.assertEqual(report['stack_depths'],{1:2,2:1})
            self.assertEqual(report['stop_reasons']['generated-or-unknown-code'],2)
            svg=Path(directory)/'out.svg';flame.render(folded,svg)
            doc=ET.parse(svg)
            self.assertIn('parent<&', ''.join(doc.getroot().itertext()))
    def test_rejects_ip_only_input(self):
        with tempfile.TemporaryDirectory() as directory:
            path=Path(directory)/'samples.csv';path.write_text('# image_base=0x100000\nframe,rip\n')
            with patch.object(flame.jit,'read_linker_map',return_value=({},[],0)),patch.object(flame.jit,'load_manifest',return_value=[]):
                with self.assertRaisesRegex(ValueError,'no captured call stacks'):
                    flame.aggregate(path,path,path)

if __name__=='__main__':unittest.main()
