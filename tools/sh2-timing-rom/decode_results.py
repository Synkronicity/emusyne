#!/usr/bin/env python3
"""Decode DBG_RES output (emulator result-row dumps) for the sh2timing ROMs.

Usage: <emulator run> 2>&1 | grep '^RES' | python3 decode_results.py v7|v8|v9

Reads 'RES[i]=HEX' lines from stdin (last write per index wins -- the 32X boot
RAM-clear writes zeros through the results window first), prints per-row
cyc/iter, deltas vs each row's parked baseline, and hardware comparison where
a photo has been decoded. Requires the temporary DBG_RES fprintf hook in
MARS::sh2_write (mars.cpp) -- see the sh2-timing memory doc.
"""
import sys

CFG = {
 'v7': dict(n=7,  iters=[1024]*7, base={i: 6 for i in range(7)},
            hw=[23568,23568,23864,25120,18416,18416,16760]),
 'v8': dict(n=17, iters=[1024]*17,
            base={**{i:12 for i in [0,1,2,3,4,5,12,15]}, **{i:13 for i in [6,7,8,13]},
                  **{i:14 for i in [9,10,11,14,16]}},
            hw=[19736,25880,23368,26128,21664,19288,7016,7880,7344,24352,29024,
                27392,16728,6328,22864,16744,23224]),
 'v9': dict(n=12, iters=[1024]*3+[256]*3+[1024]*6, base={i: 11 for i in range(12)},
            hw=None),   # fill in when the v9 photo arrives
}

cfg = CFG[sys.argv[1]]
vals = {}
for l in sys.stdin:
    if l.startswith('RES['):
        i = int(l.split('[')[1].split(']')[0])
        vals[i] = int(l.split('=')[1], 16)
v = [vals.get(i, 0) for i in range(cfg['n'])]
hw = cfg['hw']
err = 0.0
for i in range(cfg['n']):
    it = cfg['iters'][i]
    b = cfg['base'][i]
    ed = (v[i] - v[b]) / it
    line = f'  p{i:2d} raw {v[i]:6d} ({v[i]/it:6.2f}/iter)  d vs p{b}: {ed:+7.2f}'
    if hw:
        hd = (hw[i] - hw[b]) / it
        line += f'  hw {hd:+7.2f} ({ed-hd:+5.2f})'
        if i != b: err += abs(ed - hd)
    print(line)
if hw: print(f'  total |err| = {err:.2f}')
