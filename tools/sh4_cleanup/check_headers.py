#!/usr/bin/env python3
"""Compile SH4 public/private headers first, without inherited namespace/includes.

Uses the configured SH4 compiler flags; .inc files are intentionally owner-local.
No objects or generated source are written. Also checks the opt-out include path
and the layout-affecting diagnostic/SMC configurations.
"""
import argparse
import concurrent.futures
import json
from pathlib import Path
import shlex
import subprocess

REPO = Path(__file__).resolve().parents[2]
PREFIX = 'component/cpu/sh4/'
HEADERS = (
    'sh4.h', 'registers.h', 'interpreter/decode.h', 'interpreter/opcodes.h',
    'interpreter/run.h', 'cached/block.h', 'cached/lifecycle.h',
    'cached/build.h', 'cached/run.h', 'memory/access.h', 'memory/mmu.h', 'jit/abi.h',
    'jit/emitters.h', 'jit/compiler.h', 'jit/supported.h', 'jit/driver.h', 'jit/async.h', 'diagnostics/profiler.h', 'diagnostics/audits.h',
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', default='cmake-build-macos-release')
    args = parser.parse_args()
    build = REPO / args.build
    commands = json.loads((build / 'compile_commands.json').read_text())
    entry = next(x for x in commands if x['file'].endswith('/sh4/sh4.cpp'))
    flags = shlex.split(entry['command'])
    del flags[flags.index('-o'):flags.index('-o')+2]
    del flags[flags.index('-c'):flags.index('-c')+2]
    flags = [x for x in flags if not x.startswith('@')]
    flags += ['-Werror', '-fsyntax-only', '-x', 'c++', '-']
    cases = [(h, []) for h in HEADERS]
    cases += [(h, ['-DSH4_NOIMPL']) for h in ('interpreter/opcodes.h', 'cached/build.h', 'jit/compiler.h')]
    cases += [(h, ['-DSH4_SMC_FLUSH_ONLY=0', '-DSH4_HARDLINK_AUDIT=1', '-DSH4_FPX_AUDIT=1', '-DDC_LOCKSTEP_DIAG=1', '-DDC_JIT_PROFILE=1', '-DDC_SH4_PROF=1', '-DDC_CF_VERIFY=1', '-DDC_FD_COUNT=1', '-DDC_FLATCHK=1', '-DDC_PTCOUNT=1', '-DDC_PRPIN_STATS=1'])
              for h in ('cached/block.h', 'jit/compiler.h', 'diagnostics/profiler.h')]
    def check(case):
        header, defines = case
        source = f'#include "{PREFIX}{header}"\n'
        # Including the entry point after a private header must also remain safe.
        if header != 'diagnostics/profiler.h': source += f'#include "{PREFIX}sh4.h"\n'
        result = subprocess.run(flags + defines, cwd=entry['directory'], input=source,
                                text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        return header, defines, result
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
        for header, defines, result in pool.map(check, cases):
            print('FAIL' if result.returncode else 'PASS', header, ' '.join(defines))
            if result.returncode:
                print(result.stdout)
                failed += 1
    print(f'{len(cases)-failed}/{len(cases)} header configurations passed')
    return bool(failed)


if __name__ == '__main__':
    raise SystemExit(main())
