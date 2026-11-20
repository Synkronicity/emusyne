#!/usr/bin/env python3
"""Create/validate a separate Xbox 1.0 virtual-console EEPROM image.

Format references: xboxdevwiki.net/EEPROM and feudalnate's
Original-Xbox-Data-Structures/EEPROM research. Original implementation; no
emulator code is used. Device accesses never invoke this offline utility.
"""
import argparse
import hashlib
import hmac
import secrets
import struct
from pathlib import Path

# Public revision-wide 1.0 EEPROM format key, not a per-console HDD key.
REVISION_KEY = bytes.fromhex('2a3bad2cb1944f93aacdcd7e0ac2ee5a')
MASK = (1 << 32) - 1


def checksum(data):
    if len(data) % 4:
        raise ValueError('checksum requires whole little-endian words')
    total = sum(word[0] for word in struct.iter_unpack('<I', data))
    while total > MASK:
        total = (total & MASK) + (total >> 32)
    return total ^ MASK


def rc4(key, data):
    permutation = list(range(256))
    pos = 0
    for index in range(256):
        pos = (pos + permutation[index] + key[index % len(key)]) & 255
        permutation[index], permutation[pos] = permutation[pos], permutation[index]
    output = bytearray()
    index = pos = 0
    for value in data:
        index = (index + 1) & 255
        pos = (pos + permutation[index]) & 255
        permutation[index], permutation[pos] = permutation[pos], permutation[index]
        output.append(value ^ permutation[(permutation[index] + permutation[pos]) & 255])
    return bytes(output)


def mac(data):
    return hmac.digest(REVISION_KEY, data, 'sha1')


def create():
    image = bytearray(256)
    # North America, NTSC-M, English, stereo, standard 4:3 composite settings.
    plain = secrets.token_bytes(24) + struct.pack('<I', 1)
    image[:20] = mac(plain)
    image[20:48] = rc4(mac(image[:20]), plain)
    image[0x34:0x40] = f'{secrets.randbelow(10**12):012d}'.encode('ascii')
    # Locally administered unicast MAC; do not impersonate a retail identity.
    address = bytearray(secrets.token_bytes(6))
    address[0] = (address[0] & 0xfc) | 2
    image[0x40:0x46] = address
    image[0x48:0x58] = secrets.token_bytes(16)
    struct.pack_into('<I', image, 0x58, 0x00400100)
    struct.pack_into('<I', image, 0x90, 1)
    for begin, end in ((0x30, 0x60), (0x60, 0xc0)):
        struct.pack_into('<I', image, begin, checksum(image[begin + 4:end]))
    validate(image)
    return bytes(image)


def validate(image):
    if len(image) != 256:
        raise ValueError('EEPROM must be exactly 256 bytes')
    plain = rc4(mac(image[:20]), image[20:48])
    if not hmac.compare_digest(mac(plain), image[:20]):
        raise ValueError('Xbox 1.0 encrypted-section authentication failed')
    for name, begin, end in (('factory', 0x30, 0x60), ('user', 0x60, 0xc0)):
        if checksum(image[begin:end]):
            raise ValueError(f'{name} section checksum failed')
    return struct.unpack_from('<I', plain, 24)[0]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action', choices=['create', 'validate'])
    parser.add_argument('image', type=Path)
    args = parser.parse_args()
    if args.action == 'create':
        image = create()
        # Never overwrite a supplied console image.
        with args.image.open('xb') as output:
            output.write(image)
    else:
        image = args.image.read_bytes()
    region = validate(image)
    print(f'Xbox 1.0 EEPROM valid: 256 bytes, region={region}, '
          f'sha256={hashlib.sha256(image).hexdigest()}')


if __name__ == '__main__':
    main()
