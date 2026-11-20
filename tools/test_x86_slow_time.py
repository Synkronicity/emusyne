import tempfile
from pathlib import Path
import unittest
from tools import x86_slow_time as slow
from tools import x86_jit_profile as profile


class SlowTimeTests(unittest.TestCase):
    def test_timeline_boundaries_and_active_core(self):
        with tempfile.TemporaryDirectory() as d:
            path=Path(d)/'trace.csv'
            path.write_text('wall_unix_ns,core,event,domain\n'
                '1,old,select,0\n2,old,end,0\n10,new,select,1\n'
                '2000000,new,select,2\n4000000,new,select,1\n5000000,new,end,1\n')
            t=slow.Timeline(path)
            self.assertEqual(t.choose_core(0,5000000),'new')
            self.assertEqual(t.at('new',2000000),('SLOW',True))
            self.assertEqual(t.at('new',4000000),('HOT',True))
            self.assertEqual(t.at('new',5000000),('unobserved',False))
            self.assertEqual(t.at('new',0),('unobserved',False))
            path.write_text('wall_unix_ns,core,event,domain\n1,a,overflow,2\n2,a,end,2\n')
            with self.assertRaisesRegex(ValueError,'overflowed'):slow.Timeline(path)

    def test_ci_callee_is_not_counted_as_only_resolver(self):
        s=profile.Sample(0,100,(0x1234,),('helper','X86::cached_dispatch<int>()',
                                               'X86::native_burst_step()'))
        self.assertEqual(slow.phase(s,profile.RangeMap([]))[0],'CI-instruction-or-its-helper')
        s.symbols=('helper','X86::native_burst_step()')
        self.assertEqual(slow.phase(s,profile.RangeMap([]))[0],'C-resolver-and-callees')


if __name__=='__main__':unittest.main()
