"""Validate native MASKMOVQ page faults, EDI recovery and SMC against CI/MIR."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess

root=Path(__file__).resolve().parents[2]
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--output',type=Path,default=root/'cmake-build-whp-benchmark/native-compare/maskmovq-whp')
p.add_argument('--mask',action='append',type=lambda v:int(v,0))
p.add_argument('--top',action='append',type=int)
p.add_argument('--fault',action='append')
a=p.parse_args();a.output.mkdir(parents=True,exist_ok=True)
exe=root/'cmake-build-windows-whp-release/emusyne-headless/whp-pc-span-smoke.exe'
env=dict(os.environ)
for key in list(env):
    if key.startswith(('PC_CI_','PC_NATIVE_','PC_PARA_','PC_SPAN_','PC_X87_','WHP_PROFILE_')):del env[key]
env['PATH']='C:/llvm-mingw/bin;C:/llvm-mingw/x86_64-w64-mingw32/bin;'+env['PATH']
rows=[]
for top in a.top or [0,3]:
 for mask in a.mask or [0,15,240,255,85,128,8]:
  for fault in a.fault or ['repair','absent','readonly','a16-repair','a16-absent','a16-readonly','code-prefix','code-suffix','code-both']:
   oracle=None
   for tier in ['ci','mir','native']:
    name=f'{tier}-top{top}-mask{mask:02x}-{fault}'
    child=dict(env,PC_X87_MODE='3',PC_CI_PARA='1' if tier=='native' else '0',PC_SPAN_MASKMOVQ_MASK=str(mask),PC_SPAN_MASKMOVQ_TOP=str(top))
    run=subprocess.run([str(exe),'maskmovq-x87',fault,'ci' if tier=='ci' else 'native'],cwd=root,env=child,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=60,creationflags=subprocess.CREATE_NO_WINDOW)
    log=run.stdout.decode('utf-8',errors='replace')
    match=re.search(r'maskmovq mask=\w+ edi=\w+ clock=(\d+) saved-flags=(\w+)',log)
    observed=(int(match[1]),int(match[2],16)) if match and fault.endswith(('absent','readonly')) else None
    if tier=='ci':oracle=observed
    passed=run.returncode==0 and ' PASS' in log and ' FAIL' not in log and observed==oracle
    row=dict(case=name,status='PASS' if passed else 'FAIL',exit=run.returncode,clock_flags=observed,ci_clock_flags=oracle)
    (a.output/(name+'.log')).write_text(log,encoding='utf-8');rows.append(row)
    (a.output/'results.json').write_text(json.dumps(rows,indent=2),encoding='utf-8')
    print(json.dumps(row),flush=True)
print(f"{sum(r['status']=='PASS' for r in rows)}/{len(rows)} PASS",flush=True)
raise SystemExit(any(r['status']!='PASS' for r in rows))
