#!/usr/bin/env python3
"""One-time audit: reverse the SH4 structural edits and compare with Git.

The manifest describes moves, namespace envelopes, member qualification,
explicit inline annotations (formerly implicit), and include paths. It contains
no replacement function bodies. Reconstruction checks all source branches,
bodies, data and declaration order. It does not replace compiler/runtime tests.
"""
import difflib
import json
from pathlib import Path
import subprocess
import sys

REPO = Path(__file__).resolve().parents[2]
ROOT = REPO / "emusyne-lib/src/component/cpu/sh4"


def main():
    plan = json.loads(Path(__file__).with_name('reorganization.json').read_text())
    files = {name: (ROOT / name).read_text() for name in plan['files']}
    for op in reversed(plan['operations']):
        kind = op['kind']
        if kind == 'rename':
            files[op['old']] = files.pop(op['new'])
        elif kind == 'wrap':
            text = files[op['target']]
            prefix, suffix = op['prefix'], op['suffix']
            assert text.startswith(prefix) and text.endswith(suffix), op['target']
            files[op['target']] = text[len(prefix):len(text)-len(suffix) if suffix else None]
        elif kind == 'join':
            text = files.pop(op['target'])
            assert len(text) == sum(op['lengths']), op['target']
            start = 0
            for part, length in zip(op['parts'], op['lengths']):
                files[part] = text[start:start+length]
                start += length
        elif kind == 'replace':
            text = files[op['owner']]
            assert text.count(op['new']) == 1, (op['owner'], op['new'][:80])
            files[op['owner']] = text.replace(op['new'], op['old'])
        elif kind == 'text_edit':
            text = files[op['owner']]
            at = op['offset']
            assert text[at:at+len(op['new'])] == op['new'], op['owner']
            files[op['owner']] = text[:at] + op['old'] + text[at+len(op['new']):]
        elif kind == 'extract':
            text = files[op['owner']]
            placeholder = op['placeholder']
            if placeholder:
                assert text.count(placeholder) == 1, (op['owner'], placeholder[:80])
                files[op['owner']] = text.replace(placeholder, files.pop(op['target']))
            else:
                at = op['offset']
                files[op['owner']] = text[:at] + files.pop(op['target']) + text[at:]
        else:
            raise ValueError(kind)
    failed = False
    for name in plan['originals']:
        before = subprocess.check_output(
            ['git', 'show', f"{plan['baseline']}:emusyne-lib/src/component/cpu/sh4/{name}"],
            cwd=REPO, text=True)
        after = files[name]
        if before != after:
            failed = True
            sys.stdout.writelines(difflib.unified_diff(
                before.splitlines(keepends=True), after.splitlines(keepends=True),
                fromfile='checkpoint/'+name, tofile='reconstructed/'+name))
    if not failed:
        print(f"PASS: all {len(files)} original SH4 files reconstructed byte-for-byte")
        print('Original bodies, data and layout-bearing declarations preserved; only recorded structural edits applied.')
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
