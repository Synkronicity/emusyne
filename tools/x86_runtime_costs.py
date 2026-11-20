"""One streaming export: per-replay-segment, per-thread CPU mapping costs.

Inclusive groups overlap and are never summed. The mapping union counts each sample once.
All percentages use the selected thread's sampled CPU, not elapsed time or mapped-JIT time.
"""
import argparse
import collections
import json
from pathlib import Path
import re

if __package__:
    from . import x86_jit_profile as profile
else:
    import x86_jit_profile as profile


def categories(symbol):
    result = set()
    name = symbol.lstrip('_')
    for call in ('mmap', 'mprotect', 'munmap'):
        if name == call or name.startswith(call+'('):
            result.add(call)
    if 'X86::host_mmu::' in symbol or '::host_mmu_fault(' in symbol:
        result.add('emulator-mapping')
    if name == 'sigtramp' or 'X86::host_mmu::on_signal(' in symbol:
        result.add('signal-handler')
    if '::compile_in(' in symbol:
        result.add('native-compiler')
    return result


class Bucket:
    def __init__(self):
        self.total = self.samples = 0
        self.self_cost = collections.Counter()
        self.inclusive = collections.Counter()
        self.leaves = collections.Counter()
        self.mapping_callers = collections.Counter()

    def add(self, sample):
        self.samples += 1
        self.total += sample.weight_ns
        leaf = sample.symbols[0] if sample.symbols else '<unknown>'
        self.leaves[leaf] += sample.weight_ns
        own = categories(leaf)
        inclusive = set().union(*(categories(s) for s in sample.symbols))
        for kind in own:
            self.self_cost[kind] += sample.weight_ns
        for kind in inclusive:
            self.inclusive[kind] += sample.weight_ns
        if inclusive & {'mmap', 'mprotect', 'munmap', 'emulator-mapping', 'signal-handler'}:
            self.inclusive['mapping-or-signal-union'] += sample.weight_ns
        if own & {'mmap', 'mprotect', 'munmap'}:
            # Preserve the actual stack; omit library wrappers, retaining nearest emulator owner.
            caller = next((s for s in sample.symbols[1:] if 'PC::' in s or 'X86::' in s), '<unresolved>')
            self.mapping_callers[leaf+' <- '+caller] += sample.weight_ns

    def result(self):
        return dict(sampled_cpu_ns=self.total, samples=self.samples,
                    self_ns=dict(self.self_cost), inclusive_ns=dict(self.inclusive),
                    host_leaves_ns=dict(self.leaves.most_common(40)),
                    mapping_leaf_callers_ns=dict(self.mapping_callers.most_common(30)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--trace', type=Path, required=True)
    parser.add_argument('--timeline', type=Path, required=True)
    parser.add_argument('--benchmark-report', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    segments = [(n, int(a), int(b)) for n, a, b in re.findall(
        r'^\s+(\S+)\s+frames \[(\d+),(\d+)\)', args.benchmark_report.read_text(), re.M)]
    if not segments:
        raise SystemExit('No replay segmentation in benchmark report')
    origin = profile.trace_start_unix_ns(profile.export_toc(args.trace))
    windows = [(n, *profile.timeline_window(args.timeline, a, b, origin)) for n, a, b in segments]
    buckets = {name: collections.defaultdict(Bucket) for name, _, _ in windows}
    outside = collections.Counter()
    def consume(sample):
        for name, start, end in windows:
            if start <= sample.time_ns < end:
                buckets[name][sample.thread].add(sample)
                return
        outside[sample.thread] += sample.weight_ns
    profile.load_trace_samples(args.trace, '', consume)
    if not any(bucket.samples for threads in buckets.values() for bucket in threads.values()):
        raise SystemExit('No samples matched replay segments; inspect trace schema/timeline, not zero costs')
    result = dict(segments={n: dict(trace_start_ns=a, trace_end_ns=b,
                    threads={t: bucket.result() for t, bucket in buckets[n].items()})
                    for n, a, b in windows}, outside_segment_ns=dict(outside),
                  caveats=['Inclusive groups overlap; use mapping-or-signal-union, not their sum.',
                           'Native compilation is retained in its thread denominator.',
                           'Symbol categories are conservative; unresolved stacks remain unresolved.',
                           'Sampled CPU time is not elapsed replay time or a predicted speedup.'])
    args.output.write_text(json.dumps(result, indent=2)+'\n')


if __name__ == '__main__':
    main()
