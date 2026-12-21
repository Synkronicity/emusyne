#!/usr/bin/env python3
"""Title updates for Xbox 360 discs, found and installed as the Aurora dashboard does: the disc's
title and media IDs from its default.xex, the updates XboxUnity lists for them, and the chosen one
put on a hard-disk image where the system software looks for it. The emulator patches nothing: the
kernel finds the update when the title starts and loads its default.xexp over default.xex.

usage: x360_tu.py info DISC
       x360_tu.py list DISC|TITLEID
       x360_tu.py download DISC|TITLEID [VERSION] [--to DIR]
       x360_tu.py install IMAGE PACKAGE [--disc DISC]       (writes IMAGE: use a copy)

DISC is an .iso (a full Redump image or an XISO). list shows each update XboxUnity has by media ID
and version (the disc's media ID marked); download fetches one (by default the newest for the
disc's media ID) into DIR (default .), named as XboxUnity names it, and checks it against the
listing's SHA-1. install checks the package is a title update (an STFS package of content type
000B0000; with --disc, for that disc's title, media ID and version) and writes it to the image's
data partition (Partition1, Hdd1:) at Content/0000000000000000/<title ID>/000B0000/<name>, where
the system keeps title updates; one named TU_... (an update the system cached from Live) goes to
Cache/<name> instead, as the Aurora/XboxUnity tools place them (not yet seen applied here).

    cp -c hd.img hd-tu.img
    x360_tu.py download game.iso --to tu/
    x360_tu.py install hd-tu.img tu/tu00000003_00000000 --disc game.iso

XboxUnity's interface (no account or key needed to list or download): GET
https://xboxunity.net/Resources/Lib/TitleUpdateInfo.php?titleid=TTTTTTTT gives JSON, either
{"Type":1,"MediaIDS":[{"MediaID","Updates":[...]}]} or {"Type":2,"Updates":[...]} with each
update's own MediaID; each update has TitleUpdateID, Version, BaseVersion, Size (KiB), hash (the
file's SHA-1), UploadDate, Name. GET .../TitleUpdate.php?tuid=N gives the file, its name in
Content-Disposition. The disc's XDVDFS volume (sector 32 of its game partition: at sector 0 in an
XISO, 16640 on an XGD3 Redump image, 129824 on XGD2), its directory a tree of entries (left,
right, first sector, size, attributes, name), and the XEX2 header's execution info (optional header
00040006: media ID, version, base version, title ID, ...) are from Free60's pages (documentation
only); the STFS header's fields as x360_stfs.py.
"""
import json
import os
import re
import struct
import sys
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import x360_fatx  # noqa: E402
import x360_stfs  # noqa: E402

SECTOR = 2048
GAME_PARTITIONS = (0, 16640, 129824)    # XISO, XGD3, XGD2: the game partition's first sector
UNITY = 'https://xboxunity.net/Resources/Lib/'
AGENT = 'x360_tu/1.0'
TITLE_UPDATE = 0x000B0000


def version_text(v):
    return '%d.%d.%d.%d' % (v >> 28, v >> 24 & 15, v >> 8 & 0xFFFF, v & 0xFF)


# The disc.
def disc_file(f, name):
    """(first sector, size) of a file in the root of the disc's XDVDFS volume, and the partition's offset."""
    for start in GAME_PARTITIONS:
        f.seek((start + 32) * SECTOR)
        head = f.read(28)
        if head[:20] == b'MICROSOFT*XBOX*MEDIA':
            break
    else:
        raise SystemExit('no XDVDFS volume (not an Xbox 360 disc image?)')
    base = start * SECTOR
    root, root_size = struct.unpack_from('<II', head, 20)
    f.seek(base + root * SECTOR)
    tree = f.read(root_size)
    at, key = 0, name.lower()
    while True:
        left, right, first, size, _, n = struct.unpack_from('<HHIIBB', tree, at)
        here = tree[at + 14:at + 14 + n].decode('latin-1').lower()
        if here == key:
            return base + first * SECTOR, size
        nxt = left if key < here else right
        if nxt in (0, 0xFFFF):
            raise SystemExit('%s is not on the disc' % name)
        at = nxt * 4


