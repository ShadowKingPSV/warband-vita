#!/usr/bin/env python3
"""A prepared mod's textures in one file.

Usage: python3 -I texpack.py <prepared module folder>

Writes <module>/texpack.bin from <module>/Textures/*.dds, each stored whole. Opening a file in a
folder of several hundred costs ~47 ms on the Vita's card, and a big mod opens that many at every
start. The port (reimpl/io.c modpack_load) uses an entry only while the file in Textures has the
same size, so the loose files stay. Run it again after changing a texture.

Layout: the one of extras/scripts/make_texpack.py.
"""
import os
import struct
import sys

ENT, NAME, ALIGN = 80, 56, 512


def up(n):
    return (n + ALIGN - 1) // ALIGN * ALIGN


def build(module):
    """Returns (textures packed, bytes written); (0, 0) without textures."""
    tex = os.path.join(module, 'Textures')
    out = os.path.join(module, 'texpack.bin')
    names = []
    for n in sorted(os.listdir(tex), key=str.lower) if os.path.isdir(tex) else []:
        p = os.path.join(tex, n)
        if n.lower().endswith('.dds') and os.path.isfile(p) and os.path.getsize(p) >= 128 and n.isascii() \
                and len(n) < NAME:
            names.append((n, os.path.getsize(p)))
    if not names or len(names) >= 0x7FFF:
        return 0, 0
    data = up(32 + len(names) * ENT)
    off, index = data, b''
    for n, size in names:
        index += struct.pack('<%dsIIIIII' % NAME, n.encode('ascii'), size, size, 128, off, size, 0)
        off = up(off + size)
    tmp = out + '.tmp'
    with open(tmp, 'wb') as f:
        f.write(struct.pack('<4s7I', b'WBTP', 1, len(names), ENT, 32, data, off, 0) + index)
        for n, size in names:
            f.seek(up(f.tell()))
            with open(os.path.join(tex, n), 'rb') as s:
                b = s.read()
            if len(b) != size:
                raise OSError('%s changed while packing' % n)
            f.write(b)
        f.truncate(off)
    os.replace(tmp, out)
    return len(names), off


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    print('texpack.bin: %d textures, %d bytes' % build(sys.argv[1]))
