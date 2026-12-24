#!/usr/bin/env python3
"""vita_files.txt: the files of a prepared mod with their size and CRC-32. It goes to the Vita with the mod, so
send_mod.py can tell which files there belong to an older version (a changed texture often has the same size)."""
import os
import zlib

NAME = 'vita_files.txt'
LEFT_OUT = (NAME, 'REPORT.md')


def make(folder):
    """{path with /: (size, crc)}"""
    out = {}
    for d, ds, fs in os.walk(folder):
        ds.sort()
        rel = os.path.relpath(d, folder).replace(os.sep, '/')
        for x in sorted(fs):
            r = x if rel == '.' else rel + '/' + x
            if r in LEFT_OUT:
                continue
            size = crc = 0
            with open(os.path.join(d, x), 'rb') as f:
                for b in iter(lambda: f.read(1 << 20), b''):
                    size, crc = size + len(b), zlib.crc32(b, crc)
            out[r] = (size, crc)
    return out


def text(files):
    return ''.join('%08x %d %s\n' % (crc, size, r) for r, (size, crc) in sorted(files.items())).encode()


def parse(data):
    out = {}
    for ln in data.decode('utf-8', 'replace').splitlines():
        c = ln.split(' ', 2)
        try:
            out[c[2]] = (int(c[1]), int(c[0], 16))
        except (IndexError, ValueError):
            pass
    return out


def write(folder):
    with open(os.path.join(folder, NAME), 'wb') as f:
        f.write(text(make(folder)))
