#!/usr/bin/env python3
"""Build a disposable SH4 lockstep executable from a completed Ninja build.

Recompiles all linked SH4-core-dependent TUs with DC_LOCKSTEP_DIAG=1, including
system consumers whose class layout changes. Replaces unique members in a COPY
of the archive. Does not change the production CMake cache, objects or executable.
The output directory must be empty; retain it with the diagnostic run's evidence.
"""
import argparse
import collections
import concurrent.futures
import json
from pathlib import Path
import shlex
import shutil
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', default='cmake-build-macos-release')
    parser.add_argument('--out', required=True)
    parser.add_argument('--ar', default='ar', help='archiver compatible with the configured build')
    parser.add_argument('--jobs', type=int, default=3)
    args = parser.parse_args()
    repo = Path(__file__).resolve().parents[2]
    build, out = (repo / args.build).resolve(), Path(args.out).resolve()
    if args.jobs < 1 or (out.exists() and any(out.iterdir())):
        parser.error('--jobs must be positive and --out must be empty')
    commands = json.loads((build / 'compile_commands.json').read_text())
    entries = {str(Path(e['output']).relative_to(build)): e for e in commands}
    deps = subprocess.check_output(['ninja', '-t', 'deps'], cwd=build, text=True)
    selected, current = [], None
    for line in deps.splitlines():
        if line and not line.startswith(' '):
            current = line.split(': #deps')[0]
        if (line.strip().endswith('/component/cpu/sh4/sh4.h') and current and
                current.startswith(('emusyne-lib/', 'emusyne-headless/CMakeFiles/emusyne-headless.dir/'))):
            selected.append(current)
    selected = list(dict.fromkeys(selected))
    if not selected or len({Path(p).name for p in selected}) != len(selected):
        raise RuntimeError('missing SH4 dependencies or ambiguous object names')
    original = build / 'emusyne-lib/libemusyne-lib.a'
    members = collections.Counter(subprocess.check_output([args.ar, 't', str(original)], text=True).splitlines())
    if any(members[Path(p).name] != 1 for p in selected if p.startswith('emusyne-lib/')):
        raise RuntimeError('ambiguous archive members; refuse replacement')
    out.mkdir(parents=True, exist_ok=True)

    def compile_object(path):
        entry = entries[path]
        flags = shlex.split(entry['command'])
        obj = out / Path(path).name
        flags[flags.index('-o') + 1] = str(obj)
        flags.append('-DDC_LOCKSTEP_DIAG=1')
        result = subprocess.run(flags, cwd=entry['directory'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (out / (obj.name + '.log')).write_bytes(result.stdout)
        if result.returncode:
            raise RuntimeError(f'compile failed: {obj.name}; see its log')
        print('built', obj.name, flush=True)
        return path, str(obj)

    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        objects = dict(pool.map(compile_object, selected))
    archive = out / 'libemusyne-lockstep.a'
    shutil.copy2(original, archive)
    replacements = [obj for path, obj in objects.items() if path.startswith('emusyne-lib/')]
    subprocess.run([args.ar, 'rcs', str(archive), *replacements], check=True)
    link = subprocess.check_output(['ninja', '-t', 'commands', 'emusyne-headless'], cwd=build, text=True).splitlines()[-1]
    flags = shlex.split(link.removeprefix(': && ').removesuffix(' && :'))
    flags = [objects.get(x, x) for x in flags]
    flags[flags.index('emusyne-lib/libemusyne-lib.a')] = str(archive)
    flags[flags.index('-o') + 1] = str(out / 'emusyne-lockstep')
    subprocess.run(flags, cwd=build, check=True)
    (out / 'objects.json').write_text(json.dumps(objects, indent=2) + '\n')
    print(out / 'emusyne-lockstep')


if __name__ == '__main__':
    main()
