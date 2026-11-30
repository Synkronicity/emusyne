#!/usr/bin/env python3
"""Lay out the files a first Xbox 360 boot needs, from J-Runner with Extras' package.

usage: x360_inputs.py PACKAGE.zip OUT [--board xenon] [--any-version]

PACKAGE.zip is J-Runner-with-Extras.zip, release V3.4.0 r8, downloaded by hand (the notes give
the address). Nothing in it is run. Into OUT go:

  package/...      the board's XeLL boot images, XeLL itself, its SMC image and SMC config
  nand.bin         the board's zero-paired JTAG image: the emulator's first boot image
  key_1bl.bin      the 1BL key, read out of the package's xeBuild/options.ini
  cpu_key.txt      the fixed, well-formed CPU key every image built here shares
  fuses.txt/.bin   the twelve fuse lines for that key
  kv_blank.bin     an all-zero keyvault wrapped for that key
  glitch/          the glitch image taken apart: SMC, keyvault, each boot stage as stored and plain
  MANIFEST.txt     every file's size and SHA-256, to compare one machine's result with another's

The package's files are Microsoft's and other people's: OUT belongs outside this tree.
"""
import argparse
import contextlib
import hashlib
import io
import os
import re
import sys
import zipfile

import x360_nand as nand

PACKAGE_SHA256 = 'e8b01b60827f3012f4c3d7a5e6dc7f09dce3bd028eae67ac34ca8e1efe81941b'
BOARDS = ('xenon', 'zephyr', 'falcon', 'jasper', 'trinity', 'corona')


def sha256(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            digest.update(chunk)
    return digest.hexdigest()


def wanted(board, names):
    upper, title = board.upper(), board.capitalize()
    fixed = [f'common/xell-images/glitch2/{upper}.ecc', f'common/xell-images/jtag/{board}.bin',
             f'xeBuild/data/{upper}_CLEAN.bin', f'xeBuild/Donor Files/smc_config/{title}.bin',
             'xeBuild/data/xell-1f.bin', 'xeBuild/data/xell-2f.bin', 'xeBuild/data/xell-gggggg.bin',
             'common/cdxell/CD', 'common/cdxell/CDjasper', 'common/cdxell/CDRGH2']
    return [name for name in fixed if name in names]


def key_1bl(package):
    text = package.read('xeBuild/options.ini').decode('latin1')
    found = re.search(r'^\s*1blkey\s*=\s*([0-9A-Fa-f]{32})\s*$', text, re.M)
    if not found:
        raise SystemExit('xeBuild/options.ini has no 1blkey line')
    return bytes.fromhex(found.group(1))


def run(argv):
    with contextlib.redirect_stdout(io.StringIO()) as out:
        code = nand.main(argv)
    return code, out.getvalue()


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('package')
    parser.add_argument('out')
    parser.add_argument('--board', default='xenon', choices=BOARDS)
    parser.add_argument('--any-version', action='store_true',
                        help='go on even if the package is not the release this was written against')
    args = parser.parse_args(argv)

    digest = sha256(args.package)
    if digest != PACKAGE_SHA256:
        print(f'package SHA-256 is {digest}\n     not V3.4.0 r8 {PACKAGE_SHA256}')
        if not args.any_version:
            return 1
    out = os.path.abspath(args.out)
    os.makedirs(out, exist_ok=True)
    with zipfile.ZipFile(args.package) as package:
        names = set(package.namelist())
        files = wanted(args.board, names)
        for name in files:
            package.extract(name, os.path.join(out, 'package'))
        with open(os.path.join(out, 'key_1bl.bin'), 'wb') as f:
            f.write(key_1bl(package))
    print(f'{len(files)} package files for {args.board}; the 1BL key from xeBuild/options.ini')

    cpu_key = nand.cpu_key_generate().hex().upper()
    with open(os.path.join(out, 'cpu_key.txt'), 'w') as f:
        f.write(cpu_key + '\n')
    run(['fuses', os.path.join(out, 'fuses.txt'), '--cpu-key', cpu_key, '--console', 'phat'
         if args.board in ('xenon', 'zephyr', 'falcon', 'jasper') else 'slim'])
    run(['kv', os.path.join(out, 'kv_blank.bin'), '--cpu-key', cpu_key, '--blank'])

    # OUT doubles as the emulator's firmware folder (--bios): nand.bin, fuses.bin and key_1bl.bin.
    # The JTAG image's chain is stock and zero-paired, so it boots as it is with the CPU key unused.
    jtag = os.path.join(out, 'package', 'common', 'xell-images', 'jtag', args.board + '.bin')
    if os.path.exists(jtag):
        with open(jtag, 'rb') as src, open(os.path.join(out, 'nand.bin'), 'wb') as dst:
            dst.write(src.read())
    else:
        print(f'the package has no JTAG image for {args.board}: no nand.bin')

    image = os.path.join(out, 'package', 'common', 'xell-images', 'glitch2', args.board.upper() + '.ecc')
    key = '@' + os.path.join(out, 'key_1bl.bin')
    if os.path.exists(image):
        run(['extract', image, os.path.join(out, 'glitch'), '--key-1bl', key])
        _code, report = run(['inspect', image, '--key-1bl', key, '--full-ecc'])
        # The derived stage keys are left out of what is printed.
        print(re.sub(r'key [0-9a-f]{32}', 'key (derived)', report), end='')
    else:
        print(f'the package has no glitch image for {args.board}')

    rows = []
    for folder, _dirs, leaves in os.walk(out):
        for leaf in leaves:
            path = os.path.join(folder, leaf)
            if leaf != 'MANIFEST.txt':
                rows.append((os.path.relpath(path, out), os.path.getsize(path), sha256(path)))
    with open(os.path.join(out, 'MANIFEST.txt'), 'w') as f:
        f.writelines(f'{digest}  {size:>9}  {name}\n' for name, size, digest in sorted(rows))
    print(f'{len(rows)} files under {out}; MANIFEST.txt lists them')
    return 0


if __name__ == '__main__':
    sys.exit(main())
