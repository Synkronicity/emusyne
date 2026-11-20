"""Correlate CPU samples with cold aperture state changes, including time outside JIT.

SLOW-selected time is not synonymous with native block body time or a guard-rejection cause.
No estimate is made from block entry counts. Mode-changing blocks can straddle a state change.
"""
import argparse
import bisect
import collections
import csv
import json
from pathlib import Path
import re

if __package__:
    from . import x86_jit_profile as profile
else:
    import x86_jit_profile as profile


class Timeline:
    def __init__(self, path):
        self.events = collections.defaultdict(list)
        self.ends = {}
        with Path(path).open() as stream:
            for row in csv.DictReader(stream):
                t, core, domain = int(row['wall_unix_ns']), row['core'], int(row['domain'])
                if row['event'] == 'end':
                    self.ends[core] = t
                elif row['event'] == 'select' and domain in (0, 1, 2):
                    self.events[core].append((t, domain))
                else:
                    raise ValueError('Incomplete/overflowed aperture timeline')
        if not self.events or any(core not in self.ends for core in self.events):
            raise ValueError('Missing complete aperture core timeline')
        for core, events in self.events.items():
            events.sort()
            if events[-1][0] > self.ends[core]:
                raise ValueError('Timeline extends beyond core lifetime')
        self.times = {core: [e[0] for e in events] for core, events in self.events.items()}

    def choose_core(self, start, end):
        # Canonical replay owns one active CPU. Boot/setup cores may remain allocated but do
        # not select changing bases during the replay. Refuse ambiguous active streams.
        candidates = [c for c, ts in self.times.items() if
                      bisect.bisect_left(ts, end)-bisect.bisect_left(ts, start) > 1]
        if len(candidates) != 1:
            raise ValueError(f'Need one active replay core, found {candidates}')
        return candidates[0]

    def at(self, core, timestamp):
        ts = self.times[core]
        i = bisect.bisect_right(ts, timestamp)-1
        if i < 0 or timestamp >= self.ends[core]:
            return 'unobserved', False
        distance = timestamp-ts[i]
        if i+1 < len(ts):
            distance = min(distance, ts[i+1]-timestamp)
        return ('unavailable', 'HOT', 'SLOW')[self.events[core][i][1]], distance <= 1_000_000


def phase(sample, ranges):
    leaf = sample.symbols[0] if sample.symbols else '<unknown>'
    pc = sample.addresses[0] if sample.addresses else 0
    rec, reason = ranges.resolve(pc, sample.wall_time_ns)
    if rec:
        if rec.record_type == 'block':
            marker = profile.marker_for(rec, pc)
            return ('native-cell' if marker and marker.kind == 3 else 'native-block-bookkeeping'), rec
        marker = profile.marker_for(rec, pc)
        return 'native-transition:'+profile.marker_label(marker, rec.record_type), rec
    if any('aperture_profile::select' in s for s in sample.symbols):
        return 'observer', None
    if any('cached_dispatch<' in s or 'cached_dispatch(' in s or 'native_exec_cell(' in s
           for s in sample.symbols):
        return 'CI-instruction-or-its-helper', None
    if any('native_burst_step(' in s or 'h_burst_step' in s or 'cached_block_resolve_entry(' in s
           for s in sample.symbols):
        return 'C-resolver-and-callees', None
    return ('unmapped-native' if profile.is_anonymous_pc_symbol(leaf) else 'other-host-C-or-system'), None


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('manifest', type=Path)
    p.add_argument('--trace', type=Path, required=True)
    p.add_argument('--timeline', type=Path, required=True)
    p.add_argument('--aperture', type=Path, required=True)
    p.add_argument('--benchmark-report', type=Path, required=True)
    p.add_argument('--hot-mode', type=lambda x:int(x,0), action='append', required=True,
                   help='repeat for each qualified HOT mode in this capture')
    p.add_argument('--output', type=Path, required=True)
    a=p.parse_args()
    states=Timeline(a.aperture)
    records=profile.load_manifest(a.manifest); ranges=profile.RangeMap(records)
    origin=profile.trace_start_unix_ns(profile.export_toc(a.trace))
    windows=[(n,*profile.timeline_window(a.timeline,int(s),int(e),origin)) for n,s,e in
             re.findall(r'^\s+(\S+)\s+frames \[(\d+),(\d+)\)',a.benchmark_report.read_text(),re.M)]
    if not windows:raise SystemExit('Missing segments')
    core=states.choose_core(origin+windows[0][1],origin+windows[-1][2])
    # Streaming per-thread buckets. Select emulation thread by mapped native self time.
    buckets=collections.defaultdict(lambda: collections.defaultdict(collections.Counter))
    mapped=collections.Counter()
    def consume(sample):
        for name,start,end in windows:
            if not start<=sample.time_ns<end:continue
            domain,near=states.at(core,sample.wall_time_ns)
            kind,rec=phase(sample,ranges)
            b=buckets[sample.thread][name];w=sample.weight_ns
            b['total']+=w; b['domain:'+domain]+=w; b[domain+':'+kind]+=w
            if near:b['within-1ms-of-state-change']+=w
            if rec:
                mapped[sample.thread]+=w
                if rec.record_type=='block' and rec.mode not in a.hot_mode:
                    b['native-block-mode-requires-SLOW']+=w
                    b['native-SLOW-mode:'+kind]+=w
                    if domain!='SLOW': b['SLOW-mode-block-but-state-not-SLOW']+=w
            return
    profile.load_trace_samples(a.trace,'',consume)
    if not mapped:raise SystemExit('No native samples; check trace/map')
    thread=mapped.most_common(1)[0][0]
    result=dict(core=core,thread=thread,events=len(states.events[core]),hot_modes=a.hot_mode,
                segments={n:dict(buckets[thread][n]) for n,_,_ in windows},
                caveats=['SLOW-selected occupancy includes CI, resolver/thunk and other host callees.',
                         'It is not a causal measurement of guard bails or removable overhead.',
                         'Native mode classification separately identifies blocks ineligible for HOT.',
                         'State-changing blocks and boundary-adjacent samples can cross attribution domains.',
                         'Observer cost and unobserved samples are retained, not silently subtracted.'])
    a.output.write_text(json.dumps(result,indent=2)+'\n')


if __name__=='__main__':main()