def xex_info(header):
    """The execution info of an XEX2 header (a default.xex or a default.xexp)."""
    if header[:4] != b'XEX2':
        raise SystemExit('not an XEX2 image')
    count = struct.unpack_from('>I', header, 0x14)[0]
    for i in range(count):
        key, value = struct.unpack_from('>II', header, 0x18 + 8 * i)
        if key == 0x00040006:
            media, version, base, title, _, _, disc, discs, _ = struct.unpack_from('>IIIIBBBBI', header, value)
            return dict(title=title, media=media, version=version, base=base, disc=disc, discs=discs)
    raise SystemExit('the XEX has no execution info')


def xexp_versions(header):
    """(target, source) versions of an XEX2 patch (default.xexp): its delta patch descriptor
    (optional header 000005FF: size, target version, source version, ...)."""
    if header[:4] != b'XEX2':
        raise SystemExit('default.xexp is not an XEX2 image')
    count = struct.unpack_from('>I', header, 0x14)[0]
    for i in range(count):
        key, value = struct.unpack_from('>II', header, 0x18 + 8 * i)
        if key == 0x000005FF:
            return struct.unpack_from('>II', header, value + 4)
    raise SystemExit('default.xexp has no delta patch descriptor')


def disc_info(path):
    with open(path, 'rb') as f:
        offset, size = disc_file(f, 'default.xex')
        f.seek(offset)
        return xex_info(f.read(min(size, 0x10000)))


def title_of(arg):
    """(title ID, disc info or None) from a disc image or an eight-digit title ID."""
    if re.fullmatch(r'(0x)?[0-9A-Fa-f]{8}', arg) and not os.path.exists(arg):
        return int(arg[-8:], 16), None
    info = disc_info(arg)
    return info['title'], info


# XboxUnity.
def fetch(url, **headers):
    req = urllib.request.Request(url, headers={'User-Agent': AGENT, **headers})
    return urllib.request.urlopen(req, timeout=60)


def updates(title):
    """[(media ID, update)] for the title, newest first within each media ID."""
    with fetch(UNITY + 'TitleUpdateInfo.php?titleid=%08X' % title, **{'X-Requested-With': 'XMLHttpRequest'}) as r:
        body = r.read()
    try:
        data = json.loads(body) if body.strip() else {}
    except ValueError:
        raise SystemExit('XboxUnity did not answer with JSON: %r' % body[:200])
    out = []
    if data.get('Type') == 1:
        for m in data.get('MediaIDS') or []:
            out += [(m['MediaID'].upper(), u) for u in m.get('Updates') or []]
    elif data.get('Type') == 2:
        out += [(u.get('MediaID', '').upper(), u) for u in data.get('Updates') or []]
    elif data:
        raise SystemExit('XboxUnity answered in a shape not known here: %r' % body[:200])
    return sorted(out, key=lambda mu: (mu[0], -int(mu[1]['Version'])))


def cmd_info(args):
    info = disc_info(args[0])
    print('title %08X  media %08X  version %s (base %s)  disc %d of %d' % (
        info['title'], info['media'], version_text(info['version']), version_text(info['base']), info['disc'],
        info['discs']))


def cmd_list(args):
    title, info = title_of(args[0])
    found = updates(title)
    if not found:
        print('XboxUnity lists no title updates for %08X' % title)
        return
    for media, u in found:
        mark = '*' if info and int(media, 16) == info['media'] else ' '
        print('%s media %s  TU %-3s  id %-6s  %6s KiB  base %s  %s  %s' % (
            mark, media, u['Version'], u['TitleUpdateID'], u['Size'], u.get('BaseVersion', '?'),
            u.get('UploadDate', '')[:10], u.get('Name', '')))
    if info:
        print('* the disc\'s media ID')


