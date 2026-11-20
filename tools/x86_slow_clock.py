"""Diagnose millisecond-rounded Instruments UTC origin against independent native modes.

This is an offline correlation check, not an emulator counter or a speed measurement.
Alternate one-second intervals are held out from offset selection.
"""
import argparse
import json
import re
from pathlib import Path
from tools import x86_jit_profile as profile
from tools.x86_slow_time import Timeline


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('directory', type=Path)
    p.add_argument('--segment', default='game_intro')
    a = p.parse_args(); d = a.directory
    timeline = Timeline(d/'aperture.csv')
    records = profile.load_manifest(d/'jit.tsv'); ranges = profile.RangeMap(records)
    origin = profile.trace_start_unix_ns(profile.export_toc(d/'run.trace'))
    reports=list(d.glob('benchmark-result*.txt'))
    if len(reports)!=1: raise SystemExit('Need exactly one benchmark report')
    segments={n:(int(s),int(e)) for n,s,e in re.findall(
        r'^\s+(\S+)\s+frames \[(\d+),(\d+)\)',reports[0].read_text(),re.M)}
    start,end = profile.timeline_window(d/'frames.csv',*segments[a.segment],origin)
    core = timeline.choose_core(origin+start,origin+end)
    samples=[]
    def consume(s):
        if not start<=s.time_ns<end or not s.addresses: return
        r=ranges.lookup(s.addresses[0],s.wall_time_ns)
        if not r or r.record_type!='block': return
        m=profile.marker_for(r,s.addresses[0])
        if not m or m.kind!=3: return
        samples.append((s.wall_time_ns,r.mode!=0x1b,s.weight_ns,(s.time_ns//1_000_000_000)&1))
    profile.load_trace_samples(d/'run.trace','',consume)
    def score(offset,split):
        right=total=slow_right=slow_total=0
        for t,slow,w,s in samples:
            if s!=split:continue
            domain,_=timeline.at(core,t+offset)
            agree=(domain=='SLOW')==slow
            total+=w;right+=w*agree
            if slow:slow_total+=w;slow_right+=w*agree
        return dict(agreement=right/total,slow_agreement=slow_right/slow_total,
                    total_ns=total,slow_ns=slow_total)
    coarse=[(o,score(o,0)) for o in range(-1_000_000,1_000_001,25000)]
    best=max(coarse,key=lambda x:x[1]['agreement'])[0]
    fine=[(o,score(o,0)) for o in range(best-25000,best+25001,1000)]
    best=max(fine,key=lambda x:x[1]['agreement'])[0]
    result=dict(samples=len(samples),offset_ns=best,zero_train=score(0,0),
                zero_holdout=score(0,1),train=score(best,0),holdout=score(best,1),coarse=coarse)
    (d/'clock-correlation.json').write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps({k:v for k,v in result.items() if k!='coarse'},indent=2))

if __name__=='__main__':main()
