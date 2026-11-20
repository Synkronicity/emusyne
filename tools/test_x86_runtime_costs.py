import unittest
from tools import x86_runtime_costs as costs
from tools.x86_jit_profile import Sample


class RuntimeCostTests(unittest.TestCase):
    def test_union_does_not_double_count_and_threads_are_not_compile_subtracted(self):
        b = costs.Bucket()
        b.add(Sample(0, 10, (), ('__mmap', 'mmap', 'X86::host_mmu::map_pages()', '_sigtramp')))
        b.add(Sample(1, 30, (), ('allocate', 'X86::jit::compile_in()')))
        r = b.result()
        self.assertEqual(r['sampled_cpu_ns'], 40)
        self.assertEqual(r['self_ns']['mmap'], 10)
        self.assertEqual(r['inclusive_ns']['mmap'], 10)
        self.assertEqual(r['inclusive_ns']['mapping-or-signal-union'], 10)
        self.assertEqual(r['inclusive_ns']['native-compiler'], 30)
        self.assertEqual(list(r['mapping_leaf_callers_ns'].values()), [10])

    def test_similar_symbol_is_not_a_syscall(self):
        self.assertEqual(costs.categories('mmap_cache_lookup'), set())
        self.assertEqual(costs.categories('__mprotect'), {'mprotect'})


if __name__ == '__main__':
    unittest.main()