def cmd_download(args):
    to = '.'
    if '--to' in args:
        i = args.index('--to')
        to = args[i + 1]
        del args[i:i + 2]
    title, info = title_of(args[0])
    found = updates(title)
    if info:
        found = [mu for mu in found if int(mu[0], 16) == info['media']]
    if len(args) > 1:
        found = [mu for mu in found if mu[1]['Version'] == args[1]]
    if not found:
        raise SystemExit('no such update for %08X%s' % (title, ' media %08X' % info['media'] if info else ''))
    media, u = found[0]
    with fetch(UNITY + 'TitleUpdate.php?tuid=%s' % u['TitleUpdateID'], Referer='https://xboxunity.net/') as r:
        disposition = r.headers.get('Content-Disposition', '')
        name = re.search(r'filename="?([^";]+)', disposition)
        name = os.path.basename(name.group(1).strip()) if name else 'tu_%08X_%s' % (title, u['Version'])
        if not x360_fatx.valid_name(name):
            raise SystemExit('XboxUnity named the file %r' % name)
        print('%08X media %s TU %s: %s, %s bytes' % (title, media, u['Version'], name, r.headers.get('Content-Length')))
        data = r.read()
    os.makedirs(to, exist_ok=True)
    path = os.path.join(to, name)
    with open(path, 'wb') as out:
        out.write(data)
    print('%s: %d bytes' % (path, len(data)))
    content_id = x360_stfs.stfs_verify(data).hex().upper()
    listed = u.get('hash', '').upper()
    print('the package\'s hashes check out; content ID %s%s' % (
        content_id, ', as listed' if listed == content_id else ', NOT the listing\'s %s' % listed))
    if listed != content_id:
        return 1


# The package.
def package_info(data):
    if data[:4] not in (b'CON ', b'LIVE', b'PIRS'):
        raise SystemExit('not an STFS package')
    kind, = struct.unpack_from('>I', data, 0x344)
    media, version, base, title = struct.unpack_from('>IIII', data, 0x354)
    name = data[0x411:0x411 + 0x80].decode('utf-16-be', 'replace').split('\0')[0]
    return dict(magic=data[:4].decode(), kind=kind, media=media, version=version, base=base, title=title, name=name)


def cmd_install(args):
    disc = None
    if '--disc' in args:
        i = args.index('--disc')
        disc = disc_info(args[i + 1])
        del args[i:i + 2]
    image, package = args[0], args[1]
    with open(package, 'rb') as f:
        data = f.read()
    p = package_info(data)
    print('%s: %s package, title %08X, media %08X, "%s", content ID %s' % (
        os.path.basename(package), p['magic'], p['title'], p['media'], p['name'],
        x360_stfs.stfs_verify(data).hex().upper()))
    if p['kind'] != TITLE_UPDATE:
        raise SystemExit('content type %08X, not a title update (000B0000)' % p['kind'])
    files = x360_stfs.stfs_files(data)
    patch = None
    for path, body in files:
        if path.lower() == 'default.xexp':
            patch = xexp_versions(body[:0x10000])
    if patch is None:
        raise SystemExit('the package has no default.xexp')
    print('    %d files; default.xexp patches version %s to %s' % (
        len(files), version_text(patch[1]), version_text(patch[0])))
    if disc:
        for field in ('title', 'media'):
            if p[field] != disc[field]:
                raise SystemExit('the package\'s %s ID %08X is not the disc\'s %08X' % (field, p[field], disc[field]))
        if patch[1] != disc['version']:
            raise SystemExit('the update patches version %s; the disc is %s' % (
                version_text(patch[1]), version_text(disc['version'])))
    name = os.path.basename(package)
    if name.startswith('TU_'):
        where = 'Cache/' + name
        print('a cached update: to Cache/, as the Aurora/XboxUnity tools place them (not yet seen applied here)')
    else:
        where = 'Content/0000000000000000/%08X/%08X/%s' % (p['title'], TITLE_UPDATE, name)
    with open(image, 'r+b') as f:
        try:
            v = x360_fatx.open_partition(f, 'data', writable=True)
            first = v.write_file(where, data)
            v.flush()
            files, folders, used, problems = v.check()
        except x360_fatx.FatxError as e:
            raise SystemExit('%s: %s' % (image, e))
    print('data:%s: %d bytes from cluster %d (sector 0x%X)' % (where, len(data), first, v.offset(first) // 512))
    print('data partition %s: %d files, %d folders, %d clusters' % (
        'PROBLEMS' if problems else 'clean', files, folders, used))
    for line in problems:
        print('    ' + line)
    return 1 if problems else 0


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    commands = dict(info=(cmd_info, 1), list=(cmd_list, 1), download=(cmd_download, 1), install=(cmd_install, 2))
    if not argv or argv[0] not in commands or len(argv) - 1 < commands[argv[0]][1]:
        raise SystemExit(__doc__.split('\n\n')[1])
    return commands[argv[0]][0](argv[1:]) or 0


if __name__ == '__main__':
    sys.exit(main())
