#!/usr/bin/env python3
"""Lay out the files a first Xbox 360 boot needs, from J-Runner with Extras' package.

usage: x360_inputs.py PACKAGE.zip OUT [--board xenon] [--dash 1888 [--kv-seed N]] [--any-version]

PACKAGE.zip is J-Runner-with-Extras.zip, release V3.4.0 r8, downloaded by hand (the notes give
the address). Nothing in it is run. Into OUT go:

  package/...      the board's XeLL boot images, XeLL itself, its SMC image and SMC config
  nand.bin         a whole 16 MB flash as xeBuild lays one out: the board's zero-paired JTAG image,
                   then xeBuild's donor smc_config in the config blocks (x360_nand.py full). With
                   --dash 1888, a launch console's flash instead: CB, CD and CE 1888 (CE from the
                   JTAG image, its own salt and padding kept; CB paired to the CPU key and the SMC
                   image, as a retail console's is), no update slot, the JTAG image's SMC,
                   this install's own keyvault (kv.bin), the donor smc_config, and xeBuild's 1888
                   file system (fsdata, but for launch.xex, a homebrew DashLaunch stand-in) in the
                   flash file system
  key_1bl.bin      the 1BL key, read out of the package's xeBuild/options.ini
  pubkey_1bl.bin   the boot ROM's RSA public key, found from the signatures of the package's CFs
  cpu_key.txt      the fixed, well-formed CPU key every image built here shares
  fuses.txt/.bin   the twelve fuse lines for that key
  kv_blank.bin     an all-zero keyvault wrapped for that key
  kv.bin           with --dash: a made-up provisioned retail console's keyvault, wrapped for that
                   key (x360_nand.py kv --synthetic), from a random seed kept in kv_seed.txt
                   (--kv-seed gives one): each install is its own console. The JTAG image's
                   keyvault is wrapped for another CPU key, so the hypervisor clears it, and with an
                   empty keyvault it lets only manufacturing images load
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
import struct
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


def wanted(board, names, dash=None):
    upper, title = board.upper(), board.capitalize()
    fixed = [f'common/xell-images/glitch2/{upper}.ecc', f'common/xell-images/jtag/{board}.bin',
             f'xeBuild/data/{upper}_CLEAN.bin', f'xeBuild/Donor Files/smc_config/{title}.bin',
             'xeBuild/data/xell-1f.bin', 'xeBuild/data/xell-2f.bin', 'xeBuild/data/xell-gggggg.bin',
             'common/cdxell/CD', 'common/cdxell/CDjasper', 'common/cdxell/CDRGH2']
    if dash:
        fixed += [f'xeBuild/common/cb_{dash}.bin', f'xeBuild/common/cd_{dash}.bin']
        fixed += sorted(n for n in names if n.startswith(f'xeBuild/{dash}/fsdata/') and not n.endswith('/'))
    return [name for name in fixed if name in names]


# Each launch CB's lock-down value, as the CB itself holds it.
CB_LOCKDOWN = {'1888': 2}

# A launch dashboard's files that are not Microsoft's: xeBuild's DashLaunch stand-in.
NOT_SYSTEM_FILES = ('launch.xex',)


def launch_flash(out, board, dash, jtag, donor, kv, cpu_key, pairing):
    """nand.bin as a launch console's: CB, CD and CE of `dash`, no update slot, and its file system."""
    parts = os.path.join(out, 'jtag')
    code, report = run(['extract', jtag, parts, '--key-1bl', '@' + os.path.join(out, 'key_1bl.bin')])
    if code:
        print(report, end='')
        return code
    common = os.path.join(out, 'package', 'xeBuild', 'common')
    boot = os.path.join(out, f'boot{dash}.bin')
    # CE as the JTAG image stores it: CD's hash of CE covers its salt and its padding to 16 bytes.
    code, report = run(['build', boot, '--key-1bl', '@' + os.path.join(out, 'key_1bl.bin'),
                        '--cb', os.path.join(common, f'cb_{dash}.bin'), '--cd', os.path.join(common, f'cd_{dash}.bin'),
                        '--ce', os.path.join(parts, 'ce.dec.bin'), '--smc', os.path.join(parts, 'smc.dec.bin'),
                        '--kv', kv, '--meta', '0', '--cpu-key', cpu_key, '--pair-cb', pairing])
    if code:
        print(report, end='')
        return code
    argv = ['full', os.path.join(out, 'nand.bin'), boot, '--smc-config', donor,
            '--fs', os.path.join(out, 'package', 'xeBuild', dash, 'fsdata')]
    for name in NOT_SYSTEM_FILES:
        argv += ['--skip', name]
    code, report = run(argv)
    print(report, end='')
    os.remove(boot)
    return code


def key_1bl(package):
    text = package.read('xeBuild/options.ini').decode('latin1')
    found = re.search(r'^\s*1blkey\s*=\s*([0-9A-Fa-f]{32})\s*$', text, re.M)
    if not found:
        raise SystemExit('xeBuild/options.ini has no 1blkey line')
    return bytes.fromhex(found.group(1))


def package_cfs(package):
    """Every distinct CF in the package: xeBuild's cf_*.bin and the ones inside its system updates."""
    found = {}
    for name in sorted(package.namelist()):
        leaf = name.rsplit('/', 1)[-1]
        if not (name.startswith('xeBuild/') and (leaf.startswith('cf_') or leaf == 'su20076000_00000000')):
            continue
        data = package.read(name)
        for at in range(0, len(data) - 0x20, 0x10):
            if data[at:at + 2] != b'CF':
                continue
            entry, size = struct.unpack_from('>LL', data, at + 8)
            if 0x340 <= entry < size <= 0x10000 and at + size <= len(data):
                found.setdefault(hashlib.sha256(data[at:at + size]).digest(), data[at:at + ((size + 0xF) & ~0xF)])
    return list(found.values())


def rom_public_key(package, key):
    """CD checks CF with the boot ROM's RSA key (exponent 65537). Each CF's signature gives
    s^e - block * R^(e-1), a multiple of the modulus; three of them have it as their gcd. Every
    other CF must then check against it, or nothing is written."""
    pairs = [p for p in (nand.cf_signature(cf, key) for cf in package_cfs(package)) if p]
    if len(pairs) < 4:
        print(f'only {len(pairs)} CFs decrypt with the 1BL key: no pubkey_1bl.bin')
        return None
    exponent = 65537
    modulus = nand.rsa_modulus_from_signatures(pairs[:3], exponent)
    if modulus.bit_length() != nand.RSA_BITS or not all(nand.sig_holds(s, b, modulus, exponent) for s, b in pairs):
        print('the CFs do not share one 2048-bit key: no pubkey_1bl.bin')
        return None
    print(f'the boot ROM\'s public key from 3 CF signatures; all {len(pairs)} CFs check against it')
    return nand.rsa_public_key(modulus, exponent)


def run(argv):
    with contextlib.redirect_stdout(io.StringIO()) as out:
        code = nand.main(argv)
    return code, out.getvalue()


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('package')
    parser.add_argument('out')
    parser.add_argument('--board', default='xenon', choices=BOARDS)
    parser.add_argument('--dash', choices=('1888',),
                        help="a launch console's flash: the base kernel and xeBuild's file system of that version")
    parser.add_argument('--kv-seed', type=lambda v: int(v, 0),
                        help="with --dash, the seed of this console's keyvault (random unless given)")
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
        files = wanted(args.board, names, args.dash)
        for name in files:
            package.extract(name, os.path.join(out, 'package'))
        with open(os.path.join(out, 'key_1bl.bin'), 'wb') as f:
            f.write(key_1bl(package))
        print(f'{len(files)} package files for {args.board}; the 1BL key from xeBuild/options.ini')
        public = rom_public_key(package, key_1bl(package))
        if public:
            with open(os.path.join(out, 'pubkey_1bl.bin'), 'wb') as f:
                f.write(public)

    cpu_key = nand.cpu_key_generate().hex().upper()
    with open(os.path.join(out, 'cpu_key.txt'), 'w') as f:
        f.write(cpu_key + '\n')
    # With --dash, fuse line 2 holds that CB's own lock-down value: CB 1888 keeps it at byte 945
    # (2; byte 946-947, 0x0003, the values it accepts) and passes on flag 8 only where the fuse
    # count matches, which the 1888 hypervisor wants of a console out of manufacturing (HV 0x8378).
    cb_ldv = CB_LOCKDOWN.get(args.dash, 0)
    run(['fuses', os.path.join(out, 'fuses.txt'), '--cpu-key', cpu_key, '--cb-ldv', str(cb_ldv), '--console', 'phat'
         if args.board in ('xenon', 'zephyr', 'falcon', 'jasper') else 'slim'])
    run(['kv', os.path.join(out, 'kv_blank.bin'), '--cpu-key', cpu_key, '--blank'])

    # OUT doubles as the emulator's firmware folder (--bios): nand.bin, fuses.bin, key_1bl.bin and
    # pubkey_1bl.bin.
    # The JTAG image's chain is stock and zero-paired, so it boots as it is with the CPU key unused.
    jtag = os.path.join(out, 'package', 'common', 'xell-images', 'jtag', args.board + '.bin')
    donor = os.path.join(out, 'package', 'xeBuild', 'Donor Files', 'smc_config', args.board.capitalize() + '.bin')
    if args.dash and os.path.exists(jtag) and os.path.exists(donor):
        seed = args.kv_seed if args.kv_seed is not None else int.from_bytes(os.urandom(8), 'big')
        with open(os.path.join(out, 'kv_seed.txt'), 'w') as f:
            f.write(f'{seed:#x}\n')
        kv = os.path.join(out, 'kv.bin')
        code, report = run(['kv', kv, '--cpu-key', cpu_key, '--synthetic', hex(seed)])
        print(report, end='')
        if code:
            return code
        # CB paired to this console (x360_nand.py cb_pairing): a zero-paired CB is a manufacturing one.
        # Its byte 3 is the update sequence: CB hands CB+0x20 on to CD+0x20, and CD 1888 wants that
        # word's low byte to equal the count in fuse lines 7-11 (CD 0x04000C1C, 0x04000D60; panic
        # B7), 0 with no update.
        pairing = bytearray(hashlib.sha256(b'CB pairing %d' % seed).digest()[:16])
        pairing[3] = 0
        pairing = pairing.hex()
        code = launch_flash(out, args.board, args.dash, jtag, donor, kv, cpu_key, pairing)
        if code:
            return code
    elif os.path.exists(jtag) and os.path.exists(donor):
        code, report = run(['full', os.path.join(out, 'nand.bin'), jtag, '--smc-config', donor])
        if code:
            print(report, end='')
            return code
    elif os.path.exists(jtag):
        print(f'the package has no smc_config donor for {args.board}: nand.bin is the JTAG image alone')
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
